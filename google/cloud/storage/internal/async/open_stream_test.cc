// Copyright 2024 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/storage/internal/async/open_stream.h"
#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/storage/v2/storage.pb.h"
#include <gmock/gmock.h>
#include <atomic>
#include <chrono>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::StatusIs;
using ReadType = ::google::cloud::storage_internal::OpenStream::ReadType;

using MockStream = google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
    google::storage::v2::BidiReadObjectRequest,
    google::storage::v2::BidiReadObjectResponse>;

TEST(OpenStream, CancelBlocksAllRequest) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).Times(0);
  EXPECT_CALL(*mock, Write).Times(0);
  EXPECT_CALL(*mock, Read).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([&sequencer] {
      return sequencer.PushBack("Finish").then([](auto) {
        return internal::CancelledError("test-only", GCP_ERROR_INFO());
      });
    });
  }

  auto actual = std::make_shared<OpenStream>(std::move(mock));
  actual->Cancel();

  EXPECT_FALSE(actual->Start().get());
  EXPECT_FALSE(actual->Write({}).get());
  EXPECT_FALSE(actual->Read().get().has_value());

  actual.reset();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(OpenStream, DuplicateFinish) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish").then([](auto) {
      return internal::CancelledError("test-only", GCP_ERROR_INFO());
    });
  });

  auto actual = std::make_shared<OpenStream>(std::move(mock));

  future<Status> f1 = actual->Finish();
  EXPECT_FALSE(actual->Finish().valid());
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(f1.get(), StatusIs(StatusCode::kCancelled));

  actual->Cancel();
  actual.reset();
}

TEST(OpenStream, CleanShutdown) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Write).WillOnce([&sequencer] {
    return sequencer.PushBack("Write").then([](auto) { return false; });
  });
  EXPECT_CALL(*mock, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read").then(
        [](auto) { return ReadType(std::nullopt); });
  });
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish").then([](auto) {
      return internal::CancelledError("test-only", GCP_ERROR_INFO());
    });
  });

  auto actual = std::make_shared<OpenStream>(std::move(mock));
  auto write = actual->Write(google::storage::v2::BidiReadObjectRequest{});
  auto ws = sequencer.PopFrontWithName();
  EXPECT_EQ(ws.second, "Write");
  auto read = actual->Read();
  auto rs = sequencer.PopFrontWithName();
  EXPECT_EQ(rs.second, "Read");

  actual->Cancel();
  actual.reset();

  ws.first.set_value(true);
  rs.first.set_value(true);
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(OpenStream, CancelDuringStartDefersFinishAndHandsOffFutureOnce) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&sequencer] {
    return sequencer.PushBack("Start").then(
        [](future<bool> f) { return f.get(); });
  });
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([&sequencer] {
      return sequencer.PushBack("Finish").then([](future<bool>) {
        return internal::CancelledError("test-only", GCP_ERROR_INFO());
      });
    });
  }

  auto actual = std::make_shared<OpenStream>(std::move(mock));
  future<bool> start = actual->Start();
  auto [pending_start, start_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(start_name, "Start");

  actual->Cancel();
  actual->Cancel();
  future<Status> claimed = actual->Finish();
  ASSERT_TRUE(claimed.valid());
  EXPECT_FALSE(claimed.is_ready());
  EXPECT_FALSE(actual->Finish().valid());
  actual.reset();

  // `Finish` must not be invoked on `mock` until `Start` completes.
  EXPECT_TRUE(sequencer.empty());
  pending_start.set_value(true);
  EXPECT_FALSE(start.get());

  auto [pending_finish, finish_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(finish_name, "Finish");
  pending_finish.set_value(true);
  EXPECT_THAT(claimed.get(), StatusIs(StatusCode::kCancelled));
}

TEST(OpenStream, CancelDuringReadDropsResponseAndReleasesRetainedPromise) {
  auto retained_read = std::make_shared<promise<ReadType>>();
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([retained_read] {
    return retained_read->get_future();
  });
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([] {
      return make_ready_future(Status{});
    });
  }

  auto actual = std::make_shared<OpenStream>(std::move(mock));
  std::weak_ptr<OpenStream> weak = actual;
  future<ReadType> read = actual->Read();

  actual->Cancel();
  actual.reset();
  EXPECT_FALSE(weak.expired());

  retained_read->set_value(
      ReadType(google::storage::v2::BidiReadObjectResponse{}));
  EXPECT_FALSE(read.get().has_value());
  EXPECT_TRUE(weak.expired());
}

TEST(OpenStream, FinishDefersUntilInFlightOpCompletes) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(0);
  EXPECT_CALL(*mock, Read).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock, Write).WillOnce([&sequencer] {
      return sequencer.PushBack("Write").then(
          [](future<bool> f) { return f.get(); });
    });
    EXPECT_CALL(*mock, Finish).WillOnce([&sequencer] {
      return sequencer.PushBack("Finish").then([](future<bool>) {
        return internal::UnavailableError("try-again", GCP_ERROR_INFO());
      });
    });
  }

  std::shared_ptr<OpenStream> actual =
      std::make_shared<OpenStream>(std::move(mock));
  future<bool> write =
      actual->Write(google::storage::v2::BidiReadObjectRequest{});
  auto [pending_write, write_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(write_name, "Write");

  future<Status> finish = actual->Finish();
  ASSERT_TRUE(finish.valid());
  EXPECT_FALSE(finish.is_ready());
  EXPECT_FALSE(actual->Finish().valid());
  EXPECT_FALSE(actual->Read().get().has_value());
  EXPECT_TRUE(sequencer.empty());

  pending_write.set_value(false);
  EXPECT_FALSE(write.get());

  auto [pending_finish, finish_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(finish_name, "Finish");
  pending_finish.set_value(true);
  EXPECT_THAT(finish.get(), StatusIs(StatusCode::kUnavailable));
}

TEST(OpenStream, FinishDeferredThenCancelDoesNotOverwritePromise) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock, Write).WillOnce([&sequencer] {
      return sequencer.PushBack("Write").then(
          [](future<bool> f) { return f.get(); });
    });
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([&sequencer] {
      return sequencer.PushBack("Finish").then([](future<bool>) {
        return internal::CancelledError("test-only", GCP_ERROR_INFO());
      });
    });
  }

  std::shared_ptr<OpenStream> actual =
      std::make_shared<OpenStream>(std::move(mock));
  future<bool> write =
      actual->Write(google::storage::v2::BidiReadObjectRequest{});
  auto [pending_write, write_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(write_name, "Write");

  future<Status> finish = actual->Finish();
  ASSERT_TRUE(finish.valid());
  EXPECT_FALSE(finish.is_ready());

  actual->Cancel();
  EXPECT_FALSE(actual->Finish().valid());
  EXPECT_TRUE(sequencer.empty());

  pending_write.set_value(true);
  EXPECT_FALSE(write.get());

  auto [pending_finish, finish_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(finish_name, "Finish");
  pending_finish.set_value(true);
  EXPECT_THAT(finish.get(), StatusIs(StatusCode::kCancelled));
}

TEST(OpenStream, CancelResolvingStartInlineDefersFinishUntilCancelReturns) {
  promise<bool> pending_start;
  bool in_cancel = false;
  int finish_calls = 0;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&pending_start] {
    return pending_start.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&] {
    in_cancel = true;
    pending_start.set_value(true);
    EXPECT_EQ(finish_calls, 0);
    in_cancel = false;
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    EXPECT_FALSE(in_cancel);
    ++finish_calls;
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });

  std::shared_ptr<OpenStream> actual =
      std::make_shared<OpenStream>(std::move(mock));
  future<bool> start = actual->Start();

  actual->Cancel();
  EXPECT_EQ(finish_calls, 1);
  EXPECT_FALSE(start.get());
  EXPECT_THAT(actual->Finish().get(), StatusIs(StatusCode::kCancelled));
}

TEST(OpenStream, CancelPinsSelfWhenInlineContinuationDropsLastRef) {
  promise<bool> pending_start;
  int finish_calls = 0;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&pending_start] {
    return pending_start.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&pending_start] {
    pending_start.set_value(false);
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&finish_calls] {
    ++finish_calls;
    return make_ready_future(Status{});
  });

  std::shared_ptr<OpenStream> holder =
      std::make_shared<OpenStream>(std::move(mock));
  std::weak_ptr<OpenStream> weak = holder;
  future<void> done = holder->Start().then([&holder](future<bool> f) {
    EXPECT_FALSE(f.get());
    holder.reset();
  });

  OpenStream* raw = holder.get();
  raw->Cancel();
  done.get();
  EXPECT_EQ(holder, nullptr);
  EXPECT_TRUE(weak.expired());
  EXPECT_EQ(finish_calls, 1);
}

TEST(OpenStream, CancelDuringWriteReturnsFalseAndDefersFinish) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock, Write).WillOnce([&sequencer] {
      return sequencer.PushBack("Write").then(
          [](future<bool> f) { return f.get(); });
    });
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([&sequencer] {
      return sequencer.PushBack("Finish").then([](future<bool>) {
        return internal::CancelledError("test-only", GCP_ERROR_INFO());
      });
    });
  }

  std::shared_ptr<OpenStream> actual =
      std::make_shared<OpenStream>(std::move(mock));
  future<bool> write =
      actual->Write(google::storage::v2::BidiReadObjectRequest{});
  auto [pending_write, write_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(write_name, "Write");

  actual->Cancel();
  EXPECT_TRUE(sequencer.empty());

  pending_write.set_value(true);
  EXPECT_FALSE(write.get());

  auto [pending_finish, finish_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(finish_name, "Finish");
  pending_finish.set_value(true);
  EXPECT_THAT(actual->Finish().get(), StatusIs(StatusCode::kCancelled));
}

TEST(OpenStream, IdleReadDoesNotArmTimeoutUntilActivated) {
  AsyncSequencer<bool> sequencer;
  std::atomic<int> timer_calls{0};
  auto mock_cq =
      std::make_shared<google::cloud::testing_util::MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([&sequencer, &timer_calls](auto) {
        ++timer_calls;
        return sequencer.PushBack("Timer").then(
            [](future<bool> f)
                -> StatusOr<std::chrono::system_clock::time_point> {
              if (!f.get()) {
                return internal::CancelledError("test-only", GCP_ERROR_INFO());
              }
              return std::chrono::system_clock::now();
            });
      });

  auto mock = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock, Read).WillOnce([&sequencer] {
      return sequencer.PushBack("Read").then(
          [](future<bool>) { return ReadType(std::nullopt); });
    });
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([&sequencer] {
      return sequencer.PushBack("Finish").then([](future<bool>) {
        return internal::CancelledError("stall-timeout", GCP_ERROR_INFO());
      });
    });
  }

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(mock_cq), std::chrono::seconds(5));
  actual->SetReadActive(false);

  future<ReadType> read = actual->Read();
  EXPECT_EQ(timer_calls.load(), 0);
  auto [pending_read, read_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(read_name, "Read");

  // Activating while a Read() is parked must arm the stall timer immediately.
  actual->SetReadActive(true);
  EXPECT_EQ(timer_calls.load(), 1);
  auto [pending_timer, timer_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(timer_name, "Timer");

  // Firing the timer cancels the stalled stream.
  pending_timer.set_value(true);
  pending_read.set_value(false);
  EXPECT_FALSE(read.get().has_value());

  auto [pending_finish, finish_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(finish_name, "Finish");
  pending_finish.set_value(true);
  EXPECT_THAT(actual->Finish().get(), StatusIs(StatusCode::kCancelled));
}

TEST(OpenStream, DeactivatingReadCancelsArmedTimeout) {
  AsyncSequencer<bool> sequencer;
  bool timer_cancelled = false;
  promise<StatusOr<std::chrono::system_clock::time_point>> timer_promise(
      [&timer_cancelled] { timer_cancelled = true; });
  auto mock_cq =
      std::make_shared<google::cloud::testing_util::MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillOnce([&](auto) {
    return timer_promise.get_future();
  });

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read").then([](future<bool>) {
      return ReadType(google::storage::v2::BidiReadObjectResponse{});
    });
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(mock_cq), std::chrono::seconds(5));
  future<ReadType> read = actual->Read();
  auto [pending_read, read_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(read_name, "Read");

  actual->SetReadActive(false);
  EXPECT_TRUE(timer_cancelled);

  // Even if the cancelled timer races and reports expiry, it must not cancel
  // the stream because the read epoch advanced.
  timer_promise.set_value(std::chrono::system_clock::now());
  pending_read.set_value(true);
  EXPECT_TRUE(read.get().has_value());
}

TEST(OpenStream, StaleSequenceUpdateIsIgnored) {
  AsyncSequencer<bool> sequencer;
  std::atomic<int> timer_calls{0};
  auto mock_cq =
      std::make_shared<google::cloud::testing_util::MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([&sequencer, &timer_calls](auto) {
        ++timer_calls;
        return sequencer.PushBack("Timer").then(
            [](future<bool> f)
                -> StatusOr<std::chrono::system_clock::time_point> {
              if (!f.get()) {
                return internal::CancelledError("test-only", GCP_ERROR_INFO());
              }
              return std::chrono::system_clock::now();
            });
      });

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read").then([](future<bool>) {
      return ReadType(google::storage::v2::BidiReadObjectResponse{});
    });
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(mock_cq), std::chrono::seconds(5));
  actual->SetReadActive(false, /*sequence=*/1);
  actual->SetReadActive(true, /*sequence=*/3);
  // Stale out-of-order deactivation (sequence 2 < 3) must be ignored.
  actual->SetReadActive(false, /*sequence=*/2);

  future<ReadType> read = actual->Read();
  EXPECT_EQ(timer_calls.load(), 1);
  auto [pending_timer, timer_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(timer_name, "Timer");
  auto [pending_read, read_name] = sequencer.PopFrontWithName();
  EXPECT_EQ(read_name, "Read");

  pending_read.set_value(true);
  pending_timer.set_value(false);
  EXPECT_TRUE(read.get().has_value());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

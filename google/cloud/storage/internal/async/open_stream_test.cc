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
#include <chrono>
#include <memory>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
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

StatusOr<std::chrono::system_clock::time_point> MakeTimerResult(
    future<bool> f) {
  if (!f.get()) return internal::CancelledError("test-only", GCP_ERROR_INFO());
  return std::chrono::system_clock::now();
}

/// Returns an `OpenStream` whose timers are named "Timer" in @p sequencer.
std::shared_ptr<OpenStream> MakeStreamWithReadTimeout(
    AsyncSequencer<bool>& sequencer, std::unique_ptr<MockStream> mock,
    std::chrono::milliseconds read_timeout) {
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(read_timeout)))
      .WillRepeatedly([&sequencer] {
        return sequencer.PushBack("Timer").then(MakeTimerResult);
      });
  return std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)), read_timeout);
}

void ExpectRead(AsyncSequencer<bool>& sequencer, MockStream& mock) {
  EXPECT_CALL(mock, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read").then([](future<bool> f) {
      if (!f.get()) return ReadType(std::nullopt);
      return ReadType(google::storage::v2::BidiReadObjectResponse{});
    });
  });
}

TEST(OpenStream, ReadTimeoutCancelsStream) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  ExpectRead(sequencer, *mock);
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });
  auto actual = MakeStreamWithReadTimeout(sequencer, std::move(mock),
                                          std::chrono::seconds(1));

  auto read = actual->Read();
  auto timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "Timer");
  auto rs = sequencer.PopFrontWithName();
  EXPECT_EQ(rs.second, "Read");
  timer.first.set_value(true);
  rs.first.set_value(true);
  EXPECT_FALSE(read.get().has_value());
}

TEST(OpenStream, SetReadActiveControlsReadTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  ExpectRead(sequencer, *mock);
  EXPECT_CALL(*mock, Cancel).Times(0);
  auto actual = MakeStreamWithReadTimeout(sequencer, std::move(mock),
                                          std::chrono::seconds(1));

  // Without a pending `Read()` there is nothing to time out.
  actual->SetReadActive(false, 1);
  actual->SetReadActive(true, 2);
  actual->SetReadActive(false, 3);
  EXPECT_TRUE(sequencer.empty());

  auto read = actual->Read();
  auto rs = sequencer.PopFrontWithName();
  EXPECT_EQ(rs.second, "Read");
  EXPECT_TRUE(sequencer.empty());

  // An active `Read()` has a timeout. Repeating the state keeps the timer, but
  // records the sequence, so older updates are ignored.
  actual->SetReadActive(true, 4);
  auto t1 = sequencer.PopFrontWithName();
  EXPECT_EQ(t1.second, "Timer");
  actual->SetReadActive(true, 6);
  EXPECT_TRUE(sequencer.empty());
  actual->SetReadActive(false, 5);
  EXPECT_EQ(sequencer.CancelCount("Timer"), 0);
  actual->SetReadActive(false, 6);
  EXPECT_EQ(sequencer.CancelCount("Timer"), 0);

  // An idle `Read()` has no timeout.
  actual->SetReadActive(false, 7);
  EXPECT_EQ(sequencer.CancelCount("Timer"), 1);
  t1.first.set_value(true);

  // Completing the `Read()` disarms the timer.
  actual->SetReadActive(true, 8);
  auto t2 = sequencer.PopFrontWithName();
  EXPECT_EQ(t2.second, "Timer");
  rs.first.set_value(true);
  EXPECT_EQ(sequencer.CancelCount("Timer"), 1);
  EXPECT_TRUE(read.get().has_value());
  t2.first.set_value(true);

  // The `Read()` is no longer pending.
  actual->SetReadActive(false, 9);
  actual->SetReadActive(true, 10);
  EXPECT_TRUE(sequencer.empty());
}

TEST(OpenStream, SetReadActiveIgnoresZeroSequence) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  ExpectRead(sequencer, *mock);
  EXPECT_CALL(*mock, Cancel).Times(0);
  auto actual = MakeStreamWithReadTimeout(sequencer, std::move(mock),
                                          std::chrono::seconds(1));

  // The stream starts active, so the first `Read()` arms the timer.
  auto read = actual->Read();
  auto timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "Timer");
  auto rs = sequencer.PopFrontWithName();
  EXPECT_EQ(rs.second, "Read");

  actual->SetReadActive(false, 0);
  EXPECT_EQ(sequencer.CancelCount("Timer"), 0);

  rs.first.set_value(true);
  EXPECT_TRUE(read.get().has_value());
  timer.first.set_value(false);
}

TEST(OpenStream, ReadTimerErrorDoesNotCancelStream) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  ExpectRead(sequencer, *mock);
  EXPECT_CALL(*mock, Cancel).Times(0);
  auto actual = MakeStreamWithReadTimeout(sequencer, std::move(mock),
                                          std::chrono::seconds(1));

  auto read = actual->Read();
  auto timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "Timer");
  auto rs = sequencer.PopFrontWithName();
  EXPECT_EQ(rs.second, "Read");

  // The timer fails while it is still armed, as it does when
  // `CompletionQueue::CancelAll()` cancels it.
  EXPECT_EQ(sequencer.CancelCount("Timer"), 0);
  timer.first.set_value(false);

  rs.first.set_value(true);
  EXPECT_TRUE(read.get().has_value());
}

TEST(OpenStream, CancelDisarmsReadTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  ExpectRead(sequencer, *mock);
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });
  auto actual = MakeStreamWithReadTimeout(sequencer, std::move(mock),
                                          std::chrono::seconds(1));

  auto read = actual->Read();
  auto timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "Timer");
  auto rs = sequencer.PopFrontWithName();
  EXPECT_EQ(rs.second, "Read");
  actual->Cancel();
  EXPECT_EQ(sequencer.CancelCount("Timer"), 1);
  timer.first.set_value(false);

  // A cancelled stream does not arm new timers.
  actual->SetReadActive(false, 1);
  actual->SetReadActive(true, 2);
  EXPECT_TRUE(sequencer.empty());
  rs.first.set_value(true);
  EXPECT_FALSE(read.get().has_value());
}

TEST(OpenStream, CancelWhileArmingReadTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  ExpectRead(sequencer, *mock);
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });
  std::shared_ptr<OpenStream> actual;
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillOnce([&] {
    actual->Cancel();
    return sequencer.PushBack("Timer").then(MakeTimerResult);
  });
  actual = std::make_shared<OpenStream>(std::move(mock),
                                        CompletionQueue(std::move(mock_cq)),
                                        std::chrono::seconds(1));

  auto read = actual->Read();
  auto timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "Timer");
  EXPECT_EQ(sequencer.CancelCount("Timer"), 1);
  timer.first.set_value(false);
  auto rs = sequencer.PopFrontWithName();
  EXPECT_EQ(rs.second, "Read");
  rs.first.set_value(true);
  EXPECT_FALSE(read.get().has_value());
}

TEST(OpenStream, ZeroReadTimeoutDisablesReadTimer) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  ExpectRead(sequencer, *mock);
  auto actual = MakeStreamWithReadTimeout(sequencer, std::move(mock),
                                          std::chrono::milliseconds(0));

  auto read = actual->Read();
  auto rs = sequencer.PopFrontWithName();
  EXPECT_EQ(rs.second, "Read");
  EXPECT_TRUE(sequencer.empty());
  rs.first.set_value(true);
  EXPECT_TRUE(read.get().has_value());
}

TEST(OpenStream, ReadTimeoutExpiringInlineCancelsStream) {
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(
        ReadType(google::storage::v2::BidiReadObjectResponse{}));
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillOnce([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::seconds(1));

  EXPECT_FALSE(actual->Read().get().has_value());
}

TEST(OpenStream, ReadPinsSelfWhenInlineTimeoutDropsLastRef) {
  promise<bool> pending_start;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&pending_start] {
    return pending_start.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&pending_start] {
    pending_start.set_value(false);
  });
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadType(std::nullopt));
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillOnce([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  std::shared_ptr<OpenStream> holder = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::seconds(1));
  std::weak_ptr<OpenStream> weak = holder;
  // The inline timeout cancels the stream, which completes `Start()` and drops
  // the last reference held by the test.
  future<void> done = holder->Start().then([&holder](future<bool> f) {
    EXPECT_FALSE(f.get());
    holder.reset();
  });

  OpenStream* raw = holder.get();
  EXPECT_FALSE(raw->Read().get().has_value());
  done.get();
  EXPECT_EQ(holder, nullptr);
  EXPECT_TRUE(weak.expired());
}

TEST(OpenStream, SetReadActivePinsSelfWhenInlineTimeoutDropsLastRef) {
  promise<bool> pending_start;
  promise<ReadType> pending_read;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&pending_start] {
    return pending_start.get_future();
  });
  EXPECT_CALL(*mock, Read).WillOnce([&pending_read] {
    return pending_read.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&pending_start, &pending_read] {
    pending_read.set_value(ReadType(std::nullopt));
    pending_start.set_value(false);
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillOnce([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  std::shared_ptr<OpenStream> holder = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::seconds(1));
  std::weak_ptr<OpenStream> weak = holder;
  future<void> done = holder->Start().then([&holder](future<bool> f) {
    EXPECT_FALSE(f.get());
    holder.reset();
  });

  OpenStream* raw = holder.get();
  // An idle `Read()` does not arm the timer.
  raw->SetReadActive(false, 1);
  future<ReadType> read = raw->Read();
  EXPECT_FALSE(read.is_ready());
  // Activating the parked `Read()` arms the timer, which expires inline. The
  // timeout cancels the stream, which completes `Read()` and `Start()` and
  // drops the last references held outside `ArmReadTimer()`.
  raw->SetReadActive(true, 2);
  EXPECT_FALSE(read.get().has_value());
  done.get();
  EXPECT_EQ(holder, nullptr);
  EXPECT_TRUE(weak.expired());
}

TEST(OpenStream, SetReadActiveUpdatesTimeoutAndRecordsTimedOutDelay) {
  using ::testing::Eq;
  using ::testing::Optional;
  promise<ReadType> pending_read;
  promise<StatusOr<std::chrono::system_clock::time_point>> timer_promise;
  std::chrono::nanoseconds armed_duration{0};

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&pending_read] {
    return pending_read.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&pending_read] {
    pending_read.set_value(ReadType(std::nullopt));
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds d) {
        armed_duration = d;
        return timer_promise.get_future();
      });

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::seconds(120));
  actual->SetReadActive(false, 1);
  future<ReadType> read = actual->Read();
  EXPECT_FALSE(read.is_ready());
  EXPECT_FALSE(actual->ReadTimedOutDelay().has_value());

  // Activate with a dynamic 250ms timeout.
  actual->SetReadActive(true, 2, std::chrono::milliseconds(250));
  EXPECT_EQ(armed_duration, std::chrono::milliseconds(250));
  // Out-of-order lower sequence number must be ignored.
  actual->SetReadActive(false, 1, std::chrono::milliseconds(10));
  EXPECT_FALSE(read.is_ready());

  // Expire the timer and verify `ReadTimedOutDelay()` captures the armed delay.
  timer_promise.set_value(std::chrono::system_clock::now());
  EXPECT_FALSE(read.get().has_value());
  EXPECT_THAT(actual->ReadTimedOutDelay(),
              Optional(Eq(std::chrono::milliseconds(250))));
}

TEST(OpenStream, ManualCancelDoesNotSetReadTimedOutDelay) {
  promise<ReadType> pending_read;
  promise<StatusOr<std::chrono::system_clock::time_point>> timer_promise;

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&pending_read] {
    return pending_read.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&pending_read] {
    pending_read.set_value(ReadType(std::nullopt));
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillOnce(
          [&](std::chrono::nanoseconds) { return timer_promise.get_future(); });

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::seconds(1));
  future<ReadType> read = actual->Read();
  actual->Cancel();
  EXPECT_FALSE(read.get().has_value());
  // Even if the timer resolves afterwards, `ReadTimedOutDelay()` remains empty.
  timer_promise.set_value(std::chrono::system_clock::now());
  EXPECT_FALSE(actual->ReadTimedOutDelay().has_value());
}

TEST(OpenStream, SetReadActiveTransitionsTimeoutBetweenZeroAndPositive) {
  promise<ReadType> pending_read;
  promise<StatusOr<std::chrono::system_clock::time_point>> timer_promise;
  bool timer_cancelled = false;
  std::chrono::nanoseconds armed_duration{0};

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&pending_read] {
    return pending_read.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&pending_read] {
    pending_read.set_value(ReadType(std::nullopt));
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds d) {
        armed_duration = d;
        timer_promise =
            promise<StatusOr<std::chrono::system_clock::time_point>>(
                [&timer_cancelled] { timer_cancelled = true; });
        return timer_promise.get_future();
      });

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::milliseconds(0));
  future<ReadType> read = actual->Read();
  EXPECT_EQ(armed_duration, std::chrono::nanoseconds(0));

  // Transition 0 -> 300ms while already active arms the timer.
  actual->SetReadActive(true, 1, std::chrono::milliseconds(300));
  EXPECT_EQ(armed_duration, std::chrono::milliseconds(300));
  EXPECT_FALSE(timer_cancelled);

  // Transition 300ms -> 0 while already active disarms the timer.
  actual->SetReadActive(true, 2, std::chrono::milliseconds(0));
  EXPECT_TRUE(timer_cancelled);

  actual->Cancel();
  EXPECT_FALSE(read.get().has_value());
}

TEST(OpenStream, PositiveTimeoutUpdatePreservesArmedTimerAndAppliesNextRead) {
  promise<ReadType> read1_promise;
  promise<ReadType> read2_promise;
  promise<StatusOr<std::chrono::system_clock::time_point>> timer1_promise;
  promise<StatusOr<std::chrono::system_clock::time_point>> timer2_promise;
  std::vector<std::chrono::nanoseconds> armed_durations;

  auto mock = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock, Read).WillOnce([&read1_promise] {
      return read1_promise.get_future();
    });
    EXPECT_CALL(*mock, Read).WillOnce([&read2_promise] {
      return read2_promise.get_future();
    });
  }
  EXPECT_CALL(*mock, Cancel).WillOnce([&read2_promise] {
    read2_promise.set_value(ReadType(std::nullopt));
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock_cq, MakeRelativeTimer)
        .WillOnce([&](std::chrono::nanoseconds d) {
          armed_durations.push_back(d);
          return timer1_promise.get_future();
        });
    EXPECT_CALL(*mock_cq, MakeRelativeTimer)
        .WillOnce([&](std::chrono::nanoseconds d) {
          armed_durations.push_back(d);
          return timer2_promise.get_future();
        });
  }

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::milliseconds(250));
  future<ReadType> read1 = actual->Read();
  ASSERT_EQ(armed_durations.size(), 1);
  EXPECT_EQ(armed_durations[0], std::chrono::milliseconds(250));

  // Updating 250ms -> 500ms while already active keeps timer1 armed (does not
  // call MakeRelativeTimer a second time yet).
  actual->SetReadActive(true, 1, std::chrono::milliseconds(500));
  EXPECT_EQ(armed_durations.size(), 1);

  // Complete read1 cleanly; the next Read() must arm with 500ms.
  read1_promise.set_value(google::storage::v2::BidiReadObjectResponse{});
  EXPECT_TRUE(read1.get().has_value());

  future<ReadType> read2 = actual->Read();
  ASSERT_EQ(armed_durations.size(), 2);
  EXPECT_EQ(armed_durations[1], std::chrono::milliseconds(500));

  // Update 500ms -> 900ms while read2 is active, then expire timer2:
  // ReadTimedOutDelay() must report the armed 500ms, not the updated 900ms.
  actual->SetReadActive(true, 2, std::chrono::milliseconds(900));
  EXPECT_EQ(armed_durations.size(), 2);
  timer2_promise.set_value(std::chrono::system_clock::now());
  EXPECT_FALSE(read2.get().has_value());
  EXPECT_THAT(
      actual->ReadTimedOutDelay(),
      ::testing::Optional(::testing::Eq(std::chrono::milliseconds(500))));
}

TEST(OpenStream, NegativeAndOverflowReadTimeoutDisablesTimerAndRecovers) {
  promise<ReadType> pending_read;
  promise<StatusOr<std::chrono::system_clock::time_point>> timer_promise;
  std::chrono::nanoseconds armed_duration{0};

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&pending_read] {
    return pending_read.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&pending_read] {
    pending_read.set_value(ReadType(std::nullopt));
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::CancelledError("test-only", GCP_ERROR_INFO()));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds d) {
        armed_duration = d;
        return timer_promise.get_future();
      });

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::milliseconds(-100));
  future<ReadType> read = actual->Read();
  actual->SetReadActive(true, 1, std::chrono::milliseconds(-50));
  actual->SetReadActive(true, 2, std::chrono::milliseconds::max());
  // Transitioning from an overflowing timeout (`max()`) to a valid positive
  // timeout while active must arm the timer.
  actual->SetReadActive(true, 3, std::chrono::milliseconds(250));
  EXPECT_EQ(armed_duration, std::chrono::milliseconds(250));

  actual->Cancel();
  EXPECT_FALSE(read.get().has_value());
  EXPECT_FALSE(actual->ReadTimedOutDelay().has_value());
}

TEST(OpenStream, FinishDisarmsReadTimerAndIgnoresLateTimeout) {
  promise<ReadType> pending_read;
  promise<StatusOr<std::chrono::system_clock::time_point>> timer_promise;
  bool timer_cancelled = false;

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&pending_read] {
    return pending_read.get_future();
  });
  EXPECT_CALL(*mock, Cancel).Times(0);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(
        internal::UnavailableError("write failed", GCP_ERROR_INFO()));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds) {
        timer_promise =
            promise<StatusOr<std::chrono::system_clock::time_point>>(
                [&timer_cancelled] { timer_cancelled = true; });
        return timer_promise.get_future();
      });

  auto actual = std::make_shared<OpenStream>(
      std::move(mock), CompletionQueue(std::move(mock_cq)),
      std::chrono::milliseconds(250));
  future<ReadType> read = actual->Read();

  // Simulates a Write() failure invoking Finish() while Read() is still
  // draining. Finish() must disarm the timer and never record a bogus timeout.
  future<Status> finished = actual->Finish();
  EXPECT_TRUE(timer_cancelled);
  timer_promise.set_value(std::chrono::system_clock::now());
  EXPECT_FALSE(actual->ReadTimedOutDelay().has_value());

  pending_read.set_value(ReadType(std::nullopt));
  EXPECT_FALSE(read.get().has_value());
  EXPECT_THAT(finished.get(), StatusIs(StatusCode::kUnavailable));
  EXPECT_FALSE(actual->ReadTimedOutDelay().has_value());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

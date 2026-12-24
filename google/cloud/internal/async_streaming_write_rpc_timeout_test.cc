// Copyright 2023 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/internal/async_streaming_write_rpc_timeout.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/mock_async_streaming_write_rpc.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <chrono>
#include <memory>
#include <string>
#include <utility>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::testing::_;
using ::testing::ElementsAreArray;
using ::testing::Return;

using MockStream =
    google::cloud::testing_util::MockAsyncStreamingWriteRpc<int, std::string>;
using TestedStream = AsyncStreamingWriteRpcTimeout<int, std::string>;

StatusOr<std::chrono::system_clock::time_point> CancelledTimer() {
  return internal::CancelledError("test-only", GCP_ERROR_INFO());
}

StatusOr<std::chrono::system_clock::time_point> MakeTimerStatus(
    future<bool> f) {
  if (!f.get()) return CancelledTimer();
  return make_status_or(std::chrono::system_clock::now());
}

auto constexpr kStartTimeout = std::chrono::milliseconds(1234);
auto constexpr kWriteTimeout = std::chrono::milliseconds(2345);

TEST(AsyncStreamingWriteRpcTimeout, Cancel) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  uut.Cancel();
}

TEST(AsyncStreamingWriteRpcTimeout, StartSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  auto result = uut.Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "Start");
  start.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(result.get());
}

TEST(AsyncStreamingWriteRpcTimeout, StartTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  auto result = uut.Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "Start");
  timer.first.set_value(true);
  start.first.set_value(true);
  EXPECT_FALSE(result.get());
}

TEST(AsyncStreamingWriteRpcTimeout, WriteSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Write(42, _)).WillOnce([&] {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  auto result = uut.Write(42, grpc::WriteOptions{});
  auto timer = sequencer.PopFrontWithName();
  auto write = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(write.second, "Write");
  write.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(result.get());
}

TEST(AsyncStreamingWriteRpcTimeout, WriteTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Write(42, _)).WillOnce([&] {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  auto result = uut.Write(42, grpc::WriteOptions{});
  auto timer = sequencer.PopFrontWithName();
  auto write = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(write.second, "Write");
  timer.first.set_value(true);
  write.first.set_value(true);
  EXPECT_FALSE(result.get());
}

TEST(AsyncStreamingWriteRpcTimeout, WritesDoneSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, WritesDone).WillOnce([&] {
    return sequencer.PushBack("WritesDone");
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  auto result = uut.WritesDone();
  auto timer = sequencer.PopFrontWithName();
  auto done = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(done.second, "WritesDone");
  done.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(result.get());
}

TEST(AsyncStreamingWriteRpcTimeout, WritesDoneTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, WritesDone).WillOnce([&] {
    return sequencer.PushBack("WritesDone");
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  auto result = uut.WritesDone();
  auto timer = sequencer.PopFrontWithName();
  auto done = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(done.second, "WritesDone");
  timer.first.set_value(true);
  done.first.set_value(true);
  EXPECT_FALSE(result.get());
}

TEST(AsyncStreamingWriteRpcTimeout, Finish) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then(
        [](auto f) -> StatusOr<std::string> {
          if (!f.get())
            return internal::DataLossError("uh oh", GCP_ERROR_INFO());
          return std::string{"42"};
        });
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  auto result = uut.Finish();
  auto finish = sequencer.PopFrontWithName();
  ASSERT_THAT(finish.second, "Finish");
  finish.first.set_value(true);
  ASSERT_THAT(result.get(), IsOkAndHolds("42"));
}

TEST(AsyncStreamingWriteRpcTimeout, GetRequestMetadata) {
  auto const expected =
      RpcMetadata{{{"k1", "v1"}, {"k2", "v2"}}, {{"t1", "tv1"}}};
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, GetRequestMetadata).WillOnce(Return(expected));

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kWriteTimeout, std::move(mock));
  auto const actual = uut.GetRequestMetadata();
  EXPECT_THAT(actual.headers, ElementsAreArray(expected.headers));
  EXPECT_THAT(actual.trailers, ElementsAreArray(expected.trailers));
}

TEST(AsyncStreamingWriteRpcTimeout, OnStallFiresOnceAfterFinish) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Write(42, _)).WillOnce([&] {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Cancel).Times(2);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto) -> StatusOr<std::string> {
      return internal::CancelledError("stalled", GCP_ERROR_INFO());
    });
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  int stall_calls = 0;
  auto uut = std::make_unique<TestedStream>(
      CompletionQueue(mock_cq), kStartTimeout, kWriteTimeout, std::move(mock),
      [&stall_calls] { ++stall_calls; });
  auto write_result = uut->Write(42, grpc::WriteOptions{});
  auto timer = sequencer.PopFrontWithName();
  auto write = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(write.second, "Write");
  timer.first.set_value(true);
  write.first.set_value(true);
  EXPECT_FALSE(write_result.get());
  EXPECT_EQ(stall_calls, 0);

  uut->Cancel();
  auto finish_result = uut->Finish();
  uut.reset();
  EXPECT_EQ(stall_calls, 0);

  auto finish = sequencer.PopFrontWithName();
  ASSERT_THAT(finish.second, "Finish");
  finish.first.set_value(true);
  EXPECT_EQ(finish_result.get().status().code(), StatusCode::kCancelled);
  EXPECT_EQ(stall_calls, 1);
}

TEST(AsyncStreamingWriteRpcTimeout, OnStallSuppressedByCancel) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*mock, Cancel).Times(2);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(StatusOr<std::string>("ok"));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  auto sentinel = std::make_shared<int>(1);
  std::weak_ptr<int> weak_sentinel = sentinel;
  int stall_calls = 0;
  TestedStream uut(CompletionQueue(mock_cq), kStartTimeout, kWriteTimeout,
                   std::move(mock), [s = std::move(sentinel), &stall_calls] {
                     (void)s;
                     ++stall_calls;
                   });
  auto start_result = uut.Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  uut.Cancel();
  EXPECT_TRUE(weak_sentinel.expired());
  timer.first.set_value(true);
  start.first.set_value(true);
  EXPECT_FALSE(start_result.get());
  EXPECT_THAT(uut.Finish().get(), IsOkAndHolds("ok"));
  EXPECT_EQ(stall_calls, 0);
}

TEST(AsyncStreamingWriteRpcTimeout, OnStallNotCalledOnSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Write(42, _)).WillOnce([&] {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(StatusOr<std::string>("ok"));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  auto sentinel = std::make_shared<int>(1);
  std::weak_ptr<int> weak_sentinel = sentinel;
  int stall_calls = 0;
  TestedStream uut(CompletionQueue(mock_cq), kStartTimeout, kWriteTimeout,
                   std::move(mock), [s = std::move(sentinel), &stall_calls] {
                     (void)s;
                     ++stall_calls;
                   });
  auto write_result = uut.Write(42, grpc::WriteOptions{});
  auto timer = sequencer.PopFrontWithName();
  auto write = sequencer.PopFrontWithName();
  write.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(write_result.get());
  EXPECT_FALSE(weak_sentinel.expired());
  EXPECT_THAT(uut.Finish().get(), IsOkAndHolds("ok"));
  EXPECT_TRUE(weak_sentinel.expired());
  EXPECT_EQ(stall_calls, 0);
}

TEST(AsyncStreamingWriteRpcTimeout, NonPositiveTimeoutDisablesWatchdog) {
  for (auto timeout :
       {std::chrono::milliseconds(0), std::chrono::milliseconds(-1)}) {
    SCOPED_TRACE(timeout.count());
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Cancel).Times(0);

    auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
    EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

    TestedStream uut(CompletionQueue(mock_cq), timeout, timeout,
                     std::move(mock));
    EXPECT_TRUE(uut.Start().get());
  }
}

TEST(AsyncStreamingWriteRpcTimeout,
     StalledWriteWithOkFinishReturnsErrorAndRecordsStall) {
  for (bool const with_callback : {false, true}) {
    SCOPED_TRACE(with_callback ? "with_callback" : "without_callback");
    AsyncSequencer<bool> sequencer;
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Write(42, _)).WillOnce([&] {
      return sequencer.PushBack("Write");
    });
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([] {
      return make_ready_future(StatusOr<std::string>("ok"));
    });

    auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
    EXPECT_CALL(*mock_cq,
                MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
        .WillOnce([&](auto) {
          return sequencer.PushBack("Timer").then(MakeTimerStatus);
        });

    int stall_calls = 0;
    std::unique_ptr<TestedStream> uut =
        with_callback
            ? std::make_unique<TestedStream>(
                  CompletionQueue(mock_cq), kStartTimeout, kWriteTimeout,
                  std::move(mock), [&stall_calls] { ++stall_calls; })
            : std::make_unique<TestedStream>(CompletionQueue(mock_cq),
                                             kStartTimeout, kWriteTimeout,
                                             std::move(mock));
    future<bool> write_result = uut->Write(42, grpc::WriteOptions{});
    auto timer = sequencer.PopFrontWithName();
    auto write = sequencer.PopFrontWithName();
    ASSERT_EQ(timer.second, "Timer");
    ASSERT_EQ(write.second, "Write");
    timer.first.set_value(true);
    write.first.set_value(true);
    EXPECT_FALSE(write_result.get());

    EXPECT_THAT(uut->Finish().get(),
                ::google::cloud::testing_util::StatusIs(
                    StatusCode::kDeadlineExceeded,
                    ::testing::HasSubstr("write timed out")));
    EXPECT_EQ(stall_calls, with_callback ? 1 : 0);
  }
}

TEST(AsyncStreamingWriteRpcTimeout,
     StalledWriteWithPreservedOkFinishReturnsResponseAndRecordsStall) {
  auto const preserve_non_empty = [](std::string const& r) {
    return !r.empty();
  };
  for (std::string const& response :
       {std::string("finalized"), std::string()}) {
    for (bool const with_callback : {false, true}) {
      SCOPED_TRACE(response + (with_callback ? "_with_cb" : "_no_cb"));
      AsyncSequencer<bool> sequencer;
      auto mock = std::make_unique<MockStream>();
      EXPECT_CALL(*mock, Write(42, _)).WillOnce([&] {
        return sequencer.PushBack("Write");
      });
      EXPECT_CALL(*mock, Cancel).Times(1);
      EXPECT_CALL(*mock, Finish).WillOnce([response] {
        return make_ready_future(StatusOr<std::string>(response));
      });

      auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
      EXPECT_CALL(*mock_cq,
                  MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
          .WillOnce([&](auto) {
            return sequencer.PushBack("Timer").then(MakeTimerStatus);
          });

      int stall_calls = 0;
      std::function<void()> on_stall;
      if (with_callback) {
        on_stall = [&stall_calls] { ++stall_calls; };
      }
      TestedStream uut(CompletionQueue(mock_cq), kStartTimeout, kWriteTimeout,
                       std::move(mock), std::move(on_stall),
                       preserve_non_empty);
      future<bool> write_result = uut.Write(42, grpc::WriteOptions{});
      auto timer = sequencer.PopFrontWithName();
      auto write = sequencer.PopFrontWithName();
      ASSERT_EQ(timer.second, "Timer");
      ASSERT_EQ(write.second, "Write");
      timer.first.set_value(true);
      write.first.set_value(true);
      EXPECT_FALSE(write_result.get());

      StatusOr<std::string> actual = uut.Finish().get();
      if (!response.empty()) {
        EXPECT_THAT(actual, IsOkAndHolds(response));
      } else {
        EXPECT_THAT(actual, ::google::cloud::testing_util::StatusIs(
                                StatusCode::kDeadlineExceeded,
                                ::testing::HasSubstr("write timed out")));
      }
      EXPECT_EQ(stall_calls, with_callback ? 1 : 0);
    }
  }
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

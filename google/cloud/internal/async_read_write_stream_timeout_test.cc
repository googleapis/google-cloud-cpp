// Copyright 2024 Google LLC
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

#include "google/cloud/internal/async_read_write_stream_timeout.h"
#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::testing::_;
using ::testing::ElementsAreArray;
using ::testing::Optional;
using ::testing::Return;

using MockStream =
    google::cloud::mocks::MockAsyncStreamingReadWriteRpc<int, std::string>;
using TestedStream = AsyncStreamingReadWriteRpcTimeout<int, std::string>;

StatusOr<std::chrono::system_clock::time_point> CancelledTimer() {
  return internal::CancelledError("test-only", GCP_ERROR_INFO());
}

StatusOr<std::chrono::system_clock::time_point> MakeTimerStatus(
    future<bool> f) {
  if (!f.get()) return CancelledTimer();
  return make_status_or(std::chrono::system_clock::now());
}

auto constexpr kStartTimeout = std::chrono::milliseconds(1234);
auto constexpr kReadTimeout = std::chrono::milliseconds(2345);
auto constexpr kWriteTimeout = std::chrono::milliseconds(3456);

TEST(AsyncStreamingReadWriteRpcTimeout, Cancel) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  uut.Cancel();
}

TEST(AsyncStreamingReadWriteRpcTimeout, StartSuccess) {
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

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "Start");
  start.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, StartTimeout) {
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

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "Start");
  timer.first.set_value(true);
  start.first.set_value(true);
  EXPECT_FALSE(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, StartWithCorkedInitialMetadataSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, StartWithCorkedInitialMetadata).WillOnce([&] {
    return sequencer.PushBack("StartWithCorkedInitialMetadata");
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.StartWithCorkedInitialMetadata();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "StartWithCorkedInitialMetadata");
  start.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, StartWithCorkedInitialMetadataTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, StartWithCorkedInitialMetadata).WillOnce([&] {
    return sequencer.PushBack("StartWithCorkedInitialMetadata");
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.StartWithCorkedInitialMetadata();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "StartWithCorkedInitialMetadata");
  timer.first.set_value(true);
  start.first.set_value(true);
  EXPECT_FALSE(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, ReadSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::make_optional(std::string("42")); });
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.Read();
  auto timer = sequencer.PopFrontWithName();
  auto read = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(read.second, "Read");
  read.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_THAT(result.get(), Optional(std::string("42")));
}

TEST(AsyncStreamingReadWriteRpcTimeout, ReadTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::make_optional(std::string("42")); });
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.Read();
  auto timer = sequencer.PopFrontWithName();
  auto read = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(read.second, "Read");
  timer.first.set_value(true);
  read.first.set_value(true);
  EXPECT_EQ(result.get(), std::optional<std::string>{});
}

TEST(AsyncStreamingReadWriteRpcTimeout, WriteSuccess) {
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

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.Write(42, grpc::WriteOptions{});
  auto timer = sequencer.PopFrontWithName();
  auto write = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(write.second, "Write");
  write.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, WriteTimeout) {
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

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.Write(42, grpc::WriteOptions{});
  auto timer = sequencer.PopFrontWithName();
  auto write = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(write.second, "Write");
  timer.first.set_value(true);
  write.first.set_value(true);
  EXPECT_FALSE(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, WritesDoneSuccess) {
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

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.WritesDone();
  auto timer = sequencer.PopFrontWithName();
  auto done = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(done.second, "WritesDone");
  done.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, WritesDoneTimeout) {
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

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.WritesDone();
  auto timer = sequencer.PopFrontWithName();
  auto done = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(done.second, "WritesDone");
  timer.first.set_value(true);
  done.first.set_value(true);
  EXPECT_FALSE(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, Finish) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return internal::DataLossError("uh oh", GCP_ERROR_INFO());
    });
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto result = uut.Finish();
  auto finish = sequencer.PopFrontWithName();
  ASSERT_THAT(finish.second, "Finish");
  finish.first.set_value(true);
  EXPECT_STATUS_OK(result.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, GetRequestMetadata) {
  auto const expected =
      RpcMetadata{{{"k1", "v1"}, {"k2", "v2"}}, {{"t1", "tv1"}}};
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, GetRequestMetadata).WillOnce(Return(expected));

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));
  auto const actual = uut.GetRequestMetadata();
  EXPECT_THAT(actual.headers, ElementsAreArray(expected.headers));
  EXPECT_THAT(actual.trailers, ElementsAreArray(expected.trailers));
}

TEST(AsyncStreamingReadWriteRpcTimeout, CancelCancelsActiveWatchdogs) {
  auto mock = std::make_unique<MockStream>();
  promise<std::optional<std::string>> read_promise;
  promise<bool> write_promise;
  EXPECT_CALL(*mock, Read).WillOnce([&read_promise] {
    return read_promise.get_future();
  });
  EXPECT_CALL(*mock, Write(42, _)).WillOnce([&write_promise] {
    return write_promise.get_future();
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  bool read_timer_cancelled = false;
  bool write_timer_cancelled = false;
  promise<StatusOr<std::chrono::system_clock::time_point>> read_timer_promise(
      [&read_timer_cancelled] { read_timer_cancelled = true; });
  promise<StatusOr<std::chrono::system_clock::time_point>> write_timer_promise(
      [&write_timer_cancelled] { write_timer_cancelled = true; });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&read_timer_promise](std::chrono::nanoseconds) {
        return read_timer_promise.get_future();
      });
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&write_timer_promise](std::chrono::nanoseconds) {
        return write_timer_promise.get_future();
      });

  CompletionQueue cq(mock_cq);
  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));

  future<std::optional<std::string>> read_future = uut.Read();
  future<bool> write_future = uut.Write(42, grpc::WriteOptions{});
  EXPECT_FALSE(read_timer_cancelled);
  EXPECT_FALSE(write_timer_cancelled);

  uut.Cancel();
  EXPECT_TRUE(read_timer_cancelled);
  EXPECT_TRUE(write_timer_cancelled);

  read_timer_promise.set_value(CancelledTimer());
  write_timer_promise.set_value(CancelledTimer());
  read_promise.set_value(std::nullopt);
  write_promise.set_value(false);
  EXPECT_EQ(read_future.get(), std::nullopt);
  EXPECT_FALSE(write_future.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, DestructorCancelsActiveWatchdogs) {
  auto mock = std::make_unique<MockStream>();
  promise<std::optional<std::string>> read_promise;
  EXPECT_CALL(*mock, Read).WillOnce([&read_promise] {
    return read_promise.get_future();
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  bool read_timer_cancelled = false;
  promise<StatusOr<std::chrono::system_clock::time_point>> read_timer_promise(
      [&read_timer_cancelled] { read_timer_cancelled = true; });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&read_timer_promise](std::chrono::nanoseconds) {
        return read_timer_promise.get_future();
      });

  CompletionQueue cq(mock_cq);
  future<std::optional<std::string>> read_future;
  {
    TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                     std::move(mock));
    read_future = uut.Read();
    EXPECT_FALSE(read_timer_cancelled);
  }
  EXPECT_TRUE(read_timer_cancelled);

  read_timer_promise.set_value(CancelledTimer());
  read_promise.set_value(std::nullopt);
  EXPECT_EQ(read_future.get(), std::nullopt);
}

TEST(AsyncStreamingReadWriteRpcTimeout,
     DestructorCancelsWatchdogsAndAllowsChildCompletion) {
  auto mock = std::make_unique<MockStream>();
  promise<bool> start_promise;
  promise<bool> writes_done_promise;
  EXPECT_CALL(*mock, Start).WillOnce([&start_promise] {
    return start_promise.get_future();
  });
  EXPECT_CALL(*mock, WritesDone).WillOnce([&writes_done_promise] {
    return writes_done_promise.get_future();
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  bool start_timer_cancelled = false;
  bool writes_done_timer_cancelled = false;
  promise<StatusOr<std::chrono::system_clock::time_point>> start_timer_promise(
      [&start_timer_cancelled] { start_timer_cancelled = true; });
  promise<StatusOr<std::chrono::system_clock::time_point>>
      writes_done_timer_promise([&writes_done_timer_cancelled] {
        writes_done_timer_cancelled = true;
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&start_timer_promise](std::chrono::nanoseconds) {
        return start_timer_promise.get_future();
      });
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&writes_done_timer_promise](std::chrono::nanoseconds) {
        return writes_done_timer_promise.get_future();
      });

  CompletionQueue cq(mock_cq);
  future<bool> start_future;
  future<bool> writes_done_future;
  {
    TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                     std::move(mock));
    start_future = uut.Start();
    writes_done_future = uut.WritesDone();
    EXPECT_FALSE(start_timer_cancelled);
    EXPECT_FALSE(writes_done_timer_cancelled);
  }
  EXPECT_TRUE(start_timer_cancelled);
  EXPECT_TRUE(writes_done_timer_cancelled);

  start_promise.set_value(false);
  writes_done_promise.set_value(false);
  start_timer_promise.set_value(CancelledTimer());
  writes_done_timer_promise.set_value(CancelledTimer());
  EXPECT_FALSE(start_future.get());
  EXPECT_FALSE(writes_done_future.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout,
     StartWithCorkedInitialMetadataCancelCancelsWatchdog) {
  auto mock = std::make_unique<MockStream>();
  promise<bool> start_promise;
  EXPECT_CALL(*mock, StartWithCorkedInitialMetadata).WillOnce([&start_promise] {
    return start_promise.get_future();
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  bool start_timer_cancelled = false;
  promise<StatusOr<std::chrono::system_clock::time_point>> start_timer_promise(
      [&start_timer_cancelled] { start_timer_cancelled = true; });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&start_timer_promise](std::chrono::nanoseconds) {
        return start_timer_promise.get_future();
      });

  CompletionQueue cq(mock_cq);
  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));

  future<bool> start_future = uut.StartWithCorkedInitialMetadata();
  EXPECT_FALSE(start_timer_cancelled);

  uut.Cancel();
  EXPECT_TRUE(start_timer_cancelled);

  start_timer_promise.set_value(CancelledTimer());
  start_promise.set_value(false);
  EXPECT_FALSE(start_future.get());
}

TEST(AsyncStreamingReadWriteRpcTimeout,
     InlineTimerCompletionDuringCancelAndOpCompletion) {
  auto mock = std::make_unique<MockStream>();
  promise<std::optional<std::string>> read1_promise;
  promise<std::optional<std::string>> read2_promise;
  EXPECT_CALL(*mock, Read)
      .WillOnce([&read1_promise] { return read1_promise.get_future(); })
      .WillOnce([&read2_promise] { return read2_promise.get_future(); });
  EXPECT_CALL(*mock, Cancel).Times(1);

  bool timer1_cancelled = false;
  bool timer2_cancelled = false;
  using TimerPromise = promise<StatusOr<std::chrono::system_clock::time_point>>;
  std::optional<TimerPromise> timer1_promise;
  timer1_promise.emplace([&timer1_cancelled, &timer1_promise] {
    timer1_cancelled = true;
    timer1_promise->set_value(CancelledTimer());
  });
  std::optional<TimerPromise> timer2_promise;
  timer2_promise.emplace([&timer2_cancelled, &timer2_promise] {
    timer2_cancelled = true;
    timer2_promise->set_value(CancelledTimer());
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&timer1_promise](std::chrono::nanoseconds) {
        return timer1_promise->get_future();
      })
      .WillOnce([&timer2_promise](std::chrono::nanoseconds) {
        return timer2_promise->get_future();
      });

  CompletionQueue cq(mock_cq);
  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));

  // Normal Read() completion cancels timer1 and completes it inline.
  future<std::optional<std::string>> read1 = uut.Read();
  read1_promise.set_value(std::string("payload"));
  EXPECT_TRUE(timer1_cancelled);
  EXPECT_THAT(read1.get(), Optional(std::string("payload")));

  // Cancel() cancels timer2 and completes it inline without deadlocking.
  future<std::optional<std::string>> read2 = uut.Read();
  uut.Cancel();
  EXPECT_TRUE(timer2_cancelled);
  read2_promise.set_value(std::nullopt);
  EXPECT_EQ(read2.get(), std::nullopt);
}

TEST(AsyncStreamingReadWriteRpcTimeout,
     CancelWhileArmingWatchdogCancelsNewTimer) {
  auto mock = std::make_unique<MockStream>();
  promise<std::optional<std::string>> read_promise;
  EXPECT_CALL(*mock, Read).WillOnce([&read_promise] {
    return read_promise.get_future();
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  bool read_timer_cancelled = false;
  promise<StatusOr<std::chrono::system_clock::time_point>> read_timer_promise(
      [&read_timer_cancelled] { read_timer_cancelled = true; });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  CompletionQueue cq(mock_cq);
  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));

  // Simulate Cancel() racing between CreateWatchdog()'s pre-check and inserting
  // the new timer into `active_timers`.
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&uut, &read_timer_promise](std::chrono::nanoseconds) {
        uut.Cancel();
        return read_timer_promise.get_future();
      });

  future<std::optional<std::string>> read_future = uut.Read();
  EXPECT_TRUE(read_timer_cancelled);

  read_timer_promise.set_value(CancelledTimer());
  read_promise.set_value(std::nullopt);
  EXPECT_EQ(read_future.get(), std::nullopt);
}

TEST(AsyncStreamingReadWriteRpcTimeout, OperationsAfterCancelDoNotArmTimers) {
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(false); });
  EXPECT_CALL(*mock, StartWithCorkedInitialMetadata).WillOnce([] {
    return make_ready_future(false);
  });
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(std::optional<std::string>{});
  });
  EXPECT_CALL(*mock, Write(42, _)).WillOnce([] {
    return make_ready_future(false);
  });
  EXPECT_CALL(*mock, WritesDone).WillOnce([] {
    return make_ready_future(false);
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);
  TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                   std::move(mock));

  uut.Cancel();
  EXPECT_FALSE(uut.Start().get());
  EXPECT_FALSE(uut.StartWithCorkedInitialMetadata().get());
  EXPECT_EQ(uut.Read().get(), std::nullopt);
  EXPECT_FALSE(uut.Write(42, grpc::WriteOptions{}).get());
  EXPECT_FALSE(uut.WritesDone().get());
}

TEST(AsyncStreamingReadWriteRpcTimeout, CancelHandlesReentrantDestruction) {
  auto mock = std::make_unique<MockStream>();
  promise<std::optional<std::string>> read_promise;
  EXPECT_CALL(*mock, Read).WillOnce([&read_promise] {
    return read_promise.get_future();
  });

  bool uut_destroyed = false;
  bool child_cancelled_after_destruction = false;
  EXPECT_CALL(*mock, Cancel)
      .WillOnce([&uut_destroyed, &child_cancelled_after_destruction] {
        child_cancelled_after_destruction = uut_destroyed;
      });

  using TimerPromise = promise<StatusOr<std::chrono::system_clock::time_point>>;
  std::optional<TimerPromise> timer_promise;
  timer_promise.emplace([&read_promise, &timer_promise] {
    // Child op completes while CancelWatchdogs() is cancelling the timer;
    // Read()'s continuation attaches to `wd.expired` and releases `self`.
    read_promise.set_value(std::nullopt);
    // Completing the timer inline then invokes the caller's continuation, which
    // destroys `uut` before CancelWatchdogs() returns.
    timer_promise->set_value(CancelledTimer());
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&timer_promise](std::chrono::nanoseconds) {
        return timer_promise->get_future();
      });

  CompletionQueue cq(mock_cq);
  auto uut = std::make_unique<TestedStream>(cq, kStartTimeout, kReadTimeout,
                                            kWriteTimeout, std::move(mock));

  future<std::optional<std::string>> read_future = uut->Read().then(
      [&uut, &uut_destroyed](future<std::optional<std::string>> f) {
        uut.reset();
        uut_destroyed = true;
        return f.get();
      });

  uut->Cancel();
  EXPECT_TRUE(uut_destroyed);
  EXPECT_TRUE(child_cancelled_after_destruction);
  EXPECT_EQ(read_future.get(), std::nullopt);
}

TEST(AsyncStreamingReadWriteRpcTimeout, NonPositiveTimeoutsDoNotArmTimers) {
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(true); });
  EXPECT_CALL(*mock, StartWithCorkedInitialMetadata).WillOnce([] {
    return make_ready_future(true);
  });
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(std::make_optional(std::string("ok")));
  });
  EXPECT_CALL(*mock, Write(42, _)).WillOnce([] {
    return make_ready_future(true);
  });
  EXPECT_CALL(*mock, WritesDone).WillOnce([] {
    return make_ready_future(true);
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);
  TestedStream uut(cq, std::chrono::milliseconds(0),
                   std::chrono::milliseconds(-1), std::chrono::milliseconds(0),
                   std::move(mock));

  EXPECT_TRUE(uut.Start().get());
  EXPECT_TRUE(uut.StartWithCorkedInitialMetadata().get());
  EXPECT_THAT(uut.Read().get(), Optional(std::string("ok")));
  EXPECT_TRUE(uut.Write(42, grpc::WriteOptions{}).get());
  EXPECT_TRUE(uut.WritesDone().get());
}

TEST(AsyncStreamingReadWriteRpcTimeout,
     ConcurrentCancelAndCompletionIsThreadSafe) {
  struct ThreadSafeTimer {
    std::mutex mu;
    bool completed = false;
    std::optional<promise<StatusOr<std::chrono::system_clock::time_point>>> p;

    future<StatusOr<std::chrono::system_clock::time_point>> Create() {
      p.emplace([this] { Complete(); });
      return p->get_future();
    }

    bool IsCompleted() {
      std::lock_guard<std::mutex> lk(mu);
      return completed;
    }

    void Complete() {
      promise<StatusOr<std::chrono::system_clock::time_point>> local(
          null_promise_t{});
      {
        std::lock_guard<std::mutex> lk(mu);
        if (completed || !p) return;
        completed = true;
        local = std::move(*p);
        p.reset();
      }
      local.set_value(CancelledTimer());
    }
  };

  for (int i = 0; i < 50; ++i) {
    auto mock = std::make_unique<MockStream>();
    promise<std::optional<std::string>> read_promise;
    promise<bool> write_promise;
    EXPECT_CALL(*mock, Read).WillOnce([&read_promise] {
      return read_promise.get_future();
    });
    EXPECT_CALL(*mock, Write(42, _)).WillOnce([&write_promise] {
      return write_promise.get_future();
    });
    EXPECT_CALL(*mock, Cancel).Times(1);

    ThreadSafeTimer read_timer;
    ThreadSafeTimer write_timer;
    auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
    EXPECT_CALL(*mock_cq,
                MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
        .WillOnce([&read_timer](std::chrono::nanoseconds) {
          return read_timer.Create();
        });
    EXPECT_CALL(*mock_cq,
                MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
        .WillOnce([&write_timer](std::chrono::nanoseconds) {
          return write_timer.Create();
        });

    CompletionQueue cq(mock_cq);
    TestedStream uut(cq, kStartTimeout, kReadTimeout, kWriteTimeout,
                     std::move(mock));

    future<std::optional<std::string>> read_future = uut.Read();
    future<bool> write_future = uut.Write(42, grpc::WriteOptions{});

    std::thread cancel_thread([&uut] { uut.Cancel(); });
    std::thread complete_thread([&read_promise, &write_promise] {
      read_promise.set_value(std::nullopt);
      write_promise.set_value(false);
    });
    cancel_thread.join();
    complete_thread.join();

    EXPECT_TRUE(read_timer.IsCompleted());
    EXPECT_TRUE(write_timer.IsCompleted());
    if (!read_timer.IsCompleted()) read_timer.Complete();
    if (!write_timer.IsCompleted()) write_timer.Complete();
    EXPECT_EQ(read_future.get(), std::nullopt);
    EXPECT_FALSE(write_future.get());
  }
}

TEST(AsyncStreamingReadWriteRpcTimeout,
     OnStallFiresOnceAfterFinishForConcurrentTimeouts) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::optional<std::string>{}; });
  });
  EXPECT_CALL(*mock, Write(42, _)).WillOnce([&] {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Cancel).Times(::testing::AtLeast(1));
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto) {
      return internal::CancelledError("stalled", GCP_ERROR_INFO());
    });
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("ReadTimer").then(MakeTimerStatus);
      });
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("WriteTimer").then(MakeTimerStatus);
      });

  int stall_calls = 0;
  auto uut = std::make_unique<TestedStream>(
      CompletionQueue(mock_cq), kStartTimeout, kReadTimeout, kWriteTimeout,
      std::move(mock), [&stall_calls] { ++stall_calls; });

  auto read_result = uut->Read();
  auto read_timer = sequencer.PopFrontWithName();
  auto read = sequencer.PopFrontWithName();
  auto write_result = uut->Write(42, grpc::WriteOptions{});
  auto write_timer = sequencer.PopFrontWithName();
  auto write = sequencer.PopFrontWithName();
  ASSERT_THAT(read_timer.second, "ReadTimer");
  ASSERT_THAT(write_timer.second, "WriteTimer");

  read_timer.first.set_value(true);
  write_timer.first.set_value(true);
  read.first.set_value(true);
  write.first.set_value(true);
  EXPECT_FALSE(read_result.get().has_value());
  EXPECT_FALSE(write_result.get());
  EXPECT_EQ(stall_calls, 0);

  // Explicit Cancel() and destruction after stall do not suppress `on_stall`.
  uut->Cancel();
  auto finish_result = uut->Finish();
  uut.reset();
  EXPECT_EQ(stall_calls, 0);

  auto finish = sequencer.PopFrontWithName();
  ASSERT_THAT(finish.second, "Finish");
  finish.first.set_value(true);
  EXPECT_EQ(finish_result.get().code(), StatusCode::kCancelled);
  EXPECT_EQ(stall_calls, 1);
}

TEST(AsyncStreamingReadWriteRpcTimeout, OnStallSuppressedByCancel) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*mock, Cancel).Times(::testing::AtLeast(1));
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("StartTimer").then(MakeTimerStatus);
      });

  auto sentinel = std::make_shared<int>(1);
  std::weak_ptr<int> weak_sentinel = sentinel;
  int stall_calls = 0;
  TestedStream uut(CompletionQueue(mock_cq), kStartTimeout, kReadTimeout,
                   kWriteTimeout, std::move(mock),
                   [s = std::move(sentinel), &stall_calls] {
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
  EXPECT_STATUS_OK(uut.Finish().get());
  EXPECT_EQ(stall_calls, 0);
}

TEST(AsyncStreamingReadWriteRpcTimeout, OnStallNotCalledOnSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("StartTimer").then(MakeTimerStatus);
      });

  auto sentinel = std::make_shared<int>(1);
  std::weak_ptr<int> weak_sentinel = sentinel;
  int stall_calls = 0;
  TestedStream uut(CompletionQueue(mock_cq), kStartTimeout, kReadTimeout,
                   kWriteTimeout, std::move(mock),
                   [s = std::move(sentinel), &stall_calls] {
                     (void)s;
                     ++stall_calls;
                   });
  auto start_result = uut.Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  start.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(start_result.get());
  EXPECT_FALSE(weak_sentinel.expired());
  EXPECT_STATUS_OK(uut.Finish().get());
  EXPECT_TRUE(weak_sentinel.expired());
  EXPECT_EQ(stall_calls, 0);
}

TEST(AsyncStreamingReadWriteRpcTimeout, ReadTimeoutFinishStatusHandling) {
  struct Case {
    char const* name;
    bool cancel_before_timer;
    bool has_response;
    Status finish_status;
    StatusCode expected_code;
    char const* expected_substr;
    bool expect_stall;
  };
  for (Case const& tc : {
           Case{"discarded_ok", false, true, Status{},
                StatusCode::kDeadlineExceeded, "read timed out", true},
           Case{"empty_ok", false, false, Status{}, StatusCode::kOk, "", true},
           Case{"discarded_data_loss", false, true,
                Status(StatusCode::kDataLoss, "corrupt"), StatusCode::kDataLoss,
                "corrupt", true},
           Case{"cancel_before_timer_with_data", true, true, Status{},
                StatusCode::kOk, "", false},
       }) {
    for (bool const with_callback : {false, true}) {
      SCOPED_TRACE(std::string(tc.name) +
                   (with_callback ? "_with_cb" : "_no_cb"));
      AsyncSequencer<bool> sequencer;
      auto mock = std::make_unique<MockStream>();
      EXPECT_CALL(*mock, Read).WillOnce([&sequencer, has = tc.has_response] {
        return sequencer.PushBack("Read").then([has](auto) {
          return has ? std::make_optional(std::string("data"))
                     : std::optional<std::string>{};
        });
      });
      EXPECT_CALL(*mock, Cancel).Times(::testing::AtLeast(1));
      EXPECT_CALL(*mock, Finish).WillOnce([s = tc.finish_status] {
        return make_ready_future(s);
      });

      auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
      EXPECT_CALL(*mock_cq,
                  MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
          .WillOnce([&](auto) {
            return sequencer.PushBack("Timer").then(MakeTimerStatus);
          });

      int stall_calls = 0;
      std::unique_ptr<TestedStream> uut =
          with_callback ? std::make_unique<TestedStream>(
                              CompletionQueue(mock_cq), kStartTimeout,
                              kReadTimeout, kWriteTimeout, std::move(mock),
                              [&stall_calls] { ++stall_calls; })
                        : std::make_unique<TestedStream>(
                              CompletionQueue(mock_cq), kStartTimeout,
                              kReadTimeout, kWriteTimeout, std::move(mock));
      future<std::optional<std::string>> read_result = uut->Read();
      auto timer = sequencer.PopFrontWithName();
      auto read = sequencer.PopFrontWithName();
      ASSERT_EQ(timer.second, "Timer");
      ASSERT_EQ(read.second, "Read");
      if (tc.cancel_before_timer) uut->Cancel();
      timer.first.set_value(true);
      read.first.set_value(true);
      EXPECT_FALSE(read_result.get().has_value());

      Status const actual = uut->Finish().get();
      if (tc.expected_code == StatusCode::kOk) {
        EXPECT_STATUS_OK(actual);
      } else {
        EXPECT_THAT(actual, ::google::cloud::testing_util::StatusIs(
                                tc.expected_code,
                                ::testing::HasSubstr(tc.expected_substr)));
      }
      EXPECT_EQ(stall_calls, with_callback && tc.expect_stall ? 1 : 0);
    }
  }
}

TEST(AsyncStreamingReadWriteRpcTimeout, WriteTimeoutFinishStatusHandling) {
  struct Case {
    char const* name;
    bool cancel_before_timer;
    bool use_writes_done;
    bool child_ok;
    Status finish_status;
    StatusCode expected_code;
    char const* expected_substr;
    bool expect_stall;
  };
  for (Case const& tc : {
           Case{"write_masked_ok", false, false, true, Status{},
                StatusCode::kDeadlineExceeded, "write timed out", true},
           Case{"write_false_ok", false, false, false, Status{},
                StatusCode::kDeadlineExceeded, "write timed out", true},
           Case{"writes_done_ok", false, true, true, Status{},
                StatusCode::kDeadlineExceeded, "write timed out", true},
           Case{"write_data_loss", false, false, true,
                Status(StatusCode::kDataLoss, "corrupt"), StatusCode::kDataLoss,
                "corrupt", true},
           Case{"cancel_before_timer", true, false, false, Status{},
                StatusCode::kOk, "", false},
       }) {
    for (bool const with_callback : {false, true}) {
      SCOPED_TRACE(std::string(tc.name) +
                   (with_callback ? "_with_cb" : "_no_cb"));
      AsyncSequencer<bool> sequencer;
      auto mock = std::make_unique<MockStream>();
      if (tc.use_writes_done) {
        EXPECT_CALL(*mock, WritesDone).WillOnce([&sequencer] {
          return sequencer.PushBack("WritesDone");
        });
      } else {
        EXPECT_CALL(*mock, Write(42, _)).WillOnce([&sequencer] {
          return sequencer.PushBack("Write");
        });
      }
      EXPECT_CALL(*mock, Cancel).Times(::testing::AtLeast(1));
      EXPECT_CALL(*mock, Finish).WillOnce([s = tc.finish_status] {
        return make_ready_future(s);
      });

      auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
      EXPECT_CALL(*mock_cq,
                  MakeRelativeTimer(std::chrono::nanoseconds(kWriteTimeout)))
          .WillOnce([&sequencer](auto) {
            return sequencer.PushBack("Timer").then(MakeTimerStatus);
          });

      int stall_calls = 0;
      std::unique_ptr<TestedStream> uut =
          with_callback ? std::make_unique<TestedStream>(
                              CompletionQueue(mock_cq), kStartTimeout,
                              kReadTimeout, kWriteTimeout, std::move(mock),
                              [&stall_calls] { ++stall_calls; })
                        : std::make_unique<TestedStream>(
                              CompletionQueue(mock_cq), kStartTimeout,
                              kReadTimeout, kWriteTimeout, std::move(mock));
      future<bool> op_result = tc.use_writes_done
                                   ? uut->WritesDone()
                                   : uut->Write(42, grpc::WriteOptions{});
      std::pair<promise<bool>, std::string> timer =
          sequencer.PopFrontWithName();
      std::pair<promise<bool>, std::string> op = sequencer.PopFrontWithName();
      ASSERT_EQ(timer.second, "Timer");
      ASSERT_EQ(op.second, tc.use_writes_done ? "WritesDone" : "Write");
      if (tc.cancel_before_timer) uut->Cancel();
      timer.first.set_value(true);
      op.first.set_value(tc.child_ok);
      EXPECT_FALSE(op_result.get());

      Status const actual = uut->Finish().get();
      if (tc.expected_code == StatusCode::kOk) {
        EXPECT_STATUS_OK(actual);
      } else {
        EXPECT_THAT(actual, ::google::cloud::testing_util::StatusIs(
                                tc.expected_code,
                                ::testing::HasSubstr(tc.expected_substr)));
      }
      EXPECT_EQ(stall_calls, with_callback && tc.expect_stall ? 1 : 0);
    }
  }
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

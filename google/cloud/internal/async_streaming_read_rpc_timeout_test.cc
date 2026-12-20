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

#include "google/cloud/internal/async_streaming_read_rpc_timeout.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/mock_async_streaming_read_rpc.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::testing::ElementsAreArray;
using ::testing::Return;

using MockStream = google::cloud::testing_util::MockAsyncStreamingReadRpc<int>;
using TestedStream = AsyncStreamingReadRpcTimeout<int>;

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

TEST(AsyncStreamingReadRpcTimeout, Cancel) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, std::move(mock));
  uut.Cancel();
}

TEST(AsyncStreamingReadRpcTimeout, StartSuccess) {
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

  TestedStream uut(cq, kStartTimeout, kReadTimeout, std::move(mock));
  auto result = uut.Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "Start");
  start.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_TRUE(result.get());
}

TEST(AsyncStreamingReadRpcTimeout, StartTimeout) {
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

  TestedStream uut(cq, kStartTimeout, kReadTimeout, std::move(mock));
  auto result = uut.Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "Start");
  timer.first.set_value(true);
  start.first.set_value(true);
  EXPECT_FALSE(result.get());
}

TEST(AsyncStreamingReadRpcTimeout, ReadSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then([](auto f) {
      if (!f.get()) return std::optional<int>();
      return std::make_optional(42);
    });
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, std::move(mock));
  auto result = uut.Read();
  auto timer = sequencer.PopFrontWithName();
  auto read = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(read.second, "Read");
  read.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_EQ(result.get().value_or(-1), 42);
}

TEST(AsyncStreamingReadRpcTimeout, ReadTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then([](auto f) {
      if (!f.get()) return std::optional<int>();
      return std::make_optional(42);
    });
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, std::move(mock));
  auto result = uut.Read();
  auto timer = sequencer.PopFrontWithName();
  auto read = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(read.second, "Read");
  timer.first.set_value(true);
  read.first.set_value(true);
  EXPECT_EQ(result.get().value_or(-1), -1);
}

TEST(AsyncStreamingReadRpcTimeout, Finish) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (!f.get()) return internal::DataLossError("uh oh", GCP_ERROR_INFO());
      return Status{};
    });
  });
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, std::move(mock));
  auto result = uut.Finish();
  auto finish = sequencer.PopFrontWithName();
  ASSERT_THAT(finish.second, "Finish");
  finish.first.set_value(true);
  ASSERT_STATUS_OK(result.get());
}

TEST(AsyncStreamingReadRpcTimeout, GetRequestMetadata) {
  auto const expected =
      RpcMetadata{{{"k1", "v1"}, {"k2", "v2"}}, {{"t1", "tv1"}}};
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, GetRequestMetadata).WillOnce(Return(expected));

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);

  CompletionQueue cq(mock_cq);

  TestedStream uut(cq, kStartTimeout, kReadTimeout, std::move(mock));
  auto const actual = uut.GetRequestMetadata();
  EXPECT_THAT(actual.headers, ElementsAreArray(expected.headers));
  EXPECT_THAT(actual.trailers, ElementsAreArray(expected.trailers));
}

TEST(AsyncStreamingReadRpcTimeout, OnStallFiresOnceAfterFinish) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*mock, Cancel).Times(2);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto) {
      return internal::CancelledError("stalled", GCP_ERROR_INFO());
    });
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStartTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  int stall_calls = 0;
  auto uut = std::make_unique<TestedStream>(
      CompletionQueue(mock_cq), kStartTimeout, kReadTimeout, std::move(mock),
      [&stall_calls] { ++stall_calls; });

  auto start_result = uut->Start();
  auto timer = sequencer.PopFrontWithName();
  auto start = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(start.second, "Start");
  timer.first.set_value(true);
  start.first.set_value(true);
  EXPECT_FALSE(start_result.get());
  EXPECT_EQ(stall_calls, 0);

  // A subsequent Cancel() after stalling does not suppress `on_stall`.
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

TEST(AsyncStreamingReadRpcTimeout, OnStallSuppressedByCancel) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::optional<int>(); });
  });
  EXPECT_CALL(*mock, Cancel).Times(2);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return make_ready_future(Status{});
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  auto sentinel = std::make_shared<int>(1);
  std::weak_ptr<int> weak_sentinel = sentinel;
  int stall_calls = 0;
  TestedStream uut(CompletionQueue(mock_cq), kStartTimeout, kReadTimeout,
                   std::move(mock), [s = std::move(sentinel), &stall_calls] {
                     (void)s;
                     ++stall_calls;
                   });
  auto read_result = uut.Read();
  auto timer = sequencer.PopFrontWithName();
  auto read = sequencer.PopFrontWithName();
  ASSERT_THAT(timer.second, "MakeRelativeTimer");
  ASSERT_THAT(read.second, "Read");

  uut.Cancel();
  EXPECT_TRUE(weak_sentinel.expired());
  timer.first.set_value(true);
  read.first.set_value(true);
  EXPECT_FALSE(read_result.get().has_value());
  EXPECT_STATUS_OK(uut.Finish().get());
  EXPECT_EQ(stall_calls, 0);
}

TEST(AsyncStreamingReadRpcTimeout, OnStallNotCalledOnSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::make_optional(7); });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return make_ready_future(Status{});
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillOnce([&](auto) {
        return sequencer.PushBack("MakeRelativeTimer").then(MakeTimerStatus);
      });

  auto sentinel = std::make_shared<int>(1);
  std::weak_ptr<int> weak_sentinel = sentinel;
  int stall_calls = 0;
  TestedStream uut(CompletionQueue(mock_cq), kStartTimeout, kReadTimeout,
                   std::move(mock), [s = std::move(sentinel), &stall_calls] {
                     (void)s;
                     ++stall_calls;
                   });
  auto read_result = uut.Read();
  auto timer = sequencer.PopFrontWithName();
  auto read = sequencer.PopFrontWithName();
  read.first.set_value(true);
  timer.first.set_value(false);
  EXPECT_EQ(read_result.get().value_or(-1), 7);
  EXPECT_FALSE(weak_sentinel.expired());
  EXPECT_STATUS_OK(uut.Finish().get());
  EXPECT_TRUE(weak_sentinel.expired());
  EXPECT_EQ(stall_calls, 0);
}

TEST(AsyncStreamingReadRpcTimeout, NonPositiveTimeoutDisablesWatchdog) {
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

TEST(AsyncStreamingReadRpcTimeout, OnStallFiresOnSecondReadAfterSuccess) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Read)
      .WillOnce([] { return make_ready_future(std::make_optional(1)); })
      .WillOnce([&] {
        return sequencer.PushBack("Read2").then(
            [](auto) { return std::optional<int>(); });
      });
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto) {
      return internal::CancelledError("stalled", GCP_ERROR_INFO());
    });
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
      .WillRepeatedly([&](auto) {
        return sequencer.PushBack("Timer").then(MakeTimerStatus);
      });

  int stall_calls = 0;
  TestedStream uut(CompletionQueue(mock_cq), kStartTimeout, kReadTimeout,
                   std::move(mock), [&stall_calls] { ++stall_calls; });
  future<std::optional<int>> read1 = uut.Read();
  auto timer1 = sequencer.PopFrontWithName();
  ASSERT_EQ(timer1.second, "Timer");
  timer1.first.set_value(false);
  EXPECT_EQ(read1.get().value_or(-1), 1);

  future<std::optional<int>> read2 = uut.Read();
  auto timer2 = sequencer.PopFrontWithName();
  ASSERT_EQ(timer2.second, "Timer");
  auto r2 = sequencer.PopFrontWithName();
  ASSERT_EQ(r2.second, "Read2");
  timer2.first.set_value(true);
  r2.first.set_value(true);
  EXPECT_FALSE(read2.get().has_value());
  EXPECT_EQ(stall_calls, 0);

  future<Status> finish_result = uut.Finish();
  auto finish = sequencer.PopFrontWithName();
  ASSERT_EQ(finish.second, "Finish");
  finish.first.set_value(true);
  EXPECT_EQ(finish_result.get().code(), StatusCode::kCancelled);
  EXPECT_EQ(stall_calls, 1);
}

TEST(AsyncStreamingReadRpcTimeout,
     DiscardedFinalReadWithOkFinishReturnsErrorAndRecordsStall) {
  for (bool const with_callback : {false, true}) {
    SCOPED_TRACE(with_callback ? "with_callback" : "without_callback");
    AsyncSequencer<bool> sequencer;
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Read).WillOnce([&] {
      return sequencer.PushBack("Read").then(
          [](auto) { return std::make_optional(42); });
    });
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([] {
      return make_ready_future(Status{});
    });

    auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
    EXPECT_CALL(*mock_cq,
                MakeRelativeTimer(std::chrono::nanoseconds(kReadTimeout)))
        .WillOnce([&](auto) {
          return sequencer.PushBack("Timer").then(MakeTimerStatus);
        });

    int stall_calls = 0;
    std::unique_ptr<TestedStream> uut =
        with_callback
            ? std::make_unique<TestedStream>(
                  CompletionQueue(mock_cq), kStartTimeout, kReadTimeout,
                  std::move(mock), [&stall_calls] { ++stall_calls; })
            : std::make_unique<TestedStream>(CompletionQueue(mock_cq),
                                             kStartTimeout, kReadTimeout,
                                             std::move(mock));
    future<std::optional<int>> read_result = uut->Read();
    auto timer = sequencer.PopFrontWithName();
    auto read = sequencer.PopFrontWithName();
    ASSERT_EQ(timer.second, "Timer");
    ASSERT_EQ(read.second, "Read");
    timer.first.set_value(true);
    read.first.set_value(true);
    EXPECT_FALSE(read_result.get().has_value());

    EXPECT_THAT(uut->Finish().get(),
                ::google::cloud::testing_util::StatusIs(
                    StatusCode::kDeadlineExceeded,
                    ::testing::HasSubstr("read timed out")));
    EXPECT_EQ(stall_calls, with_callback ? 1 : 0);
  }
}

TEST(AsyncStreamingReadRpcTimeout,
     ReadTimeoutPreservesOkOnEmptyAndNonOkOnDiscarded) {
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
          return has ? std::make_optional(42) : std::optional<int>();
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
          with_callback
              ? std::make_unique<TestedStream>(
                    CompletionQueue(mock_cq), kStartTimeout, kReadTimeout,
                    std::move(mock), [&stall_calls] { ++stall_calls; })
              : std::make_unique<TestedStream>(CompletionQueue(mock_cq),
                                               kStartTimeout, kReadTimeout,
                                               std::move(mock));
      future<std::optional<int>> read_result = uut->Read();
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

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

// Copyright 2026 Google LLC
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

#include "google/cloud/internal/async_streaming_rpc_timeout_finish.h"
#include "google/cloud/future.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <functional>
#include <memory>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::StatusIs;

struct FakeChild {
  promise<Status> finish_promise;
  int cancel_calls = 0;
  std::function<void()> on_cancel;
  future<Status> Finish() { return finish_promise.get_future(); }
  void Cancel() {
    ++cancel_calls;
    if (on_cancel) on_cancel();
  }
};

struct TrackingMutex {
  bool locked = false;
  void lock() {
    EXPECT_FALSE(locked);
    locked = true;
  }
  void unlock() {
    EXPECT_TRUE(locked);
    locked = false;
  }
};

struct FakeState {
  std::unique_ptr<FakeChild> child = std::make_unique<FakeChild>();
  TrackingMutex mu;
  bool cancelled = false;
  bool stalled = false;
  std::function<void()> on_stall;
};

TEST(AsyncStreamingRpcTimeoutFinish, InvokesOnStallWithMutexUnlocked) {
  auto state = std::make_shared<FakeState>();
  state->stalled = true;
  bool unlocked_during_callback = false;
  int stall_calls = 0;
  state->on_stall = [&] {
    ++stall_calls;
    unlocked_during_callback = !state->mu.locked;
    if (unlocked_during_callback) state->stalled = false;
  };

  bool seen_stalled = false;
  future<Status> out = FinishWithStallNotification(
      state, [&](FakeState&, Status const& s, bool stalled) {
        seen_stalled = stalled;
        return s.ok() && stalled ? Status(StatusCode::kDeadlineExceeded, "r")
                                 : s;
      });
  EXPECT_EQ(stall_calls, 0);
  state->child->finish_promise.set_value(Status{});
  EXPECT_THAT(out.get(), StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_EQ(stall_calls, 1);
  EXPECT_TRUE(unlocked_during_callback);
  EXPECT_FALSE(state->mu.locked);
  EXPECT_TRUE(seen_stalled);
  EXPECT_EQ(state->on_stall, nullptr);
}

TEST(AsyncStreamingRpcTimeoutFinish, HandleWatchdogTimeoutMarksAndCancels) {
  auto attach_cancel_check = [](FakeState& state, bool& unlocked,
                                bool& stalled_matches) {
    state.child->on_cancel = [&state, &unlocked, &stalled_matches] {
      unlocked = !state.mu.locked;
      stalled_matches = (state.stalled == !state.cancelled);
    };
  };

  FakeState state;
  bool unlocked = false;
  bool stalled_matches = false;
  attach_cancel_check(state, unlocked, stalled_matches);
  EXPECT_FALSE(HandleWatchdogTimeout(state, /*expired=*/false));
  EXPECT_FALSE(state.stalled);
  EXPECT_EQ(state.child->cancel_calls, 0);

  EXPECT_TRUE(HandleWatchdogTimeout(state, /*expired=*/true));
  EXPECT_TRUE(state.stalled);
  EXPECT_EQ(state.child->cancel_calls, 1);
  EXPECT_TRUE(unlocked);
  EXPECT_TRUE(stalled_matches);

  FakeState cancelled_state;
  cancelled_state.cancelled = true;
  bool cancelled_unlocked = false;
  bool cancelled_stalled_matches = false;
  attach_cancel_check(cancelled_state, cancelled_unlocked,
                      cancelled_stalled_matches);
  EXPECT_TRUE(HandleWatchdogTimeout(cancelled_state, /*expired=*/true));
  EXPECT_FALSE(cancelled_state.stalled);
  EXPECT_EQ(cancelled_state.child->cancel_calls, 1);
  EXPECT_TRUE(cancelled_unlocked);
  EXPECT_TRUE(cancelled_stalled_matches);
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

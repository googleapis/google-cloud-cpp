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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_RPC_TIMEOUT_FINISH_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_RPC_TIMEOUT_FINISH_H

#include "google/cloud/version.h"
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

/**
 * Pins @p state across `state->child->Finish()`, invokes `state->on_stall`
 * outside `state->mu` if `state->stalled` is true (extracting it so it runs at
 * most once and after `Finish()` completes), and returns `on_finish(*state,
 * std::move(result), stalled)` with the same snapshotted @c stalled flag.
 */
template <typename State, typename OnFinishFn>
auto FinishWithStallNotification(std::shared_ptr<State> state,
                                 OnFinishFn on_finish) {
  auto pending = state->child->Finish();
  return pending.then(
      [s = std::move(state), on_finish = std::move(on_finish)](auto f) mutable {
        std::shared_ptr<State> self = std::move(s);
        auto result = f.get();
        std::function<void()> cb;
        bool invoke = false;
        {
          std::lock_guard<decltype(self->mu)> lk(self->mu);
          cb = std::exchange(self->on_stall, nullptr);
          invoke = self->stalled;
        }
        if (invoke && cb) cb();
        return on_finish(*self, std::move(result), invoke);
      });
}

/**
 * Records a stall (unless already cancelled) and cancels `state.child` outside
 * `state.mu` when a watchdog timer expires.
 */
template <typename State>
bool HandleWatchdogTimeout(State& state, bool expired) {
  if (expired) {
    {
      std::lock_guard<decltype(state.mu)> lk(state.mu);
      if (!state.cancelled) state.stalled = true;
    }
    state.child->Cancel();
  }
  return expired;
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_RPC_TIMEOUT_FINISH_H

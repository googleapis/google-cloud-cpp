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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_READ_RPC_TIMEOUT_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_READ_RPC_TIMEOUT_H

#include "google/cloud/completion_queue.h"
#include "google/cloud/internal/async_streaming_read_rpc.h"
#include "google/cloud/internal/async_streaming_rpc_timeout_finish.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/version.h"
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

/**
 * A decorator to timeout each `Read()` call in a streaming read RPC.
 *
 * Streaming read RPCs are often used to return large amounts of data, often
 * unknown at the time request is made. Examples of these requests include
 * "download this GCS object" or "read all the rows in this table".
 *
 * An absolute timeout for these requests is very hard to get right. Set the
 * timeout too small, and large responses timeout when they shouldn't. Set the
 * timeout too large, and the response may stall and this goes undetected for
 * too long.
 *
 * Because the size of the response is unknown when the request is made, and
 * gRPC only allows setting timeouts when the request is configured we need
 * a different mechanism to detect stalled streaming RPCS.
 *
 * We prefer to estimate a "per read timeout". This is still an estimation, but
 * we can set a conservative limit; something that implies a minimum
 * "bytes per second" or "rows per second" rate. For example, setting the
 * limit to 10s in Google Cloud Storage implies a minimum rate of 200 KiB/s,
 * which is 3 orders of magnitude smaller than the observed download rate.
 */
template <typename Response>
class AsyncStreamingReadRpcTimeout : public AsyncStreamingReadRpc<Response> {
 public:
  AsyncStreamingReadRpcTimeout(
      CompletionQueue cq, std::chrono::milliseconds start_timeout,
      std::chrono::milliseconds per_read_timeout,
      std::unique_ptr<AsyncStreamingReadRpc<Response>> child)
      : AsyncStreamingReadRpcTimeout(std::move(cq), start_timeout,
                                     per_read_timeout, std::move(child), {}) {}

  /// Same as above, invoking @p on_stall at most once from `Finish()`'s
  /// continuation after `child->Finish()` resolves with a status (regardless of
  /// whether that status is `OK`) when a watchdog timeout cancels the stream.
  /// Suppressed and released by a prior `Cancel()`, preserved across decorator
  /// destruction after a stall, and a no-op when empty. When a read watchdog
  /// timeout discards a nonempty response, `Finish()` rewrites an `OK` status
  /// from `child->Finish()` to `DEADLINE_EXCEEDED` (even when @p on_stall is
  /// empty).
  AsyncStreamingReadRpcTimeout(
      CompletionQueue cq, std::chrono::milliseconds start_timeout,
      std::chrono::milliseconds per_read_timeout,
      std::unique_ptr<AsyncStreamingReadRpc<Response>> child,
      std::function<void()> on_stall)
      : state_(std::make_shared<State>(std::move(cq), start_timeout,
                                       per_read_timeout, std::move(child),
                                       std::move(on_stall))) {}

  void Cancel() override { state_->Cancel(); }

  future<bool> Start() override { return state_->Start(); }

  future<std::optional<Response>> Read() override { return state_->Read(); }

  future<Status> Finish() override { return state_->Finish(); }

  RpcMetadata GetRequestMetadata() const override {
    return state_->child->GetRequestMetadata();
  }

 private:
  // We need to keep the state in a separate object because we will be using
  // `shared_from_this()` (and `WeakFromThis()`) to setup callbacks. Requiring
  // `AsyncStreamingReadRpcTimeout` to be a `shared_ptr<>` would require
  // changes to all the other decorators.
  struct State : public std::enable_shared_from_this<State> {
    State(CompletionQueue c, std::chrono::milliseconds s,
          std::chrono::milliseconds p,
          std::unique_ptr<AsyncStreamingReadRpc<Response>> ch,
          std::function<void()> cb)
        : cq(std::move(c)),
          start_timeout(s),
          per_read_timeout(p),
          child(std::move(ch)),
          on_stall(std::move(cb)) {}

    std::weak_ptr<State> WeakFromThis() { return this->shared_from_this(); }

    void Cancel() {
      std::shared_ptr<State> self = this->shared_from_this();
      std::function<void()> dropped;
      {
        std::lock_guard<std::mutex> lk(mu);
        cancelled = true;
        if (!stalled) dropped = std::exchange(on_stall, nullptr);
      }
      child->Cancel();
    }

    future<Status> Finish() {
      bool observe = false;
      {
        std::lock_guard<std::mutex> lk(mu);
        observe = static_cast<bool>(on_stall) || discarded_read;
      }
      if (!observe) return child->Finish();
      return FinishWithStallNotification(
          this->shared_from_this(),
          [](State& self, Status status, bool /*stalled*/) {
            bool discarded = false;
            {
              std::lock_guard<std::mutex> lk(self.mu);
              discarded = self.discarded_read;
            }
            if (status.ok() && discarded) {
              return internal::DeadlineExceededError(
                  "read timed out before response was delivered",
                  GCP_ERROR_INFO());
            }
            return status;
          });
    }

    future<bool> Start() {
      auto watchdog = CreateWatchdog(start_timeout);
      return child->Start().then(
          [watchdog = std::move(watchdog), w = WeakFromThis()](auto f) mutable {
            if (auto self = w.lock())
              return self->OnStart(std::move(watchdog), f.get());
            return make_ready_future(false);
          });
    }

    future<bool> OnStart(future<bool> watchdog, bool ok) {
      watchdog.cancel();
      return watchdog.then([w = WeakFromThis(), ok](auto f) {
        auto expired = f.get();
        return ok && !expired;
      });
    }

    future<std::optional<Response>> Read() {
      auto watchdog = CreateWatchdog(per_read_timeout);
      return child->Read().then(
          [watchdog = std::move(watchdog), w = WeakFromThis()](auto f) mutable {
            if (auto self = w.lock())
              return self->OnRead(std::move(watchdog), f.get());
            return make_ready_future(std::optional<Response>());
          });
    }

    future<std::optional<Response>> OnRead(future<bool> watchdog,
                                           std::optional<Response> read) {
      watchdog.cancel();
      return watchdog.then(
          [w = WeakFromThis(), read = std::move(read)](auto f) mutable {
            auto expired = f.get();
            if (expired) {
              if (read.has_value()) {
                if (auto self = w.lock()) {
                  std::lock_guard<std::mutex> lk(self->mu);
                  if (self->stalled) self->discarded_read = true;
                }
              }
              return std::optional<Response>();
            }
            return std::move(read);
          });
    }

    future<bool> CreateWatchdog(std::chrono::milliseconds timeout) {
      if (timeout <= std::chrono::milliseconds(0)) {
        return make_ready_future(false);
      }

      return cq.MakeRelativeTimer(timeout).then([w = WeakFromThis()](auto f) {
        if (auto self = w.lock()) return self->OnTimer(f.get().ok());
        return false;
      });
    }

    bool OnTimer(bool expired) { return HandleWatchdogTimeout(*this, expired); }

    CompletionQueue cq;
    std::chrono::milliseconds start_timeout;
    std::chrono::milliseconds per_read_timeout;
    std::unique_ptr<AsyncStreamingReadRpc<Response>> child;
    std::mutex mu;
    bool cancelled = false;
    bool stalled = false;
    bool discarded_read = false;
    std::function<void()> on_stall;
  };
  std::shared_ptr<State> state_;
};

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_READ_RPC_TIMEOUT_H

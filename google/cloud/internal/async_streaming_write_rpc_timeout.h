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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_WRITE_RPC_TIMEOUT_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_WRITE_RPC_TIMEOUT_H

#include "google/cloud/completion_queue.h"
#include "google/cloud/internal/async_streaming_rpc_timeout_finish.h"
#include "google/cloud/internal/async_streaming_write_rpc.h"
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
 * A decorator to timeout each `Write*()` call in a streaming write RPC.
 *
 * Streaming write RPCs are often used to send large amounts of data, often
 * unknown at the time request is started. The canonical example of these
 * requests is "upload a GCS object".
 *
 * An absolute timeout for these requests is very hard to get right. Set the
 * timeout too small, and large requests timeout when they shouldn't. Set the
 * timeout too large, and the request may stall and this goes undetected for
 * too long.
 *
 * Because the size of the request is unknown when the request is started, and
 * gRPC only allows setting timeouts when the request is started we need a
 * different mechanism to detect stalled streaming RPCS.
 *
 * We prefer to estimate a "per write timeout". This is still an estimation, but
 * we can set a conservative limit; something that implies a minimum
 * "bytes per second" rate. For example, setting the limit to 10s in Google
 * Cloud Storage implies a minimum rate of 200 KiB/s, which is about 3 orders of
 * magnitude smaller than the observed upload rate.
 */
template <typename Request, typename Response>
class AsyncStreamingWriteRpcTimeout
    : public AsyncStreamingWriteRpc<Request, Response> {
 public:
  AsyncStreamingWriteRpcTimeout(
      CompletionQueue cq, std::chrono::milliseconds start_timeout,
      std::chrono::milliseconds per_write_timeout,
      std::unique_ptr<AsyncStreamingWriteRpc<Request, Response>> child)
      : AsyncStreamingWriteRpcTimeout(std::move(cq), start_timeout,
                                      per_write_timeout, std::move(child), {},
                                      {}) {}

  /// Same as above, invoking @p on_stall at most once from `Finish()`'s
  /// continuation after `child->Finish()` resolves with a result (regardless of
  /// whether the status is `OK`) when a watchdog timeout cancels the stream.
  /// Suppressed and released by a prior `Cancel()`, preserved across decorator
  /// destruction after a stall, and a no-op when empty. After any watchdog
  /// stall (including a masked `Start()` whose `Finish()` returns `OK`),
  /// `Finish()` rewrites an `OK` result to `DEADLINE_EXCEEDED` (even when
  /// @p on_stall is empty).
  AsyncStreamingWriteRpcTimeout(
      CompletionQueue cq, std::chrono::milliseconds start_timeout,
      std::chrono::milliseconds per_write_timeout,
      std::unique_ptr<AsyncStreamingWriteRpc<Request, Response>> child,
      std::function<void()> on_stall)
      : AsyncStreamingWriteRpcTimeout(std::move(cq), start_timeout,
                                      per_write_timeout, std::move(child),
                                      std::move(on_stall), {}) {}

  /// Same as above, preserving an `OK` `Finish()` response after a stall when
  /// @p preserve_ok_response is non-empty and returns true (for example, when a
  /// final write races with cancellation and still returns a finalized
  /// resource). @p on_stall still fires for the stall.
  AsyncStreamingWriteRpcTimeout(
      CompletionQueue cq, std::chrono::milliseconds start_timeout,
      std::chrono::milliseconds per_write_timeout,
      std::unique_ptr<AsyncStreamingWriteRpc<Request, Response>> child,
      std::function<void()> on_stall,
      std::function<bool(Response const&)> preserve_ok_response)
      : state_(std::make_shared<State>(
            std::move(cq), start_timeout, per_write_timeout, std::move(child),
            std::move(on_stall), std::move(preserve_ok_response))) {}

  void Cancel() override { state_->Cancel(); }

  future<bool> Start() override { return state_->Start(); }

  future<bool> Write(Request const& request,
                     grpc::WriteOptions write_options) override {
    return state_->Write(request, std::move(write_options));
  }

  future<bool> WritesDone() override { return state_->WritesDone(); }

  future<StatusOr<Response>> Finish() override { return state_->Finish(); }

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
          std::unique_ptr<AsyncStreamingWriteRpc<Request, Response>> ch,
          std::function<void()> cb,
          std::function<bool(Response const&)> preserve_ok)
        : cq(std::move(c)),
          start_timeout(s),
          per_write_timeout(p),
          child(std::move(ch)),
          on_stall(std::move(cb)),
          preserve_ok_response(std::move(preserve_ok)) {}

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

    future<StatusOr<Response>> Finish() {
      bool observe = false;
      {
        std::lock_guard<std::mutex> lk(mu);
        observe = static_cast<bool>(on_stall) || stalled;
      }
      if (!observe) return child->Finish();
      return FinishWithStallNotification(
          this->shared_from_this(),
          [](State& self, StatusOr<Response> result, bool was_stalled) {
            if (result.ok() && was_stalled &&
                (!self.preserve_ok_response ||
                 !self.preserve_ok_response(*result))) {
              return StatusOr<Response>(internal::DeadlineExceededError(
                  "write timed out before response was delivered",
                  GCP_ERROR_INFO()));
            }
            return result;
          });
    }

    future<bool> Start() {
      auto watchdog = CreateWatchdog(start_timeout);
      return child->Start().then(
          [watchdog = std::move(watchdog), w = WeakFromThis()](auto f) mutable {
            if (auto self = w.lock()) {
              return self->OnStart(std::move(watchdog), f.get());
            }
            return make_ready_future(false);
          });
    }

    future<bool> OnStart(future<bool> watchdog, bool start) {
      watchdog.cancel();
      return watchdog.then([w = WeakFromThis(), start](auto f) {
        auto expired = f.get();
        return !expired && start;
      });
    }

    future<bool> Write(Request const& request, grpc::WriteOptions wo) {
      auto watchdog = CreateWatchdog(per_write_timeout);
      return child->Write(request, std::move(wo))
          .then([wd = std::move(watchdog), w = WeakFromThis()](auto f) mutable {
            if (auto self = w.lock()) {
              return self->OnWrite(std::move(wd), f.get());
            }
            return make_ready_future(false);
          });
    }

    future<bool> OnWrite(future<bool> watchdog, bool write) {
      watchdog.cancel();
      return watchdog.then([w = WeakFromThis(), write](auto f) mutable {
        auto expired = f.get();
        return !expired && write;
      });
    }

    future<bool> WritesDone() {
      auto watchdog = CreateWatchdog(per_write_timeout);
      return child->WritesDone().then(
          [wd = std::move(watchdog), w = WeakFromThis()](auto f) mutable {
            if (auto self = w.lock()) {
              return self->OnWritesDone(std::move(wd), f.get());
            }
            return make_ready_future(false);
          });
    }

    future<bool> OnWritesDone(future<bool> watchdog, bool done) {
      watchdog.cancel();
      return watchdog.then([w = WeakFromThis(), done](auto f) mutable {
        auto expired = f.get();
        return !expired && done;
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
    std::chrono::milliseconds per_write_timeout;
    std::unique_ptr<AsyncStreamingWriteRpc<Request, Response>> child;
    std::mutex mu;
    bool cancelled = false;
    bool stalled = false;
    std::function<void()> on_stall;
    std::function<bool(Response const&)> const preserve_ok_response;
  };
  std::shared_ptr<State> state_;
};

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_STREAMING_WRITE_RPC_TIMEOUT_H

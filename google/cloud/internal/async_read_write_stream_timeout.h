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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_READ_WRITE_STREAM_TIMEOUT_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_READ_WRITE_STREAM_TIMEOUT_H

#include "google/cloud/async_streaming_read_write_rpc.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/async_streaming_rpc_timeout_finish.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

/**
 * A decorator to timeout each `Write*()` and `Read()` call in a streaming
 * read-write RPC.
 *
 * Streaming read-write RPCs are often used to send and/or receive large amounts
 * of data. The total amount of data transferred in a single RPC is often
 * unknown at the time request is started. The canonical example of these
 * requests is "upload a GCS object" or "read a GCS object".
 *
 * An absolute timeout for these requests is very hard to get right. Set the
 * timeout too small, and large requests timeout when they shouldn't. Set the
 * timeout too large, and the request may stall and this goes undetected for
 * too long.
 *
 * gRPC only allows setting timeouts when the request is started, and the size
 * of the request is unknown at that time. We need a different mechanism to
 * detect stalled streaming RPCS.
 *
 * We prefer to estimate a "per write" and "per read" timeout. The size of
 * each message, and thus their expected transfer times are better known. These
 * are still estimations, but we can set a conservative limit; something that
 * implies a minimum "bytes per second" rate. For example, setting the limit to
 * 10s in Google Cloud Storage implies a minimum rate of 200 KiB/s, which is
 * about 3 orders of magnitude smaller than the observed upload rate.
 */
template <typename Request, typename Response>
class AsyncStreamingReadWriteRpcTimeout
    : public AsyncStreamingReadWriteRpc<Request, Response> {
 public:
  AsyncStreamingReadWriteRpcTimeout(
      CompletionQueue cq, std::chrono::milliseconds start_timeout,
      std::chrono::milliseconds per_read_timeout,
      std::chrono::milliseconds per_write_timeout,
      std::unique_ptr<AsyncStreamingReadWriteRpc<Request, Response>> child)
      : AsyncStreamingReadWriteRpcTimeout(std::move(cq), start_timeout,
                                          per_read_timeout, per_write_timeout,
                                          std::move(child), {}) {}

  /// Same as above, invoking @p on_stall at most once from `Finish()`'s
  /// continuation after `child->Finish()` resolves with a status (regardless of
  /// whether that status is `OK`) when a watchdog timeout cancels the stream.
  /// Suppressed and released by a prior `Cancel()`, preserved across decorator
  /// destruction after a stall, and a no-op when empty. When a read watchdog
  /// timeout discards a nonempty response or a write watchdog timeout expires,
  /// `Finish()` rewrites an `OK` status from `child->Finish()` to
  /// `DEADLINE_EXCEEDED` (even when @p on_stall is empty).
  AsyncStreamingReadWriteRpcTimeout(
      CompletionQueue cq, std::chrono::milliseconds start_timeout,
      std::chrono::milliseconds per_read_timeout,
      std::chrono::milliseconds per_write_timeout,
      std::unique_ptr<AsyncStreamingReadWriteRpc<Request, Response>> child,
      std::function<void()> on_stall)
      : state_(std::make_shared<State>(std::move(cq), start_timeout,
                                       per_read_timeout, per_write_timeout,
                                       std::move(child), std::move(on_stall))) {
  }

  ~AsyncStreamingReadWriteRpcTimeout() override { state_->CancelWatchdogs(); }

  AsyncStreamingReadWriteRpcTimeout(AsyncStreamingReadWriteRpcTimeout const&) =
      delete;
  AsyncStreamingReadWriteRpcTimeout& operator=(
      AsyncStreamingReadWriteRpcTimeout const&) = delete;
  AsyncStreamingReadWriteRpcTimeout(AsyncStreamingReadWriteRpcTimeout&&) =
      delete;
  AsyncStreamingReadWriteRpcTimeout& operator=(
      AsyncStreamingReadWriteRpcTimeout&&) = delete;

  void Cancel() override { state_->Cancel(); }

  future<bool> Start() override { return state_->Start(); }

  future<bool> StartWithCorkedInitialMetadata() override {
    return state_->StartWithCorkedInitialMetadata();
  }

  future<std::optional<Response>> Read() override { return state_->Read(); }

  future<bool> Write(Request const& request,
                     grpc::WriteOptions options) override {
    return state_->Write(request, std::move(options));
  }

  future<bool> WritesDone() override { return state_->WritesDone(); }

  future<Status> Finish() override { return state_->Finish(); }

  RpcMetadata GetRequestMetadata() const override {
    return state_->child->GetRequestMetadata();
  }

 private:
  // We need to keep the state in a separate object because we will be using
  // `shared_from_this()` (and `WeakFromThis()`) to setup callbacks. Requiring
  // `AsyncStreamingReadWriteRpcTimeout` to be a `shared_ptr<>` would require
  // changes to all the other decorators.
  struct State : public std::enable_shared_from_this<State> {
    State(CompletionQueue c, std::chrono::milliseconds s,
          std::chrono::milliseconds r, std::chrono::milliseconds w,
          std::unique_ptr<AsyncStreamingReadWriteRpc<Request, Response>> ch,
          std::function<void()> cb)
        : cq(std::move(c)),
          start_timeout(s),
          per_read_timeout(r),
          per_write_timeout(w),
          child(std::move(ch)),
          on_stall(std::move(cb)) {}

    std::weak_ptr<State> WeakFromThis() { return this->shared_from_this(); }

    struct Watchdog {
      std::uint64_t id = 0;
      future<bool> expired;
    };

    using ActiveTimer = std::pair<std::uint64_t, future<void>>;

    void CancelWatchdogs() {
      std::vector<ActiveTimer> to_cancel;
      std::function<void()> dropped;
      {
        std::lock_guard<std::mutex> lk(mu);
        cancelled = true;
        if (!stalled) dropped = std::exchange(on_stall, nullptr);
        to_cancel.swap(active_timers);
      }
      for (ActiveTimer& entry : to_cancel) {
        if (entry.second.valid()) entry.second.cancel();
      }
    }

    void CancelWatchdog(std::uint64_t id) {
      if (id == 0) return;
      future<void> timer;
      {
        std::lock_guard<std::mutex> lk(mu);
        for (auto it = active_timers.begin(); it != active_timers.end(); ++it) {
          ActiveTimer& entry = *it;
          if (entry.first == id) {
            timer = std::move(entry.second);
            if (it != std::prev(active_timers.end())) {
              entry = std::move(active_timers.back());
            }
            active_timers.pop_back();
            break;
          }
        }
      }
      if (timer.valid()) timer.cancel();
    }

    void Cancel() {
      // Pin `State` so an inline timer cancellation that completes a caller's
      // continuation and destroys the owning decorator cannot free `this`
      // before `child->Cancel()` runs.
      std::shared_ptr<State> self = this->shared_from_this();
      CancelWatchdogs();
      child->Cancel();
    }

    template <typename Op>
    future<bool> WithBoolTimeout(std::chrono::milliseconds timeout, Op&& op,
                                 bool is_write) {
      Watchdog wd = CreateWatchdog(timeout, is_write);
      return std::forward<Op>(op)().then(
          [wd = std::move(wd), w = WeakFromThis()](future<bool> f) mutable {
            std::shared_ptr<State> self = w.lock();
            if (!self) return make_ready_future(false);
            self->CancelWatchdog(wd.id);
            bool const ok = f.get();
            return wd.expired.then(
                [ok](future<bool> expired) { return !expired.get() && ok; });
          });
    }

    future<bool> Start() {
      return WithBoolTimeout(
          start_timeout, [this] { return child->Start(); },
          /*is_write=*/false);
    }

    future<bool> StartWithCorkedInitialMetadata() {
      return WithBoolTimeout(
          start_timeout,
          [this] { return child->StartWithCorkedInitialMetadata(); },
          /*is_write=*/false);
    }

    future<std::optional<Response>> Read() {
      Watchdog wd = CreateWatchdog(per_read_timeout, /*is_write=*/false);
      return child->Read().then([wd = std::move(wd), w = WeakFromThis()](
                                    future<std::optional<Response>> f) mutable {
        std::shared_ptr<State> self = w.lock();
        if (!self) return make_ready_future(std::optional<Response>{});
        self->CancelWatchdog(wd.id);
        std::optional<Response> response = f.get();
        return wd.expired.then(
            [w, r = std::move(response)](future<bool> expired) mutable {
              if (expired.get()) {
                if (r.has_value()) {
                  if (std::shared_ptr<State> self = w.lock()) {
                    std::lock_guard<std::mutex> lk(self->mu);
                    if (self->stalled) self->discarded_read = true;
                  }
                }
                return std::optional<Response>{};
              }
              return std::move(r);
            });
      });
    }

    future<bool> Write(Request const& request, grpc::WriteOptions wo) {
      return WithBoolTimeout(
          per_write_timeout,
          [this, &request, wo = std::move(wo)]() mutable {
            return child->Write(request, std::move(wo));
          },
          /*is_write=*/true);
    }

    future<bool> WritesDone() {
      return WithBoolTimeout(
          per_write_timeout, [this] { return child->WritesDone(); },
          /*is_write=*/true);
    }

    Watchdog CreateWatchdog(std::chrono::milliseconds timeout, bool is_write) {
      if (timeout <= std::chrono::milliseconds(0)) {
        return {0, make_ready_future(false)};
      }
      std::uint64_t id = 0;
      {
        std::lock_guard<std::mutex> lk(mu);
        if (cancelled) return {0, make_ready_future(false)};
        id = ++next_watchdog_id;
      }

      promise<bool> done;
      future<bool> expired = done.get_future();
      future<void> timer = cq.MakeRelativeTimer(timeout).then(
          [w = WeakFromThis(), p = std::move(done),
           is_write](future<StatusOr<std::chrono::system_clock::time_point>>
                         f) mutable {
            bool timed_out = false;
            if (std::shared_ptr<State> self = w.lock()) {
              timed_out = self->OnTimer(f.get().ok(), is_write);
            }
            p.set_value(timed_out);
          });
      {
        std::lock_guard<std::mutex> lk(mu);
        if (!cancelled) {
          active_timers.emplace_back(id, std::move(timer));
          return {id, std::move(expired)};
        }
      }
      if (timer.valid()) timer.cancel();
      return {0, std::move(expired)};
    }

    future<Status> Finish() {
      bool observe = false;
      {
        std::lock_guard<std::mutex> lk(mu);
        observe =
            static_cast<bool>(on_stall) || discarded_read || stalled_write;
      }
      if (!observe) return child->Finish();
      return FinishWithStallNotification(
          this->shared_from_this(),
          [](State& self, Status status, bool /*stalled*/) {
            bool discarded = false;
            bool write_stalled = false;
            {
              std::lock_guard<std::mutex> lk(self.mu);
              discarded = self.discarded_read;
              write_stalled = self.stalled_write;
            }
            if (status.ok() && (discarded || write_stalled)) {
              return internal::DeadlineExceededError(
                  discarded ? "read timed out before response was delivered"
                            : "write timed out before completion",
                  GCP_ERROR_INFO());
            }
            return status;
          });
    }

    bool OnTimer(bool expired, bool is_write) {
      if (expired) {
        {
          std::lock_guard<std::mutex> lk(mu);
          if (!cancelled) {
            stalled = true;
            if (is_write) stalled_write = true;
          }
        }
        child->Cancel();
      }
      return expired;
    }

    CompletionQueue cq;
    std::chrono::milliseconds start_timeout;
    std::chrono::milliseconds per_read_timeout;
    std::chrono::milliseconds per_write_timeout;
    std::unique_ptr<AsyncStreamingReadWriteRpc<Request, Response>> child;
    std::mutex mu;
    bool cancelled = false;
    bool stalled = false;
    bool discarded_read = false;
    bool stalled_write = false;
    std::function<void()> on_stall;
    std::uint64_t next_watchdog_id = 0;
    std::vector<ActiveTimer> active_timers;
  };
  std::shared_ptr<State> state_;
};

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_ASYNC_READ_WRITE_STREAM_TIMEOUT_H

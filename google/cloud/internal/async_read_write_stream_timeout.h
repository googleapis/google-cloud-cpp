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
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include <atomic>
#include <chrono>
#include <cstdint>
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
      : state_(std::make_shared<State>(std::move(cq), start_timeout,
                                       per_read_timeout, per_write_timeout,
                                       std::move(child))) {}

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

  future<Status> Finish() override { return state_->child->Finish(); }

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
          std::unique_ptr<AsyncStreamingReadWriteRpc<Request, Response>> ch)
        : cq(std::move(c)),
          start_timeout(s),
          per_read_timeout(r),
          per_write_timeout(w),
          child(std::move(ch)) {}

    std::weak_ptr<State> WeakFromThis() { return this->shared_from_this(); }

    struct Watchdog {
      std::uint64_t id = 0;
      std::shared_ptr<std::atomic<bool>> done;
      future<bool> expired;
    };

    using ActiveTimer = std::pair<std::uint64_t, future<void>>;

    void CancelWatchdogs() {
      std::vector<ActiveTimer> to_cancel;
      {
        std::lock_guard<std::mutex> lk(mu);
        cancelled = true;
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
    future<bool> WithBoolTimeout(std::chrono::milliseconds timeout, Op&& op) {
      Watchdog wd = CreateWatchdog(timeout);
      return std::forward<Op>(op)().then(
          [wd = std::move(wd), w = WeakFromThis()](future<bool> f) mutable {
            bool const timed_out =
                wd.done && wd.done->exchange(true, std::memory_order_acq_rel);
            std::shared_ptr<State> self = w.lock();
            if (!self) return make_ready_future(false);
            self->CancelWatchdog(wd.id);
            bool const ok = f.get();
            if (!timed_out) return make_ready_future(ok);
            return wd.expired.then(
                [ok](future<bool> expired) { return !expired.get() && ok; });
          });
    }

    future<bool> Start() {
      return WithBoolTimeout(start_timeout, [this] { return child->Start(); });
    }

    future<bool> StartWithCorkedInitialMetadata() {
      return WithBoolTimeout(start_timeout, [this] {
        return child->StartWithCorkedInitialMetadata();
      });
    }

    future<std::optional<Response>> Read() {
      Watchdog wd = CreateWatchdog(per_read_timeout);
      return child->Read().then([wd = std::move(wd), w = WeakFromThis()](
                                    future<std::optional<Response>> f) mutable {
        bool const timed_out =
            wd.done && wd.done->exchange(true, std::memory_order_acq_rel);
        std::shared_ptr<State> self = w.lock();
        if (!self) return make_ready_future(std::optional<Response>{});
        self->CancelWatchdog(wd.id);
        std::optional<Response> response = f.get();
        if (!timed_out) return make_ready_future(std::move(response));
        return wd.expired.then(
            [r = std::move(response)](future<bool> expired) mutable {
              if (expired.get()) return std::optional<Response>{};
              return std::move(r);
            });
      });
    }

    future<bool> Write(Request const& request, grpc::WriteOptions wo) {
      return WithBoolTimeout(per_write_timeout,
                             [this, &request, wo = std::move(wo)]() mutable {
                               return child->Write(request, std::move(wo));
                             });
    }

    future<bool> WritesDone() {
      return WithBoolTimeout(per_write_timeout,
                             [this] { return child->WritesDone(); });
    }

    Watchdog CreateWatchdog(std::chrono::milliseconds timeout) {
      if (timeout <= std::chrono::milliseconds(0)) {
        return {0, nullptr, make_ready_future(false)};
      }
      std::uint64_t id = 0;
      {
        std::lock_guard<std::mutex> lk(mu);
        if (cancelled) return {0, nullptr, make_ready_future(false)};
        id = ++next_watchdog_id;
      }

      auto done = std::make_shared<std::atomic<bool>>(false);
      promise<bool> expired_promise;
      future<bool> expired = expired_promise.get_future();
      future<void> timer = cq.MakeRelativeTimer(timeout).then(
          [w = WeakFromThis(), done, p = std::move(expired_promise)](
              future<StatusOr<std::chrono::system_clock::time_point>>
                  f) mutable {
            bool timed_out = false;
            if (f.get().ok() &&
                !done->exchange(true, std::memory_order_acq_rel)) {
              if (std::shared_ptr<State> self = w.lock()) {
                timed_out = self->OnTimer(true);
              }
            }
            p.set_value(timed_out);
          });
      {
        std::lock_guard<std::mutex> lk(mu);
        if (!cancelled) {
          active_timers.emplace_back(id, std::move(timer));
          return {id, std::move(done), std::move(expired)};
        }
      }
      bool const timer_won = done->exchange(true, std::memory_order_acq_rel);
      if (timer.valid()) timer.cancel();
      if (!timer_won) return {0, nullptr, make_ready_future(false)};
      return {0, std::move(done), std::move(expired)};
    }

    bool OnTimer(bool expired) {
      if (expired) child->Cancel();
      return expired;
    }

    CompletionQueue cq;
    std::chrono::milliseconds start_timeout;
    std::chrono::milliseconds per_read_timeout;
    std::chrono::milliseconds per_write_timeout;
    std::unique_ptr<AsyncStreamingReadWriteRpc<Request, Response>> child;
    std::mutex mu;
    bool cancelled = false;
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

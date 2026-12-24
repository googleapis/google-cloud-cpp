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
#include <algorithm>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

// Maps non-positive or unrepresentably large read timeouts to `0ms` (disabled)
// so `read_timeout_ > 0ms` is an exact invariant for "timer can be armed", and
// `CompletionQueue::MakeRelativeTimer(timeout)` can never overflow signed
// 64-bit nanosecond or `system_clock` deadline arithmetic.
std::chrono::milliseconds SanitizeReadTimeout(
    std::chrono::milliseconds timeout) {
  std::chrono::milliseconds constexpr kMaxReadTimeout =
      std::chrono::hours(24 * 365 * 100);
  if (timeout <= std::chrono::milliseconds(0) || timeout > kMaxReadTimeout) {
    return std::chrono::milliseconds(0);
  }
  return timeout;
}

}  // namespace

OpenStream::OpenStream(std::unique_ptr<StreamingRpc> rpc)
    : rpc_(std::move(rpc)) {}

OpenStream::OpenStream(std::unique_ptr<StreamingRpc> rpc, CompletionQueue cq,
                       std::chrono::milliseconds read_timeout)
    : cq_(std::move(cq)),
      read_timeout_(SanitizeReadTimeout(read_timeout)),
      rpc_(std::move(rpc)) {}

void OpenStream::Cancel() { Cancel(std::unique_lock<std::mutex>(mu_)); }

void OpenStream::Cancel(std::unique_lock<std::mutex> lk) {
  std::shared_ptr<OpenStream> self = shared_from_this();
  if (cancel_) return;
  cancel_ = true;
  ++pending_ops_;
  if (!finish_issued_) {
    finish_issued_ = true;
    finish_deferred_ = true;
    finish_promise_ = promise<Status>{};
    finish_ = finish_promise_.get_future();
  }
  // The pending `Read()`, if any, completes once the RPC is cancelled.
  DisarmReadTimer(std::move(lk));
  rpc_->Cancel();
  EndOp();
}

future<bool> OpenStream::Start() {
  if (!BeginOp()) return make_ready_future(false);
  return rpc_->Start().then([s = shared_from_this()](future<bool> f) mutable {
    std::shared_ptr<OpenStream> self = std::move(s);
    bool const cancelled = self->EndOp();
    bool const ok = f.get();
    return !cancelled && ok;
  });
}

future<bool> OpenStream::Write(
    google::storage::v2::BidiReadObjectRequest const& request) {
  if (!BeginOp()) return make_ready_future(false);
  return rpc_->Write(request, grpc::WriteOptions{})
      .then([s = shared_from_this()](future<bool> f) mutable {
        std::shared_ptr<OpenStream> self = std::move(s);
        bool const cancelled = self->EndOp();
        bool const ok = f.get();
        return !cancelled && ok;
      });
}

future<OpenStream::ReadType> OpenStream::Read() {
  // A read timer that expires inline cancels the stream, which may release the
  // caller's last reference before `rpc_->Read()`.
  std::shared_ptr<OpenStream> self = shared_from_this();
  std::unique_lock<std::mutex> lk(mu_);
  if (!BeginOp(lk)) return make_ready_future(ReadType(std::nullopt));
  read_pending_ = true;
  ArmReadTimer(std::move(lk));
  return rpc_->Read().then([s = std::move(self)](future<ReadType> f) mutable {
    std::shared_ptr<OpenStream> self = std::move(s);
    std::unique_lock<std::mutex> lk(self->mu_);
    self->read_pending_ = false;
    self->DisarmReadTimer(std::move(lk));
    bool const cancelled = self->EndOp();
    ReadType result = f.get();
    if (cancelled) return ReadType(std::nullopt);
    return result;
  });
}

void OpenStream::SetReadActive(bool active, std::uint64_t sequence) {
  SetReadActive(active, sequence, std::nullopt);
}

void OpenStream::SetReadActive(
    bool active, std::uint64_t sequence,
    std::optional<std::chrono::milliseconds> read_timeout) {
  std::unique_lock<std::mutex> lk(mu_);
  if (sequence <= read_active_sequence_) return;
  read_active_sequence_ = sequence;
  bool const was_enabled =
      read_active_ && read_timeout_ > std::chrono::milliseconds(0);
  if (read_timeout.has_value()) {
    read_timeout_ = SanitizeReadTimeout(*read_timeout);
  }
  read_active_ = active;
  bool const is_enabled =
      read_active_ && read_timeout_ > std::chrono::milliseconds(0);
  if (is_enabled == was_enabled) return;
  if (is_enabled) return ArmReadTimer(std::move(lk));
  DisarmReadTimer(std::move(lk));
}

std::optional<std::chrono::milliseconds> OpenStream::ReadTimedOutDelay() const {
  std::lock_guard<std::mutex> lk(mu_);
  return read_timed_out_delay_;
}

void OpenStream::ArmReadTimer(std::unique_lock<std::mutex> lk) {
  if (cancel_ || finish_issued_ || !read_pending_ || !read_active_ || !cq_ ||
      read_timeout_ <= std::chrono::milliseconds(0)) {
    return;
  }
  std::uint64_t const timer_id = ++read_timer_id_;
  std::chrono::milliseconds const timeout = read_timeout_;
  // The timer callback acquires `mu_`, and it may run inline. If it does, it
  // cancels the stream, which may release the last reference to `*this`.
  std::shared_ptr<OpenStream> self = shared_from_this();
  lk.unlock();
  future<void> timer = cq_->MakeRelativeTimer(timeout).then(
      [w = weak_from_this(), timer_id,
       timeout](future<StatusOr<std::chrono::system_clock::time_point>> f) {
        std::shared_ptr<OpenStream> self = w.lock();
        if (self && f.get().ok()) self->OnReadTimeout(timer_id, timeout);
      });
  lk.lock();
  if (timer_id == read_timer_id_) std::swap(read_timer_, timer);
  lk.unlock();
  // Cancel the timer this call replaced, or the new timer if the timer was
  // disarmed while `mu_` was released.
  if (timer.valid()) timer.cancel();
}

void OpenStream::DisarmReadTimer(std::unique_lock<std::mutex> lk) {
  ++read_timer_id_;
  future<void> timer = std::move(read_timer_);
  lk.unlock();
  if (timer.valid()) timer.cancel();
}

void OpenStream::OnReadTimeout(std::uint64_t timer_id,
                               std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lk(mu_);
  // Check and cancel without releasing `mu_`, so a `Read()` that completes
  // first or a `Finish()` already in progress is never misattributed as a
  // read timeout.
  if (timer_id != read_timer_id_ || cancel_ || finish_issued_) return;
  read_timed_out_delay_ = timeout;
  Cancel(std::move(lk));
}

future<Status> OpenStream::Finish() {
  future<void> timer;
  future<Status> deferred;
  bool has_deferred = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (finish_issued_) return std::move(finish_);
    finish_issued_ = true;
    ++read_timer_id_;
    timer = std::move(read_timer_);
    if (pending_ops_ > 0) {
      finish_deferred_ = true;
      finish_promise_ = promise<Status>{};
      deferred = finish_promise_.get_future();
      has_deferred = true;
    }
  }
  if (timer.valid()) timer.cancel();
  if (has_deferred) return deferred;
  return rpc_->Finish().then(
      [s = shared_from_this()](future<Status> f) mutable {
        s.reset();
        return f.get();
      });
}

bool OpenStream::BeginOp() {
  std::unique_lock<std::mutex> lk(mu_);
  return BeginOp(lk);
}

bool OpenStream::BeginOp(std::unique_lock<std::mutex> const&) {
  if (cancel_ || finish_issued_) return false;
  ++pending_ops_;
  return true;
}

bool OpenStream::EndOp() {
  promise<Status> deferred_finish{null_promise_t{}};
  bool issue_finish = false;
  bool cancelled = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    --pending_ops_;
    cancelled = cancel_;
    if (finish_deferred_ && pending_ops_ == 0) {
      finish_deferred_ = false;
      deferred_finish = std::move(finish_promise_);
      issue_finish = true;
    }
  }
  if (issue_finish) {
    rpc_->Finish().then(
        [s = shared_from_this(),
         p = std::move(deferred_finish)](future<Status> f) mutable {
          promise<Status> out = std::move(p);
          s.reset();
          out.set_value(f.get());
        });
  }
  return cancelled;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

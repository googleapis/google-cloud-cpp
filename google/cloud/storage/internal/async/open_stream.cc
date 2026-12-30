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
#include "google/cloud/internal/make_status.h"
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

OpenStream::OpenStream(std::unique_ptr<StreamingRpc> rpc)
    : rpc_(std::move(rpc)) {}

OpenStream::OpenStream(std::unique_ptr<StreamingRpc> rpc, CompletionQueue cq,
                       std::chrono::milliseconds read_timeout)
    : OpenStream(std::move(rpc), std::move(cq), read_timeout, {}) {}

OpenStream::OpenStream(std::unique_ptr<StreamingRpc> rpc, CompletionQueue cq,
                       std::chrono::milliseconds read_timeout,
                       std::function<void()> on_stall)
    : cq_(std::move(cq)),
      read_timeout_(read_timeout),
      on_stall_(std::move(on_stall)),
      rpc_(std::move(rpc)) {}

void OpenStream::Cancel() { Cancel(std::unique_lock<std::mutex>(mu_)); }

void OpenStream::Cancel(std::unique_lock<std::mutex> lk) {
  std::shared_ptr<OpenStream> self = shared_from_this();
  if (cancel_) return;
  cancel_ = true;
  std::function<void()> dropped;
  if (!stalled_) dropped = std::exchange(on_stall_, nullptr);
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
    auto complete_read = [&](bool has_value) {
      std::unique_lock<std::mutex> lk(self->mu_);
      self->read_pending_ = false;
      if (self->stalled_ && has_value) self->discarded_read_ = true;
      self->DisarmReadTimer(std::move(lk));
      return self->EndOp();
    };
    struct ReadGuard {
      decltype(complete_read)& complete;
      bool active = true;
      ~ReadGuard() {
        if (active) complete(false);
      }
    } guard{complete_read};
    ReadType result = f.get();
    guard.active = false;
    bool const cancelled = complete_read(result.has_value());
    if (cancelled) return ReadType(std::nullopt);
    return result;
  });
}

void OpenStream::SetReadActive(bool active, std::uint64_t sequence) {
  std::unique_lock<std::mutex> lk(mu_);
  if (sequence <= read_active_sequence_) return;
  read_active_sequence_ = sequence;
  if (read_active_ == active) return;
  read_active_ = active;
  if (active) return ArmReadTimer(std::move(lk));
  DisarmReadTimer(std::move(lk));
}

void OpenStream::ArmReadTimer(std::unique_lock<std::mutex> lk) {
  if (cancel_ || !read_pending_ || !read_active_ || !cq_ ||
      read_timeout_ <= std::chrono::milliseconds(0)) {
    return;
  }
  std::uint64_t const timer_id = ++read_timer_id_;
  // The timer callback acquires `mu_`, and it may run inline. If it does, it
  // cancels the stream, which may release the last reference to `*this`.
  std::shared_ptr<OpenStream> self = shared_from_this();
  lk.unlock();
  future<void> timer =
      cq_->MakeRelativeTimer(read_timeout_)
          .then([w = weak_from_this(), timer_id](
                    future<StatusOr<std::chrono::system_clock::time_point>> f) {
            std::shared_ptr<OpenStream> self = w.lock();
            if (self && f.get().ok()) self->OnReadTimeout(timer_id);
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

void OpenStream::OnReadTimeout(std::uint64_t timer_id) {
  std::unique_lock<std::mutex> lk(mu_);
  // Check and cancel without releasing `mu_`, so a `Read()` that completes
  // first is never cancelled.
  if (timer_id != read_timer_id_) return;
  stalled_ = true;
  Cancel(std::move(lk));
}

Status OpenStream::OnFinish(Status status) {
  std::function<void()> cb;
  bool invoke = false;
  bool discarded = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    cb = std::exchange(on_stall_, nullptr);
    invoke = stalled_;
    discarded = discarded_read_;
  }
  if (invoke && cb) cb();
  if (status.ok() && discarded) {
    return internal::DeadlineExceededError(
        "read timed out before response was delivered", GCP_ERROR_INFO());
  }
  return status;
}

future<Status> OpenStream::Finish() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (finish_issued_) return std::move(finish_);
    finish_issued_ = true;
    if (pending_ops_ > 0) {
      finish_deferred_ = true;
      finish_promise_ = promise<Status>{};
      return finish_promise_.get_future();
    }
  }
  std::shared_ptr<OpenStream> pinned = shared_from_this();
  return rpc_->Finish().then([s = std::move(pinned)](future<Status> f) mutable {
    std::shared_ptr<OpenStream> self = std::move(s);
    Status status = self->OnFinish(f.get());
    self.reset();
    return status;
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
    std::shared_ptr<OpenStream> pinned = shared_from_this();
    rpc_->Finish().then([s = std::move(pinned), p = std::move(deferred_finish)](
                            future<Status> f) mutable {
      std::shared_ptr<OpenStream> self = std::move(s);
      promise<Status> out = std::move(p);
      Status status = self->OnFinish(f.get());
      self.reset();
      out.set_value(std::move(status));
    });
  }
  return cancelled;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

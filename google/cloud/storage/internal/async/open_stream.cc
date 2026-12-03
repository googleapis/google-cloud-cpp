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
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

OpenStream::OpenStream(std::unique_ptr<StreamingRpc> rpc)
    : rpc_(std::move(rpc)) {}

OpenStream::OpenStream(std::unique_ptr<StreamingRpc> rpc, CompletionQueue cq,
                       std::chrono::milliseconds read_timeout)
    : cq_(std::move(cq)), read_timeout_(read_timeout), rpc_(std::move(rpc)) {}

void OpenStream::Cancel() {
  std::shared_ptr<OpenStream> self = shared_from_this();
  future<void> timer;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (cancel_) return;
    cancel_ = true;
    ++read_epoch_;
    timer = std::move(read_timer_);
    ++pending_ops_;
    if (!finish_issued_) {
      finish_issued_ = true;
      finish_deferred_ = true;
      finish_promise_ = promise<Status>{};
      finish_ = finish_promise_.get_future();
    }
  }
  if (timer.valid()) timer.cancel();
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
  bool should_arm = false;
  std::uint64_t epoch = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (cancel_ || finish_issued_) {
      return make_ready_future(ReadType(std::nullopt));
    }
    ++pending_ops_;
    read_in_flight_ = true;
    epoch = ++read_epoch_;
    should_arm = read_active_ && HasReadTimeout();
  }
  if (should_arm) {
    ArmReadTimer(epoch);
    bool cancelled_before_read = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (cancel_) {
        read_in_flight_ = false;
        ++read_epoch_;
        cancelled_before_read = true;
      }
    }
    if (cancelled_before_read) {
      EndOp();
      return make_ready_future(ReadType(std::nullopt));
    }
  }
  return rpc_->Read().then(
      [s = shared_from_this()](future<ReadType> f) mutable {
        std::shared_ptr<OpenStream> self = std::move(s);
        future<void> timer;
        {
          std::lock_guard<std::mutex> lk(self->mu_);
          self->read_in_flight_ = false;
          ++self->read_epoch_;
          timer = std::move(self->read_timer_);
        }
        if (timer.valid()) timer.cancel();
        bool const cancelled = self->EndOp();
        ReadType result = f.get();
        if (cancelled) return ReadType(std::nullopt);
        return result;
      });
}

void OpenStream::SetReadActive(bool active) {
  future<void> old_timer;
  bool should_arm = false;
  std::uint64_t epoch = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    SetReadActiveLocked(active, old_timer, should_arm, epoch);
  }
  if (old_timer.valid()) old_timer.cancel();
  if (should_arm) ArmReadTimer(epoch);
}

void OpenStream::SetReadActive(bool active, std::uint64_t sequence) {
  future<void> old_timer;
  bool should_arm = false;
  std::uint64_t epoch = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (sequence <= read_activity_seq_) return;
    read_activity_seq_ = sequence;
    SetReadActiveLocked(active, old_timer, should_arm, epoch);
  }
  if (old_timer.valid()) old_timer.cancel();
  if (should_arm) ArmReadTimer(epoch);
}

bool OpenStream::HasReadTimeout() const {
  return cq_.has_value() && read_timeout_ > std::chrono::milliseconds(0);
}

void OpenStream::SetReadActiveLocked(bool active, future<void>& old_timer,
                                     bool& should_arm, std::uint64_t& epoch) {
  if (read_active_ == active) return;
  read_active_ = active;
  if (!active) {
    ++read_epoch_;
    old_timer = std::move(read_timer_);
    return;
  }
  if (cancel_ || finish_issued_ || !read_in_flight_ || !HasReadTimeout()) {
    return;
  }
  epoch = ++read_epoch_;
  old_timer = std::move(read_timer_);
  should_arm = true;
}

void OpenStream::ArmReadTimer(std::uint64_t epoch) {
  std::weak_ptr<OpenStream> w = shared_from_this();
  future<void> timer =
      cq_->MakeRelativeTimer(read_timeout_)
          .then([w, epoch](
                    future<StatusOr<std::chrono::system_clock::time_point>> f) {
            if (!f.get().ok()) return;
            auto self = w.lock();
            if (!self) return;
            bool should_cancel = false;
            {
              std::lock_guard<std::mutex> lk(self->mu_);
              if (!self->cancel_ && !self->finish_issued_ &&
                  self->read_in_flight_ && self->read_active_ &&
                  self->read_epoch_ == epoch) {
                self->read_timer_ = future<void>{};
                should_cancel = true;
              }
            }
            if (should_cancel) self->Cancel();
          });
  bool cancel_stale = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!cancel_ && !finish_issued_ && read_in_flight_ && read_active_ &&
        read_epoch_ == epoch && !read_timer_.valid()) {
      read_timer_ = std::move(timer);
    } else {
      cancel_stale = true;
    }
  }
  if (cancel_stale && timer.valid()) timer.cancel();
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
  return rpc_->Finish().then(
      [s = shared_from_this()](future<Status> f) mutable {
        s.reset();
        return f.get();
      });
}

bool OpenStream::BeginOp() {
  std::lock_guard<std::mutex> lk(mu_);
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

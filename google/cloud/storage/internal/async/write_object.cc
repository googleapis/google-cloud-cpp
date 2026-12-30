// Copyright 2025 Google LLC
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

#include "google/cloud/storage/internal/async/write_object.h"
#include "google/cloud/internal/make_status.h"
#include "absl/strings/str_cat.h"
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

WriteObject::WriteObject(std::unique_ptr<StreamingRpc> rpc,
                         google::storage::v2::BidiWriteObjectRequest request)
    : rpc_(std::move(rpc)), initial_request_(std::move(request)) {}

future<StatusOr<WriteObject::WriteResult>> WriteObject::Call() {
  promise_ = promise<StatusOr<WriteResult>>([w = WeakFromThis()] {
    if (std::shared_ptr<WriteObject> self = w.lock()) self->Cancel();
  });
  future<StatusOr<WriteResult>> f = promise_.get_future();
  StreamingRpc* raw = rpc_.get();
  raw->Start().then([w = WeakFromThis()](future<bool> start_future) {
    if (std::shared_ptr<WriteObject> self = w.lock()) {
      self->OnStart(start_future.get());
    }
  });
  return f;
}

std::weak_ptr<WriteObject> WriteObject::WeakFromThis() {
  return shared_from_this();
}

void WriteObject::Cancel() {
  std::unique_lock<std::mutex> lk(mu_);
  if (cancelled_ || rpc_ == nullptr || finish_called_) return;
  cancelled_ = true;
  ++cancels_in_flight_;
  StreamingRpc* raw = rpc_.get();
  lk.unlock();
  raw->Cancel();
  lk.lock();
  --cancels_in_flight_;
  MaybeStartFinishLocked(std::move(lk));
}

void WriteObject::OnStart(bool ok) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!ok || cancelled_) {
    finish_requested_ = true;
    return MaybeStartFinishLocked(std::move(lk));
  }
  StreamingRpc* raw = rpc_.get();
  lk.unlock();
  raw->Write(initial_request_, grpc::WriteOptions{})
      .then([w = WeakFromThis()](future<bool> write_future) {
        if (std::shared_ptr<WriteObject> self = w.lock()) {
          self->OnWrite(write_future.get());
        }
      });
}

void WriteObject::OnWrite(bool ok) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!ok || cancelled_) {
    finish_requested_ = true;
    return MaybeStartFinishLocked(std::move(lk));
  }
  StreamingRpc* raw = rpc_.get();
  lk.unlock();
  raw->Read().then(
      [w = WeakFromThis()](
          future<std::optional<google::storage::v2::BidiWriteObjectResponse>>
              read_future) {
        if (std::shared_ptr<WriteObject> self = w.lock()) {
          self->OnRead(read_future.get());
        }
      });
}

void WriteObject::OnRead(
    std::optional<google::storage::v2::BidiWriteObjectResponse> response) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!response || cancelled_) {
    finish_requested_ = true;
    return MaybeStartFinishLocked(std::move(lk));
  }
  if (response->has_write_handle() &&
      !response->write_handle().handle().empty()) {
    latest_write_handle_ = response->write_handle();
  }
  if (initial_request_.state_lookup() && !response->has_resource() &&
      !response->has_persisted_size()) {
    StreamingRpc* raw = rpc_.get();
    lk.unlock();
    raw->Read().then(
        [w = WeakFromThis()](
            future<std::optional<google::storage::v2::BidiWriteObjectResponse>>
                read_future) {
          if (std::shared_ptr<WriteObject> self = w.lock()) {
            self->OnRead(read_future.get());
          }
        });
    return;
  }
  // Preserve a handle from an earlier handle-only reply on persisted_size
  // responses, but never attach a handle to a finalized resource-only reply.
  if ((!response->has_write_handle() ||
       response->write_handle().handle().empty()) &&
      !response->has_resource() && latest_write_handle_.has_value()) {
    *response->mutable_write_handle() = *std::move(latest_write_handle_);
  }
  std::unique_ptr<StreamingRpc> rpc = std::move(rpc_);
  google::storage::v2::BidiWriteObjectRequest request =
      std::move(initial_request_);
  lk.unlock();
  promise_.set_value(
      WriteResult{std::move(rpc), std::move(*response), std::move(request)});
}

void WriteObject::MaybeStartFinishLocked(std::unique_lock<std::mutex> lk) {
  if (!finish_requested_ || finish_called_ || cancels_in_flight_ > 0) return;
  finish_called_ = true;
  StreamingRpc* raw = rpc_.get();
  lk.unlock();
  raw->Finish().then([w = WeakFromThis()](future<Status> finish_future) {
    if (std::shared_ptr<WriteObject> self = w.lock()) {
      self->OnFinish(finish_future.get());
    }
  });
}

void WriteObject::OnFinish(Status status) {
  bool cancelled = false;
  {
    std::unique_lock<std::mutex> lk(mu_);
    cancelled = cancelled_;
  }
  if (!status.ok()) return promise_.set_value(std::move(status));
  if (cancelled) {
    return promise_.set_value(google::cloud::internal::CancelledError(
        "upload cancelled", GCP_ERROR_INFO()));
  }
  // This should not happen, it indicates an EOF on the stream, but we
  // did not ask to close it.
  promise_.set_value(google::cloud::internal::InternalError(
      "could not open stream, but the stream closed successfully",
      GCP_ERROR_INFO()));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

// Copyright 2026 Google LLC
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

#include "google/cloud/storage/internal/async/connection_metrics.h"
#include "google/cloud/storage/async/object_descriptor_connection.h"
#include "google/cloud/storage/async/object_responses.h"
#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/async/rewriter_connection.h"
#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/internal/async/operation_metrics_state.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/storage/v2/storage.pb.h"
#include <memory>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

class AsyncMetricsConnection : public storage::AsyncConnection {
 public:
  AsyncMetricsConnection(std::shared_ptr<storage::AsyncConnection> impl,
                         std::shared_ptr<OperationMetrics> metrics)
      : impl_(std::move(impl)), metrics_(std::move(metrics)) {}

  ~AsyncMetricsConnection() override = default;

  Options options() const override { return impl_->options(); }

  future<StatusOr<google::storage::v2::Bucket>> GetBucket(
      GetBucketParams p) override {
    return WrapUnaryStatusOr<google::storage::v2::Bucket>(
        "GetBucket", "AsyncClient::GetBucket",
        "google.storage.v2.Storage/GetBucket",
        [&] { return impl_->GetBucket(std::move(p)); });
  }

  future<StatusOr<google::storage::v2::Object>> InsertObject(
      InsertObjectParams p) override {
    return WrapUnaryStatusOr<google::storage::v2::Object>(
        "WriteObject", "AsyncClient::InsertObject",
        "google.storage.v2.Storage/WriteObject",
        [&] { return impl_->InsertObject(std::move(p)); });
  }

  // Streaming handle wrappers (`Open`, `ReadObject`, uploads, `RewriteObject`)
  // are forwarded unchanged here and will be instrumented in follow-up changes.
  future<StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>> Open(
      OpenParams p) override {
    return impl_->Open(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>> ReadObject(
      ReadObjectParams p) override {
    return impl_->ReadObject(std::move(p));
  }

  future<StatusOr<storage::ReadPayload>> ReadObjectRange(
      ReadObjectParams p) override {
    return WrapUnaryStatusOr<storage::ReadPayload>(
        "ReadObject", "AsyncClient::ReadObjectRange",
        "google.storage.v2.Storage/ReadObject",
        [&] { return impl_->ReadObjectRange(std::move(p)); });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartAppendableObjectUpload(AppendableUploadParams p) override {
    return impl_->StartAppendableObjectUpload(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeAppendableObjectUpload(AppendableUploadParams p) override {
    return impl_->ResumeAppendableObjectUpload(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartUnbufferedUpload(UploadParams p) override {
    return impl_->StartUnbufferedUpload(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartBufferedUpload(UploadParams p) override {
    return impl_->StartBufferedUpload(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeUnbufferedUpload(ResumeUploadParams p) override {
    return impl_->ResumeUnbufferedUpload(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeBufferedUpload(ResumeUploadParams p) override {
    return impl_->ResumeBufferedUpload(std::move(p));
  }

  future<StatusOr<google::storage::v2::Object>> ComposeObject(
      ComposeObjectParams p) override {
    return WrapUnaryStatusOr<google::storage::v2::Object>(
        "ComposeObject", "AsyncClient::ComposeObject",
        "google.storage.v2.Storage/ComposeObject",
        [&] { return impl_->ComposeObject(std::move(p)); });
  }

  future<Status> DeleteObject(DeleteObjectParams p) override {
    std::shared_ptr<AsyncOperationState> state =
        std::make_shared<AsyncOperationState>(
            metrics_, "DeleteObject", "AsyncClient::DeleteObject",
            "google.storage.v2.Storage/DeleteObject");
    return impl_->DeleteObject(std::move(p))
        .then([state = std::move(state)](future<Status> f) -> Status {
          Status status = f.get();
          state->RecordOnce(status);
          return status;
        });
  }

  std::shared_ptr<storage::AsyncRewriterConnection> RewriteObject(
      RewriteObjectParams p) override {
    return impl_->RewriteObject(std::move(p));
  }

 private:
  template <typename T, typename Fn>
  future<StatusOr<T>> WrapUnaryStatusOr(std::string_view operation,
                                        std::string_view client_method,
                                        std::string_view rpc_method,
                                        Fn&& start_fn) const {
    std::shared_ptr<AsyncOperationState> state =
        std::make_shared<AsyncOperationState>(metrics_, operation,
                                              client_method, rpc_method);
    return std::forward<Fn>(start_fn)().then(
        [state = std::move(state)](future<StatusOr<T>> f) -> StatusOr<T> {
          StatusOr<T> result = f.get();
          state->RecordOnce(result.status());
          return result;
        });
  }

  std::shared_ptr<storage::AsyncConnection> impl_;
  std::shared_ptr<OperationMetrics> metrics_;
};

}  // namespace

std::shared_ptr<storage::AsyncConnection> MakeMetricsAsyncConnection(
    std::shared_ptr<storage::AsyncConnection> impl,
    std::shared_ptr<OperationMetrics> metrics) {
  if (!metrics) return impl;
  return std::make_shared<AsyncMetricsConnection>(std::move(impl),
                                                  std::move(metrics));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

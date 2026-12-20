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

#include "google/cloud/storage/internal/async/open_object.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/grpc/scale_stall_timeout.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/internal/async_read_write_stream_timeout.h"
#include "google/cloud/internal/make_status.h"
#include "absl/strings/str_cat.h"
#include <opentelemetry/context/runtime_context.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

std::string RequestParams(
    google::storage::v2::BidiReadObjectRequest const& request) {
  auto const& read_spec = request.read_object_spec();
  if (read_spec.has_routing_token()) {
    return absl::StrCat("bucket=", read_spec.bucket(),
                        "&routing_token=", read_spec.routing_token());
  }
  return absl::StrCat("bucket=", read_spec.bucket());
}

std::function<void()> MakeAsyncGrpcStallCallback(
    std::shared_ptr<DebugRequestMetrics> const& debug_metrics,
    std::shared_ptr<grpc::ClientContext> const& ctx, std::string_view operation,
    std::string_view rpc_method, std::chrono::milliseconds stall_timeout) {
  if (!debug_metrics || !ctx ||
      stall_timeout <= std::chrono::milliseconds::zero()) {
    return {};
  }
  return [metrics = debug_metrics, ctx, op = std::string(operation),
          method = std::string(rpc_method), stall_timeout,
          otel_ctx = opentelemetry::context::RuntimeContext::GetCurrent(),
          fired = std::make_shared<std::atomic<bool>>(false)]() {
    if (fired->exchange(true, std::memory_order_acq_rel)) return;
    metrics->RecordGrpcStallDuration(
        {op, method, NetworkPathOfPeer(ctx->peer())}, stall_timeout, otel_ctx);
  };
}

OpenObject::OpenObject(storage_internal::StorageStub& stub, CompletionQueue& cq,
                       std::shared_ptr<grpc::ClientContext> context,
                       google::cloud::internal::ImmutableOptions options,
                       google::storage::v2::BidiReadObjectRequest request)
    : OpenObject(stub, cq, std::move(context), std::move(options),
                 std::move(request), {}) {}

OpenObject::OpenObject(
    storage_internal::StorageStub& stub, CompletionQueue& cq,
    std::shared_ptr<grpc::ClientContext> context,
    google::cloud::internal::ImmutableOptions options,
    google::storage::v2::BidiReadObjectRequest request,
    std::shared_ptr<DebugRequestMetrics> const& debug_metrics)
    : rpc_(CreateStream(stub, cq, std::move(context), std::move(options),
                        request, debug_metrics)),
      initial_request_(std::move(request)) {}

future<StatusOr<OpenStreamResult>> OpenObject::Call() {
  promise_ = promise<StatusOr<OpenStreamResult>>([w = WeakFromThis()] {
    if (std::shared_ptr<OpenObject> self = w.lock()) self->OnCancel();
  });
  future<StatusOr<OpenStreamResult>> future = promise_.get_future();
  rpc_->Start().then([w = WeakFromThis()](auto f) {
    if (auto self = w.lock()) self->OnStart(f.get());
  });
  return future;
}

std::weak_ptr<OpenObject> OpenObject::WeakFromThis() {
  return shared_from_this();
}

std::shared_ptr<OpenStream> OpenObject::CreateStream(
    storage_internal::StorageStub& stub, CompletionQueue& cq,
    std::shared_ptr<grpc::ClientContext> context,
    google::cloud::internal::ImmutableOptions options,
    google::storage::v2::BidiReadObjectRequest const& request,
    std::shared_ptr<DebugRequestMetrics> const& debug_metrics) {
  auto p = RequestParams(request);
  if (!p.empty()) context->AddMetadata("x-goog-request-params", std::move(p));
  std::chrono::milliseconds const timeout = ScaleStallTimeout(
      options->get<storage::DownloadStallTimeoutOption>(),
      options->get<storage::DownloadStallMinimumRateOption>(),
      google::storage::v2::ServiceConstants::MAX_READ_CHUNK_BYTES);
  std::function<void()> on_stall = MakeAsyncGrpcStallCallback(
      debug_metrics, context, "ReadObject",
      "google.storage.v2.Storage/BidiReadObject", timeout);
  std::unique_ptr<OpenStream::StreamingRpc> rpc =
      stub.AsyncBidiReadObject(cq, std::move(context), std::move(options));
  // `OpenStream` applies the read timeout, because a `Read()` on an idle stream
  // may wait for server-initiated messages indefinitely.
  rpc = std::make_unique<
      google::cloud::internal::AsyncStreamingReadWriteRpcTimeout<
          google::storage::v2::BidiReadObjectRequest,
          google::storage::v2::BidiReadObjectResponse>>(
      cq, timeout, std::chrono::milliseconds(0), timeout, std::move(rpc),
      on_stall);
  return std::make_shared<OpenStream>(std::move(rpc), cq, timeout,
                                      std::move(on_stall));
}

void OpenObject::OnStart(bool ok) {
  if (!ok) return DoFinish();
  rpc_->Write(initial_request_).then([w = WeakFromThis()](auto f) {
    if (auto self = w.lock()) self->OnWrite(f.get());
  });
}

void OpenObject::OnWrite(bool ok) {
  if (!ok) return DoFinish();
  rpc_->Read().then([w = WeakFromThis()](auto f) {
    if (auto self = w.lock()) self->OnRead(f.get());
  });
}

void OpenObject::OnRead(
    std::optional<google::storage::v2::BidiReadObjectResponse> response) {
  if (!response) return DoFinish();
  State expected = State::kOpening;
  if (!state_.compare_exchange_strong(expected, State::kCommitted)) {
    rpc_->Cancel();
    return DoFinish();
  }
  promise_.set_value(OpenStreamResult{std::move(rpc_), std::move(*response)});
}

void OpenObject::OnCancel() {
  State expected = State::kOpening;
  if (!state_.compare_exchange_strong(expected, State::kCancelled)) return;
  rpc_->Cancel();
}

void OpenObject::DoFinish() {
  rpc_->Finish().then([w = WeakFromThis()](auto f) {
    if (auto self = w.lock()) self->OnFinish(f.get());
  });
}

void OpenObject::OnFinish(Status status) {
  if (state_.load() == State::kCancelled) {
    promise_.set_value(google::cloud::internal::CancelledError(
        "Stream cancelled while opening", GCP_ERROR_INFO()));
    return;
  }
  if (!status.ok()) return promise_.set_value(std::move(status));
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

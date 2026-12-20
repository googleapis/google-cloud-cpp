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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPEN_OBJECT_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPEN_OBJECT_H

#include "google/cloud/storage/internal/async/open_stream.h"
#include "google/cloud/storage/internal/storage_stub.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include "google/storage/v2/storage.pb.h"
#include <grpcpp/grpcpp.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class DebugRequestMetrics;

/// Computes the `x-goog-request-params` for a bidi streaming read.
std::string RequestParams(
    google::storage::v2::BidiReadObjectRequest const& request);

/// Returns an at-most-once callback (the fired guard is shared across copies)
/// recording `gcp.storage.client.stall.duration` when @p debug_metrics is
/// non-null,
/// @p ctx is non-null, and @p stall_timeout is positive. Captures the current
/// OpenTelemetry `Context` at creation time and reads `ctx->peer()` when
/// invoked (callers should invoke it only after stream completion).
std::function<void()> MakeAsyncGrpcStallCallback(
    std::shared_ptr<DebugRequestMetrics> const& debug_metrics,
    std::shared_ptr<grpc::ClientContext> const& ctx, std::string_view operation,
    std::string_view rpc_method, std::chrono::milliseconds stall_timeout);

/**
 * Performs a single attempt to open a bidi-streaming read RPC.
 *
 * Before we can use a bidi-streaming read RPC we must call `Start()`, and
 * send the initial message via `Write()`.
 *
 * Using C++20 coroutines we would write this as:
 *
 * @code
 * using StreamingRpc = google::cloud::AsyncStreamingReadWriteRpc<
 *     google::storage::v2::BidiReadObjectRequest,
 *     google::storage::v2::BidiReadObjectResponse>;
 *
 * struct Result {
 *   std::unique_ptr<StreamingRpc> rpc;
 *   google::storage::v2::BidiReadObjectResponse response;
 * };
 *
 * future<StatusOr<Result>> Open(
 *     storage_internal::StorageStub& stub,
 *     CompletionQueue& cq,
 *     std::shared_ptr<grpc::ClientContext> context,
 *     google::cloud::internal::ImmutableOptions options,
 *     google::storage::v2::BidiReadObjectRequest request) {
 *   context->AddMetadata("x-goog-request-params", RequestParams(request));
 *   auto rpc = stub->AsyncBidiReadObject(
 *       cq, std::move(context), std::move(options));
 *   auto start = co_await rpc->Start();
 *   if (!start) co_return co_await rpc->Finish();
 *   auto write = co_await rpc->Write(request, grpc::WriteOptions{});
 *   if (!write) co_return co_await rpc->Finish();
 *   auto read = co_await rpc->Read();
 *   if (!read) co_return co_await rpc->Finish();
 *   co_return Result{std::move(rpc), std::move(*read)};
 * }
 * @endcode
 *
 * As usual, all `co_await` calls because a callback. And all `co_return` calls
 * must set the value in an explicit `google::cloud::promise<>` object.
 */
class OpenObject : public std::enable_shared_from_this<OpenObject> {
 public:
  /// Create a coroutine to create an open a bidi streaming read RPC.
  OpenObject(storage_internal::StorageStub& stub, CompletionQueue& cq,
             std::shared_ptr<grpc::ClientContext> context,
             google::cloud::internal::ImmutableOptions options,
             google::storage::v2::BidiReadObjectRequest request);
  OpenObject(storage_internal::StorageStub& stub, CompletionQueue& cq,
             std::shared_ptr<grpc::ClientContext> context,
             google::cloud::internal::ImmutableOptions options,
             google::storage::v2::BidiReadObjectRequest request,
             std::shared_ptr<DebugRequestMetrics> const& debug_metrics);

  /// Start the coroutine.
  future<StatusOr<OpenStreamResult>> Call();

 private:
  enum class State { kOpening, kCommitted, kCancelled };

  std::weak_ptr<OpenObject> WeakFromThis();

  static std::shared_ptr<OpenStream> CreateStream(
      storage_internal::StorageStub& stub, CompletionQueue& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::BidiReadObjectRequest const& request,
      std::shared_ptr<DebugRequestMetrics> const& debug_metrics);

  void OnStart(bool ok);
  void OnWrite(bool ok);
  void OnRead(
      std::optional<google::storage::v2::BidiReadObjectResponse> response);
  void OnCancel();
  void DoFinish();
  void OnFinish(Status status);

  std::shared_ptr<OpenStream> rpc_;
  promise<StatusOr<OpenStreamResult>> promise_{null_promise_t{}};
  google::storage::v2::BidiReadObjectRequest initial_request_;
  std::atomic<State> state_{State::kOpening};
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPEN_OBJECT_H

// Copyright 2026 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_METRICS_STUB_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_METRICS_STUB_H

#include "google/cloud/storage/internal/storage_stub.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/internal/clock.h"
#include <grpcpp/grpcpp.h>
#include <map>
#include <memory>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class AttemptMetrics;
class AttemptTimingMetrics;
class DebugRequestMetrics;
class ServerUnreachedMetrics;

/// Internal option carrying the per-invocation idempotency token
/// (`x-goog-gcs-idempotency-token`) for retry tracking in `StorageMetricsStub`,
/// because `grpc::ClientContext` does not expose outgoing client metadata.
/// Populated via `AttemptIdempotencyToken()` in `GrpcStub` and
/// `SetAttemptIdempotencyToken()` / `WithAttemptIdempotencyToken()` in
/// `AsyncConnectionImpl` and `RewriterConnectionImpl` when OpenTelemetry
/// metrics are enabled on the client. Async RPCs that do not otherwise send
/// `x-goog-gcs-idempotency-token` carry this option solely for in-process retry
/// tracking without adding the wire header. Among streaming async RPCs,
/// appendable uploads, buffered resumable uploads, failed-stream `Open`
/// resumes, and `ReadObject` reuse the token across mid-stream resumes; `Open`
/// hedges, independent subsequent streams, clean reopens, and unbuffered
/// resumable uploads generate a fresh token per stream open.
/// On the sync path, `ReadObject` omits `GrpcAttemptIdempotencyTokenOption`
/// because `RetryObjectReadSource::MakeChild()` invokes the read factory again
/// on each resume, generating a new idempotency token each time; `UploadChunk`
/// omits the header, and ACL mutations via `Modify*AccessControl` generate a
/// new token per step.
struct GrpcAttemptIdempotencyTokenOption {
  using Type = std::string;
};

/// Recorders used by `MakeStorageMetricsStub()` to emit per-attempt gRPC
/// OpenTelemetry Storage metrics (`rpc.client.call.duration`,
/// `gcp.storage.client.attempts`, `gcp.storage.client.errors`,
/// `gcp.storage.client.retries`, `gcp.storage.client.ttfb`,
/// `gcp.storage.client.server.unreached`, and, when `debug_request_metrics` is
/// non-null, `gcp.storage.client.request.active`).
struct GrpcAttemptMetricsConfig {
  std::shared_ptr<AttemptMetrics> attempt_metrics = nullptr;
  std::shared_ptr<AttemptTimingMetrics> attempt_timing_metrics = nullptr;
  std::shared_ptr<ServerUnreachedMetrics> server_unreached_metrics = nullptr;
  std::shared_ptr<DebugRequestMetrics> debug_request_metrics = nullptr;
  /// Optional monotonic clock for duration/TTFB measurements (defaults to a
  /// real `SteadyClock` when null). Tests may inject `FakeSteadyClock`.
  std::shared_ptr<google::cloud::internal::SteadyClock> clock = nullptr;
};

/// Wraps @p child in a `StorageStub` decorator that emits per-attempt gRPC
/// OpenTelemetry metrics (and `gcp.storage.client.request.active` when
/// `config.debug_request_metrics` is non-null) for all Storage gRPC requests.
///
/// Returns @p child unchanged when @p child is null or all recorders in
/// @p config are null.
std::shared_ptr<StorageStub> MakeStorageMetricsStub(
    std::shared_ptr<StorageStub> child, GrpcAttemptMetricsConfig config);

/// Returns true if @p initial or @p trailing server metadata proves the RPC
/// reached a Storage backend on @p network_path. Exposed for unit testing.
bool HasStorageGrpcResponseMetadata(
    std::multimap<grpc::string_ref, grpc::string_ref> const& initial,
    std::multimap<grpc::string_ref, grpc::string_ref> const& trailing,
    std::string_view network_path);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_METRICS_STUB_H

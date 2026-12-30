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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_REST_METRICS_REST_CLIENT_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_REST_METRICS_REST_CLIENT_H

#include "google/cloud/storage/version.h"
#include "google/cloud/internal/rest_client.h"
#include <memory>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class AttemptMetrics;
class AttemptTimingMetrics;
class DebugRequestMetrics;
class HttpAttemptTimingMetrics;
class NetworkMetrics;
class ServerUnreachedMetrics;

/// Internal option set via `OptionsSpan` by `RestStub` resumable upload session
/// RPCs (`QueryResumableUpload`, `UploadChunk`, `DeleteResumableUpload`) so
/// `MakeMetricsRestClient()` recognizes `PUT` 308 and `DELETE` 499 as `"OK"`
/// (and classifies the operation and upload-TTFB gating) even when the session
/// URL is a relative path that does not match the canonical upload template.
struct ResumableUploadSessionRequestOption {
  using Type = bool;
};

/// Recorders used by `MakeMetricsRestClient()` to emit per-attempt HTTP
/// OpenTelemetry Storage metrics (`gcp.storage.client.attempts`,
/// `gcp.storage.client.errors`, `gcp.storage.client.retries`,
/// `gcp.storage.client.ttfb`, `http.client.request.duration`,
/// `gcp.storage.client.server.unreached`, and, when `network_metrics` is
/// non-null, `gcp.storage.client.network.dns.lookup.duration`,
/// `gcp.storage.client.network.tcp.connect.duration`, and
/// `gcp.storage.client.network.tls.handshake.duration` from `RestContext`, and,
/// when `debug_request_metrics` is non-null,
/// `gcp.storage.client.request.active`).
struct RestAttemptMetricsConfig {
  std::shared_ptr<AttemptMetrics> attempt_metrics;
  std::shared_ptr<AttemptTimingMetrics> attempt_timing_metrics;
  std::shared_ptr<HttpAttemptTimingMetrics> http_attempt_timing_metrics;
  std::shared_ptr<ServerUnreachedMetrics> server_unreached_metrics;
  std::shared_ptr<NetworkMetrics> network_metrics;
  std::shared_ptr<DebugRequestMetrics> debug_request_metrics;
};

/// Wraps @p child in a `RestClient` decorator that emits per-attempt HTTP
/// OpenTelemetry metrics (and HTTP DNS/TCP/TLS timing debug metrics when
/// `config.network_metrics` is non-null; `network.io` is omitted because
/// `RestContext` does not expose socket-layer wire bytes below TLS, plus
/// `gcp.storage.client.request.active` when `config.debug_request_metrics` is
/// non-null) for all Storage REST requests.
///
/// When `config.network_metrics` is non-null, pre-existing `namelookup_time`,
/// `connect_time`, and `appconnect_time` values on `RestContext` are reset
/// before forwarding each request so reused contexts cannot replay stale
/// samples. Because libcurl accumulates `CURLINFO_*_TIME_T` across hops when
/// redirects are followed, recorded deltas reflect cumulative redirect totals.
///
/// Returns @p child unchanged when @p child is null or all recorders in
/// @p config are null.
std::shared_ptr<rest_internal::RestClient> MakeMetricsRestClient(
    std::shared_ptr<rest_internal::RestClient> child,
    RestAttemptMetricsConfig config);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_REST_METRICS_REST_CLIENT_H

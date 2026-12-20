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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_DEBUG_REQUEST_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_DEBUG_REQUEST_METRICS_H

#include "google/cloud/storage/version.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Labels for recording a client-side stall watchdog abort
/// (`gcp.storage.client.stall.duration`).
struct StallDurationLabels {
  std::string_view operation;
  std::string_view rpc_method;
  std::string_view network_path;
};

/// Thread-safe recorder for request-level debug OpenTelemetry Storage metrics:
/// - `gcp.storage.client.request.active`
/// - `gcp.storage.client.stall.duration`
/// - `gcp.storage.client.auth.credential_refresh.duration`
///
/// A single instance can be shared across gRPC and HTTP transports. When
/// constructed with a null provider, all methods are no-ops.
class DebugRequestMetrics {
 public:
  DebugRequestMetrics(
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider,
      std::string server_address);

  /// Increments `gcp.storage.client.request.active` by `+1` for an in-flight
  /// gRPC attempt (`rpc.system.name = "grpc"`). Omits `network.path` so start
  /// and finish deltas always share the same label set.
  void IncrementGrpcActiveRequests(
      std::string_view operation,
      opentelemetry::context::Context const& ctx) const;

  /// Decrements `gcp.storage.client.request.active` by `-1` when a gRPC attempt
  /// finishes (`rpc.system.name = "grpc"`).
  void DecrementGrpcActiveRequests(
      std::string_view operation,
      opentelemetry::context::Context const& ctx) const;

  /// Increments `gcp.storage.client.request.active` by `+1` for an in-flight
  /// HTTP attempt (`rpc.system.name = "http"`).
  void IncrementHttpActiveRequests(
      std::string_view operation,
      opentelemetry::context::Context const& ctx) const;

  /// Decrements `gcp.storage.client.request.active` by `-1` when an HTTP
  /// attempt finishes (`rpc.system.name = "http"`).
  void DecrementHttpActiveRequests(
      std::string_view operation,
      opentelemetry::context::Context const& ctx) const;

  /// Records the effective stall timeout threshold for a gRPC attempt
  /// (`rpc.system.name = "grpc"`). Callers must only invoke this on
  /// stall-timeout aborts (`TransferStallTimeoutOption` /
  /// `DownloadStallTimeoutOption`). Intentionally scoped to data-transfer and
  /// resumable-upload control RPCs (`ReadObject`, `BidiReadObject`,
  /// `WriteObject`, `BidiWriteObject`, `StartResumableWrite`,
  /// `QueryWriteStatus`); `DeleteResumableUpload` and other unary metadata RPCs
  /// are excluded. Negative durations are clamped to `0.0`.
  void RecordGrpcStallDuration(
      StallDurationLabels const& labels,
      std::chrono::steady_clock::duration stall_timeout,
      opentelemetry::context::Context const& ctx) const;

  /// Records the effective stall timeout threshold for an HTTP attempt
  /// (`rpc.system.name = "http"`). Callers must only invoke this on
  /// stall-timeout aborts (`TransferStallTimeoutOption` /
  /// `DownloadStallTimeoutOption`). Intentionally scoped to data-transfer and
  /// resumable-upload control RPCs (`ReadObject`, `WriteObject`,
  /// `StartResumableWrite`, `QueryWriteStatus`); `DeleteResumableUpload` and
  /// other unary metadata RPCs are excluded. Negative durations are clamped to
  /// `0.0`.
  void RecordHttpStallDuration(
      StallDurationLabels const& labels,
      std::chrono::steady_clock::duration stall_timeout,
      opentelemetry::context::Context const& ctx) const;

  /// Records `gcp.storage.client.auth.credential_refresh.duration`. Omits
  /// `server.address` and `rpc.system.name` per specification. Callers should
  /// instrument the underlying refresh `Credentials` below `CachedCredentials`
  /// so threads waiting on the cache mutex are not counted as refreshes.
  /// Successful cache hits (`error_type == "OK"` and `elapsed < 1ms`) are
  /// ignored so the histogram reflects actual network token refreshes and
  /// failures. Negative error durations are clamped to `0.0`.
  void RecordAuthCredentialRefreshDuration(
      std::string_view error_type, std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

 private:
  void AddActiveRequestsImpl(std::string_view rpc_system,
                             std::string_view operation, std::int64_t delta,
                             opentelemetry::context::Context const& ctx) const;

  void RecordStallDurationImpl(
      std::string_view rpc_system, StallDurationLabels const& labels,
      std::chrono::steady_clock::duration stall_timeout,
      opentelemetry::context::Context const& ctx) const;

  std::string client_version_;
  std::string server_address_;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter_;
  opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::UpDownCounter<std::int64_t>>
      request_active_;
  opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>
      stall_duration_;
  opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>
      auth_credential_refresh_duration_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_DEBUG_REQUEST_METRICS_H

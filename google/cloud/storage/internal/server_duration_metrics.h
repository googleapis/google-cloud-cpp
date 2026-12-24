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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_SERVER_DURATION_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_SERVER_DURATION_METRICS_H

#include "google/cloud/storage/version.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <chrono>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Labels for recording server-reported processing duration
/// (`gcp.storage.client.server.duration`).
struct ServerDurationLabels {
  std::string_view operation;
  std::string_view network_path;
};

/// Thread-safe recorder for the `gcp.storage.client.server.duration`
/// OpenTelemetry Storage debug histogram. A single instance can be shared
/// across gRPC and HTTP transports via `RecordGrpcServerDuration` and
/// `RecordHttpServerDuration`.
/// When constructed with a null provider, all methods are no-ops.
///
/// Currently unwired (the metric is not emitted yet): gRPC C++ does not expose
/// `grpc-server-stats-bin` in
/// `grpc::ClientContext::GetServerTrailingMetadata()`, and standard Cloud
/// Storage HTTP responses do not emit `X-Goog-Gfe-Service-Time`. Wire this
/// recorder once server-reported timing is exposed by the transport and
/// service.
class ServerDurationMetrics {
 public:
  ServerDurationMetrics(
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider,
      std::string server_address);

  /// Records server-reported duration for a gRPC attempt
  /// (`rpc.system.name = "grpc"`). Callers must only invoke this when a
  /// server-reported duration is present and successfully extracted, and must
  /// not call it when absent, malformed, or on pre-response failures. Error
  /// responses (non-OK gRPC status) and post-header cancelled attempts are
  /// still recorded when a duration is reported. Negative durations are clamped
  /// to `0.0`; non-finite values are ignored.
  void RecordGrpcServerDuration(
      ServerDurationLabels const& labels,
      std::chrono::duration<double> duration,
      opentelemetry::context::Context const& ctx) const;

  /// Records server-reported duration for an HTTP attempt
  /// (`rpc.system.name = "http"`). Callers must only invoke this when a
  /// server-reported duration is present and successfully extracted, and must
  /// not call it when absent, malformed, or on pre-response failures. Error
  /// responses (4xx/5xx) and post-header cancelled attempts are still recorded
  /// when a duration is reported. Negative durations are clamped to `0.0`;
  /// non-finite values are ignored.
  void RecordHttpServerDuration(
      ServerDurationLabels const& labels,
      std::chrono::duration<double> duration,
      opentelemetry::context::Context const& ctx) const;

 private:
  void RecordServerDurationImpl(
      std::string_view rpc_system, ServerDurationLabels const& labels,
      std::chrono::duration<double> duration,
      opentelemetry::context::Context const& ctx) const;

  std::string client_version_;
  std::string server_address_;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter_;
  opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>
      server_duration_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_SERVER_DURATION_METRICS_H

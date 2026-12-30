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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TELEMETRY_SESSION_TRACER_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TELEMETRY_SESSION_TRACER_H

#include "google/cloud/bigtable/version.h"
#include "google/cloud/version.h"
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#endif
#include <cstdint>
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace telemetry {

/// Opaque wrapper around an OpenTelemetry `MeterProvider` so
/// `SessionTracerConfig` keeps an ODR-invariant layout regardless of whether
/// `GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS` is defined in a given
/// translation unit.
struct MeterProviderHolder;

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
/// Wraps @p provider in an opaque handle suitable for
/// `SessionTracerConfig::meter_provider`. Returns `nullptr` if @p provider is
/// null.
std::shared_ptr<MeterProviderHolder> MakeMeterProviderHolder(
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
        provider);

/// Extracts the underlying `MeterProvider` from @p holder, or returns null if
/// @p holder is null.
opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
GetMeterProvider(std::shared_ptr<MeterProviderHolder> const& holder);
#endif

/// Configuration for `SessionTracer` passed from `SessionsDataConnection`
/// (`MetricsOperationContextFactory`) to `SessionPoolImpl`.
struct SessionTracerConfig {
  std::shared_ptr<MeterProviderHolder> meter_provider;
  std::string project_id;
  std::string instance_id;
  std::string app_profile_id = "default";
  std::string client_name = "cpp.Bigtable/" + bigtable::version_string();
  std::string client_uid;
  std::string client_project;
  std::string region;
  std::string cloud_platform;
  std::string host_id;
  std::string host_name;
  std::string session_type = "SESSION_TYPE_TABLE";
  std::string session_name = "default";
  /// When `true` (default), registers short OTel instrument names (e.g.,
  /// `"session/open_latencies"`), matching `MetricsOperationContextFactory`'s
  /// `MetricNameFormatterOption` which prepends
  /// `"bigtable.googleapis.com/internal/client/"`. Set to `false` only with a
  /// standalone `MeterProvider` that does not apply a metric-name prefix;
  /// setting `false` with `MetricsOperationContextFactory` would double-prefix
  /// metric names.
  bool use_short_instrument_names = true;
};

struct SessionsTracerConfigOption {
  using Type = SessionTracerConfig;
};

struct OpenLatencyAttributes {
  std::string transport_type;
  std::string status = "OK";
  std::string session_type;
  std::string afe_location;
  std::string session_name;
};

struct DurationAttributes {
  std::string transport_type;
  std::string status = "OK";
  std::string session_type;
  std::string afe_location;
  std::string session_name;
  std::string closing_reason = "USER";
  std::string vrpcs = "none";
  std::string ready = "false";
};

struct UptimeAttributes {
  std::string transport_type;
  std::string session_type;
  std::string ready = "true";
  std::string afe_location;
  std::string session_name;
};

struct TransportLatencyAttributes {
  std::string transport_type;
  std::string session_type;
  std::string afe_location;
  std::string session_name;
  std::string method = "Bigtable.ReadRow";
};

/// Atomic, tear-free diagnostic snapshot of `SessionTracer` counters and most
/// recently recorded values/attributes.
struct SessionTracerSnapshot {
  std::uint64_t open_count = 0;
  std::uint64_t close_count = 0;
  std::uint64_t uptime_sample_count = 0;
  std::uint64_t vrpc_count = 0;
  double last_open_latency_ms = 0.0;
  double last_duration_ms = 0.0;
  double last_uptime_ms = 0.0;
  double last_transport_latency_ms = 0.0;
  OpenLatencyAttributes last_open_attributes;
  DurationAttributes last_duration_attributes;
  UptimeAttributes last_uptime_attributes;
  TransportLatencyAttributes last_transport_attributes;
};

/// Emits session-scoped and transport-scoped histograms via `opentelemetry-cpp`
/// when `GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS` is enabled, and maintains
/// synchronized diagnostic counters/snapshots.
class SessionTracer {
 public:
  SessionTracer();
  explicit SessionTracer(SessionTracerConfig config);
  ~SessionTracer();

  SessionTracer(SessionTracer const&) = delete;
  SessionTracer& operator=(SessionTracer const&) = delete;
  SessionTracer(SessionTracer&&) = delete;
  SessionTracer& operator=(SessionTracer&&) = delete;

  void Configure(SessionTracerConfig config);

  void RecordSessionOpenLatencyMs(double ms);
  void RecordSessionOpenLatencyMs(double ms,
                                  OpenLatencyAttributes const& attrs);

  void RecordSessionDurationMs(double duration_ms);
  void RecordSessionDurationMs(double duration_ms,
                               DurationAttributes const& attrs);

  void RecordSessionUptimeMs(double uptime_ms);
  void RecordSessionUptimeMs(double uptime_ms, UptimeAttributes const& attrs);

  void RecordTransportLatencyMs(double transport_latency_ms);
  void RecordTransportLatencyMs(double transport_latency_ms,
                                TransportLatencyAttributes const& attrs);

  std::uint64_t open_count() const;
  std::uint64_t close_count() const;
  std::uint64_t uptime_sample_count() const;
  std::uint64_t vrpc_count() const;
  double last_open_latency_ms() const;
  double last_duration_ms() const;
  double last_uptime_ms() const;
  double last_transport_latency_ms() const;

  OpenLatencyAttributes last_open_attributes() const;
  DurationAttributes last_duration_attributes() const;
  UptimeAttributes last_uptime_attributes() const;
  TransportLatencyAttributes last_transport_attributes() const;
  SessionTracerSnapshot snapshot() const;
  SessionTracerConfig config() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace telemetry
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TELEMETRY_SESSION_TRACER_H

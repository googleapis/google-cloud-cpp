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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TELEMETRY_FALLBACK_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TELEMETRY_FALLBACK_METRICS_H

#include "google/cloud/bigtable/internal/sessions/telemetry/session_tracer.h"
#include "google/cloud/bigtable/version.h"
#include "google/cloud/version.h"
#include <memory>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace telemetry {

/// Canonical `from`/`to` metric label values for session channel pools,
/// matching the Java and Go Bigtable clients for cross-client parity.
inline constexpr std::string_view kSessionDirectPathPoolName =
    "session_directpath";
inline constexpr std::string_view kSessionCloudPathPoolName =
    "session_cloudpath";

/// Identifies why a fallback channel pool switched between its primary and
/// fallback pools.
enum class ChannelFallbackReason {
  /// Switched from primary to fallback because the session-open failure rate
  /// met or exceeded the configured threshold.
  kErrorRate,
  /// Switched back from fallback to primary because fallback was disabled via
  /// a configuration update.
  kFallbackDisable,
};

/// Returns the canonical metric label string (`"ERROR_RATE"` or
/// `"FALLBACK_DISABLE"`) for @p reason.
std::string_view ChannelFallbackReasonToString(ChannelFallbackReason reason);

/// Observes transitions between a primary and fallback session channel pool.
/// Implementations must be thread-safe, must not block, and must not
/// synchronously call back into the channel pool.
class PoolFallbackListener {
 public:
  virtual ~PoolFallbackListener() = default;

  virtual void OnFallback(std::string_view from, std::string_view to,
                          ChannelFallbackReason reason) = 0;
};

/// Configuration for the OpenTelemetry `channel_fallback_count` listener.
///
/// Uses the opaque `MeterProviderHolder` so the struct layout is ODR-invariant
/// regardless of whether `GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS` is
/// defined. The resource labels intentionally omit `table` so
/// `MetricsOperationContextFactory` exports the counter under the
/// `bigtable_client` monitored resource.
struct ChannelFallbackMetricConfig {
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
  /// When `true` (default), registers the short instrument name
  /// `"channel_fallback_count"`, matching `MetricsOperationContextFactory`'s
  /// metric-name prefix `"bigtable.googleapis.com/internal/client/"`. Set to
  /// `false` only with a standalone `MeterProvider` that does not prepend that
  /// prefix.
  bool use_short_instrument_names = true;
};

/// Returns a `PoolFallbackListener` that ignores all fallback events.
std::shared_ptr<PoolFallbackListener> MakeNoOpPoolFallbackListener();

/// Returns a `PoolFallbackListener` that increments the
/// `channel_fallback_count` OpenTelemetry counter (unit `"1"`, attributes
/// `from`, `to`, `reason`, plus `bigtable_client` resource labels).
///
/// Returns a no-op listener when OpenTelemetry metrics are disabled at build
/// time, when `config.meter_provider` is null, or when the meter/counter
/// cannot be created.
std::shared_ptr<PoolFallbackListener> MakeChannelFallbackMetricListener(
    ChannelFallbackMetricConfig const& config);

}  // namespace telemetry
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TELEMETRY_FALLBACK_METRICS_H

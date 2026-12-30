// Copyright 2024 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_METRICS_EXPORTER_IMPL_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_METRICS_EXPORTER_IMPL_H

#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

#include "google/cloud/storage/internal/grpc/metrics_exporter_options.h"
#include "google/cloud/options.h"
#include "google/cloud/project.h"
#include "google/cloud/version.h"
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader.h>
#include <opentelemetry/sdk/resource/resource.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

struct ExporterConfig {
  Project project;
  Options exporter_options;
  Options exporter_connection_options;
  opentelemetry::sdk::metrics::PeriodicExportingMetricReaderOptions
      reader_options;
  std::string authority;
  bool enable_grpc_plugin = true;
};

/// Returns true if any gRPC or OpenTelemetry storage metrics option is enabled.
bool AnyMetricsEnabled(Options const& options);

/**
 * Returns the exporter configuration for the resolved @p options, or
 * `std::nullopt` when metrics export is disabled or no monitoring project can
 * be determined.
 *
 * Uses the host @p resource for the monitoring project and resource labels only
 * when `DetectMetricsExportMode()` returns
 * `MetricsExportMode::kWithHostResource`.
 */
std::optional<ExporterConfig> MakeMeterProviderConfig(
    opentelemetry::sdk::resource::Resource const& resource,
    Options const& options);

/**
 * Overload of `MakeMeterProviderConfig` that accepts a precomputed
 * `MetricsExportMode` so callers that already inspected @p options do not call
 * `DetectMetricsExportMode()` a second time.
 */
std::optional<ExporterConfig> MakeMeterProviderConfig(
    opentelemetry::sdk::resource::Resource const& resource,
    Options const& options, MetricsExportMode mode);

void EnableGrpcMetricsImpl(ExporterConfig config);

/// Test-only overload allowing callers to intercept gRPC plugin registration.
void EnableGrpcMetricsImpl(
    ExporterConfig config,
    std::function<
        void(std::shared_ptr<opentelemetry::metrics::MeterProvider> const&,
             std::string const&)>
        register_grpc_plugin);

/// Test-only helper that pre-registers @p provider for @p authority if absent,
/// without creating a `MonitoringExporter` or background export thread.
void RegisterMeterProviderForTesting(
    std::string const& authority,
    std::shared_ptr<opentelemetry::metrics::MeterProvider> provider);

/**
 * Returns the meter provider created for @p authority, or `nullptr`.
 *
 * `EnableGrpcMetricsImpl()` creates at most one provider per authority and
 * registers the gRPC OpenTelemetry plugin when `enable_grpc_plugin` is true.
 * Because `EnableGrpcMetricsOption`, `EnableOTelMetricsOption`, and
 * `EnableOTelDebugMetricsOption` independently populate this process-wide
 * registry, callers must check their own `Enable*MetricsOption` before looking
 * up and recording to the shared provider.
 *
 * Returns `nullptr` when all metrics options are disabled, when no monitoring
 * project could be determined, or when `EnableGrpcMetricsImpl()` has not run
 * for @p authority.
 */
std::shared_ptr<opentelemetry::metrics::MeterProvider> FindMeterProvider(
    std::string const& authority);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_METRICS_EXPORTER_IMPL_H

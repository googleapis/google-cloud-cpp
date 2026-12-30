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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_ENABLE_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_ENABLE_METRICS_H

#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/options.h"
#include "google/cloud/version.h"
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <memory>
#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
#include <opentelemetry/sdk/resource/resource.h>
#include <functional>
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class DebugRequestMetrics;

/**
 * Configures the process-wide Cloud Monitoring exporter for gRPC metrics when
 * built with `GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS`, enabled, and
 * export-eligible (including `DetectMetricsExportMode()` and
 * `MonitoringProject()`).
 *
 * Returns the registered `MeterProvider` for the defaulted `AuthorityOption`,
 * or null when built without `GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS`,
 * when metrics export is disabled, ineligible, or missing a monitoring
 * project, or when `OTelMeterProviderOption` is set and
 * `EnableGrpcMetricsOption` is false.
 */
opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
EnableGrpcMetrics(Options const& storage_options);

/**
 * Constructs `DebugRequestMetrics` for already-defaulted gRPC @p options when
 * `storage_experimental::EnableOTelDebugMetricsOption` is enabled, or returns
 * `nullptr` when disabled or when no effective `MeterProvider` is available.
 *
 * Prefers `OTelMeterProviderOption` (honoring an explicit null without falling
 * back to @p registered_provider or the global `MeterProvider`) and otherwise
 * uses @p registered_provider returned by `EnableGrpcMetrics()`.
 */
std::shared_ptr<DebugRequestMetrics> MakeGrpcDebugRequestMetrics(
    Options const& options,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& registered_provider);

/**
 * Resolves and snapshots `OTelMeterProviderOption` (even when null, so callers
 * share one provider and do not fall back to the global `MeterProvider`) and
 * builds `"grpc"` `StandardOperationMetrics` on already-defaulted @p options
 * when `storage_experimental::EnableOTelMetricsOption` is enabled.
 *
 * Callers must pass the provider returned by `EnableGrpcMetrics()` (used only
 * when `OTelMeterProviderOption` is not already set). When disabled, unsets
 * `OTelMeterProviderOption` and `StandardOperationMetricsOption` and returns
 * empty recorders. When enabled with a null effective provider, keeps
 * `OTelMeterProviderOption` set to null, unsets
 * `StandardOperationMetricsOption`, and returns empty recorders.
 */
StandardOperationMetrics AttachGrpcStandardOperationMetrics(
    Options& options,
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
        registered_provider);

#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
/**
 * Overload of `EnableGrpcMetrics` that takes an explicit resource detector for
 * testing.
 *
 * Invokes @p detect_resource only when `DetectMetricsExportMode()` returns
 * `MetricsExportMode::kWithHostResource`, avoiding an unnecessary metadata
 * server query otherwise.
 */
opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
EnableGrpcMetrics(Options const& storage_options,
                  std::function<opentelemetry::sdk::resource::Resource()> const&
                      detect_resource);
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_ENABLE_METRICS_H

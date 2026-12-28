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

#include "google/cloud/storage/internal/grpc/enable_metrics.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/common_options.h"
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <memory>
#include <string>
#include <utility>
#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

#include "google/cloud/opentelemetry/resource_detector.h"
#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/grpc/default_options.h"
#include "google/cloud/storage/internal/grpc/metrics_exporter_impl.h"
#include "google/cloud/storage/internal/grpc/metrics_exporter_options.h"
#include <optional>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
EnableGrpcMetrics(Options const& storage_options) {
  return EnableGrpcMetrics(
      storage_options, [] { return otel::MakeResourceDetector()->Detect(); });
}

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
EnableGrpcMetrics(Options const& storage_options,
                  std::function<opentelemetry::sdk::resource::Resource()> const&
                      detect_resource) {
  Options options = DefaultOptionsGrpc(storage_options);
  if (options.has<OTelMeterProviderOption>()) {
    // An injected provider handles storage OTel standard and debug metrics;
    // avoid creating a built-in exporter for those metrics while still honoring
    // `EnableGrpcMetricsOption`.
    options.set<storage_experimental::EnableOTelMetricsOption>(false);
    options.set<storage_experimental::EnableOTelDebugMetricsOption>(false);
  }
  // Avoid querying the metadata server for GCP resource attributes when metrics
  // export is disabled or does not use host resource attributes.
  if (!AnyMetricsEnabled(options)) return {};
  MetricsExportMode const mode = DetectMetricsExportMode(options);
  if (mode == MetricsExportMode::kDisabled) return {};
  opentelemetry::sdk::resource::Resource const resource =
      mode == MetricsExportMode::kWithHostResource
          ? detect_resource()
          : opentelemetry::sdk::resource::Resource::GetEmpty();
  std::optional<ExporterConfig> config =
      MakeMeterProviderConfig(resource, options, mode);
  if (!config) return {};
  std::string const authority = config->authority;
  EnableGrpcMetricsImpl(std::move(*config));
  return opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::MeterProvider>(FindMeterProvider(authority));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#else

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
EnableGrpcMetrics(Options const&) {
  return {};
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

std::shared_ptr<DebugRequestMetrics> MakeGrpcDebugRequestMetrics(
    Options const& options,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& registered_provider) {
  if (!options.get<storage_experimental::EnableOTelDebugMetricsOption>()) {
    return nullptr;
  }
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider> const&
      provider = options.has<OTelMeterProviderOption>()
                     ? options.get<OTelMeterProviderOption>()
                     : registered_provider;
  if (!provider) return nullptr;
  return std::make_shared<DebugRequestMetrics>(
      provider, NormalizeServerAddress(options.get<EndpointOption>()));
}

StandardOperationMetrics AttachGrpcStandardOperationMetrics(
    Options& options,
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
        registered_provider) {
  if (!options.get<storage_experimental::EnableOTelMetricsOption>()) {
    options.unset<OTelMeterProviderOption>();
    options.unset<StandardOperationMetricsOption>();
    return {};
  }
  if (!options.has<OTelMeterProviderOption>()) {
    // Snapshot the resolved provider (even if null) so stub-level and
    // connection-level recorders share the same provider and do not fall back
    // to the global `MeterProvider`.
    options.set<OTelMeterProviderOption>(std::move(registered_provider));
  }
  if (!options.get<OTelMeterProviderOption>()) {
    options.unset<StandardOperationMetricsOption>();
    return {};
  }
  if (options.has<StandardOperationMetricsOption>()) {
    return options.get<StandardOperationMetricsOption>();
  }
  StandardOperationMetrics metrics = MakeStandardOperationMetrics(
      options, "grpc", options.get<EndpointOption>());
  if (metrics.operation_metrics) {
    options.set<StandardOperationMetricsOption>(metrics);
  }
  return metrics;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

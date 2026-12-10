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
#if GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

#include "google/cloud/opentelemetry/resource_detector.h"
#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/grpc/default_options.h"
#include "google/cloud/storage/internal/grpc/metrics_exporter_impl.h"
#include "google/cloud/storage/internal/grpc/metrics_exporter_options.h"
#include <optional>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

void EnableGrpcMetrics(Options const& storage_options) {
  EnableGrpcMetrics(storage_options,
                    [] { return otel::MakeResourceDetector()->Detect(); });
}

void EnableGrpcMetrics(
    Options const& storage_options,
    std::function<opentelemetry::sdk::resource::Resource()> const&
        detect_resource) {
  Options const options = DefaultOptionsGrpc(storage_options);
  // Avoid querying the metadata server for GCP resource attributes when metrics
  // export is disabled or does not use host resource attributes.
  if (!AnyMetricsEnabled(options)) return;
  MetricsExportMode const mode = DetectMetricsExportMode(options);
  if (mode == MetricsExportMode::kDisabled) return;
  opentelemetry::sdk::resource::Resource const resource =
      mode == MetricsExportMode::kWithHostResource
          ? detect_resource()
          : opentelemetry::sdk::resource::Resource::GetEmpty();
  std::optional<ExporterConfig> config =
      MakeMeterProviderConfig(resource, options, mode);
  if (!config) return;
  EnableGrpcMetricsImpl(std::move(*config));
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

void EnableGrpcMetrics(Options const&) {}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

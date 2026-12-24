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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_METRICS_METER_PROVIDER_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_METRICS_METER_PROVIDER_H

#include "google/cloud/monitoring/v3/metric_connection.h"
#include "google/cloud/opentelemetry/internal/monitoring_exporter.h"
#include "google/cloud/options.h"
#include "google/cloud/project.h"
#include "google/cloud/version.h"
#include "google/api/monitored_resource.pb.h"
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/sdk/resource/resource.h>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace google {
namespace cloud {
namespace otel_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Identifies the instrumentation scope that a histogram view applies to.
struct MeterScope {
  std::string name;
  std::string version;
  std::string schema;
};

/// Describes an explicit-bucket histogram view to register on a MeterProvider.
struct HistogramViewSpec {
  MeterScope scope;
  std::string name;
  std::string description;
  std::string unit;
  std::vector<double> boundaries;
};

/**
 * Configuration for creating a Cloud Monitoring-backed OpenTelemetry
 * `MeterProvider` for built-in client metrics.
 *
 * Supports two mutually exclusive monitored-resource modes:
 * - **Dynamic mode** (when `dynamic_resource_fn` is set): resolves the project
 *   and `MonitoredResource` per data point and excludes resource keys using
 *   `resource_filter_fn` (used by Bigtable).
 * - **Static mode** (when `dynamic_resource_fn` is empty): exports all points
 *   under `project` (callers should set `project`; defaults to `Project("")`
 *   if omitted) with a fixed `monitored_resource` via
 *   `otel::MonitoredResourceOption` without per-point label stripping (used by
 *   Spanner).
 *
 * When `conn` passed to `MakeMetricsMeterProvider` is null, a default
 * `monitoring_v3::MetricServiceConnection` is created using
 * `exporter_options` in both modes.
 */
struct MetricsMeterProviderConfig {
  std::chrono::milliseconds export_interval = std::chrono::seconds(60);
  std::string metric_name_prefix;
  std::optional<Project> project;
  std::optional<google::api::MonitoredResource> monitored_resource;
  MonitoredResourceFromDataFn dynamic_resource_fn;
  ResourceFilterDataFn resource_filter_fn;
  std::vector<HistogramViewSpec> histogram_views;
};

/// Returns the string attribute for @p key in @p resource, or empty string.
std::string GetStringAttribute(
    opentelemetry::sdk::resource::Resource const& resource,
    std::string_view key);

/// Returns the string attribute for @p key in @p resource, or @p default_value.
std::string GetStringAttribute(
    opentelemetry::sdk::resource::Resource const& resource,
    std::string_view key, std::string_view default_value);

/**
 * Extracts a GCP region from @p resource (`cloud.region`, falling back to the
 * region derived from `cloud.availability_zone`, then `"global"`).
 */
std::string ExtractCloudRegion(
    opentelemetry::sdk::resource::Resource const& resource);

/**
 * Creates a periodic Cloud Monitoring `MeterProvider` configured with
 * `ServiceTimeSeriesOption(true)`, `Resource::GetEmpty()`, explicit histogram
 * views, and `export_timeout = min(30s, export_interval / 2)`.
 */
std::shared_ptr<opentelemetry::metrics::MeterProvider> MakeMetricsMeterProvider(
    MetricsMeterProviderConfig config,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    Options exporter_options);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace otel_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_METRICS_METER_PROVIDER_H

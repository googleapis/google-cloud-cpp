// Copyright 2025 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_MONITORING_EXPORTER_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_MONITORING_EXPORTER_H

#include "google/cloud/monitoring/v3/metric_client.h"
#include "google/cloud/monitoring/v3/metric_connection.h"
#include "google/cloud/opentelemetry/monitoring_exporter.h"
#include "google/cloud/project.h"
#include "google/cloud/version.h"
#include <opentelemetry/sdk/metrics/data/metric_data.h>
#include <opentelemetry/sdk/metrics/push_metric_exporter.h>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace otel_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

// For use with dynamic monitored resources, this function constructs the
// correct MonitoredResource from the PointDataAttributes passed in. This
// function is called in ToTimeSeriesWithResources.
using MonitoredResourceFromDataFn =
    std::function<std::pair<std::string, google::api::MonitoredResource>(
        opentelemetry::sdk::metrics::PointDataAttributes const&)>;

// For use with dynamic monitored resources, this function is used in ToMetric
// to indicate which labels should be skipped when populating the labels field
// of the google::api::Metric proto.
using ResourceFilterDataFn = std::function<bool(
    std::string const&, opentelemetry::sdk::metrics::PointAttributes const&)>;

// Filter resource labels. A set of OpenTelemetry resource attribute keys to
// exclude from metric labels when exporting metrics.
struct ResourceFilterDataFnOption {
  using Type = std::set<std::string>;
};

/// How Cloud Monitoring metrics export should be configured for a client.
enum class MetricsExportMode {
  /// Skip metrics export.
  kDisabled,
  /// Export metrics without host-detected monitored resource attributes.
  kWithoutHostResource,
  /// Export metrics using host-detected monitored resource attributes.
  kWithHostResource,
};

/**
 * Determines the `MetricsExportMode` for the resolved client @p options.
 *
 * Cloud Monitoring export targets the Monitoring service in the client's
 * universe domain using the client's credentials, so export is enabled only
 * when @p options are compatible with that target:
 *
 * - The effective universe domain (`GOOGLE_CLOUD_UNIVERSE_DOMAIN` if set and
 *   non-empty, else `UniverseDomainOption`, else `"googleapis.com"`) must be
 *   non-empty.
 * - The client's `EndpointOption` must be a `google-c2p` target or
 *   `host[:port]` whose host is a dot-delimited subdomain of the effective
 *   universe domain.
 * - The client must not use `MakeInsecureCredentials()`,
 *   `MakeApiKeyCredentials()`, or `MakeGDCHServiceAccountCredentials()`.
 * - If the credentials specify a universe domain (e.g. service account,
 *   external account, authorized user, ADC file, or impersonated base
 *   credentials), it must match the effective universe domain; if it cannot be
 *   determined, export is disabled.
 *
 * Returns `kWithHostResource` when the client uses metadata-server credentials,
 * and `kWithoutHostResource` for other supported credentials. Logs the reason
 * at `INFO` when returning `kDisabled`.
 */
MetricsExportMode DetectMetricsExportMode(Options const& options);

/**
 * Returns allowlisted Cloud Monitoring exporter connection options derived
 * from resolved client @p options.
 *
 * Propagates only the client's credentials, CA certificates file, proxy, and
 * universe domain options. Preserves `private.<ud>` and `restricted.<ud>` VIP
 * endpoints (stripping any `google-c2p:///` prefix), and leaves
 * `EndpointOption` and `AuthorityOption` unset otherwise so
 * `MakeMetricServiceConnection()` targets `monitoring.<ud>`.
 *
 * @param options the client's resolved options.
 * @param canonical_service the client's canonical service subdomain prefix
 *     (for example, `"bigtable"` or `"storage"`).
 */
Options MetricsExporterConnectionOptions(Options const& options,
                                         std::string_view canonical_service);

class MonitoringExporter final
    : public opentelemetry::sdk::metrics::PushMetricExporter {
 public:
  MonitoringExporter(
      std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
      otel_internal::MonitoredResourceFromDataFn dynamic_resource_fn,
      otel_internal::ResourceFilterDataFn resource_filter_fn,
      Options const& options);

  MonitoringExporter(
      Project project,
      std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
      Options const& options);

  opentelemetry::sdk::metrics::AggregationTemporality GetAggregationTemporality(
      opentelemetry::sdk::metrics::InstrumentType) const noexcept override {
    return opentelemetry::sdk::metrics::AggregationTemporality::kCumulative;
  }

  opentelemetry::sdk::common::ExportResult Export(
      opentelemetry::sdk::metrics::ResourceMetrics const& data) noexcept
      override;

  bool ForceFlush(std::chrono::microseconds) noexcept override { return false; }

  bool Shutdown(std::chrono::microseconds) noexcept override { return true; }

 private:
  opentelemetry::sdk::common::ExportResult ExportImpl(
      opentelemetry::sdk::metrics::ResourceMetrics const& data);
  opentelemetry::sdk::common::ExportResult SendRequests(
      std::vector<google::monitoring::v3::CreateTimeSeriesRequest> const&
          requests);

  std::optional<Project> project_;
  monitoring_v3::MetricServiceClient client_;
  otel::MetricNameFormatterOption::Type formatter_;
  bool use_service_time_series_;
  std::optional<google::api::MonitoredResource> mr_proto_;
  otel_internal::MonitoredResourceFromDataFn dynamic_resource_fn_;
  otel_internal::ResourceFilterDataFn resource_filter_fn_;
};

Options DefaultOptions(Options o);

std::unique_ptr<opentelemetry::sdk::metrics::PushMetricExporter>
MakeMonitoringExporter(MonitoredResourceFromDataFn dynamic_resource_fn,
                       ResourceFilterDataFn resource_filter_fn,
                       Options options = {});

std::unique_ptr<opentelemetry::sdk::metrics::PushMetricExporter>
MakeMonitoringExporter(
    MonitoredResourceFromDataFn dynamic_resource_fn,
    ResourceFilterDataFn resource_filter_fn,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    Options options = {});

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace otel_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_MONITORING_EXPORTER_H

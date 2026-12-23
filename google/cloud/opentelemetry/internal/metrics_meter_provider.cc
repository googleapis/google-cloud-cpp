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

#include "google/cloud/opentelemetry/internal/metrics_meter_provider.h"
#include "google/cloud/opentelemetry/monitoring_exporter.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader.h>
#include <opentelemetry/sdk/metrics/meter_provider.h>
#include <opentelemetry/sdk/metrics/view/instrument_selector.h>
#include <opentelemetry/sdk/metrics/view/meter_selector.h>
#include <opentelemetry/sdk/metrics/view/view.h>
#include <opentelemetry/sdk/metrics/view/view_registry.h>
#include <opentelemetry/semconv/incubating/cloud_attributes.h>
#include <opentelemetry/version.h>
#if OPENTELEMETRY_VERSION_MAJOR > 1 || \
    (OPENTELEMETRY_VERSION_MAJOR == 1 && OPENTELEMETRY_VERSION_MINOR >= 10)
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader_factory.h>
#include <opentelemetry/sdk/metrics/meter_provider_factory.h>
#include <opentelemetry/sdk/metrics/view/instrument_selector_factory.h>
#include <opentelemetry/sdk/metrics/view/meter_selector_factory.h>
#include <opentelemetry/sdk/metrics/view/view_factory.h>
#endif  // OPENTELEMETRY_VERSION
#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace otel_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

void AddHistogramView(opentelemetry::sdk::metrics::MeterProvider& provider,
                      HistogramViewSpec spec) {
  auto histogram_aggregation_config = std::make_unique<
      opentelemetry::sdk::metrics::HistogramAggregationConfig>();
  histogram_aggregation_config->boundaries_ = std::move(spec.boundaries);
  std::shared_ptr<opentelemetry::sdk::metrics::AggregationConfig>
      aggregation_config(std::move(histogram_aggregation_config));

#if OPENTELEMETRY_VERSION_MAJOR > 1 || \
    (OPENTELEMETRY_VERSION_MAJOR == 1 && OPENTELEMETRY_VERSION_MINOR >= 23)
  provider.AddView(
      opentelemetry::sdk::metrics::InstrumentSelectorFactory::Create(
          opentelemetry::sdk::metrics::InstrumentType::kHistogram, spec.name,
          spec.unit),
      opentelemetry::sdk::metrics::MeterSelectorFactory::Create(
          spec.scope.name, spec.scope.version, spec.scope.schema),
      opentelemetry::sdk::metrics::ViewFactory::Create(
          spec.name, std::move(spec.description),
          opentelemetry::sdk::metrics::AggregationType::kHistogram,
          std::move(aggregation_config)));
#elif OPENTELEMETRY_VERSION_MAJOR > 1 || \
    (OPENTELEMETRY_VERSION_MAJOR == 1 && OPENTELEMETRY_VERSION_MINOR >= 10)
  provider.AddView(
      opentelemetry::sdk::metrics::InstrumentSelectorFactory::Create(
          opentelemetry::sdk::metrics::InstrumentType::kHistogram, spec.name,
          spec.unit),
      opentelemetry::sdk::metrics::MeterSelectorFactory::Create(
          spec.scope.name, spec.scope.version, spec.scope.schema),
      opentelemetry::sdk::metrics::ViewFactory::Create(
          spec.name, std::move(spec.description), spec.unit,
          opentelemetry::sdk::metrics::AggregationType::kHistogram,
          std::move(aggregation_config)));
#else
  provider.AddView(
      std::make_unique<opentelemetry::sdk::metrics::InstrumentSelector>(
          opentelemetry::sdk::metrics::InstrumentType::kHistogram, spec.name),
      std::make_unique<opentelemetry::sdk::metrics::MeterSelector>(
          spec.scope.name, spec.scope.version, spec.scope.schema),
      std::make_unique<opentelemetry::sdk::metrics::View>(
          spec.name, std::move(spec.description),
          opentelemetry::sdk::metrics::AggregationType::kHistogram,
          std::move(aggregation_config)));
#endif
}

}  // namespace

std::string GetStringAttribute(
    opentelemetry::sdk::resource::Resource const& resource,
    std::string_view key) {
  return GetStringAttribute(resource, key, {});
}

std::string GetStringAttribute(
    opentelemetry::sdk::resource::Resource const& resource,
    std::string_view key, std::string_view default_value) {
  auto const& attributes = resource.GetAttributes();
  auto const it = attributes.find(std::string(key));
  if (it == attributes.end() ||
      !opentelemetry::nostd::holds_alternative<std::string>(it->second)) {
    return std::string(default_value);
  }
  return opentelemetry::nostd::get<std::string>(it->second);
}

std::string ExtractCloudRegion(
    opentelemetry::sdk::resource::Resource const& resource) {
  namespace sc = ::opentelemetry::semconv;
  std::string region = GetStringAttribute(resource, sc::cloud::kCloudRegion);
  if (region.empty()) {
    std::string zone =
        GetStringAttribute(resource, sc::cloud::kCloudAvailabilityZone);
    std::vector<std::string_view> parts = absl::StrSplit(zone, '-');
    if (parts.size() >= 3 && parts.back().size() == 1) {
      parts.pop_back();
      region = absl::StrJoin(parts, "-");
    } else {
      region = std::move(zone);
    }
  }
  if (region.empty()) return "global";
  return region;
}

std::shared_ptr<opentelemetry::metrics::MeterProvider> MakeMetricsMeterProvider(
    MetricsMeterProviderConfig config,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    Options exporter_options) {
  exporter_options.set<otel::ServiceTimeSeriesOption>(true);
  if (!exporter_options.has<otel::MetricNameFormatterOption>() &&
      !config.metric_name_prefix.empty()) {
    exporter_options.set<otel::MetricNameFormatterOption>(
        [prefix = std::move(config.metric_name_prefix)](std::string name) {
          return prefix + std::move(name);
        });
  }

  std::unique_ptr<opentelemetry::sdk::metrics::PushMetricExporter> exporter;
  if (config.dynamic_resource_fn) {
    if (conn) {
      exporter =
          MakeMonitoringExporter(std::move(config.dynamic_resource_fn),
                                 std::move(config.resource_filter_fn),
                                 std::move(conn), std::move(exporter_options));
    } else {
      exporter = MakeMonitoringExporter(std::move(config.dynamic_resource_fn),
                                        std::move(config.resource_filter_fn),
                                        std::move(exporter_options));
    }
  } else {
    if (config.monitored_resource.has_value()) {
      exporter_options.set<otel::MonitoredResourceOption>(
          *std::move(config.monitored_resource));
    }
    if (!conn) {
      conn = monitoring_v3::MakeMetricServiceConnection(exporter_options);
    }
    exporter = otel::MakeMonitoringExporter(
        config.project.value_or(Project("")), std::move(conn),
        std::move(exporter_options));
  }

  opentelemetry::sdk::metrics::PeriodicExportingMetricReaderOptions
      reader_options;
  // PeriodicExportingMetricReader enforces export_timeout_millis <
  // export_interval_millis.
  reader_options.export_interval_millis = config.export_interval;
  reader_options.export_timeout_millis =
      (std::min)(std::chrono::milliseconds(std::chrono::seconds(30)),
                 reader_options.export_interval_millis / 2);

#if OPENTELEMETRY_VERSION_MAJOR > 1 || \
    (OPENTELEMETRY_VERSION_MAJOR == 1 && OPENTELEMETRY_VERSION_MINOR >= 10)
  // Resource::GetEmpty() skips OTel's default resource detection
  // (`service_name=unknown_service`), which would otherwise leak into exported
  // labels.
  auto provider = opentelemetry::sdk::metrics::MeterProviderFactory::Create(
      std::make_unique<opentelemetry::sdk::metrics::ViewRegistry>(),
      opentelemetry::sdk::resource::Resource::GetEmpty());
#else
  auto provider = std::make_unique<opentelemetry::sdk::metrics::MeterProvider>(
      std::make_unique<opentelemetry::sdk::metrics::ViewRegistry>(),
      opentelemetry::sdk::resource::Resource::GetEmpty());
#endif
  auto* p =
      static_cast<opentelemetry::sdk::metrics::MeterProvider*>(provider.get());
  for (HistogramViewSpec& view : config.histogram_views) {
    AddHistogramView(*p, std::move(view));
  }

#if OPENTELEMETRY_VERSION_MAJOR > 1 || \
    (OPENTELEMETRY_VERSION_MAJOR == 1 && OPENTELEMETRY_VERSION_MINOR >= 10)
  p->AddMetricReader(
      opentelemetry::sdk::metrics::PeriodicExportingMetricReaderFactory::Create(
          std::move(exporter), reader_options));
#else
  p->AddMetricReader(
      std::make_unique<
          opentelemetry::sdk::metrics::PeriodicExportingMetricReader>(
          std::move(exporter), reader_options));
#endif

  return std::shared_ptr<opentelemetry::metrics::MeterProvider>(
      std::move(provider));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace otel_internal
}  // namespace cloud
}  // namespace google

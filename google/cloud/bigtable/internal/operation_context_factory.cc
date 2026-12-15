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

#include "google/cloud/bigtable/internal/operation_context_factory.h"

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "google/cloud/bigtable/internal/client_schema_metrics.h"
#include "google/cloud/bigtable/internal/metrics.h"
#include "google/cloud/bigtable/internal/table_schema_metrics.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/opentelemetry/internal/monitoring_exporter.h"
#include "google/cloud/opentelemetry/monitoring_exporter.h"
#include "google/cloud/opentelemetry/resource_detector.h"
#include "google/cloud/internal/algorithm.h"
#include "absl/strings/str_split.h"
#include "google/api/monitored_resource.pb.h"
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader_factory.h>
#include <opentelemetry/sdk/metrics/meter_context_factory.h>
#include <opentelemetry/sdk/metrics/meter_provider_factory.h>
#include <string_view>
#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

#if GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
namespace {

TableResourceLabels TableResourceLabelsFromTableName(
    std::string const& table_name) {
  // split table_name into component pieces
  // projects/<project>/instances/<instance>/tables/<table>
  std::vector<std::string_view> name_parts = absl::StrSplit(table_name, '/');
  if (name_parts.size() < 6) return {};
  TableResourceLabels resource_labels = {
      std::string(name_parts[1]), std::string(name_parts[3]),
      std::string(name_parts[5]), "" /*=cluster*/, "" /*=zone*/};
  return resource_labels;
}

TableResourceLabels TableResourceLabelsFromInstanceName(
    std::string const& instance_name) {
  // split instance_name into component pieces
  // projects/<project>/instances/<instance>
  std::vector<std::string_view> name_parts = absl::StrSplit(instance_name, '/');
  if (name_parts.size() < 4) return {};
  TableResourceLabels resource_labels = {std::string(name_parts[1]),
                                         std::string(name_parts[3]), "",
                                         "" /*=cluster*/, "" /*=zone*/};
  return resource_labels;
}

}  // namespace
#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

OperationContextFactory::~OperationContextFactory() = default;

std::shared_ptr<OperationContext> OperationContextFactory::ReadRow(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> OperationContextFactory::ReadRows(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> OperationContextFactory::MutateRow(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> OperationContextFactory::MutateRows(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> OperationContextFactory::CheckAndMutateRow(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> OperationContextFactory::SampleRowKeys(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> OperationContextFactory::ReadModifyWriteRow(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}

std::shared_ptr<OperationContext> OperationContextFactory::PrepareQuery(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}

std::shared_ptr<OperationContext> OperationContextFactory::ExecuteQuery(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}

std::shared_ptr<OperationContext> SimpleOperationContextFactory::ReadRow(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> SimpleOperationContextFactory::ReadRows(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> SimpleOperationContextFactory::MutateRow(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> SimpleOperationContextFactory::MutateRows(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext>
SimpleOperationContextFactory::CheckAndMutateRow(std::string const&,
                                                 std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext> SimpleOperationContextFactory::SampleRowKeys(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}
std::shared_ptr<OperationContext>
SimpleOperationContextFactory::ReadModifyWriteRow(std::string const&,
                                                  std::string const&) {
  return std::make_shared<OperationContext>();
}

std::shared_ptr<OperationContext> SimpleOperationContextFactory::PrepareQuery(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}

std::shared_ptr<OperationContext> SimpleOperationContextFactory::ExecuteQuery(
    std::string const&, std::string const&) {
  return std::make_shared<OperationContext>();
}

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

namespace {
ClientResourceLabels MakeClientLabels(
    ClientResourceLabels const& base,
    TableResourceLabels const& resource_labels, std::string_view app_profile) {
  ClientResourceLabels labels = base;
  labels.project_id = resource_labels.project_id;
  labels.instance = resource_labels.instance;
  labels.app_profile = std::string(app_profile);
  return labels;
}

std::shared_ptr<OperationContext> MakeOperationContext(
    TableResourceLabels const& resource_labels, std::string_view rpc_name,
    std::string_view streaming, std::string_view client_uid,
    std::string_view app_profile,
    ClientResourceLabels const& client_resource_labels,
    std::vector<std::shared_ptr<Metric const>> const& metrics,
    std::shared_ptr<OperationContext::Clock> const& clock) {
  TableDataLabels data_labels = {std::string(rpc_name),
                                 std::string(streaming),
                                 "cpp.Bigtable/" + version_string(),
                                 std::string(client_uid),
                                 std::string(app_profile),
                                 "" /*=status*/};
  ClientResourceLabels client_labels =
      MakeClientLabels(client_resource_labels, resource_labels, app_profile);

  return std::make_shared<OperationContext>(
      CloneMetrics(resource_labels, data_labels, client_labels, metrics),
      clock);
}

}  // namespace

MetricsOperationContextFactory::MetricsOperationContextFactory(
    std::string client_uid,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    std::shared_ptr<OperationContext::Clock> clock,
    opentelemetry::sdk::resource::Resource const& detected_resource,
    Options options)  // NOLINT(performance-unnecessary-value-param)
    : client_uid_(std::move(client_uid)),
      clock_(std::move(clock)),
      client_resource_labels_(MakeClientResourceLabels(
          /*project_id=*/"", /*instance=*/"", /*app_profile=*/"", options,
          client_uid_, detected_resource)) {
  InitializeProvider(std::move(conn), std::move(options));
}

MetricsOperationContextFactory::MetricsOperationContextFactory(
    std::string client_uid,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    opentelemetry::sdk::resource::Resource const& detected_resource,
    Options options)
    : MetricsOperationContextFactory(
          std::move(client_uid), std::move(conn),
          std::make_shared<OperationContext::Clock>(), detected_resource,
          std::move(options)) {}

MetricsOperationContextFactory::MetricsOperationContextFactory(
    std::string client_uid,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    std::shared_ptr<OperationContext::Clock> clock, Options options)
    : MetricsOperationContextFactory(
          std::move(client_uid), std::move(conn), std::move(clock),
          otel::MakeResourceDetector()->Detect(), std::move(options)) {}

MetricsOperationContextFactory::MetricsOperationContextFactory(
    std::string client_uid,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    Options options)
    : MetricsOperationContextFactory(
          std::move(client_uid), std::move(conn),
          std::make_shared<OperationContext::Clock>(),
          otel::MakeResourceDetector()->Detect(), std::move(options)) {}

MetricsOperationContextFactory::MetricsOperationContextFactory(
    std::string client_uid, std::shared_ptr<Metric const> const& metric)
    : client_uid_(std::move(client_uid)),
      client_resource_labels_(MakeClientResourceLabels(
          /*project_id=*/"", /*instance=*/"", /*app_profile=*/"", Options{},
          client_uid_, otel::MakeResourceDetector()->Detect())) {
  absl::call_once(read_row_metrics_.once, [this, metric]() {
    read_row_metrics_.metrics.push_back(metric);
  });
  absl::call_once(read_rows_metrics_.once, [this, metric]() {
    read_rows_metrics_.metrics.push_back(metric);
  });
  absl::call_once(mutate_row_metrics_.once, [this, metric]() {
    mutate_row_metrics_.metrics.push_back(metric);
  });
  absl::call_once(mutate_rows_metrics_.once, [this, metric]() {
    mutate_rows_metrics_.metrics.push_back(metric);
  });
  absl::call_once(check_and_mutate_row_metrics_.once, [this, metric]() {
    check_and_mutate_row_metrics_.metrics.push_back(metric);
  });
  absl::call_once(sample_row_keys_metrics_.once, [this, metric]() {
    sample_row_keys_metrics_.metrics.push_back(metric);
  });
  absl::call_once(read_modify_write_row_metrics_.once, [this, metric]() {
    read_modify_write_row_metrics_.metrics.push_back(metric);
  });
  absl::call_once(prepare_query_metrics_.once, [this, metric]() {
    prepare_query_metrics_.metrics.push_back(metric);
  });
  absl::call_once(execute_query_metrics_.once, [this, metric]() {
    execute_query_metrics_.metrics.push_back(metric);
  });
}

void MetricsOperationContextFactory::InitializeProvider(
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    Options options) {
  auto constexpr kTableResourceType = "bigtable_client_raw";
  auto constexpr kClientResourceType = "bigtable_client";
  auto constexpr kBigtableMetricNamePath =
      "bigtable.googleapis.com/internal/client/";
  auto constexpr kProjectLabel = "project_id";
  auto constexpr kInstanceLabel = "instance";
  auto constexpr kTableLabel = "table";
  auto constexpr kClusterLabel = "cluster";
  auto constexpr kZoneLabel = "zone";
  auto constexpr kAppProfileLabel = "app_profile";
  auto constexpr kClientNameLabel = "client_name";
  auto constexpr kClientUidAttribute = "client_uid";
  auto constexpr kUuidLabel = "uuid";
  auto constexpr kClientProjectLabel = "client_project";
  auto constexpr kRegionLabel = "region";
  auto constexpr kCloudPlatformLabel = "cloud_platform";
  auto constexpr kHostIdLabel = "host_id";
  auto constexpr kHostNameLabel = "host_name";

  auto dynamic_resource_fn =
      [=](opentelemetry::sdk::metrics::PointDataAttributes const& pda) {
        auto const& attributes = pda.attributes.GetAttributes();
        auto get_attr = [&](std::string const& key) {
          auto it = attributes.find(key);
          if (it == attributes.end() ||
              !opentelemetry::nostd::holds_alternative<std::string>(
                  it->second)) {
            return std::string{};
          }
          return opentelemetry::nostd::get<std::string>(it->second);
        };

        google::api::MonitoredResource resource;
        auto& labels = *resource.mutable_labels();
        labels[kProjectLabel] = get_attr(kProjectLabel);
        labels[kInstanceLabel] = get_attr(kInstanceLabel);

        if (attributes.find(kTableLabel) != attributes.end()) {
          resource.set_type(kTableResourceType);
          labels[kTableLabel] = get_attr(kTableLabel);
          labels[kClusterLabel] = get_attr(kClusterLabel);
          labels[kZoneLabel] = get_attr(kZoneLabel);
          return std::make_pair(labels[kProjectLabel], resource);
        }

        resource.set_type(kClientResourceType);
        labels[kAppProfileLabel] = get_attr(kAppProfileLabel);
        labels[kClientNameLabel] = get_attr(kClientNameLabel);
        labels[kUuidLabel] = get_attr(kClientUidAttribute);
        std::string client_project = get_attr(kClientProjectLabel);
        if (!client_project.empty()) {
          labels[kClientProjectLabel] = std::move(client_project);
        }
        labels[kRegionLabel] = get_attr(kRegionLabel);
        labels[kCloudPlatformLabel] = get_attr(kCloudPlatformLabel);
        labels[kHostIdLabel] = get_attr(kHostIdLabel);
        std::string host_name = get_attr(kHostNameLabel);
        if (!host_name.empty()) {
          labels[kHostNameLabel] = std::move(host_name);
        }
        return std::make_pair(labels[kProjectLabel], resource);
      };

  std::set<std::string> table_resource_labels{
      kProjectLabel, kInstanceLabel, kTableLabel, kClusterLabel, kZoneLabel};
  std::set<std::string> client_resource_labels{
      kProjectLabel,       kInstanceLabel,      kAppProfileLabel,
      kClientNameLabel,    kClientUidAttribute, kUuidLabel,
      kClientProjectLabel, kRegionLabel,        kCloudPlatformLabel,
      kHostIdLabel,        kHostNameLabel};

  auto resource_filter_fn =
      [
#ifdef _WIN32
          kTableLabel,
#endif
          table_resource_labels = std::move(table_resource_labels),
          client_resource_labels = std::move(client_resource_labels)](
          std::string const& key,
          opentelemetry::sdk::metrics::PointAttributes const& attributes) {
        if (attributes.find(kTableLabel) != attributes.end()) {
          return internal::Contains(table_resource_labels, key);
        }
        return internal::Contains(client_resource_labels, key);
      };

  auto reader_options =
      opentelemetry::sdk::metrics::PeriodicExportingMetricReaderOptions{};
  // otel::PeriodicExportingMetricReader enforces that export_timeout_millis <
  // export_interval_millis.
  reader_options.export_interval_millis =
      options.get<bigtable::MetricsPeriodOption>();
  reader_options.export_timeout_millis =
      (std::min)(std::chrono::milliseconds(std::chrono::seconds(30)),
                 reader_options.export_interval_millis / 2);

  options.set<otel::ServiceTimeSeriesOption>(true)
      .set<otel::MetricNameFormatterOption>(
          [=](auto name) { return kBigtableMetricNamePath + name; });

  std::unique_ptr<opentelemetry::sdk::metrics::PushMetricExporter> exporter;
  if (conn) {
    exporter = otel_internal::MakeMonitoringExporter(
        dynamic_resource_fn, resource_filter_fn, std::move(conn),
        std::move(options));
  } else {
    exporter = otel_internal::MakeMonitoringExporter(
        dynamic_resource_fn, resource_filter_fn, std::move(options));
  }

  auto reader =
      opentelemetry::sdk::metrics::PeriodicExportingMetricReaderFactory::Create(
          std::move(exporter), reader_options);

  auto context = opentelemetry::sdk::metrics::MeterContextFactory::Create(
      std::make_unique<opentelemetry::sdk::metrics::ViewRegistry>(),
      // NOTE: this skips OTel's built in resource detection which is more
      // confusing than helpful. (The default is {{"service_name",
      // "unknown_service" }}). And after #14930, this gets copied into our
      // resource labels. oh god why.
      opentelemetry::sdk::resource::Resource::GetEmpty());
  context->AddMetricReader(std::move(reader));
  provider_ = opentelemetry::sdk::metrics::MeterProviderFactory::Create(
      std::move(context));
  direct_access_compatibility_ = std::make_shared<DirectAccessCompatibility>(
      kBigtableMetricNamePath, provider_, client_resource_labels_);
  outstanding_rpcs_ =
      std::make_shared<OutstandingRpcs>(kBigtableMetricNamePath, provider_);
}

std::shared_ptr<OperationContext> MetricsOperationContextFactory::ReadRow(
    std::string const& table_name, std::string const& app_profile) {
  auto constexpr kRpc = "ReadRow";
  absl::call_once(read_row_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(
        std::make_shared<ApplicationBlockingLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(read_row_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromTableName(table_name), kRpc,
      /*streaming=*/"true", client_uid_, app_profile, client_resource_labels_,
      read_row_metrics_.metrics, clock_);
}

std::shared_ptr<OperationContext> MetricsOperationContextFactory::ReadRows(
    std::string const& table_name, std::string const& app_profile) {
  auto constexpr kRpc = "ReadRows";
  absl::call_once(read_rows_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(std::make_shared<FirstResponseLatency>(kRpc, provider_));
    v.emplace_back(
        std::make_shared<ApplicationBlockingLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(read_rows_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromTableName(table_name), kRpc,
      /*streaming=*/"true", client_uid_, app_profile, client_resource_labels_,
      read_rows_metrics_.metrics, clock_);
}

std::shared_ptr<OperationContext> MetricsOperationContextFactory::MutateRow(
    std::string const& table_name, std::string const& app_profile) {
  auto constexpr kRpc = "MutateRow";
  absl::call_once(mutate_row_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(
        std::make_shared<ApplicationBlockingLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(mutate_row_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromTableName(table_name), kRpc,
      /*streaming=*/"false", client_uid_, app_profile, client_resource_labels_,
      mutate_row_metrics_.metrics, clock_);
}

std::shared_ptr<OperationContext> MetricsOperationContextFactory::MutateRows(
    std::string const& table_name, std::string const& app_profile) {
  auto constexpr kRpc = "MutateRows";
  absl::call_once(mutate_rows_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(
        std::make_shared<ApplicationBlockingLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(mutate_rows_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromTableName(table_name), kRpc,
      /*streaming=*/"true", client_uid_, app_profile, client_resource_labels_,
      mutate_rows_metrics_.metrics, clock_);
}

std::shared_ptr<OperationContext>
MetricsOperationContextFactory::CheckAndMutateRow(
    std::string const& table_name, std::string const& app_profile) {
  auto constexpr kRpc = "CheckAndMutateRow";
  absl::call_once(check_and_mutate_row_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(
        std::make_shared<ApplicationBlockingLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(check_and_mutate_row_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromTableName(table_name), kRpc,
      /*streaming=*/"false", client_uid_, app_profile, client_resource_labels_,
      check_and_mutate_row_metrics_.metrics, clock_);
}

std::shared_ptr<OperationContext> MetricsOperationContextFactory::SampleRowKeys(
    std::string const& table_name, std::string const& app_profile) {
  auto constexpr kRpc = "SampleRowKeys";
  absl::call_once(sample_row_keys_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(
        std::make_shared<ApplicationBlockingLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(sample_row_keys_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromTableName(table_name), kRpc,
      /*streaming=*/"true", client_uid_, app_profile, client_resource_labels_,
      sample_row_keys_metrics_.metrics, clock_);
}

std::shared_ptr<OperationContext>
MetricsOperationContextFactory::ReadModifyWriteRow(
    std::string const& table_name, std::string const& app_profile) {
  auto constexpr kRpc = "ReadModifyWriteRow";
  absl::call_once(read_modify_write_row_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(
        std::make_shared<ApplicationBlockingLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(read_modify_write_row_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromTableName(table_name), kRpc,
      /*streaming=*/"false", client_uid_, app_profile, client_resource_labels_,
      read_modify_write_row_metrics_.metrics, clock_);
}

std::shared_ptr<OperationContext> MetricsOperationContextFactory::PrepareQuery(
    std::string const& instance_name, std::string const& app_profile) {
  auto constexpr kRpc = "PrepareQuery";
  absl::call_once(prepare_query_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(prepare_query_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromInstanceName(instance_name), kRpc,
      /*streaming=*/"false", client_uid_, app_profile, client_resource_labels_,
      prepare_query_metrics_.metrics, clock_);
}

std::shared_ptr<OperationContext> MetricsOperationContextFactory::ExecuteQuery(
    std::string const& instance_name, std::string const& app_profile) {
  auto constexpr kRpc = "ExecuteQuery";
  absl::call_once(execute_query_metrics_.once, [this, kRpc]() {
    std::vector<std::shared_ptr<Metric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<AttemptLatency2>(kRpc, provider_));
    v.emplace_back(std::make_shared<RetryCount>(kRpc, provider_));
    v.emplace_back(std::make_shared<FirstResponseLatency>(kRpc, provider_));
    v.emplace_back(
        std::make_shared<ApplicationBlockingLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ServerLatency>(kRpc, provider_));
    v.emplace_back(std::make_shared<ConnectivityErrorCount>(kRpc, provider_));
    v.emplace_back(outstanding_rpcs_);
    swap(execute_query_metrics_.metrics, v);
  });

  return MakeOperationContext(
      TableResourceLabelsFromInstanceName(instance_name), kRpc,
      /*streaming=*/"true", client_uid_, app_profile, client_resource_labels_,
      execute_query_metrics_.metrics, clock_);
}

std::vector<std::shared_ptr<Metric>> CloneMetrics(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels,
    std::vector<std::shared_ptr<Metric const>> const& metrics) {
  return CloneMetrics(resource_labels, data_labels, ClientResourceLabels{},
                      metrics);
}

std::vector<std::shared_ptr<Metric>> CloneMetrics(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels,
    ClientResourceLabels const& client_resource_labels,
    std::vector<std::shared_ptr<Metric const>> const& metrics) {
  std::vector<std::shared_ptr<Metric>> v;
  v.reserve(metrics.size());
  for (auto const& m : metrics) {
    // We should never add a nullptr Metric to the list.
    if (m == nullptr) continue;
    switch (m->schema()) {
      case MetricSchema::kTable:
        v.push_back(static_cast<TableSchemaMetric const*>(m.get())->clone(
            resource_labels, data_labels));
        break;
      case MetricSchema::kClient:
        v.push_back(static_cast<ClientSchemaMetric const*>(m.get())->clone(
            client_resource_labels));
        break;
    }
  }
  return v;
}

#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

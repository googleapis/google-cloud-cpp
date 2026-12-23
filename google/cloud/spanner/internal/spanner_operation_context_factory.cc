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
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/spanner/internal/spanner_operation_context_factory.h"
#include "google/cloud/opentelemetry/internal/metrics_exporter_options.h"
#include "google/cloud/opentelemetry/internal/metrics_meter_provider.h"
#include "google/cloud/opentelemetry/resource_detector.h"
#include "google/cloud/spanner/internal/spanner_request_id.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/project.h"
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace spanner_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

DefaultSpannerOperationContextFactory::DefaultSpannerOperationContextFactory(
    std::uint64_t client_id,
    std::shared_ptr<std::string const> process_random_id)
    : client_id_(client_id),
      process_random_id_(
          process_random_id
              ? std::move(process_random_id)
              : std::make_shared<std::string const>(ProcessRandomId())),
      static_prefix_(std::make_shared<std::string const>(
          FormatSpannerRequestStaticPrefix(1, *process_random_id_, client_id_)))
#ifndef _WIN32
      ,
      cached_pid_(getpid())
#endif
{
}

std::shared_ptr<std::string const>
DefaultSpannerOperationContextFactory::StaticPrefix() {
#ifndef _WIN32
  pid_t const current_pid = getpid();
  std::scoped_lock lock(mu_);
  if (current_pid != cached_pid_) {
    process_random_id_ = std::make_shared<std::string const>(ProcessRandomId());
    static_prefix_ = std::make_shared<std::string const>(
        FormatSpannerRequestStaticPrefix(1, *process_random_id_, client_id_));
    cached_pid_ = current_pid;
  }
  return static_prefix_;
#else
  return static_prefix_;
#endif
}

std::uint64_t DefaultSpannerOperationContextFactory::NextUserRequestIndex() {
  return next_user_request_index_.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t
DefaultSpannerOperationContextFactory::NextBackgroundRequestIndex() {
  return next_background_request_index_.fetch_add(1, std::memory_order_relaxed);
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::CreateSession() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "CreateSession");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::BatchCreateSessions() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "BatchCreateSessions");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::GetSession() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "GetSession");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::ListSessions() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "ListSessions");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::DeleteSession() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "DeleteSession");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::ExecuteSql() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "ExecuteSql");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::ExecuteStreamingSql() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "ExecuteStreamingSql");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::ExecuteBatchDml() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "ExecuteBatchDml");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::StreamingRead() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "StreamingRead");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::BeginTransaction() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "BeginTransaction");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::Commit() {
  return std::make_shared<OperationContext>(StaticPrefix(),
                                            NextUserRequestIndex(), "Commit");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::Rollback() {
  return std::make_shared<OperationContext>(StaticPrefix(),
                                            NextUserRequestIndex(), "Rollback");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::PartitionQuery() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "PartitionQuery");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::PartitionRead() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "PartitionRead");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::BatchWrite() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextUserRequestIndex(), "BatchWrite");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::BackgroundCreateSession() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextBackgroundRequestIndex(), "BackgroundCreateSession");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::BackgroundBatchCreateSessions() {
  return std::make_shared<OperationContext>(StaticPrefix(),
                                            NextBackgroundRequestIndex(),
                                            "BackgroundBatchCreateSessions");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::BackgroundDeleteSession() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextBackgroundRequestIndex(), "BackgroundDeleteSession");
}

std::shared_ptr<OperationContext>
DefaultSpannerOperationContextFactory::BackgroundRefreshSession() {
  return std::make_shared<OperationContext>(
      StaticPrefix(), NextBackgroundRequestIndex(), "BackgroundRefreshSession");
}

namespace {

spanner::experimental::AfeServerTiming ResolveAfeServerTiming(
    Options const& options) {
  if (options.has<spanner::experimental::MetricsConfigurationOption>()) {
    std::optional<spanner::experimental::AfeServerTiming> const setting =
        options.get<spanner::experimental::MetricsConfigurationOption>()
            .afe_server_timing;
    if (setting.has_value()) return *setting;
  }
  return spanner::experimental::AfeServerTiming::kEnabled;
}

std::chrono::seconds ResolveExportPeriod(Options const& options) {
  auto constexpr kDefaultExportPeriod = std::chrono::seconds(60);
  auto constexpr kMinExportPeriod = std::chrono::seconds(5);
  if (options.has<spanner::experimental::MetricsConfigurationOption>()) {
    std::optional<std::chrono::seconds> const period =
        options.get<spanner::experimental::MetricsConfigurationOption>()
            .export_period;
    if (period.has_value() && *period >= kMinExportPeriod) return *period;
  }
  return kDefaultExportPeriod;
}

}  // namespace

MetricsSpannerOperationContextFactory::MetricsSpannerOperationContextFactory(
    std::uint64_t client_id,
    std::shared_ptr<std::string const> process_random_id, spanner::Database db,
    std::string client_uid,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    Options options)
    : MetricsSpannerOperationContextFactory(
          client_id, std::move(process_random_id), std::move(db),
          std::move(client_uid), std::move(conn),
          std::make_shared<OperationContext::Clock>(),
          otel::MakeResourceDetector()->Detect(), std::move(options)) {}

MetricsSpannerOperationContextFactory::MetricsSpannerOperationContextFactory(
    std::uint64_t client_id,
    std::shared_ptr<std::string const> process_random_id, spanner::Database db,
    std::string client_uid,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    std::shared_ptr<OperationContext::Clock> clock,
    opentelemetry::sdk::resource::Resource const& detected_resource,
    Options options)
    : DefaultSpannerOperationContextFactory(client_id,
                                            std::move(process_random_id)),
      db_(std::move(db)),
      client_uid_(std::move(client_uid)),
      clock_(clock ? std::move(clock)
                   : std::make_shared<OperationContext::Clock>()),
      afe_server_timing_(ResolveAfeServerTiming(options)) {
  InitializeProvider(std::move(conn), detected_resource, options);
}

MetricsSpannerOperationContextFactory::MetricsSpannerOperationContextFactory(
    std::uint64_t client_id,
    std::shared_ptr<std::string const> process_random_id, spanner::Database db,
    std::string client_uid,
    std::shared_ptr<SpannerSchemaMetric const> const& metric,
    spanner::experimental::AfeServerTiming afe_server_timing)
    : DefaultSpannerOperationContextFactory(client_id,
                                            std::move(process_random_id)),
      db_(std::move(db)),
      client_uid_(std::move(client_uid)),
      clock_(std::make_shared<OperationContext::Clock>()),
      afe_server_timing_(afe_server_timing) {
  auto init_holder = [&metric](MetricHolder& holder) {
    absl::call_once(holder.once,
                    [&holder, &metric]() { holder.metrics.push_back(metric); });
  };
  init_holder(create_session_metrics_);
  init_holder(batch_create_sessions_metrics_);
  init_holder(get_session_metrics_);
  init_holder(list_sessions_metrics_);
  init_holder(delete_session_metrics_);
  init_holder(execute_sql_metrics_);
  init_holder(execute_streaming_sql_metrics_);
  init_holder(execute_batch_dml_metrics_);
  init_holder(streaming_read_metrics_);
  init_holder(begin_transaction_metrics_);
  init_holder(commit_metrics_);
  init_holder(rollback_metrics_);
  init_holder(partition_query_metrics_);
  init_holder(partition_read_metrics_);
  init_holder(batch_write_metrics_);
}

void MetricsSpannerOperationContextFactory::InitializeProvider(
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    opentelemetry::sdk::resource::Resource const& detected_resource,
    Options const& options) {
  otel_internal::MetricsMeterProviderConfig config;
  config.export_interval = ResolveExportPeriod(options);
  config.metric_name_prefix = "spanner.googleapis.com/internal/client/";
  config.project = Project(db_.instance().project_id());
  config.monitored_resource =
      MakeSpannerMonitoredResource(db_, client_uid_, detected_resource);
  config.histogram_views = MakeSpannerHistogramViews(afe_server_timing_);

  provider_ = otel_internal::MakeMetricsMeterProvider(
      std::move(config), std::move(conn),
      BuildMonitoringExporterOptions(options));
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::MakeContext(
    MetricHolder& holder, std::uint64_t request_index,
    std::string_view rpc_name, std::string_view method_name) {
  absl::call_once(holder.once, [this, &holder, method_name]() {
    std::vector<std::shared_ptr<SpannerSchemaMetric const>> v;
    v.emplace_back(std::make_shared<OperationLatency>(method_name, provider_));
    v.emplace_back(std::make_shared<OperationCount>(method_name, provider_));
    v.emplace_back(std::make_shared<AttemptLatency>(method_name, provider_));
    v.emplace_back(std::make_shared<AttemptCount>(method_name, provider_));
    v.emplace_back(std::make_shared<GfeLatency>(method_name, provider_));
    v.emplace_back(
        std::make_shared<GfeConnectivityErrorCount>(method_name, provider_));
    if (afe_server_timing_ ==
        spanner::experimental::AfeServerTiming::kEnabled) {
      v.emplace_back(std::make_shared<AfeLatency>(method_name, provider_));
      v.emplace_back(
          std::make_shared<AfeConnectivityErrorCount>(method_name, provider_));
    }
    holder.metrics.swap(v);
  });

  SpannerDataLabels data_labels{
      db_.database_id(),
      "spanner-cpp/" + spanner::VersionString(),
      client_uid_,
      std::string(method_name),
      /*status=*/"",
      /*directpath_enabled=*/"false",
      /*directpath_used=*/"false",
  };
  return std::make_shared<OperationContext>(
      StaticPrefix(), request_index, rpc_name,
      CloneMetrics(data_labels, holder.metrics), clock_, afe_server_timing_);
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::CreateSession() {
  return MakeContext(create_session_metrics_, NextUserRequestIndex(),
                     "CreateSession", "Spanner.CreateSession");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::BatchCreateSessions() {
  return MakeContext(batch_create_sessions_metrics_, NextUserRequestIndex(),
                     "BatchCreateSessions", "Spanner.BatchCreateSessions");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::GetSession() {
  return MakeContext(get_session_metrics_, NextUserRequestIndex(), "GetSession",
                     "Spanner.GetSession");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::ListSessions() {
  return MakeContext(list_sessions_metrics_, NextUserRequestIndex(),
                     "ListSessions", "Spanner.ListSessions");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::DeleteSession() {
  return MakeContext(delete_session_metrics_, NextUserRequestIndex(),
                     "DeleteSession", "Spanner.DeleteSession");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::ExecuteSql() {
  return MakeContext(execute_sql_metrics_, NextUserRequestIndex(), "ExecuteSql",
                     "Spanner.ExecuteSql");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::ExecuteStreamingSql() {
  return MakeContext(execute_streaming_sql_metrics_, NextUserRequestIndex(),
                     "ExecuteStreamingSql", "Spanner.ExecuteStreamingSql");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::ExecuteBatchDml() {
  return MakeContext(execute_batch_dml_metrics_, NextUserRequestIndex(),
                     "ExecuteBatchDml", "Spanner.ExecuteBatchDml");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::StreamingRead() {
  return MakeContext(streaming_read_metrics_, NextUserRequestIndex(),
                     "StreamingRead", "Spanner.StreamingRead");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::BeginTransaction() {
  return MakeContext(begin_transaction_metrics_, NextUserRequestIndex(),
                     "BeginTransaction", "Spanner.BeginTransaction");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::Commit() {
  return MakeContext(commit_metrics_, NextUserRequestIndex(), "Commit",
                     "Spanner.Commit");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::Rollback() {
  return MakeContext(rollback_metrics_, NextUserRequestIndex(), "Rollback",
                     "Spanner.Rollback");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::PartitionQuery() {
  return MakeContext(partition_query_metrics_, NextUserRequestIndex(),
                     "PartitionQuery", "Spanner.PartitionQuery");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::PartitionRead() {
  return MakeContext(partition_read_metrics_, NextUserRequestIndex(),
                     "PartitionRead", "Spanner.PartitionRead");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::BatchWrite() {
  return MakeContext(batch_write_metrics_, NextUserRequestIndex(), "BatchWrite",
                     "Spanner.BatchWrite");
}

std::shared_ptr<OperationContext>
MetricsSpannerOperationContextFactory::BackgroundCreateSession() {
  return MakeContext(create_session_metrics_, NextBackgroundRequestIndex(),
                     "BackgroundCreateSession", "Spanner.CreateSession");
}

Options BuildMonitoringExporterOptions(Options const& options) {
  Options exporter_options =
      otel_internal::MetricsExporterConnectionOptions(options);
  if (options.has<spanner::experimental::MetricsConfigurationOption>()) {
    std::optional<std::string> const& endpoint =
        options.get<spanner::experimental::MetricsConfigurationOption>()
            .monitoring_endpoint;
    if (endpoint.has_value() && !endpoint->empty()) {
      exporter_options.set<EndpointOption>(*endpoint);
    }
  }
  if (internal::GetEnv("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR").has_value()) {
    exporter_options.set<UnifiedCredentialsOption>(MakeInsecureCredentials());
    exporter_options.unset<GrpcCredentialOption>();
  }
  return exporter_options;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner_internal
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

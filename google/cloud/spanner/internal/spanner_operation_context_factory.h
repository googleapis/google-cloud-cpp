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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_INTERNAL_SPANNER_OPERATION_CONTEXT_FACTORY_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_INTERNAL_SPANNER_OPERATION_CONTEXT_FACTORY_H

#include "google/cloud/monitoring/v3/metric_connection.h"
#include "google/cloud/spanner/database.h"
#include "google/cloud/spanner/internal/operation_context.h"
#include "google/cloud/spanner/internal/spanner_schema_metrics.h"
#include "google/cloud/spanner/options.h"
#include "google/cloud/spanner/version.h"
#include "google/cloud/options.h"
#include "absl/base/call_once.h"
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/sdk/resource/resource.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

namespace google {
namespace cloud {
namespace spanner_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class SpannerOperationContextFactory {
 public:
  virtual ~SpannerOperationContextFactory() = default;

  // User-facing RPC context factories (use next_user_request_index_)
  virtual std::shared_ptr<OperationContext> CreateSession() = 0;
  virtual std::shared_ptr<OperationContext> BatchCreateSessions() = 0;
  virtual std::shared_ptr<OperationContext> GetSession() = 0;
  virtual std::shared_ptr<OperationContext> ListSessions() = 0;
  virtual std::shared_ptr<OperationContext> DeleteSession() = 0;
  virtual std::shared_ptr<OperationContext> ExecuteSql() = 0;
  virtual std::shared_ptr<OperationContext> ExecuteStreamingSql() = 0;
  virtual std::shared_ptr<OperationContext> ExecuteBatchDml() = 0;
  virtual std::shared_ptr<OperationContext> StreamingRead() = 0;
  virtual std::shared_ptr<OperationContext> BeginTransaction() = 0;
  virtual std::shared_ptr<OperationContext> Commit() = 0;
  virtual std::shared_ptr<OperationContext> Rollback() = 0;
  virtual std::shared_ptr<OperationContext> PartitionQuery() = 0;
  virtual std::shared_ptr<OperationContext> PartitionRead() = 0;
  virtual std::shared_ptr<OperationContext> BatchWrite() = 0;

  // Background maintenance context factories (use
  // next_background_request_index_)
  virtual std::shared_ptr<OperationContext> BackgroundCreateSession() = 0;
  virtual std::shared_ptr<OperationContext> BackgroundBatchCreateSessions() = 0;
  virtual std::shared_ptr<OperationContext> BackgroundDeleteSession() = 0;
  virtual std::shared_ptr<OperationContext> BackgroundRefreshSession() = 0;
};

class DefaultSpannerOperationContextFactory
    : public SpannerOperationContextFactory {
 public:
  // Explicit constructor without default arguments per internal guidelines.
  DefaultSpannerOperationContextFactory(
      std::uint64_t client_id,
      std::shared_ptr<std::string const> process_random_id);

  std::shared_ptr<OperationContext> CreateSession() override;
  std::shared_ptr<OperationContext> BatchCreateSessions() override;
  std::shared_ptr<OperationContext> GetSession() override;
  std::shared_ptr<OperationContext> ListSessions() override;
  std::shared_ptr<OperationContext> DeleteSession() override;
  std::shared_ptr<OperationContext> ExecuteSql() override;
  std::shared_ptr<OperationContext> ExecuteStreamingSql() override;
  std::shared_ptr<OperationContext> ExecuteBatchDml() override;
  std::shared_ptr<OperationContext> StreamingRead() override;
  std::shared_ptr<OperationContext> BeginTransaction() override;
  std::shared_ptr<OperationContext> Commit() override;
  std::shared_ptr<OperationContext> Rollback() override;
  std::shared_ptr<OperationContext> PartitionQuery() override;
  std::shared_ptr<OperationContext> PartitionRead() override;
  std::shared_ptr<OperationContext> BatchWrite() override;

  std::shared_ptr<OperationContext> BackgroundCreateSession() override;
  std::shared_ptr<OperationContext> BackgroundBatchCreateSessions() override;
  std::shared_ptr<OperationContext> BackgroundDeleteSession() override;
  std::shared_ptr<OperationContext> BackgroundRefreshSession() override;

 protected:
  std::shared_ptr<std::string const> StaticPrefix();
  std::uint64_t NextUserRequestIndex();
  std::uint64_t NextBackgroundRequestIndex();

 private:
  std::uint64_t client_id_;
  std::shared_ptr<std::string const> process_random_id_;
  std::shared_ptr<std::string const> static_prefix_;
#ifndef _WIN32
  pid_t cached_pid_;
#endif
  std::mutex mu_;
  std::atomic<std::uint64_t> next_user_request_index_{1};
  std::atomic<std::uint64_t> next_background_request_index_{1};
};

class MetricsSpannerOperationContextFactory
    : public DefaultSpannerOperationContextFactory {
 public:
  MetricsSpannerOperationContextFactory(
      std::uint64_t client_id,
      std::shared_ptr<std::string const> process_random_id,
      spanner::Database db, std::string client_uid,
      std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
      Options const& options);

  MetricsSpannerOperationContextFactory(
      std::uint64_t client_id,
      std::shared_ptr<std::string const> process_random_id,
      spanner::Database db, std::string client_uid,
      std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
      std::shared_ptr<OperationContext::Clock> clock,
      opentelemetry::sdk::resource::Resource const& detected_resource,
      Options const& options);

  // Testing constructor that copies @p metric into every RPC metric vector and
  // skips OpenTelemetry MeterProvider initialization.
  MetricsSpannerOperationContextFactory(
      std::uint64_t client_id,
      std::shared_ptr<std::string const> process_random_id,
      spanner::Database db, std::string client_uid,
      std::shared_ptr<SpannerSchemaMetric const> const& metric,
      spanner::experimental::AfeServerTiming afe_server_timing);

  std::shared_ptr<OperationContext> CreateSession() override;
  std::shared_ptr<OperationContext> BatchCreateSessions() override;
  std::shared_ptr<OperationContext> GetSession() override;
  std::shared_ptr<OperationContext> ListSessions() override;
  std::shared_ptr<OperationContext> DeleteSession() override;
  std::shared_ptr<OperationContext> ExecuteSql() override;
  std::shared_ptr<OperationContext> ExecuteStreamingSql() override;
  std::shared_ptr<OperationContext> ExecuteBatchDml() override;
  std::shared_ptr<OperationContext> StreamingRead() override;
  std::shared_ptr<OperationContext> BeginTransaction() override;
  std::shared_ptr<OperationContext> Commit() override;
  std::shared_ptr<OperationContext> Rollback() override;
  std::shared_ptr<OperationContext> PartitionQuery() override;
  std::shared_ptr<OperationContext> PartitionRead() override;
  std::shared_ptr<OperationContext> BatchWrite() override;

  std::shared_ptr<OperationContext> BackgroundCreateSession() override;

  std::shared_ptr<opentelemetry::metrics::MeterProvider> const& meter_provider()
      const {
    return provider_;
  }

 private:
  struct MetricHolder {
    absl::once_flag once;
    std::vector<std::shared_ptr<SpannerSchemaMetric const>> metrics;
  };

  void InitializeProvider(
      std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
      opentelemetry::sdk::resource::Resource const& detected_resource,
      Options const& options);

  std::shared_ptr<OperationContext> MakeContext(MetricHolder& holder,
                                                std::uint64_t request_index,
                                                std::string_view rpc_name,
                                                std::string_view method_name);

  spanner::Database db_;
  std::string const client_name_ = "spanner-cpp/" + spanner::VersionString();
  std::string client_uid_;
  std::shared_ptr<OperationContext::Clock> clock_;
  spanner::experimental::AfeServerTiming afe_server_timing_;
  std::shared_ptr<opentelemetry::metrics::MeterProvider> provider_;

  MetricHolder create_session_metrics_;
  MetricHolder batch_create_sessions_metrics_;
  MetricHolder get_session_metrics_;
  MetricHolder list_sessions_metrics_;
  MetricHolder delete_session_metrics_;
  MetricHolder execute_sql_metrics_;
  MetricHolder execute_streaming_sql_metrics_;
  MetricHolder execute_batch_dml_metrics_;
  MetricHolder streaming_read_metrics_;
  MetricHolder begin_transaction_metrics_;
  MetricHolder commit_metrics_;
  MetricHolder rollback_metrics_;
  MetricHolder partition_query_metrics_;
  MetricHolder partition_read_metrics_;
  MetricHolder batch_write_metrics_;
};

/**
 * Returns allowlisted Cloud Monitoring exporter connection options derived
 * from resolved Spanner client @p options.
 *
 * Delegates to `otel_internal::MetricsExporterConnectionOptions()`, applies
 * any non-empty `MetricsConfigurationOption::monitoring_endpoint` to
 * `EndpointOption` without setting `AuthorityOption`, and forces insecure
 * credentials when `GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR` is set.
 */
Options BuildMonitoringExporterOptions(Options const& options);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_INTERNAL_SPANNER_OPERATION_CONTEXT_FACTORY_H

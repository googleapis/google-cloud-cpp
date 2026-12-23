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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_INTERNAL_SPANNER_SCHEMA_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_INTERNAL_SPANNER_SCHEMA_METRICS_H

#include "google/cloud/opentelemetry/internal/metrics_meter_provider.h"
#include "google/cloud/spanner/database.h"
#include "google/cloud/spanner/options.h"
#include "google/cloud/spanner/version.h"
#include "google/cloud/internal/builtin_metrics.h"
#include "google/api/monitored_resource.pb.h"
#include <grpcpp/grpcpp.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/sdk/resource/resource.h>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace google {
namespace cloud {
namespace spanner_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

struct SpannerDataLabels {
  std::string database;
  std::string client_name;
  std::string client_uid;
  std::string method;
  std::string status;
  std::string directpath_enabled;
  std::string directpath_used;
};

using LabelMap = std::unordered_map<std::string, std::string>;

LabelMap IntoLabelMap(SpannerDataLabels const& d);

/// Returns the 50 explicit millisecond histogram boundaries standardized for
/// Cloud Spanner built-in client latency metrics.
std::vector<double> const& SpannerHistogramBoundaries();

/// Returns explicit-bucket histogram views for Spanner's latency metrics.
std::vector<otel_internal::HistogramViewSpec> MakeSpannerHistogramViews(
    spanner::experimental::AfeServerTiming afe_server_timing);

/**
 * Generates a 6-character zero-padded lowercase hex string (`000000`..`0003ff`)
 * from the top 10 bits of the 64-bit FNV-1a hash of @p client_uid (or
 * `"000000"` if @p client_uid is empty).
 */
std::string GenerateClientHash(std::string_view client_uid);

/**
 * Builds the static `spanner_instance_client` `MonitoredResource` attached to
 * exported built-in metrics for a Spanner connection.
 */
google::api::MonitoredResource MakeSpannerMonitoredResource(
    spanner::Database const& db, std::string_view client_uid,
    opentelemetry::sdk::resource::Resource const& detected_resource);

class SpannerSchemaMetric : public google::cloud::internal::Metric {
 public:
  virtual std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const = 0;
};

std::vector<std::shared_ptr<google::cloud::internal::Metric>> CloneMetrics(
    SpannerDataLabels const& data_labels,
    std::vector<std::shared_ptr<SpannerSchemaMetric const>> const& metrics);

class OperationLatency : public SpannerSchemaMetric {
 public:
  OperationLatency(std::string_view instrumentation_scope,
                   opentelemetry::nostd::shared_ptr<
                       opentelemetry::metrics::MeterProvider> const& provider);
  void PreCall(opentelemetry::context::Context const& context,
               google::cloud::internal::PreCallParams const& p) override;
  void OnDone(opentelemetry::context::Context const& context,
              google::cloud::internal::OnDoneParams const& p) override;
  std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const override;

 private:
  SpannerDataLabels data_labels_;
  google::cloud::internal::OperationLatencyHelper latency_helper_;
};

class OperationCount : public SpannerSchemaMetric {
 public:
  OperationCount(std::string_view instrumentation_scope,
                 opentelemetry::nostd::shared_ptr<
                     opentelemetry::metrics::MeterProvider> const& provider);
  void OnDone(opentelemetry::context::Context const& context,
              google::cloud::internal::OnDoneParams const& p) override;
  std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const override;

 private:
  SpannerDataLabels data_labels_;
  opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::Counter<std::uint64_t>>
      counter_;
};

class AttemptLatency : public SpannerSchemaMetric {
 public:
  AttemptLatency(std::string_view instrumentation_scope,
                 opentelemetry::nostd::shared_ptr<
                     opentelemetry::metrics::MeterProvider> const& provider);
  void PreCall(opentelemetry::context::Context const& context,
               google::cloud::internal::PreCallParams const& p) override;
  void PostCall(opentelemetry::context::Context const& context,
                grpc::ClientContext const& client_context,
                google::cloud::internal::PostCallParams const& p) override;
  std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const override;

 private:
  SpannerDataLabels data_labels_;
  google::cloud::internal::AttemptLatencyHelper latency_helper_;
};

class AttemptCount : public SpannerSchemaMetric {
 public:
  AttemptCount(std::string_view instrumentation_scope,
               opentelemetry::nostd::shared_ptr<
                   opentelemetry::metrics::MeterProvider> const& provider);
  void PostCall(opentelemetry::context::Context const& context,
                grpc::ClientContext const& client_context,
                google::cloud::internal::PostCallParams const& p) override;
  std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const override;

 private:
  SpannerDataLabels data_labels_;
  opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::Counter<std::uint64_t>>
      counter_;
};

class GfeLatency : public SpannerSchemaMetric {
 public:
  GfeLatency(std::string_view instrumentation_scope,
             opentelemetry::nostd::shared_ptr<
                 opentelemetry::metrics::MeterProvider> const& provider);
  void PostCall(opentelemetry::context::Context const& context,
                grpc::ClientContext const& client_context,
                google::cloud::internal::PostCallParams const& p) override;
  std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const override;

 private:
  SpannerDataLabels data_labels_;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
      histogram_;
};

class GfeConnectivityErrorCount : public SpannerSchemaMetric {
 public:
  GfeConnectivityErrorCount(
      std::string_view instrumentation_scope,
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider);
  void PostCall(opentelemetry::context::Context const& context,
                grpc::ClientContext const& client_context,
                google::cloud::internal::PostCallParams const& p) override;
  std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const override;

 private:
  SpannerDataLabels data_labels_;
  opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::Counter<std::uint64_t>>
      counter_;
};

class AfeLatency : public SpannerSchemaMetric {
 public:
  AfeLatency(std::string_view instrumentation_scope,
             opentelemetry::nostd::shared_ptr<
                 opentelemetry::metrics::MeterProvider> const& provider);
  void PostCall(opentelemetry::context::Context const& context,
                grpc::ClientContext const& client_context,
                google::cloud::internal::PostCallParams const& p) override;
  std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const override;

 private:
  SpannerDataLabels data_labels_;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
      histogram_;
};

class AfeConnectivityErrorCount : public SpannerSchemaMetric {
 public:
  AfeConnectivityErrorCount(
      std::string_view instrumentation_scope,
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider);
  void PostCall(opentelemetry::context::Context const& context,
                grpc::ClientContext const& client_context,
                google::cloud::internal::PostCallParams const& p) override;
  std::unique_ptr<SpannerSchemaMetric> clone(
      SpannerDataLabels const& data_labels) const override;

 private:
  SpannerDataLabels data_labels_;
  opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::Counter<std::uint64_t>>
      counter_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_INTERNAL_SPANNER_SCHEMA_METRICS_H

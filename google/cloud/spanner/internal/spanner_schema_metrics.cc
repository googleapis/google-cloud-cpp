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
#include "google/cloud/spanner/internal/spanner_schema_metrics.h"
#include "google/cloud/status.h"
#include "absl/strings/str_format.h"
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/nostd/string_view.h>
#include <cstdint>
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
namespace {

constexpr std::string_view kMeterScopeVersion = "v1";
constexpr std::string_view kUnitMs = "ms";
constexpr std::string_view kUnitCount = "1";

constexpr std::string_view kOperationLatenciesName = "operation_latencies";
constexpr std::string_view kOperationLatenciesDescription =
    "Total time until final operation success or failure, including retries "
    "and backoff.";

constexpr std::string_view kOperationCountName = "operation_count";
constexpr std::string_view kOperationCountDescription =
    "The count of database operations.";

constexpr std::string_view kAttemptLatenciesName = "attempt_latencies";
constexpr std::string_view kAttemptLatenciesDescription =
    "Client observed latency per RPC attempt.";

constexpr std::string_view kAttemptCountName = "attempt_count";
constexpr std::string_view kAttemptCountDescription =
    "The number of attempts made for the operation, including the initial "
    "attempt.";

constexpr std::string_view kGfeLatenciesName = "gfe_latencies";
constexpr std::string_view kGfeLatenciesDescription =
    "Latency between Google's network receiving an RPC and reading back the "
    "first byte of the response.";

constexpr std::string_view kGfeConnectivityErrorCountName =
    "gfe_connectivity_error_count";
constexpr std::string_view kGfeConnectivityErrorCountDescription =
    "Number of requests that failed to reach the Google network.";

constexpr std::string_view kAfeLatenciesName = "afe_latencies";
constexpr std::string_view kAfeLatenciesDescription =
    "Latency between Spanner API Frontend receiving an RPC and starting to "
    "write back the response.";

constexpr std::string_view kAfeConnectivityErrorCountName =
    "afe_connectivity_error_count";
constexpr std::string_view kAfeConnectivityErrorCountDescription =
    "Number of requests that failed to reach the Spanner API Frontend.";

opentelemetry::nostd::string_view ToOtelStringView(std::string_view sv) {
  return opentelemetry::nostd::string_view{sv.data(), sv.size()};
}

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
CreateDoubleHistogram(
    std::string_view instrumentation_scope, std::string_view name,
    std::string_view description, std::string_view unit,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider) {
  if (!provider) return {};
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter =
      provider->GetMeter(ToOtelStringView(instrumentation_scope),
                         ToOtelStringView(kMeterScopeVersion));
  if (!meter) return {};
  return meter->CreateDoubleHistogram(ToOtelStringView(name),
                                      ToOtelStringView(description),
                                      ToOtelStringView(unit));
}

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Counter<std::uint64_t>>
CreateUInt64Counter(
    std::string_view instrumentation_scope, std::string_view name,
    std::string_view description, std::string_view unit,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider) {
  if (!provider) return {};
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter =
      provider->GetMeter(ToOtelStringView(instrumentation_scope),
                         ToOtelStringView(kMeterScopeVersion));
  if (!meter) return {};
  return meter->CreateUInt64Counter(ToOtelStringView(name),
                                    ToOtelStringView(description),
                                    ToOtelStringView(unit));
}

}  // namespace

LabelMap IntoLabelMap(SpannerDataLabels const& d) {
  return LabelMap{
      {"database", d.database},
      {"client_name", d.client_name},
      {"client_uid", d.client_uid},
      {"method", d.method},
      {"status", d.status},
      {"directpath_enabled", d.directpath_enabled},
      {"directpath_used", d.directpath_used},
  };
}

std::vector<double> const& SpannerHistogramBoundaries() {
  static auto const* const kBoundaries = new std::vector<double>{
      0.0,       0.5,     1.0,      2.0,      3.0,      4.0,      5.0,
      6.0,       7.0,     8.0,      9.0,      10.0,     11.0,     12.0,
      13.0,      14.0,    15.0,     16.0,     17.0,     18.0,     19.0,
      20.0,      25.0,    30.0,     40.0,     50.0,     65.0,     80.0,
      100.0,     130.0,   160.0,    200.0,    250.0,    300.0,    400.0,
      500.0,     650.0,   800.0,    1000.0,   2000.0,   5000.0,   10000.0,
      20000.0,   50000.0, 100000.0, 200000.0, 400000.0, 800000.0, 1600000.0,
      3200000.0,
  };
  return *kBoundaries;
}

std::vector<otel_internal::HistogramViewSpec> MakeSpannerHistogramViews(
    spanner::experimental::AfeServerTiming afe_server_timing) {
  otel_internal::MeterScope const scope{"", std::string(kMeterScopeVersion),
                                        ""};
  std::vector<double> const& boundaries = SpannerHistogramBoundaries();
  std::vector<otel_internal::HistogramViewSpec> views;
  views.push_back(otel_internal::HistogramViewSpec{
      scope, std::string(kOperationLatenciesName),
      std::string(kOperationLatenciesDescription), std::string(kUnitMs),
      boundaries});
  views.push_back(otel_internal::HistogramViewSpec{
      scope, std::string(kAttemptLatenciesName),
      std::string(kAttemptLatenciesDescription), std::string(kUnitMs),
      boundaries});
  views.push_back(otel_internal::HistogramViewSpec{
      scope, std::string(kGfeLatenciesName),
      std::string(kGfeLatenciesDescription), std::string(kUnitMs), boundaries});
  if (afe_server_timing == spanner::experimental::AfeServerTiming::kEnabled) {
    views.push_back(
        otel_internal::HistogramViewSpec{scope, std::string(kAfeLatenciesName),
                                         std::string(kAfeLatenciesDescription),
                                         std::string(kUnitMs), boundaries});
  }
  return views;
}

std::string GenerateClientHash(std::string_view client_uid) {
  if (client_uid.empty()) return "000000";

  // 64-bit FNV-1a parameters.
  std::uint64_t constexpr kFnvOffsetBasis = 14695981039346656037ULL;
  std::uint64_t constexpr kFnvPrime = 1099511628211ULL;
  std::uint64_t hash = kFnvOffsetBasis;
  for (char c : client_uid) {
    hash ^= static_cast<std::uint8_t>(c);
    hash *= kFnvPrime;
  }

  // Extract top 10 bits to bound cardinality to 1,024 buckets (000000..0003ff).
  unsigned int constexpr kPrefixLength = 10;
  std::uint64_t const top_bits = hash >> (64 - kPrefixLength);
  return absl::StrFormat("%06x", top_bits);
}

google::api::MonitoredResource MakeSpannerMonitoredResource(
    spanner::Database const& db, std::string_view client_uid,
    opentelemetry::sdk::resource::Resource const& detected_resource) {
  google::api::MonitoredResource resource;
  resource.set_type("spanner_instance_client");
  auto& labels = *resource.mutable_labels();
  labels["project_id"] = db.instance().project_id();
  labels["instance_id"] = db.instance().instance_id();
  labels["instance_config"] = "unknown";
  labels["location"] = otel_internal::ExtractCloudRegion(detected_resource);
  labels["client_hash"] = GenerateClientHash(client_uid);
  return resource;
}

std::vector<std::shared_ptr<google::cloud::internal::Metric>> CloneMetrics(
    SpannerDataLabels const& data_labels,
    std::vector<std::shared_ptr<SpannerSchemaMetric const>> const& metrics) {
  std::vector<std::shared_ptr<google::cloud::internal::Metric>> cloned;
  cloned.reserve(metrics.size());
  for (auto const& m : metrics) {
    if (m == nullptr) continue;
    std::unique_ptr<SpannerSchemaMetric> copy = m->clone(data_labels);
    if (copy != nullptr) cloned.push_back(std::move(copy));
  }
  return cloned;
}

OperationLatency::OperationLatency(
    std::string_view instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : latency_helper_(instrumentation_scope, kMeterScopeVersion,
                      kOperationLatenciesName, kOperationLatenciesDescription,
                      kUnitMs, provider) {}

void OperationLatency::PreCall(
    opentelemetry::context::Context const&,
    google::cloud::internal::PreCallParams const& p) {
  latency_helper_.OnPreCall(p);
}

void OperationLatency::OnDone(opentelemetry::context::Context const& context,
                              google::cloud::internal::OnDoneParams const& p) {
  data_labels_.status = StatusCodeToString(p.operation_status.code());
  latency_helper_.Record(context, p, IntoLabelMap(data_labels_));
}

std::unique_ptr<SpannerSchemaMetric> OperationLatency::clone(
    SpannerDataLabels const& data_labels) const {
  auto copy = std::make_unique<OperationLatency>(*this);
  copy->data_labels_ = data_labels;
  return copy;
}

OperationCount::OperationCount(
    std::string_view instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : counter_(CreateUInt64Counter(instrumentation_scope, kOperationCountName,
                                   kOperationCountDescription, kUnitCount,
                                   provider)) {}

void OperationCount::OnDone(opentelemetry::context::Context const& context,
                            google::cloud::internal::OnDoneParams const& p) {
  if (!counter_) return;
  data_labels_.status = StatusCodeToString(p.operation_status.code());
  counter_->Add(1, IntoLabelMap(data_labels_), context);
}

std::unique_ptr<SpannerSchemaMetric> OperationCount::clone(
    SpannerDataLabels const& data_labels) const {
  auto copy = std::make_unique<OperationCount>(*this);
  copy->data_labels_ = data_labels;
  return copy;
}

AttemptLatency::AttemptLatency(
    std::string_view instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : latency_helper_(instrumentation_scope, kMeterScopeVersion,
                      kAttemptLatenciesName, kAttemptLatenciesDescription,
                      kUnitMs, provider) {}

void AttemptLatency::PreCall(opentelemetry::context::Context const&,
                             google::cloud::internal::PreCallParams const& p) {
  latency_helper_.OnPreCall(p);
}

void AttemptLatency::PostCall(
    opentelemetry::context::Context const& context, grpc::ClientContext const&,
    google::cloud::internal::PostCallParams const& p) {
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  latency_helper_.Record(context, p, IntoLabelMap(data_labels_));
}

std::unique_ptr<SpannerSchemaMetric> AttemptLatency::clone(
    SpannerDataLabels const& data_labels) const {
  auto copy = std::make_unique<AttemptLatency>(*this);
  copy->data_labels_ = data_labels;
  return copy;
}

AttemptCount::AttemptCount(
    std::string_view instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : counter_(CreateUInt64Counter(instrumentation_scope, kAttemptCountName,
                                   kAttemptCountDescription, kUnitCount,
                                   provider)) {}

void AttemptCount::PostCall(opentelemetry::context::Context const& context,
                            grpc::ClientContext const&,
                            google::cloud::internal::PostCallParams const& p) {
  if (!counter_) return;
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  counter_->Add(1, IntoLabelMap(data_labels_), context);
}

std::unique_ptr<SpannerSchemaMetric> AttemptCount::clone(
    SpannerDataLabels const& data_labels) const {
  auto copy = std::make_unique<AttemptCount>(*this);
  copy->data_labels_ = data_labels;
  return copy;
}

GfeLatency::GfeLatency(
    std::string_view instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : histogram_(CreateDoubleHistogram(instrumentation_scope, kGfeLatenciesName,
                                       kGfeLatenciesDescription, kUnitMs,
                                       provider)) {}

void GfeLatency::PostCall(opentelemetry::context::Context const& context,
                          grpc::ClientContext const& client_context,
                          google::cloud::internal::PostCallParams const& p) {
  if (!histogram_ || data_labels_.directpath_used == "true") return;
  std::optional<double> const latency =
      google::cloud::internal::ParseServerTiming(client_context, "gfet4t7");
  if (!latency.has_value()) return;
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  histogram_->Record(*latency, IntoLabelMap(data_labels_), context);
}

std::unique_ptr<SpannerSchemaMetric> GfeLatency::clone(
    SpannerDataLabels const& data_labels) const {
  auto copy = std::make_unique<GfeLatency>(*this);
  copy->data_labels_ = data_labels;
  return copy;
}

GfeConnectivityErrorCount::GfeConnectivityErrorCount(
    std::string_view instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : counter_(CreateUInt64Counter(
          instrumentation_scope, kGfeConnectivityErrorCountName,
          kGfeConnectivityErrorCountDescription, kUnitCount, provider)) {}

void GfeConnectivityErrorCount::PostCall(
    opentelemetry::context::Context const& context,
    grpc::ClientContext const& client_context,
    google::cloud::internal::PostCallParams const& p) {
  if (!counter_ || data_labels_.directpath_used == "true") return;
  if (google::cloud::internal::ParseServerTiming(client_context, "gfet4t7")
          .has_value()) {
    return;
  }
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  counter_->Add(1, IntoLabelMap(data_labels_), context);
}

std::unique_ptr<SpannerSchemaMetric> GfeConnectivityErrorCount::clone(
    SpannerDataLabels const& data_labels) const {
  auto copy = std::make_unique<GfeConnectivityErrorCount>(*this);
  copy->data_labels_ = data_labels;
  return copy;
}

AfeLatency::AfeLatency(
    std::string_view instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : histogram_(CreateDoubleHistogram(instrumentation_scope, kAfeLatenciesName,
                                       kAfeLatenciesDescription, kUnitMs,
                                       provider)) {}

void AfeLatency::PostCall(opentelemetry::context::Context const& context,
                          grpc::ClientContext const& client_context,
                          google::cloud::internal::PostCallParams const& p) {
  if (!histogram_) return;
  std::optional<double> const latency =
      google::cloud::internal::ParseServerTiming(client_context, "afe");
  if (!latency.has_value()) return;
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  histogram_->Record(*latency, IntoLabelMap(data_labels_), context);
}

std::unique_ptr<SpannerSchemaMetric> AfeLatency::clone(
    SpannerDataLabels const& data_labels) const {
  auto copy = std::make_unique<AfeLatency>(*this);
  copy->data_labels_ = data_labels;
  return copy;
}

AfeConnectivityErrorCount::AfeConnectivityErrorCount(
    std::string_view instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : counter_(CreateUInt64Counter(
          instrumentation_scope, kAfeConnectivityErrorCountName,
          kAfeConnectivityErrorCountDescription, kUnitCount, provider)) {}

void AfeConnectivityErrorCount::PostCall(
    opentelemetry::context::Context const& context,
    grpc::ClientContext const& client_context,
    google::cloud::internal::PostCallParams const& p) {
  if (!counter_) return;
  if (google::cloud::internal::ParseServerTiming(client_context, "afe")
          .has_value()) {
    return;
  }
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  counter_->Add(1, IntoLabelMap(data_labels_), context);
}

std::unique_ptr<SpannerSchemaMetric> AfeConnectivityErrorCount::clone(
    SpannerDataLabels const& data_labels) const {
  auto copy = std::make_unique<AfeConnectivityErrorCount>(*this);
  copy->data_labels_ = data_labels;
  return copy;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner_internal
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

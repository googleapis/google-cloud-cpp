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

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

#include "google/cloud/bigtable/internal/table_schema_metrics.h"
#include "google/cloud/bigtable/version.h"
#include "google/cloud/internal/opentelemetry.h"
#include "absl/strings/ascii.h"
#include "absl/strings/charconv.h"
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {
auto constexpr kMeterInstrumentationScopeVersion = "v1";

void UpdateResourceLabels(
    TableResourceLabels& resource_labels,
    std::optional<google::bigtable::v2::ResponseParams> response_params) {
  if (!response_params) {
    resource_labels.cluster.clear();
    resource_labels.zone.clear();
    return;
  }
  resource_labels.cluster = std::move(*response_params->mutable_cluster_id());
  resource_labels.zone = std::move(*response_params->mutable_zone_id());
}

bool IsConnectivityErrorImpl(
    google::cloud::Status const& status,
    grpc::ClientContext const& client_context,
    std::optional<google::bigtable::v2::ResponseParams> const&
        response_params) {
  return !status.ok() &&
         status.code() != google::cloud::StatusCode::kDeadlineExceeded &&
         !response_params.has_value() && !HasServerTiming(client_context) &&
         !GetPeerInfoFromServerMetadata(client_context).has_value();
}
}  // namespace

// TODO(#15329): Refactor how we're handling different data labels for
// the various RPCs. Adding a function to each metric type to add its
// TableDataLabels to the map should be more performant than performing a
// set_difference every time.
LabelMap IntoLabelMap(TableResourceLabels const& r, TableDataLabels const& d,
                      std::set<std::string> const& filtered_data_labels,
                      std::optional<PeerInfoLabels> const& peer_info_labels) {
  LabelMap labels = {
      {"project_id", r.project_id},
      {"instance", r.instance},
      {"table", r.table},
      {"cluster", r.cluster.empty() ? "<unspecified>" : r.cluster},
      {"zone", r.zone.empty() ? "global" : r.zone}};

  if (peer_info_labels) {
    labels.insert({
        {"transport_type", peer_info_labels->transport_type},
        {"transport_region", peer_info_labels->transport_region},
        {"transport_subzone", peer_info_labels->transport_subzone},
    });
  }

  std::map<std::string, std::string> data = {{
      {"method", d.method},
      {"streaming", d.streaming},
      {"client_name", d.client_name},
      {"client_uid", d.client_uid},
      {"app_profile", d.app_profile},
      {"status", d.status},
  }};

  if (filtered_data_labels.empty()) {
    labels.insert(data.begin(), data.end());
    return labels;
  }

  struct Compare {
    bool operator()(std::pair<std::string const, std::string> const& a,
                    std::string const& b) {
      return a.first < b;
    }

    bool operator()(std::string const& a,
                    std::pair<std::string const, std::string> const& b) {
      return a < b.first;
    }
  };

  std::set_difference(data.begin(), data.end(), filtered_data_labels.begin(),
                      filtered_data_labels.end(),
                      std::inserter(labels, labels.begin()), Compare());

  return labels;
}

bool HasServerTiming(grpc::ClientContext const& client_context) {
  auto const& initial_metadata = client_context.GetServerInitialMetadata();
  auto it = initial_metadata.find("server-timing");
  return it != initial_metadata.end();
}

bool IsConnectivityError(google::cloud::Status const& status,
                         grpc::ClientContext const& client_context) {
  return IsConnectivityErrorImpl(
      status, client_context,
      GetResponseParamsFromTrailingMetadata(client_context));
}

std::optional<google::bigtable::v2::ResponseParams>
GetResponseParamsFromTrailingMetadata(
    grpc::ClientContext const& client_context) {
  auto metadata = client_context.GetServerTrailingMetadata();
  auto iter = metadata.find("x-goog-ext-425905942-bin");
  if (iter == metadata.end()) return std::nullopt;
  google::bigtable::v2::ResponseParams p;
  // The value for this key should always be the same in a response, so we
  // return the first value we find.
  std::string value{iter->second.data(), iter->second.size()};
  if (p.ParseFromString(value)) return p;
  return std::nullopt;
}

std::optional<google::bigtable::v2::PeerInfo> GetPeerInfoFromServerMetadata(
    grpc::ClientContext const& client_context) {
  // The peer info is sent in the initial metadata and encoded in WebSafeBase64.
  std::string decoded;
  auto const& init_metadata = client_context.GetServerInitialMetadata();
  auto iter_init = init_metadata.find("bigtable-peer-info");
  if (iter_init == init_metadata.end() ||
      !absl::WebSafeBase64Unescape(
          std::string_view{iter_init->second.data(), iter_init->second.size()},
          &decoded)) {
    // Find it in trailing metadata if not found in initial metadata or failed
    // to decode.
    auto const& trailing_metadata = client_context.GetServerTrailingMetadata();
    auto iter_trailing = trailing_metadata.find("bigtable-peer-info");
    if (iter_trailing == trailing_metadata.end() ||
        !absl::WebSafeBase64Unescape(
            std::string_view{iter_trailing->second.data(),
                             iter_trailing->second.size()},
            &decoded)) {
      return std::nullopt;
    }
  }
  google::bigtable::v2::PeerInfo p;
  if (p.ParseFromString(decoded)) return p;
  return std::nullopt;
}

std::optional<double> GetServerLatencyFromInitialMetadata(
    grpc::ClientContext const& client_context) {
  auto const& initial_metadata = client_context.GetServerInitialMetadata();
  auto it = initial_metadata.find("server-timing");
  if (it == initial_metadata.end()) {
    return std::nullopt;
  }

  std::string_view value(it->second.data(), it->second.length());

  for (std::string_view entry : absl::StrSplit(value, ',')) {
    entry = absl::StripAsciiWhitespace(entry);
    std::vector<std::string_view> parts = absl::StrSplit(entry, ';');
    if (parts.empty()) {
      continue;
    }

    std::string_view metric_name = absl::StripAsciiWhitespace(parts[0]);
    if (metric_name == "gfet4t7") {
      // Look for the "dur" parameter within its parts.
      for (size_t i = 1; i < parts.size(); ++i) {
        std::string_view param = absl::StripAsciiWhitespace(parts[i]);
        if (absl::ConsumePrefix(&param, "dur=")) {
          double dur_value;
          auto result = absl::from_chars(
              param.data(), param.data() + param.size(), dur_value);
          if (result.ec == std::errc()) {
            return dur_value;
          }
          return std::nullopt;
        }
      }
    }
  }

  return std::nullopt;
}

OperationLatency::OperationLatency(
    std::string const& instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : operation_latencies_(provider
                               ->GetMeter(instrumentation_scope,
                                          kMeterInstrumentationScopeVersion)
                               ->CreateDoubleHistogram("operation_latencies")) {
}

void OperationLatency::PreCall(opentelemetry::context::Context const&,
                               PreCallParams const& p) {
  if (p.first_attempt) {
    operation_start_ = p.attempt_start;
  }
}

void OperationLatency::PostCall(opentelemetry::context::Context const&,
                                grpc::ClientContext const& client_context,
                                PostCallParams const&) {
  auto response_params = GetResponseParamsFromTrailingMetadata(client_context);
  if (response_params) {
    resource_labels_.cluster = response_params->cluster_id();
    resource_labels_.zone = response_params->zone_id();
  }
}

void OperationLatency::OnDone(opentelemetry::context::Context const& context,
                              OnDoneParams const& p) {
  if (!operation_start_.has_value()) return;
  data_labels_.status = StatusCodeToString(p.operation_status.code());
  auto operation_elapsed = std::chrono::duration_cast<LatencyDuration>(
      p.operation_end - *operation_start_);
  operation_latencies_->Record(operation_elapsed.count(),
                               IntoLabelMap(resource_labels_, data_labels_),
                               context);
}

std::unique_ptr<TableSchemaMetric> OperationLatency::clone(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels) const {
  auto m = std::make_unique<OperationLatency>(*this);
  m->resource_labels_ = resource_labels;
  m->data_labels_ = data_labels;
  return m;
}

AttemptLatency::AttemptLatency(
    std::string const& instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : attempt_latencies_(provider
                             ->GetMeter(instrumentation_scope,
                                        kMeterInstrumentationScopeVersion)
                             ->CreateDoubleHistogram("attempt_latencies")) {}

void AttemptLatency::PreCall(opentelemetry::context::Context const&,
                             PreCallParams const& p) {
  attempt_start_ = p.attempt_start;
}

void AttemptLatency::PostCall(opentelemetry::context::Context const& context,
                              grpc::ClientContext const& client_context,
                              PostCallParams const& p) {
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  std::optional<google::bigtable::v2::ResponseParams> response_params =
      GetResponseParamsFromTrailingMetadata(client_context);
  UpdateResourceLabels(resource_labels_, std::move(response_params));

  auto attempt_elapsed = std::chrono::duration_cast<LatencyDuration>(
      p.attempt_end - attempt_start_);
  attempt_latencies_->Record(attempt_elapsed.count(),
                             IntoLabelMap(resource_labels_, data_labels_),
                             context);
}

std::unique_ptr<TableSchemaMetric> AttemptLatency::clone(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels) const {
  auto m = std::make_unique<AttemptLatency>(*this);
  m->resource_labels_ = resource_labels;
  m->data_labels_ = data_labels;
  return m;
}

AttemptLatency2::AttemptLatency2(
    std::string const& instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : attempt_latencies2_(provider
                              ->GetMeter(instrumentation_scope,
                                         kMeterInstrumentationScopeVersion)
                              ->CreateDoubleHistogram("attempt_latencies2")) {}

void AttemptLatency2::PreCall(opentelemetry::context::Context const&,
                              PreCallParams const& p) {
  attempt_start_ = p.attempt_start;
}

void AttemptLatency2::PostCall(opentelemetry::context::Context const& context,
                               grpc::ClientContext const& client_context,
                               PostCallParams const& p) {
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  std::optional<google::bigtable::v2::ResponseParams> response_params =
      GetResponseParamsFromTrailingMetadata(client_context);
  UpdateResourceLabels(resource_labels_, std::move(response_params));

  std::optional<google::bigtable::v2::PeerInfo> peer_info =
      GetPeerInfoFromServerMetadata(client_context);
  if (peer_info) {
    peer_info_labels_.transport_type = absl::AsciiStrToLower(
        google::bigtable::v2::PeerInfo::TransportType_Name(
            peer_info->transport_type()));
    peer_info_labels_.transport_region =
        absl::AsciiStrToLower(peer_info->application_frontend_region());
    peer_info_labels_.transport_subzone =
        absl::AsciiStrToLower(peer_info->application_frontend_subzone());
  } else {
    peer_info_labels_.transport_type = absl::AsciiStrToLower(
        google::bigtable::v2::PeerInfo::TransportType_Name(
            google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_UNKNOWN));
    peer_info_labels_.transport_region.clear();
    peer_info_labels_.transport_subzone.clear();
  }

  auto attempt_elapsed = std::chrono::duration_cast<LatencyDuration>(
      p.attempt_end - attempt_start_);
  attempt_latencies2_->Record(
      attempt_elapsed.count(),
      IntoLabelMap(resource_labels_, data_labels_, {}, peer_info_labels_),
      context);
}

std::unique_ptr<TableSchemaMetric> AttemptLatency2::clone(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels) const {
  auto m = std::make_unique<AttemptLatency2>(*this);
  m->resource_labels_ = resource_labels;
  m->data_labels_ = data_labels;
  return m;
}

RetryCount::RetryCount(
    std::string const& instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : retry_count_(
          provider
              ->GetMeter(instrumentation_scope,
                         kMeterInstrumentationScopeVersion)
              ->CreateUInt64Counter(
                  "retry_count",
                  "The number of additional RPCs sent by the client.")) {}

void RetryCount::PreCall(opentelemetry::context::Context const&,
                         PreCallParams const& p) {
  if (!p.first_attempt) {
    num_retries_++;
  }
}

void RetryCount::PostCall(opentelemetry::context::Context const&,
                          grpc::ClientContext const& client_context,
                          PostCallParams const&) {
  auto response_params = GetResponseParamsFromTrailingMetadata(client_context);
  if (response_params) {
    resource_labels_.cluster = response_params->cluster_id();
    resource_labels_.zone = response_params->zone_id();
  }
}

void RetryCount::OnDone(opentelemetry::context::Context const& context,
                        OnDoneParams const& p) {
  data_labels_.status = StatusCodeToString(p.operation_status.code());
  retry_count_->Add(num_retries_,
                    IntoLabelMap(resource_labels_, data_labels_,
                                 std::set<std::string>{"streaming"}),
                    context);
}

std::unique_ptr<TableSchemaMetric> RetryCount::clone(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels) const {
  auto m = std::make_unique<RetryCount>(*this);
  m->resource_labels_ = resource_labels;
  m->data_labels_ = data_labels;
  return m;
}

FirstResponseLatency::FirstResponseLatency(
    std::string const& instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : first_response_latencies_(
          provider
              ->GetMeter(instrumentation_scope,
                         kMeterInstrumentationScopeVersion)
              ->CreateDoubleHistogram("first_response_latencies")) {}

void FirstResponseLatency::PreCall(opentelemetry::context::Context const&,
                                   PreCallParams const& p) {
  if (p.first_attempt) {
    operation_start_ = p.attempt_start;
  }
}

void FirstResponseLatency::PostCall(opentelemetry::context::Context const&,
                                    grpc::ClientContext const& client_context,
                                    PostCallParams const&) {
  auto response_params = GetResponseParamsFromTrailingMetadata(client_context);
  if (response_params) {
    resource_labels_.cluster = response_params->cluster_id();
    resource_labels_.zone = response_params->zone_id();
  }
}

void FirstResponseLatency::ElementDelivery(
    opentelemetry::context::Context const&, ElementDeliveryParams const& p) {
  if (p.first_response && operation_start_.has_value()) {
    first_response_latency_ = std::chrono::duration_cast<LatencyDuration>(
        p.element_delivery - *operation_start_);
  }
}

void FirstResponseLatency::OnDone(
    opentelemetry::context::Context const& context, OnDoneParams const& p) {
  if (first_response_latency_) {
    data_labels_.status = StatusCodeToString(p.operation_status.code());
    auto m = IntoLabelMap(resource_labels_, data_labels_,
                          std::set<std::string>{"streaming"});
    first_response_latencies_->Record(first_response_latency_->count(),
                                      std::move(m), context);
  }
}

std::unique_ptr<TableSchemaMetric> FirstResponseLatency::clone(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels) const {
  auto m = std::make_unique<FirstResponseLatency>(*this);
  m->resource_labels_ = resource_labels;
  m->data_labels_ = data_labels;
  return m;
}

ServerLatency::ServerLatency(
    std::string const& instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : server_latencies_(provider
                            ->GetMeter(instrumentation_scope,
                                       kMeterInstrumentationScopeVersion)
                            ->CreateDoubleHistogram("server_latencies")) {}

void ServerLatency::PostCall(opentelemetry::context::Context const& context,
                             grpc::ClientContext const& client_context,
                             PostCallParams const& p) {
  std::optional<google::bigtable::v2::ResponseParams> response_params =
      GetResponseParamsFromTrailingMetadata(client_context);
  UpdateResourceLabels(resource_labels_, std::move(response_params));
  data_labels_.status = StatusCodeToString(p.attempt_status.code());
  std::optional<double> server_latency =
      GetServerLatencyFromInitialMetadata(client_context);
  if (!server_latency) return;
  LabelMap m = IntoLabelMap(resource_labels_, data_labels_);
  server_latencies_->Record(*server_latency, std::move(m), context);
}

std::unique_ptr<TableSchemaMetric> ServerLatency::clone(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels) const {
  auto m = std::make_unique<ServerLatency>(*this);
  m->resource_labels_ = resource_labels;
  m->data_labels_ = data_labels;
  return m;
}

ApplicationBlockingLatency::ApplicationBlockingLatency(
    std::string const& instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : application_blocking_latencies_(
          provider
              ->GetMeter(instrumentation_scope,
                         kMeterInstrumentationScopeVersion)
              ->CreateDoubleHistogram("application_latencies")) {}

void ApplicationBlockingLatency::ElementDelivery(
    opentelemetry::context::Context const&, ElementDeliveryParams const& p) {
  element_delivery_time_ = p.element_delivery;
}

void ApplicationBlockingLatency::ElementRequest(
    opentelemetry::context::Context const&, ElementRequestParams const& p) {
  if (!element_delivery_time_.has_value()) return;
  auto application_blocking_latency =
      std::chrono::duration_cast<LatencyDuration>(p.element_request -
                                                  *element_delivery_time_);
  pending_latencies_.push_back(application_blocking_latency);
  element_delivery_time_.reset();
}

void ApplicationBlockingLatency::PostCall(
    opentelemetry::context::Context const&,
    grpc::ClientContext const& client_context, PostCallParams const&) {
  auto response_params = GetResponseParamsFromTrailingMetadata(client_context);
  if (response_params) {
    resource_labels_.cluster = response_params->cluster_id();
    resource_labels_.zone = response_params->zone_id();
  }
}

void ApplicationBlockingLatency::OnDone(
    opentelemetry::context::Context const& context, OnDoneParams const&) {
  auto m = IntoLabelMap(resource_labels_, data_labels_,
                        std::set<std::string>{"streaming", "status"});
  for (auto const& latency : pending_latencies_) {
    application_blocking_latencies_->Record(latency.count(), m, context);
  }
  pending_latencies_.clear();
  element_delivery_time_.reset();
}

std::unique_ptr<TableSchemaMetric> ApplicationBlockingLatency::clone(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels) const {
  auto m = std::make_unique<ApplicationBlockingLatency>(*this);
  m->resource_labels_ = resource_labels;
  m->data_labels_ = data_labels;
  return m;
}

ConnectivityErrorCount::ConnectivityErrorCount(
    std::string const& instrumentation_scope,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : connectivity_error_count_(
          provider
              ->GetMeter(instrumentation_scope,
                         kMeterInstrumentationScopeVersion)
              ->CreateUInt64Counter("connectivity_error_count")) {}

void ConnectivityErrorCount::PostCall(
    opentelemetry::context::Context const& context,
    grpc::ClientContext const& client_context, PostCallParams const& p) {
  std::optional<google::bigtable::v2::ResponseParams> response_params =
      GetResponseParamsFromTrailingMetadata(client_context);
  Status const& status = p.attempt_status;
  data_labels_.status = StatusCodeToString(status.code());
  std::uint64_t const count =
      IsConnectivityErrorImpl(status, client_context, response_params) ? 1 : 0;
  UpdateResourceLabels(resource_labels_, std::move(response_params));
  LabelMap m = IntoLabelMap(resource_labels_, data_labels_,
                            std::set<std::string>{"streaming"});
  connectivity_error_count_->Add(count, std::move(m), context);
}

std::unique_ptr<TableSchemaMetric> ConnectivityErrorCount::clone(
    TableResourceLabels const& resource_labels,
    TableDataLabels const& data_labels) const {
  auto m = std::make_unique<ConnectivityErrorCount>(*this);
  m->resource_labels_ = resource_labels;
  m->data_labels_ = data_labels;
  return m;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

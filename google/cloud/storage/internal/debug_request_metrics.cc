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

#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_constants.h"
#include "google/cloud/version.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/nostd/string_view.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

DebugRequestMetrics::DebugRequestMetrics(
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider,
    std::string server_address)
    : client_version_(SemanticVersionString()),
      server_address_(std::move(server_address)) {
  if (!provider) return;
  meter_ =
      provider->GetMeter(kStorageMeterName, google::cloud::version_string());
  if (!meter_) return;
  request_active_ = meter_->CreateInt64UpDownCounter(
      ToNostd(kRequestActiveMetric),
      "Number of currently active in-flight Storage requests.", "{request}");
  stall_duration_ = meter_->CreateDoubleHistogram(
      ToNostd(kStallDurationMetric),
      "Client-side stall watchdog threshold that aborted a Storage attempt.",
      "s");
  auth_credential_refresh_duration_ = meter_->CreateDoubleHistogram(
      ToNostd(kAuthCredentialRefreshDurationMetric),
      "Duration of authentication credential refresh calls.", "s");
}

void DebugRequestMetrics::IncrementGrpcActiveRequests(
    std::string_view operation,
    opentelemetry::context::Context const& ctx) const {
  AddActiveRequestsImpl("grpc", operation, 1, ctx);
}

void DebugRequestMetrics::DecrementGrpcActiveRequests(
    std::string_view operation,
    opentelemetry::context::Context const& ctx) const {
  AddActiveRequestsImpl("grpc", operation, -1, ctx);
}

void DebugRequestMetrics::IncrementHttpActiveRequests(
    std::string_view operation,
    opentelemetry::context::Context const& ctx) const {
  AddActiveRequestsImpl("http", operation, 1, ctx);
}

void DebugRequestMetrics::DecrementHttpActiveRequests(
    std::string_view operation,
    opentelemetry::context::Context const& ctx) const {
  AddActiveRequestsImpl("http", operation, -1, ctx);
}

void DebugRequestMetrics::RecordGrpcStallDuration(
    StallDurationLabels const& labels,
    std::chrono::steady_clock::duration stall_timeout,
    opentelemetry::context::Context const& ctx) const {
  RecordStallDurationImpl("grpc", labels, stall_timeout, ctx);
}

void DebugRequestMetrics::RecordHttpStallDuration(
    StallDurationLabels const& labels,
    std::chrono::steady_clock::duration stall_timeout,
    opentelemetry::context::Context const& ctx) const {
  RecordStallDurationImpl("http", labels, stall_timeout, ctx);
}

void DebugRequestMetrics::RecordAuthCredentialRefreshDuration(
    std::string_view error_type, std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  if (!auth_credential_refresh_duration_) return;
  if (error_type == "OK" && elapsed < std::chrono::milliseconds(1)) return;
  std::array<MetricAttribute, 4> const attrs = {{
      {"gcp.client.version", ToNostd(client_version_)},
      {"gcp.client.artifact",
       opentelemetry::nostd::string_view("google-cloud-cpp")},
      {"gcp.client.service", opentelemetry::nostd::string_view("storage")},
      {"error.type", ToNostd(error_type)},
  }};
  auth_credential_refresh_duration_->Record(
      DurationToNonNegativeSeconds(elapsed),
      opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

void DebugRequestMetrics::AddActiveRequestsImpl(
    std::string_view rpc_system, std::string_view operation, std::int64_t delta,
    opentelemetry::context::Context const& ctx) const {
  if (!request_active_) return;
  std::array<MetricAttribute, 6> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, rpc_system,
      MetricAttribute{"gcp.storage.operation", ToNostd(operation)});
  request_active_->Add(
      delta, opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

void DebugRequestMetrics::RecordStallDurationImpl(
    std::string_view rpc_system, StallDurationLabels const& labels,
    std::chrono::steady_clock::duration stall_timeout,
    opentelemetry::context::Context const& ctx) const {
  if (!stall_duration_) return;
  std::array<MetricAttribute, 8> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, rpc_system,
      MetricAttribute{"gcp.storage.operation", ToNostd(labels.operation)},
      MetricAttribute{"rpc.method", ToNostd(labels.rpc_method)},
      MetricAttribute{"network.path", ToNostd(labels.network_path)});
  stall_duration_->Record(
      DurationToNonNegativeSeconds(stall_timeout),
      opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

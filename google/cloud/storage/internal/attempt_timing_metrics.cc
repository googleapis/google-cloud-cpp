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

#include "google/cloud/storage/internal/attempt_timing_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_constants.h"
#include "google/cloud/version.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/context.h>
#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

double DurationToNonNegativeSeconds(
    std::chrono::steady_clock::duration elapsed) {
  return elapsed < std::chrono::steady_clock::duration::zero()
             ? 0.0
             : std::chrono::duration<double>(elapsed).count();
}

}  // namespace

AttemptTimingMetrics::AttemptTimingMetrics(
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider,
    std::string server_address)
    : client_version_(SemanticVersionString()),
      server_address_(std::move(server_address)) {
  if (!provider) return;
  meter_ =
      provider->GetMeter(kStorageMeterName, google::cloud::version_string());
  if (!meter_) return;
  ttfb_ = meter_->CreateDoubleHistogram(
      ToNostd(kTtfbMetric),
      "Client-observed time to first response byte or ack for attempts that "
      "received a Storage server response.",
      "s");
  rpc_call_duration_ =
      meter_->CreateDoubleHistogram(ToNostd(kRpcCallDurationMetric),
                                    "Duration of a single gRPC attempt.", "s");
}

void AttemptTimingMetrics::RecordGrpcTtfb(
    TtfbLabels const& labels, std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  RecordTtfbImpl("grpc", labels, elapsed, ctx);
}

void AttemptTimingMetrics::RecordHttpTtfb(
    TtfbLabels const& labels, std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  RecordTtfbImpl("http", labels, elapsed, ctx);
}

void AttemptTimingMetrics::RecordTtfbImpl(
    std::string_view rpc_system, TtfbLabels const& labels,
    std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  if (!ttfb_) return;
  std::array<MetricAttribute, 7> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, rpc_system,
      MetricAttribute{"gcp.storage.operation", ToNostd(labels.operation)},
      MetricAttribute{"network.path", ToNostd(labels.network_path)});
  ttfb_->Record(DurationToNonNegativeSeconds(elapsed),
                opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

void AttemptTimingMetrics::RecordRpcCallDuration(
    RpcCallDurationLabels const& labels,
    std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  if (!rpc_call_duration_) return;
  std::array<MetricAttribute, 9> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, "grpc",
      MetricAttribute{"rpc.method", ToNostd(labels.rpc_method)},
      MetricAttribute{"rpc.response.status_code",
                      ToNostd(labels.rpc_status_code)},
      MetricAttribute{"error.type", ToNostd(labels.error_type)},
      MetricAttribute{"network.path", ToNostd(labels.network_path)});
  rpc_call_duration_->Record(
      DurationToNonNegativeSeconds(elapsed),
      opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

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

#include "google/cloud/storage/internal/server_duration_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_constants.h"
#include "google/cloud/version.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/context.h>
#include <array>
#include <chrono>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

ServerDurationMetrics::ServerDurationMetrics(
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider,
    std::string server_address)
    : client_version_(SemanticVersionString()),
      server_address_(std::move(server_address)) {
  if (!provider) return;
  meter_ =
      provider->GetMeter(kStorageMeterName, google::cloud::version_string());
  if (!meter_) return;
  server_duration_ = meter_->CreateDoubleHistogram(
      ToNostd(kServerDurationMetric),
      "Server-reported processing duration extracted from response metadata.",
      "s");
}

void ServerDurationMetrics::RecordGrpcServerDuration(
    ServerDurationLabels const& labels, std::chrono::duration<double> duration,
    opentelemetry::context::Context const& ctx) const {
  RecordServerDurationImpl("grpc", labels, duration, ctx);
}

void ServerDurationMetrics::RecordHttpServerDuration(
    ServerDurationLabels const& labels, std::chrono::duration<double> duration,
    opentelemetry::context::Context const& ctx) const {
  RecordServerDurationImpl("http", labels, duration, ctx);
}

void ServerDurationMetrics::RecordServerDurationImpl(
    std::string_view rpc_system, ServerDurationLabels const& labels,
    std::chrono::duration<double> duration,
    opentelemetry::context::Context const& ctx) const {
  if (!server_duration_) return;
  double const seconds = duration.count();
  if (!std::isfinite(seconds)) return;
  std::array<MetricAttribute, 7> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, rpc_system,
      MetricAttribute{"gcp.storage.operation", ToNostd(labels.operation)},
      MetricAttribute{"network.path", ToNostd(labels.network_path)});
  // Use `std::signbit` so MSVC Release (`/O2`) cannot lower a `<= 0.0` clamp
  // into `maxsd(0.0, -0.0)` and preserve `-0.0`.
  if (std::signbit(seconds)) {
    server_duration_->Record(
        0.0, opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
    return;
  }
  server_duration_->Record(
      seconds, opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

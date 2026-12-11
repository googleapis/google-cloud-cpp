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

#include "google/cloud/storage/internal/server_unreached_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_constants.h"
#include "google/cloud/version.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/context.h>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

ServerUnreachedMetrics::ServerUnreachedMetrics(
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider,
    std::string server_address)
    : client_version_(SemanticVersionString()),
      server_address_(std::move(server_address)) {
  if (!provider) return;
  meter_ =
      provider->GetMeter(kStorageMeterName, google::cloud::version_string());
  if (!meter_) return;
  server_unreached_ = meter_->CreateUInt64Counter(
      ToNostd(kServerUnreachedMetric),
      "Number of failed attempts proven not to have reached Google Cloud "
      "Storage (responses lacking Cloud Storage server headers, or "
      "pre-response failures such as DNS, TLS, connection, or auth errors; "
      "excludes ambiguous aborts like timeouts or cancellations).",
      "{request}");
}

void ServerUnreachedMetrics::RecordGrpcServerUnreached(
    ServerUnreachedLabels const& labels,
    opentelemetry::context::Context const& ctx) const {
  RecordServerUnreachedImpl("grpc", labels, ctx);
}

void ServerUnreachedMetrics::RecordHttpServerUnreached(
    ServerUnreachedLabels const& labels,
    opentelemetry::context::Context const& ctx) const {
  RecordServerUnreachedImpl("http", labels, ctx);
}

void ServerUnreachedMetrics::RecordServerUnreachedImpl(
    std::string_view rpc_system, ServerUnreachedLabels const& labels,
    opentelemetry::context::Context const& ctx) const {
  if (!server_unreached_) return;
  std::array<MetricAttribute, 8> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, rpc_system,
      MetricAttribute{"gcp.storage.operation", ToNostd(labels.operation)},
      MetricAttribute{"error.type", ToNostd(labels.error_type)},
      MetricAttribute{"network.path", ToNostd(labels.network_path)});
  server_unreached_->Add(std::uint64_t{1},
                         opentelemetry::common::MakeKeyValueIterableView(attrs),
                         ctx);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

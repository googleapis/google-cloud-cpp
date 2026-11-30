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

#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_constants.h"
#include "google/cloud/version.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/context.h>
#include <array>
#include <cstdint>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

PayloadMetrics::PayloadMetrics(
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider,
    std::string server_address, std::string rpc_system)
    : client_version_(SemanticVersionString()),
      server_address_(std::move(server_address)),
      rpc_system_(std::move(rpc_system)) {
  if (!provider) return;
  meter_ =
      provider->GetMeter(kStorageMeterName, google::cloud::version_string());
  if (!meter_) return;
  request_body_size_ = meter_->CreateUInt64Histogram(
      ToNostd(kRequestBodySizeMetric),
      "Total logical payload bytes uploaded per logical GCS operation.", "By");
  response_body_size_ = meter_->CreateUInt64Histogram(
      ToNostd(kResponseBodySizeMetric),
      "Total logical payload bytes downloaded per logical GCS operation.",
      "By");
}

void PayloadMetrics::RecordRequestBodySize(
    PayloadLabels const& labels, std::uint64_t bytes,
    opentelemetry::context::Context const& ctx) const {
  RecordBodySize(request_body_size_.get(), labels, bytes, ctx);
}

void PayloadMetrics::RecordResponseBodySize(
    PayloadLabels const& labels, std::uint64_t bytes,
    opentelemetry::context::Context const& ctx) const {
  RecordBodySize(response_body_size_.get(), labels, bytes, ctx);
}

void PayloadMetrics::RecordBodySize(
    opentelemetry::metrics::Histogram<std::uint64_t>* histogram,
    PayloadLabels const& labels, std::uint64_t bytes,
    opentelemetry::context::Context const& ctx) const {
  if (!histogram) return;
  std::array<MetricAttribute, 7> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, rpc_system_,
      MetricAttribute{"gcp.storage.operation", ToNostd(labels.operation)},
      MetricAttribute{"gcp.client.method", ToNostd(labels.client_method)});
  histogram->Record(
      bytes, opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

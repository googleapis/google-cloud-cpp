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

#include "google/cloud/storage/internal/network_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_constants.h"
#include "google/cloud/version.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/context.h>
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
namespace {

std::string_view DirectionToString(NetworkIoDirection direction) {
  switch (direction) {
    case NetworkIoDirection::kReceive:
      return "receive";
    case NetworkIoDirection::kTransmit:
      return "transmit";
  }
  return "unknown";
}

}  // namespace

NetworkMetrics::NetworkMetrics(
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider,
    std::string server_address)
    : client_version_(SemanticVersionString()),
      server_address_(std::move(server_address)) {
  if (!provider) return;
  meter_ =
      provider->GetMeter(kStorageMeterName, google::cloud::version_string());
  if (!meter_) return;
  dns_lookup_duration_ = meter_->CreateDoubleHistogram(
      ToNostd(kNetworkDnsLookupDurationMetric),
      "Duration of DNS resolution for Storage connections.", "s");
  tcp_connect_duration_ = meter_->CreateDoubleHistogram(
      ToNostd(kNetworkTcpConnectDurationMetric),
      "Duration of TCP connection establishment for Storage connections.", "s");
  tls_handshake_duration_ = meter_->CreateDoubleHistogram(
      ToNostd(kNetworkTlsHandshakeDurationMetric),
      "Duration of TLS or ALTS handshake for Storage connections.", "s");
  network_io_ = meter_->CreateUInt64Counter(
      ToNostd(kNetworkIoMetric),
      "Total wire bytes transmitted or received on Storage sockets.", "By");
}

void NetworkMetrics::RecordGrpcDnsLookupDuration(
    std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  RecordDnsLookupImpl("grpc", elapsed, ctx);
}

void NetworkMetrics::RecordHttpDnsLookupDuration(
    std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  RecordDnsLookupImpl("http", elapsed, ctx);
}

void NetworkMetrics::RecordGrpcTcpConnectDuration(
    std::string_view network_path, std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  RecordPathDurationImpl(tcp_connect_duration_.get(), "grpc", network_path,
                         elapsed, ctx);
}

void NetworkMetrics::RecordHttpTcpConnectDuration(
    std::string_view network_path, std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  RecordPathDurationImpl(tcp_connect_duration_.get(), "http", network_path,
                         elapsed, ctx);
}

void NetworkMetrics::RecordGrpcTlsHandshakeDuration(
    std::string_view network_path, std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  RecordPathDurationImpl(tls_handshake_duration_.get(), "grpc", network_path,
                         elapsed, ctx);
}

void NetworkMetrics::RecordHttpTlsHandshakeDuration(
    std::string_view network_path, std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  RecordPathDurationImpl(tls_handshake_duration_.get(), "http", network_path,
                         elapsed, ctx);
}

void NetworkMetrics::RecordGrpcNetworkIo(
    std::string_view network_path, NetworkIoDirection direction,
    std::uint64_t bytes, opentelemetry::context::Context const& ctx) const {
  RecordNetworkIoImpl("grpc", network_path, direction, bytes, ctx);
}

void NetworkMetrics::RecordHttpNetworkIo(
    std::string_view network_path, NetworkIoDirection direction,
    std::uint64_t bytes, opentelemetry::context::Context const& ctx) const {
  RecordNetworkIoImpl("http", network_path, direction, bytes, ctx);
}

void NetworkMetrics::RecordDnsLookupImpl(
    std::string_view rpc_system, std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  if (!dns_lookup_duration_) return;
  std::array<MetricAttribute, 5> const attrs =
      MakeStorageMetricAttributes(client_version_, server_address_, rpc_system);
  dns_lookup_duration_->Record(
      DurationToNonNegativeSeconds(elapsed),
      opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

void NetworkMetrics::RecordPathDurationImpl(
    opentelemetry::metrics::Histogram<double>* histogram,
    std::string_view rpc_system, std::string_view network_path,
    std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  if (!histogram) return;
  std::array<MetricAttribute, 6> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, rpc_system,
      MetricAttribute{"network.path", ToNostd(network_path)});
  histogram->Record(DurationToNonNegativeSeconds(elapsed),
                    opentelemetry::common::MakeKeyValueIterableView(attrs),
                    ctx);
}

void NetworkMetrics::RecordNetworkIoImpl(
    std::string_view rpc_system, std::string_view network_path,
    NetworkIoDirection direction, std::uint64_t bytes,
    opentelemetry::context::Context const& ctx) const {
  if (!network_io_ || bytes == 0) return;
  std::array<MetricAttribute, 7> const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, rpc_system,
      MetricAttribute{"network.path", ToNostd(network_path)},
      MetricAttribute{"network.io.direction",
                      ToNostd(DirectionToString(direction))});
  network_io_->Add(bytes,
                   opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

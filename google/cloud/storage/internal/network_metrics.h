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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_NETWORK_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_NETWORK_METRICS_H

#include "google/cloud/storage/version.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Direction of socket wire I/O for `gcp.storage.client.network.io`.
enum class NetworkIoDirection {
  kReceive,
  kTransmit,
};

/// Thread-safe recorder for network-layer debug OpenTelemetry Storage metrics:
/// - `gcp.storage.client.network.dns.lookup.duration`
/// - `gcp.storage.client.network.tcp.connect.duration`
/// - `gcp.storage.client.network.tls.handshake.duration`
/// - `gcp.storage.client.network.io`
///
/// A single instance can be shared across gRPC and HTTP transports. When
/// constructed with a null provider, all methods are no-ops.
class NetworkMetrics {
 public:
  NetworkMetrics(opentelemetry::nostd::shared_ptr<
                     opentelemetry::metrics::MeterProvider> const& provider,
                 std::string server_address);

  /// Records completed DNS resolution latency (`rpc.system.name = "grpc"`) from
  /// DNS query start to completion. Applies only to DNS-resolved endpoints
  /// (`dns:///`); callers must not invoke this for xDS-resolved DirectPath
  /// endpoints (`google-c2p:///`). Omits `network.path` because DNS precedes
  /// connection routing. Negative durations are clamped to `0.0`.
  void RecordGrpcDnsLookupDuration(
      std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

  /// Records completed DNS resolution latency (`rpc.system.name = "http"`) from
  /// DNS query start to completion. Callers deriving this from
  /// `RestContext::namelookup_time` should record only completed lookups and
  /// skip reused connections where the timing is `0`. Omits `network.path`
  /// because DNS precedes connection routing. Negative durations are clamped to
  /// `0.0`.
  void RecordHttpDnsLookupDuration(
      std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

  /// Records completed TCP connection establishment latency
  /// (`rpc.system.name = "grpc"`) from TCP dial start to completion. Negative
  /// durations are clamped to `0.0`.
  void RecordGrpcTcpConnectDuration(
      std::string_view network_path,
      std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

  /// Records completed TCP connection establishment latency
  /// (`rpc.system.name = "http"`) from TCP connect start to completion. Because
  /// `RestContext::connect_time` is cumulative from request start (and `0` on
  /// reused connections), callers should pass `connect_time - namelookup_time`
  /// only when a new TCP connection completed. Negative durations are clamped
  /// to `0.0`.
  void RecordHttpTcpConnectDuration(
      std::string_view network_path,
      std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

  /// Records completed TLS/ALTS handshake latency (`rpc.system.name = "grpc"`)
  /// from TCP connect completion to handshake completion. Callers should only
  /// record successful handshakes. Negative durations are clamped to `0.0`.
  void RecordGrpcTlsHandshakeDuration(
      std::string_view network_path,
      std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

  /// Records completed TLS handshake latency (`rpc.system.name = "http"`) from
  /// TCP connect completion to handshake completion. Callers should only record
  /// successful handshakes; because `RestContext::appconnect_time` is
  /// cumulative from request start (and `0` on reused connections), pass
  /// `appconnect_time - connect_time` only when a new handshake completed.
  /// Negative durations are clamped to `0.0`.
  void RecordHttpTlsHandshakeDuration(
      std::string_view network_path,
      std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

  /// Records socket-layer wire bytes (below TLS, distinct from application
  /// payload sizes) transferred over a gRPC connection
  /// (`rpc.system.name = "grpc"`). Zero-byte calls are ignored.
  void RecordGrpcNetworkIo(std::string_view network_path,
                           NetworkIoDirection direction, std::uint64_t bytes,
                           opentelemetry::context::Context const& ctx) const;

  /// Records socket-layer wire bytes (below TLS, distinct from application
  /// payload sizes) transferred over an HTTP connection
  /// (`rpc.system.name = "http"`). Zero-byte calls are ignored.
  void RecordHttpNetworkIo(std::string_view network_path,
                           NetworkIoDirection direction, std::uint64_t bytes,
                           opentelemetry::context::Context const& ctx) const;

 private:
  void RecordDnsLookupImpl(std::string_view rpc_system,
                           std::chrono::steady_clock::duration elapsed,
                           opentelemetry::context::Context const& ctx) const;

  void RecordPathDurationImpl(
      opentelemetry::metrics::Histogram<double>* histogram,
      std::string_view rpc_system, std::string_view network_path,
      std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

  void RecordNetworkIoImpl(std::string_view rpc_system,
                           std::string_view network_path,
                           NetworkIoDirection direction, std::uint64_t bytes,
                           opentelemetry::context::Context const& ctx) const;

  std::string client_version_;
  std::string server_address_;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter_;
  opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>
      dns_lookup_duration_;
  opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>
      tcp_connect_duration_;
  opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>
      tls_handshake_duration_;
  opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::Counter<std::uint64_t>>
      network_io_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_NETWORK_METRICS_H

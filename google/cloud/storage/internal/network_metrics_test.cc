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
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/version.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <opentelemetry/version.h>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::testing::_;
using ::testing::ByMove;
using ::testing::DoubleNear;
using ::testing::Eq;
using ::testing::Pair;
using ::testing::Return;
using ::testing::StrictMock;
using ::testing::UnorderedElementsAre;

using DoubleHistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;
using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

TEST(NetworkMetricsTest, RecordsAllFourNetworkInstrumentsWithSpecAttributes) {
  std::map<std::string, std::string> dns_grpc_attrs;
  std::map<std::string, std::string> dns_http_attrs;
  auto dns_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*dns_hist, Record(DoubleNear(0.015, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 11);
        dns_grpc_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*dns_hist, Record(DoubleNear(0.025, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 12);
        dns_http_attrs = ExtractStringMetricAttrs(kv);
      });

  std::map<std::string, std::string> tcp_grpc_attrs;
  std::map<std::string, std::string> tcp_http_attrs;
  auto tcp_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*tcp_hist, Record(DoubleNear(0.0015, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 21);
        tcp_grpc_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*tcp_hist, Record(DoubleNear(0.04, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 22);
        tcp_http_attrs = ExtractStringMetricAttrs(kv);
      });

  std::map<std::string, std::string> tls_grpc_attrs;
  std::map<std::string, std::string> tls_http_attrs;
  auto tls_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*tls_hist, Record(DoubleNear(0.05, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 31);
        tls_grpc_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*tls_hist, Record(DoubleNear(0.06, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 32);
        tls_http_attrs = ExtractStringMetricAttrs(kv);
      });

  std::map<std::string, std::string> io_xmit_attrs;
  std::map<std::string, std::string> io_recv_attrs;
  auto io_counter = std::make_unique<StrictMock<MockCounter<std::uint64_t>>>();
  EXPECT_CALL(*io_counter, Add(std::uint64_t{1}, _, _))
      .WillOnce([&](std::uint64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 41);
        io_xmit_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*io_counter, Add(std::uint64_t{8192}, _, _))
      .WillOnce([&](std::uint64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 42);
        io_recv_attrs = ExtractStringMetricAttrs(kv);
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.network.dns.lookup.duration"),
                          _, Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(dns_hist.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.network.tcp.connect.duration"),
                          _, Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(tcp_hist.release()))));
  EXPECT_CALL(
      *meter,
      CreateDoubleHistogram(
          Eq("gcp.storage.client.network.tls.handshake.duration"), _, Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(tls_hist.release()))));
  EXPECT_CALL(*meter, CreateUInt64Counter(Eq("gcp.storage.client.network.io"),
                                          _, Eq("By")))
      .WillOnce(Return(ByMove(CounterPtr(io_counter.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) {
#endif
        EXPECT_EQ(std::string(scope.data(), scope.size()), "gl-cpp");
        EXPECT_EQ(std::string(scope_version.data(), scope_version.size()),
                  google::cloud::version_string());
        return opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
            meter);
      });

  NetworkMetrics metrics(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "private.googleapis.com");

  metrics.RecordGrpcDnsLookupDuration(
      std::chrono::milliseconds(15),
      opentelemetry::context::Context("trace_marker", std::int64_t{11}));
  metrics.RecordHttpDnsLookupDuration(
      std::chrono::milliseconds(25),
      opentelemetry::context::Context("trace_marker", std::int64_t{12}));

  metrics.RecordGrpcTcpConnectDuration(
      "cloudpath", std::chrono::microseconds(1500),
      opentelemetry::context::Context("trace_marker", std::int64_t{21}));
  metrics.RecordHttpTcpConnectDuration(
      "directpath", std::chrono::milliseconds(40),
      opentelemetry::context::Context("trace_marker", std::int64_t{22}));

  metrics.RecordGrpcTlsHandshakeDuration(
      "cloudpath", std::chrono::milliseconds(50),
      opentelemetry::context::Context("trace_marker", std::int64_t{31}));
  metrics.RecordHttpTlsHandshakeDuration(
      "directpath", std::chrono::milliseconds(60),
      opentelemetry::context::Context("trace_marker", std::int64_t{32}));

  metrics.RecordGrpcNetworkIo(
      "cloudpath", NetworkIoDirection::kTransmit, 1,
      opentelemetry::context::Context("trace_marker", std::int64_t{41}));
  metrics.RecordHttpNetworkIo(
      "directpath", NetworkIoDirection::kReceive, 8192,
      opentelemetry::context::Context("trace_marker", std::int64_t{42}));
  // Zero-byte I/O is ignored for both gRPC and HTTP.
  metrics.RecordGrpcNetworkIo("cloudpath", NetworkIoDirection::kTransmit, 0,
                              opentelemetry::context::Context{});
  metrics.RecordHttpNetworkIo("directpath", NetworkIoDirection::kReceive, 0,
                              opentelemetry::context::Context{});

  std::string const ver = std::to_string(google::cloud::version_major()) + "." +
                          std::to_string(google::cloud::version_minor()) + "." +
                          std::to_string(google::cloud::version_patch());
  EXPECT_THAT(
      dns_grpc_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "grpc")));
  EXPECT_THAT(
      dns_http_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "http")));
  EXPECT_THAT(
      tcp_grpc_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "grpc"),
                           Pair("network.path", "cloudpath")));
  EXPECT_THAT(
      tcp_http_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "http"),
                           Pair("network.path", "directpath")));
  EXPECT_THAT(
      tls_grpc_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "grpc"),
                           Pair("network.path", "cloudpath")));
  EXPECT_THAT(
      tls_http_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "http"),
                           Pair("network.path", "directpath")));
  EXPECT_THAT(
      io_xmit_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "grpc"),
                           Pair("network.path", "cloudpath"),
                           Pair("network.io.direction", "transmit")));
  EXPECT_THAT(
      io_recv_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "http"),
                           Pair("network.path", "directpath"),
                           Pair("network.io.direction", "receive")));
}

TEST(NetworkMetricsTest, ClampsNegativeDurationsToZero) {
  auto dns_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*dns_hist, Record(0.0, _, _)).Times(3);
  auto tcp_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*tcp_hist, Record(0.0, _, _)).Times(3);
  auto tls_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*tls_hist, Record(0.0, _, _)).Times(3);
  auto io_counter = std::make_unique<StrictMock<MockCounter<std::uint64_t>>>();

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.network.dns.lookup.duration"),
                          _, Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(dns_hist.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.network.tcp.connect.duration"),
                          _, Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(tcp_hist.release()))));
  EXPECT_CALL(
      *meter,
      CreateDoubleHistogram(
          Eq("gcp.storage.client.network.tls.handshake.duration"), _, Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(tls_hist.release()))));
  EXPECT_CALL(*meter, CreateUInt64Counter(Eq("gcp.storage.client.network.io"),
                                          _, Eq("By")))
      .WillOnce(Return(ByMove(CounterPtr(io_counter.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));

  NetworkMetrics metrics(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "private.googleapis.com");
  opentelemetry::context::Context const ctx;
  metrics.RecordGrpcDnsLookupDuration(std::chrono::milliseconds(0), ctx);
  metrics.RecordGrpcDnsLookupDuration(std::chrono::microseconds(-500), ctx);
  metrics.RecordHttpDnsLookupDuration(std::chrono::milliseconds(-5), ctx);

  metrics.RecordGrpcTcpConnectDuration("cloudpath",
                                       std::chrono::milliseconds(0), ctx);
  metrics.RecordGrpcTcpConnectDuration("cloudpath",
                                       std::chrono::microseconds(-500), ctx);
  metrics.RecordHttpTcpConnectDuration("cloudpath",
                                       std::chrono::milliseconds(-5), ctx);

  metrics.RecordGrpcTlsHandshakeDuration("directpath",
                                         std::chrono::milliseconds(0), ctx);
  metrics.RecordGrpcTlsHandshakeDuration("directpath",
                                         std::chrono::microseconds(-500), ctx);
  metrics.RecordHttpTlsHandshakeDuration("cloudpath",
                                         std::chrono::milliseconds(-1), ctx);
}

TEST(NetworkMetricsTest, HandlesNullProviderMeterAndInstruments) {
  opentelemetry::context::Context const ctx;
  auto exercise = [&](NetworkMetrics const& m) {
    m.RecordGrpcDnsLookupDuration(std::chrono::milliseconds(1), ctx);
    m.RecordHttpDnsLookupDuration(std::chrono::milliseconds(1), ctx);
    m.RecordGrpcTcpConnectDuration("cloudpath", std::chrono::milliseconds(1),
                                   ctx);
    m.RecordHttpTcpConnectDuration("cloudpath", std::chrono::milliseconds(1),
                                   ctx);
    m.RecordGrpcTlsHandshakeDuration("cloudpath", std::chrono::milliseconds(1),
                                     ctx);
    m.RecordHttpTlsHandshakeDuration("cloudpath", std::chrono::milliseconds(1),
                                     ctx);
    m.RecordGrpcNetworkIo("cloudpath", NetworkIoDirection::kReceive, 10, ctx);
    m.RecordHttpNetworkIo("cloudpath", NetworkIoDirection::kTransmit, 10, ctx);
  };
  {
    NetworkMetrics metrics(nullptr, "storage.googleapis.com");
    exercise(metrics);
  }
  {
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>()));
    NetworkMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "storage.googleapis.com");
    exercise(metrics);
  }
  {
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter, CreateDoubleHistogram).Times(3).WillRepeatedly([] {
      return DoubleHistPtr();
    });
    EXPECT_CALL(*meter, CreateUInt64Counter)
        .WillOnce(Return(ByMove(CounterPtr())));
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));
    NetworkMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "storage.googleapis.com");
    exercise(metrics);
  }
  // Partial null: only tcp_connect_duration_ is null; other instruments record.
  {
    auto dns_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
    EXPECT_CALL(*dns_hist, Record(_, _, _)).Times(2);
    auto tls_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
    EXPECT_CALL(*tls_hist, Record(_, _, _)).Times(2);
    auto io_counter =
        std::make_unique<StrictMock<MockCounter<std::uint64_t>>>();
    EXPECT_CALL(*io_counter, Add(_, _, _)).Times(2);

    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter,
                CreateDoubleHistogram(
                    Eq("gcp.storage.client.network.dns.lookup.duration"), _, _))
        .WillOnce(Return(ByMove(DoubleHistPtr(dns_hist.release()))));
    EXPECT_CALL(
        *meter,
        CreateDoubleHistogram(
            Eq("gcp.storage.client.network.tcp.connect.duration"), _, _))
        .WillOnce(Return(ByMove(DoubleHistPtr())));
    EXPECT_CALL(
        *meter,
        CreateDoubleHistogram(
            Eq("gcp.storage.client.network.tls.handshake.duration"), _, _))
        .WillOnce(Return(ByMove(DoubleHistPtr(tls_hist.release()))));
    EXPECT_CALL(*meter,
                CreateUInt64Counter(Eq("gcp.storage.client.network.io"), _, _))
        .WillOnce(Return(ByMove(CounterPtr(io_counter.release()))));
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));
    NetworkMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "storage.googleapis.com");
    exercise(metrics);
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

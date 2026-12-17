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
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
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

using HistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

TEST(ServerDurationMetricsTest, RecordsGrpcAndHttpServerDuration) {
  std::map<std::string, std::string> grpc_attrs;
  std::map<std::string, std::string> http_attrs;

  auto hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*hist, Record(DoubleNear(0.25, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        opentelemetry::context::ContextValue const val =
            ctx.GetValue("trace_marker");
        auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
        ASSERT_NE(marker, nullptr);
        EXPECT_EQ(*marker, 42);
        grpc_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*hist, Record(DoubleNear(0.0125, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        opentelemetry::context::ContextValue const val =
            ctx.GetValue("trace_marker");
        auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
        ASSERT_NE(marker, nullptr);
        EXPECT_EQ(*marker, 99);
        http_attrs = ExtractStringMetricAttrs(kv);
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.server.duration"), _, Eq("s")))
      .WillOnce(Return(ByMove(HistPtr(hist.release()))));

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

  ServerDurationMetrics metrics(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "private.googleapis.com");

  metrics.RecordGrpcServerDuration(
      {"ReadObject", "directpath"}, std::chrono::milliseconds(250),
      opentelemetry::context::Context("trace_marker", std::int64_t{42}));
  metrics.RecordHttpServerDuration(
      {"WriteObject", "cloudpath"}, std::chrono::duration<double>(0.0125),
      opentelemetry::context::Context("trace_marker", std::int64_t{99}));

  std::string const ver = std::to_string(google::cloud::version_major()) + "." +
                          std::to_string(google::cloud::version_minor()) + "." +
                          std::to_string(google::cloud::version_patch());
  EXPECT_THAT(grpc_attrs, UnorderedElementsAre(
                              Pair("gcp.client.version", ver),
                              Pair("gcp.client.artifact", "google-cloud-cpp"),
                              Pair("gcp.client.service", "storage"),
                              Pair("server.address", "private.googleapis.com"),
                              Pair("rpc.system.name", "grpc"),
                              Pair("gcp.storage.operation", "ReadObject"),
                              Pair("network.path", "directpath")));
  EXPECT_THAT(http_attrs, UnorderedElementsAre(
                              Pair("gcp.client.version", ver),
                              Pair("gcp.client.artifact", "google-cloud-cpp"),
                              Pair("gcp.client.service", "storage"),
                              Pair("server.address", "private.googleapis.com"),
                              Pair("rpc.system.name", "http"),
                              Pair("gcp.storage.operation", "WriteObject"),
                              Pair("network.path", "cloudpath")));
}

TEST(ServerDurationMetricsTest, ClampsNegativeAndIgnoresNonFiniteDurations) {
  std::map<std::string, std::string> clamped_attrs;
  auto hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*hist, Record(0.0, _, _))
      .Times(4)
      .WillOnce([](double v, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {
        EXPECT_FALSE(std::signbit(v));
      })
      .WillOnce([&](double v, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_FALSE(std::signbit(v));
        opentelemetry::context::ContextValue const val =
            ctx.GetValue("trace_marker");
        auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
        ASSERT_NE(marker, nullptr);
        EXPECT_EQ(*marker, 7);
        clamped_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillRepeatedly([](double v,
                         opentelemetry::common::KeyValueIterable const&,
                         opentelemetry::context::Context const&) {
        EXPECT_FALSE(std::signbit(v));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.server.duration"), _, Eq("s")))
      .WillOnce(Return(ByMove(HistPtr(hist.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));

  ServerDurationMetrics metrics(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "storage.googleapis.com");
  opentelemetry::context::Context const ctx;
  metrics.RecordGrpcServerDuration({"GetObject", "cloudpath"},
                                   std::chrono::milliseconds(0), ctx);
  metrics.RecordGrpcServerDuration(
      {"GetObject", "cloudpath"}, std::chrono::milliseconds(-5),
      opentelemetry::context::Context("trace_marker", std::int64_t{7}));
  std::string const ver = std::to_string(google::cloud::version_major()) + "." +
                          std::to_string(google::cloud::version_minor()) + "." +
                          std::to_string(google::cloud::version_patch());
  EXPECT_THAT(
      clamped_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "storage.googleapis.com"),
                           Pair("rpc.system.name", "grpc"),
                           Pair("gcp.storage.operation", "GetObject"),
                           Pair("network.path", "cloudpath")));
  metrics.RecordHttpServerDuration({"GetObject", "cloudpath"},
                                   std::chrono::duration<double>(-0.0), ctx);
  metrics.RecordHttpServerDuration({"GetObject", "cloudpath"},
                                   std::chrono::milliseconds(-3), ctx);
  metrics.RecordGrpcServerDuration(
      {"GetObject", "cloudpath"},
      std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN()),
      ctx);
  metrics.RecordHttpServerDuration(
      {"GetObject", "cloudpath"},
      std::chrono::duration<double>(std::numeric_limits<double>::quiet_NaN()),
      ctx);
  metrics.RecordHttpServerDuration(
      {"GetObject", "cloudpath"},
      std::chrono::duration<double>(std::numeric_limits<double>::infinity()),
      ctx);
  metrics.RecordGrpcServerDuration(
      {"GetObject", "cloudpath"},
      std::chrono::duration<double>(-std::numeric_limits<double>::infinity()),
      ctx);
}

TEST(ServerDurationMetricsTest, HandlesNullProviderMeterAndInstrument) {
  opentelemetry::context::Context const ctx;
  {
    ServerDurationMetrics metrics(nullptr, "storage.googleapis.com");
    metrics.RecordGrpcServerDuration({"ReadObject", "cloudpath"},
                                     std::chrono::milliseconds(10), ctx);
    metrics.RecordHttpServerDuration({"ReadObject", "cloudpath"},
                                     std::chrono::milliseconds(10), ctx);
  }
  {
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>()));
    ServerDurationMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "storage.googleapis.com");
    metrics.RecordGrpcServerDuration({"ReadObject", "cloudpath"},
                                     std::chrono::milliseconds(10), ctx);
    metrics.RecordHttpServerDuration({"ReadObject", "cloudpath"},
                                     std::chrono::milliseconds(10), ctx);
  }
  {
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter, CreateDoubleHistogram)
        .WillOnce(Return(ByMove(HistPtr())));
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));
    ServerDurationMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "storage.googleapis.com");
    metrics.RecordGrpcServerDuration({"ReadObject", "cloudpath"},
                                     std::chrono::milliseconds(10), ctx);
    metrics.RecordHttpServerDuration({"ReadObject", "cloudpath"},
                                     std::chrono::milliseconds(10), ctx);
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

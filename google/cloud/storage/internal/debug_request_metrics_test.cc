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

class MockInt64UpDownCounter
    : public opentelemetry::metrics::UpDownCounter<std::int64_t> {
 public:
  MOCK_METHOD(void, Add,  // NOLINT(bugprone-exception-escape)
              (std::int64_t value), (noexcept, override));
  MOCK_METHOD(void, Add,  // NOLINT(bugprone-exception-escape)
              (std::int64_t value, opentelemetry::context::Context const&),
              (noexcept, override));
  MOCK_METHOD(void, Add,  // NOLINT(bugprone-exception-escape)
              (std::int64_t value,
               opentelemetry::common::KeyValueIterable const&),
              (noexcept, override));
  MOCK_METHOD(void, Add,  // NOLINT(bugprone-exception-escape)
              (std::int64_t value,
               opentelemetry::common::KeyValueIterable const&,
               opentelemetry::context::Context const&),
              (noexcept, override));
};

using UpDownCounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::UpDownCounter<std::int64_t>>;
using DoubleHistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

TEST(DebugRequestMetricsTest, RecordsAllThreeInstrumentsWithSpecAttributes) {
  std::map<std::string, std::string> active_grpc_inc_attrs;
  std::map<std::string, std::string> active_grpc_dec_attrs;
  std::map<std::string, std::string> active_http_inc_attrs;
  std::map<std::string, std::string> active_http_dec_attrs;
  auto active_counter = std::make_unique<StrictMock<MockInt64UpDownCounter>>();
  EXPECT_CALL(*active_counter, Add(std::int64_t{1}, _, _))
      .WillOnce([&](std::int64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 11);
        active_grpc_inc_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillOnce([&](std::int64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 13);
        active_http_inc_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*active_counter, Add(std::int64_t{-1}, _, _))
      .WillOnce([&](std::int64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 12);
        active_grpc_dec_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillOnce([&](std::int64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 14);
        active_http_dec_attrs = ExtractStringMetricAttrs(kv);
      });

  std::map<std::string, std::string> stall_grpc_attrs;
  std::map<std::string, std::string> stall_http_attrs;
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(10.0, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 21);
        stall_grpc_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*stall_hist, Record(DoubleNear(5.5, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 22);
        stall_http_attrs = ExtractStringMetricAttrs(kv);
      });

  std::map<std::string, std::string> auth_ok_attrs;
  std::map<std::string, std::string> auth_err_attrs;
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.001, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 31);
        auth_ok_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.0005, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 32);
        auth_err_attrs = ExtractStringMetricAttrs(kv);
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter,
              CreateInt64UpDownCounter(Eq("gcp.storage.client.request.active"),
                                       _, Eq("{request}")))
      .WillOnce(Return(ByMove(UpDownCounterPtr(active_counter.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.stall.duration"), _, Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(stall_hist.release()))));
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(
                  Eq("gcp.storage.client.auth.credential_refresh.duration"), _,
                  Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(auth_hist.release()))));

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

  DebugRequestMetrics metrics(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "private.googleapis.com");

  metrics.IncrementGrpcActiveRequests(
      "ReadObject",
      opentelemetry::context::Context("trace_marker", std::int64_t{11}));
  metrics.DecrementGrpcActiveRequests(
      "ReadObject",
      opentelemetry::context::Context("trace_marker", std::int64_t{12}));
  metrics.IncrementHttpActiveRequests(
      "WriteObject",
      opentelemetry::context::Context("trace_marker", std::int64_t{13}));
  metrics.DecrementHttpActiveRequests(
      "WriteObject",
      opentelemetry::context::Context("trace_marker", std::int64_t{14}));

  metrics.RecordGrpcStallDuration(
      {"WriteObject", "google.storage.v2.Storage/BidiWriteObject",
       "directpath"},
      std::chrono::seconds(10),
      opentelemetry::context::Context("trace_marker", std::int64_t{21}));
  metrics.RecordHttpStallDuration(
      {"ReadObject", "google.storage.v2.Storage/ReadObject", "cloudpath"},
      std::chrono::milliseconds(5500),
      opentelemetry::context::Context("trace_marker", std::int64_t{22}));

  // Sub-millisecond OK cache hit is ignored; 1ms OK and sub-ms error record.
  metrics.RecordAuthCredentialRefreshDuration(
      "OK", std::chrono::microseconds(999),
      opentelemetry::context::Context("trace_marker", std::int64_t{30}));
  metrics.RecordAuthCredentialRefreshDuration(
      "OK", std::chrono::milliseconds(1),
      opentelemetry::context::Context("trace_marker", std::int64_t{31}));
  metrics.RecordAuthCredentialRefreshDuration(
      "AUTHENTICATION_ERROR", std::chrono::microseconds(500),
      opentelemetry::context::Context("trace_marker", std::int64_t{32}));

  std::string const ver = std::to_string(google::cloud::version_major()) + "." +
                          std::to_string(google::cloud::version_minor()) + "." +
                          std::to_string(google::cloud::version_patch());
  EXPECT_THAT(
      active_grpc_inc_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "grpc"),
                           Pair("gcp.storage.operation", "ReadObject")));
  EXPECT_EQ(active_grpc_dec_attrs, active_grpc_inc_attrs);
  EXPECT_THAT(
      active_http_inc_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "private.googleapis.com"),
                           Pair("rpc.system.name", "http"),
                           Pair("gcp.storage.operation", "WriteObject")));
  EXPECT_EQ(active_http_dec_attrs, active_http_inc_attrs);

  EXPECT_THAT(
      stall_grpc_attrs,
      UnorderedElementsAre(
          Pair("gcp.client.version", ver),
          Pair("gcp.client.artifact", "google-cloud-cpp"),
          Pair("gcp.client.service", "storage"),
          Pair("server.address", "private.googleapis.com"),
          Pair("rpc.system.name", "grpc"),
          Pair("gcp.storage.operation", "WriteObject"),
          Pair("rpc.method", "google.storage.v2.Storage/BidiWriteObject"),
          Pair("network.path", "directpath")));
  EXPECT_THAT(stall_http_attrs,
              UnorderedElementsAre(
                  Pair("gcp.client.version", ver),
                  Pair("gcp.client.artifact", "google-cloud-cpp"),
                  Pair("gcp.client.service", "storage"),
                  Pair("server.address", "private.googleapis.com"),
                  Pair("rpc.system.name", "http"),
                  Pair("gcp.storage.operation", "ReadObject"),
                  Pair("rpc.method", "google.storage.v2.Storage/ReadObject"),
                  Pair("network.path", "cloudpath")));

  // auth.credential_refresh.duration intentionally omits server.address and
  // rpc.system.name.
  EXPECT_THAT(
      auth_ok_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "OK")));
  EXPECT_THAT(
      auth_err_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "AUTHENTICATION_ERROR")));
}

TEST(DebugRequestMetricsTest, ClampsNegativeDurationsAndFiltersOkCacheHits) {
  auto active_counter = std::make_unique<StrictMock<MockInt64UpDownCounter>>();
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(0.0, _, _)).Times(2);
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(0.0, _, _)).Times(1);

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateInt64UpDownCounter)
      .WillOnce(Return(ByMove(UpDownCounterPtr(active_counter.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.stall.duration"), _, Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(stall_hist.release()))));
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(
                  Eq("gcp.storage.client.auth.credential_refresh.duration"), _,
                  Eq("s")))
      .WillOnce(Return(ByMove(DoubleHistPtr(auth_hist.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));

  DebugRequestMetrics metrics(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "private.googleapis.com");
  opentelemetry::context::Context const ctx;
  metrics.RecordGrpcStallDuration(
      {"ReadObject", "google.storage.v2.Storage/ReadObject", "unknown"},
      std::chrono::milliseconds(0), ctx);
  metrics.RecordHttpStallDuration(
      {"ReadObject", "google.storage.v2.Storage/ReadObject", "cloudpath"},
      std::chrono::milliseconds(-5), ctx);

  // Negative OK duration is < 1ms -> filtered; negative error -> clamped 0.0.
  metrics.RecordAuthCredentialRefreshDuration(
      "OK", std::chrono::milliseconds(-1), ctx);
  metrics.RecordAuthCredentialRefreshDuration(
      "TIMEOUT", std::chrono::milliseconds(-1), ctx);
}

TEST(DebugRequestMetricsTest, HandlesNullProviderMeterAndInstruments) {
  opentelemetry::context::Context const ctx;
  auto exercise = [&](DebugRequestMetrics const& m) {
    m.IncrementGrpcActiveRequests("ReadObject", ctx);
    m.DecrementGrpcActiveRequests("ReadObject", ctx);
    m.IncrementHttpActiveRequests("ReadObject", ctx);
    m.DecrementHttpActiveRequests("ReadObject", ctx);
    m.RecordGrpcStallDuration(
        {"ReadObject", "google.storage.v2.Storage/ReadObject", "cloudpath"},
        std::chrono::seconds(1), ctx);
    m.RecordHttpStallDuration(
        {"ReadObject", "google.storage.v2.Storage/ReadObject", "cloudpath"},
        std::chrono::seconds(1), ctx);
    m.RecordAuthCredentialRefreshDuration("OK", std::chrono::milliseconds(5),
                                          ctx);
  };
  {
    DebugRequestMetrics metrics(nullptr, "private.googleapis.com");
    exercise(metrics);
  }
  {
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>()));
    DebugRequestMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "private.googleapis.com");
    exercise(metrics);
  }
  {
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter, CreateInt64UpDownCounter)
        .WillOnce(Return(ByMove(UpDownCounterPtr())));
    EXPECT_CALL(*meter, CreateDoubleHistogram).Times(2).WillRepeatedly([] {
      return DoubleHistPtr();
    });
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));
    DebugRequestMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "private.googleapis.com");
    exercise(metrics);
  }
  // Partial-null instruments: each recorder checks its own instrument pointer.
  {
    auto active_counter =
        std::make_unique<StrictMock<MockInt64UpDownCounter>>();
    EXPECT_CALL(*active_counter, Add(std::int64_t{1}, _, _)).Times(2);
    EXPECT_CALL(*active_counter, Add(std::int64_t{-1}, _, _)).Times(2);
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter, CreateInt64UpDownCounter)
        .WillOnce(Return(ByMove(UpDownCounterPtr(active_counter.release()))));
    EXPECT_CALL(*meter, CreateDoubleHistogram).Times(2).WillRepeatedly([] {
      return DoubleHistPtr();
    });
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));
    DebugRequestMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "private.googleapis.com");
    exercise(metrics);
  }
  {
    auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
    EXPECT_CALL(*stall_hist, Record(DoubleNear(1.0, 1e-9), _, _)).Times(2);
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter, CreateInt64UpDownCounter)
        .WillOnce(Return(ByMove(UpDownCounterPtr())));
    EXPECT_CALL(*meter,
                CreateDoubleHistogram(Eq("gcp.storage.client.stall.duration"),
                                      _, Eq("s")))
        .WillOnce(Return(ByMove(DoubleHistPtr(stall_hist.release()))));
    EXPECT_CALL(*meter,
                CreateDoubleHistogram(
                    Eq("gcp.storage.client.auth.credential_refresh.duration"),
                    _, Eq("s")))
        .WillOnce(Return(ByMove(DoubleHistPtr())));
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));
    DebugRequestMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "private.googleapis.com");
    exercise(metrics);
  }
  {
    auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
    EXPECT_CALL(*auth_hist, Record(DoubleNear(0.005, 1e-9), _, _)).Times(1);
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter, CreateInt64UpDownCounter)
        .WillOnce(Return(ByMove(UpDownCounterPtr())));
    EXPECT_CALL(*meter,
                CreateDoubleHistogram(Eq("gcp.storage.client.stall.duration"),
                                      _, Eq("s")))
        .WillOnce(Return(ByMove(DoubleHistPtr())));
    EXPECT_CALL(*meter,
                CreateDoubleHistogram(
                    Eq("gcp.storage.client.auth.credential_refresh.duration"),
                    _, Eq("s")))
        .WillOnce(Return(ByMove(DoubleHistPtr(auth_hist.release()))));
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));
    DebugRequestMetrics metrics(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            provider),
        "private.googleapis.com");
    exercise(metrics);
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

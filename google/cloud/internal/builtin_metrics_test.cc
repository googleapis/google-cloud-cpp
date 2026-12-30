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

#include "google/cloud/internal/builtin_metrics.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/opentelemetry_attributes.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <gmock/gmock.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/version.h>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::FakeSteadyClock;
using ::google::cloud::testing_util::MakeAttributesMap;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::SetServerMetadata;
using ::testing::_;
using ::testing::ByMove;
using ::testing::DoubleEq;
using ::testing::Eq;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::Return;
using ::testing::UnorderedElementsAre;

using HistogramPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

class NoopMetric : public Metric {};

TEST(BuiltinMetricsTest, MetricBaseNoopHooks) {
  NoopMetric metric;
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  grpc::ClientContext client_context;
  SteadyClock::time_point const now = SteadyClock{}.Now();
  metric.PreCall(ctx, PreCallParams{now, true});
  metric.PostCall(ctx, client_context, PostCallParams{now, Status{}});
  metric.OnDone(ctx, OnDoneParams{now, Status{}});
}

TEST(BuiltinMetricsTest, OperationLatencyHelperRecordsEndToEndDuration) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*mock_histogram, Record(DoubleEq(25.0), _, _))
      .WillOnce([](double,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(MakeAttributesMap(attributes),
                    UnorderedElementsAre(Pair("method", "ExecuteSql"),
                                         Pair("status", "OK")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter(new MockMeter());
  EXPECT_CALL(*mock_meter,
              CreateDoubleHistogram(Eq("operation_latencies"),
                                    Eq("Total op latency"), Eq("ms")))
      .WillOnce(Return(ByMove(HistogramPtr(mock_histogram.release()))));

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider(
      new MockMeterProvider());
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
  EXPECT_CALL(*mock_provider, GetMeter(Eq("ExecuteSql"), Eq("v1"), _, _))
      .WillOnce(Return(mock_meter));
#else
  EXPECT_CALL(*mock_provider, GetMeter(Eq("ExecuteSql"), Eq("v1"), _))
      .WillOnce(Return(mock_meter));
#endif

  OperationLatencyHelper helper("ExecuteSql", "v1", "operation_latencies",
                                "Total op latency", "ms", mock_provider);
  // Verify copy semantics (used by service metric `clone()`).
  OperationLatencyHelper cloned = helper;

  FakeSteadyClock clock;
  cloned.OnPreCall(PreCallParams{clock.Now(), true});
  clock.AdvanceTime(std::chrono::milliseconds(10));
  // Subsequent retry must not reset operation_start_.
  cloned.OnPreCall(PreCallParams{clock.Now(), false});
  clock.AdvanceTime(std::chrono::milliseconds(15));

  std::unordered_map<std::string, std::string> const labels = {
      {"method", "ExecuteSql"}, {"status", "OK"}};
  cloned.Record(opentelemetry::context::RuntimeContext::GetCurrent(),
                OnDoneParams{clock.Now(), Status{}}, labels);
}

TEST(BuiltinMetricsTest, OperationLatencyHelperSkipsRecordWithoutPreCall) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*mock_histogram, Record(_, _, _)).Times(0);

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter(new MockMeter());
  EXPECT_CALL(*mock_meter,
              CreateDoubleHistogram(Eq("operation_latencies"),
                                    Eq("Total op latency"), Eq("ms")))
      .WillOnce(Return(ByMove(HistogramPtr(mock_histogram.release()))));

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider(
      new MockMeterProvider());
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
  EXPECT_CALL(*mock_provider, GetMeter(Eq("ExecuteSql"), Eq("v1"), _, _))
      .WillOnce(Return(mock_meter));
#else
  EXPECT_CALL(*mock_provider, GetMeter(Eq("ExecuteSql"), Eq("v1"), _))
      .WillOnce(Return(mock_meter));
#endif

  OperationLatencyHelper helper("ExecuteSql", "v1", "operation_latencies",
                                "Total op latency", "ms", mock_provider);
  FakeSteadyClock clock;
  clock.SetTime(SteadyClock::time_point{} + std::chrono::hours(100));
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  std::unordered_map<std::string, std::string> const labels = {
      {"method", "ExecuteSql"}, {"status", "PERMISSION_DENIED"}};

  helper.Record(
      ctx, OnDoneParams{clock.Now(), Status{StatusCode::kPermissionDenied, ""}},
      labels);

  // A non-first-attempt OnPreCall does not initialize operation_start_.
  helper.OnPreCall(PreCallParams{clock.Now(), false});
  clock.AdvanceTime(std::chrono::milliseconds(5));
  helper.Record(
      ctx, OnDoneParams{clock.Now(), Status{StatusCode::kPermissionDenied, ""}},
      labels);
}

TEST(BuiltinMetricsTest, AttemptLatencyHelperResetsPerAttempt) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  {
    testing::InSequence seq;
    EXPECT_CALL(*mock_histogram, Record(DoubleEq(10.0), _, _))
        .WillOnce([](double,
                     opentelemetry::common::KeyValueIterable const& attributes,
                     opentelemetry::context::Context const&) {
          EXPECT_THAT(MakeAttributesMap(attributes),
                      UnorderedElementsAre(Pair("status", "UNAVAILABLE")));
        });
    EXPECT_CALL(*mock_histogram, Record(DoubleEq(4.5), _, _))
        .WillOnce([](double,
                     opentelemetry::common::KeyValueIterable const& attributes,
                     opentelemetry::context::Context const&) {
          EXPECT_THAT(MakeAttributesMap(attributes),
                      UnorderedElementsAre(Pair("status", "OK")));
        });
  }

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter(new MockMeter());
  EXPECT_CALL(*mock_meter,
              CreateDoubleHistogram(Eq("attempt_latencies"), Eq(""), Eq("")))
      .WillOnce(Return(ByMove(HistogramPtr(mock_histogram.release()))));

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider(
      new MockMeterProvider());
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
  EXPECT_CALL(*mock_provider, GetMeter(Eq("Commit"), Eq("v1"), _, _))
      .WillOnce(Return(mock_meter));
#else
  EXPECT_CALL(*mock_provider, GetMeter(Eq("Commit"), Eq("v1"), _))
      .WillOnce(Return(mock_meter));
#endif

  AttemptLatencyHelper helper("Commit", "v1", "attempt_latencies", "", "",
                              mock_provider);
  FakeSteadyClock clock;
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();

  helper.OnPreCall(PreCallParams{clock.Now(), true});
  clock.AdvanceTime(std::chrono::milliseconds(10));
  helper.Record(
      ctx,
      PostCallParams{clock.Now(), Status{StatusCode::kUnavailable, "retry"}},
      std::unordered_map<std::string, std::string>{{"status", "UNAVAILABLE"}});

  clock.AdvanceTime(std::chrono::milliseconds(50));  // backoff
  helper.OnPreCall(PreCallParams{clock.Now(), false});
  clock.AdvanceTime(std::chrono::microseconds(4500));
  helper.Record(ctx, PostCallParams{clock.Now(), Status{}},
                std::unordered_map<std::string, std::string>{{"status", "OK"}});
}

TEST(BuiltinMetricsTest, LatencyHelpersHandleNullProvider) {
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      null_provider;
  OperationLatencyHelper op_helper("ExecuteSql", "v1", "operation_latencies",
                                   "Total op latency", "ms", null_provider);
  AttemptLatencyHelper attempt_helper("ExecuteSql", "v1", "attempt_latencies",
                                      "Attempt latency", "ms", null_provider);
  FakeSteadyClock clock;
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  std::unordered_map<std::string, std::string> const labels = {
      {"status", "OK"}};

  op_helper.OnPreCall(PreCallParams{clock.Now(), true});
  attempt_helper.OnPreCall(PreCallParams{clock.Now(), true});
  clock.AdvanceTime(std::chrono::milliseconds(5));
  attempt_helper.Record(ctx, PostCallParams{clock.Now(), Status{}}, labels);
  op_helper.Record(ctx, OnDoneParams{clock.Now(), Status{}}, labels);
}

TEST(BuiltinMetricsTest, HasServerTiming) {
  {
    grpc::ClientContext ctx;
    SetServerMetadata(ctx, RpcMetadata{});
    EXPECT_FALSE(HasServerTiming(ctx));
    EXPECT_FALSE(HasServerTimingInMetadata(ctx.GetServerInitialMetadata()));
  }
  {
    grpc::ClientContext ctx;
    RpcMetadata md;
    md.headers.emplace("server-timing", "gfet4t7; dur=10");
    SetServerMetadata(ctx, md);
    EXPECT_TRUE(HasServerTiming(ctx));
    EXPECT_TRUE(HasServerTimingInMetadata(ctx.GetServerInitialMetadata()));
    EXPECT_FALSE(HasServerTimingInMetadata(ctx.GetServerTrailingMetadata()));
  }
  {
    grpc::ClientContext ctx;
    RpcMetadata md;
    md.trailers.emplace("server-timing", "afe; dur=3.5");
    SetServerMetadata(ctx, md);
    EXPECT_TRUE(HasServerTiming(ctx));
    EXPECT_FALSE(HasServerTimingInMetadata(ctx.GetServerInitialMetadata()));
    EXPECT_TRUE(HasServerTimingInMetadata(ctx.GetServerTrailingMetadata()));
  }
}

TEST(BuiltinMetricsTest, ParseServerTimingInitialAndTrailing) {
  grpc::ClientContext ctx;
  RpcMetadata md;
  md.headers.emplace("server-timing", " gfet4t7; dur=12.5, other; dur=99");
  md.trailers.emplace("server-timing", "afe; desc=\"sp\"; dur=4.25");
  SetServerMetadata(ctx, md);

  EXPECT_THAT(ParseServerTiming(ctx, "gfet4t7"), Optional(DoubleEq(12.5)));
  EXPECT_THAT(ParseServerTiming(ctx, "afe"), Optional(DoubleEq(4.25)));
  EXPECT_THAT(ParseServerTiming(ctx, "missing"), Eq(std::nullopt));
}

TEST(BuiltinMetricsTest, ParseServerTimingPrefersInitialOverTrailing) {
  grpc::ClientContext ctx;
  RpcMetadata md;
  md.headers.emplace("server-timing", "gfet4t7; dur=7.5");
  md.trailers.emplace("server-timing", "gfet4t7; dur=20.0");
  SetServerMetadata(ctx, md);

  EXPECT_THAT(ParseServerTiming(ctx, "gfet4t7"), Optional(DoubleEq(7.5)));
}

TEST(BuiltinMetricsTest, ParseServerTimingMultipleHeaders) {
  grpc::ClientContext ctx;
  RpcMetadata md;
  md.headers.emplace("server-timing", "gcp; dur=1");
  md.headers.emplace("server-timing", "gfet4t7; dur=15.013");
  md.trailers.emplace("server-timing", "afe; dur=0");
  SetServerMetadata(ctx, md);

  EXPECT_THAT(ParseServerTiming(ctx, "gfet4t7"), Optional(DoubleEq(15.013)));
  EXPECT_THAT(ParseServerTiming(ctx, "afe"), Optional(DoubleEq(0.0)));
}

TEST(BuiltinMetricsTest, ParseServerTimingIgnoresMalformedValues) {
  grpc::ClientContext ctx;
  RpcMetadata md;
  md.headers.emplace("server-timing",
                     "gfet4t7; dur=abc, gfet4t7; dur=12ms, gfet4t7; dur=-1, "
                     "gfet4t7; dur=-0.0, gfet4t7; dur=nan, gfet4t7; dur=inf");
  md.trailers.emplace("server-timing", "afe; dur=bad, afe; dur=2.5");
  SetServerMetadata(ctx, md);

  EXPECT_THAT(ParseServerTiming(ctx, "gfet4t7"), Eq(std::nullopt));
  EXPECT_THAT(ParseServerTiming(ctx, "afe"), Optional(DoubleEq(2.5)));
}

TEST(BuiltinMetricsTest, GenerateClientUidFormat) {
  constexpr char const* kAllowedChars = "abcdefghijklmnopqrstuvwxyz0123456789";
  std::string const uid1 = GenerateClientUid();
  std::string const uid2 = GenerateClientUid();
  EXPECT_EQ(uid1.size(), 16U);
  EXPECT_EQ(uid1.find_first_not_of(kAllowedChars), std::string::npos);
  EXPECT_EQ(uid2.size(), 16U);
  EXPECT_EQ(uid2.find_first_not_of(kAllowedChars), std::string::npos);
  EXPECT_NE(uid1, uid2);
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

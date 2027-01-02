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
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/spanner/internal/spanner_schema_metrics.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/opentelemetry_attributes.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <gmock/gmock.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/semconv/incubating/cloud_attributes.h>
#include <opentelemetry/version.h>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace spanner_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::internal::OnDoneParams;
using ::google::cloud::internal::PostCallParams;
using ::google::cloud::internal::PreCallParams;
using ::google::cloud::testing_util::FakeSteadyClock;
using ::google::cloud::testing_util::MakeAttributesMap;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::SetServerMetadata;
using ::testing::_;
using ::testing::ByMove;
using ::testing::DoubleEq;
using ::testing::Eq;
using ::testing::Pair;
using ::testing::Return;
using ::testing::SizeIs;
using ::testing::UnorderedElementsAre;

using HistogramPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;
using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;

SpannerDataLabels SampleLabels() {
  return SpannerDataLabels{
      /*database=*/"my-db",
      /*client_name=*/"spanner-cpp/3.16.0",
      /*client_uid=*/"abcdefghijklmnop",
      /*method=*/"Spanner.ExecuteSql",
      /*status=*/"",
      /*directpath_enabled=*/"false",
      /*directpath_used=*/"false",
  };
}

opentelemetry::nostd::shared_ptr<MockMeterProvider> ExpectMeter(
    std::string const& scope,
    opentelemetry::nostd::shared_ptr<MockMeter> const& mock_meter) {
  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider(
      new MockMeterProvider());
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
  EXPECT_CALL(*mock_provider, GetMeter(Eq(scope), Eq("v1"), _, _))
      .WillOnce(Return(mock_meter));
#else
  EXPECT_CALL(*mock_provider, GetMeter(Eq(scope), Eq("v1"), _))
      .WillOnce(Return(mock_meter));
#endif
  return mock_provider;
}

TEST(SpannerSchemaMetricsTest, HistogramBoundariesAndViews) {
  std::vector<double> const& bounds = SpannerHistogramBoundaries();
  ASSERT_THAT(bounds, SizeIs(50));
  EXPECT_THAT(bounds.front(), DoubleEq(0.0));
  EXPECT_THAT(bounds.back(), DoubleEq(3200000.0));

  std::vector<otel_internal::HistogramViewSpec> const enabled_views =
      MakeSpannerHistogramViews(
          spanner::experimental::AfeServerTiming::kEnabled);
  ASSERT_THAT(enabled_views, SizeIs(4));
  EXPECT_THAT(enabled_views[0].name, Eq("operation_latencies"));
  EXPECT_THAT(enabled_views[1].name, Eq("attempt_latencies"));
  EXPECT_THAT(enabled_views[2].name, Eq("gfe_latencies"));
  EXPECT_THAT(enabled_views[3].name, Eq("afe_latencies"));
  for (auto const& v : enabled_views) {
    EXPECT_THAT(v.scope.name, Eq(""));
    EXPECT_THAT(v.scope.version, Eq("v1"));
    EXPECT_THAT(v.scope.schema, Eq(""));
    EXPECT_THAT(v.unit, Eq("ms"));
    EXPECT_THAT(v.boundaries, SizeIs(50));
  }

  std::vector<otel_internal::HistogramViewSpec> const disabled_views =
      MakeSpannerHistogramViews(
          spanner::experimental::AfeServerTiming::kDisabled);
  ASSERT_THAT(disabled_views, SizeIs(3));
}

TEST(SpannerSchemaMetricsTest, GenerateClientHashVectors) {
  EXPECT_THAT(GenerateClientHash(""), Eq("000000"));
  // Standard 64-bit FNV-1a vectors:
  // FNV-1a("a")      = 0xaf63dc4c8601ec8c -> >> 54 = 0x2bd -> "0002bd"
  // FNV-1a("foobar") = 0x85944171f73967e8 -> >> 54 = 0x216 -> "000216"
  EXPECT_THAT(GenerateClientHash("a"), Eq("0002bd"));
  EXPECT_THAT(GenerateClientHash("foobar"), Eq("000216"));
  std::string const hash = GenerateClientHash("abcdefghijklmnop");
  ASSERT_EQ(hash.size(), 6U);
  EXPECT_EQ(hash.substr(0, 3), "000");
  EXPECT_GE(hash[3], '0');
  EXPECT_LE(hash[3], '3');
  EXPECT_EQ(hash.find_first_not_of("0123456789abcdef"), std::string::npos);
}

TEST(SpannerSchemaMetricsTest, MakeSpannerMonitoredResource) {
  namespace sc = ::opentelemetry::semconv;
  spanner::Database const db("test-project", "test-instance", "test-db");
  opentelemetry::sdk::resource::Resource const resource =
      opentelemetry::sdk::resource::Resource::Create(
          {{sc::cloud::kCloudRegion, "us-central1"}});

  google::api::MonitoredResource const mr =
      MakeSpannerMonitoredResource(db, "foobar", resource);
  EXPECT_THAT(mr.type(), Eq("spanner_instance_client"));
  EXPECT_THAT(mr.labels(),
              UnorderedElementsAre(Pair("project_id", "test-project"),
                                   Pair("instance_id", "test-instance"),
                                   Pair("instance_config", "unknown"),
                                   Pair("location", "us-central1"),
                                   Pair("client_hash", "000216")));
}

TEST(SpannerSchemaMetricsTest, OperationLatency) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*mock_histogram, Record(DoubleEq(25.0), _, _))
      .WillOnce([](double,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(Pair("database", "my-db"),
                                 Pair("client_name", "spanner-cpp/3.16.0"),
                                 Pair("client_uid", "abcdefghijklmnop"),
                                 Pair("method", "Spanner.ExecuteSql"),
                                 Pair("status", "OK"),
                                 Pair("directpath_enabled", "false"),
                                 Pair("directpath_used", "false")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter(new MockMeter());
  EXPECT_CALL(*mock_meter,
              CreateDoubleHistogram(Eq("operation_latencies"), _, Eq("ms")))
      .WillOnce(Return(ByMove(HistogramPtr(mock_histogram.release()))));

  OperationLatency metric("Spanner.ExecuteSql",
                          ExpectMeter("Spanner.ExecuteSql", mock_meter));
  std::unique_ptr<SpannerSchemaMetric> cloned = metric.clone(SampleLabels());

  FakeSteadyClock clock;
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  cloned->PreCall(ctx, PreCallParams{clock.Now(), true});
  clock.AdvanceTime(std::chrono::milliseconds(10));
  cloned->PreCall(ctx, PreCallParams{clock.Now(), false});
  clock.AdvanceTime(std::chrono::milliseconds(15));
  cloned->OnDone(ctx, OnDoneParams{clock.Now(), Status{}});
}

TEST(SpannerSchemaMetricsTest, OperationCount) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter, Add(1U, _, _))
      .WillOnce([](std::uint64_t,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(Pair("database", "my-db"),
                                 Pair("client_name", "spanner-cpp/3.16.0"),
                                 Pair("client_uid", "abcdefghijklmnop"),
                                 Pair("method", "Spanner.ExecuteSql"),
                                 Pair("status", "DEADLINE_EXCEEDED"),
                                 Pair("directpath_enabled", "false"),
                                 Pair("directpath_used", "false")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter(new MockMeter());
  EXPECT_CALL(*mock_meter,
              CreateUInt64Counter(Eq("operation_count"), _, Eq("1")))
      .WillOnce(Return(ByMove(CounterPtr(mock_counter.release()))));

  OperationCount metric("Spanner.ExecuteSql",
                        ExpectMeter("Spanner.ExecuteSql", mock_meter));
  std::unique_ptr<SpannerSchemaMetric> cloned = metric.clone(SampleLabels());

  FakeSteadyClock clock;
  cloned->OnDone(opentelemetry::context::RuntimeContext::GetCurrent(),
                 OnDoneParams{clock.Now(), Status{StatusCode::kDeadlineExceeded,
                                                  "timeout"}});
}

TEST(SpannerSchemaMetricsTest, AttemptLatencyAndCount) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  {
    testing::InSequence seq;
    EXPECT_CALL(*mock_histogram, Record(DoubleEq(12.0), _, _))
        .WillOnce([](double,
                     opentelemetry::common::KeyValueIterable const& attributes,
                     opentelemetry::context::Context const&) {
          EXPECT_THAT(MakeAttributesMap(attributes),
                      testing::Contains(Pair("status", "UNAVAILABLE")));
        });
    EXPECT_CALL(*mock_histogram, Record(DoubleEq(3.5), _, _))
        .WillOnce([](double,
                     opentelemetry::common::KeyValueIterable const& attributes,
                     opentelemetry::context::Context const&) {
          EXPECT_THAT(MakeAttributesMap(attributes),
                      testing::Contains(Pair("status", "OK")));
        });
  }
  {
    testing::InSequence seq;
    EXPECT_CALL(*mock_counter, Add(1U, _, _))
        .WillOnce([](std::uint64_t,
                     opentelemetry::common::KeyValueIterable const& attributes,
                     opentelemetry::context::Context const&) {
          EXPECT_THAT(MakeAttributesMap(attributes),
                      testing::Contains(Pair("status", "UNAVAILABLE")));
        });
    EXPECT_CALL(*mock_counter, Add(1U, _, _))
        .WillOnce([](std::uint64_t,
                     opentelemetry::common::KeyValueIterable const& attributes,
                     opentelemetry::context::Context const&) {
          EXPECT_THAT(MakeAttributesMap(attributes),
                      testing::Contains(Pair("status", "OK")));
        });
  }

  opentelemetry::nostd::shared_ptr<MockMeter> hist_meter(new MockMeter());
  EXPECT_CALL(*hist_meter,
              CreateDoubleHistogram(Eq("attempt_latencies"), _, Eq("ms")))
      .WillOnce(Return(ByMove(HistogramPtr(mock_histogram.release()))));
  opentelemetry::nostd::shared_ptr<MockMeter> cnt_meter(new MockMeter());
  EXPECT_CALL(*cnt_meter, CreateUInt64Counter(Eq("attempt_count"), _, Eq("1")))
      .WillOnce(Return(ByMove(CounterPtr(mock_counter.release()))));

  AttemptLatency lat("Spanner.Commit",
                     ExpectMeter("Spanner.Commit", hist_meter));
  AttemptCount cnt("Spanner.Commit", ExpectMeter("Spanner.Commit", cnt_meter));
  std::unique_ptr<SpannerSchemaMetric> lat_c = lat.clone(SampleLabels());
  std::unique_ptr<SpannerSchemaMetric> cnt_c = cnt.clone(SampleLabels());

  FakeSteadyClock clock;
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  grpc::ClientContext client_ctx;

  lat_c->PreCall(ctx, PreCallParams{clock.Now(), true});
  clock.AdvanceTime(std::chrono::milliseconds(12));
  PostCallParams const p1{clock.Now(), Status{StatusCode::kUnavailable, "try"}};
  lat_c->PostCall(ctx, client_ctx, p1);
  cnt_c->PostCall(ctx, client_ctx, p1);

  clock.AdvanceTime(std::chrono::milliseconds(50));
  lat_c->PreCall(ctx, PreCallParams{clock.Now(), false});
  clock.AdvanceTime(std::chrono::microseconds(3500));
  PostCallParams const p2{clock.Now(), Status{}};
  lat_c->PostCall(ctx, client_ctx, p2);
  cnt_c->PostCall(ctx, client_ctx, p2);
}

TEST(SpannerSchemaMetricsTest, GfeAndAfeServerTimingMetrics) {
  auto gfe_hist = std::make_unique<MockHistogram<double>>();
  auto gfe_err = std::make_unique<MockCounter<std::uint64_t>>();
  auto afe_hist = std::make_unique<MockHistogram<double>>();
  auto afe_err = std::make_unique<MockCounter<std::uint64_t>>();

  EXPECT_CALL(*gfe_hist, Record(DoubleEq(8.5), _, _)).Times(1);
  EXPECT_CALL(*gfe_err, Add(1U, _, _)).Times(1);
  EXPECT_CALL(*afe_hist, Record(DoubleEq(2.25), _, _)).Times(1);
  EXPECT_CALL(*afe_err, Add(1U, _, _)).Times(1);

  opentelemetry::nostd::shared_ptr<MockMeter> m1(new MockMeter());
  EXPECT_CALL(*m1, CreateDoubleHistogram(Eq("gfe_latencies"), _, Eq("ms")))
      .WillOnce(Return(ByMove(HistogramPtr(gfe_hist.release()))));
  opentelemetry::nostd::shared_ptr<MockMeter> m2(new MockMeter());
  EXPECT_CALL(
      *m2, CreateUInt64Counter(Eq("gfe_connectivity_error_count"), _, Eq("1")))
      .WillOnce(Return(ByMove(CounterPtr(gfe_err.release()))));
  opentelemetry::nostd::shared_ptr<MockMeter> m3(new MockMeter());
  EXPECT_CALL(*m3, CreateDoubleHistogram(Eq("afe_latencies"), _, Eq("ms")))
      .WillOnce(Return(ByMove(HistogramPtr(afe_hist.release()))));
  opentelemetry::nostd::shared_ptr<MockMeter> m4(new MockMeter());
  EXPECT_CALL(
      *m4, CreateUInt64Counter(Eq("afe_connectivity_error_count"), _, Eq("1")))
      .WillOnce(Return(ByMove(CounterPtr(afe_err.release()))));

  GfeLatency gfe_l("Spanner.ExecuteSql", ExpectMeter("Spanner.ExecuteSql", m1));
  GfeConnectivityErrorCount gfe_e("Spanner.ExecuteSql",
                                  ExpectMeter("Spanner.ExecuteSql", m2));
  AfeLatency afe_l("Spanner.ExecuteSql", ExpectMeter("Spanner.ExecuteSql", m3));
  AfeConnectivityErrorCount afe_e("Spanner.ExecuteSql",
                                  ExpectMeter("Spanner.ExecuteSql", m4));

  SpannerDataLabels const labels = SampleLabels();
  auto gfe_lc = gfe_l.clone(labels);
  auto gfe_ec = gfe_e.clone(labels);
  auto afe_lc = afe_l.clone(labels);
  auto afe_ec = afe_e.clone(labels);

  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  FakeSteadyClock clock;

  // Attempt 1: GFE present in initial metadata, AFE absent -> records GFE
  // latency and AFE error independently.
  {
    grpc::ClientContext client_ctx;
    RpcMetadata md;
    md.headers.emplace("server-timing", "gfet4t7; dur=8.5");
    SetServerMetadata(client_ctx, md);
    PostCallParams const p{clock.Now(), Status{}};
    gfe_lc->PostCall(ctx, client_ctx, p);
    gfe_ec->PostCall(ctx, client_ctx, p);
    afe_lc->PostCall(ctx, client_ctx, p);
    afe_ec->PostCall(ctx, client_ctx, p);
  }

  // Attempt 2: AFE present in trailing metadata, GFE absent -> records AFE
  // latency and GFE error independently.
  {
    grpc::ClientContext client_ctx;
    RpcMetadata md;
    md.trailers.emplace("server-timing", "afe; dur=2.25");
    SetServerMetadata(client_ctx, md);
    PostCallParams const p{clock.Now(),
                           Status{StatusCode::kUnavailable, "err"}};
    gfe_lc->PostCall(ctx, client_ctx, p);
    gfe_ec->PostCall(ctx, client_ctx, p);
    afe_lc->PostCall(ctx, client_ctx, p);
    afe_ec->PostCall(ctx, client_ctx, p);
  }
}

TEST(SpannerSchemaMetricsTest, GfeSkippedWhenDirectPathUsed) {
  auto gfe_hist = std::make_unique<MockHistogram<double>>();
  auto gfe_err = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*gfe_hist, Record(_, _, _)).Times(0);
  EXPECT_CALL(*gfe_err, Add(_, _, _)).Times(0);

  opentelemetry::nostd::shared_ptr<MockMeter> m1(new MockMeter());
  EXPECT_CALL(*m1, CreateDoubleHistogram(Eq("gfe_latencies"), _, Eq("ms")))
      .WillOnce(Return(ByMove(HistogramPtr(gfe_hist.release()))));
  opentelemetry::nostd::shared_ptr<MockMeter> m2(new MockMeter());
  EXPECT_CALL(
      *m2, CreateUInt64Counter(Eq("gfe_connectivity_error_count"), _, Eq("1")))
      .WillOnce(Return(ByMove(CounterPtr(gfe_err.release()))));

  GfeLatency gfe_l("Spanner.ExecuteSql", ExpectMeter("Spanner.ExecuteSql", m1));
  GfeConnectivityErrorCount gfe_e("Spanner.ExecuteSql",
                                  ExpectMeter("Spanner.ExecuteSql", m2));

  SpannerDataLabels labels = SampleLabels();
  labels.directpath_used = "true";
  auto gfe_lc = gfe_l.clone(labels);
  auto gfe_ec = gfe_e.clone(labels);

  grpc::ClientContext client_ctx;
  SetServerMetadata(client_ctx, RpcMetadata{});
  FakeSteadyClock clock;
  PostCallParams const p{clock.Now(), Status{}};
  gfe_lc->PostCall(opentelemetry::context::RuntimeContext::GetCurrent(),
                   client_ctx, p);
  gfe_ec->PostCall(opentelemetry::context::RuntimeContext::GetCurrent(),
                   client_ctx, p);
}

TEST(SpannerSchemaMetricsTest, CloneMetricsSkipsNullEntries) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter(new MockMeter());
  EXPECT_CALL(*mock_meter,
              CreateUInt64Counter(Eq("operation_count"), _, Eq("1")))
      .WillOnce(Return(ByMove(CounterPtr(mock_counter.release()))));

  class NullCloneMetric : public SpannerSchemaMetric {
   public:
    std::unique_ptr<SpannerSchemaMetric> clone(
        SpannerDataLabels const&) const override {
      return nullptr;
    }
  };
  auto metric = std::make_shared<OperationCount>(
      "Spanner.Commit", ExpectMeter("Spanner.Commit", mock_meter));
  std::vector<std::shared_ptr<SpannerSchemaMetric const>> inputs = {
      nullptr, std::make_shared<NullCloneMetric>(), metric};
  auto cloned = CloneMetrics(SampleLabels(), inputs);
  EXPECT_THAT(cloned, SizeIs(1));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner_internal
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

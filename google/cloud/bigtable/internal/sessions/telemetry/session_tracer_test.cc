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

#include "google/cloud/bigtable/internal/sessions/telemetry/session_tracer.h"
#include "google/cloud/bigtable/version.h"
#if !defined(_WIN32) && !defined(__MACH__)
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/opentelemetry_attributes.h"
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/version.h>
#endif
#endif
#include <gmock/gmock.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace telemetry {
namespace {

TEST(SessionTracerTest, RecordsCountersAndDefaultAttributes) {
  SessionTracerConfig cfg;
  EXPECT_EQ(cfg.client_name, "cpp.Bigtable/" + bigtable::version_string());

  cfg.project_id = "proj-1";
  cfg.instance_id = "inst-1";
  cfg.app_profile_id = "app-1";
  cfg.client_name = "cpp.Bigtable/2.36.0";
  cfg.client_uid = "uid-123";
  cfg.session_type = "SESSION_TYPE_TABLE";
  cfg.session_name = "projects/proj-1/instances/inst-1/tables/t1";

  SessionTracer tracer(cfg);
  EXPECT_EQ(tracer.open_count(), 0U);
  EXPECT_EQ(tracer.close_count(), 0U);
  EXPECT_EQ(tracer.uptime_sample_count(), 0U);
  EXPECT_EQ(tracer.vrpc_count(), 0U);

  OpenLatencyAttributes open_attrs;
  open_attrs.transport_type = "transport_type_session_direct_access";
  open_attrs.status = "OK";
  open_attrs.afe_location = "us-east1-b:sub1";
  tracer.RecordSessionOpenLatencyMs(12.5, open_attrs);
  EXPECT_EQ(tracer.open_count(), 1U);
  EXPECT_DOUBLE_EQ(tracer.last_open_latency_ms(), 12.5);
  EXPECT_EQ(tracer.last_open_attributes().session_type, "SESSION_TYPE_TABLE");
  EXPECT_EQ(tracer.last_open_attributes().session_name,
            "projects/proj-1/instances/inst-1/tables/t1");
  EXPECT_EQ(tracer.last_open_attributes().afe_location, "us-east1-b:sub1");

  DurationAttributes dur_attrs;
  dur_attrs.transport_type = "transport_type_session_direct_access";
  dur_attrs.status = "OK";
  dur_attrs.closing_reason = "GOAWAY";
  dur_attrs.vrpcs = "all_ok";
  dur_attrs.ready = "true";
  tracer.RecordSessionDurationMs(60000.0, dur_attrs);
  EXPECT_EQ(tracer.close_count(), 1U);
  EXPECT_DOUBLE_EQ(tracer.last_duration_ms(), 60000.0);
  EXPECT_EQ(tracer.last_duration_attributes().closing_reason, "GOAWAY");
  EXPECT_EQ(tracer.last_duration_attributes().vrpcs, "all_ok");
  EXPECT_EQ(tracer.last_duration_attributes().ready, "true");

  UptimeAttributes up_attrs;
  up_attrs.transport_type = "transport_type_session_cloud_path";
  up_attrs.ready = "true";
  tracer.RecordSessionUptimeMs(30000.0, up_attrs);
  EXPECT_EQ(tracer.uptime_sample_count(), 1U);
  EXPECT_DOUBLE_EQ(tracer.last_uptime_ms(), 30000.0);

  TransportLatencyAttributes trans_attrs;
  trans_attrs.transport_type = "transport_type_session_direct_access";
  trans_attrs.method = "Bigtable.MutateRow";
  tracer.RecordTransportLatencyMs(0.75, trans_attrs);
  EXPECT_EQ(tracer.vrpc_count(), 1U);
  EXPECT_DOUBLE_EQ(tracer.last_transport_latency_ms(), 0.75);
  EXPECT_EQ(tracer.last_transport_attributes().method, "Bigtable.MutateRow");

  SessionTracerSnapshot const snap = tracer.snapshot();
  EXPECT_EQ(snap.open_count, 1U);
  EXPECT_EQ(snap.close_count, 1U);
  EXPECT_EQ(snap.uptime_sample_count, 1U);
  EXPECT_EQ(snap.vrpc_count, 1U);
  EXPECT_DOUBLE_EQ(snap.last_open_latency_ms, 12.5);
  EXPECT_DOUBLE_EQ(snap.last_duration_ms, 60000.0);
  EXPECT_DOUBLE_EQ(snap.last_uptime_ms, 30000.0);
  EXPECT_DOUBLE_EQ(snap.last_transport_latency_ms, 0.75);
}

TEST(SessionTracerTest, PreservesNonEmptyAttributeOverrides) {
  SessionTracerConfig cfg;
  cfg.session_type = "SESSION_TYPE_TABLE";
  cfg.session_name = "default-table";
  SessionTracer tracer(cfg);

  OpenLatencyAttributes open_attrs;
  open_attrs.session_type = "SESSION_TYPE_AUTHORIZED_VIEW";
  open_attrs.session_name = "custom-av";
  tracer.RecordSessionOpenLatencyMs(5.0, open_attrs);
  EXPECT_EQ(tracer.last_open_attributes().session_type,
            "SESSION_TYPE_AUTHORIZED_VIEW");
  EXPECT_EQ(tracer.last_open_attributes().session_name, "custom-av");

  DurationAttributes dur_attrs;
  dur_attrs.session_type = "SESSION_TYPE_MATERIALIZED_VIEW";
  dur_attrs.session_name = "custom-mv";
  tracer.RecordSessionDurationMs(10.0, dur_attrs);
  EXPECT_EQ(tracer.last_duration_attributes().session_type,
            "SESSION_TYPE_MATERIALIZED_VIEW");
  EXPECT_EQ(tracer.last_duration_attributes().session_name, "custom-mv");

  UptimeAttributes up_attrs;
  up_attrs.session_type = "SESSION_TYPE_AUTHORIZED_VIEW";
  up_attrs.session_name = "custom-up";
  tracer.RecordSessionUptimeMs(20.0, up_attrs);
  EXPECT_EQ(tracer.last_uptime_attributes().session_type,
            "SESSION_TYPE_AUTHORIZED_VIEW");
  EXPECT_EQ(tracer.last_uptime_attributes().session_name, "custom-up");

  TransportLatencyAttributes trans_attrs;
  trans_attrs.session_type = "SESSION_TYPE_MATERIALIZED_VIEW";
  trans_attrs.session_name = "custom-tr";
  tracer.RecordTransportLatencyMs(1.5, trans_attrs);
  EXPECT_EQ(tracer.last_transport_attributes().session_type,
            "SESSION_TYPE_MATERIALIZED_VIEW");
  EXPECT_EQ(tracer.last_transport_attributes().session_name, "custom-tr");
}

TEST(SessionTracerTest, ConfigureReconfiguresAndHandlesNullProvider) {
  SessionTracer tracer;
  tracer.RecordSessionOpenLatencyMs(1.0);
  EXPECT_EQ(tracer.last_open_attributes().session_type, "SESSION_TYPE_TABLE");
  EXPECT_EQ(tracer.last_open_attributes().session_name, "default");

  SessionTracerConfig cfg;
  cfg.session_type = "SESSION_TYPE_AUTHORIZED_VIEW";
  cfg.session_name = "projects/p/instances/i/tables/t/authorizedViews/av";
  cfg.meter_provider = nullptr;
  tracer.Configure(cfg);

  EXPECT_EQ(tracer.config().session_type, "SESSION_TYPE_AUTHORIZED_VIEW");
  EXPECT_EQ(tracer.config().session_name,
            "projects/p/instances/i/tables/t/authorizedViews/av");

  tracer.RecordSessionDurationMs(25.0);
  EXPECT_EQ(tracer.last_duration_attributes().session_type,
            "SESSION_TYPE_AUTHORIZED_VIEW");
  EXPECT_EQ(tracer.last_duration_attributes().session_name,
            "projects/p/instances/i/tables/t/authorizedViews/av");

  tracer.RecordSessionUptimeMs(15.0);
  tracer.RecordTransportLatencyMs(0.5);
  EXPECT_EQ(tracer.open_count(), 1U);
  EXPECT_EQ(tracer.close_count(), 1U);
  EXPECT_EQ(tracer.uptime_sample_count(), 1U);
  EXPECT_EQ(tracer.vrpc_count(), 1U);
}

TEST(SessionTracerTest, ConcurrentRecordCallsProduceConsistentSnapshots) {
  SessionTracerConfig cfg;
  cfg.session_type = "SESSION_TYPE_TABLE";
  cfg.session_name = "t1";
  SessionTracer tracer(cfg);

  int constexpr kNumThreads = 4;
  int constexpr kItersPerThread = 200;
  std::atomic<bool> done{false};

  std::thread reader([&] {
    while (!done.load(std::memory_order_acquire)) {
      SessionTracerSnapshot const snap = tracer.snapshot();
      if (snap.open_count > 0) {
        std::string const expected =
            "tag-" +
            std::to_string(static_cast<int>(snap.last_open_latency_ms));
        EXPECT_EQ(snap.last_open_attributes.afe_location, expected);
      }
      if (snap.vrpc_count > 0) {
        std::string const expected =
            "tag-" +
            std::to_string(static_cast<int>(snap.last_transport_latency_ms));
        EXPECT_EQ(snap.last_transport_attributes.afe_location, expected);
      }
    }
  });

  std::vector<std::thread> writers;
  writers.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    writers.emplace_back([&, t] {
      for (int i = 0; i < kItersPerThread; ++i) {
        int const id = t * 10000 + i;
        std::string const tag = "tag-" + std::to_string(id);

        OpenLatencyAttributes open_attrs;
        open_attrs.afe_location = tag;
        tracer.RecordSessionOpenLatencyMs(static_cast<double>(id), open_attrs);

        DurationAttributes dur_attrs;
        dur_attrs.afe_location = tag;
        tracer.RecordSessionDurationMs(static_cast<double>(id), dur_attrs);

        UptimeAttributes up_attrs;
        up_attrs.afe_location = tag;
        tracer.RecordSessionUptimeMs(static_cast<double>(id), up_attrs);

        TransportLatencyAttributes tr_attrs;
        tr_attrs.afe_location = tag;
        tracer.RecordTransportLatencyMs(static_cast<double>(id), tr_attrs);
      }
    });
  }

  for (std::thread& w : writers) w.join();
  done.store(true, std::memory_order_release);
  reader.join();

  SessionTracerSnapshot const final_snap = tracer.snapshot();
  std::uint64_t const expected_total =
      static_cast<std::uint64_t>(kNumThreads) * kItersPerThread;
  EXPECT_EQ(final_snap.open_count, expected_total);
  EXPECT_EQ(final_snap.close_count, expected_total);
  EXPECT_EQ(final_snap.uptime_sample_count, expected_total);
  EXPECT_EQ(final_snap.vrpc_count, expected_total);
}

#if !defined(_WIN32) && !defined(__MACH__)
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

using ::google::cloud::testing_util::MakeAttributesMap;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::testing::A;
using ::testing::Eq;
using ::testing::Not;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

class TrackingHistogram : public MockHistogram<double> {
 public:
  TrackingHistogram(std::string label, std::shared_ptr<std::mutex> mu,
                    std::shared_ptr<std::vector<std::string>> events)
      : label_(std::move(label)),
        mu_(std::move(mu)),
        events_(std::move(events)) {}

  ~TrackingHistogram() override {
    std::lock_guard<std::mutex> lock(*mu_);
    events_->push_back(label_);
  }

 private:
  std::string label_;
  std::shared_ptr<std::mutex> mu_;
  std::shared_ptr<std::vector<std::string>> events_;
};

class TrackingMeterProvider : public MockMeterProvider {
 public:
  TrackingMeterProvider(std::string label, std::shared_ptr<std::mutex> mu,
                        std::shared_ptr<std::vector<std::string>> events)
      : label_(std::move(label)),
        mu_(std::move(mu)),
        events_(std::move(events)) {}

  ~TrackingMeterProvider() override {
    std::lock_guard<std::mutex> lock(*mu_);
    events_->push_back(label_);
  }

 private:
  std::string label_;
  std::shared_ptr<std::mutex> mu_;
  std::shared_ptr<std::vector<std::string>> events_;
};

void ExpectGetMeter(MockMeterProvider& provider,
                    opentelemetry::nostd::shared_ptr<MockMeter> meter) {
  EXPECT_CALL(provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([meter = std::move(meter)](
                    opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([meter = std::move(meter)](
                    opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("google-cloud-cpp-bigtable-sessions"));
        EXPECT_THAT(scope_version, Eq("1.0.0"));
        return meter;
      });
}

TEST(SessionTracerTest, EmitsOtelHistogramsWithShortNamesAndAttributes) {
  auto open_hist = std::make_unique<MockHistogram<double>>();
  auto dur_hist = std::make_unique<MockHistogram<double>>();
  auto up_hist = std::make_unique<MockHistogram<double>>();
  auto tr_hist = std::make_unique<MockHistogram<double>>();

  EXPECT_CALL(
      *open_hist,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 12.5);
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "proj-1"), Pair("instance", "inst-1"),
                Pair("app_profile", "app-1"),
                Pair("client_name", "cpp.Bigtable/2.36.0"),
                Pair("client_uid", "uid-123"),
                Pair("client_project", "client-proj"),
                Pair("region", "us-east1"), Pair("cloud_platform", "gcp"),
                Pair("host_id", "host-1"), Pair("host_name", "vm-1"),
                Pair("transport_type", "transport_type_session_direct_access"),
                Pair("status", "OK"),
                Pair("session_type", "SESSION_TYPE_AUTHORIZED_VIEW"),
                Pair("afe_location", "us-east1-b:sub1"),
                Pair("session_name", "override-av")));
      });

  EXPECT_CALL(
      *dur_hist,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 60000.0);
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "proj-1"), Pair("instance", "inst-1"),
                Pair("app_profile", "app-1"),
                Pair("client_name", "cpp.Bigtable/2.36.0"),
                Pair("client_uid", "uid-123"),
                Pair("client_project", "client-proj"),
                Pair("region", "us-east1"), Pair("cloud_platform", "gcp"),
                Pair("host_id", "host-1"), Pair("host_name", "vm-1"),
                Pair("transport_type", "transport_type_session_direct_access"),
                Pair("status", "OK"),
                Pair("session_type", "SESSION_TYPE_TABLE"),
                Pair("afe_location", "us-east1-b:sub1"),
                Pair("session_name",
                     "projects/proj-1/instances/inst-1/tables/t1"),
                Pair("closing_reason", "GOAWAY"), Pair("vrpcs", "all_ok"),
                Pair("ready", "true")));
      });

  EXPECT_CALL(
      *up_hist,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 30000.0);
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "proj-1"), Pair("instance", "inst-1"),
                Pair("app_profile", "app-1"),
                Pair("client_name", "cpp.Bigtable/2.36.0"),
                Pair("client_uid", "uid-123"),
                Pair("client_project", "client-proj"),
                Pair("region", "us-east1"), Pair("cloud_platform", "gcp"),
                Pair("host_id", "host-1"), Pair("host_name", "vm-1"),
                Pair("transport_type", "transport_type_session_cloud_path"),
                Pair("session_type", "SESSION_TYPE_TABLE"),
                Pair("ready", "true"), Pair("afe_location", "us-east1-c:sub2"),
                Pair("session_name",
                     "projects/proj-1/instances/inst-1/tables/t1")));
      });

  EXPECT_CALL(
      *tr_hist,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 0.75);
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "proj-1"), Pair("instance", "inst-1"),
                Pair("app_profile", "app-1"),
                Pair("client_name", "cpp.Bigtable/2.36.0"),
                Pair("client_uid", "uid-123"),
                Pair("client_project", "client-proj"),
                Pair("region", "us-east1"), Pair("cloud_platform", "gcp"),
                Pair("host_id", "host-1"), Pair("host_name", "vm-1"),
                Pair("transport_type", "transport_type_session_direct_access"),
                Pair("session_type", "SESSION_TYPE_TABLE"),
                Pair("afe_location", "us-east1-b:sub1"),
                Pair("session_name",
                     "projects/proj-1/instances/inst-1/tables/t1"),
                Pair("method", "Bigtable.MutateRow")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([hist = std::move(open_hist)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view description,
                    opentelemetry::nostd::string_view unit) mutable {
        EXPECT_THAT(name, Eq("session/open_latencies"));
        EXPECT_THAT(description, Not(Eq("")));
        EXPECT_THAT(unit, Eq("ms"));
        return std::move(hist);
      })
      .WillOnce([hist = std::move(dur_hist)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view description,
                    opentelemetry::nostd::string_view unit) mutable {
        EXPECT_THAT(name, Eq("session/durations"));
        EXPECT_THAT(description, Not(Eq("")));
        EXPECT_THAT(unit, Eq("ms"));
        return std::move(hist);
      })
      .WillOnce([hist = std::move(up_hist)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view description,
                    opentelemetry::nostd::string_view unit) mutable {
        EXPECT_THAT(name, Eq("session/uptime"));
        EXPECT_THAT(description, Not(Eq("")));
        EXPECT_THAT(unit, Eq("ms"));
        return std::move(hist);
      })
      .WillOnce([hist = std::move(tr_hist)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view description,
                    opentelemetry::nostd::string_view unit) mutable {
        EXPECT_THAT(name, Eq("transport_latencies"));
        EXPECT_THAT(description, Not(Eq("")));
        EXPECT_THAT(unit, Eq("ms"));
        return std::move(hist);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  ExpectGetMeter(*mock_provider, mock_meter);

  SessionTracerConfig cfg;
  cfg.meter_provider = MakeMeterProviderHolder(mock_provider);
  cfg.project_id = "proj-1";
  cfg.instance_id = "inst-1";
  cfg.app_profile_id = "app-1";
  cfg.client_name = "cpp.Bigtable/2.36.0";
  cfg.client_uid = "uid-123";
  cfg.client_project = "client-proj";
  cfg.region = "us-east1";
  cfg.cloud_platform = "gcp";
  cfg.host_id = "host-1";
  cfg.host_name = "vm-1";
  cfg.session_type = "SESSION_TYPE_TABLE";
  cfg.session_name = "projects/proj-1/instances/inst-1/tables/t1";

  SessionTracer tracer(std::move(cfg));

  OpenLatencyAttributes open_attrs;
  open_attrs.transport_type = "transport_type_session_direct_access";
  open_attrs.status = "OK";
  open_attrs.session_type = "SESSION_TYPE_AUTHORIZED_VIEW";
  open_attrs.afe_location = "us-east1-b:sub1";
  open_attrs.session_name = "override-av";
  tracer.RecordSessionOpenLatencyMs(12.5, open_attrs);

  DurationAttributes dur_attrs;
  dur_attrs.transport_type = "transport_type_session_direct_access";
  dur_attrs.status = "OK";
  dur_attrs.afe_location = "us-east1-b:sub1";
  dur_attrs.closing_reason = "GOAWAY";
  dur_attrs.vrpcs = "all_ok";
  dur_attrs.ready = "true";
  tracer.RecordSessionDurationMs(60000.0, dur_attrs);

  UptimeAttributes up_attrs;
  up_attrs.transport_type = "transport_type_session_cloud_path";
  up_attrs.ready = "true";
  up_attrs.afe_location = "us-east1-c:sub2";
  tracer.RecordSessionUptimeMs(30000.0, up_attrs);

  TransportLatencyAttributes tr_attrs;
  tr_attrs.transport_type = "transport_type_session_direct_access";
  tr_attrs.afe_location = "us-east1-b:sub1";
  tr_attrs.method = "Bigtable.MutateRow";
  tracer.RecordTransportLatencyMs(0.75, tr_attrs);
}

TEST(SessionTracerTest,
     EmitsOtelHistogramsWithFullPrefixWhenShortNamesDisabled) {
  auto open_hist = std::make_unique<MockHistogram<double>>();
  auto dur_hist = std::make_unique<MockHistogram<double>>();
  auto up_hist = std::make_unique<MockHistogram<double>>();
  auto tr_hist = std::make_unique<MockHistogram<double>>();

  EXPECT_CALL(
      *open_hist,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 4.0);
        // Empty `client_project` and `host_name` are omitted.
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "proj-2"), Pair("instance", "inst-2"),
                Pair("app_profile", "default"),
                Pair("client_name",
                     "cpp.Bigtable/" + bigtable::version_string()),
                Pair("client_uid", ""), Pair("region", ""),
                Pair("cloud_platform", ""), Pair("host_id", ""),
                Pair("transport_type", ""), Pair("status", "OK"),
                Pair("session_type", "SESSION_TYPE_TABLE"),
                Pair("afe_location", ""), Pair("session_name", "default")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([hist = std::move(open_hist)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view unit) mutable {
        EXPECT_THAT(name, Eq("bigtable.googleapis.com/internal/client/session/"
                             "open_latencies"));
        EXPECT_THAT(unit, Eq("ms"));
        return std::move(hist);
      })
      .WillOnce([hist = std::move(dur_hist)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view unit) mutable {
        EXPECT_THAT(
            name,
            Eq("bigtable.googleapis.com/internal/client/session/durations"));
        EXPECT_THAT(unit, Eq("ms"));
        return std::move(hist);
      })
      .WillOnce([hist = std::move(up_hist)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view unit) mutable {
        EXPECT_THAT(
            name, Eq("bigtable.googleapis.com/internal/client/session/uptime"));
        EXPECT_THAT(unit, Eq("ms"));
        return std::move(hist);
      })
      .WillOnce([hist = std::move(tr_hist)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view unit) mutable {
        EXPECT_THAT(
            name,
            Eq("bigtable.googleapis.com/internal/client/transport_latencies"));
        EXPECT_THAT(unit, Eq("ms"));
        return std::move(hist);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  ExpectGetMeter(*mock_provider, mock_meter);

  SessionTracerConfig cfg;
  cfg.meter_provider = MakeMeterProviderHolder(mock_provider);
  cfg.project_id = "proj-2";
  cfg.instance_id = "inst-2";
  cfg.use_short_instrument_names = false;

  SessionTracer tracer(std::move(cfg));
  tracer.RecordSessionOpenLatencyMs(4.0);
}

TEST(SessionTracerTest,
     ReconfigureDestroysHistogramsBeforeOldProviderAndNullDisablesEmission) {
  auto mu = std::make_shared<std::mutex>();
  auto events = std::make_shared<std::vector<std::string>>();

  auto make_provider = [&](std::string const& tag, int expected_open_records) {
    auto open_hist =
        std::make_unique<TrackingHistogram>(tag + ":hist", mu, events);
    auto dur_hist =
        std::make_unique<TrackingHistogram>(tag + ":hist", mu, events);
    auto up_hist =
        std::make_unique<TrackingHistogram>(tag + ":hist", mu, events);
    auto tr_hist =
        std::make_unique<TrackingHistogram>(tag + ":hist", mu, events);

    EXPECT_CALL(
        *open_hist,
        Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
               A<opentelemetry::context::Context const&>()))
        .Times(expected_open_records);

    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter, CreateDoubleHistogram)
        .WillOnce([h = std::move(open_hist)](
                      opentelemetry::nostd::string_view,
                      opentelemetry::nostd::string_view,
                      opentelemetry::nostd::string_view) mutable {
          return std::move(h);
        })
        .WillOnce([h = std::move(dur_hist)](
                      opentelemetry::nostd::string_view,
                      opentelemetry::nostd::string_view,
                      opentelemetry::nostd::string_view) mutable {
          return std::move(h);
        })
        .WillOnce([h = std::move(up_hist)](
                      opentelemetry::nostd::string_view,
                      opentelemetry::nostd::string_view,
                      opentelemetry::nostd::string_view) mutable {
          return std::move(h);
        })
        .WillOnce([h = std::move(tr_hist)](
                      opentelemetry::nostd::string_view,
                      opentelemetry::nostd::string_view,
                      opentelemetry::nostd::string_view) mutable {
          return std::move(h);
        });

    auto raw_provider =
        std::make_shared<TrackingMeterProvider>(tag + ":provider", mu, events);
    ExpectGetMeter(*raw_provider, std::move(meter));
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
        provider(std::move(raw_provider));
    return MakeMeterProviderHolder(std::move(provider));
  };

  {
    SessionTracerConfig cfg1;
    cfg1.meter_provider = make_provider("p1", /*expected_open_records=*/1);
    SessionTracer tracer(std::move(cfg1));
    tracer.RecordSessionOpenLatencyMs(10.0);

    // Reconfiguring to p2 destroys p1's histograms before p1's provider.
    SessionTracerConfig cfg2;
    cfg2.meter_provider = make_provider("p2", /*expected_open_records=*/1);
    tracer.Configure(std::move(cfg2));

    {
      std::lock_guard<std::mutex> lock(*mu);
      ASSERT_EQ(events->size(), 5U);
      EXPECT_EQ((*events)[0], "p1:hist");
      EXPECT_EQ((*events)[1], "p1:hist");
      EXPECT_EQ((*events)[2], "p1:hist");
      EXPECT_EQ((*events)[3], "p1:hist");
      EXPECT_EQ((*events)[4], "p1:provider");
    }

    tracer.RecordSessionOpenLatencyMs(20.0);

    // Clearing provider via MakeMeterProviderHolder(nullptr) destroys p2's
    // histograms before p2's provider and disables subsequent OTel emission.
    SessionTracerConfig cfg3;
    cfg3.meter_provider = MakeMeterProviderHolder(nullptr);
    EXPECT_EQ(cfg3.meter_provider, nullptr);
    tracer.Configure(std::move(cfg3));

    {
      std::lock_guard<std::mutex> lock(*mu);
      ASSERT_EQ(events->size(), 10U);
      EXPECT_EQ((*events)[5], "p2:hist");
      EXPECT_EQ((*events)[6], "p2:hist");
      EXPECT_EQ((*events)[7], "p2:hist");
      EXPECT_EQ((*events)[8], "p2:hist");
      EXPECT_EQ((*events)[9], "p2:provider");
    }

    // Must not call p2's histogram after clearing.
    tracer.RecordSessionOpenLatencyMs(30.0);
    EXPECT_EQ(tracer.open_count(), 3U);
  }
}

TEST(SessionTracerTest, ConcurrentRecordWithMockOtelProvider) {
  auto open_hist = std::make_unique<MockHistogram<double>>();
  auto dur_hist = std::make_unique<MockHistogram<double>>();
  auto up_hist = std::make_unique<MockHistogram<double>>();
  auto tr_hist = std::make_unique<MockHistogram<double>>();

  int constexpr kNumThreads = 4;
  int constexpr kItersPerThread = 100;
  std::atomic<int> recorded_count{0};

  EXPECT_CALL(
      *tr_hist,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .Times(kNumThreads * kItersPerThread)
      .WillRepeatedly(
          [&recorded_count](double,
                            opentelemetry::common::KeyValueIterable const&,
                            opentelemetry::context::Context const&) {
            recorded_count.fetch_add(1, std::memory_order_relaxed);
          });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([h = std::move(open_hist)](
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        return std::move(h);
      })
      .WillOnce(
          [h = std::move(dur_hist)](opentelemetry::nostd::string_view,
                                    opentelemetry::nostd::string_view,
                                    opentelemetry::nostd::string_view) mutable {
            return std::move(h);
          })
      .WillOnce(
          [h = std::move(up_hist)](opentelemetry::nostd::string_view,
                                   opentelemetry::nostd::string_view,
                                   opentelemetry::nostd::string_view) mutable {
            return std::move(h);
          })
      .WillOnce(
          [h = std::move(tr_hist)](opentelemetry::nostd::string_view,
                                   opentelemetry::nostd::string_view,
                                   opentelemetry::nostd::string_view) mutable {
            return std::move(h);
          });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  ExpectGetMeter(*mock_provider, mock_meter);

  SessionTracerConfig cfg;
  cfg.meter_provider = MakeMeterProviderHolder(mock_provider);
  SessionTracer tracer(std::move(cfg));

  std::vector<std::thread> threads;
  threads.reserve(kNumThreads);
  for (int t = 0; t < kNumThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < kItersPerThread; ++i) {
        TransportLatencyAttributes attrs;
        attrs.afe_location = "zone-" + std::to_string(t);
        tracer.RecordTransportLatencyMs(static_cast<double>(i), attrs);
      }
    });
  }
  for (std::thread& th : threads) th.join();

  EXPECT_EQ(recorded_count.load(std::memory_order_relaxed),
            kNumThreads * kItersPerThread);
  EXPECT_EQ(tracer.vrpc_count(),
            static_cast<std::uint64_t>(kNumThreads) * kItersPerThread);
}

#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#endif  // !defined(_WIN32) && !defined(__MACH__)

}  // namespace
}  // namespace telemetry
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

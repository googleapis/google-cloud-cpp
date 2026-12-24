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

#include "google/cloud/opentelemetry/internal/metrics_meter_provider.h"
#include "google/cloud/monitoring/v3/mocks/mock_metric_connection.h"
#include "google/cloud/internal/algorithm.h"
#include <gmock/gmock.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/sdk/metrics/meter_provider.h>
#include <opentelemetry/semconv/incubating/cloud_attributes.h>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace otel_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::testing::_;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Pair;
using ::testing::Return;
using ::testing::UnorderedElementsAre;

namespace sc = ::opentelemetry::semconv;

TEST(MetricsMeterProviderTest, GetStringAttribute) {
  opentelemetry::sdk::resource::Resource const resource =
      opentelemetry::sdk::resource::Resource::Create(
          {{"str.key", "str-val"}, {"int.key", std::int64_t{42}}});

  EXPECT_THAT(GetStringAttribute(resource, "str.key"), Eq("str-val"));
  EXPECT_THAT(GetStringAttribute(resource, "str.key", "fallback"),
              Eq("str-val"));
  EXPECT_THAT(GetStringAttribute(resource, "missing.key"), IsEmpty());
  EXPECT_THAT(GetStringAttribute(resource, "missing.key", "fallback"),
              Eq("fallback"));
  EXPECT_THAT(GetStringAttribute(resource, "int.key", "fallback"),
              Eq("fallback"));
}

TEST(MetricsMeterProviderTest, ExtractCloudRegion) {
  {
    opentelemetry::sdk::resource::Resource const resource =
        opentelemetry::sdk::resource::Resource::Create(
            {{sc::cloud::kCloudRegion, "us-central1"},
             {sc::cloud::kCloudAvailabilityZone, "us-east1-b"}});
    EXPECT_THAT(ExtractCloudRegion(resource), Eq("us-central1"));
  }
  {
    opentelemetry::sdk::resource::Resource const resource =
        opentelemetry::sdk::resource::Resource::Create(
            {{sc::cloud::kCloudAvailabilityZone, "us-central1-a"}});
    EXPECT_THAT(ExtractCloudRegion(resource), Eq("us-central1"));
  }
  {
    opentelemetry::sdk::resource::Resource const resource =
        opentelemetry::sdk::resource::Resource::Create(
            {{sc::cloud::kCloudAvailabilityZone, "northamerica-northeast1-c"}});
    EXPECT_THAT(ExtractCloudRegion(resource), Eq("northamerica-northeast1"));
  }
  {
    opentelemetry::sdk::resource::Resource const resource =
        opentelemetry::sdk::resource::Resource::Create(
            {{sc::cloud::kCloudAvailabilityZone, "us-central1"}});
    EXPECT_THAT(ExtractCloudRegion(resource), Eq("us-central1"));
  }
  {
    opentelemetry::sdk::resource::Resource const resource =
        opentelemetry::sdk::resource::Resource::GetEmpty();
    EXPECT_THAT(ExtractCloudRegion(resource), Eq("global"));
  }
}

TEST(MetricsMeterProviderTest, StaticResourceModeAndHistogramViews) {
  auto mock_conn =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  EXPECT_CALL(*mock_conn, options()).WillRepeatedly(Return(Options{}));
  std::mutex mu;
  std::vector<google::monitoring::v3::CreateTimeSeriesRequest> requests;
  EXPECT_CALL(*mock_conn, CreateServiceTimeSeries)
      .WillRepeatedly(
          [&](google::monitoring::v3::CreateTimeSeriesRequest const& req) {
            std::lock_guard<std::mutex> lk(mu);
            requests.push_back(req);
            return Status{};
          });

  google::api::MonitoredResource mr;
  mr.set_type("spanner_instance_client");
  (*mr.mutable_labels())["project_id"] = "test-project";
  (*mr.mutable_labels())["instance_id"] = "test-instance";
  (*mr.mutable_labels())["location"] = "us-central1";

  MetricsMeterProviderConfig config;
  config.export_interval = std::chrono::seconds(60);
  config.metric_name_prefix = "spanner.googleapis.com/internal/client/";
  config.project = Project("test-project");
  config.monitored_resource = mr;
  config.histogram_views.push_back(HistogramViewSpec{
      MeterScope{"", "v1", ""},
      "operation_latencies",
      "Total operation latency",
      "ms",
      {0.0, 10.0, 50.0, 100.0},
  });

  std::shared_ptr<opentelemetry::metrics::MeterProvider> provider =
      MakeMetricsMeterProvider(std::move(config), mock_conn, Options{});

  // Record from two distinct per-RPC meter scopes to verify empty-name
  // MeterScope{"", "v1", ""} applies the explicit boundaries to all meters.
  auto h1 = provider->GetMeter("Spanner.ExecuteSql", "v1")
                ->CreateDoubleHistogram("operation_latencies",
                                        "Total operation latency", "ms");
  auto h2 = provider->GetMeter("Spanner.Commit", "v1")
                ->CreateDoubleHistogram("operation_latencies",
                                        "Total operation latency", "ms");
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  h1->Record(15.0,
             std::unordered_map<std::string, std::string>{
                 {"method", "Spanner.ExecuteSql"}, {"status", "OK"}},
             ctx);
  h2->Record(75.0,
             std::unordered_map<std::string, std::string>{
                 {"method", "Spanner.Commit"}, {"status", "OK"}},
             ctx);

  // ForceFlush() synchronously collects and exports before calling
  // MonitoringExporter::ForceFlush() (which returns false), so ignore the
  // return value and shut down the provider before inspecting requests.
  static_cast<opentelemetry::sdk::metrics::MeterProvider*>(provider.get())
      ->ForceFlush();
  provider.reset();

  std::lock_guard<std::mutex> lk(mu);
  ASSERT_FALSE(requests.empty());

  for (auto const& req : requests) {
    EXPECT_THAT(req.name(), Eq("projects/test-project"));
  }
  auto const& last_req = requests.back();
  ASSERT_EQ(last_req.time_series_size(), 2);
  for (auto const& ts : last_req.time_series()) {
    EXPECT_THAT(ts.metric().type(), Eq("spanner.googleapis.com/internal/client/"
                                       "operation_latencies"));
    EXPECT_THAT(ts.resource().type(), Eq("spanner_instance_client"));
    EXPECT_THAT(ts.resource().labels(),
                UnorderedElementsAre(Pair("project_id", "test-project"),
                                     Pair("instance_id", "test-instance"),
                                     Pair("location", "us-central1")));
    EXPECT_THAT(ts.metric().labels(), Not(Contains(Pair("service_name", _))));
    ASSERT_EQ(ts.points_size(), 1);
    auto const& dist = ts.points(0).value().distribution_value();
    EXPECT_THAT(dist.bucket_options().explicit_buckets().bounds(),
                ElementsAre(0.0, 10.0, 50.0, 100.0));
  }
}

TEST(MetricsMeterProviderTest, DynamicResourceModeStripsFilteredKeys) {
  auto mock_conn =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  EXPECT_CALL(*mock_conn, options()).WillRepeatedly(Return(Options{}));
  std::mutex mu;
  std::vector<google::monitoring::v3::CreateTimeSeriesRequest> requests;
  EXPECT_CALL(*mock_conn, CreateServiceTimeSeries)
      .WillRepeatedly(
          [&](google::monitoring::v3::CreateTimeSeriesRequest const& req) {
            std::lock_guard<std::mutex> lk(mu);
            requests.push_back(req);
            return Status{};
          });

  MetricsMeterProviderConfig config;
  config.export_interval = std::chrono::seconds(60);
  config.metric_name_prefix = "bigtable.googleapis.com/internal/client/";
  config.dynamic_resource_fn =
      [](opentelemetry::sdk::metrics::PointDataAttributes const& pda) {
        auto const& attrs = pda.attributes.GetAttributes();
        std::string project =
            opentelemetry::nostd::get<std::string>(attrs.at("project_id"));
        google::api::MonitoredResource mr;
        mr.set_type("bigtable_client_raw");
        (*mr.mutable_labels())["project_id"] = project;
        return std::make_pair(project, mr);
      };
  config.resource_filter_fn =
      [](std::string const& key,
         opentelemetry::sdk::metrics::PointAttributes const&) {
        static std::set<std::string> const kExcluded{"project_id"};
        return internal::Contains(kExcluded, key);
      };

  std::shared_ptr<opentelemetry::metrics::MeterProvider> provider =
      MakeMetricsMeterProvider(std::move(config), mock_conn, Options{});

  auto counter =
      provider->GetMeter("ReadRow", "v1")->CreateUInt64Counter("retry_count");
  counter->Add(2,
               std::unordered_map<std::string, std::string>{
                   {"project_id", "dyn-project"}, {"method", "ReadRow"}},
               opentelemetry::context::RuntimeContext::GetCurrent());

  // ForceFlush() synchronously collects and exports before returning false
  // from MonitoringExporter::ForceFlush().
  static_cast<opentelemetry::sdk::metrics::MeterProvider*>(provider.get())
      ->ForceFlush();
  provider.reset();

  std::lock_guard<std::mutex> lk(mu);
  ASSERT_FALSE(requests.empty());
  auto const& last_req = requests.back();
  EXPECT_THAT(last_req.name(), Eq("projects/dyn-project"));
  ASSERT_EQ(last_req.time_series_size(), 1);
  auto const& ts = last_req.time_series(0);
  EXPECT_THAT(ts.metric().type(),
              Eq("bigtable.googleapis.com/internal/client/retry_count"));
  EXPECT_THAT(ts.resource().type(), Eq("bigtable_client_raw"));
  EXPECT_THAT(ts.resource().labels(),
              UnorderedElementsAre(Pair("project_id", "dyn-project")));
  EXPECT_THAT(ts.metric().labels(),
              AllOf(UnorderedElementsAre(Pair("method", "ReadRow")),
                    Not(Contains(Pair("project_id", _)))));
}

TEST(MetricsMeterProviderTest, DefaultAndInvalidExportInterval) {
  MetricsMeterProviderConfig default_config;
  EXPECT_THAT(default_config.export_interval, Eq(std::chrono::seconds(60)));

  auto mock_conn =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  EXPECT_CALL(*mock_conn, options()).WillRepeatedly(Return(Options{}));
  std::mutex mu;
  std::vector<google::monitoring::v3::CreateTimeSeriesRequest> requests;
  EXPECT_CALL(*mock_conn, CreateServiceTimeSeries)
      .WillRepeatedly(
          [&](google::monitoring::v3::CreateTimeSeriesRequest const& req) {
            std::lock_guard<std::mutex> lk(mu);
            requests.push_back(req);
            return Status{};
          });

  MetricsMeterProviderConfig config;
  config.export_interval = std::chrono::milliseconds(0);
  config.metric_name_prefix = "spanner.googleapis.com/internal/client/";
  config.project = Project("test-project");

  std::shared_ptr<opentelemetry::metrics::MeterProvider> provider =
      MakeMetricsMeterProvider(std::move(config), mock_conn, Options{});
  auto counter = provider->GetMeter("Commit", "v1")
                     ->CreateUInt64Counter("operation_count");
  counter->Add(1,
               std::unordered_map<std::string, std::string>{{"status", "OK"}},
               opentelemetry::context::RuntimeContext::GetCurrent());

  static_cast<opentelemetry::sdk::metrics::MeterProvider*>(provider.get())
      ->ForceFlush();
  provider.reset();

  std::lock_guard<std::mutex> lk(mu);
  ASSERT_FALSE(requests.empty());
  EXPECT_THAT(requests.back().name(), Eq("projects/test-project"));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace otel_internal
}  // namespace cloud
}  // namespace google

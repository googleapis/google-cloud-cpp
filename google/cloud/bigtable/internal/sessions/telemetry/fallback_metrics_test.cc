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

#include "google/cloud/bigtable/internal/sessions/telemetry/fallback_metrics.h"
#include "google/cloud/bigtable/version.h"
#if !defined(_WIN32) && !defined(__MACH__)
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/opentelemetry_attributes.h"
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/nostd/unique_ptr.h>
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

TEST(FallbackMetricsTest, ReasonStringsAndPoolNames) {
  EXPECT_EQ(kSessionDirectPathPoolName, "session_directpath");
  EXPECT_EQ(kSessionCloudPathPoolName, "session_cloudpath");
  EXPECT_EQ(ChannelFallbackReasonToString(ChannelFallbackReason::kErrorRate),
            "ERROR_RATE");
  EXPECT_EQ(
      ChannelFallbackReasonToString(ChannelFallbackReason::kFallbackDisable),
      "FALLBACK_DISABLE");
}

TEST(FallbackMetricsTest, DefaultConfigAndNoOpListeners) {
  ChannelFallbackMetricConfig cfg;
  EXPECT_EQ(cfg.meter_provider, nullptr);
  EXPECT_EQ(cfg.app_profile_id, "default");
  EXPECT_EQ(cfg.client_name, "cpp.Bigtable/" + bigtable::version_string());
  EXPECT_TRUE(cfg.use_short_instrument_names);

  std::shared_ptr<PoolFallbackListener> noop = MakeNoOpPoolFallbackListener();
  ASSERT_NE(noop, nullptr);
  noop->OnFallback(kSessionDirectPathPoolName, kSessionCloudPathPoolName,
                   ChannelFallbackReason::kErrorRate);

  std::shared_ptr<PoolFallbackListener> from_null =
      MakeChannelFallbackMetricListener(cfg);
  ASSERT_NE(from_null, nullptr);
  from_null->OnFallback(kSessionCloudPathPoolName, kSessionDirectPathPoolName,
                        ChannelFallbackReason::kFallbackDisable);
}

#if !defined(_WIN32) && !defined(__MACH__)
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

using ::google::cloud::testing_util::MakeAttributesMap;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::testing::A;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;

class TrackingCounter : public MockCounter<std::uint64_t> {
 public:
  TrackingCounter(std::string label, std::shared_ptr<std::mutex> mu,
                  std::shared_ptr<std::vector<std::string>> events)
      : label_(std::move(label)),
        mu_(std::move(mu)),
        events_(std::move(events)) {}

  ~TrackingCounter() override {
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

ChannelFallbackMetricConfig MakePopulatedConfig(
    opentelemetry::nostd::shared_ptr<MockMeterProvider> provider) {
  ChannelFallbackMetricConfig cfg;
  cfg.meter_provider = MakeMeterProviderHolder(std::move(provider));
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
  return cfg;
}

TEST(FallbackMetricsTest, EmitsShortNameCounterWithAllAttributes) {
  auto counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*counter, Add(A<std::uint64_t>(),
                            A<opentelemetry::common::KeyValueIterable const&>(),
                            A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_EQ(value, 1U);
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
                Pair("from", "session_directpath"),
                Pair("to", "session_cloudpath"), Pair("reason", "ERROR_RATE")));
      })
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_EQ(value, 1U);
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
                Pair("from", "session_cloudpath"),
                Pair("to", "session_directpath"),
                Pair("reason", "FALLBACK_DISABLE")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter)
      .WillOnce([&counter](opentelemetry::nostd::string_view name,
                           opentelemetry::nostd::string_view description,
                           opentelemetry::nostd::string_view unit) {
        EXPECT_THAT(name, Eq("channel_fallback_count"));
        EXPECT_THAT(description, Eq("Number of fallback occurrences."));
        EXPECT_THAT(unit, Eq("1"));
        return CounterPtr(counter.release());
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> provider =
      std::make_shared<MockMeterProvider>();
  ExpectGetMeter(*provider, meter);

  std::shared_ptr<PoolFallbackListener> listener =
      MakeChannelFallbackMetricListener(MakePopulatedConfig(provider));
  listener->OnFallback(kSessionDirectPathPoolName, kSessionCloudPathPoolName,
                       ChannelFallbackReason::kErrorRate);
  listener->OnFallback(kSessionCloudPathPoolName, kSessionDirectPathPoolName,
                       ChannelFallbackReason::kFallbackDisable);
}

TEST(FallbackMetricsTest, EmitsFullNameAndOmitsEmptyOptionalAttributes) {
  auto counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*counter, Add(A<std::uint64_t>(),
                            A<opentelemetry::common::KeyValueIterable const&>(),
                            A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_EQ(value, 1U);
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "proj-1"), Pair("instance", "inst-1"),
                Pair("app_profile", "default"),
                Pair("client_name", "cpp.Bigtable/test"),
                Pair("client_uid", "uid-1"), Pair("region", ""),
                Pair("cloud_platform", ""), Pair("host_id", ""),
                Pair("from", "primary"), Pair("to", "secondary"),
                Pair("reason", "ERROR_RATE")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter)
      .WillOnce([&counter](opentelemetry::nostd::string_view name,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view unit) {
        EXPECT_THAT(name, Eq("bigtable.googleapis.com/internal/client/"
                             "channel_fallback_count"));
        EXPECT_THAT(unit, Eq("1"));
        return CounterPtr(counter.release());
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> provider =
      std::make_shared<MockMeterProvider>();
  ExpectGetMeter(*provider, meter);

  ChannelFallbackMetricConfig cfg;
  cfg.meter_provider = MakeMeterProviderHolder(provider);
  cfg.project_id = "proj-1";
  cfg.instance_id = "inst-1";
  cfg.client_name = "cpp.Bigtable/test";
  cfg.client_uid = "uid-1";
  cfg.use_short_instrument_names = false;

  std::shared_ptr<PoolFallbackListener> listener =
      MakeChannelFallbackMetricListener(cfg);
  listener->OnFallback("primary", "secondary",
                       ChannelFallbackReason::kErrorRate);
}

TEST(FallbackMetricsTest, ReturnsNoOpWhenMeterOrCounterIsNull) {
  EXPECT_EQ(GetMeterProvider(nullptr), nullptr);

  opentelemetry::nostd::shared_ptr<MockMeterProvider> null_meter_provider =
      std::make_shared<MockMeterProvider>();
  ExpectGetMeter(*null_meter_provider, nullptr);
  ChannelFallbackMetricConfig cfg;
  cfg.meter_provider = MakeMeterProviderHolder(null_meter_provider);
  std::shared_ptr<PoolFallbackListener> l1 =
      MakeChannelFallbackMetricListener(cfg);
  ASSERT_NE(l1, nullptr);
  l1->OnFallback("a", "b", ChannelFallbackReason::kErrorRate);

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter)
      .WillOnce([](opentelemetry::nostd::string_view,
                   opentelemetry::nostd::string_view,
                   opentelemetry::nostd::string_view) { return CounterPtr(); });
  opentelemetry::nostd::shared_ptr<MockMeterProvider> null_counter_provider =
      std::make_shared<MockMeterProvider>();
  ExpectGetMeter(*null_counter_provider, meter);
  cfg.meter_provider = MakeMeterProviderHolder(null_counter_provider);
  std::shared_ptr<PoolFallbackListener> l2 =
      MakeChannelFallbackMetricListener(cfg);
  ASSERT_NE(l2, nullptr);
  l2->OnFallback("a", "b", ChannelFallbackReason::kFallbackDisable);
}

TEST(FallbackMetricsTest, DestroysCounterBeforeMeterProvider) {
  auto mu = std::make_shared<std::mutex>();
  auto events = std::make_shared<std::vector<std::string>>();
  auto counter = std::make_unique<TrackingCounter>("counter", mu, events);
  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter)
      .WillOnce([&counter](opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view) {
        return CounterPtr(counter.release());
      });

  std::shared_ptr<PoolFallbackListener> listener;
  {
    opentelemetry::nostd::shared_ptr<TrackingMeterProvider> provider =
        std::make_shared<TrackingMeterProvider>("provider", mu, events);
    ExpectGetMeter(*provider, meter);
    ChannelFallbackMetricConfig cfg;
    cfg.meter_provider = MakeMeterProviderHolder(provider);
    listener = MakeChannelFallbackMetricListener(cfg);
  }
  EXPECT_TRUE(events->empty());
  listener.reset();
  EXPECT_THAT(*events, ElementsAre("counter", "provider"));
}

TEST(FallbackMetricsTest, ConcurrentOnFallbackIsThreadSafe) {
  std::atomic<std::uint64_t> total{0};
  auto counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*counter, Add(A<std::uint64_t>(),
                            A<opentelemetry::common::KeyValueIterable const&>(),
                            A<opentelemetry::context::Context const&>()))
      .WillRepeatedly([&total](std::uint64_t value,
                               opentelemetry::common::KeyValueIterable const&,
                               opentelemetry::context::Context const&) {
        total.fetch_add(value, std::memory_order_relaxed);
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter)
      .WillOnce([&counter](opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view) {
        return CounterPtr(counter.release());
      });
  opentelemetry::nostd::shared_ptr<MockMeterProvider> provider =
      std::make_shared<MockMeterProvider>();
  ExpectGetMeter(*provider, meter);

  std::shared_ptr<PoolFallbackListener> listener =
      MakeChannelFallbackMetricListener(MakePopulatedConfig(provider));

  constexpr int kThreads = 4;
  constexpr int kIters = 50;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&listener, t] {
      for (int i = 0; i < kIters; ++i) {
        ChannelFallbackReason const reason =
            ((t + i) % 2 == 0) ? ChannelFallbackReason::kErrorRate
                               : ChannelFallbackReason::kFallbackDisable;
        listener->OnFallback(kSessionDirectPathPoolName,
                             kSessionCloudPathPoolName, reason);
      }
    });
  }
  for (std::thread& th : threads) th.join();
  EXPECT_EQ(total.load(std::memory_order_relaxed),
            static_cast<std::uint64_t>(kThreads * kIters));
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

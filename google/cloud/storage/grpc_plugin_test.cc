// Copyright 2022 Google LLC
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

#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/grpc/enable_metrics.h"
#include "google/cloud/storage/object_write_stream.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/background_threads.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>
#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
#include "google/cloud/storage/internal/grpc/metrics_exporter_impl.h"
#include "google/cloud/storage/object_metadata.h"
#include "google/cloud/async_operation.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include <opentelemetry/nostd/variant.h>
#include <opentelemetry/sdk/metrics/data/metric_data.h>
#include <opentelemetry/sdk/metrics/data/point_data.h>
#include <opentelemetry/sdk/metrics/export/metric_producer.h>
#include <opentelemetry/sdk/metrics/instruments.h>
#include <opentelemetry/sdk/metrics/meter_provider.h>
#include <opentelemetry/sdk/metrics/metric_reader.h>
#include <atomic>
#include <utility>
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::internal::ClientImplDetails;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::testing::ElementsAre;
using ::testing::NotNull;

Options TestOptions() {
  return Options{}
      .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
      .set<storage::RestEndpointOption>("http://localhost:1")
      .set<EndpointOption>("localhost:1");
}

TEST(GrpcPluginTest, DefaultCreatesGrpc) {
  // Explicitly disable logging, which may be enabled by our CI builds.
  auto logging =
      ScopedEnvironment("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  auto config =
      ScopedEnvironment("GOOGLE_CLOUD_CPP_STORAGE_GRPC_CONFIG", std::nullopt);
  auto client = MakeGrpcClient(TestOptions());
  auto impl = ClientImplDetails::GetConnection(client);
  ASSERT_THAT(impl, NotNull());
  EXPECT_THAT(impl->InspectStackStructure(),
              ElementsAre("GrpcStub", "StorageConnectionImpl"));
}

TEST(GrpcPluginTest, UnsetConfigCreatesMetadata) {
  // Explicitly disable logging, which may be enabled by our CI builds.
  auto logging =
      ScopedEnvironment("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  auto config =
      ScopedEnvironment("GOOGLE_CLOUD_CPP_STORAGE_GRPC_CONFIG", std::nullopt);
  auto client = MakeGrpcClient(TestOptions());
  auto impl = ClientImplDetails::GetConnection(client);
  ASSERT_THAT(impl, NotNull());
  EXPECT_THAT(impl->InspectStackStructure(),
              ElementsAre("GrpcStub", "StorageConnectionImpl"));
}

TEST(GrpcPluginTest, GrpcMetricsExcludedLabelsOption) {
  auto const expected =
      std::set<std::string>{"service_name", "service_version", "custom_label"};
  auto opts =
      google::cloud::Options{}
          .set<storage_experimental::GrpcMetricsExcludedLabelsOption>(expected);

  EXPECT_EQ(expected,
            opts.get<storage_experimental::GrpcMetricsExcludedLabelsOption>());
}

TEST(GrpcPluginTest, GrpcMetricsExcludedLabelsOptionEmpty) {
  auto const expected = std::set<std::string>{};
  auto opts =
      google::cloud::Options{}
          .set<storage_experimental::GrpcMetricsExcludedLabelsOption>(expected);

  EXPECT_TRUE(opts.get<storage_experimental::GrpcMetricsExcludedLabelsOption>()
                  .empty());
}

TEST(GrpcPluginTest, GrpcMetricsExcludedLabelsOptionSingle) {
  auto const expected = std::set<std::string>{"service_name"};
  auto opts =
      google::cloud::Options{}
          .set<storage_experimental::GrpcMetricsExcludedLabelsOption>(expected);

  EXPECT_EQ(
      1,
      opts.get<storage_experimental::GrpcMetricsExcludedLabelsOption>().size());
  EXPECT_EQ(expected,
            opts.get<storage_experimental::GrpcMetricsExcludedLabelsOption>());
}

TEST(GrpcPluginTest, GrpcBackgroundThreadsFactoryOptionWithTracing) {
  struct Fake : google::cloud::BackgroundThreads {
    google::cloud::CompletionQueue cq() const override { return {}; }
  };
  bool invoked = false;
  auto factory = [&invoked] {
    invoked = true;
    return std::make_unique<Fake>();
  };
  auto logging = ScopedEnvironment("CLOUD_STORAGE_ENABLE_TRACING", "1");
  auto client = MakeGrpcClient(
      TestOptions()
          .set<GrpcBackgroundThreadsFactoryOption>(factory)
          .set<storage_experimental::OTelSpanEnrichmentOption>(true));
  EXPECT_TRUE(invoked);
}

/// @test Verify `MakeGrpcClient()` accepts `GrpcCredentialOption` without
/// `UnifiedCredentialsOption`, including stub and IAM channel creation.
TEST(GrpcPluginTest, MakeGrpcClientWithGrpcCredentialOption) {
  ScopedEnvironment logging("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  ScopedEnvironment otel("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING",
                         std::nullopt);
  ScopedEnvironment config("GOOGLE_CLOUD_CPP_STORAGE_GRPC_CONFIG",
                           std::nullopt);
  ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT", std::nullopt);
  ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);
  Client client = MakeGrpcClient(
      Options{}
          .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
          .set<EndpointOption>("localhost:1")
          .set<GrpcNumChannelsOption>(1)
          .set<GrpcBackgroundThreadPoolSizeOption>(1)
          .set<storage_experimental::EnableGrpcMetricsOption>(false));
  std::shared_ptr<internal::StorageConnection> const impl =
      ClientImplDetails::GetConnection(client);
  ASSERT_THAT(impl, NotNull());
  EXPECT_THAT(impl->InspectStackStructure(),
              ElementsAre("GrpcStub", "StorageConnectionImpl"));
  Options const options = impl->options();
  EXPECT_FALSE(options.has<UnifiedCredentialsOption>());
  EXPECT_TRUE(options.has<GrpcCredentialOption>());
}

struct GrpcMetricsTestEnv {
  ScopedEnvironment logging{"CLOUD_STORAGE_ENABLE_TRACING", std::nullopt};
  ScopedEnvironment otel_tracing{"GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING",
                                 std::nullopt};
  ScopedEnvironment otel_metrics{"GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS",
                                 std::nullopt};
  ScopedEnvironment otel_debug_metrics{
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS", std::nullopt};
  ScopedEnvironment config{"GOOGLE_CLOUD_CPP_STORAGE_GRPC_CONFIG",
                           std::nullopt};
  ScopedEnvironment emulator{"CLOUD_STORAGE_EMULATOR_ENDPOINT", std::nullopt};
  ScopedEnvironment testbench{
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt};
};

TEST(GrpcPluginTest, OTelStandardMetricsWiringAndOrdering) {
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::Return;

  GrpcMetricsTestEnv const env;

  auto base = [] {
    return Options{}
        .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
        .set<EndpointOption>("localhost:1")
        .set<GrpcNumChannelsOption>(1)
        .set<GrpcBackgroundThreadPoolSizeOption>(1)
        .set<storage_experimental::EnableGrpcMetricsOption>(false)
        .set<storage_experimental::EnableOTelDebugMetricsOption>(false);
  };

  auto provider = std::make_shared<MockMeterProvider>();
  // 2 meters for operation/payload + 2 meters for attempt/timing.
  EXPECT_CALL(*provider, GetMeter)
      .Times(4)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  Client enabled = MakeGrpcClient(
      base()
          .set<OpenTelemetryTracingOption>(true)
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(provider)));
  std::shared_ptr<internal::StorageConnection> const enabled_impl =
      ClientImplDetails::GetConnection(enabled);
  ASSERT_THAT(enabled_impl, NotNull());
  EXPECT_THAT(enabled_impl->InspectStackStructure(),
              ElementsAre("GrpcStub", "StorageConnectionImpl",
                          "MetricsConnection", "TracingConnection"));
  EXPECT_TRUE(enabled_impl->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(enabled_impl->options().has<OTelMeterProviderOption>());

  Client null_provider = MakeGrpcClient(
      base()
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>{}));
  std::shared_ptr<internal::StorageConnection> const null_impl =
      ClientImplDetails::GetConnection(null_provider);
  ASSERT_THAT(null_impl, NotNull());
  EXPECT_THAT(null_impl->InspectStackStructure(),
              ElementsAre("GrpcStub", "StorageConnectionImpl"));
  EXPECT_FALSE(null_impl->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(null_impl->options().has<OTelMeterProviderOption>());

  auto unused_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*unused_provider, GetMeter).Times(0);
  Client disabled = MakeGrpcClient(
      base()
          .set<storage_experimental::EnableOTelMetricsOption>(false)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(unused_provider)));
  std::shared_ptr<internal::StorageConnection> const disabled_impl =
      ClientImplDetails::GetConnection(disabled);
  ASSERT_THAT(disabled_impl, NotNull());
  EXPECT_THAT(disabled_impl->InspectStackStructure(),
              ElementsAre("GrpcStub", "StorageConnectionImpl"));
  EXPECT_FALSE(disabled_impl->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(disabled_impl->options().has<OTelMeterProviderOption>());
}

#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
class InMemoryMetricReader : public opentelemetry::sdk::metrics::MetricReader {
 public:
  opentelemetry::sdk::metrics::AggregationTemporality GetAggregationTemporality(
      opentelemetry::sdk::metrics::InstrumentType) const noexcept override {
    return opentelemetry::sdk::metrics::AggregationTemporality::kCumulative;
  }

 private:
  bool OnForceFlush(std::chrono::microseconds) noexcept override {
    return true;
  }
  bool OnShutDown(std::chrono::microseconds) noexcept override { return true; }
};

struct StallDurationSummary {
  std::uint64_t count = 0;
  double sum = 0.0;
};

StallDurationSummary CollectStallDuration(InMemoryMetricReader& reader) {
  StallDurationSummary result;
  EXPECT_TRUE(
      reader.Collect([&](opentelemetry::sdk::metrics::ResourceMetrics& data) {
        for (opentelemetry::sdk::metrics::ScopeMetrics const& sm :
             data.scope_metric_data_) {
          for (opentelemetry::sdk::metrics::MetricData const& md :
               sm.metric_data_) {
            if (md.instrument_descriptor.name_ !=
                "gcp.storage.client.stall.duration") {
              continue;
            }
            for (opentelemetry::sdk::metrics::PointDataAttributes const& pda :
                 md.point_data_attr_) {
              auto const* hpd = opentelemetry::nostd::get_if<
                  opentelemetry::sdk::metrics::HistogramPointData>(
                  &pda.point_data);
              if (hpd == nullptr) continue;
              result.count += hpd->count_;
              if (double const* sum =
                      opentelemetry::nostd::get_if<double>(&hpd->sum_)) {
                result.sum += *sum;
              }
            }
          }
        }
        return true;
      }));
  return result;
}

struct FreshAuthorityMetricsEnv {
  GrpcMetricsTestEnv base;
  ScopedEnvironment universe{"GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt};
  ScopedEnvironment project{"GOOGLE_CLOUD_PROJECT", std::nullopt};
  ScopedEnvironment metric_endpoint{"GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                    "localhost:1"};
  ScopedEnvironment interconnect{
      "GOOGLE_CLOUD_ENABLE_DIRECT_PATH_XDS_OVER_INTERCONNECT", std::nullopt};
  ScopedEnvironment grpc_proxy{"grpc_proxy", std::nullopt};
  ScopedEnvironment https_proxy{"https_proxy", std::nullopt};
  ScopedEnvironment http_proxy{"http_proxy", std::nullopt};
  ScopedEnvironment no_grpc_proxy{"no_grpc_proxy", std::nullopt};
  ScopedEnvironment no_proxy{"no_proxy", std::nullopt};
};

Options FreshAuthorityBaseOptions(std::string const& authority) {
  return Options{}
      .set<UnifiedCredentialsOption>(MakeAccessTokenCredentials(
          "test-only-invalid",
          std::chrono::system_clock::now() + std::chrono::minutes(15)))
      .set<ProjectIdOption>("test-only-project")
      .set<AuthorityOption>(authority)
      .set<GrpcNumChannelsOption>(1)
      .set<GrpcBackgroundThreadPoolSizeOption>(1)
      .set<storage_experimental::EnableGrpcMetricsOption>(false)
      .set<storage_experimental::GrpcMetricsPeriodOption>(
          std::chrono::hours(24));
}

TEST(GrpcPluginTest, OTelStandardMetricsFreshAuthorityWithoutInjectedProvider) {
  using ::google::cloud::storage_internal::FindMeterProvider;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::testing::IsNull;

  FreshAuthorityMetricsEnv const env;
  std::string const authority = storage::testing::UniqueMetricsTestAuthority(
      "test-only-grpc-plugin-fresh-authority");
  ASSERT_THAT(FindMeterProvider(authority), IsNull());

  Client client = MakeGrpcClient(
      FreshAuthorityBaseOptions(authority)
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableOTelDebugMetricsOption>(false));
  storage::testing::ScopedMeterProviderShutdown<
      opentelemetry::sdk::metrics::MeterProvider> const
      shutdown(FindMeterProvider(authority));
  ASSERT_THAT(shutdown.provider(), NotNull());

  std::shared_ptr<internal::StorageConnection> const impl =
      ClientImplDetails::GetConnection(client);
  ASSERT_THAT(impl, NotNull());
  EXPECT_THAT(
      impl->InspectStackStructure(),
      ElementsAre("GrpcStub", "StorageConnectionImpl", "MetricsConnection"));
  EXPECT_TRUE(impl->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(impl->options().has<OTelMeterProviderOption>());
}

TEST(GrpcPluginTest, OTelDebugMetricsFreshAuthorityWithoutInjectedProvider) {
  using ::google::cloud::storage_internal::FindMeterProvider;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::testing::IsNull;

  FreshAuthorityMetricsEnv const env;
  std::string const authority = storage::testing::UniqueMetricsTestAuthority(
      "test-only-grpc-plugin-debug-fresh-authority");
  ASSERT_THAT(FindMeterProvider(authority), IsNull());

  Client client = MakeGrpcClient(
      FreshAuthorityBaseOptions(authority)
          .set<storage_experimental::EnableOTelMetricsOption>(false)
          .set<storage_experimental::EnableOTelDebugMetricsOption>(true));
  storage::testing::ScopedMeterProviderShutdown<
      opentelemetry::sdk::metrics::MeterProvider> const
      shutdown(FindMeterProvider(authority));
  ASSERT_THAT(shutdown.provider(), NotNull());

  std::shared_ptr<internal::StorageConnection> const impl =
      ClientImplDetails::GetConnection(client);
  ASSERT_THAT(impl, NotNull());
  EXPECT_THAT(impl->InspectStackStructure(),
              ElementsAre("GrpcStub", "StorageConnectionImpl"));
  EXPECT_FALSE(impl->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(impl->options().has<OTelMeterProviderOption>());
}

TEST(GrpcPluginTest,
     OTelDebugMetricsRegisteredProviderWithoutInjectedProvider) {
  using ::google::cloud::storage_internal::FindMeterProvider;
  using ::google::cloud::storage_internal::RegisterMeterProviderForTesting;
  using ::testing::DoubleEq;
  using ::testing::IsNull;
  using ::testing::WithArg;

  FreshAuthorityMetricsEnv const env;
  std::string const authority = storage::testing::UniqueMetricsTestAuthority(
      "test-only-grpc-plugin-debug-registered");
  ASSERT_THAT(FindMeterProvider(authority), IsNull());

  // Attach `InMemoryMetricReader` before registering so no background reader
  // thread accesses the provider concurrently.
  auto reader = std::make_shared<InMemoryMetricReader>();
  auto sdk_provider =
      std::make_shared<opentelemetry::sdk::metrics::MeterProvider>();
  sdk_provider->AddMetricReader(reader);
  RegisterMeterProviderForTesting(authority, sdk_provider);
  storage::testing::ScopedMeterProviderShutdown<
      opentelemetry::sdk::metrics::MeterProvider> const
      shutdown(std::move(sdk_provider));

  std::atomic<bool> fire_watchdog{false};
  auto mock_cq = std::make_shared<::testing::NiceMock<
      google::cloud::testing_util::MockCompletionQueueImpl>>();
  ON_CALL(*mock_cq, StartOperation)
      .WillByDefault(WithArg<0>(
          [](std::shared_ptr<google::cloud::internal::AsyncGrpcOperation> const&
                 op) { op->Notify(false); }));
  ON_CALL(*mock_cq, MakeRelativeTimer).WillByDefault([&fire_watchdog] {
    if (fire_watchdog.exchange(false)) {
      return make_ready_future(
          make_status_or(std::chrono::system_clock::now()));
    }
    return make_ready_future(StatusOr<std::chrono::system_clock::time_point>(
        Status(StatusCode::kCancelled, "inactive")));
  });

  auto make_stall_opts = [&] {
    Options opts =
        FreshAuthorityBaseOptions(authority)
            .set<EndpointOption>("test-only-invalid.googleapis.com:1")
            .set<ProxyOption>(ProxyConfig()
                                  .set_scheme("http")
                                  .set_hostname("127.0.0.1")
                                  .set_port("1"))
            .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
            .set<storage_experimental::EnableOTelMetricsOption>(false)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(true)
            .set<TransferStallTimeoutOption>(std::chrono::seconds(27))
            .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(0).clone())
            .set<GrpcCompletionQueueOption>(CompletionQueue(mock_cq));
    opts.unset<UnifiedCredentialsOption>();
    return opts;
  };
  auto run_stalled_insert = [&](Options opts) {
    Client client = MakeGrpcClient(std::move(opts));
    fire_watchdog.store(true);
    EXPECT_THAT(client.InsertObject("b", "o", "payload"),
                testing_util::StatusIs(StatusCode::kDeadlineExceeded));
  };

  // Ineligible endpoints, missing monitoring project, and explicit-null
  // `OTelMeterProviderOption` must not reuse the already-registered provider
  // for `authority`.
  {
    Options ineligible_opts = make_stall_opts();
    ineligible_opts.set<EndpointOption>("localhost:1").unset<ProxyOption>();
    run_stalled_insert(std::move(ineligible_opts));

    Options no_project_opts = make_stall_opts();
    no_project_opts.unset<ProjectIdOption>();
    run_stalled_insert(std::move(no_project_opts));

    Options null_provider_opts = make_stall_opts();
    null_provider_opts.set<storage_internal::OTelMeterProviderOption>({});
    run_stalled_insert(std::move(null_provider_opts));

    StallDurationSummary const suppressed = CollectStallDuration(*reader);
    EXPECT_EQ(suppressed.count, 0U);
  }

  run_stalled_insert(make_stall_opts());
  StallDurationSummary const recorded = CollectStallDuration(*reader);
  EXPECT_EQ(recorded.count, 1U);
  EXPECT_THAT(recorded.sum, DoubleEq(27.0));
}
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

TEST(GrpcPluginTest, MakeGrpcDebugRequestMetricsResolution) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage_internal::DebugRequestMetrics;
  using ::google::cloud::storage_internal::MakeGrpcDebugRequestMetrics;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockMeter;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::_;
  using ::testing::DoubleEq;
  using ::testing::IsNull;
  using ::testing::NiceMock;
  using ::testing::Return;
  using ::testing::StrictMock;

  auto global_provider = std::make_shared<StrictMock<MockMeterProvider>>();
  EXPECT_CALL(*global_provider, GetMeter).Times(0);
  storage::testing::ScopedGlobalMeterProvider const guard{
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          global_provider)};

  Options const base =
      Options{}
          .set<EndpointOption>("private.googleapis.com:443")
          .set<storage_experimental::EnableOTelDebugMetricsOption>(true);

  // Disabled option returns nullptr even when providers are present.
  {
    auto registered = std::make_shared<StrictMock<MockMeterProvider>>();
    auto injected = std::make_shared<StrictMock<MockMeterProvider>>();
    EXPECT_CALL(*registered, GetMeter).Times(0);
    EXPECT_CALL(*injected, GetMeter).Times(0);
    EXPECT_THAT(
        MakeGrpcDebugRequestMetrics(
            Options(base)
                .set<storage_experimental::EnableOTelDebugMetricsOption>(false)
                .set<OTelMeterProviderOption>(
                    opentelemetry::nostd::shared_ptr<
                        opentelemetry::metrics::MeterProvider>(injected)),
            opentelemetry::nostd::shared_ptr<
                opentelemetry::metrics::MeterProvider>(registered)),
        IsNull());
  }

  // Enabled without `OTelMeterProviderOption` uses `registered_provider` and
  // normalizes `server.address` from `EndpointOption`.
  {
    double recorded_seconds = -1.0;
    std::map<std::string, std::string> recorded_attrs;
    auto meter = std::make_shared<NiceMock<MockMeter>>();
    ON_CALL(*meter, CreateDoubleHistogram)
        .WillByDefault([&recorded_seconds, &recorded_attrs](
                           opentelemetry::nostd::string_view name,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view) {
          auto hist = std::make_unique<NiceMock<MockHistogram<double>>>();
          if (std::string(name.data(), name.size()) ==
              "gcp.storage.client.stall.duration") {
            ON_CALL(*hist, Record(_, _, _))
                .WillByDefault(
                    [&recorded_seconds, &recorded_attrs](
                        double v,
                        opentelemetry::common::KeyValueIterable const& kv,
                        opentelemetry::context::Context const&) {
                      recorded_seconds = v;
                      recorded_attrs = ExtractStringMetricAttrs(kv);
                    });
          }
          return hist;
        });
    auto registered = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*registered, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));
    std::shared_ptr<DebugRequestMetrics> const metrics =
        MakeGrpcDebugRequestMetrics(
            base, opentelemetry::nostd::shared_ptr<
                      opentelemetry::metrics::MeterProvider>(registered));
    ASSERT_THAT(metrics, NotNull());
    metrics->RecordGrpcStallDuration(
        {"ReadObject", "google.storage.v2.Storage/ReadObject", "cloudpath"},
        std::chrono::seconds(11), opentelemetry::context::Context{});
    EXPECT_THAT(recorded_seconds, DoubleEq(11.0));
    EXPECT_EQ(recorded_attrs["server.address"], "private.googleapis.com");
  }

  // Enabled with null `registered_provider` returns nullptr (no global
  // fallback).
  EXPECT_THAT(MakeGrpcDebugRequestMetrics(
                  base, opentelemetry::nostd::shared_ptr<
                            opentelemetry::metrics::MeterProvider>{}),
              IsNull());

  // Injected non-null `OTelMeterProviderOption` takes precedence over
  // `registered_provider`.
  {
    auto registered = std::make_shared<StrictMock<MockMeterProvider>>();
    auto injected = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*registered, GetMeter).Times(0);
    EXPECT_CALL(*injected, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
    EXPECT_THAT(MakeGrpcDebugRequestMetrics(
                    Options(base).set<OTelMeterProviderOption>(
                        opentelemetry::nostd::shared_ptr<
                            opentelemetry::metrics::MeterProvider>(injected)),
                    opentelemetry::nostd::shared_ptr<
                        opentelemetry::metrics::MeterProvider>(registered)),
                NotNull());
  }

  // Injected explicit null `OTelMeterProviderOption` suppresses a non-null
  // `registered_provider`.
  {
    auto registered = std::make_shared<StrictMock<MockMeterProvider>>();
    EXPECT_CALL(*registered, GetMeter).Times(0);
    EXPECT_THAT(MakeGrpcDebugRequestMetrics(
                    Options(base).set<OTelMeterProviderOption>(
                        opentelemetry::nostd::shared_ptr<
                            opentelemetry::metrics::MeterProvider>{}),
                    opentelemetry::nostd::shared_ptr<
                        opentelemetry::metrics::MeterProvider>(registered)),
                IsNull());
  }
}

TEST(GrpcPluginTest, OTelDebugMetricsWiring) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockMeter;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::_;
  using ::testing::DoubleEq;
  using ::testing::NiceMock;
  using ::testing::Return;
  using ::testing::StrictMock;
  using ::testing::UnorderedElementsAre;

  GrpcMetricsTestEnv const env;

  struct RecordedStall {
    double seconds;
    std::map<std::string, std::string> attrs;
  };

  auto base = [] {
    return Options{}
        .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
        .set<EndpointOption>("localhost:1")
        .set<GrpcNumChannelsOption>(1)
        .set<GrpcBackgroundThreadPoolSizeOption>(1)
        .set<storage_experimental::EnableGrpcMetricsOption>(false);
  };

  // 1. Debug-only mode wires `DebugRequestMetrics` into `GrpcStub` with the
  // normalized `server.address`, does not insert `MetricsConnection`, and
  // records sync gRPC `stall.duration`.
  {
    std::set<std::string> created;
    std::vector<RecordedStall> stalls;
    auto meter = std::make_shared<NiceMock<MockMeter>>();
    ON_CALL(*meter, CreateInt64UpDownCounter)
        .WillByDefault([&created](opentelemetry::nostd::string_view name,
                                  opentelemetry::nostd::string_view,
                                  opentelemetry::nostd::string_view) {
          created.emplace(name.data(), name.size());
          return opentelemetry::nostd::unique_ptr<
              opentelemetry::metrics::UpDownCounter<std::int64_t>>{};
        });
    ON_CALL(*meter, CreateDoubleHistogram)
        .WillByDefault([&created, &stalls](
                           opentelemetry::nostd::string_view name,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view) {
          std::string const name_str(name.data(), name.size());
          created.insert(name_str);
          auto hist = std::make_unique<NiceMock<MockHistogram<double>>>();
          if (name_str == "gcp.storage.client.stall.duration") {
            ON_CALL(*hist, Record(_, _, _))
                .WillByDefault(
                    [&stalls](double v,
                              opentelemetry::common::KeyValueIterable const& kv,
                              opentelemetry::context::Context const&) {
                      stalls.push_back({v, ExtractStringMetricAttrs(kv)});
                    });
          }
          return hist;
        });
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .Times(1)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                meter)));

    Client debug_only = MakeGrpcClient(
        Options{}
            .set<UnifiedCredentialsOption>(
                google::cloud::internal::MakeErrorCredentials(
                    Status(StatusCode::kDeadlineExceeded, "simulated stall")))
            .set<EndpointOption>("private.googleapis.com:443")
            .set<TransferStallTimeoutOption>(std::chrono::seconds(27))
            .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(0).clone())
            .set<GrpcNumChannelsOption>(1)
            .set<GrpcBackgroundThreadPoolSizeOption>(1)
            .set<storage_experimental::EnableGrpcMetricsOption>(false)
            .set<storage_experimental::EnableOTelMetricsOption>(false)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(true)
            .set<OTelMeterProviderOption>(
                opentelemetry::nostd::shared_ptr<
                    opentelemetry::metrics::MeterProvider>(provider)));
    std::shared_ptr<internal::StorageConnection> const impl =
        ClientImplDetails::GetConnection(debug_only);
    ASSERT_THAT(impl, NotNull());
    EXPECT_THAT(impl->InspectStackStructure(),
                ElementsAre("GrpcStub", "StorageConnectionImpl"));
    EXPECT_FALSE(impl->options().has<StandardOperationMetricsOption>());
    EXPECT_FALSE(impl->options().has<OTelMeterProviderOption>());
    EXPECT_THAT(created,
                UnorderedElementsAre(
                    "gcp.storage.client.request.active",
                    "gcp.storage.client.stall.duration",
                    "gcp.storage.client.auth.credential_refresh.duration"));

    ObjectWriteStream stream = debug_only.WriteObject("b", "o");
    EXPECT_THAT(stream.last_status(),
                testing_util::StatusIs(StatusCode::kDeadlineExceeded));
    ASSERT_EQ(stalls.size(), 1U);
    EXPECT_THAT(stalls[0].seconds, DoubleEq(27.0));
    EXPECT_EQ(stalls[0].attrs["server.address"], "private.googleapis.com");
    EXPECT_EQ(stalls[0].attrs["rpc.system.name"], "grpc");
    EXPECT_EQ(stalls[0].attrs["gcp.storage.operation"], "WriteObject");
    EXPECT_EQ(stalls[0].attrs["rpc.method"],
              "google.storage.v2.Storage/StartResumableWrite");
    EXPECT_EQ(stalls[0].attrs["network.path"], "unknown");
  }

  // 2. Standard + debug together share the injected provider (2 op/payload +
  // 2 gRPC attempt/timing + 1 debug = 5 `GetMeter` calls).
  {
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .Times(5)
        .WillRepeatedly(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
    Client both = MakeGrpcClient(
        base()
            .set<storage_experimental::EnableOTelMetricsOption>(true)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(true)
            .set<OTelMeterProviderOption>(
                opentelemetry::nostd::shared_ptr<
                    opentelemetry::metrics::MeterProvider>(provider)));
    std::shared_ptr<internal::StorageConnection> const impl =
        ClientImplDetails::GetConnection(both);
    ASSERT_THAT(impl, NotNull());
    EXPECT_THAT(
        impl->InspectStackStructure(),
        ElementsAre("GrpcStub", "StorageConnectionImpl", "MetricsConnection"));
    EXPECT_TRUE(impl->options().has<StandardOperationMetricsOption>());
    EXPECT_FALSE(impl->options().has<OTelMeterProviderOption>());
  }

  // 3. Explicit null `OTelMeterProviderOption` and ineligible endpoints do not
  // fall back to the global `MeterProvider`.
  {
    auto global_provider = std::make_shared<StrictMock<MockMeterProvider>>();
    EXPECT_CALL(*global_provider, GetMeter).Times(0);
    storage::testing::ScopedGlobalMeterProvider const guard{
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            global_provider)};

    Client null_debug = MakeGrpcClient(
        base()
            .set<storage_experimental::EnableOTelMetricsOption>(false)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(true)
            .set<OTelMeterProviderOption>({}));
    std::shared_ptr<internal::StorageConnection> const null_impl =
        ClientImplDetails::GetConnection(null_debug);
    ASSERT_THAT(null_impl, NotNull());
    EXPECT_FALSE(null_impl->options().has<StandardOperationMetricsOption>());
    EXPECT_FALSE(null_impl->options().has<OTelMeterProviderOption>());

    Client ineligible_debug = MakeGrpcClient(
        base()
            .set<storage_experimental::EnableOTelMetricsOption>(false)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(true));
    std::shared_ptr<internal::StorageConnection> const ineligible_impl =
        ClientImplDetails::GetConnection(ineligible_debug);
    ASSERT_THAT(ineligible_impl, NotNull());
    EXPECT_FALSE(
        ineligible_impl->options().has<StandardOperationMetricsOption>());
    EXPECT_FALSE(ineligible_impl->options().has<OTelMeterProviderOption>());
  }

  // 4. `GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS` enables debug metrics
  // when the option is unset and disables them even when the option is `true`.
  {
    ScopedEnvironment const enable_env(
        "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS", "true");
    auto provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*provider, GetMeter)
        .Times(1)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
    Client env_enabled = MakeGrpcClient(
        base()
            .set<storage_experimental::EnableOTelMetricsOption>(false)
            .set<OTelMeterProviderOption>(
                opentelemetry::nostd::shared_ptr<
                    opentelemetry::metrics::MeterProvider>(provider)));
    std::shared_ptr<internal::StorageConnection> const env_enabled_impl =
        ClientImplDetails::GetConnection(env_enabled);
    ASSERT_THAT(env_enabled_impl, NotNull());
    EXPECT_THAT(env_enabled_impl->InspectStackStructure(),
                ElementsAre("GrpcStub", "StorageConnectionImpl"));
    EXPECT_FALSE(
        env_enabled_impl->options().has<StandardOperationMetricsOption>());
    EXPECT_FALSE(env_enabled_impl->options().has<OTelMeterProviderOption>());
  }
  {
    ScopedEnvironment const disable_env(
        "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS", "false");
    auto provider = std::make_shared<StrictMock<MockMeterProvider>>();
    EXPECT_CALL(*provider, GetMeter).Times(0);
    Client env_disabled = MakeGrpcClient(
        base()
            .set<storage_experimental::EnableOTelMetricsOption>(false)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(true)
            .set<OTelMeterProviderOption>(
                opentelemetry::nostd::shared_ptr<
                    opentelemetry::metrics::MeterProvider>(provider)));
    std::shared_ptr<internal::StorageConnection> const env_disabled_impl =
        ClientImplDetails::GetConnection(env_disabled);
    ASSERT_THAT(env_disabled_impl, NotNull());
    EXPECT_THAT(env_disabled_impl->InspectStackStructure(),
                ElementsAre("GrpcStub", "StorageConnectionImpl"));
    EXPECT_FALSE(
        env_disabled_impl->options().has<StandardOperationMetricsOption>());
    EXPECT_FALSE(env_disabled_impl->options().has<OTelMeterProviderOption>());
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

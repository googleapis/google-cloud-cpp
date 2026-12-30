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
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/background_threads.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <memory>
#include <optional>
#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
#include "google/cloud/storage/internal/grpc/metrics_exporter_impl.h"
#include <opentelemetry/sdk/metrics/meter_provider.h>
#include <chrono>
#include <string>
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

TEST(GrpcPluginTest, OTelStandardMetricsWiringAndOrdering) {
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::Return;

  ScopedEnvironment logging("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  ScopedEnvironment otel_tracing("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING",
                                 std::nullopt);
  ScopedEnvironment otel_metrics("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS",
                                 std::nullopt);
  ScopedEnvironment otel_debug_metrics(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS", std::nullopt);
  ScopedEnvironment config("GOOGLE_CLOUD_CPP_STORAGE_GRPC_CONFIG",
                           std::nullopt);
  ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT", std::nullopt);
  ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);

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
TEST(GrpcPluginTest, OTelStandardMetricsFreshAuthorityWithoutInjectedProvider) {
  using ::google::cloud::storage_internal::FindMeterProvider;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::testing::IsNull;

  ScopedEnvironment logging("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  ScopedEnvironment otel_tracing("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING",
                                 std::nullopt);
  ScopedEnvironment otel_metrics("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS",
                                 std::nullopt);
  ScopedEnvironment otel_debug_metrics(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS", std::nullopt);
  ScopedEnvironment config("GOOGLE_CLOUD_CPP_STORAGE_GRPC_CONFIG",
                           std::nullopt);
  ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT", std::nullopt);
  ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);
  ScopedEnvironment universe("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment project("GOOGLE_CLOUD_PROJECT", std::nullopt);

  std::string const authority = storage::testing::UniqueMetricsTestAuthority(
      "test-only-grpc-plugin-fresh-authority");
  ASSERT_THAT(FindMeterProvider(authority), IsNull());

  Client client = MakeGrpcClient(
      Options{}
          .set<UnifiedCredentialsOption>(MakeAccessTokenCredentials(
              "test-only-invalid",
              std::chrono::system_clock::now() + std::chrono::minutes(15)))
          .set<ProjectIdOption>("test-only-project")
          .set<AuthorityOption>(authority)
          .set<GrpcNumChannelsOption>(1)
          .set<GrpcBackgroundThreadPoolSizeOption>(1)
          .set<storage_experimental::EnableGrpcMetricsOption>(false)
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableOTelDebugMetricsOption>(false)
          .set<storage_experimental::GrpcMetricsPeriodOption>(
              std::chrono::hours(24)));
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
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

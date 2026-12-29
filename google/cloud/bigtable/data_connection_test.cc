// Copyright 2023 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/bigtable/data_connection.h"
#include "google/cloud/bigtable/internal/bigtable_stub_factory.h"
#include "google/cloud/bigtable/internal/data_connection_impl.h"
#include "google/cloud/bigtable/internal/defaults.h"
#include "google/cloud/bigtable/internal/grpc_metrics_exporter.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/universe_domain_options.h"
#include "rpc_retry_policy.h"
#include <gmock/gmock.h>
#include <chrono>
#include <optional>

namespace google {
namespace cloud {
namespace bigtable {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ms = std::chrono::milliseconds;
using ::google::cloud::testing_util::DisableTracing;
using ::google::cloud::testing_util::EnableTracing;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::ScopedLog;
using ::google::cloud::testing_util::SpanNamed;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::Each;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;

Options TestOptions() {
  return Options{}
      // Stay on this machine. Don't make a connection to the actual service.
      .set<EndpointOption>("localhost:1")
      .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
      // Disable channel refreshing, which is not under test.
      .set<MaxConnectionRefreshOption>(ms(0))
      // Create the minimum number of stubs.
      .set<GrpcNumChannelsOption>(1)
      // Disable retries
      .set<DataRetryPolicyOption>(
          std::make_shared<DataLimitedErrorCountRetryPolicy>(0));
}

TEST(MakeDataConnection, DefaultsOptions) {
  auto conn = MakeDataConnection(
      TestOptions().set<AppProfileIdOption>("user-supplied"));
  auto options = conn->options();
  EXPECT_TRUE(options.has<DataBackoffPolicyOption>())
      << "Options are not defaulted in MakeDataConnection()";
  EXPECT_EQ(options.get<AppProfileIdOption>(), "user-supplied")
      << "User supplied Options are overridden in MakeDataConnection()";
}

TEST(MakeDataConnection, TracingEnabled) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  auto conn = MakeDataConnection(EnableTracing(TestOptions()));
  google::cloud::internal::OptionsSpan o(conn->options());
  (void)conn->Apply("table-name", SingleRowMutation("row"));

  EXPECT_THAT(span_catcher->GetSpans(),
              Contains(SpanNamed("bigtable::Table::Apply")));
}

TEST(MakeDataConnection, TracingDisabled) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  auto conn = MakeDataConnection(DisableTracing(TestOptions()));
  google::cloud::internal::OptionsSpan o(conn->options());
  (void)conn->Apply("table-name", SingleRowMutation("row"));

  EXPECT_THAT(span_catcher->GetSpans(), IsEmpty());
}

TEST(MakeDataConnection, WithInstances) {
  InstanceResource instance_a{Project("my-project"), "instance-a"};
  InstanceResource instance_b{Project("my-project"), "instance-b"};
  auto conn = MakeDataConnection(
      {instance_a, instance_b},
      TestOptions().set<AppProfileIdOption>("user-supplied"));
  auto options = conn->options();
  EXPECT_TRUE(options.has<DataBackoffPolicyOption>())
      << "Options are not defaulted in MakeDataConnection()";
  EXPECT_EQ(options.get<AppProfileIdOption>(), "user-supplied")
      << "User supplied Options are overridden in MakeDataConnection()";
  EXPECT_TRUE(
      options.get<experimental::EnableClientConfigurationPollingOption>());
  EXPECT_TRUE(
      options.get<bigtable_internal::EnableClientConfigurationManagerOption>());
  ASSERT_TRUE(options.has<bigtable_internal::InstanceChannelAffinityOption>());
  EXPECT_THAT(
      options.get<bigtable_internal::InstanceChannelAffinityOption>().size(),
      Eq(2));
}

TEST(MakeDataConnection, ClientConfigurationPollingDisabledOnEmulator) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           "localhost:8086");
  InstanceResource instance_a{Project("my-project"), "instance-a"};
  std::shared_ptr<DataConnection> conn =
      MakeDataConnection({instance_a}, TestOptions());
  Options options = conn->options();
  EXPECT_FALSE(
      options.get<experimental::EnableClientConfigurationPollingOption>());
  EXPECT_FALSE(
      options.get<bigtable_internal::EnableClientConfigurationManagerOption>());
}

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
Options InUniverseMetricsTestOptions() {
  Options options =
      TestOptions()
          .set<EnableMetricsOption>(true)
          .set<experimental::EnableClientConfigurationPollingOption>(false)
          .set<UnifiedCredentialsOption>(MakeAccessTokenCredentials(
              "test-only-invalid",
              std::chrono::system_clock::now() + std::chrono::minutes(15)));
  options.unset<EndpointOption>();
  return options;
}

TEST(MakeDataConnection, TestingOtelCollectorEnvVar) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment metric_endpoint("GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                    "localhost:1");
  ScopedEnvironment env("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", "1");
  ScopedLog log;
  std::shared_ptr<DataConnection> conn =
      MakeDataConnection(InUniverseMetricsTestOptions());
  EXPECT_THAT(conn, testing::NotNull());
  EXPECT_THAT(log.ExtractLines(),
              Each(Not(HasSubstr("metrics export is disabled"))));
}

TEST(MakeDataConnection, DirectPathMetricsModeOptionDisabled) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment metric_endpoint("GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                    "localhost:1");
  ScopedEnvironment env("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", "1");
  InstanceResource instance_a{Project("my-project"), "instance-a"};
  ScopedLog log;
  std::shared_ptr<DataConnection> conn = MakeDataConnection(
      {instance_a}, InUniverseMetricsTestOptions()
                        .set<experimental::DirectPathMetricsModeOption>(
                            experimental::DirectPathMetricsMode::kDisabled));
  EXPECT_THAT(conn, testing::NotNull());
  EXPECT_THAT(log.ExtractLines(),
              Each(Not(HasSubstr("metrics export is disabled"))));
}

TEST(MakeDataConnection, DirectPathMetricsModeOptionEnabled) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment metric_endpoint("GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                    "localhost:1");
  ScopedEnvironment env("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", "1");
  InstanceResource instance_a{Project("my-project"), "instance-a"};
  Options options =
      InUniverseMetricsTestOptions()
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled)
          .set<experimental::DirectPathMetricsModeOption>(
              experimental::DirectPathMetricsMode::kEnabled)
          .set<experimental::DirectPathProbeTimeoutOption>(ms(100));
  ScopedLog log;
  std::shared_ptr<DataConnection> conn =
      MakeDataConnection({instance_a}, std::move(options));
  EXPECT_THAT(conn, testing::NotNull());
  EXPECT_THAT(log.ExtractLines(),
              Each(Not(HasSubstr("metrics export is disabled"))));
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_GRPC_OTEL_METRICS
  EXPECT_FALSE(
      bigtable_internal::GrpcMetricsExporterRegistry::Singleton().Register(
          "bigtable.googleapis.com"));
#endif
}

TEST(MakeDataConnection, DirectPathModeOptionDisabledNoGrpcMetrics) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment metric_endpoint("GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                    "localhost:1");
  ScopedEnvironment env("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", "1");
  InstanceResource instance_a{Project("my-project"), "instance-a"};
  ScopedLog log;
  std::shared_ptr<DataConnection> conn = MakeDataConnection(
      {instance_a}, InUniverseMetricsTestOptions()
                        .set<experimental::DirectPathModeOption>(
                            experimental::DirectPathMode::kDisabled)
                        .set<experimental::DirectPathMetricsModeOption>(
                            experimental::DirectPathMetricsMode::kEnabled));
  EXPECT_THAT(conn, testing::NotNull());
  EXPECT_THAT(log.ExtractLines(),
              Each(Not(HasSubstr("metrics export is disabled"))));
}

TEST(MakeDataConnection, DirectPathInitializationModeBlocking) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                              std::nullopt);
  testing_util::ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH",
                                                  std::nullopt);
  InstanceResource instance_a{Project("my-project"), "instance-a"};
  Options options =
      TestOptions()
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled)
          .set<experimental::DirectPathInitializationModeOption>(
              experimental::DirectPathInitializationMode::kBlocking)
          .set<experimental::DirectPathProbeTimeoutOption>(ms(100));
  options.unset<EndpointOption>();
  auto conn = MakeDataConnection({instance_a}, std::move(options));
  EXPECT_NE(conn, nullptr);
}

TEST(MakeDataConnection, DirectPathInitializationModeSpeculative) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                              std::nullopt);
  testing_util::ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH",
                                                  std::nullopt);
  InstanceResource instance_a{Project("my-project"), "instance-a"};
  Options options =
      TestOptions()
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled)
          .set<experimental::DirectPathInitializationModeOption>(
              experimental::DirectPathInitializationMode::
                  kAsynchronousSpeculative)
          .set<experimental::DirectPathProbeTimeoutOption>(ms(100));
  options.unset<EndpointOption>();
  auto conn = MakeDataConnection({instance_a}, std::move(options));
  EXPECT_NE(conn, nullptr);
}

TEST(MakeDataConnection,
     MetricsDisabledForNonDefaultUniverseEndpointWithoutUniverseDomain) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment metric_endpoint("GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                    "localhost:1");
  ScopedEnvironment collector("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", "1");

  std::shared_ptr<Credentials> const access_token = MakeAccessTokenCredentials(
      "test-only-invalid",
      std::chrono::system_clock::now() + std::chrono::minutes(15));

  {
    ScopedLog log;
    std::shared_ptr<DataConnection> conn =
        MakeDataConnection(TestOptions()
                               .set<EnableMetricsOption>(true)
                               .set<EndpointOption>("bigtable.test-ud.invalid")
                               .set<UnifiedCredentialsOption>(access_token));
    ASSERT_THAT(conn, testing::NotNull());
    EXPECT_THAT(
        log.ExtractLines(),
        Contains(AllOf(HasSubstr("metrics export is disabled"),
                       HasSubstr("endpoint_host=bigtable.test-ud.invalid,"),
                       HasSubstr("universe_domain=googleapis.com"))));
  }
  {
    ScopedLog log;
    Options opts =
        TestOptions()
            .set<EnableMetricsOption>(true)
            .set<EndpointOption>("bigtable.test-ud.invalid")
            .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials());
    opts.unset<UnifiedCredentialsOption>();
    std::shared_ptr<DataConnection> conn = MakeDataConnection(std::move(opts));
    ASSERT_THAT(conn, testing::NotNull());
    EXPECT_THAT(
        log.ExtractLines(),
        Contains(AllOf(HasSubstr("metrics export is disabled"),
                       HasSubstr("endpoint_host=bigtable.test-ud.invalid,"),
                       HasSubstr("universe_domain=googleapis.com"))));
  }
}

TEST(MakeDataConnection, MetricsDisabledForMismatchedCredentialsUniverse) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment metric_endpoint("GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                    "localhost:1");
  ScopedEnvironment collector("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", "1");

  constexpr char kNonDefaultUniverseSaJson[] = R"json({
    "type": "service_account",
    "project_id": "test-only-project",
    "private_key_id": "test-only-key-id",
    "private_key": "test-only-key",
    "client_email": "sa@test-only-project.iam.gserviceaccount.com",
    "client_id": "test-only-client-id",
    "auth_uri": "https://accounts.test-ud.invalid/o/oauth2/auth",
    "token_uri": "https://accounts.test-ud.invalid/o/oauth2/token",
    "universe_domain": "test-ud.invalid"
  })json";

  ScopedLog log;
  Options opts =
      TestOptions()
          .set<EnableMetricsOption>(true)
          .set<UnifiedCredentialsOption>(
              MakeServiceAccountCredentials(kNonDefaultUniverseSaJson));
  opts.unset<EndpointOption>();
  std::shared_ptr<DataConnection> conn = MakeDataConnection(std::move(opts));
  ASSERT_THAT(conn, testing::NotNull());
  EXPECT_THAT(
      log.ExtractLines(),
      Contains(AllOf(HasSubstr("metrics export is disabled"),
                     HasSubstr("credentials_universe_domain=test-ud.invalid"),
                     HasSubstr("universe_domain=googleapis.com"))));
}

TEST(MakeDataConnection,
     MetricsEnabledForProperlyConfiguredNonDefaultUniverse) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment metric_endpoint("GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                    "localhost:1");
  ScopedEnvironment collector("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", "1");

  constexpr char kNonDefaultUniverseSaJson[] = R"json({
    "type": "service_account",
    "project_id": "test-only-project",
    "private_key_id": "test-only-key-id",
    "private_key": "test-only-key",
    "client_email": "sa@test-only-project.iam.gserviceaccount.com",
    "client_id": "test-only-client-id",
    "auth_uri": "https://accounts.test-ud.invalid/o/oauth2/auth",
    "token_uri": "https://accounts.test-ud.invalid/o/oauth2/token",
    "universe_domain": "test-ud.invalid"
  })json";

  ScopedLog log;
  Options opts =
      TestOptions()
          .set<EnableMetricsOption>(true)
          .set<google::cloud::internal::UniverseDomainOption>("test-ud.invalid")
          .set<UnifiedCredentialsOption>(
              MakeServiceAccountCredentials(kNonDefaultUniverseSaJson));
  opts.unset<EndpointOption>();
  std::shared_ptr<DataConnection> conn = MakeDataConnection(std::move(opts));
  ASSERT_THAT(conn, testing::NotNull());
  EXPECT_THAT(log.ExtractLines(),
              Each(Not(HasSubstr("metrics export is disabled"))));
}
#endif

TEST(MakeDataConnection, DirectPathDisabledOutsideGoogleDefaultUniverse) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                              "bigtable");
  testing_util::ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH",
                                                  "true");
  InstanceResource const instance_a{Project("my-project"), "instance-a"};
  Options options =
      TestOptions()
          .set<EnableMetricsOption>(false)
          .set<google::cloud::internal::UniverseDomainOption>("ud.invalid")
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled)
          .set<experimental::DirectPathInitializationModeOption>(
              experimental::DirectPathInitializationMode::kBlocking)
          .set<experimental::DirectPathProbeTimeoutOption>(ms(100));
  options.unset<EndpointOption>();

  std::shared_ptr<DataConnection> blocking_conn =
      MakeDataConnection({instance_a}, options);
  ASSERT_THAT(blocking_conn, testing::NotNull());
  EXPECT_THAT(blocking_conn->options().get<EndpointOption>(),
              Eq("bigtable.ud.invalid"));
  EXPECT_THAT(blocking_conn->options().get<AuthorityOption>(),
              Eq("bigtable.ud.invalid"));

  std::shared_ptr<DataConnection> speculative_conn = MakeDataConnection(
      {instance_a},
      Options(options).set<experimental::DirectPathInitializationModeOption>(
          experimental::DirectPathInitializationMode::
              kAsynchronousSpeculative));
  ASSERT_THAT(speculative_conn, testing::NotNull());
  EXPECT_THAT(speculative_conn->options().get<EndpointOption>(),
              Eq("bigtable.ud.invalid"));
  EXPECT_THAT(speculative_conn->options().get<AuthorityOption>(),
              Eq("bigtable.ud.invalid"));

  std::shared_ptr<DataConnection> single_stub_conn =
      MakeDataConnection(options);
  ASSERT_THAT(single_stub_conn, testing::NotNull());
  EXPECT_THAT(single_stub_conn->options().get<EndpointOption>(),
              Eq("bigtable.ud.invalid"));
  EXPECT_THAT(single_stub_conn->options().get<AuthorityOption>(),
              Eq("bigtable.ud.invalid"));
}

TEST(MakeDataConnection, DirectPathDisabledOutsideGoogleDefaultUniverseEnvVar) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "ud-env.invalid");
  testing_util::ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                              "bigtable");
  testing_util::ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH",
                                                  "true");
  InstanceResource const instance_a{Project("my-project"), "instance-a"};
  Options options =
      TestOptions()
          .set<EnableMetricsOption>(false)
          .set<google::cloud::internal::UniverseDomainOption>("googleapis.com")
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled)
          .set<experimental::DirectPathInitializationModeOption>(
              experimental::DirectPathInitializationMode::kBlocking)
          .set<experimental::DirectPathProbeTimeoutOption>(ms(100));
  options.unset<EndpointOption>();

  std::shared_ptr<DataConnection> blocking_conn =
      MakeDataConnection({instance_a}, options);
  ASSERT_THAT(blocking_conn, testing::NotNull());
  EXPECT_THAT(blocking_conn->options().get<EndpointOption>(),
              Eq("bigtable.ud-env.invalid"));
  EXPECT_THAT(blocking_conn->options().get<AuthorityOption>(),
              Eq("bigtable.ud-env.invalid"));

  std::shared_ptr<DataConnection> speculative_conn = MakeDataConnection(
      {instance_a},
      Options(options).set<experimental::DirectPathInitializationModeOption>(
          experimental::DirectPathInitializationMode::
              kAsynchronousSpeculative));
  ASSERT_THAT(speculative_conn, testing::NotNull());
  EXPECT_THAT(speculative_conn->options().get<EndpointOption>(),
              Eq("bigtable.ud-env.invalid"));
  EXPECT_THAT(speculative_conn->options().get<AuthorityOption>(),
              Eq("bigtable.ud-env.invalid"));

  std::shared_ptr<DataConnection> single_stub_conn =
      MakeDataConnection(options);
  ASSERT_THAT(single_stub_conn, testing::NotNull());
  EXPECT_THAT(single_stub_conn->options().get<EndpointOption>(),
              Eq("bigtable.ud-env.invalid"));
  EXPECT_THAT(single_stub_conn->options().get<AuthorityOption>(),
              Eq("bigtable.ud-env.invalid"));
}

TEST(MakeDataConnection, DirectPathDisabledWithCustomEndpoint) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                              "bigtable");
  testing_util::ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH",
                                                  "true");
  InstanceResource const instance_a{Project("my-project"), "instance-a"};
  Options const options =
      TestOptions()
          .set<EnableMetricsOption>(false)
          .set<EndpointOption>("custom.test-ud.invalid")
          .set<AuthorityOption>("custom.test-ud.invalid")
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled)
          .set<experimental::DirectPathInitializationModeOption>(
              experimental::DirectPathInitializationMode::kBlocking)
          .set<experimental::DirectPathProbeTimeoutOption>(ms(100));

  std::shared_ptr<DataConnection> blocking_conn =
      MakeDataConnection({instance_a}, options);
  ASSERT_THAT(blocking_conn, testing::NotNull());
  EXPECT_THAT(blocking_conn->options().get<EndpointOption>(),
              Eq("custom.test-ud.invalid"));
  EXPECT_THAT(blocking_conn->options().get<AuthorityOption>(),
              Eq("custom.test-ud.invalid"));

  std::shared_ptr<DataConnection> speculative_conn = MakeDataConnection(
      {instance_a},
      Options(options).set<experimental::DirectPathInitializationModeOption>(
          experimental::DirectPathInitializationMode::
              kAsynchronousSpeculative));
  ASSERT_THAT(speculative_conn, testing::NotNull());
  EXPECT_THAT(speculative_conn->options().get<EndpointOption>(),
              Eq("custom.test-ud.invalid"));
  EXPECT_THAT(speculative_conn->options().get<AuthorityOption>(),
              Eq("custom.test-ud.invalid"));

  std::shared_ptr<DataConnection> single_stub_conn =
      MakeDataConnection(options);
  ASSERT_THAT(single_stub_conn, testing::NotNull());
  EXPECT_THAT(single_stub_conn->options().get<EndpointOption>(),
              Eq("custom.test-ud.invalid"));
  EXPECT_THAT(single_stub_conn->options().get<AuthorityOption>(),
              Eq("custom.test-ud.invalid"));
}

TEST(MakeDataConnection, DirectPathDisabledWithEmulator) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           "localhost:1");
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                              "bigtable");
  testing_util::ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH",
                                                  "true");
  InstanceResource const instance_a{Project("my-project"), "instance-a"};
  Options options =
      TestOptions()
          .set<EnableMetricsOption>(false)
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled)
          .set<experimental::DirectPathInitializationModeOption>(
              experimental::DirectPathInitializationMode::kBlocking)
          .set<experimental::DirectPathProbeTimeoutOption>(ms(100));
  options.unset<EndpointOption>();

  std::shared_ptr<DataConnection> conn =
      MakeDataConnection({instance_a}, std::move(options));
  ASSERT_THAT(conn, testing::NotNull());
  EXPECT_THAT(conn->options().get<EndpointOption>(), Eq("localhost:1"));
}

TEST(MakeDataConnection,
     SpeculativeDirectPathFallbackDoesNotStarveSingleThreadCq) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  InstanceResource const instance_a{Project("my-project"), "instance-a"};
  Options options =
      TestOptions()
          .set<EnableMetricsOption>(false)
          .set<GrpcBackgroundThreadPoolSizeOption>(1)
          .set<GrpcNumChannelsOption>(4)
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled)
          .set<experimental::DirectPathProbeTimeoutOption>(ms(100))
          .set<experimental::DirectPathDiagnosticsTimeoutOption>(ms(50))
          .set<experimental::DirectPathInitializationModeOption>(
              experimental::DirectPathInitializationMode::
                  kAsynchronousSpeculative);
  options.unset<EndpointOption>();
  auto conn = MakeDataConnection({instance_a}, std::move(options));
  ASSERT_NE(conn, nullptr);
  EXPECT_FALSE(bigtable::internal::IsDirectPath(conn->options()));
  EXPECT_EQ(conn->options().get<EndpointOption>(), "bigtable.googleapis.com");
}

TEST(MakeDataConnection,
     SpeculativeDirectPathDefaultsBackgroundThreadPoolSize) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment cbt_dp("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment gcp_dp("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", std::nullopt);
  InstanceResource const instance_a{Project("my-project"), "instance-a"};

  auto make_options = [](experimental::DirectPathInitializationMode mode) {
    Options options =
        TestOptions()
            .set<EnableMetricsOption>(false)
            .set<experimental::EnableClientConfigurationPollingOption>(false)
            .set<GrpcNumChannelsOption>(1)
            .set<experimental::DirectPathModeOption>(
                experimental::DirectPathMode::kEnabled)
            .set<experimental::DirectPathProbeTimeoutOption>(ms(100))
            .set<experimental::DirectPathDiagnosticsTimeoutOption>(ms(50))
            .set<experimental::DirectPathInitializationModeOption>(mode);
    options.unset<EndpointOption>();
    return options;
  };

  std::shared_ptr<DataConnection> speculative_default = MakeDataConnection(
      {instance_a}, make_options(experimental::DirectPathInitializationMode::
                                     kAsynchronousSpeculative));
  ASSERT_NE(speculative_default, nullptr);
  EXPECT_TRUE(
      speculative_default->options().has<GrpcBackgroundThreadPoolSizeOption>());
  EXPECT_EQ(
      speculative_default->options().get<GrpcBackgroundThreadPoolSizeOption>(),
      2U);

  std::shared_ptr<DataConnection> speculative_one = MakeDataConnection(
      {instance_a},
      make_options(
          experimental::DirectPathInitializationMode::kAsynchronousSpeculative)
          .set<GrpcBackgroundThreadPoolSizeOption>(1));
  ASSERT_NE(speculative_one, nullptr);
  EXPECT_EQ(
      speculative_one->options().get<GrpcBackgroundThreadPoolSizeOption>(), 1U);

  std::shared_ptr<DataConnection> speculative_four = MakeDataConnection(
      {instance_a},
      make_options(
          experimental::DirectPathInitializationMode::kAsynchronousSpeculative)
          .set<GrpcBackgroundThreadPoolSizeOption>(4));
  ASSERT_NE(speculative_four, nullptr);
  EXPECT_EQ(
      speculative_four->options().get<GrpcBackgroundThreadPoolSizeOption>(),
      4U);

  std::shared_ptr<DataConnection> blocking_default = MakeDataConnection(
      {instance_a},
      make_options(experimental::DirectPathInitializationMode::kBlocking));
  ASSERT_NE(blocking_default, nullptr);
  EXPECT_FALSE(
      blocking_default->options().has<GrpcBackgroundThreadPoolSizeOption>());

  std::shared_ptr<DataConnection> blocking_explicit = MakeDataConnection(
      {instance_a},
      make_options(experimental::DirectPathInitializationMode::kBlocking)
          .set<GrpcBackgroundThreadPoolSizeOption>(3));
  ASSERT_NE(blocking_explicit, nullptr);
  EXPECT_EQ(
      blocking_explicit->options().get<GrpcBackgroundThreadPoolSizeOption>(),
      3U);
}

TEST(MakeDataConnection, DirectPathEnvVarFallbackDisablesDirectPath) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment cbt_dp("CBT_ENABLE_DIRECTPATH", "true");
  testing_util::ScopedEnvironment gcp_dp("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                         "bigtable");
  InstanceResource const instance_a{Project("my-project"), "instance-a"};

  for (auto const mode :
       {experimental::DirectPathInitializationMode::kBlocking,
        experimental::DirectPathInitializationMode::kAsynchronousSpeculative}) {
    Options options =
        TestOptions()
            .set<EnableMetricsOption>(false)
            .set<GrpcNumChannelsOption>(1)
            .set<experimental::DirectPathProbeTimeoutOption>(ms(100))
            .set<experimental::DirectPathDiagnosticsTimeoutOption>(ms(50))
            .set<experimental::DirectPathInitializationModeOption>(mode);
    options.unset<EndpointOption>();
    auto conn = MakeDataConnection({instance_a}, std::move(options));
    ASSERT_NE(conn, nullptr);
    auto const opts = conn->options();
    EXPECT_FALSE(bigtable::internal::IsDirectPath(opts));
    EXPECT_EQ(opts.get<experimental::DirectPathModeOption>(),
              experimental::DirectPathMode::kDisabled);
    EXPECT_EQ(opts.get<EndpointOption>(), "bigtable.googleapis.com");
    EXPECT_EQ(opts.get<bigtable_internal::DataEndpointOption>(),
              "bigtable.googleapis.com");
    EXPECT_EQ(opts.get<AuthorityOption>(), "bigtable.googleapis.com");
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable
}  // namespace cloud
}  // namespace google

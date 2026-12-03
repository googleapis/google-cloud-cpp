// Copyright 2021 Google LLC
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

#include "google/cloud/bigtable/internal/defaults.h"
#include "google/cloud/bigtable/internal/client_options_defaults.h"
#include "google/cloud/bigtable/internal/endpoint_options.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <chrono>
#include <optional>
#include <thread>

namespace google {
namespace cloud {
namespace bigtable {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::internal::GetIntChannelArgument;
using ::google::cloud::internal::GetStringChannelArgument;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::testing::Contains;
using ::testing::Eq;
using ::testing::HasSubstr;
using secs = std::chrono::seconds;
using mins = std::chrono::minutes;

TEST(OptionsTest, Defaults) {
  ScopedEnvironment user_project("GOOGLE_CLOUD_CPP_USER_PROJECT", std::nullopt);
  ScopedEnvironment tracing("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING",
                            std::nullopt);
  ScopedEnvironment emulator_host("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment instance_emulator_host(
      "BIGTABLE_INSTANCE_ADMIN_EMULATOR_HOST", std::nullopt);

  auto opts = DefaultOptions();
  EXPECT_EQ("bigtable.googleapis.com",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ(
      "bigtableadmin.googleapis.com",
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "bigtableadmin.googleapis.com",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
  EXPECT_EQ(typeid(grpc::GoogleDefaultCredentials()),
            typeid(opts.get<GrpcCredentialOption>()));
  EXPECT_FALSE(opts.has<UserProjectOption>());
  EXPECT_FALSE(opts.has<OpenTelemetryTracingOption>());

  auto args = google::cloud::internal::MakeChannelArguments(opts);
  // Check that the pool domain is not set by default
  auto pool_name = GetIntChannelArgument(args, "cbt-c++/connection-pool-name");
  EXPECT_FALSE(pool_name.has_value());
  // The default must create at least one channel.
  EXPECT_LE(1, opts.get<GrpcNumChannelsOption>());

  auto max_send = GetIntChannelArgument(args, GRPC_ARG_MAX_SEND_MESSAGE_LENGTH);
  ASSERT_TRUE(max_send.has_value());
  EXPECT_EQ(BIGTABLE_CLIENT_DEFAULT_MAX_MESSAGE_LENGTH, max_send.value());
  auto max_recv =
      GetIntChannelArgument(args, GRPC_ARG_MAX_RECEIVE_MESSAGE_LENGTH);
  ASSERT_TRUE(max_recv.has_value());
  EXPECT_EQ(BIGTABLE_CLIENT_DEFAULT_MAX_MESSAGE_LENGTH, max_recv.value());

  // See `kDefaultKeepaliveTime`
  // A value lower than 30s might lead to a "too_many_pings" error
  auto time = GetIntChannelArgument(args, GRPC_ARG_KEEPALIVE_TIME_MS);
  ASSERT_TRUE(time.has_value());
  EXPECT_LE(30000, time.value());

  // See `kDefaultKeepaliveTimeout`
  auto timeout = GetIntChannelArgument(args, GRPC_ARG_KEEPALIVE_TIMEOUT_MS);
  ASSERT_TRUE(timeout.has_value());
  EXPECT_EQ(10000, timeout.value());
}

TEST(OptionsTest, DefaultOptionsDoesNotOverride) {
  auto channel_args = grpc::ChannelArguments();
  channel_args.SetString("test-key-1", "value-1");
  auto opts = DefaultOptions(
      Options{}
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "testdata.googleapis.com")
          .set<::google::cloud::bigtable_internal::AdminEndpointOption>(
              "testadmin.googleapis.com")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "testinstanceadmin.googleapis.com")
          .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
          .set<GrpcTracingOptionsOption>(
              TracingOptions{}.SetOptions("single_line_mode=F"))
          .set<LoggingComponentsOption>({"test-component"})
          .set<GrpcNumChannelsOption>(3)
          .set<GrpcBackgroundThreadPoolSizeOption>(5)
          .set<GrpcChannelArgumentsNativeOption>(channel_args)
          .set<GrpcChannelArgumentsOption>({{"test-key-2", "value-2"}})
          .set<UserAgentProductsOption>({"test-prefix"}));

  EXPECT_EQ("testdata.googleapis.com",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ(
      "testadmin.googleapis.com",
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "testinstanceadmin.googleapis.com",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
  EXPECT_EQ(typeid(grpc::InsecureChannelCredentials()),
            typeid(opts.get<GrpcCredentialOption>()));
  EXPECT_FALSE(opts.get<GrpcTracingOptionsOption>().single_line_mode());
  EXPECT_THAT(opts.get<LoggingComponentsOption>(), Contains("test-component"));
  EXPECT_EQ(3U, opts.get<GrpcNumChannelsOption>());
  EXPECT_EQ(5U, opts.get<GrpcBackgroundThreadPoolSizeOption>());

  auto args = google::cloud::internal::MakeChannelArguments(opts);
  auto key1 = GetStringChannelArgument(args, "test-key-1");
  ASSERT_TRUE(key1.has_value());
  EXPECT_EQ("value-1", key1.value());
  auto key2 = GetStringChannelArgument(args, "test-key-2");
  ASSERT_TRUE(key2.has_value());
  EXPECT_EQ("value-2", key2.value());
  auto s = GetStringChannelArgument(args, GRPC_ARG_PRIMARY_USER_AGENT_STRING);
  ASSERT_TRUE(s.has_value());
  EXPECT_THAT(*s, HasSubstr("test-prefix"));
}

TEST(OptionsTest, EndpointOptionSetsAll) {
  auto options = Options{}.set<EndpointOption>("endpoint-option");
  options = DefaultOptions(std::move(options));
  EXPECT_EQ("endpoint-option", options.get<EndpointOption>());
  EXPECT_EQ(
      "endpoint-option",
      options.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ(
      "endpoint-option",
      options.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "endpoint-option",
      options.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
}

TEST(OptionsTest, EndpointOptionOverridden) {
  auto options =
      Options{}
          .set<EndpointOption>("ignored")
          .set<::google::cloud::bigtable_internal::DataEndpointOption>("data")
          .set<::google::cloud::bigtable_internal::AdminEndpointOption>(
              "table-admin")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "instance-admin");
  options = DefaultOptions(std::move(options));
  EXPECT_EQ(
      "data",
      options.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ(
      "table-admin",
      options.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "instance-admin",
      options.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
}

TEST(OptionsTest, DefaultDataOptionsEndpoint) {
  auto options =
      Options{}
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "data.googleapis.com")
          .set<::google::cloud::bigtable_internal::AdminEndpointOption>(
              "tableadmin.googleapis.com")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "instanceadmin.googleapis.com");
  options = DefaultDataOptions(std::move(options));
  EXPECT_EQ("data.googleapis.com", options.get<EndpointOption>());

  options = Options{}.set<EndpointOption>("data.googleapis.com");
  options = DefaultDataOptions(std::move(options));
  EXPECT_EQ("data.googleapis.com", options.get<EndpointOption>());
}

TEST(OptionsTest, DefaultInstanceAdminOptions) {
  auto options =
      Options{}
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "data.googleapis.com")
          .set<::google::cloud::bigtable_internal::AdminEndpointOption>(
              "tableadmin.googleapis.com")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "instanceadmin.googleapis.com");
  options = DefaultInstanceAdminOptions(std::move(options));
  EXPECT_EQ("instanceadmin.googleapis.com", options.get<EndpointOption>());

  options = Options{}.set<EndpointOption>("instanceadmin.googleapis.com");
  options = DefaultInstanceAdminOptions(std::move(options));
  EXPECT_EQ("instanceadmin.googleapis.com", options.get<EndpointOption>());
}

TEST(OptionsTest, DefaultTableAdminOptions) {
  auto options =
      Options{}
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "data.googleapis.com")
          .set<::google::cloud::bigtable_internal::AdminEndpointOption>(
              "tableadmin.googleapis.com")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "instanceadmin.googleapis.com");
  options = DefaultTableAdminOptions(std::move(options));
  EXPECT_EQ("tableadmin.googleapis.com", options.get<EndpointOption>());

  options = Options{}.set<EndpointOption>("tableadmin.googleapis.com");
  options = DefaultTableAdminOptions(std::move(options));
  EXPECT_EQ("tableadmin.googleapis.com", options.get<EndpointOption>());
}

TEST(OptionsTest, DefaultDataOptionsPolicies) {
  auto options = DefaultDataOptions(Options{});
  EXPECT_TRUE(options.has<bigtable::DataRetryPolicyOption>());
  EXPECT_TRUE(options.has<bigtable::DataBackoffPolicyOption>());
  EXPECT_TRUE(options.has<bigtable::IdempotentMutationPolicyOption>());
}

TEST(OptionsTest, DataUserProjectOption) {
  auto env = ScopedEnvironment("GOOGLE_CLOUD_CPP_USER_PROJECT", std::nullopt);
  auto options =
      DefaultDataOptions(Options{}.set<UserProjectOption>("test-project"));
  EXPECT_EQ(options.get<UserProjectOption>(), "test-project");

  auto env2 = ScopedEnvironment("GOOGLE_CLOUD_CPP_USER_PROJECT", "env-project");
  options =
      DefaultDataOptions(Options{}.set<UserProjectOption>("test-project"));
  EXPECT_EQ(options.get<UserProjectOption>(), "env-project");
}

TEST(OptionsTest, DataOpenTelemetryOption) {
  auto env = ScopedEnvironment("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING", "on");
  auto options = DefaultDataOptions(Options{});
  EXPECT_TRUE(options.get<OpenTelemetryTracingOption>());
}

TEST(OptionsTest, DataAuthorityOption) {
  auto options = DefaultDataOptions(Options{});
  EXPECT_EQ(options.get<AuthorityOption>(), "bigtable.googleapis.com");

  options = DefaultDataOptions(
      Options{}.set<AuthorityOption>("custom-endpoint.googleapis.com"));
  EXPECT_EQ(options.get<AuthorityOption>(), "custom-endpoint.googleapis.com");
}

TEST(OptionsTest, DataEnableServerRetriesOption) {
  auto options = DefaultDataOptions(Options{});
  EXPECT_TRUE(options.get<EnableServerRetriesOption>());

  options = DefaultDataOptions(Options{}.set<EnableServerRetriesOption>(false));
  EXPECT_FALSE(options.get<EnableServerRetriesOption>());
}

TEST(OptionsTest, UniverseDomain) {
  auto options =
      Options{}.set<google::cloud::internal::UniverseDomainOption>("ud.net");

  auto data_options = DefaultDataOptions(options);
  EXPECT_EQ(data_options.get<EndpointOption>(), "bigtable.ud.net");
  EXPECT_EQ(data_options.get<AuthorityOption>(), "bigtable.ud.net");

  EXPECT_EQ(DefaultTableAdminOptions(options).get<EndpointOption>(),
            "bigtableadmin.ud.net");
  EXPECT_EQ(DefaultInstanceAdminOptions(options).get<EndpointOption>(),
            "bigtableadmin.ud.net");
}

TEST(OptionsTest, UniverseDomainEnvVar) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  auto options = Options{}.set<google::cloud::internal::UniverseDomainOption>(
      "ud-option.net");

  auto data_options = DefaultDataOptions(options);
  EXPECT_EQ(data_options.get<EndpointOption>(), "bigtable.ud-env-var.net");
  EXPECT_EQ(data_options.get<AuthorityOption>(), "bigtable.ud-env-var.net");

  EXPECT_EQ(DefaultTableAdminOptions(options).get<EndpointOption>(),
            "bigtableadmin.ud-env-var.net");
  EXPECT_EQ(DefaultInstanceAdminOptions(options).get<EndpointOption>(),
            "bigtableadmin.ud-env-var.net");
}

TEST(OptionsTest, EndpointOptionsOverrideUniverseDomain) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  auto options =
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("ud-option.net")
          .set<EndpointOption>("data-endpoint.googleapis.com")
          .set<AuthorityOption>("data-authority.googleapis.com");
  auto data_options = DefaultDataOptions(options);
  EXPECT_EQ(data_options.get<EndpointOption>(), "data-endpoint.googleapis.com");
  EXPECT_EQ(data_options.get<AuthorityOption>(),
            "data-authority.googleapis.com");
}

TEST(OptionsTest, BigtableEndpointOptionsOverrideUniverseDomain) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  auto options =
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("ud-option.net")
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "data.googleapis.com")
          .set<::google::cloud::bigtable_internal::AdminEndpointOption>(
              "tableadmin.googleapis.com")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "instanceadmin.googleapis.com");

  EXPECT_EQ(DefaultDataOptions(options).get<EndpointOption>(),
            "data.googleapis.com");
  EXPECT_EQ(DefaultTableAdminOptions(options).get<EndpointOption>(),
            "tableadmin.googleapis.com");
  EXPECT_EQ(DefaultInstanceAdminOptions(options).get<EndpointOption>(),
            "instanceadmin.googleapis.com");
}

TEST(OptionsTest, BigtableEndpointEnvVarsOverrideUniverseDomain) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  auto options =
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("ud-option.net")
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "ignored-data.googleapis.com")
          .set<::google::cloud::bigtable_internal::AdminEndpointOption>(
              "ignored-tableadmin.googleapis.com")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "ignored-instanceadmin.googleapis.com")
          .set<EndpointOption>("ignored-endpoint.googleapis.com");

  EXPECT_EQ(DefaultDataOptions(options).get<EndpointOption>(),
            "emulator-host:8000");
  EXPECT_EQ(DefaultTableAdminOptions(options).get<EndpointOption>(),
            "emulator-host:8000");
  EXPECT_EQ(DefaultInstanceAdminOptions(options).get<EndpointOption>(),
            "emulator-host:8000");
}

TEST(OptionsTest, EnableMetrics) {
  Options options;
  options = DefaultOptions(std::move(options));
  EXPECT_TRUE(options.get<EnableMetricsOption>());

  options = Options{}.set<EnableMetricsOption>(true);
  options = DefaultOptions(std::move(options));
  EXPECT_TRUE(options.get<EnableMetricsOption>());

  options = Options{}.set<EnableMetricsOption>(false);
  options = DefaultOptions(std::move(options));
  EXPECT_FALSE(options.get<EnableMetricsOption>());
}

TEST(OptionsTest, MetricsPeriod) {
  Options options;
  options = DefaultOptions(std::move(options));
  EXPECT_EQ(options.get<MetricsPeriodOption>(), std::chrono::seconds(60));

  options.set<MetricsPeriodOption>(std::chrono::seconds(30));
  options = DefaultOptions(std::move(options));
  EXPECT_EQ(options.get<MetricsPeriodOption>(), std::chrono::seconds(30));

  options.set<MetricsPeriodOption>(std::chrono::seconds(3));
  options = DefaultOptions(std::move(options));
  EXPECT_EQ(options.get<MetricsPeriodOption>(), std::chrono::seconds(60));
}

TEST(EndpointEnvTest, EmulatorEnvOnly) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");

  auto opts = DefaultOptions();
  EXPECT_EQ("emulator-host:8000",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ(
      "emulator-host:8000",
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "emulator-host:8000",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
}

TEST(EndpointEnvTest, InstanceEmulatorEnvOnly) {
  ScopedEnvironment instance_emulator("BIGTABLE_INSTANCE_ADMIN_EMULATOR_HOST",
                                      "instance-emulator-host:9000");

  auto opts = DefaultOptions();
  EXPECT_EQ("bigtable.googleapis.com",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ(
      "bigtableadmin.googleapis.com",
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "instance-emulator-host:9000",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
}

TEST(EndpointEnvTest, InstanceEmulatorEnvOverridesOtherEnv) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  ScopedEnvironment instance_emulator("BIGTABLE_INSTANCE_ADMIN_EMULATOR_HOST",
                                      "instance-emulator-host:9000");

  auto opts = DefaultOptions();
  EXPECT_EQ("emulator-host:8000",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ(
      "emulator-host:8000",
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "instance-emulator-host:9000",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
}

TEST(EndpointEnvTest, EmulatorEnvOverridesUserOptions) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");

  auto opts = DefaultOptions(
      Options{}
          .set<EndpointOption>("ignored-any")
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "ignored-data")
          .set<::google::cloud::bigtable_internal::AdminEndpointOption>(
              "ignored-admin")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "ignored-instance-admin"));

  EXPECT_EQ("emulator-host:8000",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ(
      "emulator-host:8000",
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "emulator-host:8000",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
}

TEST(EndpointEnvTest, InstanceEmulatorEnvOverridesUserOption) {
  ScopedEnvironment instance_emulator("BIGTABLE_INSTANCE_ADMIN_EMULATOR_HOST",
                                      "instance-emulator-host:9000");

  auto opts = DefaultOptions(
      Options{}
          .set<EndpointOption>("ignored-any")
          .set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
              "ignored-instance-admin"));

  EXPECT_EQ(
      "instance-emulator-host:9000",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
}

TEST(EndpointEnvTest, EmulatorEnvDefaultsToInsecureCredentials) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");

  auto opts = DefaultOptions();
  EXPECT_EQ(typeid(grpc::InsecureChannelCredentials()),
            typeid(opts.get<GrpcCredentialOption>()));
}

TEST(EndpointEnvTest, UserCredentialsOverrideEmulatorEnv) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");

  auto opts = DefaultOptions(
      Options{}.set<GrpcCredentialOption>(grpc::GoogleDefaultCredentials()));

  EXPECT_EQ(typeid(grpc::GoogleDefaultCredentials()),
            typeid(opts.get<GrpcCredentialOption>()));
}

TEST(EndpointEnvTest, CloudDirectPathEnabled) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                "storage,bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);

  auto opts = DefaultOptions();
  EXPECT_EQ("google-c2p:///bigtable.googleapis.com",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ("bigtable.googleapis.com", opts.get<AuthorityOption>());
  // Admin endpoints are not affected.
  EXPECT_EQ(
      "bigtableadmin.googleapis.com",
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "bigtableadmin.googleapis.com",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
  EXPECT_EQ(DefaultConnectionPoolSize(), opts.get<GrpcNumChannelsOption>());
}

TEST(EndpointEnvTest, BigtableDirectPathEnabled) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "true");

  auto opts = DefaultOptions();
  EXPECT_EQ("google-c2p:///bigtable.googleapis.com",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ("bigtable.googleapis.com", opts.get<AuthorityOption>());
  // Admin endpoints are not affected.
  EXPECT_EQ(
      "bigtableadmin.googleapis.com",
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
  EXPECT_EQ(
      "bigtableadmin.googleapis.com",
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
  EXPECT_EQ(DefaultConnectionPoolSize(), opts.get<GrpcNumChannelsOption>());
}

TEST(EndpointEnvTest, CloudDirectPathNoMatch) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                "bigtable-not,almost-bigtable");

  auto opts = DefaultDataOptions(Options{});
  EXPECT_EQ("bigtable.googleapis.com", opts.get<EndpointOption>());
  EXPECT_EQ("bigtable.googleapis.com", opts.get<AuthorityOption>());
}

TEST(EndpointEnvTest, BigtableDirectPathFalse) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "false");

  auto opts = DefaultDataOptions(Options{});
  EXPECT_EQ("bigtable.googleapis.com", opts.get<EndpointOption>());
  EXPECT_EQ("bigtable.googleapis.com", opts.get<AuthorityOption>());
}

TEST(EndpointEnvTest, UserEndpointsOverrideCloudDirectPath) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const base = Options{}
                           .set<EndpointOption>("custom.endpoint")
                           .set<AuthorityOption>("custom.authority");
  EXPECT_FALSE(IsDirectPath(base));
  Options const opts = DefaultDataOptions(base);
  EXPECT_FALSE(IsDirectPath(opts));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("custom.endpoint"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("custom.endpoint"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("custom.authority"));
}

TEST(EndpointEnvTest, UserEndpointsOverrideBigtableDirectPath) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "true");
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const base = Options{}
                           .set<EndpointOption>("custom.endpoint")
                           .set<AuthorityOption>("custom.authority");
  EXPECT_FALSE(IsDirectPath(base));
  Options const opts = DefaultDataOptions(base);
  EXPECT_FALSE(IsDirectPath(opts));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("custom.endpoint"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("custom.endpoint"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("custom.authority"));
}

TEST(EndpointEnvTest, UserEndpointsOverrideDirectPathModeOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const endpoint_base = Options{}
                                    .set<EndpointOption>("custom.endpoint")
                                    .set<experimental::DirectPathModeOption>(
                                        experimental::DirectPathMode::kEnabled);
  EXPECT_FALSE(IsDirectPath(endpoint_base));
  Options const endpoint_opts = DefaultDataOptions(endpoint_base);
  EXPECT_FALSE(IsDirectPath(endpoint_opts));
  EXPECT_THAT(endpoint_opts.get<EndpointOption>(), Eq("custom.endpoint"));

  Options const data_endpoint_base =
      Options{}
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "custom-data.endpoint")
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled);
  EXPECT_FALSE(IsDirectPath(data_endpoint_base));
  Options const data_endpoint_opts = DefaultDataOptions(data_endpoint_base);
  EXPECT_FALSE(IsDirectPath(data_endpoint_opts));
  EXPECT_THAT(data_endpoint_opts.get<EndpointOption>(),
              Eq("custom-data.endpoint"));
}

TEST(EndpointEnvTest, DirectPathPreservesExplicitAuthorityOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const base = Options{}
                           .set<AuthorityOption>("custom.authority")
                           .set<experimental::DirectPathModeOption>(
                               experimental::DirectPathMode::kEnabled);
  EXPECT_TRUE(IsDirectPath(base));
  Options const opts = DefaultDataOptions(base);
  EXPECT_TRUE(IsDirectPath(opts));
  EXPECT_THAT(opts.get<EndpointOption>(),
              Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("custom.authority"));
}

TEST(EndpointEnvTest, DirectPathDisabledWithEmptyUniverseDomainOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "true");
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const base =
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("")
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled);
  EXPECT_FALSE(IsDirectPathAllowed(base));
  EXPECT_FALSE(IsDirectPath(base));
}

TEST(EndpointEnvTest, IsDirectPathAllowed) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  // Permitted in GDU even when DirectPath is not explicitly enabled.
  EXPECT_TRUE(IsDirectPathAllowed(Options{}));
  EXPECT_FALSE(IsDirectPath(Options{}));
  EXPECT_TRUE(IsDirectPathAllowed(
      Options{}.set<EndpointOption>("google-c2p:///bigtable.googleapis.com")));
  EXPECT_TRUE(IsDirectPathAllowed(
      Options{}.set<::google::cloud::bigtable_internal::DataEndpointOption>(
          "google-c2p:///bigtable.googleapis.com")));

  EXPECT_FALSE(IsDirectPathAllowed(
      Options{}.set<google::cloud::internal::UniverseDomainOption>("ud.net")));
  EXPECT_FALSE(
      IsDirectPathAllowed(Options{}.set<EndpointOption>("custom.tpc.invalid")));
  EXPECT_FALSE(IsDirectPathAllowed(
      Options{}.set<::google::cloud::bigtable_internal::DataEndpointOption>(
          "custom-data.tpc.invalid")));

  {
    ScopedEnvironment emulator_set("BIGTABLE_EMULATOR_HOST", "localhost:8086");
    EXPECT_FALSE(IsDirectPathAllowed(Options{}));
  }
  {
    ScopedEnvironment ud_set("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env.net");
    EXPECT_FALSE(IsDirectPathAllowed(Options{}));
  }
}

TEST(EndpointEnvTest, DirectPathModeOptionEnabled) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);

  auto opts = Options{}.set<experimental::DirectPathModeOption>(
      experimental::DirectPathMode::kEnabled);
  EXPECT_TRUE(IsDirectPath(opts));
  opts = DefaultOptions(opts);
  EXPECT_EQ("google-c2p:///bigtable.googleapis.com",
            opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
  EXPECT_EQ("bigtable.googleapis.com", opts.get<AuthorityOption>());
}

TEST(EndpointEnvTest, DirectPathModeOptionDisabled) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);

  auto opts = Options{}.set<experimental::DirectPathModeOption>(
      experimental::DirectPathMode::kDisabled);
  EXPECT_FALSE(IsDirectPath(opts));
  auto default_opts = DefaultDataOptions(opts);
  EXPECT_EQ("bigtable.googleapis.com", default_opts.get<EndpointOption>());
}

TEST(EndpointEnvTest, DirectPathEnvVarOverridesDirectPathModeOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "false");

  Options const opts = Options{}.set<experimental::DirectPathModeOption>(
      experimental::DirectPathMode::kEnabled);
  EXPECT_FALSE(IsDirectPath(opts));
}

TEST(EndpointEnvTest, CbtDirectPathFalseOverridesCloudDirectPath) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "false");

  Options const opts = Options{}.set<experimental::DirectPathModeOption>(
      experimental::DirectPathMode::kEnabled);
  EXPECT_FALSE(IsDirectPath(opts));
}

TEST(EndpointEnvTest, DirectPathTimeoutDefaults) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  Options const opts = DefaultOptions();
  EXPECT_THAT(opts.get<experimental::DirectPathProbeTimeoutOption>(),
              Eq(DefaultDirectPathProbeTimeout()));
  EXPECT_THAT(opts.get<experimental::DirectPathDiagnosticsTimeoutOption>(),
              Eq(DefaultDirectPathDiagnosticsTimeout()));
  EXPECT_THAT(opts.get<experimental::DirectPathInitializationModeOption>(),
              Eq(DefaultDirectPathInitializationMode()));
}

TEST(EndpointEnvTest, EmulatorOverridesCloudDirectPath) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");

  EXPECT_FALSE(IsDirectPath(Options{}));
  auto opts = DefaultDataOptions(Options{});
  EXPECT_FALSE(IsDirectPath(opts));
  EXPECT_EQ("emulator-host:8000", opts.get<EndpointOption>());
}

TEST(EndpointEnvTest, EmulatorOverridesBigtableDirectPath) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "true");

  EXPECT_FALSE(IsDirectPath(Options{}));
  auto opts = DefaultDataOptions(Options{});
  EXPECT_FALSE(IsDirectPath(opts));
  EXPECT_EQ("emulator-host:8000", opts.get<EndpointOption>());
}

TEST(EndpointEnvTest, EmulatorOverridesDirectPathModeOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);

  Options const base = Options{}.set<experimental::DirectPathModeOption>(
      experimental::DirectPathMode::kEnabled);
  EXPECT_FALSE(IsDirectPath(base));
  Options const opts = DefaultDataOptions(base);
  EXPECT_FALSE(IsDirectPath(opts));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("emulator-host:8000"));
}

TEST(EndpointEnvTest, DirectPathDisabledOutsideGoogleDefaultUniverseOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const base =
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("ud.net")
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled);

  EXPECT_FALSE(IsDirectPath(base));
  EXPECT_THAT(DefaultDirectPathAuthority(base), Eq("bigtable.ud.net"));
  EXPECT_THAT(DefaultDirectPathDataEndpoint(base),
              Eq("google-c2p:///bigtable.ud.net"));

  Options const opts = DefaultDataOptions(base);
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("bigtable.ud.net"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("bigtable.ud.net"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.ud.net"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>(),
      Eq("bigtableadmin.ud.net"));
  EXPECT_THAT(
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(),
      Eq("bigtableadmin.ud.net"));
}

TEST(EndpointEnvTest, DirectPathDisabledOutsideGoogleDefaultUniverseEnvVar) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "true");
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  Options const base =
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("googleapis.com")
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled);
  EXPECT_FALSE(IsDirectPath(base));

  Options const opts = DefaultDataOptions(base);
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("bigtable.ud-env-var.net"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("bigtable.ud-env-var.net"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.ud-env-var.net"));
}

TEST(EndpointEnvTest, DirectPathEnabledInGoogleDefaultUniverseOption) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const base =
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("googleapis.com")
          .set<experimental::DirectPathModeOption>(
              experimental::DirectPathMode::kEnabled);

  EXPECT_TRUE(IsDirectPath(base));
  Options const opts = DefaultDataOptions(base);
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<EndpointOption>(),
              Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.googleapis.com"));
}

TEST(EndpointEnvTest, DirectPathEnabledInGoogleDefaultUniverseEnvVar) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "googleapis.com");

  Options const base =
      Options{}.set<google::cloud::internal::UniverseDomainOption>(
          "ud-option.net");
  EXPECT_TRUE(IsDirectPath(base));

  Options const opts = DefaultDataOptions(base);
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<EndpointOption>(),
              Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.googleapis.com"));
}

TEST(EndpointEnvTest, MakeDirectPathOptionsDefault) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const opts = MakeDirectPathOptions(Options{});
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<EndpointOption>(),
              Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kEnabled));
}

TEST(EndpointEnvTest, MakeDirectPathOptionsUniverseDomain) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const opts = MakeDirectPathOptions(
      Options{}.set<google::cloud::internal::UniverseDomainOption>("ud.net"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("google-c2p:///bigtable.ud.net"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("google-c2p:///bigtable.ud.net"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.ud.net"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kEnabled));
}

TEST(EndpointEnvTest, MakeDirectPathOptionsUniverseDomainEnvVar) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  Options const opts = MakeDirectPathOptions(
      Options{}.set<google::cloud::internal::UniverseDomainOption>(
          "ud-option.net"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("google-c2p:///bigtable.ud-env-var.net"));
  EXPECT_THAT(opts.get<EndpointOption>(),
              Eq("google-c2p:///bigtable.ud-env-var.net"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.ud-env-var.net"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kEnabled));
}

TEST(EndpointEnvTest, MakeCloudPathOptionsDefault) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const opts = MakeCloudPathOptions(MakeDirectPathOptions(Options{}));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kDisabled));
}

TEST(EndpointEnvTest, MakeCloudPathOptionsUniverseDomain) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const dp_opts = MakeDirectPathOptions(
      Options{}.set<google::cloud::internal::UniverseDomainOption>("ud.net"));
  Options const opts = MakeCloudPathOptions(dp_opts);
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("bigtable.ud.net"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("bigtable.ud.net"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.ud.net"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kDisabled));
}

TEST(EndpointEnvTest, MakeCloudPathOptionsUniverseDomainEnvVar) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  Options const opts = MakeCloudPathOptions(
      Options{}.set<google::cloud::internal::UniverseDomainOption>(
          "ud-option.net"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("bigtable.ud-env-var.net"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("bigtable.ud-env-var.net"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.ud-env-var.net"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kDisabled));
}

TEST(EndpointEnvTest, MakeCloudPathOptionsEmulator) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const opts = MakeCloudPathOptions(
      Options{}.set<google::cloud::internal::UniverseDomainOption>("ud.net"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("emulator-host:8000"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("emulator-host:8000"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.ud.net"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kDisabled));
}

TEST(EndpointEnvTest, MakeDirectPathOptionsPreservesExplicitAuthority) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const opts =
      MakeDirectPathOptions(Options{}.set<AuthorityOption>("custom.authority"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<EndpointOption>(),
              Eq("google-c2p:///bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("custom.authority"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kEnabled));
}

TEST(EndpointEnvTest, MakeCloudPathOptionsPreservesExplicitEndpoint) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const opts =
      MakeCloudPathOptions(Options{}
                               .set<EndpointOption>("custom.tpc.endpoint")
                               .set<AuthorityOption>("custom.tpc.authority"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("custom.tpc.endpoint"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("custom.tpc.endpoint"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("custom.tpc.authority"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kDisabled));
}

TEST(EndpointEnvTest, MakeCloudPathOptionsPreservesExplicitDataEndpoint) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const opts = MakeCloudPathOptions(
      Options{}
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "custom-data.tpc.endpoint")
          .set<EndpointOption>("ignored-general.tpc.endpoint"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("custom-data.tpc.endpoint"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("custom-data.tpc.endpoint"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kDisabled));
}

TEST(EndpointEnvTest, MakeCloudPathOptionsPreservesExplicitAuthority) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const dp_opts =
      MakeDirectPathOptions(Options{}.set<AuthorityOption>("custom.authority"));
  Options const opts = MakeCloudPathOptions(dp_opts);
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("bigtable.googleapis.com"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("custom.authority"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kDisabled));
}

TEST(ConnectionRefreshRange, BothUnset) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  auto opts = DefaultOptions();

  // See `kDefaultMinRefreshPeriod`
  EXPECT_LT(secs(15), opts.get<MinConnectionRefreshOption>());
  // See `kDefaultMaxRefreshPeriod`
  EXPECT_GT(mins(4), opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, MinSetAboveMaxDefault) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  auto opts =
      DefaultOptions(Options{}.set<MinConnectionRefreshOption>(mins(10)));

  EXPECT_EQ(mins(10), opts.get<MinConnectionRefreshOption>());
  EXPECT_EQ(mins(10), opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, MaxSetBelowMinDefault) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  auto opts =
      DefaultOptions(Options{}.set<MaxConnectionRefreshOption>(secs(1)));

  EXPECT_EQ(secs(1), opts.get<MinConnectionRefreshOption>());
  EXPECT_EQ(secs(1), opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, BothSetValid) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  auto opts = DefaultOptions(Options{}
                                 .set<MinConnectionRefreshOption>(secs(30))
                                 .set<MaxConnectionRefreshOption>(mins(2)));

  EXPECT_EQ(secs(30), opts.get<MinConnectionRefreshOption>());
  EXPECT_EQ(mins(2), opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, BothSetInvalidUsesMax) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  auto opts = DefaultOptions(Options{}
                                 .set<MinConnectionRefreshOption>(mins(2))
                                 .set<MaxConnectionRefreshOption>(secs(30)));

  EXPECT_EQ(mins(2), opts.get<MinConnectionRefreshOption>());
  EXPECT_EQ(mins(2), opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, DisabledIfEmulator) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  auto opts = DefaultOptions();

  // Zero duration means connection refreshing is disabled.
  EXPECT_EQ(secs(0), opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, DisabledIfMaxZeroWithPositiveMin) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  auto opts = DefaultDataOptions(
      Options{}
          .set<MinConnectionRefreshOption>(std::chrono::milliseconds(1000))
          .set<MaxConnectionRefreshOption>(std::chrono::milliseconds(0)));

  EXPECT_EQ(std::chrono::milliseconds(0),
            opts.get<MinConnectionRefreshOption>());
  EXPECT_EQ(std::chrono::milliseconds(0),
            opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, DisabledIfEmulatorWithPositiveMin) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  auto opts = DefaultDataOptions(Options{}.set<MinConnectionRefreshOption>(
      std::chrono::milliseconds(1000)));

  EXPECT_EQ(std::chrono::milliseconds(0),
            opts.get<MinConnectionRefreshOption>());
  EXPECT_EQ(std::chrono::milliseconds(0),
            opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, EmulatorWithInvertedPositiveRangeUsesMax) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
  Options const opts =
      DefaultOptions(Options{}
                         .set<MinConnectionRefreshOption>(mins(2))
                         .set<MaxConnectionRefreshOption>(secs(30)));

  EXPECT_EQ(mins(2), opts.get<MinConnectionRefreshOption>());
  EXPECT_EQ(mins(2), opts.get<MaxConnectionRefreshOption>());
}

TEST(ConnectionRefreshRange, NegativePeriodsClamped) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  Options const negative_max = DefaultOptions(
      Options{}
          .set<MinConnectionRefreshOption>(secs(30))
          .set<MaxConnectionRefreshOption>(std::chrono::milliseconds(-5)));
  EXPECT_EQ(std::chrono::milliseconds(0),
            negative_max.get<MinConnectionRefreshOption>());
  EXPECT_EQ(std::chrono::milliseconds(0),
            negative_max.get<MaxConnectionRefreshOption>());

  Options const negative_min = DefaultOptions(
      Options{}
          .set<MinConnectionRefreshOption>(std::chrono::milliseconds(-10))
          .set<MaxConnectionRefreshOption>(secs(30)));
  EXPECT_EQ(std::chrono::milliseconds(0),
            negative_min.get<MinConnectionRefreshOption>());
  EXPECT_EQ(secs(30), negative_min.get<MaxConnectionRefreshOption>());
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable
}  // namespace cloud
}  // namespace google

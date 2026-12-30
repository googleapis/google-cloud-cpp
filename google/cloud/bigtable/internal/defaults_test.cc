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
#include "google/cloud/completion_queue.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/credentials.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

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
  EXPECT_FALSE(IsDirectPathAllowed(
      Options{}.set<EndpointOption>("custom.test-ud.invalid")));
  EXPECT_FALSE(IsDirectPathAllowed(
      Options{}.set<::google::cloud::bigtable_internal::DataEndpointOption>(
          "custom-data.test-ud.invalid")));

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

TEST(EndpointEnvTest, DirectPathEnabledInGoogleDefaultUniverseCaseInsensitive) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  ScopedEnvironment ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  for (std::string_view const gdu_variant :
       {"GOOGLEAPIS.COM", "GoogleAPIs.com"}) {
    SCOPED_TRACE("universe_domain=" + std::string(gdu_variant));
    std::string const expected_authority = "bigtable.googleapis.com";
    std::string const expected_endpoint =
        "google-c2p:///bigtable.googleapis.com";

    Options const base =
        Options{}
            .set<google::cloud::internal::UniverseDomainOption>(
                std::string(gdu_variant))
            .set<experimental::DirectPathModeOption>(
                experimental::DirectPathMode::kEnabled);
    EXPECT_TRUE(IsDirectPathAllowed(base));
    EXPECT_TRUE(IsDirectPath(base));
    EXPECT_THAT(DefaultDirectPathAuthority(base), Eq(expected_authority));
    EXPECT_THAT(DefaultDirectPathDataEndpoint(base), Eq(expected_endpoint));

    Options const default_opts = DefaultOptions(base);
    EXPECT_TRUE(IsDirectPath(default_opts));
    EXPECT_THAT(
        default_opts
            .get<::google::cloud::bigtable_internal::DataEndpointOption>(),
        Eq(expected_endpoint));
    EXPECT_THAT(default_opts.get<AuthorityOption>(), Eq(expected_authority));

    Options const data_opts = DefaultDataOptions(base);
    EXPECT_TRUE(IsDirectPath(data_opts));
    EXPECT_THAT(
        data_opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
        Eq(expected_endpoint));
    EXPECT_THAT(data_opts.get<EndpointOption>(), Eq(expected_endpoint));
    EXPECT_THAT(data_opts.get<AuthorityOption>(), Eq(expected_authority));
  }

  // Host matching in `HasCustomEndpoint()` is case-insensitive, while the
  // `google-c2p:///` scheme remains case-sensitive.
  EXPECT_TRUE(IsDirectPathAllowed(
      Options{}.set<EndpointOption>("google-c2p:///bigtable.GOOGLEAPIS.COM")));
  EXPECT_TRUE(IsDirectPathAllowed(
      Options{}.set<::google::cloud::bigtable_internal::DataEndpointOption>(
          "google-c2p:///bigtable.GoogleAPIs.com")));
  EXPECT_FALSE(IsDirectPathAllowed(
      Options{}.set<EndpointOption>("GOOGLE-C2P:///bigtable.googleapis.com")));
  EXPECT_FALSE(IsDirectPathAllowed(
      Options{}.set<::google::cloud::bigtable_internal::DataEndpointOption>(
          "GOOGLE-C2P:///bigtable.googleapis.com")));

  for (std::string_view const non_gdu : {"test-ud.invalid", ""}) {
    SCOPED_TRACE("non_gdu=" + std::string(non_gdu));
    Options const base =
        Options{}
            .set<google::cloud::internal::UniverseDomainOption>(
                std::string(non_gdu))
            .set<experimental::DirectPathModeOption>(
                experimental::DirectPathMode::kEnabled);
    EXPECT_FALSE(IsDirectPathAllowed(base));
    EXPECT_FALSE(IsDirectPath(base));
  }
}

TEST(EndpointEnvTest,
     DirectPathEnabledInGoogleDefaultUniverseEnvVarCaseInsensitive) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);

  for (std::string_view const gdu_variant :
       {"GOOGLEAPIS.COM", "GoogleAPIs.com"}) {
    SCOPED_TRACE("env_universe_domain=" + std::string(gdu_variant));
    ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                         std::string(gdu_variant));
    std::string const expected_authority = "bigtable.googleapis.com";
    std::string const expected_endpoint =
        "google-c2p:///bigtable.googleapis.com";

    Options const base =
        Options{}.set<google::cloud::internal::UniverseDomainOption>(
            "test-ud.invalid");
    EXPECT_TRUE(IsDirectPathAllowed(base));
    EXPECT_TRUE(IsDirectPath(base));
    EXPECT_THAT(DefaultDirectPathAuthority(base), Eq(expected_authority));
    EXPECT_THAT(DefaultDirectPathDataEndpoint(base), Eq(expected_endpoint));

    Options const opts = DefaultDataOptions(base);
    EXPECT_TRUE(IsDirectPath(opts));
    EXPECT_THAT(
        opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
        Eq(expected_endpoint));
    EXPECT_THAT(opts.get<EndpointOption>(), Eq(expected_endpoint));
    EXPECT_THAT(opts.get<AuthorityOption>(), Eq(expected_authority));
  }

  {
    ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.invalid");
    Options const base =
        Options{}.set<google::cloud::internal::UniverseDomainOption>(
            "GOOGLEAPIS.COM");
    EXPECT_FALSE(IsDirectPathAllowed(base));
    EXPECT_FALSE(IsDirectPath(base));
  }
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

  Options const opts = MakeCloudPathOptions(
      Options{}
          .set<EndpointOption>("custom.test-ud.endpoint")
          .set<AuthorityOption>("custom.test-ud.authority"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("custom.test-ud.endpoint"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("custom.test-ud.endpoint"));
  EXPECT_THAT(opts.get<AuthorityOption>(), Eq("custom.test-ud.authority"));
  EXPECT_THAT(opts.get<experimental::DirectPathModeOption>(),
              Eq(experimental::DirectPathMode::kDisabled));
}

TEST(EndpointEnvTest, MakeCloudPathOptionsPreservesExplicitDataEndpoint) {
  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options const opts = MakeCloudPathOptions(
      Options{}
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "custom-data.test-ud.endpoint")
          .set<EndpointOption>("ignored-general.test-ud.endpoint"));
  EXPECT_THAT(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>(),
      Eq("custom-data.test-ud.endpoint"));
  EXPECT_THAT(opts.get<EndpointOption>(), Eq("custom-data.test-ud.endpoint"));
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

TEST(ClientConfigurationPollingDefaults, EnabledByDefaultDisabledIfEmulator) {
  {
    ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
    Options opts = DefaultDataOptions({});
    EXPECT_TRUE(
        opts.get<experimental::EnableClientConfigurationPollingOption>());
  }
  {
    ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "emulator-host:8000");
    Options opts = DefaultDataOptions({});
    EXPECT_FALSE(
        opts.get<experimental::EnableClientConfigurationPollingOption>());
  }
  {
    ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
    Options opts = DefaultDataOptions(
        Options{}.set<experimental::EnableClientConfigurationPollingOption>(
            false));
    EXPECT_FALSE(
        opts.get<experimental::EnableClientConfigurationPollingOption>());
  }
}

TEST(OptionsTest, DefaultDataOptionsDefaultCredentials) {
  {
    ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
    Options const opts = DefaultDataOptions(Options{});
    ASSERT_TRUE(opts.has<UnifiedCredentialsOption>());
    EXPECT_FALSE(opts.has<GrpcCredentialOption>());
    testing_util::TestCredentialsVisitor visitor;
    google::cloud::internal::CredentialsVisitor::dispatch(
        *opts.get<UnifiedCredentialsOption>(), visitor);
    EXPECT_THAT(visitor.name, Eq("GoogleDefaultCredentialsConfig"));
  }
  {
    ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", "localhost:8086");
    Options const opts = DefaultDataOptions(Options{});
    ASSERT_TRUE(opts.has<UnifiedCredentialsOption>());
    EXPECT_FALSE(opts.has<GrpcCredentialOption>());
    testing_util::TestCredentialsVisitor visitor;
    google::cloud::internal::CredentialsVisitor::dispatch(
        *opts.get<UnifiedCredentialsOption>(), visitor);
    EXPECT_THAT(visitor.name, Eq("InsecureCredentialsConfig"));
  }
  {
    ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
    std::shared_ptr<grpc::ChannelCredentials> const creds =
        grpc::InsecureChannelCredentials();
    Options const opts =
        DefaultDataOptions(Options{}.set<GrpcCredentialOption>(creds));
    EXPECT_FALSE(opts.has<UnifiedCredentialsOption>());
    EXPECT_THAT(opts.get<GrpcCredentialOption>(), Eq(creds));
  }
}

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
class ScopedTempJsonFile {
 public:
  explicit ScopedTempJsonFile(std::string const& contents)
      : path_(CreateRandomPath()) {
    std::ofstream os(path_);
    os << contents;
  }

  ~ScopedTempJsonFile() { (void)std::remove(path_.c_str()); }

  std::string const& path() const { return path_; }

 private:
  static std::string CreateRandomPath() {
    static auto generator = google::cloud::internal::MakeDefaultPRNG();
    return google::cloud::internal::PathAppend(
        ::testing::TempDir(),
        "bigtable-defaults-test-" +
            google::cloud::internal::Sample(
                generator, 8, "abcdefghijklmnopqrstuvwxyz0123456789") +
            ".json");
  }

  std::string path_;
};

std::shared_ptr<Credentials> TestAccessTokenCredentials() {
  return MakeAccessTokenCredentials(
      "test-only-invalid",
      std::chrono::system_clock::now() + std::chrono::minutes(15));
}

constexpr char kGduServiceAccountJson[] = R"json({
  "type": "service_account",
  "project_id": "test-only-project",
  "private_key_id": "test-only-key-id",
  "private_key": "test-only-key",
  "client_email": "sa@test-only-project.iam.gserviceaccount.com",
  "client_id": "test-only-client-id",
  "auth_uri": "https://accounts.google.com/o/oauth2/auth",
  "token_uri": "https://accounts.google.com/o/oauth2/token"
})json";

constexpr char kNonDefaultUniverseServiceAccountJson[] = R"json({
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

class BigtableMetricsExportOptionsTest : public ::testing::Test {
 private:
  ScopedEnvironment emulator_{"BIGTABLE_EMULATOR_HOST", std::nullopt};
  ScopedEnvironment universe_domain_{"GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt};
  ScopedEnvironment metric_endpoint_{"GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                     std::nullopt};
  ScopedEnvironment testing_collector_{
      "GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", std::nullopt};
  ScopedEnvironment direct_path_{"GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                 std::nullopt};
  ScopedEnvironment cbt_direct_path_{"CBT_ENABLE_DIRECTPATH", std::nullopt};
  ScopedEnvironment adc_{"GOOGLE_APPLICATION_CREDENTIALS", std::nullopt};
  ScopedEnvironment home_{"HOME", std::nullopt};
  ScopedEnvironment appdata_{"APPDATA", std::nullopt};
};

TEST_F(BigtableMetricsExportOptionsTest, DetectMetricsExportModeGduEndpoints) {
  for (std::string_view const endpoint : {
           "bigtable.googleapis.com",
           "bigtable.googleapis.com:443",
           "google-c2p:///bigtable.googleapis.com",
           "private.googleapis.com",
           "restricted.googleapis.com",
           "bigtable-psc.p.googleapis.com",
       }) {
    SCOPED_TRACE("endpoint=" + std::string(endpoint));
    Options const opts = DefaultDataOptions(
        Options{}
            .set<EndpointOption>(std::string(endpoint))
            .set<UnifiedCredentialsOption>(TestAccessTokenCredentials()));
    EXPECT_THAT(DetectMetricsExportMode(opts),
                Eq(MetricsExportMode::kWithoutHostResource));
  }

  // Host-based credentials (metadata server / GCE) enable host resource
  // detection.
  Options const default_gdu = DefaultDataOptions(Options{});
  EXPECT_THAT(DetectMetricsExportMode(default_gdu),
              Eq(MetricsExportMode::kWithHostResource));
  Options const gce_gdu = DefaultDataOptions(
      Options{}.set<UnifiedCredentialsOption>(MakeComputeEngineCredentials()));
  EXPECT_THAT(DetectMetricsExportMode(gce_gdu),
              Eq(MetricsExportMode::kWithHostResource));
}

TEST_F(
    BigtableMetricsExportOptionsTest,
    DetectMetricsExportModeRejectsNonDefaultUniverseEndpointWithoutUniverseDomain) {
  for (std::string_view const endpoint : {
           "bigtable.test-ud.invalid",
           "bigtable.test-ud.invalid:443",
           "bigtable-psc.internal:443",
           "10.0.0.1:443",
           "bigtable.notgoogleapis.com",
       }) {
    SCOPED_TRACE("endpoint=" + std::string(endpoint));
    Options const unified = DefaultDataOptions(
        Options{}
            .set<EndpointOption>(std::string(endpoint))
            .set<UnifiedCredentialsOption>(MakeServiceAccountCredentials(
                kNonDefaultUniverseServiceAccountJson)));
    EXPECT_THAT(DetectMetricsExportMode(unified),
                Eq(MetricsExportMode::kDisabled));

    Options const grpc_creds = DefaultDataOptions(
        Options{}
            .set<EndpointOption>(std::string(endpoint))
            .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials()));
    EXPECT_THAT(DetectMetricsExportMode(grpc_creds),
                Eq(MetricsExportMode::kDisabled));

    Options const default_creds = DefaultDataOptions(
        Options{}.set<EndpointOption>(std::string(endpoint)));
    EXPECT_THAT(DetectMetricsExportMode(default_creds),
                Eq(MetricsExportMode::kDisabled));
  }

  // Also reject DataEndpointOption-only non-default universe endpoints even if
  // called directly.
  Options const data_endpoint_only =
      Options{}
          .set<::google::cloud::bigtable_internal::DataEndpointOption>(
              "bigtable.test-ud.invalid")
          .set<UnifiedCredentialsOption>(TestAccessTokenCredentials());
  EXPECT_THAT(DetectMetricsExportMode(data_endpoint_only),
              Eq(MetricsExportMode::kDisabled));
}

TEST_F(BigtableMetricsExportOptionsTest,
       DetectMetricsExportModeIgnoresMetricEndpointAndCollectorEnvVars) {
  ScopedEnvironment const metric_endpoint(
      "GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT", "localhost:12345");
  ScopedEnvironment const testing_collector(
      "GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR", "1");

  Options const non_default_without_ud = DefaultDataOptions(
      Options{}
          .set<EndpointOption>("bigtable.test-ud.invalid")
          .set<UnifiedCredentialsOption>(TestAccessTokenCredentials()));
  EXPECT_THAT(DetectMetricsExportMode(non_default_without_ud),
              Eq(MetricsExportMode::kDisabled));

  Options const gdu_valid = DefaultDataOptions(
      Options{}.set<UnifiedCredentialsOption>(TestAccessTokenCredentials()));
  EXPECT_THAT(DetectMetricsExportMode(gdu_valid),
              Eq(MetricsExportMode::kWithoutHostResource));
}

TEST_F(BigtableMetricsExportOptionsTest,
       DetectMetricsExportModeAllowsProperlyConfiguredNonDefaultUniverse) {
  Options const via_option = DefaultDataOptions(
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("test-ud.invalid")
          .set<UnifiedCredentialsOption>(MakeServiceAccountCredentials(
              kNonDefaultUniverseServiceAccountJson)));
  EXPECT_THAT(DetectMetricsExportMode(via_option),
              Eq(MetricsExportMode::kWithoutHostResource));

  Options const via_private_vip = DefaultDataOptions(
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("test-ud.invalid")
          .set<EndpointOption>("private.test-ud.invalid")
          .set<UnifiedCredentialsOption>(MakeServiceAccountCredentials(
              kNonDefaultUniverseServiceAccountJson)));
  EXPECT_THAT(DetectMetricsExportMode(via_private_vip),
              Eq(MetricsExportMode::kWithoutHostResource));

  ScopedEnvironment const ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.invalid");
  Options const via_env = DefaultDataOptions(
      Options{}.set<UnifiedCredentialsOption>(MakeServiceAccountCredentials(
          kNonDefaultUniverseServiceAccountJson)));
  EXPECT_THAT(DetectMetricsExportMode(via_env),
              Eq(MetricsExportMode::kWithoutHostResource));
}

TEST_F(BigtableMetricsExportOptionsTest,
       DetectMetricsExportModeRejectsCredentialUniverseMismatchAndUnsupported) {
  // Non-default universe service account against default GDU endpoint.
  Options const non_default_sa_in_gdu = DefaultDataOptions(
      Options{}.set<UnifiedCredentialsOption>(MakeServiceAccountCredentials(
          kNonDefaultUniverseServiceAccountJson)));
  EXPECT_THAT(DetectMetricsExportMode(non_default_sa_in_gdu),
              Eq(MetricsExportMode::kDisabled));

  // GDU service account against non-default universe.
  Options const gdu_sa_in_non_default = DefaultDataOptions(
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("test-ud.invalid")
          .set<UnifiedCredentialsOption>(
              MakeServiceAccountCredentials(kGduServiceAccountJson)));
  EXPECT_THAT(DetectMetricsExportMode(gdu_sa_in_non_default),
              Eq(MetricsExportMode::kDisabled));

  // Non-default universe ADC file with default DataConnection credentials.
  {
    ScopedTempJsonFile const adc_file(kNonDefaultUniverseServiceAccountJson);
    ScopedEnvironment const adc("GOOGLE_APPLICATION_CREDENTIALS",
                                adc_file.path());
    Options const default_gdu = DefaultDataOptions(Options{});
    EXPECT_THAT(DetectMetricsExportMode(default_gdu),
                Eq(MetricsExportMode::kDisabled));

    Options const matching_non_default = DefaultDataOptions(
        Options{}.set<google::cloud::internal::UniverseDomainOption>(
            "test-ud.invalid"));
    EXPECT_THAT(DetectMetricsExportMode(matching_non_default),
                Eq(MetricsExportMode::kWithoutHostResource));
  }

  // Empty universe domain fails closed.
  Options const empty_ud = DefaultDataOptions(
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("")
          .set<UnifiedCredentialsOption>(TestAccessTokenCredentials()));
  EXPECT_THAT(DetectMetricsExportMode(empty_ud),
              Eq(MetricsExportMode::kDisabled));

  // Emulator fails closed.
  {
    ScopedEnvironment const emulator("BIGTABLE_EMULATOR_HOST",
                                     "localhost:8086");
    Options const emu_opts = DefaultDataOptions(Options{});
    EXPECT_THAT(DetectMetricsExportMode(emu_opts),
                Eq(MetricsExportMode::kDisabled));
  }

  // Insecure, API key, GDCH, error, and invalid JSON credentials fail closed.
  for (std::shared_ptr<Credentials> const& creds : {
           MakeInsecureCredentials(),
           MakeApiKeyCredentials("test-key"),
           MakeGDCHServiceAccountCredentials("{}"),
           google::cloud::internal::MakeErrorCredentials(
               Status(StatusCode::kPermissionDenied, "test-only")),
           MakeServiceAccountCredentials("not-json"),
       }) {
    Options const opts =
        DefaultDataOptions(Options{}.set<UnifiedCredentialsOption>(creds));
    EXPECT_THAT(DetectMetricsExportMode(opts),
                Eq(MetricsExportMode::kDisabled));
  }
}

TEST_F(BigtableMetricsExportOptionsTest,
       MetricsExporterConnectionOptionsAllowlistsAndHandlesVips) {
  std::shared_ptr<Credentials> const unified = TestAccessTokenCredentials();
  std::shared_ptr<grpc::ChannelCredentials> const channel =
      grpc::InsecureChannelCredentials();
  Options const client_opts = DefaultDataOptions(
      Options{}
          .set<UnifiedCredentialsOption>(unified)
          .set<GrpcCredentialOption>(channel)
          .set<CARootsFilePathOption>("/test-only/ca.pem")
          .set<ProxyOption>(
              ProxyConfig().set_hostname("proxy.example.com").set_port("3128"))
          .set<google::cloud::internal::UniverseDomainOption>("test-ud.invalid")
          .set<AuthorityOption>("bigtable.test-ud.invalid")
          .set<UserProjectOption>("test-user-project")
          .set<CustomHeadersOption>({{"x-test", "value"}})
          .set<GrpcChannelArgumentsOption>({{"test-arg", "value"}})
          .set<GrpcNumChannelsOption>(12)
          .set<AppProfileIdOption>("my-profile"));

  Options const actual = MetricsExporterConnectionOptions(client_opts);
  EXPECT_THAT(actual.get<UnifiedCredentialsOption>(), Eq(unified));
  EXPECT_THAT(actual.get<GrpcCredentialOption>(), Eq(channel));
  EXPECT_THAT(actual.get<CARootsFilePathOption>(), Eq("/test-only/ca.pem"));
  EXPECT_THAT(actual.get<ProxyOption>().hostname(), Eq("proxy.example.com"));
  EXPECT_THAT(actual.get<ProxyOption>().port(), Eq("3128"));
  EXPECT_THAT(actual.get<google::cloud::internal::UniverseDomainOption>(),
              Eq("test-ud.invalid"));

  EXPECT_FALSE(actual.has<EndpointOption>());
  EXPECT_FALSE(actual.has<AuthorityOption>());
  EXPECT_FALSE(actual.has<UserProjectOption>());
  EXPECT_FALSE(actual.has<CustomHeadersOption>());
  EXPECT_FALSE(actual.has<GrpcChannelArgumentsOption>());
  EXPECT_FALSE(actual.has<GrpcNumChannelsOption>());
  EXPECT_FALSE(actual.has<AppProfileIdOption>());
  EXPECT_FALSE(
      actual.has<::google::cloud::bigtable_internal::DataEndpointOption>());

  Options const private_vip = MetricsExporterConnectionOptions(
      DefaultDataOptions(Options{}.set<EndpointOption>(
          "google-c2p:///private.googleapis.com")));
  EXPECT_THAT(private_vip.get<EndpointOption>(), Eq("private.googleapis.com"));

  Options const restricted_vip =
      MetricsExporterConnectionOptions(DefaultDataOptions(
          Options{}
              .set<google::cloud::internal::UniverseDomainOption>(
                  "test-ud.invalid")
              .set<EndpointOption>("restricted.test-ud.invalid:443")));
  EXPECT_THAT(restricted_vip.get<EndpointOption>(),
              Eq("restricted.test-ud.invalid"));
  EXPECT_THAT(
      restricted_vip.get<google::cloud::internal::UniverseDomainOption>(),
      Eq("test-ud.invalid"));

  // DataEndpointOption fallback works symmetrically when EndpointOption is
  // unset.
  Options const data_endpoint_vip = MetricsExporterConnectionOptions(
      Options{}.set<::google::cloud::bigtable_internal::DataEndpointOption>(
          "private.googleapis.com:443"));
  EXPECT_THAT(data_endpoint_vip.get<EndpointOption>(),
              Eq("private.googleapis.com"));
}

TEST_F(BigtableMetricsExportOptionsTest,
       MetricsExporterConnectionOptionsTestingCollectorOverridesCreds) {
  ScopedEnvironment const collector("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR",
                                    "1");
  Options const client_opts =
      Options{}
          .set<UnifiedCredentialsOption>(TestAccessTokenCredentials())
          .set<GrpcCredentialOption>(grpc::GoogleDefaultCredentials());

  Options const actual = MetricsExporterConnectionOptions(client_opts);
  ASSERT_TRUE(actual.has<UnifiedCredentialsOption>());
  EXPECT_FALSE(actual.has<GrpcCredentialOption>());
  testing_util::TestCredentialsVisitor visitor;
  google::cloud::internal::CredentialsVisitor::dispatch(
      *actual.get<UnifiedCredentialsOption>(), visitor);
  EXPECT_THAT(visitor.name, Eq("InsecureCredentialsConfig"));
}
#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

TEST(SessionsEnvTest, DefaultDisabledAndOptionAndEnvPrecedence) {
  ScopedEnvironment env_cpp("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS",
                            std::nullopt);
  ScopedEnvironment env_cbt("CBT_ENABLE_SESSIONS", std::nullopt);

  Options const default_opts = DefaultDataOptions(Options{});
  EXPECT_FALSE(default_opts.get<experimental::EnableSessionsOption>());

  Options const explicit_true = DefaultDataOptions(
      Options{}.set<experimental::EnableSessionsOption>(true));
  EXPECT_TRUE(explicit_true.get<experimental::EnableSessionsOption>());

  {
    ScopedEnvironment enable_env("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS",
                                 "true");
    Options const from_env = DefaultDataOptions(Options{});
    EXPECT_TRUE(from_env.get<experimental::EnableSessionsOption>());

    Options const override_false = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(false));
    EXPECT_TRUE(override_false.get<experimental::EnableSessionsOption>());
  }

  {
    ScopedEnvironment enable_one("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS",
                                 "1");
    Options const from_one = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(false));
    EXPECT_TRUE(from_one.get<experimental::EnableSessionsOption>());
  }

  {
    ScopedEnvironment disable_env("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS",
                                  "false");
    Options const forced_off = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(true));
    EXPECT_FALSE(forced_off.get<experimental::EnableSessionsOption>());
  }

  {
    ScopedEnvironment disable_zero("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS",
                                   "0");
    Options const forced_off = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(true));
    EXPECT_FALSE(forced_off.get<experimental::EnableSessionsOption>());
  }

  {
    ScopedEnvironment enable_cbt("CBT_ENABLE_SESSIONS", "true");
    Options const override_false = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(false));
    EXPECT_TRUE(override_false.get<experimental::EnableSessionsOption>());
  }

  {
    ScopedEnvironment enable_cbt_one("CBT_ENABLE_SESSIONS", "1");
    Options const override_false = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(false));
    EXPECT_TRUE(override_false.get<experimental::EnableSessionsOption>());
  }

  {
    ScopedEnvironment disable_cbt("CBT_ENABLE_SESSIONS", "false");
    Options const forced_off = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(true));
    EXPECT_FALSE(forced_off.get<experimental::EnableSessionsOption>());
  }

  {
    ScopedEnvironment disable_cbt_zero("CBT_ENABLE_SESSIONS", "0");
    Options const forced_off = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(true));
    EXPECT_FALSE(forced_off.get<experimental::EnableSessionsOption>());
  }

  // GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS takes precedence over
  // CBT_ENABLE_SESSIONS in both directions.
  {
    ScopedEnvironment primary("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS",
                              "false");
    ScopedEnvironment secondary("CBT_ENABLE_SESSIONS", "true");
    Options const actual = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(true));
    EXPECT_FALSE(actual.get<experimental::EnableSessionsOption>());
  }

  {
    ScopedEnvironment primary("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS", "1");
    ScopedEnvironment secondary("CBT_ENABLE_SESSIONS", "0");
    Options const actual = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(false));
    EXPECT_TRUE(actual.get<experimental::EnableSessionsOption>());
  }

  // Empty values fall through silently without logging a warning.
  {
    testing_util::ScopedLog log;
    ScopedEnvironment empty_primary("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS",
                                    "");
    ScopedEnvironment empty_secondary("CBT_ENABLE_SESSIONS", "");
    Options const actual = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(true));
    EXPECT_TRUE(actual.get<experimental::EnableSessionsOption>());
    EXPECT_TRUE(log.ExtractLines().empty());
  }

  // Non-empty unrecognized (including wrong-case) values log a warning and
  // fall through to the next source.
  {
    testing_util::ScopedLog log;
    ScopedEnvironment invalid_primary(
        "GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS", "TRUE");
    ScopedEnvironment valid_secondary("CBT_ENABLE_SESSIONS", "1");
    Options const actual = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(false));
    EXPECT_TRUE(actual.get<experimental::EnableSessionsOption>());
    EXPECT_THAT(log.ExtractLines(),
                Contains(HasSubstr(
                    "GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS=\"TRUE\"")));
  }

  {
    testing_util::ScopedLog log;
    ScopedEnvironment invalid_primary(
        "GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS", "yes");
    ScopedEnvironment invalid_secondary("CBT_ENABLE_SESSIONS", "NO");
    Options const actual = DefaultDataOptions(
        Options{}.set<experimental::EnableSessionsOption>(true));
    EXPECT_TRUE(actual.get<experimental::EnableSessionsOption>());
    std::vector<std::string> const lines = log.ExtractLines();
    EXPECT_THAT(lines,
                Contains(HasSubstr(
                    "GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS=\"yes\"")));
    EXPECT_THAT(lines, Contains(HasSubstr("CBT_ENABLE_SESSIONS=\"NO\"")));
  }
}

TEST(SessionsEnvTest, DefaultBackgroundThreadPoolSizeWhenEnabled) {
  ScopedEnvironment env_cpp("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS",
                            std::nullopt);
  ScopedEnvironment env_cbt("CBT_ENABLE_SESSIONS", std::nullopt);

  Options const disabled = DefaultDataOptions(Options{});
  EXPECT_FALSE(disabled.get<experimental::EnableSessionsOption>());
  EXPECT_FALSE(disabled.has<GrpcBackgroundThreadPoolSizeOption>());

  Options const enabled = DefaultDataOptions(
      Options{}.set<experimental::EnableSessionsOption>(true));
  ASSERT_TRUE(enabled.has<GrpcBackgroundThreadPoolSizeOption>());
  EXPECT_GE(enabled.get<GrpcBackgroundThreadPoolSizeOption>(), 4U);
  EXPECT_LE(enabled.get<GrpcBackgroundThreadPoolSizeOption>(), 8U);

  Options const explicit_size =
      DefaultDataOptions(Options{}
                             .set<experimental::EnableSessionsOption>(true)
                             .set<GrpcBackgroundThreadPoolSizeOption>(12));
  EXPECT_EQ(explicit_size.get<GrpcBackgroundThreadPoolSizeOption>(), 12U);

  Options const explicit_cq = DefaultDataOptions(
      Options{}
          .set<experimental::EnableSessionsOption>(true)
          .set<GrpcCompletionQueueOption>(CompletionQueue{}));
  EXPECT_FALSE(explicit_cq.has<GrpcBackgroundThreadPoolSizeOption>());

  Options const explicit_factory = DefaultDataOptions(
      Options{}
          .set<experimental::EnableSessionsOption>(true)
          .set<GrpcBackgroundThreadsFactoryOption>(
              google::cloud::internal::MakeBackgroundThreadsFactory()));
  EXPECT_FALSE(explicit_factory.has<GrpcBackgroundThreadPoolSizeOption>());
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable
}  // namespace cloud
}  // namespace google

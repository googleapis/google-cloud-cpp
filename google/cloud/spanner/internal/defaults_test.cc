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
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/spanner/internal/defaults.h"
#include "google/cloud/spanner/internal/session_pool.h"
#include "google/cloud/spanner/options.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/compiler_info.h"
#include "google/cloud/testing_util/credentials.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include <gmock/gmock.h>

namespace google {
namespace cloud {
namespace spanner {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::TestCredentialsVisitor;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Optional;
using ::testing::StartsWith;

// Returns a matcher that will match our user-agent string. This is a lambda so
// we don't have to spell the exact gMock matcher type being returned.
auto gcloud_user_agent_matcher = [] {
  return AllOf(StartsWith("gl-cpp/" + VersionString()),
               HasSubstr(google::cloud::internal::CompilerId()),
               HasSubstr(google::cloud::internal::CompilerVersion()),
               HasSubstr(google::cloud::internal::CompilerFeatures()));
};

TEST(Options, Defaults) {
  testing_util::ScopedEnvironment endpoint_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT", std::nullopt);
  testing_util::ScopedEnvironment authority_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_AUTHORITY", std::nullopt);
  testing_util::ScopedEnvironment tracing_components_env(
      "GOOGLE_CLOUD_CPP_ENABLE_TRACING", std::nullopt);
  testing_util::ScopedEnvironment tracing_options_env(
      "GOOGLE_CLOUD_CPP_TRACING_OPTIONS", std::nullopt);
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               std::nullopt);
  testing_util::ScopedEnvironment user_project_env(
      "GOOGLE_CLOUD_CPP_USER_PROJECT", std::nullopt);
  testing_util::ScopedEnvironment route_to_leader_env(
      "GOOGLE_CLOUD_CPP_SPANNER_ROUTE_TO_LEADER", std::nullopt);
  testing_util::ScopedEnvironment disable_metrics_env(
      "SPANNER_DISABLE_BUILTIN_METRICS", std::nullopt);
  testing_util::ScopedEnvironment disable_afe_env(
      "SPANNER_DISABLE_AFE_SERVER_TIMING", std::nullopt);
  testing_util::ScopedEnvironment monitoring_host_env("SPANNER_MONITORING_HOST",
                                                      std::nullopt);
  auto opts = spanner_internal::DefaultOptions();

  EXPECT_EQ(opts.get<EndpointOption>(), "spanner.googleapis.com");
  EXPECT_EQ(opts.get<AuthorityOption>(), "spanner.googleapis.com");
  EXPECT_TRUE(opts.has<UnifiedCredentialsOption>());
  EXPECT_EQ(opts.get<GrpcNumChannelsOption>(), 4);
  EXPECT_THAT(opts.get<LoggingComponentsOption>(), IsEmpty());
  EXPECT_EQ(opts.get<GrpcTracingOptionsOption>(), TracingOptions{});
  EXPECT_THAT(opts.get<UserAgentProductsOption>(),
              ElementsAre(gcloud_user_agent_matcher()));
  EXPECT_FALSE(opts.has<UserProjectOption>());

  EXPECT_EQ(25 * opts.get<GrpcNumChannelsOption>(),
            opts.get<SessionPoolMinSessionsOption>());
  EXPECT_EQ(100, opts.get<SessionPoolMaxSessionsPerChannelOption>());
  EXPECT_EQ(0, opts.get<SessionPoolMaxIdleSessionsOption>());
  EXPECT_EQ(ActionOnExhaustion::kBlock,
            opts.get<SessionPoolActionOnExhaustionOption>());
  EXPECT_EQ(std::chrono::minutes(55),
            opts.get<SessionPoolKeepAliveIntervalOption>());

  EXPECT_TRUE(opts.has<SpannerRetryPolicyOption>());
  EXPECT_TRUE(opts.has<SpannerBackoffPolicyOption>());
  EXPECT_TRUE(opts.has<spanner_internal::SessionPoolClockOption>());

  EXPECT_FALSE(opts.has<spanner::RouteToLeaderOption>());

  EXPECT_TRUE(opts.get<experimental::EnableMetricsOption>());
  experimental::MetricsConfiguration const& metrics_config =
      opts.get<experimental::MetricsConfigurationOption>();
  EXPECT_THAT(metrics_config.export_period, Optional(std::chrono::seconds(60)));
  EXPECT_THAT(metrics_config.afe_server_timing,
              Optional(experimental::AfeServerTiming::kEnabled));
  EXPECT_THAT(metrics_config.monitoring_endpoint, Eq(std::nullopt));
}

TEST(Options, AdminDefaults) {
  testing_util::ScopedEnvironment endpoint_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT", std::nullopt);
  testing_util::ScopedEnvironment authority_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_AUTHORITY", std::nullopt);
  testing_util::ScopedEnvironment tracing_components_env(
      "GOOGLE_CLOUD_CPP_ENABLE_TRACING", std::nullopt);
  testing_util::ScopedEnvironment tracing_options_env(
      "GOOGLE_CLOUD_CPP_TRACING_OPTIONS", std::nullopt);
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               std::nullopt);
  testing_util::ScopedEnvironment user_project_env(
      "GOOGLE_CLOUD_CPP_USER_PROJECT", std::nullopt);
  auto opts = spanner_internal::DefaultAdminOptions();

  EXPECT_EQ(opts.get<EndpointOption>(), "spanner.googleapis.com");
  EXPECT_EQ(opts.get<AuthorityOption>(), "spanner.googleapis.com");
  // In Google's testing environment `expected` can be `nullptr`, we just want
  // to verify that both are `nullptr` or neither is `nullptr`.
  auto const expected = grpc::GoogleDefaultCredentials();
  EXPECT_EQ(!!opts.get<GrpcCredentialOption>(), !!expected);
  EXPECT_EQ(opts.get<GrpcNumChannelsOption>(), 4);
  EXPECT_THAT(opts.get<LoggingComponentsOption>(), IsEmpty());
  EXPECT_EQ(opts.get<GrpcTracingOptionsOption>(), TracingOptions{});
  EXPECT_THAT(opts.get<UserAgentProductsOption>(),
              ElementsAre(gcloud_user_agent_matcher()));
  EXPECT_FALSE(opts.has<UserProjectOption>());

  EXPECT_TRUE(opts.has<SpannerRetryPolicyOption>());
  EXPECT_TRUE(opts.has<SpannerBackoffPolicyOption>());
  EXPECT_TRUE(opts.has<SpannerPollingPolicyOption>());

  // Admin connections don't use a session pool, so these should not be set.
  EXPECT_FALSE(opts.has<SessionPoolMinSessionsOption>());
  EXPECT_FALSE(opts.has<SessionPoolMaxSessionsPerChannelOption>());
  EXPECT_FALSE(opts.has<SessionPoolMaxIdleSessionsOption>());
  EXPECT_FALSE(opts.has<SessionPoolActionOnExhaustionOption>());
  EXPECT_FALSE(opts.has<SessionPoolKeepAliveIntervalOption>());
  EXPECT_FALSE(opts.has<spanner_internal::SessionPoolClockOption>());
  EXPECT_FALSE(opts.has<experimental::EnableMetricsOption>());
  EXPECT_FALSE(opts.has<experimental::MetricsConfigurationOption>());
}

TEST(Options, EndpointFromEnv) {
  testing_util::ScopedEnvironment endpoint_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT", "foo.bar.baz");
  testing_util::ScopedEnvironment authority_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_AUTHORITY", std::nullopt);
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               std::nullopt);
  auto opts = spanner_internal::DefaultOptions();
  EXPECT_EQ(opts.get<EndpointOption>(), "foo.bar.baz");
  EXPECT_EQ(opts.get<AuthorityOption>(), "spanner.googleapis.com");
}

TEST(Options, SpannerEmulatorHost) {
  testing_util::ScopedEnvironment endpoint_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT", "no.thank.you");
  testing_util::ScopedEnvironment authority_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_AUTHORITY", std::nullopt);
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               "foo.bar.baz");
  auto opts = spanner_internal::DefaultOptions();
  EXPECT_EQ(opts.get<EndpointOption>(), "foo.bar.baz");
  EXPECT_EQ(opts.get<AuthorityOption>(), "spanner.googleapis.com");

  TestCredentialsVisitor v;
  auto const& creds = opts.get<UnifiedCredentialsOption>();
  internal::CredentialsVisitor::dispatch(*creds, v);
  EXPECT_EQ(v.name, "InsecureCredentialsConfig");
}

TEST(Options, RouteToLeaderFromEnvOff) {
  testing_util::ScopedEnvironment route_to_leader_env(
      "GOOGLE_CLOUD_CPP_SPANNER_ROUTE_TO_LEADER", "off");
  auto opts = spanner_internal::DefaultOptions();
  EXPECT_TRUE(opts.has<spanner::RouteToLeaderOption>());
  EXPECT_FALSE(opts.get<spanner::RouteToLeaderOption>());
}

TEST(Options, RouteToLeaderFromEnvOn) {
  testing_util::ScopedEnvironment route_to_leader_env(
      "GOOGLE_CLOUD_CPP_SPANNER_ROUTE_TO_LEADER", "on");
  auto opts = spanner_internal::DefaultOptions();
  EXPECT_FALSE(opts.has<spanner::RouteToLeaderOption>());

  EXPECT_TRUE(opts.get<experimental::EnableMetricsOption>());
  experimental::MetricsConfiguration const& metrics_config =
      opts.get<experimental::MetricsConfigurationOption>();
  EXPECT_THAT(metrics_config.export_period, Optional(std::chrono::seconds(60)));
  EXPECT_THAT(metrics_config.afe_server_timing,
              Optional(experimental::AfeServerTiming::kEnabled));
  EXPECT_THAT(metrics_config.monitoring_endpoint, Eq(std::nullopt));
}

TEST(Options, TracingComponentsFromEnv) {
  testing_util::ScopedEnvironment tracing_components_env(
      "GOOGLE_CLOUD_CPP_ENABLE_TRACING", "c1,c2,c3");
  auto opts = spanner_internal::DefaultOptions();
  EXPECT_THAT(opts.get<LoggingComponentsOption>(),
              ElementsAre("c1", "c2", "c3"));
}

TEST(Options, TracingOptionsFromEnv) {
  testing_util::ScopedEnvironment tracing_components_env(
      "GOOGLE_CLOUD_CPP_TRACING_OPTIONS",
      ",single_line_mode=F"
      ",use_short_repeated_primitives=n"
      ",truncate_string_field_longer_than=256");
  auto opts = spanner_internal::DefaultOptions();
  auto options = opts.get<GrpcTracingOptionsOption>();
  EXPECT_NE(options, TracingOptions{});
  EXPECT_FALSE(options.single_line_mode());
  EXPECT_FALSE(options.use_short_repeated_primitives());
  EXPECT_EQ(256, options.truncate_string_field_longer_than());
}

TEST(Options, UserProject) {
  auto env = testing_util::ScopedEnvironment("GOOGLE_CLOUD_CPP_USER_PROJECT",
                                             std::nullopt);
  auto opts = spanner_internal::DefaultOptions(
      Options{}.set<UserProjectOption>("opt-user-project"));
  EXPECT_THAT(opts.get<UserProjectOption>(), "opt-user-project");

  auto env2 = testing_util::ScopedEnvironment("GOOGLE_CLOUD_CPP_USER_PROJECT",
                                              "env-user-project");
  opts = spanner_internal::DefaultOptions(
      Options{}.set<UserProjectOption>("opt-user-project"));
  EXPECT_THAT(opts.get<UserProjectOption>(), "env-user-project");
}

TEST(Options, PassThroughUnknown) {
  struct UnknownOption {
    using Type = int;
  };
  auto opts = Options{}.set<UnknownOption>(42);
  opts = spanner_internal::DefaultOptions(std::move(opts));
  EXPECT_EQ(42, opts.get<UnknownOption>());
}

TEST(Options, OverrideEndpoint) {
  testing_util::ScopedEnvironment endpoint_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT", "foo.bar.baz");
  testing_util::ScopedEnvironment authority_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_AUTHORITY", "baz.bar.foo");
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               std::nullopt);
  auto opts = Options{}.set<EndpointOption>("no.thank.you");
  opts = spanner_internal::DefaultOptions(std::move(opts));
  EXPECT_EQ(opts.get<EndpointOption>(), "foo.bar.baz");
  EXPECT_EQ(opts.get<AuthorityOption>(), "baz.bar.foo");
}

TEST(Options, OverrideCredential) {
  auto cred = grpc::InsecureChannelCredentials();
  auto opts = Options{}.set<GrpcCredentialOption>(cred);
  opts = spanner_internal::DefaultOptions(std::move(opts));
  EXPECT_EQ(cred.get(), opts.get<GrpcCredentialOption>().get());
}

TEST(Options, OverrideBackgroundThreadsFactory) {
  bool called = false;
  auto factory = [&called] {
    called = true;
    return internal::MakeBackgroundThreadsFactory()();
  };
  auto opts =
      Options{}.set<GrpcBackgroundThreadsFactoryOption>(std::move(factory));
  opts = spanner_internal::DefaultOptions(std::move(opts));
  called = false;
  opts.get<GrpcBackgroundThreadsFactoryOption>()();
  EXPECT_TRUE(called);
}

TEST(Options, OverrideNumChannels) {
  auto opts = Options{}.set<GrpcNumChannelsOption>(42);
  opts = spanner_internal::DefaultOptions(std::move(opts));
  EXPECT_EQ(42, opts.get<GrpcNumChannelsOption>());
}

TEST(Options, OverrideTracingComponents) {
  testing_util::ScopedEnvironment tracing_components_env(
      "GOOGLE_CLOUD_CPP_ENABLE_TRACING", "n1,n2,n3");
  std::set<std::string> components{"c1", "c2", "c3"};
  auto opts = Options{}.set<LoggingComponentsOption>(components);
  opts = spanner_internal::DefaultOptions(std::move(opts));
  EXPECT_THAT(opts.get<LoggingComponentsOption>(),
              ElementsAre("c1", "c2", "c3"));
}

TEST(Options, OverrideTracingOptions) {
  testing_util::ScopedEnvironment tracing_components_env(
      "GOOGLE_CLOUD_CPP_TRACING_OPTIONS",
      ",single_line_mode=T"
      ",use_short_repeated_primitives=y"
      ",truncate_string_field_longer_than=128");
  auto options = TracingOptions().SetOptions(
      ",single_line_mode=F"
      ",use_short_repeated_primitives=n"
      ",truncate_string_field_longer_than=256");
  auto opts = Options{}.set<GrpcTracingOptionsOption>(std::move(options));
  opts = spanner_internal::DefaultOptions(std::move(opts));
  options = opts.get<GrpcTracingOptionsOption>();
  EXPECT_NE(options, TracingOptions{});
  EXPECT_FALSE(options.single_line_mode());
  EXPECT_FALSE(options.use_short_repeated_primitives());
  EXPECT_EQ(256, options.truncate_string_field_longer_than());
}

TEST(Options, AppendToUserAgent) {
  Options opts;
  opts.lookup<UserAgentProductsOption>().emplace_back("product-a/1.2.3");
  opts.lookup<UserAgentProductsOption>().emplace_back("product-b/4.5.6");

  opts = spanner_internal::DefaultOptions(std::move(opts));
  // The gcloud user-agent string should be first.
  EXPECT_THAT(opts.get<UserAgentProductsOption>(),
              ElementsAre(gcloud_user_agent_matcher(), "product-a/1.2.3",
                          "product-b/4.5.6"));
}

TEST(Options, DefaultSessionPoolOptionsOnly) {
  testing_util::ScopedEnvironment endpoint_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT", "foo.bar.baz");
  testing_util::ScopedEnvironment authority_env(
      "GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_AUTHORITY", "baz.bar.foo");
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               "localhost:9010");
  testing_util::ScopedEnvironment universe_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                               "example.com");

  Options const opts =
      spanner_internal::DefaultSessionPoolOptionsOnly(Options{});
  EXPECT_THAT(opts.get<SessionPoolMinSessionsOption>(), Eq(25 * 4));
  EXPECT_THAT(opts.get<SessionPoolMaxSessionsPerChannelOption>(), Eq(100));
  EXPECT_THAT(opts.get<SessionPoolMaxIdleSessionsOption>(), Eq(0));
  EXPECT_THAT(opts.get<SessionPoolActionOnExhaustionOption>(),
              Eq(ActionOnExhaustion::kBlock));
  EXPECT_THAT(opts.get<SessionPoolKeepAliveIntervalOption>(),
              Eq(std::chrono::minutes(55)));

  EXPECT_FALSE(opts.has<UnifiedCredentialsOption>());
  EXPECT_FALSE(opts.has<GrpcCredentialOption>());
  EXPECT_FALSE(opts.has<EndpointOption>());
  EXPECT_FALSE(opts.has<AuthorityOption>());
  EXPECT_FALSE(opts.has<GrpcNumChannelsOption>());
  EXPECT_FALSE(opts.has<SpannerRetryPolicyOption>());
  EXPECT_FALSE(opts.has<SpannerBackoffPolicyOption>());
  EXPECT_FALSE(opts.has<EnableMultiplexedSessionOption>());
  EXPECT_FALSE(opts.has<spanner_internal::SessionPoolClockOption>());

  Options const scaled =
      spanner_internal::DefaultSessionPoolOptionsOnly(Options{}, 2);
  EXPECT_THAT(scaled.get<SessionPoolMinSessionsOption>(), Eq(25 * 2));
  EXPECT_FALSE(scaled.has<GrpcNumChannelsOption>());
  EXPECT_FALSE(scaled.has<UnifiedCredentialsOption>());

  Options const clamped = spanner_internal::DefaultSessionPoolOptionsOnly(
      Options{}
          .set<SessionPoolMinSessionsOption>(10)
          .set<SessionPoolMaxSessionsPerChannelOption>(0)
          .set<SessionPoolMaxIdleSessionsOption>(-1),
      0);
  EXPECT_THAT(clamped.get<SessionPoolMaxSessionsPerChannelOption>(), Eq(1));
  EXPECT_THAT(clamped.get<SessionPoolMinSessionsOption>(), Eq(1));
  EXPECT_THAT(clamped.get<SessionPoolMaxIdleSessionsOption>(), Eq(0));
}

TEST(Options, MetricsDisabledByEmulatorHost) {
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               "localhost:9010");
  testing_util::ScopedEnvironment disable_metrics_env(
      "SPANNER_DISABLE_BUILTIN_METRICS", std::nullopt);

  // Even an explicit EnableMetricsOption(true) is overridden by emulator host.
  Options const opts = spanner_internal::DefaultOptions(
      Options{}.set<experimental::EnableMetricsOption>(true));
  EXPECT_FALSE(opts.get<experimental::EnableMetricsOption>());
}

TEST(Options, MetricsDisabledByEnvCaseInsensitive) {
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               std::nullopt);
  testing_util::ScopedEnvironment disable_metrics_env(
      "SPANNER_DISABLE_BUILTIN_METRICS", "True");

  Options const default_opts = spanner_internal::DefaultOptions();
  EXPECT_FALSE(default_opts.get<experimental::EnableMetricsOption>());

  // Explicit option overrides the env var when not using the emulator.
  Options const explicit_opts = spanner_internal::DefaultOptions(
      Options{}.set<experimental::EnableMetricsOption>(true));
  EXPECT_TRUE(explicit_opts.get<experimental::EnableMetricsOption>());
}

TEST(Options, MetricsConfigurationEnvFallbacksAndPartialOverrides) {
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               std::nullopt);
  testing_util::ScopedEnvironment disable_metrics_env(
      "SPANNER_DISABLE_BUILTIN_METRICS", std::nullopt);
  testing_util::ScopedEnvironment disable_afe_env(
      "SPANNER_DISABLE_AFE_SERVER_TIMING", "TRUE");
  testing_util::ScopedEnvironment monitoring_host_env(
      "SPANNER_MONITORING_HOST", "monitoring.example.com:443");

  // Caller overrides only export_period; remaining unset fields fall back to
  // environment variables.
  Options const opts = spanner_internal::DefaultOptions(
      Options{}.set<experimental::MetricsConfigurationOption>(
          experimental::MetricsConfiguration{}.set_export_period(
              std::chrono::seconds(15))));
  experimental::MetricsConfiguration const& config =
      opts.get<experimental::MetricsConfigurationOption>();
  EXPECT_THAT(config.export_period, Optional(std::chrono::seconds(15)));
  EXPECT_THAT(config.afe_server_timing,
              Optional(experimental::AfeServerTiming::kDisabled));
  EXPECT_THAT(config.monitoring_endpoint,
              Optional(Eq("monitoring.example.com:443")));

  // Explicit caller overrides beat environment variables.
  Options const explicit_opts = spanner_internal::DefaultOptions(
      Options{}.set<experimental::MetricsConfigurationOption>(
          experimental::MetricsConfiguration{}
              .set_afe_server_timing(experimental::AfeServerTiming::kEnabled)
              .set_monitoring_endpoint("custom.monitoring:443")));
  experimental::MetricsConfiguration const& explicit_config =
      explicit_opts.get<experimental::MetricsConfigurationOption>();
  EXPECT_THAT(explicit_config.export_period,
              Optional(std::chrono::seconds(60)));
  EXPECT_THAT(explicit_config.afe_server_timing,
              Optional(experimental::AfeServerTiming::kEnabled));
  EXPECT_THAT(explicit_config.monitoring_endpoint,
              Optional(Eq("custom.monitoring:443")));
}

TEST(Options, MetricsExportPeriodBelowMinimumResetsToDefaultWithWarning) {
  testing_util::ScopedEnvironment emulator_env("SPANNER_EMULATOR_HOST",
                                               std::nullopt);
  testing_util::ScopedLog log;

  Options const opts = spanner_internal::DefaultOptions(
      Options{}.set<experimental::MetricsConfigurationOption>(
          experimental::MetricsConfiguration{}.set_export_period(
              std::chrono::seconds(4))));
  EXPECT_THAT(
      opts.get<experimental::MetricsConfigurationOption>().export_period,
      Optional(std::chrono::seconds(60)));
  EXPECT_THAT(log.ExtractLines(),
              Contains(HasSubstr("MetricsConfiguration::export_period")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

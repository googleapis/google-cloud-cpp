// Copyright 2018 Google LLC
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

#include "google/cloud/storage/client.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_client.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/curl_options.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/internal/rest_options.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/testing_util/credentials.h"
#include "google/cloud/testing_util/mock_backoff_policy.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/setenv.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::internal::CredentialsVisitor;
using ::google::cloud::storage::internal::ClientImplDetails;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::TestCredentialsVisitor;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::NotNull;
using ::testing::Return;
using ::testing::UnorderedElementsAre;

class ObservableRetryPolicy : public LimitedErrorCountRetryPolicy {
 public:
  using LimitedErrorCountRetryPolicy::LimitedErrorCountRetryPolicy;

  std::unique_ptr<LimitedErrorCountRetryPolicy::BaseType> clone()
      const override {
    return std::unique_ptr<LimitedErrorCountRetryPolicy::BaseType>(
        new ObservableRetryPolicy(*this));
  }

  bool IsExhausted() const override {
    ++is_exhausted_call_count_;
    return LimitedErrorCountRetryPolicy::IsExhausted();
  }

  static int is_exhausted_call_count_;
};
int ObservableRetryPolicy::is_exhausted_call_count_;

class ObservableBackoffPolicy : public ExponentialBackoffPolicy {
 public:
  using ExponentialBackoffPolicy::ExponentialBackoffPolicy;

  std::unique_ptr<BackoffPolicy> clone() const override {
    return std::unique_ptr<BackoffPolicy>(new ObservableBackoffPolicy(*this));
  }

  std::chrono::milliseconds OnCompletion() override {
    ++on_completion_call_count_;
    return ExponentialBackoffPolicy::OnCompletion();
  }

  static int on_completion_call_count_;
};
int ObservableBackoffPolicy::on_completion_call_count_;

/// Returns the name of the `UnifiedCredentialsOption` in @p options, or an
/// empty string if the option is not set.
std::string CredentialsName(Options const& options) {
  if (!options.has<UnifiedCredentialsOption>()) return {};
  TestCredentialsVisitor visitor;
  CredentialsVisitor::dispatch(*options.get<UnifiedCredentialsOption>(),
                               visitor);
  return visitor.name;
}

/// Returns the logging components of the `UnifiedCredentialsOption` in
/// @p options, or an empty set if the option is not set.
std::set<std::string> CredentialsLoggingComponents(Options const& options) {
  if (!options.has<UnifiedCredentialsOption>()) return {};
  TestCredentialsVisitor visitor;
  CredentialsVisitor::dispatch(*options.get<UnifiedCredentialsOption>(),
                               visitor);
  return visitor.options.get<LoggingComponentsOption>();
}

/// Returns whether OpenTelemetry tracing is enabled on the
/// `UnifiedCredentialsOption` in @p options.
bool CredentialsOpenTelemetryTracing(Options const& options) {
  if (!options.has<UnifiedCredentialsOption>()) return false;
  TestCredentialsVisitor visitor;
  CredentialsVisitor::dispatch(*options.get<UnifiedCredentialsOption>(),
                               visitor);
  return visitor.options.get<OpenTelemetryTracingOption>();
}

class ClientTest : public ::testing::Test {
 public:
  ClientTest()
      : enable_tracing_("CLOUD_STORAGE_ENABLE_TRACING", {}),
        endpoint_("CLOUD_STORAGE_EMULATOR_ENDPOINT", {}),
        old_endpoint_("CLOUD_STORAGE_TESTBENCH_ENDPOINT", {}),
        generator_(std::random_device{}()) {}

 protected:
  void SetUp() override {
    mock_ = std::make_shared<testing::MockClient>();
    ObservableRetryPolicy::is_exhausted_call_count_ = 0;
    ObservableBackoffPolicy::on_completion_call_count_ = 0;
  }
  void TearDown() override {
    ObservableRetryPolicy::is_exhausted_call_count_ = 0;
    ObservableBackoffPolicy::on_completion_call_count_ = 0;
    mock_.reset();
  }

  std::shared_ptr<testing::MockClient> mock_;
  ScopedEnvironment enable_tracing_;
  ScopedEnvironment endpoint_;
  ScopedEnvironment old_endpoint_;
  google::cloud::internal::DefaultPRNG generator_;
};

TEST_F(ClientTest, Equality) {
  auto a =
      storage::Client(Options{}.set<google::cloud::UnifiedCredentialsOption>(
          google::cloud::MakeInsecureCredentials()));
  auto b =
      storage::Client(Options{}.set<google::cloud::UnifiedCredentialsOption>(
          google::cloud::MakeInsecureCredentials()));
  EXPECT_TRUE(a != b);
  EXPECT_TRUE(a == a);
  EXPECT_TRUE(b == b);
  auto c = a;  // NOLINT(performance-unnecessary-copy-initialization)
  EXPECT_TRUE(a == c);
  b = std::move(a);
  EXPECT_TRUE(b == c);
}

TEST_F(ClientTest, OverrideRetryPolicy) {
  auto client = testing::ClientFromMock(mock_, ObservableRetryPolicy(3));

  // Reset the counters at the beginning of the test.

  // Call an API (any API) on the client, we do not care about the status, just
  // that our policy is called.
  EXPECT_CALL(*mock_, GetBucketMetadata)
      .WillOnce(Return(StatusOr<BucketMetadata>(TransientError())))
      .WillOnce(Return(make_status_or(BucketMetadata{})));
  (void)client.GetBucketMetadata("foo-bar-baz");
  EXPECT_LE(1, ObservableRetryPolicy::is_exhausted_call_count_);
  EXPECT_EQ(0, ObservableBackoffPolicy::on_completion_call_count_);
}

TEST_F(ClientTest, OverrideBackoffPolicy) {
  using ms = std::chrono::milliseconds;
  auto client = testing::ClientFromMock(
      mock_, ObservableBackoffPolicy(ms(20), ms(100), 2.0));

  // Call an API (any API) on the client, we do not care about the status, just
  // that our policy is called.
  EXPECT_CALL(*mock_, GetBucketMetadata)
      .WillOnce(Return(StatusOr<BucketMetadata>(TransientError())))
      .WillOnce(Return(make_status_or(BucketMetadata{})));
  (void)client.GetBucketMetadata("foo-bar-baz");
  EXPECT_EQ(0, ObservableRetryPolicy::is_exhausted_call_count_);
  EXPECT_LE(1, ObservableBackoffPolicy::on_completion_call_count_);
}

TEST_F(ClientTest, OverrideBothPolicies) {
  using ms = std::chrono::milliseconds;
  auto client = testing::ClientFromMock(
      mock_, ObservableBackoffPolicy(ms(20), ms(100), 2.0),
      ObservableRetryPolicy(3));

  // Call an API (any API) on the client, we do not care about the status, just
  // that our policy is called.
  EXPECT_CALL(*mock_, GetBucketMetadata)
      .WillOnce(Return(StatusOr<BucketMetadata>(TransientError())))
      .WillOnce(Return(make_status_or(BucketMetadata{})));
  (void)client.GetBucketMetadata("foo-bar-baz");
  EXPECT_LE(1, ObservableRetryPolicy::is_exhausted_call_count_);
  EXPECT_LE(1, ObservableBackoffPolicy::on_completion_call_count_);
}

/// @test Verify the constructor creates the right set of StorageConnection
/// decorations.
TEST_F(ClientTest, DefaultDecoratorsRestClient) {
  ScopedEnvironment disable_grpc("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);

  // Create a client, use the anonymous credentials because on the CI
  // environment there may not be other credentials configured.
  auto tested =
      Client(Options{}
                 .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
                 .set<LoggingComponentsOption>({}));

  auto const impl = ClientImplDetails::GetConnection(tested);
  ASSERT_THAT(impl, NotNull());
  EXPECT_THAT(impl->InspectStackStructure(),
              ElementsAre("RestStub", "StorageConnectionImpl"));
}

/// @test Verify the constructor creates the right set of StorageConnection
/// decorations.
TEST_F(ClientTest, LoggingDecoratorsRestClient) {
  ScopedEnvironment logging("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  ScopedEnvironment legacy("GOOGLE_CLOUD_CPP_STORAGE_USE_LEGACY_HTTP",
                           std::nullopt);

  // Create a client, use the anonymous credentials because on the CI
  // environment there may not be other credentials configured.
  auto tested =
      Client(Options{}
                 .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
                 .set<LoggingComponentsOption>({"raw-client"}));

  auto const impl = ClientImplDetails::GetConnection(tested);
  ASSERT_THAT(impl, NotNull());
  EXPECT_THAT(impl->InspectStackStructure(),
              ElementsAre("RestStub", "LoggingStub", "StorageConnectionImpl"));
}

using ::google::cloud::testing_util::DisableTracing;
using ::google::cloud::testing_util::EnableTracing;

TEST_F(ClientTest, OTelEnableTracing) {
  ScopedEnvironment logging("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  ScopedEnvironment legacy("GOOGLE_CLOUD_CPP_STORAGE_USE_LEGACY_HTTP",
                           std::nullopt);

  // Create a client. Use the anonymous credentials because on the CI
  // environment there may not be other credentials configured.
  auto options = Options{}
                     .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
                     .set<LoggingComponentsOption>({"raw-client"});

  auto tested = Client(EnableTracing(std::move(options)));
  auto const impl = ClientImplDetails::GetConnection(tested);
  ASSERT_THAT(impl, NotNull());

  EXPECT_THAT(impl->InspectStackStructure(),
              ElementsAre("RestStub", "LoggingStub", "StorageConnectionImpl",
                          "TracingConnection"));
}

TEST_F(ClientTest, OTelDisableTracing) {
  ScopedEnvironment logging("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  ScopedEnvironment legacy("GOOGLE_CLOUD_CPP_STORAGE_USE_LEGACY_HTTP",
                           std::nullopt);

  // Create a client. Use the anonymous credentials because on the CI
  // environment there may not be other credentials configured.
  auto options = Options{}
                     .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
                     .set<LoggingComponentsOption>({"raw-client"});

  auto tested = Client(DisableTracing(std::move(options)));
  auto const impl = ClientImplDetails::GetConnection(tested);
  ASSERT_THAT(impl, NotNull());

  EXPECT_THAT(impl->InspectStackStructure(),
              ElementsAre("RestStub", "LoggingStub", "StorageConnectionImpl"));
}

TEST_F(ClientTest, EndpointsDefault) {
  testing_util::ScopedEnvironment endpoint("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           {});
  auto options = internal::DefaultOptions();
  EXPECT_EQ("https://storage.googleapis.com",
            options.get<RestEndpointOption>());
  EXPECT_EQ("https://iamcredentials.googleapis.com/v1",
            options.get<IamEndpointOption>());
}

TEST_F(ClientTest, EndpointsOverride) {
  testing_util::ScopedEnvironment endpoint("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           {});
  auto options = internal::DefaultOptions(
      Options{}.set<RestEndpointOption>("http://127.0.0.1.nip.io:1234"));
  EXPECT_EQ("http://127.0.0.1.nip.io:1234", options.get<RestEndpointOption>());
  EXPECT_EQ("https://iamcredentials.googleapis.com/v1",
            options.get<IamEndpointOption>());
}

TEST_F(ClientTest, EndpointsEmulator) {
  testing_util::ScopedEnvironment endpoint("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           "http://localhost:1234");
  auto options = internal::DefaultOptions();
  EXPECT_EQ("http://localhost:1234", options.get<RestEndpointOption>());
  EXPECT_EQ("http://localhost:1234/iamapi", options.get<IamEndpointOption>());
}

TEST_F(ClientTest, EmulatorUsesInsecureCredentials) {
  testing_util::ScopedEnvironment endpoint("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           "http://localhost:1234");
  Options const options = internal::DefaultOptionsWithCredentials(Options{});
  EXPECT_EQ(CredentialsName(options), "InsecureCredentialsConfig");
}

TEST_F(ClientTest, OldEmulatorUsesInsecureCredentials) {
  google::cloud::testing_util::UnsetEnv("CLOUD_STORAGE_EMULATOR_ENDPOINT");
  testing_util::ScopedEnvironment endpoint("CLOUD_STORAGE_TESTBENCH_ENDPOINT",
                                           "http://localhost:1234");
  Options const options = internal::DefaultOptionsWithCredentials(Options{});
  EXPECT_EQ(CredentialsName(options), "InsecureCredentialsConfig");
}

TEST_F(ClientTest, EmulatorKeepsExplicitCredentials) {
  testing_util::ScopedEnvironment endpoint("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           "http://localhost:1234");
  Options const options = internal::DefaultOptionsWithCredentials(
      Options{}.set<UnifiedCredentialsOption>(MakeAccessTokenCredentials(
          "token1", std::chrono::system_clock::now() + std::chrono::hours(1))));
  EXPECT_EQ(CredentialsName(options), "AccessTokenConfig");
}

TEST_F(ClientTest, DefaultCredentialsKeepAuthOptions) {
  ScopedEnvironment common_tracing("GOOGLE_CLOUD_CPP_ENABLE_TRACING", {});
  ScopedEnvironment otel_tracing("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING", {});
  Options const options = internal::DefaultOptionsWithCredentials(
      Options{}
          .set<LoggingComponentsOption>({"auth"})
          .set<OpenTelemetryTracingOption>(true));
  EXPECT_EQ(CredentialsName(options), "GoogleDefaultCredentialsConfig");
  EXPECT_THAT(CredentialsLoggingComponents(options), ElementsAre("auth"));
  EXPECT_TRUE(CredentialsOpenTelemetryTracing(options));
}

/// @test Verify `CLOUD_STORAGE_ENABLE_TRACING` configures the client logging
/// only. The default credentials use `GOOGLE_CLOUD_CPP_ENABLE_TRACING`, and
/// must not log the OAuth token requests when `http` tracing is enabled.
TEST_F(ClientTest, DefaultCredentialsIgnoreStorageTracingEnvironment) {
  testing_util::ScopedEnvironment storage_tracing(
      "CLOUD_STORAGE_ENABLE_TRACING", "raw-client,http");
  testing_util::ScopedEnvironment common_tracing(
      "GOOGLE_CLOUD_CPP_ENABLE_TRACING", "auth");
  ScopedEnvironment otel_tracing("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING", {});
  Options const options = internal::DefaultOptionsWithCredentials(Options{});
  EXPECT_THAT(options.get<LoggingComponentsOption>(),
              UnorderedElementsAre("raw-client", "http"));
  EXPECT_EQ(CredentialsName(options), "GoogleDefaultCredentialsConfig");
  EXPECT_THAT(CredentialsLoggingComponents(options), ElementsAre("auth"));
  EXPECT_FALSE(CredentialsOpenTelemetryTracing(options));
}

/// @test Verify `GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING` reaches the default
/// credentials.
TEST_F(ClientTest, DefaultCredentialsUseOpenTelemetryTracingEnvironment) {
  ScopedEnvironment otel_tracing("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING",
                                 "ON");
  Options const default_options =
      internal::DefaultOptionsWithCredentials(Options{});
  EXPECT_TRUE(default_options.get<OpenTelemetryTracingOption>());
  EXPECT_EQ(CredentialsName(default_options), "GoogleDefaultCredentialsConfig");
  EXPECT_TRUE(CredentialsOpenTelemetryTracing(default_options));

  Options const overridden_options = internal::DefaultOptionsWithCredentials(
      Options{}.set<OpenTelemetryTracingOption>(false));
  EXPECT_TRUE(overridden_options.get<OpenTelemetryTracingOption>());
  EXPECT_EQ(CredentialsName(overridden_options),
            "GoogleDefaultCredentialsConfig");
  EXPECT_TRUE(CredentialsOpenTelemetryTracing(overridden_options));
}

TEST_F(ClientTest, DefaultOptionsHasNoCredentials) {
  Options const options = internal::DefaultOptions();
  EXPECT_FALSE(options.has<UnifiedCredentialsOption>());
}

TEST_F(ClientTest, ClientConstructorUsesEmulatorCredentials) {
  testing_util::ScopedEnvironment endpoint("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           "http://localhost:1234");
  Client client(DisableTracing(Options{}));
  std::shared_ptr<internal::StorageConnection> const connection =
      ClientImplDetails::GetConnection(client);
  ASSERT_THAT(connection, NotNull());
  EXPECT_EQ(CredentialsName(connection->options()),
            "InsecureCredentialsConfig");
}

TEST_F(ClientTest, OldEndpointsEmulator) {
  google::cloud::testing_util::UnsetEnv("CLOUD_STORAGE_EMULATOR_ENDPOINT");
  testing_util::ScopedEnvironment endpoint("CLOUD_STORAGE_TESTBENCH_ENDPOINT",
                                           "http://localhost:1234");
  auto options = internal::DefaultOptions();
  EXPECT_EQ("http://localhost:1234", options.get<RestEndpointOption>());
  EXPECT_EQ("http://localhost:1234/iamapi", options.get<IamEndpointOption>());
}

TEST_F(ClientTest, DefaultOptions) {
  auto o = internal::DefaultOptions();
  EXPECT_EQ("https://storage.googleapis.com", o.get<RestEndpointOption>());

  // Verify any set values are respected overridden.
  o = internal::DefaultOptions(
      Options{}.set<RestEndpointOption>("https://private.googleapis.com"));
  EXPECT_EQ("https://private.googleapis.com", o.get<RestEndpointOption>());

  o = internal::DefaultOptions();
  EXPECT_EQ("https://storage.googleapis.com", o.get<RestEndpointOption>());
  EXPECT_EQ("https://iamcredentials.googleapis.com/v1",
            o.get<IamEndpointOption>());

  EXPECT_EQ("v1", o.get<internal::TargetApiVersionOption>());
  EXPECT_LT(0, o.get<ConnectionPoolSizeOption>());
  EXPECT_LT(0, o.get<DownloadBufferSizeOption>());
  EXPECT_LT(0, o.get<UploadBufferSizeOption>());
  EXPECT_LE(0, o.get<MaximumSimpleUploadSizeOption>());
  EXPECT_TRUE(o.get<EnableCurlSslLockingOption>());
  EXPECT_TRUE(o.get<EnableCurlSigpipeHandlerOption>());
  EXPECT_EQ(0, o.get<MaximumCurlSocketRecvSizeOption>());
  EXPECT_EQ(0, o.get<MaximumCurlSocketSendSizeOption>());
  EXPECT_LT(std::chrono::seconds(0), o.get<TransferStallTimeoutOption>());
  EXPECT_LT(0, o.get<TransferStallMinimumRateOption>());
  EXPECT_LT(std::chrono::seconds(0), o.get<DownloadStallTimeoutOption>());
  EXPECT_LT(0, o.get<DownloadStallMinimumRateOption>());

  namespace rest = ::google::cloud::rest_internal;
  EXPECT_EQ(o.get<rest::DownloadStallTimeoutOption>(),
            o.get<DownloadStallTimeoutOption>());
  EXPECT_EQ(o.get<rest::DownloadStallMinimumRateOption>(),
            o.get<DownloadStallMinimumRateOption>());
  EXPECT_EQ(o.get<rest::TransferStallTimeoutOption>(),
            o.get<TransferStallTimeoutOption>());
  EXPECT_EQ(o.get<rest::TransferStallMinimumRateOption>(),
            o.get<TransferStallMinimumRateOption>());
  EXPECT_EQ(o.get<rest::MaximumCurlSocketRecvSizeOption>(),
            o.get<MaximumCurlSocketRecvSizeOption>());
  EXPECT_EQ(o.get<rest::MaximumCurlSocketSendSizeOption>(),
            o.get<MaximumCurlSocketSendSizeOption>());
  EXPECT_EQ(o.get<rest::ConnectionPoolSizeOption>(),
            o.get<ConnectionPoolSizeOption>());
  EXPECT_EQ(o.get<rest::EnableCurlSslLockingOption>(),
            o.get<EnableCurlSslLockingOption>());
  EXPECT_EQ(o.get<rest::EnableCurlSigpipeHandlerOption>(),
            o.get<EnableCurlSigpipeHandlerOption>());

  EXPECT_FALSE(o.has<rest::HttpVersionOption>());
  EXPECT_FALSE(o.has<rest::CAPathOption>());
}

TEST_F(ClientTest, IncorporatesUniverseDomain) {
  auto o = internal::DefaultOptions(
      Options{}.set<google::cloud::internal::UniverseDomainOption>(
          "my-ud.net"));
  EXPECT_EQ(o.get<RestEndpointOption>(), "https://storage.my-ud.net");
  EXPECT_EQ(o.get<IamEndpointOption>(), "https://iamcredentials.my-ud.net/v1");
}

TEST_F(ClientTest, IncorporatesUniverseDomainEnvVar) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  auto o = internal::DefaultOptions(
      Options{}.set<google::cloud::internal::UniverseDomainOption>(
          "ud-option.net"));
  EXPECT_EQ(o.get<RestEndpointOption>(), "https://storage.ud-env-var.net");
  EXPECT_EQ(o.get<IamEndpointOption>(),
            "https://iamcredentials.ud-env-var.net/v1");
}

TEST_F(ClientTest, CustomEndpointOverridesUniverseDomain) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-env-var.net");

  auto o = internal::DefaultOptions(
      Options{}
          .set<RestEndpointOption>("https://custom-storage.googleapis.com")
          .set<IamEndpointOption>(
              "https://custom-iamcredentials.googleapis.com/v1")
          .set<google::cloud::internal::UniverseDomainOption>("ud-option.net"));
  EXPECT_EQ(o.get<RestEndpointOption>(),
            "https://custom-storage.googleapis.com");
  EXPECT_EQ(o.get<IamEndpointOption>(),
            "https://custom-iamcredentials.googleapis.com/v1");
}

TEST_F(ClientTest, HttpVersion) {
  namespace rest = ::google::cloud::rest_internal;
  auto const options = internal::DefaultOptions(
      Options{}.set<storage_experimental::HttpVersionOption>("2.0"));
  EXPECT_EQ("2.0", options.get<rest::HttpVersionOption>());
}

TEST_F(ClientTest, CAPathOption) {
  namespace rest = ::google::cloud::rest_internal;
  auto const options = internal::DefaultOptions(
      Options{}.set<internal::CAPathOption>("test-only"));
  EXPECT_EQ("test-only", options.get<rest::CAPathOption>());
}

TEST_F(ClientTest, LoggingWithoutEnv) {
  ScopedEnvironment env_common("GOOGLE_CLOUD_CPP_ENABLE_TRACING", std::nullopt);
  ScopedEnvironment env("CLOUD_STORAGE_ENABLE_TRACING", std::nullopt);
  auto const options = internal::DefaultOptions();
  EXPECT_FALSE(options.has<LoggingComponentsOption>());
}

TEST_F(ClientTest, LoggingWithEnv) {
  ScopedEnvironment env_common("GOOGLE_CLOUD_CPP_ENABLE_TRACING", std::nullopt);
  ScopedEnvironment env("CLOUD_STORAGE_ENABLE_TRACING", "rpc,http");
  auto const options = internal::DefaultOptions();
  EXPECT_THAT(options.get<LoggingComponentsOption>(),
              UnorderedElementsAre("rpc", "http"));
}

TEST_F(ClientTest, TracingWithoutEnv) {
  ScopedEnvironment env("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING", std::nullopt);
  auto options = internal::DefaultOptions();
  EXPECT_FALSE(options.get<OpenTelemetryTracingOption>());

  options =
      internal::DefaultOptions(Options{}.set<OpenTelemetryTracingOption>(true));
  EXPECT_TRUE(options.get<OpenTelemetryTracingOption>());
}

TEST_F(ClientTest, TracingWithEnv) {
  ScopedEnvironment env("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING", "ON");
  auto const options = internal::DefaultOptions(
      Options{}.set<OpenTelemetryTracingOption>(false));
  EXPECT_TRUE(options.get<OpenTelemetryTracingOption>());
}

TEST_F(ClientTest, OTelMetricsDefaultAndOption) {
  ScopedEnvironment env("GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
  ScopedEnvironment debug_env("GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS",
                              std::nullopt);
  Options options = internal::DefaultOptions();
  EXPECT_FALSE(options.get<storage_experimental::EnableOTelMetricsOption>());
  EXPECT_FALSE(
      options.get<storage_experimental::EnableOTelDebugMetricsOption>());

  options = internal::DefaultOptions(
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(true));
  EXPECT_TRUE(options.get<storage_experimental::EnableOTelMetricsOption>());
  EXPECT_FALSE(
      options.get<storage_experimental::EnableOTelDebugMetricsOption>());

  options = internal::DefaultOptions(
      Options{}.set<storage_experimental::EnableOTelDebugMetricsOption>(true));
  EXPECT_FALSE(options.get<storage_experimental::EnableOTelMetricsOption>());
  EXPECT_TRUE(
      options.get<storage_experimental::EnableOTelDebugMetricsOption>());
}

TEST_F(ClientTest, OTelMetricsEnvVarOverridesOption) {
  {
    ScopedEnvironment env("GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", "true");
    ScopedEnvironment debug_env("GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS",
                                std::nullopt);
    Options const options = internal::DefaultOptions();
    EXPECT_TRUE(options.get<storage_experimental::EnableOTelMetricsOption>());
    EXPECT_FALSE(
        options.get<storage_experimental::EnableOTelDebugMetricsOption>());
  }
  {
    ScopedEnvironment env("GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
    ScopedEnvironment debug_env("GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS",
                                "true");
    Options const options = internal::DefaultOptions();
    EXPECT_FALSE(options.get<storage_experimental::EnableOTelMetricsOption>());
    EXPECT_TRUE(
        options.get<storage_experimental::EnableOTelDebugMetricsOption>());
  }
  {
    ScopedEnvironment env("GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", "true");
    ScopedEnvironment debug_env("GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS",
                                std::nullopt);
    Options const options = internal::DefaultOptions(
        Options{}
            .set<storage_experimental::EnableOTelMetricsOption>(false)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(false));
    EXPECT_TRUE(options.get<storage_experimental::EnableOTelMetricsOption>());
    EXPECT_FALSE(
        options.get<storage_experimental::EnableOTelDebugMetricsOption>());
  }
  {
    ScopedEnvironment env("GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
    ScopedEnvironment debug_env("GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS",
                                "true");
    Options const options = internal::DefaultOptions(
        Options{}
            .set<storage_experimental::EnableOTelMetricsOption>(false)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(false));
    EXPECT_FALSE(options.get<storage_experimental::EnableOTelMetricsOption>());
    EXPECT_TRUE(
        options.get<storage_experimental::EnableOTelDebugMetricsOption>());
  }
  {
    ScopedEnvironment env("GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", "false");
    ScopedEnvironment debug_env("GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS",
                                "false");
    Options const options = internal::DefaultOptions(
        Options{}
            .set<storage_experimental::EnableOTelMetricsOption>(true)
            .set<storage_experimental::EnableOTelDebugMetricsOption>(true));
    EXPECT_FALSE(options.get<storage_experimental::EnableOTelMetricsOption>());
    EXPECT_FALSE(
        options.get<storage_experimental::EnableOTelDebugMetricsOption>());
  }
}

TEST_F(ClientTest, OTelMetricsInvalidEnvVarIgnored) {
  for (auto const* val : {"1", "0", "TRUE", "False", "ON", "yes", ""}) {
    for (bool const configured : {false, true}) {
      SCOPED_TRACE(std::string("val=") + val +
                   ", configured=" + (configured ? "true" : "false"));
      ScopedEnvironment env("GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", val);
      ScopedEnvironment debug_env("GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS",
                                  val);
      Options const options = internal::DefaultOptions(
          Options{}
              .set<storage_experimental::EnableOTelMetricsOption>(configured)
              .set<storage_experimental::EnableOTelDebugMetricsOption>(
                  configured));
      EXPECT_EQ(options.get<storage_experimental::EnableOTelMetricsOption>(),
                configured);
      EXPECT_EQ(
          options.get<storage_experimental::EnableOTelDebugMetricsOption>(),
          configured);
    }
  }
}

TEST_F(ClientTest, ProjectIdWithoutEnv) {
  ScopedEnvironment env("GOOGLE_CLOUD_PROJECT", std::nullopt);
  auto const options = internal::DefaultOptions();
  EXPECT_FALSE(options.has<ProjectIdOption>());
}

TEST_F(ClientTest, ProjectIdtWithEnv) {
  ScopedEnvironment env("GOOGLE_CLOUD_PROJECT", "my-project");
  auto const options = internal::DefaultOptions();
  EXPECT_EQ("my-project", options.get<ProjectIdOption>());
}

TEST_F(ClientTest, OverrideWithRestInternal) {
  namespace rest = ::google::cloud::rest_internal;
  auto const options =
      internal::DefaultOptions(Options{}
                                   .set<rest::ConnectionPoolSizeOption>(1234)
                                   .set<ConnectionPoolSizeOption>(2345));
  EXPECT_EQ(1234, options.get<rest::ConnectionPoolSizeOption>());
  EXPECT_EQ(2345, options.get<ConnectionPoolSizeOption>());
}

TEST_F(ClientTest, Timeouts) {
  EXPECT_EQ(std::chrono::seconds(42),
            internal::DefaultOptions(Options{}.set<TransferStallTimeoutOption>(
                                         std::chrono::seconds(42)))
                .get<DownloadStallTimeoutOption>());

  EXPECT_EQ(std::chrono::seconds(7),
            internal::DefaultOptions(
                Options{}
                    .set<TransferStallTimeoutOption>(std::chrono::seconds(42))
                    .set<DownloadStallTimeoutOption>(std::chrono::seconds(7)))
                .get<DownloadStallTimeoutOption>());

  EXPECT_EQ(std::chrono::seconds(7),
            internal::DefaultOptions(Options{}.set<DownloadStallTimeoutOption>(
                                         std::chrono::seconds(7)))
                .get<DownloadStallTimeoutOption>());

  EXPECT_NE(std::chrono::seconds(0),
            internal::DefaultOptions().get<DownloadStallTimeoutOption>());
}

TEST_F(ClientTest, ConnectTimeout) {
  namespace rest = ::google::cloud::rest_internal;

  // The connect timeout is opt-in: when the application does not set it the
  // REST layer keeps libcurl's own default.
  EXPECT_FALSE(
      internal::DefaultOptions().has<rest::HttpConnectTimeoutOption>());

  auto const options = internal::DefaultOptions(
      Options{}.set<storage_experimental::HttpConnectTimeoutOption>(
          std::chrono::milliseconds(1500)));
  EXPECT_EQ(std::chrono::milliseconds(1500),
            options.get<rest::HttpConnectTimeoutOption>());
}

/// @test Verifies default read-hedging options in `DefaultOptions()`,
/// including `MaxReadHedgesOption` defaulting to 1 and honoring overrides.
TEST_F(ClientTest, DefaultReadHedgingOptions) {
  Options const defaults = internal::DefaultOptions();
  EXPECT_FALSE(defaults.get<storage_experimental::EnableReadHedgingOption>());
  EXPECT_THAT(defaults.get<storage_experimental::MaxReadHedgesOption>(), Eq(1));
  EXPECT_THAT(defaults.get<storage_experimental::ReadHedgeDelayOption>(),
              Eq(std::chrono::milliseconds(500)));

  Options const overridden = internal::DefaultOptions(
      Options{}.set<storage_experimental::MaxReadHedgesOption>(3));
  EXPECT_THAT(overridden.get<storage_experimental::MaxReadHedgesOption>(),
              Eq(3));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

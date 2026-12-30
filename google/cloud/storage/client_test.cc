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
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/metrics_connection.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_client.h"
#include "google/cloud/storage/testing/temp_file.h"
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
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/setenv.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ios>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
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
        otel_tracing_("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING", {}),
        otel_metrics_("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", {}),
        otel_debug_metrics_("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS",
                            {}),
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
  ScopedEnvironment otel_tracing_;
  ScopedEnvironment otel_metrics_;
  ScopedEnvironment otel_debug_metrics_;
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

TEST_F(ClientTest, OTelStandardMetricsWiringAndOrdering) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetrics;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::google::cloud::testing_util::MockCounter;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockMeter;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::_;
  using ::testing::ByMove;
  using ::testing::Eq;
  using ::testing::NiceMock;

  std::map<std::string, std::string> op_attrs;
  std::map<std::string, std::string> payload_attrs;
  auto ops_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, _, _))
      .Times(2)
      .WillRepeatedly([&](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        op_attrs = ExtractStringMetricAttrs(kv);
      });
  auto req_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*req_hist, Record(_, _, _))
      .Times(2)
      .WillRepeatedly([&](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        payload_attrs = ExtractStringMetricAttrs(kv);
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<NiceMock<MockMeter>>();
  EXPECT_CALL(*meter, CreateUInt64Counter(_, _, _)).WillRepeatedly([] {
    return opentelemetry::nostd::unique_ptr<
        opentelemetry::metrics::Counter<std::uint64_t>>{};
  });
  EXPECT_CALL(*meter,
              CreateUInt64Counter(Eq("gcp.storage.client.operations"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          ops_counter.release()))));
  EXPECT_CALL(*meter, CreateUInt64Histogram(_, _, _)).WillRepeatedly([] {
    return opentelemetry::nostd::unique_ptr<
        opentelemetry::metrics::Histogram<std::uint64_t>>{};
  });
  EXPECT_CALL(*meter, CreateUInt64Histogram(
                          Eq("gcp.storage.client.request.body.size"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Histogram<std::uint64_t>>(
          req_hist.release()))));
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .Times(6)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider> mp(
      provider);

  // Enabled with tracing: MetricsConnection sits inside TracingConnection.
  Client enabled(EnableTracing(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<LoggingComponentsOption>({})
          .set<RestEndpointOption>("https://private.googleapis.com")
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(mp)));
  std::shared_ptr<internal::StorageConnection> enabled_impl =
      ClientImplDetails::GetConnection(enabled);
  ASSERT_THAT(enabled_impl, NotNull());
  EXPECT_THAT(enabled_impl->InspectStackStructure(),
              ElementsAre("RestStub", "StorageConnectionImpl",
                          "MetricsConnection", "TracingConnection"));
  ASSERT_TRUE(enabled_impl->options().has<StandardOperationMetricsOption>());

  StandardOperationMetrics const preset =
      enabled_impl->options().get<StandardOperationMetricsOption>();
  ASSERT_THAT(preset.operation_metrics, NotNull());
  ASSERT_THAT(preset.payload_metrics, NotNull());
  preset.operation_metrics->RecordOperation(
      {"GetBucket", "Client::GetBucket", "google.storage.v2.Storage/GetBucket",
       "OK"},
      std::chrono::milliseconds(1), opentelemetry::context::Context{});
  preset.payload_metrics->RecordRequestBodySize(
      {"WriteObject", "Client::WriteObject"}, 1,
      opentelemetry::context::Context{});
  EXPECT_EQ(op_attrs["server.address"], "private.googleapis.com");
  EXPECT_EQ(op_attrs["rpc.system.name"], "http");
  EXPECT_EQ(payload_attrs["server.address"], "private.googleapis.com");
  EXPECT_EQ(payload_attrs["rpc.system.name"], "http");

  // Unset OTelMeterProviderOption falls back to the global MeterProvider
  // (2 operation/payload + 4 attempt recorders = 6 GetMeter calls) and keeps
  // using the initial snapshot even if the global provider changes mid-build.
  auto prev_provider = opentelemetry::metrics::Provider::GetMeterProvider();
  struct RestoreGlobalProvider {
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
        prev;
    ~RestoreGlobalProvider() {
      opentelemetry::metrics::Provider::SetMeterProvider(std::move(prev));
    }
  } restore_global{std::move(prev_provider)};
  auto global_meter = std::make_shared<NiceMock<MockMeter>>();
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>
      global_meter_ptr(global_meter);
  auto global_mock_provider = std::make_shared<MockMeterProvider>();
  auto swapped_global =
      std::make_shared<::testing::StrictMock<MockMeterProvider>>();
  EXPECT_CALL(*swapped_global, GetMeter).Times(0);
  bool swapped_global_provider = false;
  EXPECT_CALL(*global_mock_provider, GetMeter).Times(6).WillRepeatedly([&] {
    if (!swapped_global_provider) {
      swapped_global_provider = true;
      opentelemetry::metrics::Provider::SetMeterProvider(
          opentelemetry::nostd::shared_ptr<
              opentelemetry::metrics::MeterProvider>(swapped_global));
    }
    return global_meter_ptr;
  });
  opentelemetry::metrics::Provider::SetMeterProvider(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          global_mock_provider));
  Client global_provider(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<LoggingComponentsOption>({})
          .set<storage_experimental::EnableOTelMetricsOption>(true));
  std::shared_ptr<internal::StorageConnection> global_impl =
      ClientImplDetails::GetConnection(global_provider);
  EXPECT_THAT(
      global_impl->InspectStackStructure(),
      ElementsAre("RestStub", "StorageConnectionImpl", "MetricsConnection"));
  EXPECT_FALSE(global_impl->options().has<OTelMeterProviderOption>());
  EXPECT_TRUE(global_impl->options().has<StandardOperationMetricsOption>());

  // Pre-set StandardOperationMetricsOption is reused verbatim even with a
  // non-null provider (only the 4 attempt recorders call GetMeter).
  auto reuse_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*reuse_provider, GetMeter)
      .Times(4)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  Client reused(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<LoggingComponentsOption>({"rpc"})
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(reuse_provider))
          .set<StandardOperationMetricsOption>(preset));
  std::shared_ptr<internal::StorageConnection> reused_impl =
      ClientImplDetails::GetConnection(reused);
  EXPECT_THAT(reused_impl->InspectStackStructure(),
              ElementsAre("RestStub", "LoggingStub", "StorageConnectionImpl",
                          "MetricsConnection"));
  EXPECT_EQ(reused_impl->options()
                .get<StandardOperationMetricsOption>()
                .operation_metrics,
            preset.operation_metrics);
  EXPECT_EQ(reused_impl->options()
                .get<StandardOperationMetricsOption>()
                .payload_metrics,
            preset.payload_metrics);

  // Disabled or explicit null provider: MetricsConnection is not inserted
  // (even when StandardOperationMetricsOption is pre-populated).
  Client disabled(Options{}
                      .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
                      .set<LoggingComponentsOption>({})
                      .set<storage_experimental::EnableOTelMetricsOption>(false)
                      .set<OTelMeterProviderOption>(mp)
                      .set<StandardOperationMetricsOption>(preset));
  std::shared_ptr<internal::StorageConnection> disabled_impl =
      ClientImplDetails::GetConnection(disabled);
  EXPECT_THAT(disabled_impl->InspectStackStructure(),
              ElementsAre("RestStub", "StorageConnectionImpl"));
  EXPECT_FALSE(disabled_impl->options().has<OTelMeterProviderOption>());
  EXPECT_FALSE(disabled_impl->options().has<StandardOperationMetricsOption>());

  Client disabled_no_provider(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<LoggingComponentsOption>({})
          .set<storage_experimental::EnableOTelMetricsOption>(false));
  EXPECT_FALSE(ClientImplDetails::GetConnection(disabled_no_provider)
                   ->options()
                   .has<OTelMeterProviderOption>());

  Client null_provider(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<LoggingComponentsOption>({})
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>({}));
  std::shared_ptr<internal::StorageConnection> null_impl =
      ClientImplDetails::GetConnection(null_provider);
  EXPECT_THAT(null_impl->InspectStackStructure(),
              ElementsAre("RestStub", "StorageConnectionImpl"));
  EXPECT_FALSE(null_impl->options().has<StandardOperationMetricsOption>());

  Client null_provider_with_preset(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<LoggingComponentsOption>({})
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>({})
          .set<StandardOperationMetricsOption>(preset));
  std::shared_ptr<internal::StorageConnection> null_preset_impl =
      ClientImplDetails::GetConnection(null_provider_with_preset);
  EXPECT_THAT(null_preset_impl->InspectStackStructure(),
              ElementsAre("RestStub", "StorageConnectionImpl"));
  EXPECT_FALSE(
      null_preset_impl->options().has<StandardOperationMetricsOption>());

  // 3-arg MakeStorageConnection (via DecorateConnection) strips preset metrics
  // when disabled or when an explicitly null OTelMeterProviderOption is passed,
  // even if the injected stub returns those options from `options()`.
  auto raw_mock = std::make_shared<storage::testing::MockClient>();
  EXPECT_CALL(*raw_mock, options)
      .WillRepeatedly(Return(Options{}
                                 .set<StandardOperationMetricsOption>(preset)
                                 .set<OTelMeterProviderOption>(mp)));
  std::shared_ptr<internal::StorageConnection> direct_disabled =
      storage_internal::DecorateConnection(
          internal::DefaultOptions()
              .set<LoggingComponentsOption>({})
              .set<storage_experimental::EnableOTelMetricsOption>(false)
              .set<StandardOperationMetricsOption>(preset),
          raw_mock);
  EXPECT_FALSE(
      direct_disabled->options().has<StandardOperationMetricsOption>());
  EXPECT_THAT(direct_disabled->InspectStackStructure(),
              ElementsAre("GenericStubAdapter", "StorageConnectionImpl"));
  std::shared_ptr<internal::StorageConnection> direct_null =
      storage_internal::DecorateConnection(
          internal::DefaultOptions()
              .set<LoggingComponentsOption>({})
              .set<storage_experimental::EnableOTelMetricsOption>(true)
              .set<OTelMeterProviderOption>({})
              .set<StandardOperationMetricsOption>(preset),
          raw_mock);
  EXPECT_FALSE(direct_null->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(direct_null->options().has<OTelMeterProviderOption>());
  EXPECT_THAT(direct_null->InspectStackStructure(),
              ElementsAre("GenericStubAdapter", "StorageConnectionImpl"));
  auto direct_mock = std::make_shared<storage::testing::MockClient>();
  EXPECT_CALL(*direct_mock, InsertObjectMedia)
      .WillOnce(Return(ObjectMetadata{}));
  std::shared_ptr<internal::StorageConnection> direct_enabled =
      storage_internal::DecorateConnection(
          internal::DefaultOptions()
              .set<LoggingComponentsOption>({})
              .set<storage_experimental::EnableOTelMetricsOption>(true)
              .set<OTelMeterProviderOption>(
                  opentelemetry::nostd::shared_ptr<
                      opentelemetry::metrics::MeterProvider>(reuse_provider))
              .set<StandardOperationMetricsOption>(preset),
          direct_mock);
  EXPECT_FALSE(direct_enabled->options().has<OTelMeterProviderOption>());
  EXPECT_THAT(direct_enabled->InspectStackStructure(),
              ElementsAre("GenericStubAdapter", "StorageConnectionImpl",
                          "MetricsConnection"));
  op_attrs.clear();
  payload_attrs.clear();
  {
    google::cloud::internal::OptionsSpan const span(direct_enabled->options());
    ASSERT_STATUS_OK(direct_enabled->InsertObjectMedia(
        internal::InsertObjectMediaRequest("b", "o", "abc")));
  }
  EXPECT_EQ(op_attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(payload_attrs["gcp.storage.operation"], "WriteObject");
}

TEST_F(ClientTest, OTelReadPeekAndFactoryTransportWrapping) {
  using ::google::cloud::storage::testing::MockClient;
  using ::google::cloud::storage::testing::MockObjectReadSource;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::testing_util::MockCounter;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockMeter;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::_;
  using ::testing::ByMove;
  using ::testing::Eq;
  using ::testing::NiceMock;

  // 1. Factory-built client wraps the Storage transport (1 attempt) and leaves
  // the IAM transport unwrapped (0 attempts).
  std::int64_t attempt_count = 0;
  std::int64_t error_count = 0;
  std::int64_t duration_count = 0;
  std::int64_t unreached_count = 0;
  std::map<std::string, std::string> error_attrs;
  std::map<std::string, std::string> duration_attrs;
  std::map<std::string, std::string> unreached_attrs;
  auto factory_meter = std::make_shared<NiceMock<MockMeter>>();
  EXPECT_CALL(*factory_meter, CreateUInt64Counter)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockCounter<std::uint64_t>>>();
      });
  ON_CALL(*factory_meter, CreateUInt64Histogram)
      .WillByDefault([](opentelemetry::nostd::string_view,
                        opentelemetry::nostd::string_view,
                        opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockHistogram<std::uint64_t>>>();
      });
  EXPECT_CALL(*factory_meter, CreateDoubleHistogram)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockHistogram<double>>>();
      });
  std::map<std::string, std::string> attempt_attrs;
  auto attempts = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*attempts, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([&](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        ++attempt_count;
        attempt_attrs = storage::testing::ExtractMetricAttrs(kv).strings;
      });
  auto errors = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*errors, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([&](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        ++error_count;
        error_attrs = storage::testing::ExtractMetricAttrs(kv).strings;
      });
  auto unreached = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*unreached, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([&](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        ++unreached_count;
        unreached_attrs = storage::testing::ExtractMetricAttrs(kv).strings;
      });
  auto req_dur = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*req_dur, Record(_, _, _))
      .WillRepeatedly([&](double,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        ++duration_count;
        duration_attrs = storage::testing::ExtractMetricAttrs(kv).strings;
      });
  EXPECT_CALL(*factory_meter,
              CreateUInt64Counter(Eq("gcp.storage.client.attempts"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          attempts.release()))));
  EXPECT_CALL(*factory_meter,
              CreateUInt64Counter(Eq("gcp.storage.client.errors"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          errors.release()))));
  EXPECT_CALL(
      *factory_meter,
      CreateUInt64Counter(Eq("gcp.storage.client.server.unreached"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          unreached.release()))));
  EXPECT_CALL(*factory_meter,
              CreateDoubleHistogram(Eq("http.client.request.duration"), _, _))
      .WillOnce(Return(ByMove(
          opentelemetry::nostd::unique_ptr<
              opentelemetry::metrics::Histogram<double>>(req_dur.release()))));
  auto factory_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*factory_provider, GetMeter)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              factory_meter)));

  Client factory_client(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<RestEndpointOption>("http://127.0.0.1:1")
          .set<IamEndpointOption>("http://127.0.0.1:1")
          .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(0).clone())
          .set<LoggingComponentsOption>({})
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(factory_provider)));
  EXPECT_THAT(factory_client.GetBucketMetadata("test-bucket"),
              testing_util::StatusIs(StatusCode::kUnavailable));
  EXPECT_EQ(attempt_count, 1);
  EXPECT_EQ(attempt_attrs["gcp.storage.operation"], "GetBucket");
  EXPECT_EQ(attempt_attrs["server.address"], "127.0.0.1");
  EXPECT_EQ(attempt_attrs["rpc.system.name"], "http");
  EXPECT_EQ(error_count, 1);
  EXPECT_EQ(error_attrs["server.address"], "127.0.0.1");
  EXPECT_EQ(duration_count, 1);
  EXPECT_EQ(duration_attrs["server.address"], "127.0.0.1");
  EXPECT_EQ(unreached_count, 1);
  EXPECT_EQ(unreached_attrs["server.address"], "127.0.0.1");
  {
    std::shared_ptr<internal::StorageConnection> const conn =
        ClientImplDetails::GetConnection(factory_client);
    google::cloud::internal::OptionsSpan const sign_span(conn->options());
    EXPECT_THAT(conn->SignBlob(
                    internal::SignBlobRequest("sa@example.com", "payload", {})),
                testing_util::StatusIs(StatusCode::kUnavailable));
  }
  EXPECT_EQ(attempt_count, 1);
  EXPECT_EQ(error_count, 1);
  EXPECT_EQ(duration_count, 1);
  EXPECT_EQ(unreached_count, 1);

  // 1b. Allowing one retry on a factory-built client records one operation,
  // two attempts, and one retry with the prior failure reason.
  {
    std::int64_t retry_op_count = 0;
    std::vector<std::map<std::string, std::string>> retry_attempt_attrs;
    std::vector<std::map<std::string, std::string>> retry_attrs;
    auto retry_meter = std::make_shared<NiceMock<MockMeter>>();
    EXPECT_CALL(*retry_meter, CreateUInt64Counter)
        .WillRepeatedly([](opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view) {
          return std::make_unique<NiceMock<MockCounter<std::uint64_t>>>();
        });
    ON_CALL(*retry_meter, CreateDoubleHistogram)
        .WillByDefault([](opentelemetry::nostd::string_view,
                          opentelemetry::nostd::string_view,
                          opentelemetry::nostd::string_view) {
          return std::make_unique<NiceMock<MockHistogram<double>>>();
        });
    ON_CALL(*retry_meter, CreateUInt64Histogram)
        .WillByDefault([](opentelemetry::nostd::string_view,
                          opentelemetry::nostd::string_view,
                          opentelemetry::nostd::string_view) {
          return std::make_unique<NiceMock<MockHistogram<std::uint64_t>>>();
        });
    auto ops_counter = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, _, _)).WillRepeatedly([&] {
      ++retry_op_count;
    });
    auto attempts_counter = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*attempts_counter, Add(std::uint64_t{1}, _, _))
        .WillRepeatedly([&](std::uint64_t,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const&) {
          retry_attempt_attrs.push_back(
              storage::testing::ExtractMetricAttrs(kv).strings);
        });
    auto retries_counter = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*retries_counter, Add(std::uint64_t{1}, _, _))
        .WillRepeatedly([&](std::uint64_t,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const&) {
          retry_attrs.push_back(storage::testing::ExtractStringMetricAttrs(kv));
        });
    EXPECT_CALL(*retry_meter,
                CreateUInt64Counter(Eq("gcp.storage.client.operations"), _, _))
        .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                                opentelemetry::metrics::Counter<std::uint64_t>>(
            ops_counter.release()))));
    EXPECT_CALL(*retry_meter,
                CreateUInt64Counter(Eq("gcp.storage.client.attempts"), _, _))
        .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                                opentelemetry::metrics::Counter<std::uint64_t>>(
            attempts_counter.release()))));
    EXPECT_CALL(*retry_meter,
                CreateUInt64Counter(Eq("gcp.storage.client.retries"), _, _))
        .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                                opentelemetry::metrics::Counter<std::uint64_t>>(
            retries_counter.release()))));
    auto retry_provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*retry_provider, GetMeter)
        .WillRepeatedly(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                retry_meter)));
    Client retry_client(
        Options{}
            .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
            .set<RestEndpointOption>("http://127.0.0.1:1")
            .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(1).clone())
            .set<BackoffPolicyOption>(
                ExponentialBackoffPolicy(std::chrono::milliseconds(0),
                                         std::chrono::milliseconds(0), 2.0)
                    .clone())
            .set<LoggingComponentsOption>({})
            .set<storage_experimental::EnableOTelMetricsOption>(true)
            .set<OTelMeterProviderOption>(
                opentelemetry::nostd::shared_ptr<
                    opentelemetry::metrics::MeterProvider>(retry_provider)));
    EXPECT_THAT(retry_client.GetBucketMetadata("test-bucket"),
                testing_util::StatusIs(StatusCode::kUnavailable));
    EXPECT_EQ(retry_op_count, 1);
    ASSERT_EQ(retry_attempt_attrs.size(), 2U);
    ASSERT_EQ(retry_attrs.size(), 1U);
    EXPECT_FALSE(retry_attempt_attrs[0]["error.type"].empty());
    EXPECT_NE(retry_attempt_attrs[0]["error.type"], "OK");
    EXPECT_EQ(retry_attrs[0]["error.type"],
              retry_attempt_attrs[0]["error.type"]);
  }

  // 2. Opening `Client::ReadObject()` triggers `stream.peek()`, so closing
  // immediately still records the peeked bytes pulled from `ObjectReadSource`.
  std::vector<std::uint64_t> resp_bytes;
  std::vector<std::map<std::string, std::string>> resp_attrs;
  auto resp_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*resp_hist, Record(_, _, _))
      .WillRepeatedly([&](std::uint64_t v,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        resp_bytes.push_back(v);
        resp_attrs.push_back(storage::testing::ExtractStringMetricAttrs(kv));
      });
  auto read_meter = std::make_shared<NiceMock<MockMeter>>();
  EXPECT_CALL(*read_meter, CreateUInt64Histogram)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockHistogram<std::uint64_t>>>();
      });
  EXPECT_CALL(*read_meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.response.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Histogram<std::uint64_t>>(
          resp_hist.release()))));
  auto read_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*read_provider, GetMeter)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              read_meter)));
  auto mock = std::make_shared<MockClient>();
  Options const read_opts =
      internal::DefaultOptions()
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<storage_experimental::EnableOTelMetricsOption>(true);
  EXPECT_CALL(*mock, options).WillRepeatedly(Return(read_opts));
  auto src = std::make_unique<MockObjectReadSource>();
  bool is_open = true;
  EXPECT_CALL(*src, IsOpen).WillRepeatedly([&] { return is_open; });
  EXPECT_CALL(*src, Read).WillOnce([&](char* buf, std::size_t n) {
    std::size_t constexpr kLen = 5;
    if (n < kLen) {
      ADD_FAILURE() << "buffer too small: " << n;
      return StatusOr<internal::ReadSourceResult>(
          Status(StatusCode::kInvalidArgument, "buffer too small"));
    }
    std::memcpy(buf, "hello", kLen);
    return StatusOr<internal::ReadSourceResult>(
        internal::ReadSourceResult{kLen, {}});
  });
  EXPECT_CALL(*src, Close).WillOnce([&] {
    is_open = false;
    return internal::HttpResponse{200, {}, {}};
  });
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(
          ByMove(std::unique_ptr<internal::ObjectReadSource>(std::move(src)))));
  auto payload_metrics = std::make_shared<storage_internal::PayloadMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          read_provider),
      "storage.googleapis.com", "http");
  Client read_client = ClientImplDetails::CreateWithoutDecorations(
      storage_internal::MakeMetricsConnection(mock, nullptr, payload_metrics));
  {
    ObjectReadStream stream = read_client.ReadObject("b", "o");
    stream.Close();
  }
  ASSERT_THAT(resp_bytes, ElementsAre(5U));
  EXPECT_EQ(resp_attrs[0]["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(resp_attrs[0]["gcp.client.method"], "Client::ReadObject");
  EXPECT_EQ(resp_attrs[0]["server.address"], "storage.googleapis.com");

  // 3. `Client::UploadFile()` (small file) and `Client::DownloadToFile()` set
  // `ClientMethodOverrideOption` when `StandardOperationMetricsOption` is set.
  {
    std::vector<std::map<std::string, std::string>> file_ops;
    auto f_meter = std::make_shared<NiceMock<MockMeter>>();
    auto f_op = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*f_op, Add(std::uint64_t{1}, _, _))
        .WillRepeatedly([&](std::uint64_t,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const&) {
          file_ops.push_back(storage::testing::ExtractStringMetricAttrs(kv));
        });
    EXPECT_CALL(*f_meter, CreateUInt64Counter)
        .WillRepeatedly([](opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view) {
          return std::make_unique<NiceMock<MockCounter<std::uint64_t>>>();
        });
    EXPECT_CALL(*f_meter,
                CreateUInt64Counter(Eq("gcp.storage.client.operations"), _, _))
        .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                                opentelemetry::metrics::Counter<std::uint64_t>>(
            f_op.release()))));
    std::vector<std::map<std::string, std::string>> file_durs;
    std::vector<std::map<std::string, std::string>> file_req_sizes;
    std::vector<std::map<std::string, std::string>> file_resp_sizes;
    auto f_dur = std::make_unique<MockHistogram<double>>();
    EXPECT_CALL(*f_dur, Record(_, _, _))
        .WillRepeatedly([&](double,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const&) {
          file_durs.push_back(storage::testing::ExtractStringMetricAttrs(kv));
        });
    auto f_req = std::make_unique<MockHistogram<std::uint64_t>>();
    EXPECT_CALL(*f_req, Record(_, _, _))
        .WillRepeatedly([&](std::uint64_t,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const&) {
          file_req_sizes.push_back(
              storage::testing::ExtractStringMetricAttrs(kv));
        });
    auto f_resp = std::make_unique<MockHistogram<std::uint64_t>>();
    EXPECT_CALL(*f_resp, Record(_, _, _))
        .WillRepeatedly([&](std::uint64_t,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const&) {
          file_resp_sizes.push_back(
              storage::testing::ExtractStringMetricAttrs(kv));
        });
    EXPECT_CALL(*f_meter, CreateDoubleHistogram)
        .WillRepeatedly([](opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view) {
          return std::make_unique<NiceMock<MockHistogram<double>>>();
        });
    EXPECT_CALL(*f_meter,
                CreateDoubleHistogram(Eq("gcp.client.request.duration"), _, _))
        .WillOnce(Return(ByMove(
            opentelemetry::nostd::unique_ptr<
                opentelemetry::metrics::Histogram<double>>(f_dur.release()))));
    EXPECT_CALL(*f_meter, CreateUInt64Histogram)
        .WillRepeatedly([](opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view,
                           opentelemetry::nostd::string_view) {
          return std::make_unique<NiceMock<MockHistogram<std::uint64_t>>>();
        });
    EXPECT_CALL(*f_meter, CreateUInt64Histogram(
                              Eq("gcp.storage.client.request.body.size"), _, _))
        .WillOnce(
            Return(ByMove(opentelemetry::nostd::unique_ptr<
                          opentelemetry::metrics::Histogram<std::uint64_t>>(
                f_req.release()))));
    EXPECT_CALL(*f_meter,
                CreateUInt64Histogram(
                    Eq("gcp.storage.client.response.body.size"), _, _))
        .WillOnce(
            Return(ByMove(opentelemetry::nostd::unique_ptr<
                          opentelemetry::metrics::Histogram<std::uint64_t>>(
                f_resp.release()))));
    auto f_prov = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*f_prov, GetMeter)
        .WillRepeatedly(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                f_meter)));
    Options f_opts =
        internal::DefaultOptions()
            .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
            .set<storage_experimental::EnableOTelMetricsOption>(true)
            .set<OTelMeterProviderOption>(
                opentelemetry::nostd::shared_ptr<
                    opentelemetry::metrics::MeterProvider>(f_prov));
    storage_internal::StandardOperationMetrics f_metrics =
        storage_internal::MakeStandardOperationMetrics(
            f_opts, "http", "https://storage.googleapis.com");
    f_opts.set<storage_internal::StandardOperationMetricsOption>(f_metrics)
        .set<UserProjectOption>("marker-proj");
    auto f_mock = std::make_shared<MockClient>();
    EXPECT_CALL(*f_mock, options).WillRepeatedly(Return(f_opts));

    storage::testing::TempFile const tmp("abc");

    EXPECT_CALL(*f_mock, UploadFileSimple).WillOnce([] {
      return StatusOr<std::unique_ptr<std::string>>(
          std::make_unique<std::string>("abc"));
    });
    EXPECT_CALL(*f_mock, InsertObjectMedia).WillOnce([] {
      Options const& cur = google::cloud::internal::CurrentOptions();
      EXPECT_EQ(cur.get<UserProjectOption>(), "marker-proj");
      EXPECT_TRUE(cur.has<storage_internal::ClientMethodOverrideOption>());
      return ObjectMetadata{};
    });
    bool dl_open = true;
    int dl_reads = 0;
    auto dl_src = std::make_unique<MockObjectReadSource>();
    EXPECT_CALL(*dl_src, IsOpen).WillRepeatedly([&] { return dl_open; });
    EXPECT_CALL(*dl_src, Read).WillRepeatedly([&](char* buf, std::size_t n) {
      ++dl_reads;
      if (dl_reads == 1 && n >= 2U) {
        buf[0] = 'x';
        buf[1] = 'y';
        return internal::ReadSourceResult{2, {}};
      }
      dl_open = false;
      return internal::ReadSourceResult{0, {}};
    });
    EXPECT_CALL(*f_mock, ReadObject)
        .WillOnce([&] {
          Options const& cur = google::cloud::internal::CurrentOptions();
          EXPECT_EQ(cur.get<UserProjectOption>(), "marker-proj");
          EXPECT_TRUE(cur.has<storage_internal::ClientMethodOverrideOption>());
          return StatusOr<std::unique_ptr<internal::ObjectReadSource>>(
              std::move(dl_src));
        })
        .WillOnce([] {
          Options const& cur = google::cloud::internal::CurrentOptions();
          EXPECT_EQ(cur.get<UserProjectOption>(), "marker-proj");
          EXPECT_TRUE(cur.has<storage_internal::ClientMethodOverrideOption>());
          return StatusOr<std::unique_ptr<internal::ObjectReadSource>>(
              Status(StatusCode::kNotFound, "missing"));
        });
    EXPECT_CALL(*f_mock, DownloadStreamToFile)
        .WillOnce([](ObjectReadStream stream, std::string const&,
                     internal::ReadObjectRangeRequest const&) {
          Options const& cur = google::cloud::internal::CurrentOptions();
          EXPECT_EQ(cur.get<UserProjectOption>(), "marker-proj");
          EXPECT_FALSE(cur.has<storage_internal::ClientMethodOverrideOption>());
          std::string const contents(std::istreambuf_iterator<char>(stream),
                                     {});
          EXPECT_EQ(contents, "xy");
          return Status{};
        });
    Client f_client = ClientImplDetails::CreateWithoutDecorations(
        storage_internal::MakeMetricsConnection(
            f_mock, f_metrics.operation_metrics, f_metrics.payload_metrics));
    ASSERT_STATUS_OK(f_client.UploadFile(tmp.name(), "b", "o"));
    ASSERT_STATUS_OK(f_client.DownloadToFile("b", "o", tmp.name()));
    EXPECT_THAT(f_client.DownloadToFile("b", "o", tmp.name()),
                testing_util::StatusIs(StatusCode::kNotFound));
    EXPECT_GE(dl_reads, 2);
    ASSERT_EQ(file_ops.size(), 3U);
    EXPECT_EQ(file_ops[0]["gcp.client.method"], "Client::UploadFile");
    EXPECT_EQ(file_ops[1]["gcp.client.method"], "Client::DownloadToFile");
    EXPECT_EQ(file_ops[2]["gcp.client.method"], "Client::DownloadToFile");
    EXPECT_EQ(file_ops[2]["error.type"], "NOT_FOUND");
    ASSERT_EQ(file_durs.size(), 3U);
    EXPECT_EQ(file_durs[0]["gcp.client.method"], "Client::UploadFile");
    EXPECT_EQ(file_durs[1]["gcp.client.method"], "Client::DownloadToFile");
    EXPECT_EQ(file_durs[2]["gcp.client.method"], "Client::DownloadToFile");
    ASSERT_EQ(file_req_sizes.size(), 1U);
    EXPECT_EQ(file_req_sizes[0]["gcp.client.method"], "Client::UploadFile");
    ASSERT_EQ(file_resp_sizes.size(), 1U);
    EXPECT_EQ(file_resp_sizes[0]["gcp.client.method"],
              "Client::DownloadToFile");

    // Suppressed metrics do not push a `ClientMethodOverrideOption` span.
    Options const supp_opts =
        Options(f_opts).set<storage_internal::SuppressOperationMetricsOption>(
            true);
    auto supp_mock = std::make_shared<MockClient>();
    EXPECT_CALL(*supp_mock, options).WillRepeatedly(Return(supp_opts));
    EXPECT_CALL(*supp_mock, UploadFileSimple).WillOnce([] {
      return StatusOr<std::unique_ptr<std::string>>(
          std::make_unique<std::string>("abc"));
    });
    EXPECT_CALL(*supp_mock, InsertObjectMedia).WillOnce([] {
      Options const& cur = google::cloud::internal::CurrentOptions();
      EXPECT_EQ(cur.get<UserProjectOption>(), "marker-proj");
      EXPECT_FALSE(cur.has<storage_internal::ClientMethodOverrideOption>());
      return ObjectMetadata{};
    });
    EXPECT_CALL(*supp_mock, ReadObject).WillOnce([] {
      Options const& cur = google::cloud::internal::CurrentOptions();
      EXPECT_EQ(cur.get<UserProjectOption>(), "marker-proj");
      EXPECT_FALSE(cur.has<storage_internal::ClientMethodOverrideOption>());
      return StatusOr<std::unique_ptr<internal::ObjectReadSource>>(
          Status(StatusCode::kNotFound, "missing"));
    });
    Client supp_client = ClientImplDetails::CreateWithoutDecorations(
        storage_internal::MakeMetricsConnection(
            supp_mock, f_metrics.operation_metrics, f_metrics.payload_metrics));
    ASSERT_STATUS_OK(supp_client.UploadFile(tmp.name(), "b", "o"));
    EXPECT_THAT(supp_client.DownloadToFile("b", "o", tmp.name()),
                testing_util::StatusIs(StatusCode::kNotFound));
    EXPECT_EQ(file_ops.size(), 3U);
    EXPECT_EQ(file_durs.size(), 3U);
    EXPECT_EQ(file_req_sizes.size(), 1U);
    EXPECT_EQ(file_resp_sizes.size(), 1U);

    // Unset `StandardOperationMetricsOption` also avoids pushing an override
    // span.
    Options unset_opts = f_opts;
    unset_opts.unset<storage_internal::StandardOperationMetricsOption>();
    auto unset_mock = std::make_shared<MockClient>();
    EXPECT_CALL(*unset_mock, options).WillRepeatedly(Return(unset_opts));
    EXPECT_CALL(*unset_mock, UploadFileSimple).WillOnce([] {
      return StatusOr<std::unique_ptr<std::string>>(
          std::make_unique<std::string>("abc"));
    });
    EXPECT_CALL(*unset_mock, InsertObjectMedia).WillOnce([] {
      Options const& cur = google::cloud::internal::CurrentOptions();
      EXPECT_EQ(cur.get<UserProjectOption>(), "marker-proj");
      EXPECT_FALSE(cur.has<storage_internal::ClientMethodOverrideOption>());
      return ObjectMetadata{};
    });
    EXPECT_CALL(*unset_mock, ReadObject).WillOnce([] {
      Options const& cur = google::cloud::internal::CurrentOptions();
      EXPECT_EQ(cur.get<UserProjectOption>(), "marker-proj");
      EXPECT_FALSE(cur.has<storage_internal::ClientMethodOverrideOption>());
      return StatusOr<std::unique_ptr<internal::ObjectReadSource>>(
          Status(StatusCode::kNotFound, "missing"));
    });
    Client unset_client =
        ClientImplDetails::CreateWithoutDecorations(unset_mock);
    ASSERT_STATUS_OK(unset_client.UploadFile(tmp.name(), "b", "o"));
    EXPECT_THAT(unset_client.DownloadToFile("b", "o", tmp.name()),
                testing_util::StatusIs(StatusCode::kNotFound));
  }
}

TEST_F(ClientTest, OTelListPaginationClientMethodOverride) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MockClient;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetrics;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::google::cloud::testing_util::MockCounter;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockMeter;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::_;
  using ::testing::ByMove;
  using ::testing::Eq;
  using ::testing::NiceMock;

  std::vector<std::map<std::string, std::string>> ops;
  std::vector<std::map<std::string, std::string>> durs;
  auto ops_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([&](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        ops.push_back(ExtractStringMetricAttrs(kv));
      });
  auto dur_hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*dur_hist, Record(_, _, _))
      .WillRepeatedly([&](double,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        durs.push_back(ExtractStringMetricAttrs(kv));
      });
  auto meter = std::make_shared<NiceMock<MockMeter>>();
  EXPECT_CALL(*meter, CreateUInt64Counter)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockCounter<std::uint64_t>>>();
      });
  EXPECT_CALL(*meter,
              CreateUInt64Counter(Eq("gcp.storage.client.operations"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          ops_counter.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockHistogram<double>>>();
      });
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(Eq("gcp.client.request.duration"), _, _))
      .WillOnce(Return(ByMove(
          opentelemetry::nostd::unique_ptr<
              opentelemetry::metrics::Histogram<double>>(dur_hist.release()))));
  ON_CALL(*meter, CreateUInt64Histogram)
      .WillByDefault([](opentelemetry::nostd::string_view,
                        opentelemetry::nostd::string_view,
                        opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockHistogram<std::uint64_t>>>();
      });
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  Options opts = internal::DefaultOptions()
                     .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
                     .set<storage_experimental::EnableOTelMetricsOption>(true)
                     .set<OTelMeterProviderOption>(
                         opentelemetry::nostd::shared_ptr<
                             opentelemetry::metrics::MeterProvider>(provider));
  StandardOperationMetrics const metrics =
      storage_internal::MakeStandardOperationMetrics(
          opts, "http", "https://storage.googleapis.com");
  opts.set<StandardOperationMetricsOption>(metrics);

  auto mock = std::make_shared<MockClient>();
  EXPECT_CALL(*mock, options).WillRepeatedly(Return(opts));
  EXPECT_CALL(*mock, ListObjects)
      .WillOnce([](internal::ListObjectsRequest const& r) {
        EXPECT_TRUE(r.page_token().empty());
        internal::ListObjectsResponse res;
        res.next_page_token = "page-2";
        res.items.emplace_back();
        return StatusOr<internal::ListObjectsResponse>(std::move(res));
      })
      .WillOnce([](internal::ListObjectsRequest const& r) {
        EXPECT_EQ(r.page_token(), "page-2");
        internal::ListObjectsResponse res;
        res.prefixes.emplace_back("dir/");
        return StatusOr<internal::ListObjectsResponse>(std::move(res));
      })
      .WillOnce([](internal::ListObjectsRequest const&) {
        internal::ListObjectsResponse res;
        res.items.emplace_back();
        return StatusOr<internal::ListObjectsResponse>(std::move(res));
      });
  EXPECT_CALL(*mock, ListBuckets)
      .WillOnce([](internal::ListBucketsRequest const& r) {
        EXPECT_TRUE(r.page_token().empty());
        internal::ListBucketsResponse res;
        res.next_page_token = "b-page-2";
        res.items.emplace_back();
        return StatusOr<internal::ListBucketsResponse>(std::move(res));
      })
      .WillOnce([](internal::ListBucketsRequest const& r) {
        EXPECT_EQ(r.page_token(), "b-page-2");
        internal::ListBucketsResponse res;
        res.items.emplace_back();
        return StatusOr<internal::ListBucketsResponse>(std::move(res));
      });

  Client client = ClientImplDetails::CreateWithoutDecorations(
      storage_internal::MakeMetricsConnection(mock, metrics.operation_metrics,
                                              metrics.payload_metrics));

  // Subsequent pages of `ListObjectsAndPrefixes()` retain the override label.
  int object_entries = 0;
  for (StatusOr<ObjectOrPrefix> const& entry :
       client.ListObjectsAndPrefixes("b")) {
    ASSERT_STATUS_OK(entry);
    ++object_entries;
  }
  EXPECT_EQ(object_entries, 2);
  // Plain `ListObjects()` keeps the default `Client::ListObjects` label.
  for (StatusOr<ObjectMetadata> const& entry : client.ListObjects("b")) {
    ASSERT_STATUS_OK(entry);
  }
  // Subsequent pages of `ListBucketsExtended()` retain the override label.
  int bucket_pages = 0;
  for (StatusOr<BucketsExtended> const& entry :
       client.ListBucketsExtended(OverrideDefaultProject("p"))) {
    ASSERT_STATUS_OK(entry);
    ++bucket_pages;
  }
  EXPECT_EQ(bucket_pages, 2);

  ASSERT_EQ(ops.size(), 5U);
  ASSERT_EQ(durs.size(), 5U);
  EXPECT_EQ(ops[0]["gcp.client.method"], "Client::ListObjectsAndPrefixes");
  EXPECT_EQ(ops[1]["gcp.client.method"], "Client::ListObjectsAndPrefixes");
  EXPECT_EQ(ops[2]["gcp.client.method"], "Client::ListObjects");
  EXPECT_EQ(ops[3]["gcp.client.method"], "Client::ListBucketsExtended");
  EXPECT_EQ(ops[4]["gcp.client.method"], "Client::ListBucketsExtended");
  EXPECT_EQ(durs[0]["gcp.client.method"], "Client::ListObjectsAndPrefixes");
  EXPECT_EQ(durs[1]["gcp.client.method"], "Client::ListObjectsAndPrefixes");
  EXPECT_EQ(durs[3]["gcp.client.method"], "Client::ListBucketsExtended");
  EXPECT_EQ(durs[4]["gcp.client.method"], "Client::ListBucketsExtended");
}

TEST_F(ClientTest, OTelRewriteObjectRecordsSingleEndToEndOperation) {
  using ::google::cloud::storage::testing::ExtractContextMarker;
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MockClient;
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetrics;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::google::cloud::testing_util::MockCounter;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockMeter;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::_;
  using ::testing::ByMove;
  using ::testing::Eq;
  using ::testing::Ge;
  using ::testing::NiceMock;

  struct RecordedOp {
    std::map<std::string, std::string> attrs;
    std::int64_t marker;
  };
  struct RecordedDur {
    double seconds;
    std::map<std::string, std::string> attrs;
    std::int64_t marker;
  };
  std::vector<RecordedOp> ops;
  std::vector<RecordedDur> durs;
  auto ops_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([&](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        ops.push_back(
            {ExtractStringMetricAttrs(kv), ExtractContextMarker(ctx)});
      });
  auto dur_hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*dur_hist, Record(_, _, _))
      .WillRepeatedly([&](double v,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        durs.push_back(
            {v, ExtractStringMetricAttrs(kv), ExtractContextMarker(ctx)});
      });
  auto meter = std::make_shared<NiceMock<MockMeter>>();
  EXPECT_CALL(*meter, CreateUInt64Counter)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockCounter<std::uint64_t>>>();
      });
  EXPECT_CALL(*meter,
              CreateUInt64Counter(Eq("gcp.storage.client.operations"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          ops_counter.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockHistogram<double>>>();
      });
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(Eq("gcp.client.request.duration"), _, _))
      .WillOnce(Return(ByMove(
          opentelemetry::nostd::unique_ptr<
              opentelemetry::metrics::Histogram<double>>(dur_hist.release()))));
  ON_CALL(*meter, CreateUInt64Histogram)
      .WillByDefault([](opentelemetry::nostd::string_view,
                        opentelemetry::nostd::string_view,
                        opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockHistogram<std::uint64_t>>>();
      });
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  Options opts = internal::DefaultOptions()
                     .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
                     .set<storage_experimental::EnableOTelMetricsOption>(true)
                     .set<OTelMeterProviderOption>(
                         opentelemetry::nostd::shared_ptr<
                             opentelemetry::metrics::MeterProvider>(provider));
  StandardOperationMetrics const metrics =
      storage_internal::MakeStandardOperationMetrics(
          opts, "http", "https://storage.googleapis.com");
  opts.set<StandardOperationMetricsOption>(metrics);

  auto mock = std::make_shared<MockClient>();
  EXPECT_CALL(*mock, options).WillRepeatedly(Return(opts));
  Client client = ClientImplDetails::CreateWithoutDecorations(
      storage_internal::MakeMetricsConnection(mock, metrics.operation_metrics,
                                              metrics.payload_metrics));

  // Two-step rewrite where step 1 returns `done=false` and step 2 fails must
  // record a single failed operation (not an intermediate `OK` plus failure).
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([&](internal::RewriteObjectRequest const&) {
        EXPECT_TRUE(ops.empty());
        return StatusOr<internal::RewriteObjectResponse>(
            internal::RewriteObjectResponse{5, 10, false, "tok-1", {}});
      })
      .WillOnce([&](internal::RewriteObjectRequest const& r) {
        EXPECT_EQ(r.rewrite_token(), "tok-1");
        EXPECT_TRUE(ops.empty());
        return StatusOr<internal::RewriteObjectResponse>(
            Status(StatusCode::kPermissionDenied, "denied"));
      });
  {
    opentelemetry::context::Context const ctx("trace_marker",
                                              static_cast<std::int64_t>(77));
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(ctx);
    EXPECT_THAT(
        client.RewriteObjectBlocking("src-b", "src-o", "dst-b", "dst-o"),
        testing_util::StatusIs(StatusCode::kPermissionDenied));
  }
  ASSERT_EQ(ops.size(), 1U);
  ASSERT_EQ(durs.size(), 1U);
  EXPECT_EQ(ops[0].attrs["gcp.storage.operation"], "RewriteObject");
  EXPECT_EQ(ops[0].attrs["gcp.client.method"], "Client::RewriteObject");
  EXPECT_EQ(ops[0].attrs["error.type"], "PERMISSION_DENIED");
  EXPECT_EQ(ops[0].marker, 77);
  EXPECT_EQ(durs[0].attrs["gcp.storage.operation"], "RewriteObject");
  EXPECT_EQ(durs[0].attrs["gcp.client.method"], "Client::RewriteObject");
  EXPECT_EQ(durs[0].attrs["rpc.method"],
            "google.storage.v2.Storage/RewriteObject");
  EXPECT_EQ(durs[0].attrs["error.type"], "PERMISSION_DENIED");
  EXPECT_THAT(durs[0].seconds, Ge(0.0));
  EXPECT_EQ(durs[0].marker, 77);

  // Two-step rewrite driven via explicit `Iterate()` calls preserves step 1's
  // context across step 2 and records one `OK` operation on completion.
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([&](internal::RewriteObjectRequest const&) {
        return StatusOr<internal::RewriteObjectResponse>(
            internal::RewriteObjectResponse{5, 10, false, "tok-2", {}});
      })
      .WillOnce([&](internal::RewriteObjectRequest const& r) {
        EXPECT_EQ(r.rewrite_token(), "tok-2");
        EXPECT_EQ(ops.size(), 1U);
        return StatusOr<internal::RewriteObjectResponse>(
            internal::RewriteObjectResponse{10, 10, true, "",
                                            ObjectMetadata{}});
      });
  {
    ObjectRewriter rewriter =
        client.RewriteObject("src-b", "src-o", "dst-b", "dst-o");
    {
      opentelemetry::context::Context const step1_ctx(
          "trace_marker", static_cast<std::int64_t>(88));
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          step1_token =
              opentelemetry::context::RuntimeContext::Attach(step1_ctx);
      StatusOr<RewriteProgress> step1 = rewriter.Iterate();
      ASSERT_STATUS_OK(step1);
      EXPECT_FALSE(step1->done);
    }
    StatusOr<RewriteProgress> step2 = rewriter.Iterate();
    ASSERT_STATUS_OK(step2);
    EXPECT_TRUE(step2->done);
  }
  ASSERT_EQ(ops.size(), 2U);
  ASSERT_EQ(durs.size(), 2U);
  EXPECT_EQ(ops[1].attrs["error.type"], "OK");
  EXPECT_EQ(ops[1].marker, 88);
  EXPECT_EQ(durs[1].attrs["error.type"], "OK");
  EXPECT_EQ(durs[1].marker, 88);

  // An unused `ObjectRewriter` records nothing; dropping one after `done=false`
  // records a single `CANCELLED` operation even if the connection retains a
  // snapshot of `CurrentOptions()`.
  {
    ObjectRewriter unused =
        client.RewriteObject("src-b", "src-o", "dst-b", "dst-o");
    (void)unused;
  }
  EXPECT_EQ(ops.size(), 2U);
  google::cloud::internal::ImmutableOptions retained_opts;
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([&retained_opts](internal::RewriteObjectRequest const&) {
        retained_opts = google::cloud::internal::SaveCurrentOptions();
        return StatusOr<internal::RewriteObjectResponse>(
            internal::RewriteObjectResponse{5, 10, false, "tok-3", {}});
      });
  {
    ObjectRewriter abandoned =
        client.RewriteObject("src-b", "src-o", "dst-b", "dst-o");
    StatusOr<RewriteProgress> step = abandoned.Iterate();
    ASSERT_STATUS_OK(step);
    EXPECT_FALSE(step->done);
    EXPECT_EQ(ops.size(), 2U);
  }
  EXPECT_NE(retained_opts, nullptr);
  ASSERT_EQ(ops.size(), 3U);
  ASSERT_EQ(durs.size(), 3U);
  EXPECT_EQ(ops[2].attrs["error.type"], "CANCELLED");

  // Copying an in-progress `ObjectRewriter` keeps copy and original metrics
  // state independent: an uniterated copy records nothing, while an iterated
  // copy records its own completion without racing or suppressing the original.
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce(Return(StatusOr<internal::RewriteObjectResponse>(
          internal::RewriteObjectResponse{5, 10, false, "tok-4", {}})))
      .WillOnce(Return(StatusOr<internal::RewriteObjectResponse>(
          internal::RewriteObjectResponse{10, 10, true, "", ObjectMetadata{}})))
      .WillOnce(Return(StatusOr<internal::RewriteObjectResponse>(
          internal::RewriteObjectResponse{10, 10, true, "",
                                          ObjectMetadata{}})));
  {
    ObjectRewriter original =
        client.RewriteObject("src-b", "src-o", "dst-b", "dst-o");
    ASSERT_STATUS_OK(original.Iterate());
    {
      ObjectRewriter uniterated_copy = original;
      (void)uniterated_copy;
    }
    EXPECT_EQ(ops.size(), 3U);
    ObjectRewriter active_copy = original;
    ASSERT_STATUS_OK(active_copy.Iterate());
    ASSERT_EQ(ops.size(), 4U);
    EXPECT_EQ(ops[3].attrs["error.type"], "OK");
    ASSERT_STATUS_OK(original.Iterate());
    ASSERT_EQ(ops.size(), 5U);
    EXPECT_EQ(ops[4].attrs["error.type"], "OK");
  }

  // `SuppressOperationMetricsOption` suppresses `ObjectRewriter` recording.
  Options const supp_opts =
      Options(opts).set<storage_internal::SuppressOperationMetricsOption>(true);
  auto supp_mock = std::make_shared<MockClient>();
  EXPECT_CALL(*supp_mock, options).WillRepeatedly(Return(supp_opts));
  EXPECT_CALL(*supp_mock, RewriteObject)
      .WillOnce(Return(StatusOr<internal::RewriteObjectResponse>(
          internal::RewriteObjectResponse{10, 10, true, "",
                                          ObjectMetadata{}})));
  Client supp_client = ClientImplDetails::CreateWithoutDecorations(
      storage_internal::MakeMetricsConnection(
          supp_mock, metrics.operation_metrics, metrics.payload_metrics));
  ASSERT_STATUS_OK(
      supp_client.RewriteObjectBlocking("src-b", "src-o", "dst-b", "dst-o"));
  EXPECT_EQ(ops.size(), 5U);
}

struct RecordedUploadOp {
  std::map<std::string, std::string> attrs;
  std::int64_t marker;
};

struct RecordedUploadDur {
  double seconds;
  std::map<std::string, std::string> attrs;
  std::int64_t marker;
};

struct RecordedUploadPayload {
  std::uint64_t bytes;
  std::map<std::string, std::string> attrs;
  std::int64_t marker;
};

struct UploadMetricsHarness {
  std::vector<RecordedUploadOp> ops;
  std::vector<RecordedUploadDur> durs;
  std::vector<RecordedUploadPayload> req_payloads;
  Options opts;
};

std::unique_ptr<UploadMetricsHarness> MakeUploadMetricsHarness() {
  using ::google::cloud::storage_internal::OTelMeterProviderOption;
  using ::google::cloud::storage_internal::StandardOperationMetrics;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::google::cloud::testing_util::MockCounter;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockMeter;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::_;
  using ::testing::ByMove;
  using ::testing::Eq;

  auto harness = std::make_unique<UploadMetricsHarness>();
  UploadMetricsHarness* raw = harness.get();
  auto ops_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([raw](std::uint64_t,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const& ctx) {
        raw->ops.push_back({testing::ExtractStringMetricAttrs(kv),
                            testing::ExtractContextMarker(ctx)});
      });
  auto dur_hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*dur_hist, Record(_, _, _))
      .WillRepeatedly([raw](double v,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const& ctx) {
        raw->durs.push_back({v, testing::ExtractStringMetricAttrs(kv),
                             testing::ExtractContextMarker(ctx)});
      });
  auto req_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*req_hist, Record(_, _, _))
      .WillRepeatedly([raw](std::uint64_t v,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const& ctx) {
        raw->req_payloads.push_back({v, testing::ExtractStringMetricAttrs(kv),
                                     testing::ExtractContextMarker(ctx)});
      });

  opentelemetry::nostd::shared_ptr<MockMeter> op_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*op_meter,
              CreateUInt64Counter(Eq("gcp.storage.client.operations"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          ops_counter.release()))));
  EXPECT_CALL(*op_meter,
              CreateDoubleHistogram(Eq("gcp.client.request.duration"), _, _))
      .WillOnce(Return(ByMove(
          opentelemetry::nostd::unique_ptr<
              opentelemetry::metrics::Histogram<double>>(dur_hist.release()))));
  opentelemetry::nostd::shared_ptr<MockMeter> payload_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(
      *payload_meter,
      CreateUInt64Histogram(Eq("gcp.storage.client.request.body.size"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Histogram<std::uint64_t>>(
          req_hist.release()))));
  EXPECT_CALL(
      *payload_meter,
      CreateUInt64Histogram(Eq("gcp.storage.client.response.body.size"), _, _))
      .WillOnce(
          Return(ByMove(opentelemetry::nostd::unique_ptr<
                        opentelemetry::metrics::Histogram<std::uint64_t>>{})));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              op_meter)))
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              payload_meter)));
  harness->opts = internal::DefaultOptions()
                      .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
                      .set<storage_experimental::EnableOTelMetricsOption>(true)
                      .set<OTelMeterProviderOption>(
                          opentelemetry::nostd::shared_ptr<
                              opentelemetry::metrics::MeterProvider>(provider));
  StandardOperationMetrics metrics =
      storage_internal::MakeStandardOperationMetrics(
          harness->opts, "http", "https://private.googleapis.com");
  harness->opts.set<StandardOperationMetricsOption>(std::move(metrics));
  return harness;
}

TEST_F(ClientTest, OTelWriteObjectRecordsSuccessAndCreateFailure) {
  using ::google::cloud::storage::testing::MockClient;
  using ::google::cloud::storage_internal::StandardOperationMetrics;
  using ::google::cloud::storage_internal::StandardOperationMetricsOption;
  using ::testing::Ge;

  std::unique_ptr<UploadMetricsHarness> const harness =
      MakeUploadMetricsHarness();
  Options const& opts = harness->opts;
  std::vector<RecordedUploadOp>& ops = harness->ops;
  std::vector<RecordedUploadDur>& durs = harness->durs;
  std::vector<RecordedUploadPayload>& req_payloads = harness->req_payloads;

  auto mock = std::make_shared<MockClient>();
  EXPECT_CALL(*mock, options).WillRepeatedly(Return(opts));
  EXPECT_CALL(*mock, CreateResumableUpload)
      .WillOnce(Return(internal::CreateResumableUploadResponse{"upload-id"}))
      .WillOnce(Return(Status(StatusCode::kUnavailable,
                              "CURL error [6]=Couldn't resolve host name")))
      .WillOnce(
          Return(internal::CreateResumableUploadResponse{"upload-id-sup"}))
      .WillOnce(
          Return(internal::CreateResumableUploadResponse{"upload-id-off"}));
  EXPECT_CALL(*mock, UploadChunk).Times(3).WillRepeatedly([] {
    return internal::QueryResumableUploadResponse{
        std::nullopt, ObjectMetadata{}, {}};
  });

  Client client = ClientImplDetails::CreateWithoutDecorations(mock);
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{91}));
    ObjectWriteStream os = client.WriteObject("bucket", "obj");
    os << "hello";
    os.Close();
    EXPECT_STATUS_OK(os.last_status());
  }
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{92}));
    ObjectWriteStream os = client.WriteObject("bucket", "obj");
    EXPECT_TRUE(os.bad());
  }

  // SuppressOperationMetricsOption(true) suppresses recording even with
  // StandardOperationMetricsOption set (matching MetricsConnection).
  Options const disabled_opts =
      Options(opts).set<storage_internal::SuppressOperationMetricsOption>(true);
  auto disabled_mock = std::make_shared<MockClient>();
  EXPECT_CALL(*disabled_mock, options).WillRepeatedly(Return(disabled_opts));
  EXPECT_CALL(*disabled_mock, CreateResumableUpload)
      .WillOnce(Return(Status(StatusCode::kPermissionDenied, "denied")));
  Client disabled_client =
      ClientImplDetails::CreateWithoutDecorations(disabled_mock);
  {
    ObjectWriteStream os = disabled_client.WriteObject("bucket", "obj");
    EXPECT_TRUE(os.bad());
  }

  // Payload-only recorder still emits request.body.size on success and ignores
  // create failure without dereferencing operation_metrics.
  StandardOperationMetrics payload_only =
      opts.get<StandardOperationMetricsOption>();
  payload_only.operation_metrics.reset();
  Options const payload_only_opts =
      Options(opts).set<StandardOperationMetricsOption>(
          std::move(payload_only));
  auto payload_mock = std::make_shared<MockClient>();
  EXPECT_CALL(*payload_mock, options).WillRepeatedly(Return(payload_only_opts));
  EXPECT_CALL(*payload_mock, CreateResumableUpload)
      .WillOnce(Return(internal::CreateResumableUploadResponse{"upload-id-2"}))
      .WillOnce(Return(Status(StatusCode::kPermissionDenied, "denied")));
  EXPECT_CALL(*payload_mock, UploadChunk)
      .WillOnce(Return(internal::QueryResumableUploadResponse{
          std::nullopt, ObjectMetadata{}, {}}));
  Client payload_client =
      ClientImplDetails::CreateWithoutDecorations(payload_mock);
  {
    ObjectWriteStream os = payload_client.WriteObject("bucket", "obj");
    os << "abc";
    os.Close();
    EXPECT_STATUS_OK(os.last_status());
  }
  {
    ObjectWriteStream os = payload_client.WriteObject("bucket", "obj");
    EXPECT_TRUE(os.bad());
  }

  ASSERT_EQ(ops.size(), 2U);
  for (std::size_t i = 0; i < 2U; ++i) {
    SCOPED_TRACE(i);
    EXPECT_EQ(ops[i].attrs["gcp.storage.operation"], "WriteObject");
    EXPECT_EQ(ops[i].attrs["gcp.client.method"], "Client::WriteObject");
    EXPECT_EQ(ops[i].attrs["server.address"], "private.googleapis.com");
    EXPECT_EQ(ops[i].attrs["rpc.system.name"], "http");
  }
  EXPECT_EQ(ops[0].attrs["error.type"], "OK");
  EXPECT_EQ(ops[0].marker, 91);
  EXPECT_EQ(ops[1].attrs["error.type"], "DNS_FAILURE");
  EXPECT_EQ(ops[1].marker, 92);

  ASSERT_EQ(durs.size(), 2U);
  EXPECT_THAT(durs[0].seconds, Ge(0.0));
  EXPECT_EQ(durs[0].attrs["rpc.method"],
            "google.storage.v2.Storage/WriteObject");
  EXPECT_EQ(durs[0].attrs["error.type"], "OK");
  EXPECT_EQ(durs[0].marker, 91);
  EXPECT_THAT(durs[1].seconds, Ge(0.0));
  EXPECT_EQ(durs[1].attrs["rpc.method"],
            "google.storage.v2.Storage/WriteObject");
  EXPECT_EQ(durs[1].attrs["error.type"], "DNS_FAILURE");
  EXPECT_EQ(durs[1].marker, 92);

  ASSERT_EQ(req_payloads.size(), 2U);
  EXPECT_EQ(req_payloads[0].bytes, 5U);
  EXPECT_EQ(req_payloads[0].attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(req_payloads[0].attrs["gcp.client.method"], "Client::WriteObject");
  EXPECT_EQ(req_payloads[0].attrs["server.address"], "private.googleapis.com");
  EXPECT_EQ(req_payloads[1].bytes, 3U);
  EXPECT_EQ(req_payloads[1].attrs["server.address"], "private.googleapis.com");

  // `SuppressOperationMetricsOption(true)` suppresses a succeeding upload
  // through `Close()`, while per-call `EnableOTelMetricsOption(false)` still
  // records (construction-time opt-out omits `StandardOperationMetricsOption`).
  {
    ObjectWriteStream suppressed = client.WriteObject(
        "bucket", "suppressed",
        Options{}.set<storage_internal::SuppressOperationMetricsOption>(true));
    suppressed << "skip";
    suppressed.Close();
    EXPECT_STATUS_OK(suppressed.last_status());
  }
  EXPECT_EQ(ops.size(), 2U);
  EXPECT_EQ(durs.size(), 2U);
  EXPECT_EQ(req_payloads.size(), 2U);

  {
    ObjectWriteStream per_call_off = client.WriteObject(
        "bucket", "still-recorded",
        Options{}.set<storage_experimental::EnableOTelMetricsOption>(false));
    per_call_off << "ok";
    per_call_off.Close();
    EXPECT_STATUS_OK(per_call_off.last_status());
  }
  EXPECT_EQ(ops.size(), 3U);
  EXPECT_EQ(durs.size(), 3U);
  EXPECT_EQ(req_payloads.size(), 3U);
}

StatusOr<ObjectMetadata> RunResumableUploadWithOptions(
    std::shared_ptr<storage::testing::MockClient> const& mock,
    Options const& opts, std::string const& data,
    internal::ResumableUploadRequest const& req, std::int64_t marker) {
  EXPECT_CALL(*mock, options).WillRepeatedly(Return(opts));
  Client client = ClientImplDetails::CreateWithoutDecorations(mock);
  google::cloud::internal::OptionsSpan const span(opts);
  opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
      opentelemetry::context::RuntimeContext::Attach(
          opentelemetry::context::Context("trace_marker", marker));
  std::istringstream is(data);
  return internal::ClientImplDetails::UploadStreamResumable(client, is, req);
}

struct UploadStreamResumableCase {
  std::string name;
  std::function<void(storage::testing::MockClient&, std::size_t)> setup_mock;
  std::function<internal::ResumableUploadRequest()> make_request;
  std::function<std::string(std::size_t)> make_data;
  std::int64_t marker;
  StatusCode expected_code;
  std::string expected_msg_substr;
  std::string expected_error_type;
  std::function<std::optional<std::uint64_t>(std::size_t)> expected_payload;
};

class UploadStreamResumableMetricsTest
    : public ClientTest,
      public ::testing::WithParamInterface<UploadStreamResumableCase> {};

TEST_P(UploadStreamResumableMetricsTest, RecordsOperationAndPayloadMetrics) {
  using ::google::cloud::storage::testing::MockClient;
  using ::google::cloud::testing_util::StatusIs;
  using ::testing::Ge;
  using ::testing::HasSubstr;

  UploadStreamResumableCase const& tc = GetParam();
  std::unique_ptr<UploadMetricsHarness> const harness =
      MakeUploadMetricsHarness();
  std::size_t const quantum = internal::UploadChunkRequest::kChunkSizeQuantum;
  Options const opts =
      Options(harness->opts).set<UploadBufferSizeOption>(quantum);

  auto mock = std::make_shared<MockClient>();
  tc.setup_mock(*mock, quantum);

  StatusOr<ObjectMetadata> result = RunResumableUploadWithOptions(
      mock, opts, tc.make_data(quantum), tc.make_request(), tc.marker);
  if (tc.expected_code == StatusCode::kOk) {
    EXPECT_STATUS_OK(result);
  } else if (tc.expected_msg_substr.empty()) {
    EXPECT_THAT(result, StatusIs(tc.expected_code));
  } else {
    EXPECT_THAT(result,
                StatusIs(tc.expected_code, HasSubstr(tc.expected_msg_substr)));
  }

  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(harness->ops[0].attrs["gcp.client.method"], "Client::UploadFile");
  EXPECT_EQ(harness->ops[0].attrs["server.address"], "private.googleapis.com");
  EXPECT_EQ(harness->ops[0].attrs["rpc.system.name"], "http");
  EXPECT_EQ(harness->ops[0].attrs["error.type"], tc.expected_error_type);
  EXPECT_EQ(harness->ops[0].marker, tc.marker);

  ASSERT_EQ(harness->durs.size(), 1U);
  EXPECT_THAT(harness->durs[0].seconds, Ge(0.0));
  EXPECT_EQ(harness->durs[0].attrs["rpc.method"],
            "google.storage.v2.Storage/WriteObject");
  EXPECT_EQ(harness->durs[0].attrs["error.type"], tc.expected_error_type);
  EXPECT_EQ(harness->durs[0].marker, tc.marker);

  std::optional<std::uint64_t> const want_payload =
      tc.expected_payload(quantum);
  if (want_payload.has_value()) {
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, *want_payload);
    EXPECT_EQ(harness->req_payloads[0].marker, tc.marker);
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.storage.operation"],
              "WriteObject");
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
              "Client::UploadFile");
  } else {
    EXPECT_TRUE(harness->req_payloads.empty());
  }
}

std::vector<UploadStreamResumableCase> MakeUploadStreamResumableCases() {
  using ::google::cloud::storage::testing::MockClient;
  auto new_req = [] { return internal::ResumableUploadRequest("b", "o"); };
  auto resumed_req = [](std::string session_id) {
    return [session_id = std::move(session_id)] {
      internal::ResumableUploadRequest req("b", "o");
      req.set_multiple_options(UseResumableUploadSession(session_id));
      return req;
    };
  };
  auto no_payload = [](std::size_t) -> std::optional<std::uint64_t> {
    return std::nullopt;
  };
  return {
      UploadStreamResumableCase{
          "MultiChunkSuccess",
          [](MockClient& m, std::size_t q) {
            EXPECT_CALL(m, CreateResumableUpload)
                .WillOnce(Return(internal::CreateResumableUploadResponse{"u"}));
            EXPECT_CALL(m, UploadChunk)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    q, std::nullopt, {}}))
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    2 * q, std::nullopt, {}}))
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::nullopt, ObjectMetadata{}, {}}));
          },
          new_req,
          [](std::size_t q) { return std::string(2 * q + 7, 'a'); },
          11,
          StatusCode::kOk,
          "",
          "OK",
          [](std::size_t q) -> std::optional<std::uint64_t> {
            return 2 * q + 7;
          },
      },
      UploadStreamResumableCase{
          "AlreadyFinalizedResume",
          [](MockClient& m, std::size_t) {
            EXPECT_CALL(m, QueryResumableUpload)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::nullopt, ObjectMetadata{}, {}}));
          },
          resumed_req("u-done"),
          [](std::size_t) { return std::string("ignored"); },
          12,
          StatusCode::kOk,
          "",
          "OK",
          [](std::size_t) -> std::optional<std::uint64_t> { return 0; },
      },
      UploadStreamResumableCase{
          "CreateOrResumeFailure",
          [](MockClient& m, std::size_t) {
            EXPECT_CALL(m, CreateResumableUpload)
                .WillOnce(
                    Return(Status(StatusCode::kPermissionDenied, "denied")));
          },
          new_req,
          [](std::size_t) { return std::string("hello"); },
          13,
          StatusCode::kPermissionDenied,
          "",
          "PERMISSION_DENIED",
          no_payload,
      },
      UploadStreamResumableCase{
          "UploadLimitExceeded",
          [](MockClient& m, std::size_t) {
            EXPECT_CALL(m, QueryResumableUpload)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::uint64_t{10}, std::nullopt, {}}));
          },
          [] {
            internal::ResumableUploadRequest req("b", "o");
            req.set_multiple_options(UseResumableUploadSession("u-limit"),
                                     UploadLimit(5));
            return req;
          },
          [](std::size_t) { return std::string("ignored"); },
          14,
          StatusCode::kOutOfRange,
          "",
          "OUT_OF_RANGE",
          no_payload,
      },
      UploadStreamResumableCase{
          "SecondChunkFailureRecordsFirstChunk",
          [](MockClient& m, std::size_t q) {
            EXPECT_CALL(m, CreateResumableUpload)
                .WillOnce(Return(internal::CreateResumableUploadResponse{"u"}));
            EXPECT_CALL(m, UploadChunk)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    q, std::nullopt, {}}))
                .WillOnce(Return(
                    Status(StatusCode::kUnavailable,
                           "CURL error [6]=Couldn't resolve host name")));
          },
          new_req,
          [](std::size_t q) { return std::string(q + 7, 'x'); },
          15,
          StatusCode::kUnavailable,
          "",
          "DNS_FAILURE",
          [](std::size_t q) -> std::optional<std::uint64_t> { return q; },
      },
      UploadStreamResumableCase{
          "CommittedSizeMismatchCreditsDelta",
          [](MockClient& m, std::size_t q) {
            EXPECT_CALL(m, CreateResumableUpload)
                .WillOnce(Return(internal::CreateResumableUploadResponse{"u"}));
            EXPECT_CALL(m, UploadChunk)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    q, std::nullopt, {}}))
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    q + std::uint64_t{5}, std::nullopt, {}}));
          },
          new_req,
          [](std::size_t q) { return std::string(2 * q, 'm'); },
          16,
          StatusCode::kInternal,
          "Mismatch in committed size",
          "INTERNAL",
          [](std::size_t q) -> std::optional<std::uint64_t> { return q + 5; },
      },
      UploadStreamResumableCase{
          "RegressedCommittedSizeOmitsPayload",
          [](MockClient& m, std::size_t) {
            EXPECT_CALL(m, QueryResumableUpload)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::uint64_t{10}, std::nullopt, {}}));
            EXPECT_CALL(m, UploadChunk)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::uint64_t{3}, std::nullopt, {}}));
          },
          resumed_req("u-reg"),
          [](std::size_t q) { return std::string(10 + q, 'r'); },
          20,
          StatusCode::kInternal,
          "Mismatch in committed size",
          "INTERNAL",
          no_payload,
      },
      UploadStreamResumableCase{
          // Partial 10-byte chunk (< quantum) distinguishes the `gcount` clamp
          // from `buffer.size()`.
          "OverReportedCommittedSizeClampsToGcount",
          [](MockClient& m, std::size_t) {
            EXPECT_CALL(m, QueryResumableUpload)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::uint64_t{4}, std::nullopt, {}}));
            EXPECT_CALL(m, UploadChunk)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::uint64_t{4 + 100}, std::nullopt, {}}));
          },
          resumed_req("u-over"),
          [](std::size_t) { return std::string(4 + 10, 'v'); },
          21,
          StatusCode::kInternal,
          "Mismatch in committed size",
          "INTERNAL",
          [](std::size_t) -> std::optional<std::uint64_t> { return 10; },
      },
      UploadStreamResumableCase{
          "SourceExhaustedWithoutCompletion",
          [](MockClient& m, std::size_t) {
            EXPECT_CALL(m, CreateResumableUpload)
                .WillOnce(Return(internal::CreateResumableUploadResponse{"u"}));
            EXPECT_CALL(m, UploadChunk)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::uint64_t{0}, std::nullopt, {}}));
          },
          new_req,
          [](std::size_t) { return std::string{}; },
          17,
          StatusCode::kInternal,
          "Upload did not complete",
          "INTERNAL",
          no_payload,
      },
      UploadStreamResumableCase{
          "PartialResumeExcludesCommittedPrefix",
          [](MockClient& m, std::size_t) {
            EXPECT_CALL(m, QueryResumableUpload)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::uint64_t{4}, std::nullopt, {}}));
            EXPECT_CALL(m, UploadChunk)
                .WillOnce(Return(internal::QueryResumableUploadResponse{
                    std::nullopt, ObjectMetadata{}, {}}));
          },
          resumed_req("u-part"),
          [](std::size_t) { return std::string("1234xyz"); },
          18,
          StatusCode::kOk,
          "",
          "OK",
          [](std::size_t) -> std::optional<std::uint64_t> { return 3; },
      },
  };
}

INSTANTIATE_TEST_SUITE_P(
    ClientTest, UploadStreamResumableMetricsTest,
    ::testing::ValuesIn(MakeUploadStreamResumableCases()),
    [](::testing::TestParamInfo<UploadStreamResumableCase> const& info) {
      return info.param.name;
    });

TEST_F(ClientTest, OTelUploadStreamResumableRecorderModes) {
  using ::google::cloud::storage::testing::MockClient;
  using ::testing::Ge;

  std::unique_ptr<UploadMetricsHarness> const harness =
      MakeUploadMetricsHarness();
  auto make_ok_mock = [] {
    auto mock = std::make_shared<MockClient>();
    EXPECT_CALL(*mock, CreateResumableUpload)
        .WillOnce(Return(internal::CreateResumableUploadResponse{"u"}));
    EXPECT_CALL(*mock, UploadChunk)
        .WillOnce(Return(internal::QueryResumableUploadResponse{
            std::nullopt, ObjectMetadata{}, {}}));
    return mock;
  };

  // Payload-only mode (null operation_metrics) still captures context.
  {
    storage_internal::StandardOperationMetrics payload_only =
        harness->opts.get<storage_internal::StandardOperationMetricsOption>();
    payload_only.operation_metrics.reset();
    Options const payload_opts =
        Options(harness->opts)
            .set<storage_internal::StandardOperationMetricsOption>(
                std::move(payload_only));
    EXPECT_STATUS_OK(RunResumableUploadWithOptions(
        make_ok_mock(), payload_opts, "hi",
        internal::ResumableUploadRequest("b", "o"), 19));
    EXPECT_TRUE(harness->ops.empty());
    EXPECT_TRUE(harness->durs.empty());
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 2U);
    EXPECT_EQ(harness->req_payloads[0].marker, 19);
  }

  // Operation-only mode (null payload_metrics) records op/dur with context.
  {
    storage_internal::StandardOperationMetrics op_only =
        harness->opts.get<storage_internal::StandardOperationMetricsOption>();
    op_only.payload_metrics.reset();
    Options const op_opts =
        Options(harness->opts)
            .set<storage_internal::StandardOperationMetricsOption>(
                std::move(op_only));
    EXPECT_STATUS_OK(RunResumableUploadWithOptions(
        make_ok_mock(), op_opts, "hi",
        internal::ResumableUploadRequest("b", "o"), 22));
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].attrs["error.type"], "OK");
    EXPECT_EQ(harness->ops[0].marker, 22);
    ASSERT_EQ(harness->durs.size(), 1U);
    EXPECT_THAT(harness->durs[0].seconds, Ge(0.0));
    EXPECT_EQ(harness->durs[0].marker, 22);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }

  // Absent StandardOperationMetricsOption skips both operation and payload.
  {
    Options disabled_opts =
        Options(harness->opts)
            .set<storage_experimental::EnableOTelMetricsOption>(false);
    disabled_opts.unset<storage_internal::StandardOperationMetricsOption>();
    EXPECT_STATUS_OK(RunResumableUploadWithOptions(
        make_ok_mock(), disabled_opts, "hello",
        internal::ResumableUploadRequest("b", "o"), 25));
    EXPECT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->durs.size(), 1U);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }

  // SuppressOperationMetricsOption suppresses both operation and payload.
  {
    Options const sup_opts =
        Options(harness->opts)
            .set<storage_internal::SuppressOperationMetricsOption>(true);
    EXPECT_STATUS_OK(RunResumableUploadWithOptions(
        make_ok_mock(), sup_opts, "hello",
        internal::ResumableUploadRequest("b", "o"), 26));
    EXPECT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->durs.size(), 1U);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }
}

#if GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
TEST_F(ClientTest, OTelUploadStreamResumableExceptionRecordsCancelled) {
  using ::google::cloud::storage::testing::MockClient;
  using ::testing::Ge;

  std::unique_ptr<UploadMetricsHarness> const harness =
      MakeUploadMetricsHarness();
  std::size_t const quantum = internal::UploadChunkRequest::kChunkSizeQuantum;
  Options const opts =
      Options(harness->opts).set<UploadBufferSizeOption>(quantum);

  // Exception after chunk 1 commits records CANCELLED and partial bytes.
  {
    auto mock = std::make_shared<MockClient>();
    EXPECT_CALL(*mock, options).WillRepeatedly(Return(opts));
    EXPECT_CALL(*mock, CreateResumableUpload)
        .WillOnce(Return(internal::CreateResumableUploadResponse{"u-throw"}));
    EXPECT_CALL(*mock, UploadChunk)
        .WillOnce(Return(
            internal::QueryResumableUploadResponse{quantum, std::nullopt, {}}));
    Client client = ClientImplDetails::CreateWithoutDecorations(mock);
    google::cloud::internal::OptionsSpan const span(opts);
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{23}));
    std::istringstream is(std::string(quantum + 2, 'z'));
    is.exceptions(std::ios::failbit);
    EXPECT_THROW((void)internal::ClientImplDetails::UploadStreamResumable(
                     client, is, internal::ResumableUploadRequest("b", "o")),
                 std::ios_base::failure);
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].attrs["error.type"], "CANCELLED");
    EXPECT_EQ(harness->ops[0].marker, 23);
    ASSERT_EQ(harness->durs.size(), 1U);
    EXPECT_THAT(harness->durs[0].seconds, Ge(0.0));
    EXPECT_EQ(harness->durs[0].attrs["error.type"], "CANCELLED");
    EXPECT_EQ(harness->durs[0].marker, 23);
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, quantum);
    EXPECT_EQ(harness->req_payloads[0].marker, 23);
  }

  // Exception on the first read (0 bytes committed) omits request.body.size.
  {
    auto mock = std::make_shared<MockClient>();
    EXPECT_CALL(*mock, options).WillRepeatedly(Return(opts));
    EXPECT_CALL(*mock, CreateResumableUpload)
        .WillOnce(Return(internal::CreateResumableUploadResponse{"u-throw0"}));
    Client client = ClientImplDetails::CreateWithoutDecorations(mock);
    google::cloud::internal::OptionsSpan const span(opts);
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{24}));
    std::istringstream is("");
    is.exceptions(std::ios::failbit);
    EXPECT_THROW((void)internal::ClientImplDetails::UploadStreamResumable(
                     client, is, internal::ResumableUploadRequest("b", "o")),
                 std::ios_base::failure);
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[1].attrs["error.type"], "CANCELLED");
    EXPECT_EQ(harness->ops[1].marker, 24);
    ASSERT_EQ(harness->durs.size(), 2U);
    EXPECT_THAT(harness->durs[1].seconds, Ge(0.0));
    EXPECT_EQ(harness->durs[1].attrs["error.type"], "CANCELLED");
    EXPECT_EQ(harness->durs[1].marker, 24);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }
}
#endif  // GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS

TEST_F(ClientTest, OTelUploadFileResumableThroughMetricsConnection) {
  using ::google::cloud::storage::testing::MockClient;
  using ::google::cloud::testing_util::StatusIs;
  using ::testing::Ge;

  std::unique_ptr<UploadMetricsHarness> const harness =
      MakeUploadMetricsHarness();
  storage_internal::StandardOperationMetrics const& metrics =
      harness->opts.get<storage_internal::StandardOperationMetricsOption>();

  auto mock = std::make_shared<MockClient>();
  EXPECT_CALL(*mock, options).WillRepeatedly(Return(harness->opts));
  EXPECT_CALL(*mock, UploadFileResumable)
      .WillOnce([] {
        return StatusOr<std::unique_ptr<std::istream>>(
            std::make_unique<std::istringstream>("hello"));
      })
      .WillOnce([] {
        return StatusOr<std::unique_ptr<std::istream>>(
            std::make_unique<std::istringstream>("world!"));
      })
      .WillOnce([] {
        return StatusOr<std::unique_ptr<std::istream>>(
            std::make_unique<std::istringstream>("suppressed"));
      })
      .WillOnce([] {
        return StatusOr<std::unique_ptr<std::istream>>(
            Status(StatusCode::kNotFound, "missing file"));
      });
  EXPECT_CALL(*mock, CreateResumableUpload)
      .WillOnce(Return(internal::CreateResumableUploadResponse{"u-file-1"}))
      .WillOnce(Return(internal::CreateResumableUploadResponse{"u-file-2"}))
      .WillOnce(Return(internal::CreateResumableUploadResponse{"u-file-3"}));
  EXPECT_CALL(*mock, UploadChunk)
      .Times(3)
      .WillRepeatedly(Return(internal::QueryResumableUploadResponse{
          std::nullopt, ObjectMetadata{}, {}}));

  Client client = ClientImplDetails::CreateWithoutDecorations(
      storage_internal::MakeMetricsConnection(mock, metrics.operation_metrics,
                                              metrics.payload_metrics));

  // Public resumable UploadFile records exactly once through
  // UploadStreamMetrics with `Client::UploadFile` (not duplicated by
  // MetricsConnection).
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{31}));
    ASSERT_STATUS_OK(client.UploadFile(
        "unused.bin", "b", "o",
        UseResumableUploadSession(NewResumableUploadSession())));
  }
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(harness->ops[0].attrs["gcp.client.method"], "Client::UploadFile");
  EXPECT_EQ(harness->ops[0].attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[0].marker, 31);
  ASSERT_EQ(harness->durs.size(), 1U);
  EXPECT_THAT(harness->durs[0].seconds, Ge(0.0));
  EXPECT_EQ(harness->durs[0].attrs["rpc.method"],
            "google.storage.v2.Storage/WriteObject");
  EXPECT_EQ(harness->durs[0].marker, 31);
  ASSERT_EQ(harness->req_payloads.size(), 1U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 5U);
  EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
            "Client::UploadFile");
  EXPECT_EQ(harness->req_payloads[0].marker, 31);

  // `UploadFileImpl(..., std::false_type)` (without
  // `UseResumableUploadSession`) also records once when falling back to
  // resumable upload.
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{32}));
    ASSERT_STATUS_OK(
        client.UploadFile("unused.bin", "b", "o",
                          Options{}.set<MaximumSimpleUploadSizeOption>(0)));
  }
  ASSERT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->ops[1].attrs["gcp.client.method"], "Client::UploadFile");
  EXPECT_EQ(harness->ops[1].attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[1].marker, 32);
  ASSERT_EQ(harness->durs.size(), 2U);
  EXPECT_THAT(harness->durs[1].seconds, Ge(0.0));
  EXPECT_EQ(harness->durs[1].marker, 32);
  ASSERT_EQ(harness->req_payloads.size(), 2U);
  EXPECT_EQ(harness->req_payloads[1].bytes, 6U);
  EXPECT_EQ(harness->req_payloads[1].marker, 32);

  // Per-call SuppressOperationMetricsOption suppresses resumable UploadFile.
  ASSERT_STATUS_OK(client.UploadFile(
      "unused.bin", "b", "o",
      UseResumableUploadSession(NewResumableUploadSession()),
      Options{}.set<storage_internal::SuppressOperationMetricsOption>(true)));
  EXPECT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->durs.size(), 2U);
  EXPECT_EQ(harness->req_payloads.size(), 2U);

  // Early local file-open failure in UploadFileResumable records nothing.
  EXPECT_THAT(
      client.UploadFile("missing.bin", "b", "o",
                        UseResumableUploadSession(NewResumableUploadSession())),
      StatusIs(StatusCode::kNotFound));
  EXPECT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->durs.size(), 2U);
  EXPECT_EQ(harness->req_payloads.size(), 2U);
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
  ScopedEnvironment env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS",
                        std::nullopt);
  ScopedEnvironment debug_env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS",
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
    ScopedEnvironment env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", "true");
    ScopedEnvironment debug_env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS",
                                std::nullopt);
    Options const options = internal::DefaultOptions();
    EXPECT_TRUE(options.get<storage_experimental::EnableOTelMetricsOption>());
    EXPECT_FALSE(
        options.get<storage_experimental::EnableOTelDebugMetricsOption>());
  }
  {
    ScopedEnvironment env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS",
                          std::nullopt);
    ScopedEnvironment debug_env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS",
                                "true");
    Options const options = internal::DefaultOptions();
    EXPECT_FALSE(options.get<storage_experimental::EnableOTelMetricsOption>());
    EXPECT_TRUE(
        options.get<storage_experimental::EnableOTelDebugMetricsOption>());
  }
  {
    ScopedEnvironment env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", "true");
    ScopedEnvironment debug_env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS",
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
    ScopedEnvironment env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS",
                          std::nullopt);
    ScopedEnvironment debug_env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS",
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
    ScopedEnvironment env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", "false");
    ScopedEnvironment debug_env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS",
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
      ScopedEnvironment env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", val);
      ScopedEnvironment debug_env(
          "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS", val);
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

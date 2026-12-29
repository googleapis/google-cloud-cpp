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

#include "google/cloud/bigtable/internal/bigtable_stub_factory.h"
#include "google/cloud/bigtable/internal/bigtable_random_two_least_used_decorator.h"
#include "google/cloud/bigtable/internal/defaults.h"
#include "google/cloud/bigtable/internal/dynamic_channel_pool.h"
#include "google/cloud/bigtable/internal/metrics.h"
#include "google/cloud/bigtable/internal/operation_context.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/bigtable/testing/mock_bigtable_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/api_client_header.h"
#include "google/cloud/internal/async_streaming_read_rpc_impl.h"
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/testing_util/fake_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_grpc_authentication_strategy.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "google/cloud/testing_util/validate_propagator.h"
#include "google/cloud/universe_domain_options.h"
#include "google/bigtable/v2/feature_flags.pb.h"
#include <gmock/gmock.h>
#include <chrono>
#include <optional>
#include <regex>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::bigtable::testing::MockBigtableStub;
using ::google::cloud::testing_util::MakeStubFactoryMockAuth;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::ScopedLog;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::testing::_;
using ::testing::Contains;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::MockFunction;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::Return;

MATCHER(IsWebSafeBase64, "") {
  std::regex regex(R"re([A-Za-z0-9_-]*)re");
  return std::regex_match(arg, regex);
}

using MockFactory = ::testing::MockFunction<std::shared_ptr<BigtableStub>(
    std::shared_ptr<grpc::Channel>)>;
static_assert(std::is_same<decltype(MockFactory{}.AsStdFunction()),
                           BaseBigtableStubFactory>::value,
              "Mismatched mock factory type");

TEST(BigtableStubFactory, RoundRobin) {
  auto constexpr kTestChannels = 3;

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .Times(kTestChannels)
      .WillRepeatedly([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce(Return(internal::AbortedError("fail")));
        return mock;
      });

  auto expect_channel_id = [](int id) {
    return ResultOf(
        "channel ID",
        [](grpc::ChannelArguments const& args) {
          return internal::GetIntChannelArgument(args, "grpc.channel_id");
        },
        Optional(id));
  };

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("localhost:1", expect_channel_id(0)));
  EXPECT_CALL(*auth, CreateChannel("localhost:1", expect_channel_id(1)));
  EXPECT_CALL(*auth, CreateChannel("localhost:1", expect_channel_id(2)));
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(false));

  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), cq,
      Options{}
          .set<GrpcNumChannelsOption>(kTestChannels)
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());

  grpc::ClientContext context;
  for (int i = 0; i != kTestChannels; ++i) {
    OperationContext op_ctx;
    auto response = stub->MutateRow(context, Options{}, {}, op_ctx);
    EXPECT_THAT(response, StatusIs(StatusCode::kAborted, "fail"));
  }
}

TEST(BigtableStubFactory, RandomTwoLeastUsed) {
  auto constexpr kTestChannels = 3;

  MockFactory factory;
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, PingAndWarm)
      .WillRepeatedly(Return(google::bigtable::v2::PingAndWarmResponse{}));
  EXPECT_CALL(*mock, MutateRow)
      .WillRepeatedly(Return(internal::AbortedError("fail")));

  EXPECT_CALL(factory, Call)
      .Times(kTestChannels)
      .WillRepeatedly(
          [&](std::shared_ptr<grpc::Channel> const&) { return mock; });

  auto expect_channel_id = [](int id) {
    return ResultOf(
        "channel ID",
        [](grpc::ChannelArguments const& args) {
          return internal::GetIntChannelArgument(args, "grpc.channel_id");
        },
        Optional(id));
  };

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("localhost:1", expect_channel_id(0)));
  EXPECT_CALL(*auth, CreateChannel("localhost:1", expect_channel_id(1)));
  EXPECT_CALL(*auth, CreateChannel("localhost:1", expect_channel_id(2)));
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(false));

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  CompletionQueue cq(fake_cq_impl);
  auto stub = CreateDecoratedStubs(
      std::move(auth), cq, "projects/my-projects/instances/my-instance",
      StubManager::Priming::kSynchronousPriming,
      Options{}
          .set<GrpcNumChannelsOption>(kTestChannels)
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());

  grpc::ClientContext context;
  for (int i = 0; i != kTestChannels; ++i) {
    OperationContext op_ctx;
    auto response = stub->MutateRow(context, Options{}, {}, op_ctx);
    EXPECT_THAT(response, StatusIs(StatusCode::kAborted, "fail"));
  }

  fake_cq_impl->SimulateCompletion(false);
}

// Note that the channel refreshing decorator is tested in
// bigtable_channel_refresh_test.cc

TEST(BigtableStubFactory, DynamicChannelPoolSizingPolicyOption) {
  auto constexpr kTestChannels = 1;

  MockFactory factory;
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, PingAndWarm)
      .WillRepeatedly(Return(google::bigtable::v2::PingAndWarmResponse{}));

  EXPECT_CALL(factory, Call)
      .Times(kTestChannels)
      .WillRepeatedly(
          [&](std::shared_ptr<grpc::Channel> const&) { return mock; });

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("localhost:1", _));
  EXPECT_CALL(*auth, RequiresConfigureContext).WillRepeatedly(Return(false));

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  google::cloud::bigtable::experimental::DynamicChannelPoolSizingPolicy
      custom_policy;
  custom_policy.minimum_average_outstanding_rpcs_per_channel = 42;
  custom_policy.maximum_average_outstanding_rpcs_per_channel = 99;
  custom_policy.pool_size_decrease_cooldown_interval =
      std::chrono::seconds(300);

  auto stub = CreateBigtableStubRandomTwoLeastUsed(
      std::move(auth), fake_cq_impl,
      "projects/my-projects/instances/my-instance",
      StubManager::Priming::kSynchronousPriming,
      Options{}
          .set<GrpcNumChannelsOption>(kTestChannels)
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<google::cloud::bigtable::experimental::
                   DynamicChannelPoolSizingPolicyOption>(custom_policy),
      factory.AsStdFunction(), std::move(refresh_state));

  auto random_two_least_used =
      std::dynamic_pointer_cast<BigtableRandomTwoLeastUsed>(stub);
  ASSERT_NE(random_two_least_used, nullptr);
  auto const& pool = random_two_least_used->pool();
  ASSERT_NE(pool, nullptr);
  auto const& policy = pool->sizing_policy();
  EXPECT_EQ(policy.minimum_average_outstanding_rpcs_per_channel, 42);
  EXPECT_EQ(policy.maximum_average_outstanding_rpcs_per_channel, 99);
  EXPECT_EQ(policy.pool_size_decrease_cooldown_interval,
            std::chrono::seconds(300));

  fake_cq_impl->SimulateCompletion(false);
}

TEST(BigtableStubFactory, Auth) {
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow).Times(0);
        return mock;
      });

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(true));
  EXPECT_CALL(*auth, CreateChannel("localhost:1", _));
  EXPECT_CALL(*auth, ConfigureContext)
      .WillOnce(Return(internal::AbortedError("fail")));

  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), cq,
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());

  grpc::ClientContext context;
  OperationContext op_ctx;
  auto response = stub->MutateRow(context, Options{}, {}, op_ctx);
  EXPECT_THAT(response, StatusIs(StatusCode::kAborted, "fail"));
}

TEST(BigtableStubFactory, Metadata) {
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce([](grpc::ClientContext& context, Options const&,
                         google::bigtable::v2::MutateRowRequest const& request,
                         auto const&) {
              ValidateMetadataFixture fixture;
              fixture.IsContextMDValid(
                  context, "google.bigtable.v2.Bigtable.MutateRow", request,
                  internal::HandCraftedLibClientHeader());
              return internal::AbortedError("fail");
            });
        return mock;
      });

  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), cq,
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());

  grpc::ClientContext context;
  OperationContext op_ctx;
  auto response = stub->MutateRow(context, Options{}, {}, op_ctx);
  EXPECT_THAT(response, StatusIs(StatusCode::kAborted, "fail"));
}

TEST(BigtableStubFactory, LoggingEnabled) {
  ScopedLog log;

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce(Return(internal::AbortedError("fail")));
        return mock;
      });

  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), cq,
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<LoggingComponentsOption>({"rpc"})
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());

  grpc::ClientContext context;
  OperationContext op_ctx;
  auto response = stub->MutateRow(context, Options{}, {}, op_ctx);
  EXPECT_THAT(response, StatusIs(StatusCode::kAborted, "fail"));

  EXPECT_THAT(log.ExtractLines(), Contains(HasSubstr("MutateRow")));
}

TEST(BigtableStubFactory, LoggingDisabled) {
  ScopedLog log;

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce(Return(internal::AbortedError("fail")));
        return mock;
      });

  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), cq,
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<LoggingComponentsOption>({})
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());

  grpc::ClientContext context;
  OperationContext op_ctx;
  auto response = stub->MutateRow(context, Options{}, {}, op_ctx);
  EXPECT_THAT(response, StatusIs(StatusCode::kAborted, "fail"));

  EXPECT_THAT(log.ExtractLines(), Not(Contains(HasSubstr("MutateRow"))));
}

TEST(BigtableStubFactory, FeaturesFlagsCloudDirectPath) {
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce([](grpc::ClientContext& context, Options const&,
                         google::bigtable::v2::MutateRowRequest const&,
                         auto const&) {
              ValidateMetadataFixture fixture;
              auto headers = fixture.GetMetadata(context);
              auto it = headers.find("bigtable-features");
              EXPECT_NE(it, headers.end());
              if (it == headers.end())
                return internal::AbortedError("header not found");
              auto decoded = internal::UrlsafeBase64Decode(it->second);
              EXPECT_STATUS_OK(decoded);
              if (!decoded) return internal::AbortedError("fail to decode");
              google::bigtable::v2::FeatureFlags proto;
              EXPECT_TRUE(proto.ParseFromArray(
                  decoded->data(), static_cast<int>(decoded->size())));
              EXPECT_TRUE(proto.reverse_scans());
              EXPECT_TRUE(proto.last_scanned_row_responses());
              EXPECT_TRUE(proto.mutate_rows_rate_limit());
              EXPECT_TRUE(proto.mutate_rows_rate_limit2());
              EXPECT_TRUE(proto.routing_cookie());
              EXPECT_TRUE(proto.retry_info());
              EXPECT_TRUE(proto.peer_info());
              EXPECT_TRUE(proto.traffic_director_enabled());
              EXPECT_TRUE(proto.direct_access_requested());
              return internal::AbortedError("fail");
            });
        return mock;
      });

  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", std::nullopt);
  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), std::move(cq),
      Options{}
          .set<EndpointOption>("google-c2p:///bigtable.googleapis.com")
          .set<GrpcNumChannelsOption>(1)
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());
  grpc::ClientContext context;
  OperationContext op_ctx;
  (void)stub->MutateRow(context, Options{}, {}, op_ctx);
}

TEST(BigtableStubFactory, FeaturesFlagsBigtableDirectPath) {
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce([](grpc::ClientContext& context, Options const&,
                         google::bigtable::v2::MutateRowRequest const&,
                         auto const&) {
              ValidateMetadataFixture fixture;
              auto headers = fixture.GetMetadata(context);
              auto it = headers.find("bigtable-features");
              EXPECT_NE(it, headers.end());
              auto decoded = internal::UrlsafeBase64Decode(it->second);
              if (it == headers.end())
                return internal::AbortedError("header not found");
              EXPECT_STATUS_OK(decoded);
              if (!decoded) return internal::AbortedError("fail to decode");
              google::bigtable::v2::FeatureFlags proto;
              EXPECT_TRUE(proto.ParseFromArray(
                  decoded->data(), static_cast<int>(decoded->size())));
              EXPECT_TRUE(proto.reverse_scans());
              EXPECT_TRUE(proto.last_scanned_row_responses());
              EXPECT_TRUE(proto.mutate_rows_rate_limit());
              EXPECT_TRUE(proto.mutate_rows_rate_limit2());
              EXPECT_TRUE(proto.routing_cookie());
              EXPECT_TRUE(proto.retry_info());
              EXPECT_TRUE(proto.peer_info());
              EXPECT_TRUE(proto.traffic_director_enabled());
              EXPECT_TRUE(proto.direct_access_requested());
              return internal::AbortedError("fail");
            });
        return mock;
      });

  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                std::nullopt);
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "true");
  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), std::move(cq),
      Options{}
          .set<EndpointOption>("google-c2p:///bigtable.googleapis.com")
          .set<GrpcNumChannelsOption>(1)
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());
  grpc::ClientContext context;
  OperationContext op_ctx;
  (void)stub->MutateRow(context, Options{}, {}, op_ctx);
}

TEST(BigtableStubFactory, FeaturesFlagsCustomEndpointDisablesDirectPath) {
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce([](grpc::ClientContext& context, Options const&,
                         google::bigtable::v2::MutateRowRequest const&,
                         auto const&) {
              ValidateMetadataFixture fixture;
              auto headers = fixture.GetMetadata(context);
              auto it = headers.find("bigtable-features");
              EXPECT_NE(it, headers.end());
              if (it == headers.end())
                return internal::AbortedError("header not found");
              auto decoded = internal::UrlsafeBase64Decode(it->second);
              EXPECT_STATUS_OK(decoded);
              if (!decoded) return internal::AbortedError("fail to decode");
              google::bigtable::v2::FeatureFlags proto;
              EXPECT_TRUE(proto.ParseFromArray(
                  decoded->data(), static_cast<int>(decoded->size())));
              EXPECT_FALSE(proto.traffic_director_enabled());
              EXPECT_FALSE(proto.direct_access_requested());
              return internal::AbortedError("fail");
            });
        return mock;
      });

  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "true");
  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), std::move(cq),
      Options{}
          .set<EndpointOption>("custom.endpoint.invalid")
          .set<GrpcNumChannelsOption>(1)
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());
  grpc::ClientContext context;
  OperationContext op_ctx;
  (void)stub->MutateRow(context, Options{}, {}, op_ctx);
}

TEST(BigtableStubFactory, FeaturesFlagsNonDefaultUniverseDisablesDirectPath) {
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce([](grpc::ClientContext& context, Options const&,
                         google::bigtable::v2::MutateRowRequest const&,
                         auto const&) {
              ValidateMetadataFixture fixture;
              auto headers = fixture.GetMetadata(context);
              auto it = headers.find("bigtable-features");
              EXPECT_NE(it, headers.end());
              if (it == headers.end())
                return internal::AbortedError("header not found");
              auto decoded = internal::UrlsafeBase64Decode(it->second);
              EXPECT_STATUS_OK(decoded);
              if (!decoded) return internal::AbortedError("fail to decode");
              google::bigtable::v2::FeatureFlags proto;
              EXPECT_TRUE(proto.ParseFromArray(
                  decoded->data(), static_cast<int>(decoded->size())));
              EXPECT_FALSE(proto.traffic_director_enabled());
              EXPECT_FALSE(proto.direct_access_requested());
              return internal::AbortedError("fail");
            });
        return mock;
      });

  ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST", std::nullopt);
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment direct_path("GOOGLE_CLOUD_ENABLE_DIRECT_PATH", "bigtable");
  ScopedEnvironment cbt_direct_path("CBT_ENABLE_DIRECTPATH", "true");
  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), std::move(cq),
      Options{}
          .set<google::cloud::internal::UniverseDomainOption>("ud.invalid")
          .set<EndpointOption>("google-c2p:///bigtable.googleapis.com")
          .set<GrpcNumChannelsOption>(1)
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());
  grpc::ClientContext context;
  OperationContext op_ctx;
  (void)stub->MutateRow(context, Options{}, {}, op_ctx);
}

TEST(BigtableStubFactory, FeaturesFlags) {
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce([](grpc::ClientContext& context, Options const&,
                         google::bigtable::v2::MutateRowRequest const&,
                         auto const&) {
              ValidateMetadataFixture fixture;
              auto headers = fixture.GetMetadata(context);
              auto it = headers.find("bigtable-features");
              EXPECT_NE(it, headers.end());
              if (it == headers.end())
                return internal::AbortedError("header not found");
              auto decoded = internal::UrlsafeBase64Decode(it->second);
              EXPECT_STATUS_OK(decoded);
              if (!decoded) return internal::AbortedError("fail to decode");
              google::bigtable::v2::FeatureFlags proto;
              EXPECT_TRUE(proto.ParseFromArray(
                  decoded->data(), static_cast<int>(decoded->size())));
              EXPECT_TRUE(proto.reverse_scans());
              EXPECT_TRUE(proto.last_scanned_row_responses());
              EXPECT_TRUE(proto.mutate_rows_rate_limit());
              EXPECT_TRUE(proto.mutate_rows_rate_limit2());
              EXPECT_TRUE(proto.routing_cookie());
              EXPECT_TRUE(proto.retry_info());
              EXPECT_TRUE(proto.peer_info());
              EXPECT_FALSE(proto.traffic_director_enabled());
              EXPECT_FALSE(proto.direct_access_requested());
              return internal::AbortedError("fail");
            });
        return mock;
      });

  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), std::move(cq),
      Options{}
          .set<EndpointOption>("localhost:1")
          .set<GrpcNumChannelsOption>(1)
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction());
  grpc::ClientContext context;
  OperationContext op_ctx;
  (void)stub->MutateRow(context, Options{}, {}, op_ctx);
}

using ::google::cloud::testing_util::DisableTracing;
using ::google::cloud::testing_util::EnableTracing;
using ::google::cloud::testing_util::SpanNamed;
using ::google::cloud::testing_util::ValidateNoPropagator;
using ::google::cloud::testing_util::ValidatePropagator;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

TEST(BigtableStubFactory, TracingEnabled) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce([](auto& context, auto const&, auto const&, auto const&) {
              ValidatePropagator(context);
              return internal::AbortedError("fail");
            });
        return mock;
      });

  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), std::move(cq),
      EnableTracing(
          Options{}
              .set<EndpointOption>("localhost:1")
              .set<GrpcNumChannelsOption>(1)
              .set<UnifiedCredentialsOption>(MakeInsecureCredentials())),
      factory.AsStdFunction());
  grpc::ClientContext context;
  OperationContext op_ctx;
  (void)stub->MutateRow(context, Options{}, {}, op_ctx);

  EXPECT_THAT(span_catcher->GetSpans(),
              ElementsAre(SpanNamed("google.bigtable.v2.Bigtable/MutateRow")));
}

TEST(BigtableStubFactory, TracingDisabled) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockBigtableStub>();
        EXPECT_CALL(*mock, MutateRow)
            .WillOnce([](auto& context, auto const&, auto const&, auto const&) {
              ValidateNoPropagator(context);
              return internal::AbortedError("fail");
            });
        return mock;
      });

  auto auth = MakeStubFactoryMockAuth();
  CompletionQueue cq;
  auto stub = CreateDecoratedStubs(
      std::move(auth), std::move(cq),
      DisableTracing(
          Options{}
              .set<EndpointOption>("localhost:1")
              .set<GrpcNumChannelsOption>(1)
              .set<UnifiedCredentialsOption>(MakeInsecureCredentials())),
      factory.AsStdFunction());
  grpc::ClientContext context;
  OperationContext op_ctx;
  (void)stub->MutateRow(context, Options{}, {}, op_ctx);

  EXPECT_THAT(span_catcher->GetSpans(), IsEmpty());
}

TEST(BigtableStubFactory, CreateBigtableAffinityStubs) {
  bigtable::InstanceResource instance_a{Project("my-project"), "instance-a"};
  bigtable::InstanceResource instance_b{Project("my-project"), "instance-b"};
  std::vector<bigtable::InstanceResource> instances;
  instances.push_back(instance_a);
  instances.push_back(instance_b);

  MockFunction<std::shared_ptr<BigtableStub>(std::string_view,
                                             StubManager::Priming)>
      stub_creation_fn;

  EXPECT_CALL(stub_creation_fn, Call)
      .WillOnce([&](std::string_view instance, StubManager::Priming priming) {
        EXPECT_THAT(instance, Eq(instance_a.FullName()));
        EXPECT_THAT(priming, Eq(StubManager::Priming::kSynchronousPriming));
        return std::make_shared<MockBigtableStub>();
      })
      .WillOnce([&](std::string_view instance, StubManager::Priming priming) {
        EXPECT_THAT(instance, Eq(instance_b.FullName()));
        EXPECT_THAT(priming, Eq(StubManager::Priming::kSynchronousPriming));
        return std::make_shared<MockBigtableStub>();
      });

  auto stubs =
      CreateBigtableAffinityStubs(instances, stub_creation_fn.AsStdFunction());

  EXPECT_THAT(stubs, testing::SizeIs(2));
}

TEST(BigtableStubFactory, SynchronousPrimingSetsFiniteDeadline) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment cbt_dp("CBT_ENABLE_DIRECTPATH", std::nullopt);
  testing_util::ScopedEnvironment gcp_dp("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                         std::nullopt);
  MockFactory factory;
  auto mock = std::make_shared<MockBigtableStub>();
  std::chrono::system_clock::time_point captured_deadline;
  EXPECT_CALL(*mock, PingAndWarm)
      .WillOnce([&](grpc::ClientContext& context, Options const&,
                    google::bigtable::v2::PingAndWarmRequest const&,
                    OperationContext&) {
        captured_deadline = context.deadline();
        return google::bigtable::v2::PingAndWarmResponse{};
      });

  EXPECT_CALL(factory, Call)
      .WillOnce([&](std::shared_ptr<grpc::Channel> const&) { return mock; });

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("google-c2p:///bigtable.googleapis.com", _));
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(false));

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl, std::chrono::milliseconds(0), std::chrono::milliseconds(0));
  auto cancel_token = std::make_shared<PrimingCancellationToken>();

  std::chrono::system_clock::time_point const before =
      std::chrono::system_clock::now();
  std::shared_ptr<BigtableStub> stub = CreateBigtableStubRandomTwoLeastUsed(
      std::move(auth), fake_cq_impl,
      "projects/my-projects/instances/my-instance",
      StubManager::Priming::kSynchronousPriming,
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<EndpointOption>("google-c2p:///bigtable.googleapis.com")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<bigtable::experimental::DirectPathModeOption>(
              bigtable::experimental::DirectPathMode::kEnabled)
          .set<bigtable::experimental::DirectPathProbeTimeoutOption>(
              std::chrono::milliseconds(250))
          .set<PrimingCancellationTokenOption>(cancel_token),
      factory.AsStdFunction(), std::move(refresh_state));
  std::chrono::system_clock::time_point const after =
      std::chrono::system_clock::now();
  EXPECT_NE(stub, nullptr);
  EXPECT_GT(captured_deadline, before);
  EXPECT_LE(captured_deadline, after + std::chrono::milliseconds(500));
  fake_cq_impl->SimulateCompletion(false);
}

TEST(BigtableStubFactory,
     SynchronousPrimingUsesDefaultTimeoutForRuntimeScaleUp) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment cbt_dp("CBT_ENABLE_DIRECTPATH", std::nullopt);
  testing_util::ScopedEnvironment gcp_dp("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                         std::nullopt);
  MockFactory factory;
  auto startup_mock = std::make_shared<MockBigtableStub>();
  auto runtime_mock = std::make_shared<MockBigtableStub>();
  std::chrono::system_clock::time_point startup_deadline;
  std::chrono::system_clock::time_point runtime_deadline;
  bool runtime_primed = false;
  EXPECT_CALL(*startup_mock, PingAndWarm)
      .WillOnce([&](grpc::ClientContext& context, Options const&,
                    google::bigtable::v2::PingAndWarmRequest const&,
                    OperationContext&) {
        startup_deadline = context.deadline();
        return google::bigtable::v2::PingAndWarmResponse{};
      });
  EXPECT_CALL(*startup_mock, MutateRow)
      .WillOnce(Return(google::bigtable::v2::MutateRowResponse{}));
  EXPECT_CALL(*runtime_mock, PingAndWarm)
      .WillOnce([&](grpc::ClientContext& context, Options const&,
                    google::bigtable::v2::PingAndWarmRequest const&,
                    OperationContext&) {
        runtime_deadline = context.deadline();
        runtime_primed = true;
        return google::bigtable::v2::PingAndWarmResponse{};
      });

  EXPECT_CALL(factory, Call)
      .WillOnce(Return(startup_mock))
      .WillOnce(Return(runtime_mock));

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("google-c2p:///bigtable.googleapis.com", _))
      .Times(2);
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(false));

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl, std::chrono::milliseconds(0), std::chrono::milliseconds(0));
  auto cancel_token = std::make_shared<PrimingCancellationToken>();
  bigtable::experimental::DynamicChannelPoolSizingPolicy sizing_policy;
  sizing_policy.minimum_channel_pool_size = 2;
  sizing_policy.maximum_channel_pool_size = 2;

  std::chrono::system_clock::time_point const before_startup =
      std::chrono::system_clock::now();
  std::shared_ptr<BigtableStub> stub = CreateBigtableStubRandomTwoLeastUsed(
      std::move(auth), fake_cq_impl,
      "projects/my-projects/instances/my-instance",
      StubManager::Priming::kSynchronousPriming,
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<bigtable::experimental::DynamicChannelPoolSizingPolicyOption>(
              sizing_policy)
          .set<EndpointOption>("google-c2p:///bigtable.googleapis.com")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<bigtable::experimental::DirectPathModeOption>(
              bigtable::experimental::DirectPathMode::kEnabled)
          .set<bigtable::experimental::DirectPathProbeTimeoutOption>(
              std::chrono::milliseconds(250))
          .set<PrimingCancellationTokenOption>(cancel_token),
      factory.AsStdFunction(), std::move(refresh_state));
  std::chrono::system_clock::time_point const after_startup =
      std::chrono::system_clock::now();
  ASSERT_NE(stub, nullptr);
  EXPECT_GT(startup_deadline, before_startup);
  EXPECT_LE(startup_deadline, after_startup + std::chrono::milliseconds(500));

  // Issuing an RPC triggers CheckPoolChannelHealth(), which schedules
  // DynamicChannelPool::AddChannels() to grow from 1 to minimum 2 channels.
  grpc::ClientContext rpc_context;
  OperationContext op_ctx;
  EXPECT_STATUS_OK(stub->MutateRow(rpc_context, Options{}, {}, op_ctx));

  std::chrono::system_clock::time_point const before_runtime =
      std::chrono::system_clock::now();
  for (int i = 0; i < 4 && !runtime_primed && !fake_cq_impl->empty(); ++i) {
    fake_cq_impl->SimulateCompletion(true);
  }
  std::chrono::system_clock::time_point const after_runtime =
      std::chrono::system_clock::now();
  ASSERT_TRUE(runtime_primed);
  EXPECT_GE(runtime_deadline, before_runtime + std::chrono::seconds(9));
  EXPECT_LE(runtime_deadline, after_runtime + std::chrono::seconds(11));
  while (!fake_cq_impl->empty()) fake_cq_impl->SimulateCompletion(false);
}

TEST(BigtableStubFactory,
     SynchronousPrimingUsesDefaultTimeoutWithoutTokenAndClampsLargeProbe) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment cbt_dp("CBT_ENABLE_DIRECTPATH", std::nullopt);
  testing_util::ScopedEnvironment gcp_dp("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                         std::nullopt);
  struct TestCase {
    std::chrono::milliseconds probe_timeout;
    bool with_cancel_token;
  };
  for (TestCase const& tc : {
           TestCase{std::chrono::milliseconds(250), false},
           TestCase{std::chrono::seconds(30), true},
       }) {
    MockFactory factory;
    auto mock = std::make_shared<MockBigtableStub>();
    std::chrono::system_clock::time_point captured_deadline;
    EXPECT_CALL(*mock, PingAndWarm)
        .WillOnce([&](grpc::ClientContext& context, Options const&,
                      google::bigtable::v2::PingAndWarmRequest const&,
                      OperationContext&) {
          captured_deadline = context.deadline();
          return google::bigtable::v2::PingAndWarmResponse{};
        });
    EXPECT_CALL(factory, Call).WillOnce(Return(mock));

    auto auth = MakeStubFactoryMockAuth();
    EXPECT_CALL(*auth,
                CreateChannel("google-c2p:///bigtable.googleapis.com", _));
    EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(false));

    auto fake_cq_impl =
        std::make_shared<testing_util::FakeCompletionQueueImpl>();
    auto refresh_state = std::make_shared<ConnectionRefreshState>(
        fake_cq_impl, std::chrono::milliseconds(0),
        std::chrono::milliseconds(0));
    Options options =
        Options{}
            .set<GrpcNumChannelsOption>(1)
            .set<EndpointOption>("google-c2p:///bigtable.googleapis.com")
            .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
            .set<bigtable::experimental::DirectPathModeOption>(
                bigtable::experimental::DirectPathMode::kEnabled)
            .set<bigtable::experimental::DirectPathProbeTimeoutOption>(
                tc.probe_timeout);
    if (tc.with_cancel_token) {
      options.set<PrimingCancellationTokenOption>(
          std::make_shared<PrimingCancellationToken>());
    }

    std::chrono::system_clock::time_point const before =
        std::chrono::system_clock::now();
    std::shared_ptr<BigtableStub> stub = CreateBigtableStubRandomTwoLeastUsed(
        std::move(auth), fake_cq_impl,
        "projects/my-projects/instances/my-instance",
        StubManager::Priming::kSynchronousPriming, options,
        factory.AsStdFunction(), std::move(refresh_state));
    std::chrono::system_clock::time_point const after =
        std::chrono::system_clock::now();
    EXPECT_NE(stub, nullptr);
    EXPECT_GE(captured_deadline, before + std::chrono::seconds(9));
    EXPECT_LE(captured_deadline, after + std::chrono::seconds(11));
    fake_cq_impl->SimulateCompletion(false);
  }
}

TEST(BigtableStubFactory, SynchronousPrimingHonorsCancellationToken) {
  auto constexpr kTestChannels = 4;
  auto cancel_token = std::make_shared<PrimingCancellationToken>();

  MockFactory factory;
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, PingAndWarm)
      .Times(1)
      .WillOnce([cancel_token](grpc::ClientContext&, Options const&,
                               google::bigtable::v2::PingAndWarmRequest const&,
                               OperationContext&) {
        cancel_token->Cancel();
        return internal::CancelledError("cancelled");
      });

  EXPECT_CALL(factory, Call)
      .Times(1)
      .WillOnce([&](std::shared_ptr<grpc::Channel> const&) { return mock; });

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("localhost:1", _)).Times(1);
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(false));

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl, std::chrono::milliseconds(0), std::chrono::milliseconds(0));

  auto stub = CreateBigtableStubRandomTwoLeastUsed(
      std::move(auth), fake_cq_impl,
      "projects/my-projects/instances/my-instance",
      StubManager::Priming::kSynchronousPriming,
      Options{}
          .set<GrpcNumChannelsOption>(kTestChannels)
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<PrimingCancellationTokenOption>(cancel_token),
      factory.AsStdFunction(), std::move(refresh_state));
  EXPECT_NE(stub, nullptr);
  fake_cq_impl->SimulateCompletion(false);
}

TEST(BigtableStubFactory, FallbackToCloudPathOverridesDirectPathEnvVars) {
  testing_util::ScopedEnvironment emulator("BIGTABLE_EMULATOR_HOST",
                                           std::nullopt);
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  testing_util::ScopedEnvironment cbt_dp("CBT_ENABLE_DIRECTPATH", "true");
  testing_util::ScopedEnvironment gcp_dp("GOOGLE_CLOUD_ENABLE_DIRECT_PATH",
                                         "bigtable");

  MockFactory factory;
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, PingAndWarm)
      .WillOnce(Return(google::bigtable::v2::PingAndWarmResponse{}));
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce([](grpc::ClientContext& context, Options const&,
                   google::bigtable::v2::MutateRowRequest const&,
                   OperationContext&) {
        ValidateMetadataFixture fixture;
        auto headers = fixture.GetMetadata(context);
        auto it = headers.find("bigtable-features");
        EXPECT_NE(it, headers.end());
        if (it == headers.end()) {
          return internal::AbortedError("header not found");
        }
        auto decoded = internal::UrlsafeBase64Decode(it->second);
        EXPECT_STATUS_OK(decoded);
        if (!decoded) return internal::AbortedError("fail to decode");
        google::bigtable::v2::FeatureFlags proto;
        EXPECT_TRUE(proto.ParseFromArray(decoded->data(),
                                         static_cast<int>(decoded->size())));
        EXPECT_FALSE(proto.traffic_director_enabled());
        EXPECT_FALSE(proto.direct_access_requested());
        return internal::AbortedError("fail");
      });

  EXPECT_CALL(factory, Call)
      .Times(2)
      .WillRepeatedly(
          [&](std::shared_ptr<grpc::Channel> const&) { return mock; });

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("google-c2p:///bigtable.googleapis.com", _))
      .Times(2);
  EXPECT_CALL(*auth, RequiresConfigureContext)
      .Times(2)
      .WillRepeatedly(Return(false));

  auto const fallback_options =
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<EndpointOption>("google-c2p:///bigtable.googleapis.com")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<DirectPathFallbackToCloudPathOption>(true);

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl, std::chrono::milliseconds(0), std::chrono::milliseconds(0));

  auto pool_stub = CreateBigtableStubRandomTwoLeastUsed(
      auth, fake_cq_impl, "projects/my-projects/instances/my-instance",
      StubManager::Priming::kSynchronousPriming, fallback_options,
      factory.AsStdFunction(), std::move(refresh_state));
  auto random_two =
      std::dynamic_pointer_cast<BigtableRandomTwoLeastUsed>(pool_stub);
  ASSERT_NE(random_two, nullptr);
  EXPECT_EQ(random_two->pool()->transport_type(), TransportType::kCloudPath);

  CompletionQueue cq(fake_cq_impl);
  auto decorated_stub = CreateDecoratedStubs(
      std::move(auth), cq, fallback_options, factory.AsStdFunction());
  grpc::ClientContext context;
  OperationContext op_ctx;
  (void)decorated_stub->MutateRow(context, fallback_options, {}, op_ctx);

  fake_cq_impl->SimulateCompletion(false);
}

TEST(BigtableStubFactory, RandomTwoLeastUsedRefreshDisabledSchedulesNoRefresh) {
  auto constexpr kTestChannels = 3;

  MockFactory factory;
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, PingAndWarm)
      .Times(kTestChannels)
      .WillRepeatedly(Return(google::bigtable::v2::PingAndWarmResponse{}));
  EXPECT_CALL(*mock, AsyncPingAndWarm).Times(0);

  EXPECT_CALL(factory, Call)
      .Times(kTestChannels)
      .WillRepeatedly(
          [&](std::shared_ptr<grpc::Channel> const&) { return mock; });

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("localhost:1", _)).Times(kTestChannels);
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(false));

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  CompletionQueue cq(fake_cq_impl);
  auto stub = CreateDecoratedStubs(
      std::move(auth), cq, "projects/my-project/instances/my-instance",
      StubManager::Priming::kSynchronousPriming,
      Options{}
          .set<GrpcNumChannelsOption>(kTestChannels)
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<bigtable::MinConnectionRefreshOption>(
              std::chrono::milliseconds(1000))
          .set<bigtable::MaxConnectionRefreshOption>(
              std::chrono::milliseconds(0)),
      factory.AsStdFunction());

  // Only the single DynamicChannelPool cooldown timer should be registered.
  EXPECT_EQ(fake_cq_impl->size(), 1U);
  // Firing timers with ok=true must not trigger any AsyncPingAndWarm calls.
  fake_cq_impl->SimulateCompletion(true);
  EXPECT_TRUE(fake_cq_impl->empty());
}

TEST(BigtableStubFactory,
     RandomTwoLeastUsedPrimingPermissionDeniedAndNotFoundSucceed) {
  MockFactory factory;
  auto mock_denied = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_denied, PingAndWarm)
      .WillOnce(
          Return(internal::PermissionDeniedError("missing instances.ping")));
  EXPECT_CALL(*mock_denied, MutateRow)
      .WillRepeatedly(Return(google::bigtable::v2::MutateRowResponse{}));

  auto mock_not_found = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_not_found, PingAndWarm)
      .WillOnce(Return(internal::NotFoundError("instance not found")));
  EXPECT_CALL(*mock_not_found, MutateRow)
      .WillRepeatedly(Return(google::bigtable::v2::MutateRowResponse{}));

  auto mock_unavailable = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_unavailable, PingAndWarm)
      .WillOnce(Return(internal::UnavailableError("transient error")));
  EXPECT_CALL(*mock_unavailable, MutateRow).Times(0);

  EXPECT_CALL(factory, Call)
      .WillOnce(Return(mock_denied))
      .WillOnce(Return(mock_not_found))
      .WillOnce(Return(mock_unavailable));

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("localhost:1", _)).Times(3);
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(false));

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl, std::chrono::milliseconds(0), std::chrono::milliseconds(0));

  auto stub = CreateBigtableStubRandomTwoLeastUsed(
      std::move(auth), fake_cq_impl,
      "projects/my-project/instances/my-instance",
      StubManager::Priming::kSynchronousPriming,
      Options{}
          .set<GrpcNumChannelsOption>(3)
          .set<EndpointOption>("localhost:1")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials()),
      factory.AsStdFunction(), std::move(refresh_state));

  auto random_two_least_used =
      std::dynamic_pointer_cast<BigtableRandomTwoLeastUsed>(stub);
  ASSERT_NE(random_two_least_used, nullptr);
  ASSERT_NE(random_two_least_used->pool(), nullptr);
  EXPECT_EQ(random_two_least_used->pool()->size(), 2U);

  grpc::ClientContext context;
  OperationContext op_ctx;
  EXPECT_STATUS_OK(stub->MutateRow(context, Options{}, {}, op_ctx));

  fake_cq_impl->SimulateCompletion(false);
}

TEST(BigtableStubFactory,
     RandomTwoLeastUsedPrimingAppliesAuthAndMetadataWithoutDoubleDecorating) {
  MockFactory factory;
  auto mock = std::make_shared<MockBigtableStub>();
  std::chrono::system_clock::time_point before_priming;
  std::chrono::system_clock::time_point captured_deadline;
  EXPECT_CALL(*mock, PingAndWarm)
      .WillOnce([&](grpc::ClientContext& context, Options const&,
                    google::bigtable::v2::PingAndWarmRequest const& request,
                    OperationContext&) {
        EXPECT_EQ(context.compression_algorithm(), GRPC_COMPRESS_GZIP);
        captured_deadline = context.deadline();
        EXPECT_EQ(request.name(), "projects/my-project/instances/my-instance");
        EXPECT_EQ(request.app_profile_id(), "my-app-profile");

        ValidateMetadataFixture fixture;
        auto headers = fixture.GetMetadata(context);
        EXPECT_THAT(
            headers,
            Contains(Pair("x-goog-request-params",
                          "name=projects%2Fmy-project%2Finstances%2Fmy-instance"
                          "&app_profile_id=my-app-profile")));
        EXPECT_THAT(headers,
                    Contains(Pair("x-goog-user-project", "my-quota-project")));
        EXPECT_THAT(headers,
                    Contains(Pair("x-goog-api-client",
                                  internal::HandCraftedLibClientHeader())));
        EXPECT_THAT(headers, Contains(Pair("x-test-auth", "configured")));
        EXPECT_EQ(headers.count("bigtable-features"), 1U);
        EXPECT_EQ(headers.count("x-goog-request-params"), 1U);
        EXPECT_EQ(headers.count("x-goog-user-project"), 1U);
        EXPECT_EQ(headers.count("x-goog-api-client"), 1U);
        EXPECT_EQ(headers.count("x-test-auth"), 1U);
        return google::bigtable::v2::PingAndWarmResponse{};
      });
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce([](grpc::ClientContext& context, Options const&,
                   google::bigtable::v2::MutateRowRequest const&,
                   OperationContext&) {
        ValidateMetadataFixture fixture;
        auto headers = fixture.GetMetadata(context);
        EXPECT_THAT(headers,
                    Contains(Pair("x-goog-user-project", "my-quota-project")));
        EXPECT_THAT(headers, Contains(Pair("x-test-auth", "configured")));
        EXPECT_EQ(headers.count("bigtable-features"), 1U);
        EXPECT_EQ(headers.count("x-goog-request-params"), 1U);
        EXPECT_EQ(headers.count("x-goog-user-project"), 1U);
        EXPECT_EQ(headers.count("x-goog-api-client"), 1U);
        EXPECT_EQ(headers.count("x-test-auth"), 1U);
        return google::bigtable::v2::MutateRowResponse{};
      });

  EXPECT_CALL(factory, Call).WillOnce(Return(mock));

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("localhost:1", _)).Times(1);
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(true));
  EXPECT_CALL(*auth, ConfigureContext)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext& context) {
        context.AddMetadata("x-test-auth", "configured");
        return Status{};
      });

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  CompletionQueue cq(fake_cq_impl);
  bigtable::experimental::DynamicChannelPoolSizingPolicy single_channel_policy;
  single_channel_policy.minimum_channel_pool_size = 1;
  single_channel_policy.maximum_channel_pool_size = 1;
  auto options =
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<bigtable::experimental::DynamicChannelPoolSizingPolicyOption>(
              single_channel_policy)
          .set<EndpointOption>("localhost:1")
          .set<UserProjectOption>("my-quota-project")
          .set<bigtable::AppProfileIdOption>("my-app-profile")
          .set<bigtable::DeadlineOption>(std::chrono::milliseconds(1))
          .set<internal::GrpcSetupOption>([](grpc::ClientContext& ctx) {
            ctx.set_compression_algorithm(GRPC_COMPRESS_GZIP);
            ctx.set_deadline(std::chrono::system_clock::now() +
                             std::chrono::hours(1));
          })
          .set<bigtable::MaxConnectionRefreshOption>(
              std::chrono::milliseconds(0));
  before_priming = std::chrono::system_clock::now();
  auto stub = CreateDecoratedStubs(std::move(auth), cq,
                                   "projects/my-project/instances/my-instance",
                                   StubManager::Priming::kSynchronousPriming,
                                   options, factory.AsStdFunction());
  std::chrono::system_clock::time_point const after_priming =
      std::chrono::system_clock::now();
  EXPECT_GE(captured_deadline, before_priming + std::chrono::seconds(9));
  EXPECT_LE(captured_deadline, after_priming + std::chrono::seconds(11));

  google::bigtable::v2::MutateRowRequest mutate_request;
  mutate_request.set_table_name(
      "projects/my-project/instances/my-instance/tables/my-table");
  grpc::ClientContext context;
  OperationContext op_ctx;
  EXPECT_STATUS_OK(stub->MutateRow(context, options, mutate_request, op_ctx));

  fake_cq_impl->SimulateCompletion(false);
}

TEST(BigtableStubFactory,
     RandomTwoLeastUsedPeriodicRefreshAppliesAuthAndMetadata) {
  MockFactory factory;
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncPingAndWarm)
      .WillOnce([](CompletionQueue&,
                   std::shared_ptr<grpc::ClientContext> const& context,
                   internal::ImmutableOptions const& options,
                   google::bigtable::v2::PingAndWarmRequest const& request,
                   std::shared_ptr<OperationContext> const&) {
        EXPECT_NE(context, nullptr);
        EXPECT_NE(options, nullptr);
        EXPECT_LT(context->deadline(),
                  (std::chrono::system_clock::time_point::max)());
        EXPECT_EQ(request.name(), "projects/my-project/instances/my-instance");
        EXPECT_EQ(request.app_profile_id(), "my-app-profile");

        ValidateMetadataFixture fixture;
        auto headers = fixture.GetMetadata(*context);
        EXPECT_THAT(
            headers,
            Contains(Pair("x-goog-request-params",
                          "name=projects%2Fmy-project%2Finstances%2Fmy-instance"
                          "&app_profile_id=my-app-profile")));
        EXPECT_THAT(headers,
                    Contains(Pair("x-goog-user-project", "my-quota-project")));
        EXPECT_THAT(headers,
                    Contains(Pair("x-goog-api-client",
                                  internal::HandCraftedLibClientHeader())));
        EXPECT_THAT(headers, Contains(Pair("x-test-async-auth", "configured")));
        EXPECT_EQ(headers.count("bigtable-features"), 1U);
        return make_ready_future(
            make_status_or(google::bigtable::v2::PingAndWarmResponse{}));
      });
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce(Return(google::bigtable::v2::MutateRowResponse{}));

  EXPECT_CALL(factory, Call).WillOnce(Return(mock));

  auto auth = MakeStubFactoryMockAuth();
  EXPECT_CALL(*auth, CreateChannel("localhost:1", _)).Times(1);
  EXPECT_CALL(*auth, RequiresConfigureContext).WillOnce(Return(true));
  EXPECT_CALL(*auth, AsyncConfigureContext)
      .WillOnce([](std::shared_ptr<grpc::ClientContext> context) {
        context->AddMetadata("x-test-async-auth", "configured");
        return make_ready_future(make_status_or(std::move(context)));
      });
  EXPECT_CALL(*auth, ConfigureContext).WillOnce([](grpc::ClientContext&) {
    return Status{};
  });

  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  CompletionQueue cq(fake_cq_impl);
  bigtable::experimental::DynamicChannelPoolSizingPolicy single_channel_policy;
  single_channel_policy.minimum_channel_pool_size = 1;
  single_channel_policy.maximum_channel_pool_size = 1;
  auto options =
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<bigtable::experimental::DynamicChannelPoolSizingPolicyOption>(
              single_channel_policy)
          .set<EndpointOption>("localhost:1")
          .set<UserProjectOption>("my-quota-project")
          .set<bigtable::AppProfileIdOption>("my-app-profile")
          .set<bigtable::MinConnectionRefreshOption>(
              std::chrono::milliseconds(100))
          .set<bigtable::MaxConnectionRefreshOption>(
              std::chrono::milliseconds(200));
  auto stub = CreateDecoratedStubs(
      std::move(auth), cq, "projects/my-project/instances/my-instance",
      StubManager::Priming::kNoPriming, options, factory.AsStdFunction());

  // Fire the initial refresh timer.
  fake_cq_impl->SimulateCompletion(true);

  // Verify the channel remained healthy after authenticated refresh.
  grpc::ClientContext context;
  OperationContext op_ctx;
  EXPECT_STATUS_OK(stub->MutateRow(context, options, {}, op_ctx));

  while (!fake_cq_impl->empty()) {
    fake_cq_impl->SimulateCompletion(false);
  }
}
}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

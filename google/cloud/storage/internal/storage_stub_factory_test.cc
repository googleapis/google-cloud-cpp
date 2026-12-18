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

#include "google/cloud/storage/internal/storage_stub_factory.h"
#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/api_client_header.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/minimal_iam_credentials_stub.h"
#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "google/cloud/testing_util/validate_propagator.h"
#include "google/cloud/universe_domain_options.h"
#include "google/iam/credentials/v1/iamcredentials.grpc.pb.h"
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/trace/context.h>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::MockAsyncInsertStream;
using ::google::cloud::storage::testing::MockObjectMediaStream;
using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::ScopedLog;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::testing::AllOf;
using ::testing::ByMove;
using ::testing::Contains;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::NotNull;
using ::testing::Return;

// The point of these tests is to verify that the `CreateStorageStub` factory
// function injects the right decorators. We do this by observing the
// side effects of these decorators. All the tests have nearly identical
// structure. They create a fully decorated stub, configured to round-robin
// over kTestChannel mocks.  The first mock expects a call, the remaining mocks
// expect no calls.  Some of these side effects can only be verified as part of
// the first mock.

class StorageStubFactory : public ::testing::Test {
 protected:
  void IsContextMDValid(grpc::ClientContext& context, std::string const& method,
                        google::protobuf::Message const& request) {
    return validate_metadata_fixture_.IsContextMDValid(
        context, method, request, storage::x_goog_api_client());
  }

 private:
  ValidateMetadataFixture validate_metadata_fixture_;
};

auto constexpr kTestChannels = 3;

using MockFactory = ::testing::MockFunction<std::shared_ptr<StorageStub>(
    std::shared_ptr<grpc::Channel>)>;
static_assert(std::is_same<decltype(MockFactory{}.AsStdFunction()),
                           BaseStorageStubFactory>::value,
              "Mismatched mock factory type");

std::shared_ptr<StorageStub> CreateTestStub(
    CompletionQueue cq, BaseStorageStubFactory const& factory, Options opts) {
  auto credentials = google::cloud::MakeAccessTokenCredentials(
      "test-only-invalid",
      std::chrono::system_clock::now() + std::chrono::minutes(5));
  return CreateDecoratedStubs(
             std::move(cq),
             internal::MergeOptions(
                 std::move(opts),
                 Options{}
                     .set<EndpointOption>("localhost:1")
                     .set<GrpcNumChannelsOption>(kTestChannels)
                     .set<LoggingComponentsOption>({"rpc"})
                     .set<UnifiedCredentialsOption>(credentials)),
             factory)
      .second;
}

TEST_F(StorageStubFactory, ReadObject) {
  ::testing::InSequence sequence;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([this](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockStorageStub>();
        EXPECT_CALL(*mock, ReadObject)
            .WillOnce(
                [this](auto context, Options const& options,
                       google::storage::v2::ReadObjectRequest const& request) {
                  // Verify the Auth decorator is present
                  EXPECT_THAT(context->credentials(), NotNull());
                  // Verify the Metadata decorator is present
                  IsContextMDValid(*context,
                                   "google.storage.v2.Storage.ReadObject",
                                   request);
                  // Verify the options are passed through
                  EXPECT_THAT(options.get<UserAgentProductsOption>(),
                              Contains("test-only/1"));
                  auto stream = std::make_unique<MockObjectMediaStream>();
                  EXPECT_CALL(*stream, Read)
                      .WillOnce(Return(
                          Status(StatusCode::kUnavailable, "nothing here")));
                  return stream;
                });
        return mock;
      });
  EXPECT_CALL(factory, Call)
      .Times(kTestChannels - 1)
      .WillRepeatedly([](std::shared_ptr<grpc::Channel> const&) {
        return std::make_shared<MockStorageStub>();
      });

  ScopedLog log;
  internal::AutomaticallyCreatedBackgroundThreads pool;
  auto stub = CreateTestStub(pool.cq(), factory.AsStdFunction(), {});
  auto stream =
      stub->ReadObject(std::make_shared<grpc::ClientContext>(),
                       Options{}.set<UserAgentProductsOption>({"test-only/1"}),
                       google::storage::v2::ReadObjectRequest{});
  google::storage::v2::ReadObjectResponse response;
  auto status = stream->Read(&response);
  EXPECT_TRUE(status.has_value());
  EXPECT_THAT(*status, StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(log.ExtractLines(), Contains(HasSubstr("ReadObject")));
}

TEST_F(StorageStubFactory, WriteObject) {
  ::testing::InSequence sequence;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([this](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockStorageStub>();
        EXPECT_CALL(*mock, AsyncWriteObject)
            .WillOnce([this](google::cloud::CompletionQueue const&,
                             auto context, auto /*options*/) {
              // Verify the Auth decorator is present
              EXPECT_THAT(context->credentials(), NotNull());
              // Verify the Metadata decorator is present
              IsContextMDValid(*context,
                               "google.storage.v2.Storage.WriteObject",
                               google::storage::v2::WriteObjectRequest{});
              auto stream = std::make_unique<MockAsyncInsertStream>();
              EXPECT_CALL(*stream, Start)
                  .WillOnce(Return(ByMove(make_ready_future(true))));
              EXPECT_CALL(*stream, Finish)
                  .WillOnce(Return(ByMove(make_ready_future(
                      StatusOr<google::storage::v2::WriteObjectResponse>(
                          Status(StatusCode::kUnavailable, "nothing here"))))));
              return stream;
            });
        return mock;
      });
  EXPECT_CALL(factory, Call)
      .Times(kTestChannels - 1)
      .WillRepeatedly([](std::shared_ptr<grpc::Channel> const&) {
        return std::make_shared<MockStorageStub>();
      });

  ScopedLog log;
  internal::AutomaticallyCreatedBackgroundThreads pool;
  auto stub = CreateTestStub(pool.cq(), factory.AsStdFunction(), {});
  auto stream =
      stub->AsyncWriteObject(pool.cq(), std::make_shared<grpc::ClientContext>(),
                             google::cloud::internal::MakeImmutableOptions({}));
  EXPECT_TRUE(stream->Start().get());
  auto close = stream->Finish().get();
  EXPECT_THAT(close, StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(log.ExtractLines(), Contains(HasSubstr("WriteObject")));
}

TEST_F(StorageStubFactory, StartResumableWrite) {
  ::testing::InSequence sequence;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([this](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockStorageStub>();
        EXPECT_CALL(*mock, StartResumableWrite)
            .WillOnce([this](
                          grpc::ClientContext& context, Options const&,
                          google::storage::v2::StartResumableWriteRequest const&
                              request) {
              // Verify the Auth decorator is present
              EXPECT_THAT(context.credentials(), NotNull());
              // Verify the Metadata decorator is present
              IsContextMDValid(context,
                               "google.storage.v2.Storage.StartResumableWrite",
                               request);
              return StatusOr<google::storage::v2::StartResumableWriteResponse>(
                  Status(StatusCode::kUnavailable, "nothing here"));
            });
        return mock;
      });
  EXPECT_CALL(factory, Call)
      .Times(kTestChannels - 1)
      .WillRepeatedly([](std::shared_ptr<grpc::Channel> const&) {
        return std::make_shared<MockStorageStub>();
      });

  ScopedLog log;
  internal::AutomaticallyCreatedBackgroundThreads pool;
  auto stub = CreateTestStub(pool.cq(), factory.AsStdFunction(), {});
  grpc::ClientContext context;
  auto response = stub->StartResumableWrite(context, Options{}, {});
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(log.ExtractLines(), Contains(HasSubstr("StartResumableWrite")));
}

TEST_F(StorageStubFactory, QueryWriteStatus) {
  ::testing::InSequence sequence;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([this](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockStorageStub>();
        EXPECT_CALL(*mock, QueryWriteStatus)
            .WillOnce([this](grpc::ClientContext& context, Options const&,
                             google::storage::v2::QueryWriteStatusRequest const&
                                 request) {
              // Verify the Auth decorator is present
              EXPECT_THAT(context.credentials(), NotNull());
              // Verify the Metadata decorator is present
              IsContextMDValid(context,
                               "google.storage.v2.Storage.QueryWriteStatus",
                               request);
              return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
                  Status(StatusCode::kUnavailable, "nothing here"));
            });
        return mock;
      });
  EXPECT_CALL(factory, Call)
      .Times(kTestChannels - 1)
      .WillRepeatedly([](std::shared_ptr<grpc::Channel> const&) {
        return std::make_shared<MockStorageStub>();
      });

  ScopedLog log;
  internal::AutomaticallyCreatedBackgroundThreads pool;
  auto stub = CreateTestStub(pool.cq(), factory.AsStdFunction(), {});
  grpc::ClientContext context;
  auto response = stub->QueryWriteStatus(context, Options{}, {});
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(log.ExtractLines(), Contains(HasSubstr("QueryWriteStatus")));
}

/// @test Verify `CreateDecoratedStubs()` logs the effective transport.
TEST_F(StorageStubFactory, LogsChannelConfiguration) {
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        return std::make_shared<MockStorageStub>();
      });

  ScopedLog log;
  internal::AutomaticallyCreatedBackgroundThreads pool;
  // `CreateTestStub()` sets `EndpointOption("localhost:1")`, so enabling
  // `DirectPathXdsOverInterconnectOption` triggers a warning from
  // `LogChannelConfiguration()` on both gRPC < 1.85 and >= 1.85. Match the
  // common prefix to verify `CreateDecoratedStubs()` invokes it.
  std::shared_ptr<StorageStub> const stub = CreateTestStub(
      pool.cq(), factory.AsStdFunction(),
      Options{}
          .set<storage_experimental::DirectPathXdsOverInterconnectOption>(true)
          .set<GrpcNumChannelsOption>(1));
  ASSERT_THAT(stub, NotNull());

  EXPECT_THAT(log.ExtractLines(),
              Contains(AllOf(HasSubstr("DirectPath over Interconnect"),
                             HasSubstr("endpoint=localhost:1"))));
}

/// Unsets the variables that make gRPC send a new channel through a proxy, so
/// the tests that open a channel do not depend on the environment.
class ScopedNoGrpcProxy {
 private:
  ScopedEnvironment grpc_proxy_{"grpc_proxy", std::nullopt};
  ScopedEnvironment https_proxy_{"https_proxy", std::nullopt};
  ScopedEnvironment http_proxy_{"http_proxy", std::nullopt};
};

class FakeIamCredentials final
    : public google::iam::credentials::v1::IAMCredentials::Service {
 public:
  grpc::Status SignBlob(
      grpc::ServerContext*,
      google::iam::credentials::v1::SignBlobRequest const*,
      google::iam::credentials::v1::SignBlobResponse* response) override {
    response->set_key_id("test-only-key-id");
    return grpc::Status::OK;
  }
};

/// @test Verify `CreateStorageIamStub()` connects to the endpoint in
/// `IamEndpointOption`.
TEST_F(StorageStubFactory, CreateStorageIamStubUsesIamEndpointOption) {
  ScopedEnvironment universe_domain("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    std::nullopt);
  ScopedNoGrpcProxy no_proxy;
  FakeIamCredentials service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  std::unique_ptr<grpc::Server> const server = builder.BuildAndStart();
  ASSERT_THAT(server, NotNull());
  ASSERT_NE(port, 0);

  internal::AutomaticallyCreatedBackgroundThreads pool;
  // The universe domain does not resolve, so the call succeeds only if the
  // stub connects to the endpoint in `IamEndpointOption`.
  std::shared_ptr<internal::MinimalIamCredentialsStub> const stub =
      CreateStorageIamStub(
          pool.cq(),
          Options{}
              .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
              .set<internal::UniverseDomainOption>("test-only.invalid")
              .set<storage::IamEndpointOption>(
                  "https://localhost:" + std::to_string(port) + "/v1"));
  ASSERT_THAT(stub, NotNull());

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(30));
  StatusOr<google::iam::credentials::v1::SignBlobResponse> const response =
      stub->SignBlob(context, google::iam::credentials::v1::SignBlobRequest{});
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(response->key_id(), "test-only-key-id");
}

struct IamEndpointTestCase {
  std::string iam_endpoint;
  std::string expected_endpoint;
};

class MakeStorageIamCredentialsOptionsEndpointTest
    : public ::testing::TestWithParam<IamEndpointTestCase> {};

/// @test Verify the options for the IAM Credentials channel take their endpoint
/// from `IamEndpointOption`: the authority (typically `host[:port]`) of an
/// `http://` or `https://` URL, and any other value unchanged. A host under
/// `googleapis.com` is the exception: by default, REST sends
/// `Host: iamcredentials.googleapis.com` to such an endpoint, and this channel
/// has no separate authority, so it connects to that name. The universe domain
/// names a different host, so the expected value can only come from
/// `IamEndpointOption`.
TEST_P(MakeStorageIamCredentialsOptionsEndpointTest, UsesIamEndpointOption) {
  IamEndpointTestCase const& test_case = GetParam();
  Options const options = MakeStorageIamCredentialsOptions(
      Options{}
          .set<internal::UniverseDomainOption>("ud.test-only.invalid")
          .set<storage::IamEndpointOption>(test_case.iam_endpoint));
  EXPECT_EQ(options.get<EndpointOption>(), test_case.expected_endpoint)
      << "iam_endpoint=" << test_case.iam_endpoint;
}

INSTANTIATE_TEST_SUITE_P(
    StorageStubFactory, MakeStorageIamCredentialsOptionsEndpointTest,
    ::testing::Values(
        // REST URLs: the scheme is matched without regard to case, and the
        // authority ends at the first `/`, `?`, or `#`.
        IamEndpointTestCase{"https://iam.example.com/v1", "iam.example.com"},
        IamEndpointTestCase{"https://iam.example.com", "iam.example.com"},
        IamEndpointTestCase{"https://iam.example.com/", "iam.example.com"},
        IamEndpointTestCase{"https://iam.example.com:8443/v1",
                            "iam.example.com:8443"},
        IamEndpointTestCase{"http://localhost:8080/iamapi", "localhost:8080"},
        // The scheme adds no port.
        IamEndpointTestCase{"http://localhost/iamapi", "localhost"},
        IamEndpointTestCase{"HTTPS://iam.example.com/v1", "iam.example.com"},
        IamEndpointTestCase{"HTTP://localhost:8080/iamapi", "localhost:8080"},
        IamEndpointTestCase{"https://[::1]:8443/v1", "[::1]:8443"},
        IamEndpointTestCase{"https://[2001:db8::1]/v1", "[2001:db8::1]"},
        IamEndpointTestCase{"https://iam.example.com?a=b", "iam.example.com"},
        IamEndpointTestCase{"https://iam.example.com#f", "iam.example.com"},
        // A URL without a host yields an empty endpoint, as an empty value
        // does.
        IamEndpointTestCase{"", ""}, IamEndpointTestCase{"https://", ""},
        IamEndpointTestCase{"http:///v1", ""},
        IamEndpointTestCase{"https://?a=b", ""},
        IamEndpointTestCase{"https://#f", ""},
        // A port without a host is kept.
        IamEndpointTestCase{"https://:443/v1", ":443"},
        // Any other value is a gRPC target. A path is only removed from
        // `http://` and `https://` URLs.
        IamEndpointTestCase{"iam.example.com", "iam.example.com"},
        IamEndpointTestCase{"iam.example.com:443", "iam.example.com:443"},
        IamEndpointTestCase{"[::1]:8443", "[::1]:8443"},
        IamEndpointTestCase{"dns:///iam.example.com:443",
                            "dns:///iam.example.com:443"},
        IamEndpointTestCase{"ipv4:127.0.0.1:8080", "ipv4:127.0.0.1:8080"},
        IamEndpointTestCase{"unix:/tmp/iam.sock", "unix:/tmp/iam.sock"},
        IamEndpointTestCase{"iam.example.com/v1", "iam.example.com/v1"},
        // A host under `googleapis.com` yields the IAM Credentials host: with
        // or without a port, in any case, with a trailing dot, and for the IAM
        // Credentials host itself.
        IamEndpointTestCase{"https://iamcredentials.googleapis.com/v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"https://private.googleapis.com/v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"https://restricted.googleapis.com/v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"https://private.googleapis.com:443/v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"HTTPS://PRIVATE.GOOGLEAPIS.COM/v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"https://private.googleapis.com./v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"https://private.googleapis.com.:443/v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"https://googleapis.com/v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"GOOGLEAPIS.COM", "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"googleapis.com:443",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"https://iamcredentials-test.p.googleapis.com/v1",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"private.googleapis.com",
                            "iamcredentials.googleapis.com"},
        IamEndpointTestCase{"private.googleapis.com:443",
                            "iamcredentials.googleapis.com"},
        // Only a whole domain suffix of `googleapis.com` counts; other Google
        // domains such as `accounts.google.com` are left unchanged.
        IamEndpointTestCase{
            "https://iamcredentials.googleapis.com.example.com/v1",
            "iamcredentials.googleapis.com.example.com"},
        IamEndpointTestCase{"https://notgoogleapis.com/v1",
                            "notgoogleapis.com"},
        IamEndpointTestCase{"https://googleapis.com.example.com/v1",
                            "googleapis.com.example.com"},
        IamEndpointTestCase{"https://accounts.google.com/o/oauth2/token",
                            "accounts.google.com"},
        IamEndpointTestCase{"https://sub.accounts.google.com/v1",
                            "sub.accounts.google.com"},
        IamEndpointTestCase{"accounts.google.com:443",
                            "accounts.google.com:443"},
        // The `googleapis.com` rule does not apply to a gRPC URI, an empty or
        // non-numeric port, an invalid DNS hostname, a schemeless value with a
        // path, query, or fragment, or an authority with user info, `%`, `\`,
        // whitespace, or control characters.
        IamEndpointTestCase{"dns:///private.googleapis.com",
                            "dns:///private.googleapis.com"},
        IamEndpointTestCase{"dns:///private.googleapis.com:443",
                            "dns:///private.googleapis.com:443"},
        IamEndpointTestCase{"dns:private.googleapis.com:443",
                            "dns:private.googleapis.com:443"},
        IamEndpointTestCase{"private.googleapis.com:notaport",
                            "private.googleapis.com:notaport"},
        IamEndpointTestCase{"private.googleapis.com:",
                            "private.googleapis.com:"},
        IamEndpointTestCase{"https://private.googleapis.com:/v1",
                            "private.googleapis.com:"},
        IamEndpointTestCase{"https://private.googleapis.com../v1",
                            "private.googleapis.com.."},
        IamEndpointTestCase{"https://.googleapis.com/v1", ".googleapis.com"},
        IamEndpointTestCase{"https://-bad.googleapis.com/v1",
                            "-bad.googleapis.com"},
        IamEndpointTestCase{"https://foo..googleapis.com/v1",
                            "foo..googleapis.com"},
        IamEndpointTestCase{"https://private.googleapis.com\\evil/v1",
                            "private.googleapis.com\\evil"},
        IamEndpointTestCase{"https://evil\\private.googleapis.com/v1",
                            "evil\\private.googleapis.com"},
        IamEndpointTestCase{"https://private.google%61pis.com/v1",
                            "private.google%61pis.com"},
        IamEndpointTestCase{"https://foo%20.googleapis.com/v1",
                            "foo%20.googleapis.com"},
        IamEndpointTestCase{"https://private.googleapis.com /v1",
                            "private.googleapis.com "},
        IamEndpointTestCase{"https://private.googleapis.com\t/v1",
                            "private.googleapis.com\t"},
        IamEndpointTestCase{" private.googleapis.com",
                            " private.googleapis.com"},
        IamEndpointTestCase{"private.googleapis.com/v1",
                            "private.googleapis.com/v1"},
        IamEndpointTestCase{"private.googleapis.com:443/v1",
                            "private.googleapis.com:443/v1"},
        IamEndpointTestCase{"iam.example.com/x.googleapis.com",
                            "iam.example.com/x.googleapis.com"},
        IamEndpointTestCase{"iam.example.com?h=.googleapis.com",
                            "iam.example.com?h=.googleapis.com"},
        IamEndpointTestCase{"iam.example.com#.googleapis.com",
                            "iam.example.com#.googleapis.com"},
        IamEndpointTestCase{"https://user@private.googleapis.com/v1",
                            "user@private.googleapis.com"},
        IamEndpointTestCase{"https://googleapis.com:pw@other.example/v1",
                            "googleapis.com:pw@other.example"}));

/// @test Verify `IamEndpointOption` takes precedence over
/// `GOOGLE_CLOUD_UNIVERSE_DOMAIN`, as it does over `UniverseDomainOption`.
TEST(MakeStorageIamCredentialsOptions, IamEndpointOptionOverridesEnvVar) {
  ScopedEnvironment universe_domain("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    "ud.test-only.invalid");
  Options const options = MakeStorageIamCredentialsOptions(
      Options{}.set<storage::IamEndpointOption>("https://iam.example.com/v1"));
  EXPECT_EQ(options.get<EndpointOption>(), "iam.example.com");
}

/// @test Verify that without `IamEndpointOption` the IAM Credentials channel
/// uses the IAM Credentials endpoint for the universe domain. The endpoint for
/// Cloud Storage plays no part in it.
TEST(MakeStorageIamCredentialsOptions, WithoutIamEndpointOption) {
  ScopedEnvironment universe_domain("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    std::nullopt);
  Options const defaults = MakeStorageIamCredentialsOptions(
      Options{}.set<EndpointOption>("storage.example.com"));
  EXPECT_EQ(defaults.get<EndpointOption>(), "iamcredentials.googleapis.com");

  Options const with_universe_domain = MakeStorageIamCredentialsOptions(
      Options{}.set<internal::UniverseDomainOption>("ud.test-only.invalid"));
  EXPECT_EQ(with_universe_domain.get<EndpointOption>(),
            "iamcredentials.ud.test-only.invalid");
}

/// @test Verify that with `IamEndpointOption` the result replaces the Cloud
/// Storage endpoint and keeps unrelated options.
TEST(MakeStorageIamCredentialsOptions, KeepsUnrelatedOptions) {
  Options const options = MakeStorageIamCredentialsOptions(
      Options{}
          .set<EndpointOption>("storage.example.com")
          .set<LoggingComponentsOption>({"rpc"})
          .set<storage::IamEndpointOption>("https://iam.example.com/v1"));
  EXPECT_EQ(options.get<EndpointOption>(), "iam.example.com");
  EXPECT_THAT(options.get<LoggingComponentsOption>(), Contains("rpc"));
}

/// @test Verify `MakeStorageIamCredentialsOptions()` drops
/// `GrpcComputeEngineUseGoogleDefaultOption` whether or not
/// `IamEndpointOption` is set, and keeps other credential options.
TEST(MakeStorageIamCredentialsOptions, UnsetsComputeEngineUseGoogleDefault) {
  ScopedEnvironment universe_domain("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    std::nullopt);
  Options const without_iam_endpoint = MakeStorageIamCredentialsOptions(
      Options{}
          .set<EndpointOption>("google-c2p:///storage.googleapis.com")
          .set<internal::GrpcComputeEngineUseGoogleDefaultOption>(true)
          .set<internal::GrpcGoogleDefaultTlsOnlyOption>(true));
  EXPECT_EQ(without_iam_endpoint.get<EndpointOption>(),
            "iamcredentials.googleapis.com");
  EXPECT_FALSE(without_iam_endpoint
                   .has<internal::GrpcComputeEngineUseGoogleDefaultOption>());
  EXPECT_TRUE(
      without_iam_endpoint.get<internal::GrpcGoogleDefaultTlsOnlyOption>());

  Options const with_iam_endpoint = MakeStorageIamCredentialsOptions(
      Options{}
          .set<EndpointOption>("google-c2p:///storage.googleapis.com")
          .set<internal::GrpcComputeEngineUseGoogleDefaultOption>(true)
          .set<internal::GrpcGoogleDefaultTlsOnlyOption>(true)
          .set<storage::IamEndpointOption>("https://iam.example.com/v1"));
  EXPECT_EQ(with_iam_endpoint.get<EndpointOption>(), "iam.example.com");
  EXPECT_FALSE(with_iam_endpoint
                   .has<internal::GrpcComputeEngineUseGoogleDefaultOption>());
  EXPECT_TRUE(
      with_iam_endpoint.get<internal::GrpcGoogleDefaultTlsOnlyOption>());
}

struct EmptyIamEndpointTestCase {
  std::string test_name;
  std::function<Options()> make_credentials_options;
};

class CreateStorageIamStubEmptyIamEndpointTest
    : public ::testing::TestWithParam<EmptyIamEndpointTestCase> {};

/// @test Verify `CreateStorageIamStub()` gives gRPC an empty target when
/// `IamEndpointOption` is empty, with either kind of credentials option: the
/// RPC fails with an error that the Storage retry policies treat as permanent.
/// The status code depends on the gRPC version and is not checked. The
/// universe domain does not resolve, so no service can receive the request.
TEST_P(CreateStorageIamStubEmptyIamEndpointTest, RpcFailsWithPermanentError) {
  ScopedEnvironment universe_domain("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    std::nullopt);
  ScopedNoGrpcProxy no_proxy;
  internal::AutomaticallyCreatedBackgroundThreads pool;
  Options options = GetParam().make_credentials_options();
  options.set<internal::UniverseDomainOption>("test-only.invalid");
  options.set<storage::IamEndpointOption>("");
  std::shared_ptr<internal::MinimalIamCredentialsStub> const stub =
      CreateStorageIamStub(pool.cq(), options);
  ASSERT_THAT(stub, NotNull());

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(30));
  StatusOr<google::iam::credentials::v1::SignBlobResponse> const response =
      stub->SignBlob(context, google::iam::credentials::v1::SignBlobRequest{});
  ASSERT_THAT(response, Not(IsOk()));
  EXPECT_TRUE(
      storage::internal::StatusTraits::IsPermanentFailure(response.status()))
      << "status=" << response.status();
}

INSTANTIATE_TEST_SUITE_P(
    StorageStubFactory, CreateStorageIamStubEmptyIamEndpointTest,
    ::testing::Values(
        EmptyIamEndpointTestCase{
            "UnifiedCredentials",
            [] {
              return Options{}.set<UnifiedCredentialsOption>(
                  MakeInsecureCredentials());
            }},
        EmptyIamEndpointTestCase{"GrpcCredentialOption",
                                 [] {
                                   return Options{}.set<GrpcCredentialOption>(
                                       grpc::InsecureChannelCredentials());
                                 }}),
    [](::testing::TestParamInfo<EmptyIamEndpointTestCase> const& info) {
      return info.param.test_name;
    });

struct IamStubComputeEngineOptionTestCase {
  std::string test_name;
  std::optional<std::string> iam_endpoint;
};

class IamStubComputeEngineOptionTest
    : public ::testing::TestWithParam<IamStubComputeEngineOptionTestCase> {};

/// @test Verify `CreateStorageIamStub()` creates its authentication strategy
/// from the options for the IAM Credentials channel, which drop
/// `GrpcComputeEngineUseGoogleDefaultOption` whether or not
/// `IamEndpointOption` is set. With the option the strategy for Compute Engine
/// credentials logs a line naming `grpc::GoogleDefaultCredentials()` whatever
/// gRPC returns, so the absence of that line shows on any host that the option
/// did not reach the strategy. The strategy then attaches per-call credentials
/// to the IAM RPC, as it does without the option; on a Compute Engine host the
/// option would select channel credentials instead, which leave the context
/// without credentials. A direct call to the strategy with the option confirms
/// the line the test looks for is still what the strategy logs. The RPC is
/// canceled before it starts, and its endpoint cannot resolve, so the test
/// needs no network.
TEST_P(IamStubComputeEngineOptionTest,
       IgnoresComputeEngineUseGoogleDefaultOption) {
  ScopedEnvironment adc("GOOGLE_APPLICATION_CREDENTIALS", std::nullopt);
  ScopedEnvironment home("HOME", std::nullopt);
  ScopedEnvironment appdata("APPDATA", std::nullopt);
  ScopedEnvironment universe_domain("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    std::nullopt);
  ScopedNoGrpcProxy no_proxy;
  internal::AutomaticallyCreatedBackgroundThreads pool;
  Options options =
      Options{}
          .set<UnifiedCredentialsOption>(MakeComputeEngineCredentials())
          .set<internal::GrpcComputeEngineUseGoogleDefaultOption>(true)
          .set<internal::UniverseDomainOption>("test-only.invalid");
  if (GetParam().iam_endpoint.has_value()) {
    options.set<storage::IamEndpointOption>(*GetParam().iam_endpoint);
  }
  ScopedLog log;
  std::shared_ptr<internal::MinimalIamCredentialsStub> const stub =
      CreateStorageIamStub(pool.cq(), options);
  ASSERT_THAT(stub, NotNull());
  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("grpc::GoogleDefaultCredentials()"))));
  (void)internal::MakeComputeEngineAuthenticationStrategy(
      Options{}.set<internal::GrpcComputeEngineUseGoogleDefaultOption>(true),
      [] { return std::shared_ptr<grpc::ChannelCredentials>{}; });
  EXPECT_THAT(log.ExtractLines(),
              Contains(HasSubstr("grpc::GoogleDefaultCredentials()")));

  grpc::ClientContext context;
  context.TryCancel();
  StatusOr<google::iam::credentials::v1::SignBlobResponse> const response =
      stub->SignBlob(context, google::iam::credentials::v1::SignBlobRequest{});
  EXPECT_THAT(response, StatusIs(StatusCode::kCancelled));
  EXPECT_THAT(context.credentials(), NotNull());
}

INSTANTIATE_TEST_SUITE_P(
    StorageStubFactory, IamStubComputeEngineOptionTest,
    ::testing::Values(
        IamStubComputeEngineOptionTestCase{"WithoutIamEndpoint", std::nullopt},
        IamStubComputeEngineOptionTestCase{"WithIamEndpoint",
                                           "https://iam.test-only.invalid/v1"}),
    [](::testing::TestParamInfo<IamStubComputeEngineOptionTestCase> const&
           info) { return info.param.test_name; });

using ::google::cloud::testing_util::DisableTracing;
using ::google::cloud::testing_util::EnableTracing;
using ::google::cloud::testing_util::SpanNamed;
using ::google::cloud::testing_util::ValidateNoPropagator;
using ::google::cloud::testing_util::ValidatePropagator;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

TEST_F(StorageStubFactory, TracingEnabled) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockStorageStub>();
        EXPECT_CALL(*mock, DeleteBucket)
            .WillOnce([](auto& context, auto const&, auto const&) {
              ValidatePropagator(context);
              return internal::AbortedError("fail");
            });
        return mock;
      });

  internal::AutomaticallyCreatedBackgroundThreads pool;
  auto stub = CreateTestStub(pool.cq(), factory.AsStdFunction(),
                             EnableTracing({}).set<GrpcNumChannelsOption>(1));
  grpc::ClientContext context;
  (void)stub->DeleteBucket(context, Options{}, {});

  EXPECT_THAT(span_catcher->GetSpans(),
              ElementsAre(SpanNamed("google.storage.v2.Storage/DeleteBucket")));
}

TEST_F(StorageStubFactory, TracingDisabled) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockStorageStub>();
        EXPECT_CALL(*mock, DeleteBucket)
            .WillOnce([](auto& context, auto const&, auto const&) {
              ValidateNoPropagator(context);
              return internal::AbortedError("fail");
            });
        return mock;
      });

  internal::AutomaticallyCreatedBackgroundThreads pool;
  auto stub = CreateTestStub(pool.cq(), factory.AsStdFunction(),
                             DisableTracing({}).set<GrpcNumChannelsOption>(1));
  grpc::ClientContext context;
  (void)stub->DeleteBucket(context, Options{}, {});

  EXPECT_THAT(span_catcher->GetSpans(), IsEmpty());
}

TEST_F(StorageStubFactory, StandardMetricsInsideTracingAndRespectsOptOut) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::testing_util::MockCounter;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockMeter;
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::_;
  using ::testing::Eq;

  std::shared_ptr<testing_util::SpanCatcher> const span_catcher =
      testing_util::InstallSpanCatcher();

  auto attempt_counter = std::make_unique<MockCounter<std::uint64_t>>();
  std::map<std::string, std::string> recorded_attrs;
  bool recorded_inside_active_span = false;
  EXPECT_CALL(*attempt_counter, Add(std::uint64_t{1}, _, _))
      .WillOnce([&](std::uint64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        recorded_attrs = ExtractStringMetricAttrs(kv);
        recorded_inside_active_span =
            opentelemetry::trace::GetSpan(ctx)->GetContext().IsValid();
      });
  auto error_counter = std::make_unique<MockCounter<std::uint64_t>>();
  std::map<std::string, std::string> error_attrs;
  bool error_inside_active_span = false;
  EXPECT_CALL(*error_counter, Add(std::uint64_t{1}, _, _))
      .WillOnce([&](std::uint64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        error_attrs = ExtractStringMetricAttrs(kv);
        error_inside_active_span =
            opentelemetry::trace::GetSpan(ctx)->GetContext().IsValid();
      });
  opentelemetry::nostd::shared_ptr<MockMeter> attempt_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*attempt_meter,
              CreateUInt64Counter(Eq("gcp.storage.client.attempts"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          attempt_counter.release()))));
  EXPECT_CALL(*attempt_meter,
              CreateUInt64Counter(Eq("gcp.storage.client.errors"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          error_counter.release()))));
  EXPECT_CALL(*attempt_meter,
              CreateUInt64Counter(Eq("gcp.storage.client.retries"), _, _))
      .WillOnce(
          Return(ByMove(opentelemetry::nostd::unique_ptr<
                        opentelemetry::metrics::Counter<std::uint64_t>>{})));

  auto duration_hist = std::make_unique<MockHistogram<double>>();
  std::map<std::string, std::string> duration_attrs;
  bool duration_inside_active_span = false;
  EXPECT_CALL(*duration_hist, Record(_, _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        duration_attrs = ExtractStringMetricAttrs(kv);
        duration_inside_active_span =
            opentelemetry::trace::GetSpan(ctx)->GetContext().IsValid();
      });
  auto extra_meter = std::make_shared<::testing::NiceMock<MockMeter>>();
  EXPECT_CALL(*extra_meter, CreateDoubleHistogram)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<::testing::NiceMock<MockHistogram<double>>>();
      });
  EXPECT_CALL(*extra_meter,
              CreateDoubleHistogram(Eq("rpc.client.call.duration"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Histogram<double>>(
          duration_hist.release()))));
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              attempt_meter)))
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              extra_meter)))
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              extra_meter)));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockStorageStub>();
        EXPECT_CALL(*mock, DeleteBucket)
            .WillOnce([](auto& context, auto const&, auto const&) {
              ValidatePropagator(context);
              return internal::AbortedError("fail");
            });
        return mock;
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  Options const opts =
      EnableTracing({})
          .set<GrpcNumChannelsOption>(1)
          .set<EndpointOption>("https://private.googleapis.com:8443")
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(provider));
  std::shared_ptr<StorageStub> stub =
      CreateTestStub(pool.cq(), factory.AsStdFunction(), opts);
  grpc::ClientContext context;
  EXPECT_THAT(stub->DeleteBucket(context, Options{}, {}),
              testing_util::StatusIs(StatusCode::kAborted));

  EXPECT_EQ(recorded_attrs["rpc.system.name"], "grpc");
  EXPECT_EQ(recorded_attrs["server.address"], "private.googleapis.com");
  EXPECT_EQ(recorded_attrs["gcp.storage.operation"], "DeleteBucket");
  EXPECT_EQ(recorded_attrs["error.type"], "ABORTED");
  EXPECT_TRUE(recorded_inside_active_span);
  EXPECT_EQ(error_attrs["rpc.system.name"], "grpc");
  EXPECT_EQ(error_attrs["server.address"], "private.googleapis.com");
  EXPECT_EQ(error_attrs["gcp.storage.operation"], "DeleteBucket");
  EXPECT_EQ(error_attrs["error.type"], "ABORTED");
  EXPECT_TRUE(error_inside_active_span);
  EXPECT_EQ(duration_attrs["server.address"], "private.googleapis.com");
  EXPECT_TRUE(duration_inside_active_span);

  // `StorageTracingStub::EndSpan()` calls `GetServerInitialMetadata()`, which
  // asserts unless a real RPC ran, while `ValidatePropagator()` populates
  // `peer()`. Verify `server.unreached` wiring with `DisableTracing({})` so
  // `peer()` stays empty.
  auto unreached_counter = std::make_unique<MockCounter<std::uint64_t>>();
  std::map<std::string, std::string> unreached_attrs;
  EXPECT_CALL(*unreached_counter, Add(std::uint64_t{1}, _, _))
      .WillOnce([&](std::uint64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const&) {
        unreached_attrs = ExtractStringMetricAttrs(kv);
      });
  auto unreached_meter = std::make_shared<::testing::NiceMock<MockMeter>>();
  EXPECT_CALL(*unreached_meter, CreateUInt64Counter)
      .WillRepeatedly([](opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view,
                         opentelemetry::nostd::string_view) {
        return std::make_unique<
            ::testing::NiceMock<MockCounter<std::uint64_t>>>();
      });
  EXPECT_CALL(
      *unreached_meter,
      CreateUInt64Counter(Eq("gcp.storage.client.server.unreached"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          unreached_counter.release()))));
  auto unreached_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*unreached_provider, GetMeter)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              unreached_meter)));
  MockFactory unreached_factory;
  EXPECT_CALL(unreached_factory, Call)
      .WillOnce([](std::shared_ptr<grpc::Channel> const&) {
        auto mock = std::make_shared<MockStorageStub>();
        EXPECT_CALL(*mock, DeleteBucket).WillOnce([] {
          return internal::UnavailableError("no peer");
        });
        return mock;
      });
  std::shared_ptr<StorageStub> unreached_stub = CreateTestStub(
      pool.cq(), unreached_factory.AsStdFunction(),
      DisableTracing({})
          .set<GrpcNumChannelsOption>(1)
          .set<EndpointOption>("https://private.googleapis.com:8443")
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(unreached_provider)));
  grpc::ClientContext unreached_context;
  EXPECT_THAT(unreached_stub->DeleteBucket(unreached_context, Options{}, {}),
              testing_util::StatusIs(StatusCode::kUnavailable));
  EXPECT_EQ(unreached_attrs["server.address"], "private.googleapis.com");

  // Disabled option and explicit null provider skip GetMeter completely.
  auto unused_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*unused_provider, GetMeter).Times(0);
  MockFactory noop_factory;
  EXPECT_CALL(noop_factory, Call).Times(3).WillRepeatedly([](auto const&) {
    return std::make_shared<MockStorageStub>();
  });
  (void)CreateTestStub(
      pool.cq(), noop_factory.AsStdFunction(),
      DisableTracing({})
          .set<GrpcNumChannelsOption>(1)
          .set<storage_experimental::EnableOTelMetricsOption>(false)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(unused_provider)));
  (void)CreateTestStub(
      pool.cq(), noop_factory.AsStdFunction(),
      DisableTracing({})
          .set<GrpcNumChannelsOption>(1)
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>{}));
  // Unset OTelMeterProviderOption skips MakeStorageMetricsStub() completely
  // (CreateDecoratedStubs() does not look up a registered exporter or fall back
  // to the global MeterProvider).
  struct ScopedGlobalProvider {
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
        prev;
    explicit ScopedGlobalProvider(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
            next)
        : prev(opentelemetry::metrics::Provider::GetMeterProvider()) {
      opentelemetry::metrics::Provider::SetMeterProvider(std::move(next));
    }
    ~ScopedGlobalProvider() {
      opentelemetry::metrics::Provider::SetMeterProvider(std::move(prev));
    }
  };
  auto global_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*global_provider, GetMeter).Times(0);
  ScopedGlobalProvider const restore_global{
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          global_provider)};
  std::shared_ptr<StorageStub> unset_stub = CreateTestStub(
      pool.cq(), noop_factory.AsStdFunction(),
      DisableTracing({})
          .set<GrpcNumChannelsOption>(1)
          .set<storage_experimental::EnableOTelMetricsOption>(true));
  EXPECT_NE(unset_stub, nullptr);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

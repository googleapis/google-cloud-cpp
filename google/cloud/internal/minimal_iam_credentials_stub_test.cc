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

#include "google/cloud/internal/minimal_iam_credentials_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/api_client_header.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/testing_util/mock_minimal_iam_credentials_stub.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "google/cloud/testing_util/validate_propagator.h"
#include "google/cloud/universe_domain_options.h"
#include "google/iam/credentials/v1/iamcredentials.grpc.pb.h"
#include <gmock/gmock.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::MockMinimalIamCredentialsStub;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::google::iam::credentials::v1::GenerateAccessTokenRequest;
using ::google::iam::credentials::v1::GenerateAccessTokenResponse;
using ::google::iam::credentials::v1::SignBlobRequest;
using ::google::iam::credentials::v1::SignBlobResponse;
using ::testing::Contains;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::Return;

class MinimalIamCredentialsStubTest : public ::testing::Test {
 protected:
  void IsContextMDValid(grpc::ClientContext& context, std::string const& method,
                        google::protobuf::Message const& request) {
    return validate_metadata_fixture_.IsContextMDValid(
        context, method, request,
        google::cloud::internal::HandCraftedLibClientHeader());
  }

  static Status TransientError() {
    return Status(StatusCode::kUnavailable, "try-again");
  }

  testing_util::ScopedLog log_;
  ValidateMetadataFixture validate_metadata_fixture_;
};

TEST_F(MinimalIamCredentialsStubTest, AsyncGenerateAccessTokenLogging) {
  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock, AsyncGenerateAccessToken)
      .WillOnce([](CompletionQueue&, auto, GenerateAccessTokenRequest const&) {
        GenerateAccessTokenResponse response;
        response.set_access_token("test-only-token");
        return make_ready_future(make_status_or(response));
      });
  auto stub = DecorateMinimalIamCredentialsStub(
      mock, Options{}
                .set<LoggingComponentsOption>({"auth"})
                .set<GrpcTracingOptionsOption>(
                    TracingOptions{}.SetOptions("single_line_mode")));
  GenerateAccessTokenRequest request;
  request.set_name("projects/-/serviceAccounts/test-only-sa@not-valid");
  CompletionQueue cq;
  auto response = stub->AsyncGenerateAccessToken(
                          cq, std::make_shared<grpc::ClientContext>(), request)
                      .get();
  ASSERT_THAT(response, IsOk());
  auto const lines = log_.ExtractLines();
  EXPECT_THAT(lines, Contains(HasSubstr("AsyncGenerateAccessToken")));
  EXPECT_THAT(lines, Contains(HasSubstr("[censored]")));
  EXPECT_THAT(lines, Not(Contains(HasSubstr("test-only-token"))));
}

TEST_F(MinimalIamCredentialsStubTest, AsyncGenerateAccessTokenNoLogging) {
  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock, AsyncGenerateAccessToken)
      .WillOnce([](CompletionQueue&, auto, GenerateAccessTokenRequest const&) {
        GenerateAccessTokenResponse response;
        response.set_access_token("test-only-token");
        return make_ready_future(make_status_or(response));
      });
  auto stub = DecorateMinimalIamCredentialsStub(
      mock, Options{}.set<LoggingComponentsOption>({}));
  GenerateAccessTokenRequest request;
  request.set_name("projects/-/serviceAccounts/test-only-sa@not-valid");
  CompletionQueue cq;
  auto response = stub->AsyncGenerateAccessToken(
                          cq, std::make_shared<grpc::ClientContext>(), request)
                      .get();
  ASSERT_THAT(response, IsOk());
  auto const lines = log_.ExtractLines();
  EXPECT_THAT(lines, Not(Contains(HasSubstr("AsyncGenerateAccessToken"))));
}

TEST_F(MinimalIamCredentialsStubTest, SignBlobLogging) {
  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  SignBlobResponse expected;
  expected.set_key_id("test-only-key-id");
  expected.set_signed_blob("test-only-signed");
  EXPECT_CALL(*mock, SignBlob).WillOnce(Return(expected));
  std::shared_ptr<MinimalIamCredentialsStub> const stub =
      DecorateMinimalIamCredentialsStub(
          mock, Options{}
                    .set<LoggingComponentsOption>({"auth"})
                    .set<GrpcTracingOptionsOption>(
                        TracingOptions{}.SetOptions("single_line_mode")));
  SignBlobRequest request;
  request.set_name("projects/-/serviceAccounts/test-only-sa@not-valid");
  request.add_delegates("projects/-/serviceAccounts/test-only-delegate");
  request.add_delegates("projects/-/serviceAccounts/test-only-delegate-2");
  request.set_payload("test-only-payload");
  grpc::ClientContext context;
  StatusOr<SignBlobResponse> response = stub->SignBlob(context, request);
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(response->key_id(), "test-only-key-id");
  EXPECT_EQ(response->signed_blob(), "test-only-signed");
  std::vector<std::string> const lines = log_.ExtractLines();
  EXPECT_THAT(lines, Contains(HasSubstr("SignBlob")));
  EXPECT_THAT(lines,
              Contains(HasSubstr(
                  "name=projects/-/serviceAccounts/test-only-sa@not-valid")));
  EXPECT_THAT(lines,
              Contains(HasSubstr(
                  "delegates=[projects/-/serviceAccounts/test-only-delegate, "
                  "projects/-/serviceAccounts/test-only-delegate-2]")));
  EXPECT_THAT(lines, Contains(HasSubstr("payload=[censored]")));
  EXPECT_THAT(lines, Contains(HasSubstr("key_id=test-only-key-id")));
  EXPECT_THAT(lines, Contains(HasSubstr("signed_blob=[censored]")));
  EXPECT_THAT(lines, Not(Contains(HasSubstr("test-only-payload"))));
  EXPECT_THAT(lines, Not(Contains(HasSubstr("test-only-signed"))));
}

TEST_F(MinimalIamCredentialsStubTest, SignBlobLoggingError) {
  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock, SignBlob).WillOnce(Return(TransientError()));
  std::shared_ptr<MinimalIamCredentialsStub> const stub =
      DecorateMinimalIamCredentialsStub(
          mock, Options{}
                    .set<LoggingComponentsOption>({"auth"})
                    .set<GrpcTracingOptionsOption>(
                        TracingOptions{}.SetOptions("single_line_mode")));
  SignBlobRequest request;
  request.set_name("projects/-/serviceAccounts/test-only-sa@not-valid");
  request.add_delegates("projects/-/serviceAccounts/test-only-delegate");
  request.add_delegates("projects/-/serviceAccounts/test-only-delegate-2");
  request.set_payload("test-only-payload");
  grpc::ClientContext context;
  StatusOr<SignBlobResponse> response = stub->SignBlob(context, request);
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
  std::vector<std::string> const lines = log_.ExtractLines();
  EXPECT_THAT(lines, Contains(HasSubstr("SignBlob")));
  EXPECT_THAT(lines,
              Contains(HasSubstr(
                  "delegates=[projects/-/serviceAccounts/test-only-delegate, "
                  "projects/-/serviceAccounts/test-only-delegate-2]")));
  EXPECT_THAT(lines, Contains(HasSubstr("payload=[censored]")));
  EXPECT_THAT(lines, Contains(HasSubstr("status=")));
  EXPECT_THAT(lines, Contains(HasSubstr("try-again")));
  EXPECT_THAT(lines, Not(Contains(HasSubstr("test-only-payload"))));
  EXPECT_THAT(lines, Not(Contains(HasSubstr("response="))));
}

TEST_F(MinimalIamCredentialsStubTest, SignBlobNoLogging) {
  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  SignBlobResponse expected;
  expected.set_signed_blob("test-only-signed");
  EXPECT_CALL(*mock, SignBlob).WillOnce(Return(expected));
  auto stub = DecorateMinimalIamCredentialsStub(
      mock, Options{}.set<LoggingComponentsOption>({}));
  SignBlobRequest request;
  request.set_name("projects/-/serviceAccounts/test-only-sa@not-valid");
  grpc::ClientContext context;
  auto response = stub->SignBlob(context, request);
  ASSERT_THAT(response, IsOk());
  auto const lines = log_.ExtractLines();
  EXPECT_THAT(lines, Not(Contains(HasSubstr("SignBlob"))));
}

TEST_F(MinimalIamCredentialsStubTest, Invalid) {
  auto stub = MakeMinimalIamCredentialsStub(
      CreateAuthenticationStrategy(grpc::InsecureChannelCredentials()),
      Options{}.set<EndpointOption>("localhost:1"));

  GenerateAccessTokenRequest request;
  request.set_name("projects/-/serviceAccounts/test-only-sa@not-valid");
  AutomaticallyCreatedBackgroundThreads background;
  auto cq = background.cq();
  auto response = stub->AsyncGenerateAccessToken(
                          cq, std::make_shared<grpc::ClientContext>(), request)
                      .get();
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(MinimalIamCredentialsStubTest, AsyncGenerateAccessTokenMetadata) {
  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock, AsyncGenerateAccessToken)
      .WillOnce([this](CompletionQueue&, auto context,
                       GenerateAccessTokenRequest const& request) {
        IsContextMDValid(
            *context,
            "google.iam.credentials.v1.IAMCredentials.GenerateAccessToken",
            request);
        GenerateAccessTokenResponse response;
        response.set_access_token("test-only-token");
        return make_ready_future(make_status_or(response));
      });

  auto stub = DecorateMinimalIamCredentialsStub(
      mock, Options{}.set<LoggingComponentsOption>({}));
  GenerateAccessTokenRequest request;
  request.set_name("projects/-/serviceAccounts/test-only-sa@not-valid");
  CompletionQueue cq;
  auto response = stub->AsyncGenerateAccessToken(
                          cq, std::make_shared<grpc::ClientContext>(), request)
                      .get();
  ASSERT_THAT(response, IsOk());
  auto const lines = log_.ExtractLines();
  EXPECT_THAT(lines, Not(Contains(HasSubstr("AsyncGenerateAccessToken"))));
}

TEST_F(MinimalIamCredentialsStubTest, LoggingComponentNames) {
  struct TestCase {
    std::set<std::string> components;
    bool enabled;
  };
  // Note that "rpc" enables logging of this component for backwards
  // compatibility reasons.
  std::vector<TestCase> cases = {
      {{"auth"}, true},
      {{"rpc"}, true},
      {{"auth", "rpc"}, true},
      {{"rest"}, false},
  };

  for (auto const& c : cases) {
    auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
    EXPECT_CALL(*mock, SignBlob).WillOnce(Return(SignBlobResponse{}));
    auto stub = DecorateMinimalIamCredentialsStub(
        mock, Options{}.set<LoggingComponentsOption>(c.components));
    grpc::ClientContext context;
    (void)stub->SignBlob(context, SignBlobRequest{});
    auto const lines = log_.ExtractLines();
    if (c.enabled) {
      EXPECT_THAT(lines, Contains(HasSubstr("SignBlob")));
    } else {
      EXPECT_THAT(lines, Not(Contains(HasSubstr("SignBlob"))));
    }
  }
}

using ::google::cloud::testing_util::DisableTracing;
using ::google::cloud::testing_util::EnableTracing;
using ::google::cloud::testing_util::OTelAttribute;
using ::google::cloud::testing_util::SpanHasAttributes;
using ::google::cloud::testing_util::SpanHasInstrumentationScope;
using ::google::cloud::testing_util::SpanKindIsClient;
using ::google::cloud::testing_util::SpanNamed;
using ::google::cloud::testing_util::SpanWithStatus;
using ::google::cloud::testing_util::ThereIsAnActiveSpan;
using ::google::cloud::testing_util::ValidateNoPropagator;
using ::google::cloud::testing_util::ValidatePropagator;
using ::testing::_;
using ::testing::IsEmpty;

auto constexpr kErrorCode = "ABORTED";

TEST_F(MinimalIamCredentialsStubTest, AsyncGenerateAccessTokenNoTracing) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock, AsyncGenerateAccessToken)
      .WillOnce([](auto const&, auto context, auto const&) {
        ValidateNoPropagator(*context);
        EXPECT_FALSE(ThereIsAnActiveSpan());
        return make_ready_future<StatusOr<GenerateAccessTokenResponse>>(
            AbortedError("fail"));
      });

  auto stub =
      DecorateMinimalIamCredentialsStub(mock, DisableTracing(Options{}));
  CompletionQueue cq;
  grpc::ClientContext context;
  GenerateAccessTokenRequest request;
  auto response = stub->AsyncGenerateAccessToken(
      cq, std::make_shared<grpc::ClientContext>(), request);
  EXPECT_THAT(response.get(), StatusIs(StatusCode::kAborted));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(spans, IsEmpty());
}

TEST_F(MinimalIamCredentialsStubTest, AsyncGenerateAccessTokenTracing) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock, AsyncGenerateAccessToken)
      .WillOnce([](auto const&, auto context, auto const&) {
        ValidatePropagator(*context);
        EXPECT_FALSE(ThereIsAnActiveSpan());
        return make_ready_future<StatusOr<GenerateAccessTokenResponse>>(
            AbortedError("fail"));
      });

  auto stub = DecorateMinimalIamCredentialsStub(mock, EnableTracing(Options{}));
  CompletionQueue cq;
  grpc::ClientContext context;
  GenerateAccessTokenRequest request;
  auto response = stub->AsyncGenerateAccessToken(
      cq, std::make_shared<grpc::ClientContext>(), request);
  EXPECT_THAT(response.get(), StatusIs(StatusCode::kAborted));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(
          SpanHasInstrumentationScope(), SpanKindIsClient(),
          SpanNamed(
              "google.iam.credentials.v1.IAMCredentials/GenerateAccessToken"),
          SpanWithStatus(opentelemetry::trace::StatusCode::kError, "fail"),
          SpanHasAttributes(
              OTelAttribute<std::string>("grpc.peer", _),
              OTelAttribute<std::string>("gl-cpp.status_code", kErrorCode)))));
}

TEST_F(MinimalIamCredentialsStubTest, SignBlobNoTracing) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock, SignBlob).WillOnce([](auto& context, auto const&) {
    ValidateNoPropagator(context);
    EXPECT_FALSE(ThereIsAnActiveSpan());
    return AbortedError("fail");
  });

  auto stub =
      DecorateMinimalIamCredentialsStub(mock, DisableTracing(Options{}));
  grpc::ClientContext context;
  SignBlobRequest request;
  auto response = stub->SignBlob(context, request);
  EXPECT_THAT(response, StatusIs(StatusCode::kAborted));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(spans, IsEmpty());
}

TEST_F(MinimalIamCredentialsStubTest, SignBlobTracing) {
  auto span_catcher = testing_util::InstallSpanCatcher();

  auto mock = std::make_shared<MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock, SignBlob).WillOnce([](auto& context, auto const&) {
    ValidatePropagator(context);
    EXPECT_TRUE(ThereIsAnActiveSpan());
    return AbortedError("fail");
  });

  auto stub = DecorateMinimalIamCredentialsStub(mock, EnableTracing(Options{}));
  grpc::ClientContext context;
  SignBlobRequest request;
  auto response = stub->SignBlob(context, request);
  EXPECT_THAT(response, StatusIs(StatusCode::kAborted));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(
          SpanHasInstrumentationScope(), SpanKindIsClient(),
          SpanNamed("google.iam.credentials.v1.IAMCredentials/SignBlob"),
          SpanWithStatus(opentelemetry::trace::StatusCode::kError, "fail"),
          SpanHasAttributes(
              OTelAttribute<std::string>("grpc.peer", _),
              OTelAttribute<std::string>("gl-cpp.status_code", kErrorCode)))));
}

TEST(MakeMinimalIamCredentialsOptions, Default) {
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  Options const o = MakeMinimalIamCredentialsOptions(
      Options{}.set<EndpointOption>("storage.googleapis.com."));
  EXPECT_THAT(o.get<EndpointOption>(), Eq("iamcredentials.googleapis.com"));
}

TEST(MakeMinimalIamCredentialsOptions, WithoutUniverseDomain) {
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  Options const o = MakeMinimalIamCredentialsOptions(
      Options{}.set<EndpointOption>("storage.googleapis.com."));
  EXPECT_THAT(o.get<EndpointOption>(), Eq("iamcredentials.googleapis.com"));
}

TEST(MakeMinimalIamCredentialsOptions, WithUniverseDomain) {
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  Options const o = MakeMinimalIamCredentialsOptions(
      Options{}
          .set<EndpointOption>("storage.googleapis.com.")
          .set<internal::UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(o.get<EndpointOption>(), Eq("iamcredentials.my-ud.net"));
}

TEST(MakeMinimalIamCredentialsOptions, WithUniverseDomainEnvVar) {
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "env-ud.net");
  Options const o = MakeMinimalIamCredentialsOptions(
      Options{}.set<EndpointOption>("storage.googleapis.com."));
  EXPECT_THAT(o.get<EndpointOption>(), Eq("iamcredentials.env-ud.net"));
}

/// @test Verify the options for the IAM Credentials channel drop
/// `GrpcComputeEngineUseGoogleDefaultOption`, which a service sets for its own
/// endpoint, and keep the other credential settings of the service.
TEST(MakeMinimalIamCredentialsOptions, UnsetsComputeEngineUseGoogleDefault) {
  testing_util::ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
  Options const o = MakeMinimalIamCredentialsOptions(
      Options{}
          .set<EndpointOption>("google-c2p:///storage.googleapis.com")
          .set<GrpcComputeEngineUseGoogleDefaultOption>(true)
          .set<GrpcGoogleDefaultTlsOnlyOption>(true));
  EXPECT_THAT(o.get<EndpointOption>(), Eq("iamcredentials.googleapis.com"));
  EXPECT_FALSE(o.has<GrpcComputeEngineUseGoogleDefaultOption>());
  EXPECT_TRUE(o.get<GrpcGoogleDefaultTlsOnlyOption>());
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

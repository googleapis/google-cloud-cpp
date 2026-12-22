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

#include "google/cloud/internal/oauth2_external_account_credentials.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/oauth2_credential_constants.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/mock_http_payload.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/mock_rest_response.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/str_cat.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <optional>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::rest_internal::HttpStatusCode;
using ::google::cloud::rest_internal::RestRequest;
using ::google::cloud::rest_internal::RestResponse;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MakeMockHttpPayloadSuccess;
using ::google::cloud::testing_util::MockHttpPayload;
using ::google::cloud::testing_util::MockRestClient;
using ::google::cloud::testing_util::MockRestResponse;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::An;
using ::testing::AtMost;
using ::testing::ByMove;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::MatcherCast;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::Property;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::UnorderedElementsAre;
using ::testing::VariantWith;

using MockClientFactory =
    ::testing::MockFunction<std::unique_ptr<rest_internal::RestClient>(
        Options const&)>;

std::unique_ptr<RestResponse> MakeMockResponse(HttpStatusCode code,
                                               std::string contents) {
  auto response = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*response, StatusCode).WillRepeatedly(Return(code));
  EXPECT_CALL(std::move(*response), ExtractPayload)
      .Times(AtMost(1))
      .WillRepeatedly([contents = std::move(contents)]() mutable {
        return MakeMockHttpPayloadSuccess(std::move(contents));
      });
  return response;
}

std::unique_ptr<RestResponse> MakeMockResponseSuccess(std::string contents) {
  return MakeMockResponse(HttpStatusCode::kOk, std::move(contents));
}

// A full error payload, parseable as an error info.
auto constexpr kErrorPayload = R"""({
  "error": {
    "code": 404,
    "message": "token not found.",
    "status": "NOT_FOUND",
    "details": [
      {
        "@type": "type.googleapis.com/google.rpc.ErrorInfo",
        "reason": "TEST ONLY",
        "domain": "metadata.google.internal",
        "metadata": {
          "service": "metadata.google.internal",
          "context": "GKE"
        }
      }
    ]
  }
})""";

std::unique_ptr<RestResponse> MakeMockResponseError() {
  return MakeMockResponse(HttpStatusCode::kNotFound,
                          std::string{kErrorPayload});
}

std::unique_ptr<RestResponse> MakeMockResponsePartialError(
    std::string partial) {
  auto response = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*response, StatusCode)
      .WillRepeatedly(Return(HttpStatusCode::kOk));
  EXPECT_CALL(std::move(*response), ExtractPayload)
      .Times(AtMost(1))
      .WillRepeatedly([partial = std::move(partial)]() mutable {
        auto payload = std::make_unique<MockHttpPayload>();
        // This is shared by the next two mocking functions.
        auto c = std::make_shared<std::string>();
        EXPECT_CALL(*payload, HasUnreadData).WillRepeatedly([c] {
          return true;
        });
        EXPECT_CALL(*payload, Read)
            .WillRepeatedly(
                [c](absl::Span<char> buffer) -> StatusOr<std::size_t> {
                  auto const n = (std::min)(buffer.size(), c->size());
                  std::copy(c->begin(), std::next(c->begin(), n),
                            buffer.begin());
                  c->assign(c->substr(n));
                  if (n != 0) return n;
                  return Status{StatusCode::kUnavailable, "read error"};
                });
        return std::unique_ptr<rest_internal::HttpPayload>(std::move(payload));
      });
  return response;
}

using FormDataType = std::vector<std::pair<std::string, std::string>>;

struct TestOnlyOption {
  using Type = std::string;
};

MATCHER_P(WorkforceIdentityIs, pool_id, "has pool_id") {
  return pool_id == arg.pool_id;
}

MATCHER_P2(WorkloadIdentityIs, project_id, pool_id,
           "has project_id and pool_id") {
  return project_id == arg.project_id && pool_id == arg.pool_id;
}

TEST(ExternalAccount, ParseAwsSuccess) {
  // To simplify the test we provide all the parameters via environment
  // variables and avoid using imdsv2.
  auto const region = ScopedEnvironment("AWS_REGION", "expected-region");
  auto const access_key_id =
      ScopedEnvironment("AWS_ACCESS_KEY_ID", "test-access-key-id");
  auto const secret_access_key =
      ScopedEnvironment("AWS_SECRET_ACCESS_KEY", "test-secret-access-key");
  auto const token =
      ScopedEnvironment("AWS_SESSION_TOKEN", "test-session-token");
  auto constexpr kTestRegionUrl = "http://169.254.169.254/region";
  auto constexpr kTestMetadataUrl = "http://169.254.169.254/metadata";
  auto constexpr kTestVerificationUrl =
      "https://sts.{region}.aws.example.com"
      "?Action=GetCallerIdentity&Version=2011-06-15";
  auto constexpr kTestTokenType = "urn:ietf:params:aws:token-type:aws4_request";
  auto constexpr kTestAudience =
      "//iam.googleapis.com/projects/$PROJECT_NUMBER/locations/global/"
      "workloadIdentityPools/$POOL_ID/providers/$PROVIDER_ID";
  auto constexpr kUniverseDomain = "my-domain.net";

  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", kTestAudience},
      {"subject_token_type", kTestTokenType},
      {"token_url", "https://sts.my-domain.net/v1/token"},
      {"universe_domain", kUniverseDomain},
      {"credential_source",
       nlohmann::json{
           {"environment_id", "aws1"},
           {"region_url", kTestRegionUrl},
           {"url", kTestMetadataUrl},
           {"regional_cred_verification_url", kTestVerificationUrl},
           // {"imdsv2_session_token_url", kTestImdsv2Url},
       }},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->audience, kTestAudience);
  EXPECT_EQ(actual->subject_token_type, kTestTokenType);
  EXPECT_EQ(actual->token_url, "https://sts.my-domain.net/v1/token");
  EXPECT_EQ(actual->universe_domain, kUniverseDomain);
  EXPECT_THAT(actual->identity_federation_info,
              VariantWith<WorkloadIdentityFederationInfo>(
                  WorkloadIdentityIs("$PROJECT_NUMBER", "$POOL_ID")));

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto const subject =
      actual->token_source(client_factory.AsStdFunction(), Options{});
  ASSERT_STATUS_OK(subject);
  EXPECT_THAT(subject->token,
              HasSubstr("%22key%22%3A%22host%22%2C%22value%22%3A"
                        "%22sts.expected-region.amazonaws.com%22"));
}

TEST(ExternalAccount, ParseUrlSuccess) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source",
       nlohmann::json{
           {"url", "https://test-only-oidc.exampl.com/"},
       }},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->audience, "test-audience");
  EXPECT_EQ(actual->subject_token_type, "test-subject-token-type");
  EXPECT_EQ(actual->token_url, "test-token-url");
}

TEST(ExternalAccount, ParseFileSuccess) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->audience, "test-audience");
  EXPECT_EQ(actual->subject_token_type, "test-subject-token-type");
  EXPECT_EQ(actual->token_url, "test-token-url");
}

TEST(ExternalAccount, ParseWithImpersonationSuccess) {
  std::string const impersonation_url =
      "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/"
      "test-sa@test-project.iam.gserviceaccount.com:generateAccessToken";
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
      {"service_account_impersonation_url", impersonation_url},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->audience, "test-audience");
  EXPECT_EQ(actual->subject_token_type, "test-subject-token-type");
  EXPECT_EQ(actual->token_url, "test-token-url");
  ASSERT_TRUE(actual->impersonation_config.has_value());
  EXPECT_THAT(actual->impersonation_config->url, Eq(impersonation_url));
  EXPECT_THAT(actual->impersonation_config->email,
              Eq("test-sa@test-project.iam.gserviceaccount.com"));
  EXPECT_EQ(actual->impersonation_config->token_lifetime,
            std::chrono::seconds(3600));
}

TEST(ExternalAccount, ParseWithImpersonationLifetimeSuccess) {
  std::string const impersonation_url =
      "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/"
      "test-sa@test-project.iam.gserviceaccount.com:generateAccessToken";
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
      {"service_account_impersonation_url", impersonation_url},
      {"service_account_impersonation",
       nlohmann::json{{"token_lifetime_seconds", 2800}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->audience, "test-audience");
  EXPECT_EQ(actual->subject_token_type, "test-subject-token-type");
  EXPECT_EQ(actual->token_url, "test-token-url");
  ASSERT_TRUE(actual->impersonation_config.has_value());
  EXPECT_THAT(actual->impersonation_config->url, Eq(impersonation_url));
  EXPECT_THAT(actual->impersonation_config->email,
              Eq("test-sa@test-project.iam.gserviceaccount.com"));
  EXPECT_EQ(actual->impersonation_config->token_lifetime,
            std::chrono::seconds(2800));
}

TEST(ExternalAccount, ParseWithImpersonationDefaultLifetimeSuccess) {
  std::string const impersonation_url =
      "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/"
      "test-sa@test-project.iam.gserviceaccount.com:generateAccessToken";
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
      {"service_account_impersonation_url", impersonation_url},
      {"service_account_impersonation", nlohmann::json::object()},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->audience, "test-audience");
  EXPECT_EQ(actual->subject_token_type, "test-subject-token-type");
  EXPECT_EQ(actual->token_url, "test-token-url");
  ASSERT_TRUE(actual->impersonation_config.has_value());
  EXPECT_THAT(actual->impersonation_config->url, Eq(impersonation_url));
  EXPECT_THAT(actual->impersonation_config->email,
              Eq("test-sa@test-project.iam.gserviceaccount.com"));
  EXPECT_EQ(actual->impersonation_config->token_lifetime,
            std::chrono::seconds(3600));
}

TEST(ExternalAccount, ParseWorkforceIdentityFederationSuccess) {
  auto constexpr kWorkforceAudience =
      "//iam.googleapis.com/locations/global/workforcePools/$POOL_ID/providers/"
      "PROVIDER_ID";
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", kWorkforceAudience},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
      {"workforce_pool_user_project", "project-id-or-name"},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->audience, kWorkforceAudience);
  EXPECT_EQ(actual->subject_token_type, "test-subject-token-type");
  EXPECT_EQ(actual->token_url, "test-token-url");
  EXPECT_THAT(actual->workforce_pool_user_project,
              Optional(std::string("project-id-or-name")));
  EXPECT_THAT(actual->identity_federation_info,
              VariantWith<WorkforceIdentityFederationInfo>(
                  WorkforceIdentityIs("$POOL_ID")));
}

TEST(ExternalAccount, ParseNotJson) {
  auto const configuration = std::string{"not-json"};
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration}});
  auto const actual = ParseExternalAccountConfiguration(configuration, ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("not a JSON object")));
}

TEST(ExternalAccount, ParseNotJsonObject) {
  auto const configuration = std::string{R"""("json-but-not-json-object")"""};
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration}});
  auto const actual = ParseExternalAccountConfiguration(configuration, ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("not a JSON object")));
}

TEST(ExternalAccount, ParseMissingType) {
  auto const configuration = nlohmann::json{
      // {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("cannot find `type` field")));
}

TEST(ExternalAccount, ParseInvalidType) {
  auto const configuration = nlohmann::json{
      {"type", true},  // should be string
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("invalid type for `type` field")));
}

TEST(ExternalAccount, ParseMismatchedType) {
  auto const configuration = nlohmann::json{
      {"type", "mismatched-external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(
      actual,
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("mismatched type (mismatched-external_account)")));
}

TEST(ExternalAccount, ParseMissingAudience) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      // {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("cannot find `audience` field")));
}

TEST(ExternalAccount, ParseInvalidAudience) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", true},  // should be string
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("invalid type for `audience` field")));
}

TEST(ExternalAccount, ParseMissingSubjectTokenType) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      // {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("cannot find `subject_token_type` field")));
}

TEST(ExternalAccount, ParseInvalidSubjectTokenType) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", true},  // should be string
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(
      actual,
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("invalid type for `subject_token_type` field")));
}

TEST(ExternalAccount, ParseMissingTokenUrl) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      // {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("cannot find `token_url` field")));
}

TEST(ExternalAccount, ParseInvalidTokenUrl) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", true},  // should be string
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("invalid type for `token_url` field")));
}

TEST(ExternalAccount, ParseMissingUniverseDomain) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->universe_domain, "googleapis.com");
}

TEST(ExternalAccount, ParseInvalidUniverseDomain) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"universe_domain", ""},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(
      actual,
      StatusIs(
          StatusCode::kInvalidArgument,
          HasSubstr(
              "universe_domain field in credentials file cannot be empty")));
}

TEST(ExternalAccount, ParseIncorrectTypeUniverseDomain) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"universe_domain", true},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Invalid type for universe_domain field in "
                                 "credentials; expected string")));
}

TEST(ExternalAccount, ParseMissingCredentialSource) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      // {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("missing `credential_source` field")));
}

TEST(ExternalAccount, ParseInvalidCredentialSource) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", true},  // should be object
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(
      actual,
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("`credential_source` field is not a JSON object")));
}

TEST(ExternalAccount, ParseUnknownCredentialSourceType) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"environment_id", "aws1"}}},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("unknown subject token source")));
}

TEST(ExternalAccount, ParseInvalidServiceAccountImpersonationUrl) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
      {"service_account_impersonation_url", true},  // should be string
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(
      actual,
      StatusIs(
          StatusCode::kInvalidArgument,
          HasSubstr(
              "invalid type for `service_account_impersonation_url` field")));
}

TEST(ExternalAccount, ParseInvalidServiceAccountImpersonationUrlFormat) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
      {"service_account_impersonation_url",
       "impersonation-url-no-email"},  // should be string
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("must conform to AIP-4117")));
}

TEST(ExternalAccount, ParseInvalidServiceAccountLifetime) {
  auto const configuration = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "test-token-url"},
      {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
      {"service_account_impersonation_url",
       "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/"
       "test-sa@test-project.iam.gserviceaccount.com:generateAccessToken"},
      {"service_account_impersonation",
       nlohmann::json{
           {"token_lifetime_seconds", true},  // should be numeric
       }},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  EXPECT_THAT(
      actual,
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("invalid type for `token_lifetime_seconds` field")));
}

auto make_expected_options = []() {
  return AllOf(
      ResultOf(
          "has TestOnlyOption",
          [](Options const& o) { return o.has<TestOnlyOption>(); }, true),
      ResultOf(
          "TestOnlyOption is `test-option`",
          [](Options const& o) { return o.get<TestOnlyOption>(); },
          std::string{"test-option"}));
};

auto make_expected_token_exchange_request = [](std::string const& path) {
  return AllOf(
      Property(&RestRequest::path, path),
      Property(&RestRequest::headers,
               Contains(Pair("content-type",
                             Contains("application/x-www-form-urlencoded")))));
};

TEST(ExternalAccount, Working) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expires_in", expected_expires_in.count()},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "Bearer"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };

  auto constexpr kTestAudience =
      "//iam.googleapis.com/projects/$PROJECT_NUMBER/locations/global/"
      "workloadIdentityPools/$POOL_ID/providers/$PROVIDER_ID";

  auto const info = ExternalAccountInfo{
      kTestAudience,
      "test-subject-token-type",
      test_url,
      mock_source,
      std::nullopt,
      {},
      std::nullopt,
      WorkloadIdentityFederationInfo{"$PROJECT_NUMBER", "$POOL_ID"}};

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call(make_expected_options())).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = make_expected_token_exchange_request(test_url);
    auto expected_payload =
        MatcherCast<FormDataType const&>(UnorderedElementsAre(
            Pair("grant_type",
                 "urn:ietf:params:oauth:grant-type:token-exchange"),
            Pair("requested_token_type",
                 "urn:ietf:params:oauth:token-type:access_token"),
            Pair("scope", "https://www.googleapis.com/auth/cloud-platform"),
            Pair("audience", kTestAudience),
            Pair("subject_token_type", "test-subject-token-type"),
            Pair("subject_token", "test-subject-token")));
    EXPECT_CALL(*mock, Post(_, expected_request, expected_payload))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction(),
                                 Options{}.set<TestOnlyOption>("test-option"));
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  ASSERT_STATUS_OK(access_token);
  EXPECT_EQ(access_token->expiration, now + expected_expires_in);
  EXPECT_EQ(access_token->token, expected_access_token);
  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  EXPECT_THAT(credentials.AllowedLocationsRequest(),
              VariantWith<WorkloadIdentityAllowedLocationsRequest>(
                  WorkloadIdentityIs("$PROJECT_NUMBER", "$POOL_ID")));
#else
  EXPECT_THAT(credentials.AllowedLocationsRequest(),
              VariantWith<std::monostate>(std::monostate{}));
#endif
}

TEST(ExternalAccount, WorkingWorkforceIdentity) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expires_in", expected_expires_in.count()},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "Bearer"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience",
                          "test-subject-token-type",
                          test_url,
                          mock_source,
                          std::nullopt,
                          {},
                          "project-id-or-name",
                          WorkforceIdentityFederationInfo{"$POOL_ID"}};

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call(make_expected_options())).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = make_expected_token_exchange_request(test_url);
    auto expected_payload =
        MatcherCast<FormDataType const&>(UnorderedElementsAre(
            Pair("grant_type",
                 "urn:ietf:params:oauth:grant-type:token-exchange"),
            Pair("requested_token_type",
                 "urn:ietf:params:oauth:token-type:access_token"),
            Pair("scope", "https://www.googleapis.com/auth/cloud-platform"),
            Pair("audience", "test-audience"),
            Pair("subject_token_type", "test-subject-token-type"),
            Pair("subject_token", "test-subject-token"),
            Pair("options", R"({"userProject": "project-id-or-name"})")));
    EXPECT_CALL(*mock, Post(_, expected_request, expected_payload))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction(),
                                 Options{}.set<TestOnlyOption>("test-option"));
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  ASSERT_STATUS_OK(access_token);
  EXPECT_EQ(access_token->expiration, now + expected_expires_in);
  EXPECT_EQ(access_token->token, expected_access_token);
  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  EXPECT_THAT(credentials.AllowedLocationsRequest(),
              VariantWith<WorkforceIdentityAllowedLocationsRequest>(
                  WorkforceIdentityIs("$POOL_ID")));
#else
  EXPECT_THAT(credentials.AllowedLocationsRequest(),
              VariantWith<std::monostate>(std::monostate{}));
#endif
}

MATCHER_P(RequestServiceAccountEmailIs, email, "has service account email") {
  return email == arg.service_account_email;
}

TEST(ExternalAccount, WorkingWithImpersonation) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const sts_test_url = std::string{"https://sts.example.com/"};
  auto const sts_access_token = std::string{"test-sts-access-token"};
  auto const sts_expires_in = std::chrono::seconds(3456);
  auto const sts_payload = nlohmann::json{
      {"access_token", sts_access_token},
      {"expires_in", sts_expires_in.count()},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "Bearer"},
  };
  auto const impersonate_test_email = std::string{"test-account@foo"};
  auto const impersonate_test_url = absl::StrCat(
      "https://iamcredentials.example.com/", impersonate_test_email, ":verb");
  ;
  auto const impersonate_test_lifetime = std::chrono::seconds(2345);
  auto const impersonate_access_token = std::string{"test-access-token"};
  auto const impersonate_request_payload = nlohmann::json{
      {"delegates", nlohmann::json::array()},
      {"scope", nlohmann::json::array({GoogleOAuthScopeCloudPlatform()})},
      {"lifetime", std::to_string(impersonate_test_lifetime.count()) + "s"}};
  auto const impersonate_request_payload_dump =
      impersonate_request_payload.dump();
  auto const impersonate_expires_in = std::chrono::seconds(1234);
  auto const now = std::chrono::system_clock::now();
  auto const impersonate_expire_time = now + impersonate_expires_in;
  auto const impersonate_response_payload = nlohmann::json{
      {"accessToken", impersonate_access_token},
      {"expireTime",
       absl::FormatTime(absl::FromChrono(impersonate_expire_time))},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience",
                          "test-subject-token-type",
                          sts_test_url,
                          mock_source,
                          ExternalAccountImpersonationConfig{
                              impersonate_test_url, impersonate_test_email,
                              impersonate_test_lifetime},
                          "example.com",
                          std::nullopt,
                          std::monostate{}};

  auto sts_client = [&] {
    auto expected_sts_request = Property(&RestRequest::path, sts_test_url);
    auto expected_form_data =
        MatcherCast<FormDataType const&>(UnorderedElementsAre(
            Pair("grant_type",
                 "urn:ietf:params:oauth:grant-type:token-exchange"),
            Pair("requested_token_type",
                 "urn:ietf:params:oauth:token-type:access_token"),
            Pair("scope", "https://www.googleapis.com/auth/cloud-platform"),
            Pair("audience", "test-audience"),
            Pair("subject_token_type", "test-subject-token-type"),
            Pair("subject_token", "test-subject-token")));
    auto sts_response = MakeMockResponseSuccess(sts_payload.dump());
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, expected_sts_request, expected_form_data))
        .WillOnce(Return(ByMove(std::move(sts_response))));
    return mock;
  }();

  auto impersonate_client = [&] {
    auto expected_impersonate_request = AllOf(
        Property(&RestRequest::path, impersonate_test_url),
        Property(&RestRequest::headers,
                 Contains(Pair("authorization",
                               Contains("Bearer " + sts_access_token)))),
        Property(&RestRequest::headers,
                 Contains(Pair("content-type", Contains("application/json")))));
    auto expected_impersonate_payload =
        MatcherCast<std::vector<absl::Span<char const>> const&>(ElementsAre(
            absl::Span<char const>(impersonate_request_payload_dump)));
    auto impersonate_response =
        MakeMockResponseSuccess(impersonate_response_payload.dump());
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, expected_impersonate_request,
                            expected_impersonate_payload))
        .WillOnce(Return(ByMove(std::move(impersonate_response))));
    return mock;
  }();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call(make_expected_options()))
      .WillOnce(Return(ByMove(std::move(sts_client))))
      .WillOnce(Return(ByMove(std::move(impersonate_client))));

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction(),
                                 Options{}.set<TestOnlyOption>("test-option"));
  auto access_token = credentials.GetToken(now);
  ASSERT_STATUS_OK(access_token);
  EXPECT_EQ(access_token->expiration, impersonate_expire_time);
  EXPECT_EQ(access_token->token, impersonate_access_token);
  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  EXPECT_THAT(credentials.AllowedLocationsRequest(),
              VariantWith<ServiceAccountAllowedLocationsRequest>(
                  RequestServiceAccountEmailIs(impersonate_test_email)));
#else
  EXPECT_THAT(credentials.AllowedLocationsRequest(),
              VariantWith<std::monostate>(std::monostate{}));
#endif
}

TEST(ExternalAccount, HandleHttpError) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expected_expires_in", expected_expires_in.count()},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "Bearer"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = make_expected_token_exchange_request(test_url);
    auto expected_form_data =
        MatcherCast<FormDataType const&>(UnorderedElementsAre(
            Pair("grant_type",
                 "urn:ietf:params:oauth:grant-type:token-exchange"),
            Pair("requested_token_type",
                 "urn:ietf:params:oauth:token-type:access_token"),
            Pair("scope", "https://www.googleapis.com/auth/cloud-platform"),
            Pair("audience", "test-audience"),
            Pair("subject_token_type", "test-subject-token-type"),
            Pair("subject_token", "test-subject-token")));

    EXPECT_CALL(*mock, Post(_, expected_request, expected_form_data))
        .WillOnce(Return(ByMove(MakeMockResponseError())));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token, StatusIs(StatusCode::kNotFound));
}

TEST(ExternalAccount, HandleHttpPartialError) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const response = std::string{R"""({"access_token": "1234--uh-oh)"""};
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = make_expected_token_exchange_request(test_url);
    auto expected_form_data =
        MatcherCast<FormDataType const&>(UnorderedElementsAre(
            Pair("grant_type",
                 "urn:ietf:params:oauth:grant-type:token-exchange"),
            Pair("requested_token_type",
                 "urn:ietf:params:oauth:token-type:access_token"),
            Pair("scope", "https://www.googleapis.com/auth/cloud-platform"),
            Pair("audience", "test-audience"),
            Pair("subject_token_type", "test-subject-token-type"),
            Pair("subject_token", "test-subject-token")));

    EXPECT_CALL(*mock, Post(_, expected_request, expected_form_data))
        .WillOnce(Return(ByMove(MakeMockResponsePartialError(response))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kUnavailable, HasSubstr("read error")));
}

TEST(ExternalAccount, HandleNotJson) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const payload = std::string{R"""("abc--unterminated)"""};
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = make_expected_token_exchange_request(test_url);
    auto expected_payload =
        MatcherCast<FormDataType const&>(UnorderedElementsAre(
            Pair("grant_type",
                 "urn:ietf:params:oauth:grant-type:token-exchange"),
            Pair("requested_token_type",
                 "urn:ietf:params:oauth:token-type:access_token"),
            Pair("scope", "https://www.googleapis.com/auth/cloud-platform"),
            Pair("audience", "test-audience"),
            Pair("subject_token_type", "test-subject-token-type"),
            Pair("subject_token", "test-subject-token")));
    EXPECT_CALL(*mock, Post(_, expected_request, expected_payload))
        .WillOnce(Return(ByMove(MakeMockResponseSuccess(payload))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("cannot be parsed as JSON object")));
}

TEST(ExternalAccount, HandleNotJsonObject) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const payload = std::string{R"""("json-string-is-not-object")"""};
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = make_expected_token_exchange_request(test_url);
    auto expected_payload =
        MatcherCast<FormDataType const&>(UnorderedElementsAre(
            Pair("grant_type",
                 "urn:ietf:params:oauth:grant-type:token-exchange"),
            Pair("requested_token_type",
                 "urn:ietf:params:oauth:token-type:access_token"),
            Pair("scope", "https://www.googleapis.com/auth/cloud-platform"),
            Pair("audience", "test-audience"),
            Pair("subject_token_type", "test-subject-token-type"),
            Pair("subject_token", "test-subject-token")));
    EXPECT_CALL(*mock, Post(_, expected_request, expected_payload))
        .WillOnce(Return(ByMove(MakeMockResponseSuccess(payload))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("cannot be parsed as JSON object")));
}

TEST(ExternalAccount, MissingToken) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      // {"access_token", expected_access_token},
      {"expires_in", expected_expires_in.count()},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "Bearer"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token, StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(access_token.status().error_info().domain(), "gcloud-cpp");
}

TEST(ExternalAccount, MissingIssuedTokenType) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expires_in", expected_expires_in.count()},
      // {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "Bearer"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token, StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(access_token.status().error_info().domain(), "gcloud-cpp");
}

TEST(ExternalAccount, MissingTokenType) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expires_in", expected_expires_in.count()},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      // {"token_type", "Bearer"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token, StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(access_token.status().error_info().domain(), "gcloud-cpp");
}

TEST(ExternalAccount, InvalidIssuedTokenType) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expires_in", expected_expires_in.count()},
      {"issued_token_type", "--invalid--"},
      {"token_type", "Bearer"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("expected a Bearer access token")));
  EXPECT_THAT(access_token.status().error_info().domain(), "gcloud-cpp");
}

TEST(ExternalAccount, InvalidTokenType) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expires_in", expected_expires_in.count()},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "--invalid--"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("expected a Bearer access token")));
  EXPECT_THAT(access_token.status().error_info().domain(), "gcloud-cpp");
}

TEST(ExternalAccount, MissingExpiresIn) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"invalid-expires_in", expected_expires_in.count()},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "Bearer"},
      // {"expires_in", 3500},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("cannot find `expires_in` field")));
  EXPECT_THAT(access_token.status().error_info().domain(), "gcloud-cpp");
}

TEST(ExternalAccount, InvalidExpiresIn) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expires_in", "--invalid--"},
      {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
      {"token_type", "Bearer"},
  };
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };
  auto const info =
      ExternalAccountInfo{"test-audience", "test-subject-token-type",
                          test_url,        mock_source,
                          std::nullopt,    {},
                          std::nullopt,    std::monostate{}};
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("invalid type for `expires_in` field")));
  EXPECT_THAT(access_token.status().error_info().domain(), "gcloud-cpp");
}

TEST(ExternalAccountAuthorizedUser, ParseSuccess) {
  auto constexpr kUniverseDomain = "my-domain.net";
  auto const configuration = nlohmann::json{
      {"type", "external_account_authorized_user"},
      {"audience",
       "//iam.googleapis.com/locations/global/workforcePools/pool-id/providers/"
       "provider-id"},
      {"client_id", "test-client-id"},
      {"client_secret", "test-client-secret"},
      {"refresh_token", "test-refresh-token"},
      {"token_url", "https://sts.example.com/v1/oauthtoken"},
      {"token_info_url", "https://sts.example.com/v1/introspect"},
      {"universe_domain", kUniverseDomain},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  ASSERT_TRUE(actual->authorized_user_info.has_value());
  EXPECT_EQ(actual->authorized_user_info->client_id, "test-client-id");
  EXPECT_EQ(actual->authorized_user_info->client_secret, "test-client-secret");
  EXPECT_EQ(actual->authorized_user_info->refresh_token, "test-refresh-token");
  EXPECT_EQ(actual->token_url, "https://sts.example.com/v1/oauthtoken");
  EXPECT_EQ(actual->universe_domain, kUniverseDomain);
  EXPECT_THAT(actual->identity_federation_info,
              VariantWith<WorkforceIdentityFederationInfo>(
                  WorkforceIdentityIs("pool-id")));
}

TEST(ExternalAccountAuthorizedUser, ParseMissingUniverseDomain) {
  auto const configuration = nlohmann::json{
      {"type", "external_account_authorized_user"},
      {"client_id", "test-client-id"},
      {"client_secret", "test-client-secret"},
      {"refresh_token", "test-refresh-token"},
      {"token_url", "https://sts.example.com/v1/oauthtoken"},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", configuration.dump()}});
  auto const actual =
      ParseExternalAccountConfiguration(configuration.dump(), ec);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->universe_domain, "googleapis.com");
}

TEST(ExternalAccountAuthorizedUser, ParseErrors) {
  auto const valid = nlohmann::json{
      {"type", "external_account_authorized_user"},
      {"client_id", "test-client-id"},
      {"client_secret", "test-client-secret"},
      {"refresh_token", "test-refresh-token"},
      {"token_url", "https://sts.example.com/v1/oauthtoken"},
  };
  auto ec = internal::ErrorContext(
      {{"program", "test"}, {"full-configuration", valid.dump()}});

  for (auto const* field :
       {"type", "client_id", "client_secret", "refresh_token", "token_url"}) {
    auto missing = valid;
    missing.erase(field);
    EXPECT_THAT(
        ParseExternalAccountConfiguration(missing.dump(), ec),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr(absl::StrCat("cannot find `", field, "` field"))));

    auto invalid_type = valid;
    invalid_type[field] = true;
    EXPECT_THAT(ParseExternalAccountConfiguration(invalid_type.dump(), ec),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr(absl::StrCat("invalid type for `", field,
                                                "` field"))));
  }

  {
    auto invalid_audience = valid;
    invalid_audience["audience"] = true;
    EXPECT_THAT(ParseExternalAccountConfiguration(invalid_audience.dump(), ec),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("invalid type for `audience` field")));
  }

  {
    auto empty_ud = valid;
    empty_ud["universe_domain"] = "";
    EXPECT_THAT(
        ParseExternalAccountConfiguration(empty_ud.dump(), ec),
        StatusIs(
            StatusCode::kInvalidArgument,
            HasSubstr(
                "universe_domain field in credentials file cannot be empty")));
  }
}

TEST(ExternalAccountAuthorizedUser, Working) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/v1/oauthtoken"};
  auto const expected_access_token = std::string{"test-access-token"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response = nlohmann::json{
      {"access_token", expected_access_token},
      {"expires_in", expected_expires_in.count()},
      {"token_type", "Bearer"},
  };
  auto const info = ExternalAccountInfo{
      {},
      {},
      test_url,
      {},
      std::nullopt,
      "my-domain.net",
      std::nullopt,
      std::monostate{},
      ExternalAccountAuthorizedUserInfo{"test-client-id", "test-client-secret",
                                        "test-refresh-token"}};

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call(make_expected_options())).WillOnce([&]() {
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = AllOf(
        make_expected_token_exchange_request(test_url),
        Property(
            &RestRequest::headers,
            Contains(Pair(
                "authorization",
                Contains("Basic "
                         "dGVzdC1jbGllbnQtaWQ6dGVzdC1jbGllbnQtc2VjcmV0")))));
    auto expected_payload = MatcherCast<FormDataType const&>(
        UnorderedElementsAre(Pair("grant_type", "refresh_token"),
                             Pair("refresh_token", "test-refresh-token")));
    EXPECT_CALL(*mock, Post(_, expected_request, expected_payload))
        .WillOnce(
            Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
    return mock;
  });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction(),
                                 Options{}.set<TestOnlyOption>("test-option"));
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  ASSERT_STATUS_OK(access_token);
  EXPECT_EQ(access_token->expiration, now + expected_expires_in);
  EXPECT_EQ(access_token->token, expected_access_token);
  StatusOr<std::string> ud = credentials.universe_domain(Options{});
  ASSERT_STATUS_OK(ud);
  EXPECT_EQ(*ud, "my-domain.net");
  EXPECT_THAT(credentials.universe_domain(),
              testing_util::IsOkAndHolds("my-domain.net"));
}

TEST(ExternalAccountAuthorizedUser, WorkingWithRefreshTokenRotation) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/v1/oauthtoken"};
  auto const expected_expires_in = std::chrono::seconds(3456);
  auto const json_response_1 = nlohmann::json{
      {"access_token", "test-access-token-1"},
      {"expires_in", expected_expires_in.count()},
      {"refresh_token", "rotated-refresh-token"},
      {"token_type", "Bearer"},
  };
  auto const json_response_2 = nlohmann::json{
      {"access_token", "test-access-token-2"},
      {"expires_in", expected_expires_in.count()},
      {"token_type", "Bearer"},
  };
  auto const info = ExternalAccountInfo{
      {},
      {},
      test_url,
      {},
      std::nullopt,
      "googleapis.com",
      std::nullopt,
      std::monostate{},
      ExternalAccountAuthorizedUserInfo{"test-client-id", "test-client-secret",
                                        "initial-refresh-token"}};

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce([&]() {
        auto mock = std::make_unique<MockRestClient>();
        auto expected_payload =
            MatcherCast<FormDataType const&>(UnorderedElementsAre(
                Pair("grant_type", "refresh_token"),
                Pair("refresh_token", "initial-refresh-token")));
        EXPECT_CALL(*mock, Post(_, _, expected_payload))
            .WillOnce(Return(
                ByMove(MakeMockResponseSuccess(json_response_1.dump()))));
        return mock;
      })
      .WillOnce([&]() {
        auto mock = std::make_unique<MockRestClient>();
        auto expected_payload =
            MatcherCast<FormDataType const&>(UnorderedElementsAre(
                Pair("grant_type", "refresh_token"),
                Pair("refresh_token", "rotated-refresh-token")));
        EXPECT_CALL(*mock, Post(_, _, expected_payload))
            .WillOnce(Return(
                ByMove(MakeMockResponseSuccess(json_response_2.dump()))));
        return mock;
      });

  auto credentials =
      ExternalAccountCredentials(info, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto token1 = credentials.GetToken(now);
  ASSERT_STATUS_OK(token1);
  EXPECT_EQ(token1->token, "test-access-token-1");

  auto token2 = credentials.GetToken(now);
  ASSERT_STATUS_OK(token2);
  EXPECT_EQ(token2->token, "test-access-token-2");
}

TEST(ExternalAccountAuthorizedUser, HandleErrors) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const test_url = std::string{"https://sts.example.com/v1/oauthtoken"};
  auto const info = ExternalAccountInfo{
      {},
      {},
      test_url,
      {},
      std::nullopt,
      "googleapis.com",
      std::nullopt,
      std::monostate{},
      ExternalAccountAuthorizedUserInfo{"test-client-id", "test-client-secret",
                                        "test-refresh-token"}};
  auto const now = std::chrono::system_clock::now();

  {
    MockClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).WillOnce([&]() {
      auto mock = std::make_unique<MockRestClient>();
      EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
          .WillOnce(Return(ByMove(MakeMockResponseError())));
      return mock;
    });
    auto credentials =
        ExternalAccountCredentials(info, client_factory.AsStdFunction());
    EXPECT_THAT(credentials.GetToken(now), StatusIs(StatusCode::kNotFound));
  }

  {
    MockClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).WillOnce([&]() {
      auto mock = std::make_unique<MockRestClient>();
      EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
          .WillOnce([]() -> StatusOr<std::unique_ptr<RestResponse>> {
            auto response = std::make_unique<MockRestResponse>();
            EXPECT_CALL(*response, StatusCode)
                .WillRepeatedly(Return(HttpStatusCode::kOk));
            EXPECT_CALL(std::move(*response), ExtractPayload).WillOnce([] {
              auto payload = std::make_unique<MockHttpPayload>();
              EXPECT_CALL(*payload, Read)
                  .WillOnce(
                      Return(Status(StatusCode::kUnavailable, "read error")));
              return payload;
            });
            return std::unique_ptr<RestResponse>(std::move(response));
          });
      return mock;
    });
    auto credentials =
        ExternalAccountCredentials(info, client_factory.AsStdFunction());
    EXPECT_THAT(credentials.GetToken(now),
                StatusIs(StatusCode::kUnavailable, HasSubstr("read error")));
  }

  for (
      auto const& bad_payload : std::vector<std::string>{
          "not-json",
          R"({"expires_in": 3600})",
          R"({"access_token": "tok"})",
          R"({"access_token": "tok", "expires_in": "invalid"})",
          R"({"access_token": "tok", "expires_in": 3600, "refresh_token": 123})",
      }) {
    MockClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).WillOnce([&]() {
      auto mock = std::make_unique<MockRestClient>();
      EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
          .WillOnce(Return(ByMove(MakeMockResponseSuccess(bad_payload))));
      return mock;
    });
    auto credentials =
        ExternalAccountCredentials(info, client_factory.AsStdFunction());
    EXPECT_THAT(credentials.GetToken(now),
                StatusIs(StatusCode::kInvalidArgument));
  }
}

TEST(ExternalAccount, UniverseDomainValidatesConfiguredOptionsAndEnv) {
  auto const json = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "https://sts.test-ud-b.net/v1/token"},
      {"universe_domain", "test-ud-b.net"},
      {"credential_source",
       nlohmann::json{{"url", "https://subject.example.com/"}}},
  };
  StatusOr<ExternalAccountInfo> info =
      ParseExternalAccountConfiguration(json.dump(), internal::ErrorContext{});
  ASSERT_THAT(info, IsOk());

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // Case-insensitive match succeeds.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    ExternalAccountCredentials credentials(
        *info, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("TEST-UD-B.NET"));
    EXPECT_THAT(credentials.universe_domain(), IsOkAndHolds("test-ud-b.net"));
    EXPECT_THAT(
        credentials.universe_domain(
            Options{}.set<internal::UniverseDomainOption>("test-ud-b.net")),
        IsOkAndHolds("test-ud-b.net"));
  }

  // Mismatched credential option fails closed on both universe_domain() and
  // GetToken() without making any HTTP request.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    ExternalAccountCredentials credentials(
        *info, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("test-ud-a.net"));
    EXPECT_THAT(credentials.universe_domain(),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-b.net"),
                               HasSubstr("test-ud-a.net"))));
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-b.net"),
                               HasSubstr("test-ud-a.net"))));
  }

  // Mismatched call-time option and empty option fail closed.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    ExternalAccountCredentials credentials(
        *info, client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(
        credentials.universe_domain(
            Options{}.set<internal::UniverseDomainOption>("test-ud-a.net")),
        StatusIs(
            StatusCode::kInvalidArgument,
            AllOf(HasSubstr("Universe domain mismatch"),
                  HasSubstr("test-ud-b.net"), HasSubstr("test-ud-a.net"))));
    EXPECT_THAT(credentials.universe_domain(
                    Options{}.set<internal::UniverseDomainOption>("")),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }

  // GOOGLE_CLOUD_UNIVERSE_DOMAIN mismatch fails closed on both
  // universe_domain() and GetToken().
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                "test-ud-a.net");
    ExternalAccountCredentials credentials(
        *info, client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(credentials.universe_domain(),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-b.net"),
                               HasSubstr("test-ud-a.net"))));
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-b.net"),
                               HasSubstr("test-ud-a.net"))));
  }

  // Empty info.universe_domain fails closed on universe_domain().
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    ExternalAccountInfo empty_ud_info = *info;
    empty_ud_info.universe_domain.clear();
    ExternalAccountCredentials credentials(
        std::move(empty_ud_info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(
        credentials.universe_domain(),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
}

TEST(ExternalAccount, ParseAndGetTokenValidateImpersonationUrl) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::string const path =
      "/v1/projects/-/serviceAccounts/"
      "sa@test-project.iam.gserviceaccount.com:generateAccessToken";
  std::string const missing_sa_path =
      "/v1/projects/-/serviceAccounts/:generateAccessToken";

  auto make_config = [](std::optional<std::string> const& ud,
                        std::string const& imp_url) {
    nlohmann::json j = {
        {"type", "external_account"},
        {"audience", "test-audience"},
        {"subject_token_type", "test-subject-token-type"},
        {"token_url", ud.has_value() ? "https://sts." + *ud + "/v1/token"
                                     : "https://sts.googleapis.com/v1/token"},
        {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
        {"service_account_impersonation_url", imp_url},
    };
    if (ud.has_value()) j["universe_domain"] = *ud;
    return j.dump();
  };

  std::vector<std::string> const malformed_urls = {
      "",
      "http://iamcredentials.googleapis.com" + path,
      "https://iamcredentials.googleapis.com:8443" + path,
      "https://iamcredentials.mtls.googleapis.com" + path,
      "https://iamcredentials.rep.googleapis.com" + path,
      "https://iamcredentials.us-central1.rep.googleapis.com" + path,
      "https://evil.example.com" + path,
      "https://test-only.example.com/",
      " https://iamcredentials.googleapis.com" + path,
      "https://iamcredentials.googleapis.com\t" + path,
      "https://iamcredentials.googleapis.com@evil.com" + path,
      "https://iamcredentials.google%61pis.com" + path,
      "https://iamcredentials.googleapis.com\\evil.com" + path,
      "https://iamcredentials.googleapis.com" + path + "?foo=bar",
      "https://iamcredentials.googleapis.com" + path + "#frag",
      "https://iamcredentials.googleapis.com" + missing_sa_path,
  };

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };

  for (std::string const& bad_url : malformed_urls) {
    SCOPED_TRACE(bad_url);
    EXPECT_THAT(
        ParseExternalAccountConfiguration(make_config(std::nullopt, bad_url),
                                          internal::ErrorContext{}),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("must conform to AIP-4117")));

    ExternalAccountInfo info{
        "test-audience",
        "test-subject-token-type",
        "https://sts.googleapis.com/v1/token",
        mock_source,
        ExternalAccountImpersonationConfig{bad_url, "sa@proj",
                                           std::chrono::seconds(3600)},
        "googleapis.com",
        std::nullopt,
        std::monostate{}};
    ExternalAccountCredentials credentials(
        std::move(info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("must conform to AIP-4117")));
  }

  // Universe domain mismatches fail closed at both parse and GetToken() time.
  struct MismatchCase {
    std::optional<std::string> ud;
    std::string ud_str;
    std::string imp_url;
  };
  std::vector<MismatchCase> const mismatch_cases = {
      {"my-domain.net", "my-domain.net",
       "https://iamcredentials.googleapis.com" + path},
      {std::nullopt, "googleapis.com",
       "https://iamcredentials.my-domain.net" + path},
      {"ud-a.net", "ud-a.net", "https://iamcredentials.ud-b.net" + path},
  };
  for (MismatchCase const& tc : mismatch_cases) {
    SCOPED_TRACE(tc.imp_url);
    EXPECT_THAT(ParseExternalAccountConfiguration(
                    make_config(tc.ud, tc.imp_url), internal::ErrorContext{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));

    ExternalAccountInfo info{
        "test-audience",
        "test-subject-token-type",
        "https://sts." + tc.ud_str + "/v1/token",
        mock_source,
        ExternalAccountImpersonationConfig{tc.imp_url, "sa@proj",
                                           std::chrono::seconds(3600)},
        tc.ud_str,
        std::nullopt,
        std::monostate{}};
    ExternalAccountCredentials credentials(
        std::move(info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }

  // Matching GDU and non-default universe URLs (case-insensitive) succeed.
  for (std::pair<std::string, std::string> const& valid_case :
       std::vector<std::pair<std::string, std::string>>{
           {"googleapis.com",
            "HTTPS://IAMCREDENTIALS.GOOGLEAPIS.COM:443" + path},
           {"my-domain.net", "https://iamcredentials.MY-DOMAIN.NET." + path},
       }) {
    SCOPED_TRACE(valid_case.second);
    StatusOr<ExternalAccountInfo> parsed = ParseExternalAccountConfiguration(
        make_config(valid_case.first, valid_case.second),
        internal::ErrorContext{});
    ASSERT_THAT(parsed, IsOk());
    ASSERT_TRUE(parsed->impersonation_config.has_value());
    EXPECT_THAT(parsed->impersonation_config->email,
                Eq("sa@test-project.iam.gserviceaccount.com"));
  }

  // Empty info_.universe_domain with impersonation_config fails closed even
  // when no configured universe domain is set.
  {
    ExternalAccountInfo info{"test-audience",
                             "test-subject-token-type",
                             "https://sts.googleapis.com/v1/token",
                             mock_source,
                             ExternalAccountImpersonationConfig{
                                 "https://iamcredentials.googleapis.com" + path,
                                 "sa@proj", std::chrono::seconds(3600)},
                             {},
                             std::nullopt,
                             std::monostate{}};
    ExternalAccountCredentials credentials(
        std::move(info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(
        credentials.GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
}

TEST(ExternalAccount, ParseAndGetTokenValidateNonGduTokenUrl) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto make_ea_config = [](std::string const& ud,
                           std::string const& token_url) {
    return nlohmann::json{
        {"type", "external_account"},
        {"audience", "test-audience"},
        {"subject_token_type", "test-subject-token-type"},
        {"token_url", token_url},
        {"universe_domain", ud},
        {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
    }
        .dump();
  };
  auto make_eaau_config = [](std::string const& ud,
                             std::string const& token_url) {
    return nlohmann::json{
        {"type", "external_account_authorized_user"},
        {"client_id", "test-client-id"},
        {"client_secret", "test-client-secret"},
        {"refresh_token", "test-refresh-token"},
        {"token_url", token_url},
        {"universe_domain", ud},
    }
        .dump();
  };

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto mock_source = [](HttpClientFactory const&, Options const&) {
    return make_status_or(internal::SubjectToken{"test-subject-token"});
  };

  // GDU token_url values rejected for non-GDU universe_domain.
  for (std::string const& bad_url : std::vector<std::string>{
           "https://sts.googleapis.com/v1/token",
           "HTTPS://STS.GOOGLEAPIS.COM/v1/token",
           "https://sts.googleapis.com:443/v1/token",
           "https://sts.googleapis.com./v1/token",
           "https://sts.googleapis.com.:443/v1/token",
           "https://googleapis.com/v1/token",
           "https://accounts.google.com/o/oauth2/token",
           "https://sub.accounts.google.com/o/oauth2/token",
           "http://sts.googleapis.com/v1/token",
       }) {
    SCOPED_TRACE(bad_url);
    EXPECT_THAT(
        ParseExternalAccountConfiguration(
            make_ea_config("my-domain.net", bad_url), internal::ErrorContext{}),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("token_url"), HasSubstr("my-domain.net"))));
    EXPECT_THAT(
        ParseExternalAccountConfiguration(
            make_eaau_config("my-domain.net", bad_url),
            internal::ErrorContext{}),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("token_url"), HasSubstr("my-domain.net"))));

    ExternalAccountInfo ea_info{"test-audience", "test-subject-token-type",
                                bad_url,         mock_source,
                                std::nullopt,    "my-domain.net",
                                std::nullopt,    std::monostate{}};
    ExternalAccountCredentials ea_creds(
        std::move(ea_info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(
        ea_creds.GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("token_url"), HasSubstr("my-domain.net"))));

    ExternalAccountInfo eaau_info{
        {},
        {},
        bad_url,
        {},
        std::nullopt,
        "my-domain.net",
        std::nullopt,
        std::monostate{},
        ExternalAccountAuthorizedUserInfo{"id", "secret", "refresh"}};
    ExternalAccountCredentials eaau_creds(
        std::move(eaau_info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(
        eaau_creds.GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("token_url"), HasSubstr("my-domain.net"))));
  }

  // Malformed token_url values rejected for non-GDU universe_domain.
  for (std::string const& malformed_url : std::vector<std::string>{
           "",
           "sts.my-domain.net/v1/token",
           " https://sts.my-domain.net/v1/token",
           "https://sts.my-domain.net\t/v1/token",
           "https://sts.my-domain.net@sts.googleapis.com/v1/token",
           "https://sts.google%61pis.com/v1/token",
           "https://\\sts.googleapis.com/v1/token",
       }) {
    SCOPED_TRACE(malformed_url);
    EXPECT_THAT(ParseExternalAccountConfiguration(
                    make_ea_config("my-domain.net", malformed_url),
                    internal::ErrorContext{}),
                StatusIs(StatusCode::kInvalidArgument, HasSubstr("token_url")));
    EXPECT_THAT(ParseExternalAccountConfiguration(
                    make_eaau_config("my-domain.net", malformed_url),
                    internal::ErrorContext{}),
                StatusIs(StatusCode::kInvalidArgument, HasSubstr("token_url")));

    ExternalAccountInfo ea_info{"test-audience", "test-subject-token-type",
                                malformed_url,   mock_source,
                                std::nullopt,    "my-domain.net",
                                std::nullopt,    std::monostate{}};
    ExternalAccountCredentials ea_creds(
        std::move(ea_info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(ea_creds.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument, HasSubstr("token_url")));
  }

  // Empty token_url fails closed even when info_.universe_domain is empty and
  // no configured universe domain is set.
  {
    ExternalAccountInfo ea_info{"test-audience",
                                "test-subject-token-type",
                                "",
                                mock_source,
                                std::nullopt,
                                {},
                                std::nullopt,
                                std::monostate{}};
    ExternalAccountCredentials ea_creds(
        std::move(ea_info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(ea_creds.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("token_url"), HasSubstr("empty"))));

    ExternalAccountInfo eaau_info{
        {},
        {},
        "",
        {},
        std::nullopt,
        {},
        std::nullopt,
        std::monostate{},
        ExternalAccountAuthorizedUserInfo{"id", "secret", "refresh"}};
    ExternalAccountCredentials eaau_creds(
        std::move(eaau_info), client_factory.AsStdFunction(), Options{});
    EXPECT_THAT(eaau_creds.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("token_url"), HasSubstr("empty"))));
  }

  // GDU token_url allowed in GDU, and custom-universe token_url allowed in
  // non-default universe.
  EXPECT_THAT(ParseExternalAccountConfiguration(
                  make_ea_config("googleapis.com",
                                 "https://sts.googleapis.com/v1/token"),
                  internal::ErrorContext{}),
              IsOk());
  EXPECT_THAT(ParseExternalAccountConfiguration(
                  make_eaau_config("googleapis.com",
                                   "https://sts.googleapis.com/v1/oauthtoken"),
                  internal::ErrorContext{}),
              IsOk());
  EXPECT_THAT(
      ParseExternalAccountConfiguration(
          make_ea_config("my-domain.net", "https://sts.my-domain.net/v1/token"),
          internal::ErrorContext{}),
      IsOk());
  EXPECT_THAT(ParseExternalAccountConfiguration(
                  make_eaau_config("my-domain.net",
                                   "https://sts.my-domain.net/v1/oauthtoken"),
                  internal::ErrorContext{}),
              IsOk());
}

TEST(ExternalAccount, ConstructorCapturesEnvVarAndStripsUnifiedCredentials) {
  auto const json = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "https://sts.ud-a.net/v1/token"},
      {"universe_domain", "ud-a.net"},
      {"credential_source",
       nlohmann::json{{"url", "https://subject.example.com/"}}},
  };
  StatusOr<ExternalAccountInfo> parsed =
      ParseExternalAccountConfiguration(json.dump(), internal::ErrorContext{});
  ASSERT_THAT(parsed, IsOk());

  // Env var captured at construction still rejects mismatch after unset.
  {
    MockClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).Times(0);
    std::unique_ptr<ExternalAccountCredentials> credentials;
    {
      ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "ud-b.net");
      credentials = std::make_unique<ExternalAccountCredentials>(
          *parsed, client_factory.AsStdFunction(), Options{});
    }
    ScopedEnvironment const unset_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                      std::nullopt);
    EXPECT_THAT(credentials->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("ud-a.net"), HasSubstr("ud-b.net"))));
  }

  // UnifiedCredentialsOption is stripped from options passed to client_factory.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    auto mock_source = [](HttpClientFactory const&, Options const& opts) {
      EXPECT_FALSE(opts.has<UnifiedCredentialsOption>());
      return make_status_or(internal::SubjectToken{"test-subject-token"});
    };
    ExternalAccountInfo info = *parsed;
    info.token_source = mock_source;

    auto const json_response = nlohmann::json{
        {"access_token", "test-access-token"},
        {"expires_in", 3600},
        {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
        {"token_type", "Bearer"},
    };
    MockClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).WillOnce([&](Options const& opts) {
      EXPECT_FALSE(opts.has<UnifiedCredentialsOption>());
      EXPECT_THAT(opts.get<TestOnlyOption>(), Eq("preserved"));
      auto mock = std::make_unique<MockRestClient>();
      EXPECT_CALL(*mock, Post(_, _, An<FormDataType const&>()))
          .WillOnce(
              Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
      return mock;
    });

    ExternalAccountCredentials credentials(
        std::move(info), client_factory.AsStdFunction(),
        Options{}
            .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
            .set<TestOnlyOption>("preserved"));
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()), IsOk());
  }
}

TEST(ExternalAccount,
     ParseNonDefaultUniverseWorkforceIdentityFederationAudience) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  for (std::string const& audience : std::vector<std::string>{
           absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                        "pool-1/providers/prov-1"),
           absl::StrCat("//IAM.MY-DOMAIN.NET/locations/global/workforcePools/",
                        "pool-1/providers/prov-1"),
           absl::StrCat(
               "https://iam.my-domain.net/locations/global/workforcePools/",
               "pool-1/providers/prov-1"),
           absl::StrCat(
               "HTTPS://IAM.MY-DOMAIN.NET/locations/global/workforcePools/",
               "pool-1/providers/prov-1"),
           absl::StrCat("iam.my-domain.net/locations/global/workforcePools/",
                        "pool-1/providers/prov-1"),
       }) {
    SCOPED_TRACE(audience);
    nlohmann::json const configuration = {
        {"type", "external_account"},
        {"audience", audience},
        {"subject_token_type", "test-subject-token-type"},
        {"token_url", "https://sts.my-domain.net/v1/token"},
        {"universe_domain", "my-domain.net"},
        {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
        {"workforce_pool_user_project", "my-user-project"},
    };
    StatusOr<ExternalAccountInfo> parsed = ParseExternalAccountConfiguration(
        configuration.dump(), internal::ErrorContext{});
    ASSERT_THAT(parsed, IsOk());
    EXPECT_TRUE(parsed->IsWorkforceIdentityFederation());
    EXPECT_FALSE(parsed->IsWorkloadIdentityFederation());
    EXPECT_THAT(parsed->identity_federation_info,
                VariantWith<WorkforceIdentityFederationInfo>(
                    WorkforceIdentityIs("pool-1")));

    // Verify STS token exchange includes workforce_pool_user_project options.
    ExternalAccountInfo info = *std::move(parsed);
    info.token_source = [](HttpClientFactory const&, Options const&) {
      return make_status_or(internal::SubjectToken{"test-subject-token"});
    };
    nlohmann::json const json_response = {
        {"access_token", "custom-ud-access-token"},
        {"expires_in", 3600},
        {"issued_token_type", "urn:ietf:params:oauth:token-type:access_token"},
        {"token_type", "Bearer"},
    };
    MockClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).WillOnce([&] {
      auto mock = std::make_unique<MockRestClient>();
      auto expected_payload =
          MatcherCast<FormDataType const&>(UnorderedElementsAre(
              Pair("grant_type",
                   "urn:ietf:params:oauth:grant-type:token-exchange"),
              Pair("requested_token_type",
                   "urn:ietf:params:oauth:token-type:access_token"),
              Pair("scope", "https://www.googleapis.com/auth/cloud-platform"),
              Pair("audience", audience),
              Pair("subject_token_type", "test-subject-token-type"),
              Pair("subject_token", "test-subject-token"),
              Pair("options", R"({"userProject": "my-user-project"})")));
      EXPECT_CALL(*mock, Post(_, _, expected_payload))
          .WillOnce(
              Return(ByMove(MakeMockResponseSuccess(json_response.dump()))));
      return mock;
    });

    ExternalAccountCredentials credentials(
        std::move(info), client_factory.AsStdFunction(), Options{});
    StatusOr<AccessToken> token =
        credentials.GetToken(std::chrono::system_clock::now());
    ASSERT_THAT(token, IsOk());
    EXPECT_THAT(token->token, Eq("custom-ud-access-token"));
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
    EXPECT_THAT(credentials.AllowedLocationsRequest(),
                VariantWith<WorkforceIdentityAllowedLocationsRequest>(
                    WorkforceIdentityIs("pool-1")));
#else
    EXPECT_THAT(credentials.AllowedLocationsRequest(),
                VariantWith<std::monostate>(std::monostate{}));
#endif
  }
}

TEST(ExternalAccount,
     ParseNonDefaultUniverseWorkloadIdentityFederationAudience) {
  for (std::string const& audience : std::vector<std::string>{
           absl::StrCat("//iam.my-domain.net/projects/12345/locations/global/",
                        "workloadIdentityPools/pool-1/providers/prov-1"),
           absl::StrCat("//IAM.MY-DOMAIN.NET/projects/12345/locations/global/",
                        "workloadIdentityPools/pool-1/providers/prov-1"),
       }) {
    SCOPED_TRACE(audience);
    nlohmann::json const configuration = {
        {"type", "external_account"},
        {"audience", audience},
        {"subject_token_type", "test-subject-token-type"},
        {"token_url", "https://sts.my-domain.net/v1/token"},
        {"universe_domain", "my-domain.net"},
        {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
    };
    StatusOr<ExternalAccountInfo> parsed = ParseExternalAccountConfiguration(
        configuration.dump(), internal::ErrorContext{});
    ASSERT_THAT(parsed, IsOk());
    EXPECT_TRUE(parsed->IsWorkloadIdentityFederation());
    EXPECT_FALSE(parsed->IsWorkforceIdentityFederation());
    EXPECT_THAT(parsed->identity_federation_info,
                VariantWith<WorkloadIdentityFederationInfo>(
                    WorkloadIdentityIs("12345", "pool-1")));
    MockClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).Times(0);
    ExternalAccountCredentials credentials(
        *std::move(parsed), client_factory.AsStdFunction(), Options{});
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
    EXPECT_THAT(credentials.AllowedLocationsRequest(),
                VariantWith<WorkloadIdentityAllowedLocationsRequest>(
                    WorkloadIdentityIs("12345", "pool-1")));
#else
    EXPECT_THAT(credentials.AllowedLocationsRequest(),
                VariantWith<std::monostate>(std::monostate{}));
#endif
  }
}

TEST(ExternalAccountAuthorizedUser,
     ParseNonDefaultUniverseIdentityFederationAudience) {
  {
    nlohmann::json const workforce_cfg = {
        {"type", "external_account_authorized_user"},
        {"audience",
         "//iam.my-domain.net/locations/global/workforcePools/pool-1/"
         "providers/prov-1"},
        {"client_id", "test-client-id"},
        {"client_secret", "test-client-secret"},
        {"refresh_token", "test-refresh-token"},
        {"token_url", "https://sts.my-domain.net/v1/oauthtoken"},
        {"universe_domain", "my-domain.net"},
    };
    StatusOr<ExternalAccountInfo> parsed = ParseExternalAccountConfiguration(
        workforce_cfg.dump(), internal::ErrorContext{});
    ASSERT_THAT(parsed, IsOk());
    EXPECT_TRUE(parsed->IsWorkforceIdentityFederation());
    EXPECT_THAT(parsed->identity_federation_info,
                VariantWith<WorkforceIdentityFederationInfo>(
                    WorkforceIdentityIs("pool-1")));
  }
  {
    nlohmann::json const workload_cfg = {
        {"type", "external_account_authorized_user"},
        {"audience",
         "//IAM.MY-DOMAIN.NET/projects/12345/locations/global/"
         "workloadIdentityPools/pool-1/providers/prov-1"},
        {"client_id", "test-client-id"},
        {"client_secret", "test-client-secret"},
        {"refresh_token", "test-refresh-token"},
        {"token_url", "https://sts.my-domain.net/v1/oauthtoken"},
        {"universe_domain", "my-domain.net"},
    };
    StatusOr<ExternalAccountInfo> parsed = ParseExternalAccountConfiguration(
        workload_cfg.dump(), internal::ErrorContext{});
    ASSERT_THAT(parsed, IsOk());
    EXPECT_TRUE(parsed->IsWorkloadIdentityFederation());
    EXPECT_THAT(parsed->identity_federation_info,
                VariantWith<WorkloadIdentityFederationInfo>(
                    WorkloadIdentityIs("12345", "pool-1")));
    MockClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).Times(0);
    ExternalAccountCredentials credentials(
        *std::move(parsed), client_factory.AsStdFunction(), Options{});
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
    EXPECT_THAT(credentials.AllowedLocationsRequest(),
                VariantWith<WorkloadIdentityAllowedLocationsRequest>(
                    WorkloadIdentityIs("12345", "pool-1")));
#else
    EXPECT_THAT(credentials.AllowedLocationsRequest(),
                VariantWith<std::monostate>(std::monostate{}));
#endif
  }
}

TEST(ExternalAccount, ParseIdentityFederationAudienceRejectsInvalidCases) {
  std::vector<std::string> const non_matching_audiences = {
      absl::StrCat("//iam.other-domain.net/locations/global/workforcePools/",
                   "pool-1/providers/prov-1"),
      absl::StrCat("//iam.other-domain.net/projects/12345/locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
      absl::StrCat("//evil-iam.my-domain.net/locations/global/workforcePools/",
                   "pool-1/providers/prov-1"),
      absl::StrCat("//evil-iam.my-domain.net/projects/12345/locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
      absl::StrCat("//evil.example.com/iam.my-domain.net/locations/global/",
                   "workforcePools/pool-1/providers/prov-1"),
      absl::StrCat("//evil.example.com/iam.my-domain.net/projects/12345/",
                   "locations/global/workloadIdentityPools/pool-1/providers/",
                   "prov-1"),
      absl::StrCat(
          "https://evil.example.com/?x=/iam.my-domain.net/locations/global/",
          "workforcePools/pool-1/providers/prov-1"),
      absl::StrCat("http://iam.my-domain.net/locations/global/workforcePools/",
                   "pool-1/providers/prov-1"),
      absl::StrCat("///iam.my-domain.net/locations/global/workforcePools/",
                   "pool-1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                   "pool 1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                   "pool\t1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/projects/12 345/locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/projects/12345/locations/global/",
                   "workloadIdentityPools/pool\n1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                   "./providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                   "../providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/projects/./locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/projects/../locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                   "pool?foo=bar/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                   "pool#frag/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                   "pool\\bad/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/locations/global/workforcePools/",
                   "pool%2f../providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/projects/123?x=1/locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/projects/123#frag/locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/projects/123\\x/locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
      absl::StrCat("//iam.my-domain.net/projects/123%2f/locations/global/",
                   "workloadIdentityPools/pool-1/providers/prov-1"),
  };
  for (std::string const& audience : non_matching_audiences) {
    SCOPED_TRACE(audience);
    nlohmann::json const configuration = {
        {"type", "external_account"},
        {"audience", audience},
        {"subject_token_type", "test-subject-token-type"},
        {"token_url", "https://sts.my-domain.net/v1/token"},
        {"universe_domain", "my-domain.net"},
        {"credential_source", nlohmann::json{{"file", "/dev/null-test-only"}}},
    };
    StatusOr<ExternalAccountInfo> parsed = ParseExternalAccountConfiguration(
        configuration.dump(), internal::ErrorContext{});
    ASSERT_THAT(parsed, IsOk());
    EXPECT_FALSE(parsed->IsWorkforceIdentityFederation());
    EXPECT_FALSE(parsed->IsWorkloadIdentityFederation());
    EXPECT_THAT(parsed->identity_federation_info,
                VariantWith<std::monostate>(std::monostate{}));
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

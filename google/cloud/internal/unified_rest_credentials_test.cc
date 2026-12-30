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

#include "google/cloud/internal/unified_rest_credentials.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/compute_engine_util.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/format_time_point.h"
#include "google/cloud/internal/http_header.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_credential_constants.h"
#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/internal/oauth2_decorate_credentials.h"
#include "google/cloud/internal/oauth2_google_application_default_credentials_file.h"
#include "google/cloud/internal/oauth2_service_account_credentials.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/mock_http_payload.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/mock_rest_response.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::MakeAccessTokenCredentials;
using ::google::cloud::MakeApiKeyCredentials;
using ::google::cloud::MakeComputeEngineCredentials;
using ::google::cloud::MakeExternalAccountCredentials;
using ::google::cloud::MakeGoogleDefaultCredentials;
using ::google::cloud::MakeImpersonateServiceAccountCredentials;
using ::google::cloud::MakeInsecureCredentials;
using ::google::cloud::MakeServiceAccountCredentials;
using ::google::cloud::MakeServiceAccountCredentialsFromFile;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MakeMockHttpPayloadSuccess;
using ::google::cloud::testing_util::MockRestClient;
using ::google::cloud::testing_util::MockRestResponse;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::A;
using ::testing::AllOf;
using ::testing::AtMost;
using ::testing::ByMove;
using ::testing::Contains;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::IsSupersetOf;
using ::testing::MatcherCast;
using ::testing::NotNull;
using ::testing::Pair;
using ::testing::Property;
using ::testing::Return;

using MockClientFactory =
    ::testing::MockFunction<std::unique_ptr<rest_internal::RestClient>(
        Options const&)>;

auto constexpr kServiceAccountKeyId = "test-only-key-id";
auto constexpr kServiceAccountEmail =
    "sa@invalid-test-only-project.iam.gserviceaccount.com";

// This is an invalidated private key. It was created using the Google Cloud
// Platform console, but then the key (and service account) were deleted.
auto constexpr kWellFormattedKey = R"""(-----BEGIN PRIVATE KEY-----
MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCltiF2oP3KJJ+S
tTc1McylY+TuAi3AdohX7mmqIjd8a3eBYDHs7FlnUrFC4CRijCr0rUqYfg2pmk4a
6TaKbQRAhWDJ7XD931g7EBvCtd8+JQBNWVKnP9ByJUaO0hWVniM50KTsWtyX3up/
fS0W2R8Cyx4yvasE8QHH8gnNGtr94iiORDC7De2BwHi/iU8FxMVJAIyDLNfyk0hN
eheYKfIDBgJV2v6VaCOGWaZyEuD0FJ6wFeLybFBwibrLIBE5Y/StCrZoVZ5LocFP
T4o8kT7bU6yonudSCyNMedYmqHj/iF8B2UN1WrYx8zvoDqZk0nxIglmEYKn/6U7U
gyETGcW9AgMBAAECggEAC231vmkpwA7JG9UYbviVmSW79UecsLzsOAZnbtbn1VLT
Pg7sup7tprD/LXHoyIxK7S/jqINvPU65iuUhgCg3Rhz8+UiBhd0pCH/arlIdiPuD
2xHpX8RIxAq6pGCsoPJ0kwkHSw8UTnxPV8ZCPSRyHV71oQHQgSl/WjNhRi6PQroB
Sqc/pS1m09cTwyKQIopBBVayRzmI2BtBxyhQp9I8t5b7PYkEZDQlbdq0j5Xipoov
9EW0+Zvkh1FGNig8IJ9Wp+SZi3rd7KLpkyKPY7BK/g0nXBkDxn019cET0SdJOHQG
DiHiv4yTRsDCHZhtEbAMKZEpku4WxtQ+JjR31l8ueQKBgQDkO2oC8gi6vQDcx/CX
Z23x2ZUyar6i0BQ8eJFAEN+IiUapEeCVazuxJSt4RjYfwSa/p117jdZGEWD0GxMC
+iAXlc5LlrrWs4MWUc0AHTgXna28/vii3ltcsI0AjWMqaybhBTTNbMFa2/fV2OX2
UimuFyBWbzVc3Zb9KAG4Y7OmJQKBgQC5324IjXPq5oH8UWZTdJPuO2cgRsvKmR/r
9zl4loRjkS7FiOMfzAgUiXfH9XCnvwXMqJpuMw2PEUjUT+OyWjJONEK4qGFJkbN5
3ykc7p5V7iPPc7Zxj4mFvJ1xjkcj+i5LY8Me+gL5mGIrJ2j8hbuv7f+PWIauyjnp
Nx/0GVFRuQKBgGNT4D1L7LSokPmFIpYh811wHliE0Fa3TDdNGZnSPhaD9/aYyy78
LkxYKuT7WY7UVvLN+gdNoVV5NsLGDa4cAV+CWPfYr5PFKGXMT/Wewcy1WOmJ5des
AgMC6zq0TdYmMBN6WpKUpEnQtbmh3eMnuvADLJWxbH3wCkg+4xDGg2bpAoGAYRNk
MGtQQzqoYNNSkfus1xuHPMA8508Z8O9pwKU795R3zQs1NAInpjI1sOVrNPD7Ymwc
W7mmNzZbxycCUL/yzg1VW4P1a6sBBYGbw1SMtWxun4ZbnuvMc2CTCh+43/1l+FHe
Mmt46kq/2rH2jwx5feTbOE6P6PINVNRJh/9BDWECgYEAsCWcH9D3cI/QDeLG1ao7
rE2NcknP8N783edM07Z/zxWsIsXhBPY3gjHVz2LDl+QHgPWhGML62M0ja/6SsJW3
YvLLIc82V7eqcVJTZtaFkuht68qu/Jn1ezbzJMJ4YXDYo1+KFi+2CAGR06QILb+I
lUtj+/nH3HDQjM4ltYfTPUg=
-----END PRIVATE KEY-----
)""";
// This is an invalidated private key. It was created using the Google Cloud
// Platform console, but then the key (and service account) were deleted.
auto constexpr kWellFormattedECKey = R"""(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIDGD4hNeIBG3lo4BKS1k4jpYhbnJSZwAuUwyK8wEiOP5oAoGCCqGSM49
AwEHoUQDQgAEWK7gDAGAAzOfl6pHhpmvjbTeUPyclQk7+HgAWE6uGUtox/U8/sQQ
X3IM7YomoAWiNKWwBVskpXWj7L9dLkqhyQ==
-----END EC PRIVATE KEY-----
)""";

std::string TempKeyFileName() {
  static auto generator =
      google::cloud::internal::DefaultPRNG(std::random_device{}());
  return google::cloud::internal::PathAppend(
      ::testing::TempDir(),
      ::google::cloud::internal::Sample(
          generator, 16, "abcdefghijlkmnopqrstuvwxyz0123456789") +
          ".json");
}

std::unique_ptr<RestResponse> MakeMockResponse(std::string contents) {
  auto response = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*response, StatusCode)
      .WillRepeatedly(Return(HttpStatusCode::kOk));
  EXPECT_CALL(std::move(*response), ExtractPayload)
      .Times(AtMost(1))
      .WillRepeatedly([contents = std::move(contents)]() mutable {
        return MakeMockHttpPayloadSuccess(std::move(contents));
      });
  return response;
}

auto constexpr kProjectId = "invalid-test-only-project";

nlohmann::json MakeServiceAccountContents() {
  return nlohmann::json{
      {"type", "service_account"},
      {"project_id", kProjectId},
      {"private_key_id", kServiceAccountKeyId},
      {"private_key", kWellFormattedKey},
      {"client_email", kServiceAccountEmail},
      {"client_id", "invalid-test-only-client-id"},
      {"auth_uri", "https://accounts.google.com/o/oauth2/auth"},
      {"token_uri", "https://accounts.google.com/o/oauth2/token"},
      {"auth_provider_x509_cert_url",
       "https://www.googleapis.com/oauth2/v1/certs"},
      {"client_x509_cert_url",
       "https://www.googleapis.com/robot/v1/metadata/x509/"
       "foo-email%40invalid-test-only-project.iam.gserviceaccount.com"},
  };
}

auto constexpr kCaCertPath = "/test/ca.crt";
auto constexpr kTokenUri = "https://gdc.token.uri/v1/token";
nlohmann::json MakeGDCHServiceAccountContents() {
  return nlohmann::json{
      {"project", kProjectId},
      {"private_key_id", kServiceAccountKeyId},
      {"private_key", kWellFormattedECKey},
      {"name", kServiceAccountEmail},
      {"ca_cert_path", kCaCertPath},
      {"token_uri", kTokenUri},
  };
}

ScopedEnvironment SetUpAdcFile(std::string const& filename,
                               std::string const& contents) {
  std::ofstream(filename) << contents;
  return ScopedEnvironment(oauth2_internal::GoogleAdcEnvVar(),
                           filename.c_str());
}

// Generally, these tests verify that the right type of credentials was created
// by observing what HTTP requests they make. In general, the tests just return
// an error. There are tests for each class that verify the success case.

TEST(UnifiedRestCredentialsTest, Insecure) {
  auto credentials = MapCredentials(*MakeInsecureCredentials());
  auto token = credentials->GetToken(std::chrono::system_clock::now());
  ASSERT_THAT(token, IsOk());
  EXPECT_THAT(token->token, IsEmpty());
}

TEST(UnifiedRestCredentialsTest, Error) {
  Status const error_status{StatusCode::kFailedPrecondition,
                            "Precondition failed."};
  auto credentials =
      MapCredentials(*internal::MakeErrorCredentials(error_status));
  auto token = credentials->GetToken(std::chrono::system_clock::now());
  EXPECT_THAT(token, StatusIs(error_status.code()));
}

TEST(UnifiedRestCredentialsTest, AdcIsServiceAccount) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const expected_expires_in = std::chrono::seconds(3600);
  auto const contents = MakeServiceAccountContents();

  auto const now = std::chrono::system_clock::now();
  auto info =
      oauth2_internal::ParseServiceAccountCredentials(contents.dump(), "test");
  ASSERT_STATUS_OK(info);
  auto const jwt = oauth2_internal::MakeSelfSignedJWT(*info, now);
  ASSERT_STATUS_OK(jwt);

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  auto const filename = TempKeyFileName();
  auto const env = SetUpAdcFile(filename, contents.dump());
  auto const config = internal::GoogleDefaultCredentialsConfig(Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());

  auto access_token = credentials->GetToken(now);
  ASSERT_STATUS_OK(access_token);
  EXPECT_EQ(access_token->expiration, now + expected_expires_in);
  EXPECT_EQ(access_token->token, *jwt);
}

TEST(UnifiedRestCredentialsTest, AdcIsAuthorizedUser) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const token_uri = std::string{"https://user-refresh.example.com"};
  auto const contents = nlohmann::json{
      {"client_id", "a-client-id.example.com"},
      {"client_secret", "a-123456ABCDEF"},
      {"refresh_token", "1/THETOKEN"},
      {"type", "authorized_user"},
      {"token_uri", token_uri},
  };

  auto const now = std::chrono::system_clock::now();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([token_uri]() {
    auto client = std::make_unique<MockRestClient>();
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto expected_request = Property(&RestRequest::path, token_uri);
    auto expected_form_data = MatcherCast<FormDataType const&>(IsSupersetOf({
        Pair("grant_type", "refresh_token"),
        Pair("client_id", "a-client-id.example.com"),
        Pair("client_secret", "a-123456ABCDEF"),
        Pair("refresh_token", "1/THETOKEN"),
    }));
    EXPECT_CALL(*client, Post(_, expected_request, expected_form_data))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - user refresh"}));
    return client;
  });

  auto const filename = TempKeyFileName();
  auto const env = SetUpAdcFile(filename, contents.dump());
  auto const config = internal::GoogleDefaultCredentialsConfig(Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());

  auto access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kPermissionDenied, "uh-oh - user refresh"));
}

TEST(UnifiedRestCredentialsTest, AdcIsComputeEngine) {
  ScopedEnvironment const env(oauth2_internal::GoogleAdcEnvVar(), std::nullopt);
  ScopedEnvironment const home(oauth2_internal::GoogleAdcHomeEnvVar(),
                               std::nullopt);
  auto const now = std::chrono::system_clock::now();

  auto metadata_client_1 = []() {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request = AllOf(
        Property(&RestRequest::path,
                 absl::StrCat("http://metadata.google.internal/",
                              "computeMetadata/v1/instance/service-accounts/",
                              "default/")),
        Property(&RestRequest::headers,
                 Contains(Pair("metadata-flavor", Contains("Google")))));
    EXPECT_CALL(*client, Get(_, expected_request))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - GCE metadata"}));
    return client;
  }();

  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  // If the first MDS call is not successful in updating the service account
  // email, we will try again.
  auto metadata_client_2 = []() {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request = AllOf(
        Property(&RestRequest::path,
                 absl::StrCat("http://metadata.google.internal/",
                              "computeMetadata/v1/instance/service-accounts/",
                              "default/")),
        Property(&RestRequest::headers,
                 Contains(Pair("metadata-flavor", Contains("Google")))));
    EXPECT_CALL(*client, Get(_, expected_request))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - GCE metadata"}));
    return client;
  }();
#endif

  auto token_client = []() {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request = AllOf(
        Property(&RestRequest::path,
                 absl::StrCat("http://metadata.google.internal/",
                              "computeMetadata/v1/instance/service-accounts/",
                              "default/", "token")),
        Property(&RestRequest::headers,
                 Contains(Pair("metadata-flavor", Contains("Google")))));
    EXPECT_CALL(*client, Get(_, expected_request))
        .WillOnce(
            Return(Status{StatusCode::kPermissionDenied, "uh-oh - GCE token"}));
    return client;
  }();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce(Return(ByMove(std::move(metadata_client_1))))
  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
      .WillOnce(Return(ByMove(std::move(metadata_client_2))))
#endif
      .WillOnce(Return(ByMove(std::move(token_client))));

  auto const config = internal::GoogleDefaultCredentialsConfig(Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());

  auto access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kPermissionDenied, "uh-oh - GCE token"));
}

TEST(UnifiedRestCredentialsTest, AdcIsExternalAccount) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  // This sets up a mocked request for the subject token.
  auto const subject_url = std::string{"https://test-only-oidc.example.com/"};
  auto const subject_token = std::string{"test-subject-token"};
  auto subject_token_client = [subject_url, subject_token] {
    auto expected_sts_request = Property(&RestRequest::path, subject_url);
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Get(_, expected_sts_request))
        .WillOnce(Return(ByMove(MakeMockResponse(subject_token))));
    return mock;
  }();

  // This sets up a mocked request for the token exchange.
  auto const sts_url = std::string{"https://sts.example.com/"};
  auto sts_client = [sts_url, subject_token] {
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto expected_sts_request = Property(&RestRequest::path, sts_url);
    // Check only one value. There are other tests for the full contents.
    auto expected_form_data = MatcherCast<FormDataType const&>(
        Contains(Pair("subject_token", subject_token)));
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, expected_sts_request, expected_form_data))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - STS exchange"}));
    return mock;
  }();

  auto expected_options = ::testing::AllOf(
      ::testing::ResultOf(
          "has UserProjectOption",
          [](Options const& o) { return o.has<UserProjectOption>(); }, true),
      ::testing::ResultOf(
          "UserProjectOption is `test-user-project`",
          [](Options const& o) { return o.get<UserProjectOption>(); },
          std::string{"test-user-project"}));

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call(expected_options))
      .WillOnce(Return(ByMove(std::move(subject_token_client))))
      .WillOnce(Return(ByMove(std::move(sts_client))));

  auto const json_external_account = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", sts_url},
      {"credential_source", nlohmann::json{{"url", subject_url}}},
  };
  auto const filename = TempKeyFileName();
  auto const env = SetUpAdcFile(filename, json_external_account.dump());
  auto const config = internal::GoogleDefaultCredentialsConfig(
      Options{}.set<UserProjectOption>("test-user-project"));
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());

  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kPermissionDenied, "uh-oh - STS exchange"));
}

TEST(UnifiedRestCredentialsTest, AdcIsExternalAccountAuthorizedUser) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const sts_url = std::string{"https://sts.example.com/v1/oauthtoken"};
  auto sts_client = [sts_url] {
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto expected_sts_request = AllOf(
        Property(&RestRequest::path, sts_url),
        Property(
            &RestRequest::headers,
            Contains(Pair(
                "authorization",
                Contains("Basic "
                         "dGVzdC1jbGllbnQtaWQ6dGVzdC1jbGllbnQtc2VjcmV0")))));
    auto expected_form_data = MatcherCast<FormDataType const&>(IsSupersetOf({
        Pair("grant_type", "refresh_token"),
        Pair("refresh_token", "test-refresh-token"),
    }));
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, expected_sts_request, expected_form_data))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - STS refresh"}));
    return mock;
  }();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce(Return(ByMove(std::move(sts_client))));

  auto const json_external_account = nlohmann::json{
      {"type", "external_account_authorized_user"},
      {"client_id", "test-client-id"},
      {"client_secret", "test-client-secret"},
      {"refresh_token", "test-refresh-token"},
      {"token_url", sts_url},
  };
  auto const filename = TempKeyFileName();
  auto const env = SetUpAdcFile(filename, json_external_account.dump());
  auto const config = internal::GoogleDefaultCredentialsConfig(Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());

  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kPermissionDenied, "uh-oh - STS refresh"));
}

TEST(UnifiedRestCredentialsTest, AccessToken) {
  auto const now = std::chrono::system_clock::now();
  auto const expiration = now + std::chrono::seconds(1800);
  auto credentials =
      MapCredentials(*MakeAccessTokenCredentials("token1", expiration));
  auto token = credentials->GetToken(now);
  ASSERT_THAT(token, IsOk());
  EXPECT_THAT(token->token, Eq("token1"));
  EXPECT_THAT(token->expiration, Eq(expiration));
}

TEST(UnifiedRestCredentialsTest, ImpersonateServiceAccount) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  // We will simply simulate a failure.
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([] {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request = AllOf(
        Property(&RestRequest::path,
                 absl::StrCat("https://iamcredentials.googleapis.com/v1/",
                              "projects/-/serviceAccounts/",
                              kServiceAccountEmail, ":generateAccessToken")),
        Property(&RestRequest::headers,
                 Contains(Pair("authorization",
                               Contains("Bearer base-access-token")))));
    using PayloadType = std::vector<absl::Span<char const>>;
    EXPECT_CALL(*client, Post(_, expected_request, A<PayloadType const&>()))
        .WillOnce(Return(Status{StatusCode::kPermissionDenied,
                                "uh-oh - cannot impersonate"}));
    return client;
  });

  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  auto base = std::make_shared<internal::AccessTokenConfig>(
      "base-access-token", now + std::chrono::seconds(1800), Options{});
  internal::ImpersonateServiceAccountConfig const config(
      base, kServiceAccountEmail, Options{});
  std::shared_ptr<oauth2_internal::Credentials> credentials =
      MapCredentials(config, client_factory.AsStdFunction());
  StatusOr<AccessToken> access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token, StatusIs(StatusCode::kPermissionDenied,
                                     HasSubstr("uh-oh - cannot impersonate")));
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountAccessTokenUsesUniverseDomainEnvVar) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "my-ud.net");
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([] {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request = AllOf(
        Property(&RestRequest::path,
                 absl::StrCat("https://iamcredentials.my-ud.net/v1/",
                              "projects/-/serviceAccounts/",
                              kServiceAccountEmail, ":generateAccessToken")),
        Property(&RestRequest::headers,
                 Contains(Pair("authorization",
                               Contains("Bearer base-access-token")))));
    using PayloadType = std::vector<absl::Span<char const>>;
    EXPECT_CALL(*client, Post(_, expected_request, A<PayloadType const&>()))
        .WillOnce(Return(Status{StatusCode::kPermissionDenied,
                                "uh-oh - cannot impersonate"}));
    return client;
  });

  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  auto base = std::make_shared<internal::AccessTokenConfig>(
      "base-access-token", now + std::chrono::seconds(1800), Options{});
  internal::ImpersonateServiceAccountConfig const config(
      base, kServiceAccountEmail, Options{});
  std::shared_ptr<oauth2_internal::Credentials> credentials =
      MapCredentials(config, client_factory.AsStdFunction());
  EXPECT_THAT(credentials->universe_domain(), IsOkAndHolds("my-ud.net"));
  EXPECT_THAT(credentials->universe_domain(Options{}),
              IsOkAndHolds("my-ud.net"));
  StatusOr<AccessToken> access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token, StatusIs(StatusCode::kPermissionDenied,
                                     HasSubstr("uh-oh - cannot impersonate")));
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountAccessTokenWithCustomUniverseDomain) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([] {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request = AllOf(
        Property(&RestRequest::path,
                 absl::StrCat("https://iamcredentials.my-ud.net/v1/",
                              "projects/-/serviceAccounts/",
                              kServiceAccountEmail, ":generateAccessToken")),
        Property(&RestRequest::headers,
                 Contains(Pair("authorization",
                               Contains("Bearer base-access-token")))));
    using PayloadType = std::vector<absl::Span<char const>>;
    EXPECT_CALL(*client, Post(_, expected_request, A<PayloadType const&>()))
        .WillOnce(Return(Status{StatusCode::kPermissionDenied,
                                "uh-oh - cannot impersonate"}));
    return client;
  });

  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  auto base = std::make_shared<internal::AccessTokenConfig>(
      "base-access-token", now + std::chrono::seconds(1800),
      Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
  internal::ImpersonateServiceAccountConfig const config(
      base, kServiceAccountEmail, Options{});
  std::shared_ptr<oauth2_internal::Credentials> credentials =
      MapCredentials(config, client_factory.AsStdFunction());
  EXPECT_THAT(credentials->universe_domain(), IsOkAndHolds("my-ud.net"));
  StatusOr<AccessToken> access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token, StatusIs(StatusCode::kPermissionDenied,
                                     HasSubstr("uh-oh - cannot impersonate")));
}

TEST(UnifiedRestCredentialsTest, ImpersonateServiceAccountApiKeyFailsClosed) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "my-ud.net");
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  std::shared_ptr<Credentials> base = MakeApiKeyCredentials("api-key");
  internal::ImpersonateServiceAccountConfig const config(
      base, kServiceAccountEmail, Options{});
  std::shared_ptr<oauth2_internal::Credentials> credentials =
      MapCredentials(config, client_factory.AsStdFunction());
  EXPECT_THAT(credentials->universe_domain(),
              StatusIs(StatusCode::kUnimplemented));
  EXPECT_THAT(credentials->GetToken(std::chrono::system_clock::now()),
              StatusIs(StatusCode::kUnimplemented));
}

// TODO(#16172): GDCH is not currently supported on Windows.
#ifndef _WIN32
TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountGDCHServiceAccountFailsClosed) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "my-ud.net");
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  std::shared_ptr<Credentials> base = MakeGDCHServiceAccountCredentials(
      MakeGDCHServiceAccountContents().dump(), "test-audience", Options{});
  internal::ImpersonateServiceAccountConfig const config(
      base, kServiceAccountEmail, Options{});
  std::shared_ptr<oauth2_internal::Credentials> credentials =
      MapCredentials(config, client_factory.AsStdFunction());
  EXPECT_THAT(credentials->universe_domain(),
              StatusIs(StatusCode::kUnimplemented));
  EXPECT_THAT(credentials->GetToken(std::chrono::system_clock::now()),
              StatusIs(StatusCode::kUnimplemented));
}
#endif

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountAuthorizedUserWithCustomUniverseDomain) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::string const token_uri = "https://oauth2.my-ud.net/token";
  nlohmann::json const contents = {
      {"client_id", "a-client-id.example.com"},
      {"client_secret", "a-123456ABCDEF"},
      {"refresh_token", "1/THETOKEN"},
      {"token_uri", token_uri},
      {"type", "authorized_user"},
      {"universe_domain", "my-ud.net"},
  };

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce([token_uri] {
        auto client = std::make_unique<MockRestClient>();
        using FormDataType = std::vector<std::pair<std::string, std::string>>;
        EXPECT_CALL(*client, Post(_, Property(&RestRequest::path, token_uri),
                                  A<FormDataType const&>()))
            .WillOnce(Return(ByMove(MakeMockResponse(
                R"""({"access_token":"user-test-ud-token","expires_in":3600,"token_type":"Bearer"})"""))));
        return client;
      })
      .WillOnce([] {
        auto client = std::make_unique<MockRestClient>();
        auto expected_request = AllOf(
            Property(
                &RestRequest::path,
                absl::StrCat("https://iamcredentials.my-ud.net/v1/",
                             "projects/-/serviceAccounts/",
                             kServiceAccountEmail, ":generateAccessToken")),
            Property(&RestRequest::headers,
                     Contains(Pair("authorization",
                                   Contains("Bearer user-test-ud-token")))));
        using PayloadType = std::vector<absl::Span<char const>>;
        EXPECT_CALL(*client, Post(_, expected_request, A<PayloadType const&>()))
            .WillOnce(Return(Status{StatusCode::kPermissionDenied,
                                    "uh-oh - cannot impersonate"}));
        return client;
      });

  auto base = std::make_shared<internal::AuthorizedUserConfig>(contents.dump(),
                                                               Options{});
  internal::ImpersonateServiceAccountConfig const config(
      base, kServiceAccountEmail, Options{});
  std::shared_ptr<oauth2_internal::Credentials> credentials =
      MapCredentials(config, client_factory.AsStdFunction());
  EXPECT_THAT(credentials->universe_domain(), IsOkAndHolds("my-ud.net"));
  StatusOr<AccessToken> access_token =
      credentials->GetToken(std::chrono::system_clock::now());
  EXPECT_THAT(access_token, StatusIs(StatusCode::kPermissionDenied,
                                     HasSubstr("uh-oh - cannot impersonate")));
}

TEST(UnifiedRestCredentialsTest, ServiceAccount) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const expected_expires_in = std::chrono::seconds(3600);
  auto const contents = MakeServiceAccountContents();
  auto const now = std::chrono::system_clock::now();
  auto info =
      oauth2_internal::ParseServiceAccountCredentials(contents.dump(), "test");
  ASSERT_STATUS_OK(info);
  auto const jwt = oauth2_internal::MakeSelfSignedJWT(*info, now);
  ASSERT_STATUS_OK(jwt);

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  auto const config =
      internal::ServiceAccountConfig(contents.dump(), std::nullopt, Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  auto access_token = credentials->GetToken(now);
  ASSERT_STATUS_OK(access_token);
  EXPECT_EQ(access_token->expiration, now + expected_expires_in);
  EXPECT_EQ(access_token->token, *jwt);
}

TEST(UnifiedRestCredentialsTest, AuthorizedUser) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const token_uri = std::string{"https://user-refresh.example.com"};
  auto const contents = nlohmann::json{
      {"client_id", "a-client-id.example.com"},
      {"client_secret", "a-123456ABCDEF"},
      {"refresh_token", "1/THETOKEN"},
      {"type", "authorized_user"},
      {"token_uri", token_uri},
  };

  auto const now = std::chrono::system_clock::now();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([token_uri]() {
    auto client = std::make_unique<MockRestClient>();
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto expected_request = Property(&RestRequest::path, token_uri);
    auto expected_form_data = MatcherCast<FormDataType const&>(IsSupersetOf({
        Pair("grant_type", "refresh_token"),
        Pair("client_id", "a-client-id.example.com"),
        Pair("client_secret", "a-123456ABCDEF"),
        Pair("refresh_token", "1/THETOKEN"),
    }));
    EXPECT_CALL(*client, Post(_, expected_request, expected_form_data))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - user refresh"}));
    return client;
  });

  auto const config =
      internal::AuthorizedUserConfig(contents.dump(), Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());

  auto access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kPermissionDenied, "uh-oh - user refresh"));
}

TEST(UnifiedRestCredentialsTest, ExternalAccount) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  // This sets up a mocked request for the subject token.
  auto const subject_url = std::string{"https://test-only-oidc.example.com/"};
  auto const subject_token = std::string{"test-subject-token"};
  auto subject_token_client = [subject_url, subject_token] {
    auto expected_sts_request = Property(&RestRequest::path, subject_url);
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Get(_, expected_sts_request))
        .WillOnce(Return(ByMove(MakeMockResponse(subject_token))));
    return mock;
  }();

  // This sets up a mocked request for the token exchange.
  auto const sts_url = std::string{"https://sts.example.com/"};
  auto sts_client = [sts_url, subject_token] {
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto expected_sts_request = Property(&RestRequest::path, sts_url);
    // Check only one value, there are other test for the full contents.
    auto expected_form_data = MatcherCast<FormDataType const&>(
        Contains(Pair("subject_token", subject_token)));
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, expected_sts_request, expected_form_data))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - STS exchange"}));
    return mock;
  }();

  auto const json_external_account = nlohmann::json{
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", sts_url},
      {"credential_source", nlohmann::json{{"url", subject_url}}},
  };

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce(Return(ByMove(std::move(subject_token_client))))
      .WillOnce(Return(ByMove(std::move(sts_client))));

  auto const config =
      internal::ExternalAccountConfig(json_external_account.dump(), Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kPermissionDenied, "uh-oh - STS exchange"));
}

TEST(UnifiedRestCredentialsTest, ExternalAccountAuthorizedUser) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const sts_url = std::string{"https://sts.example.com/v1/oauthtoken"};
  auto sts_client = [sts_url] {
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto expected_sts_request = AllOf(
        Property(&RestRequest::path, sts_url),
        Property(
            &RestRequest::headers,
            Contains(Pair(
                "authorization",
                Contains("Basic "
                         "dGVzdC1jbGllbnQtaWQ6dGVzdC1jbGllbnQtc2VjcmV0")))));
    auto expected_form_data = MatcherCast<FormDataType const&>(IsSupersetOf({
        Pair("grant_type", "refresh_token"),
        Pair("refresh_token", "test-refresh-token"),
    }));
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, expected_sts_request, expected_form_data))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - STS refresh"}));
    return mock;
  }();

  auto const json_external_account = nlohmann::json{
      {"type", "external_account_authorized_user"},
      {"client_id", "test-client-id"},
      {"client_secret", "test-client-secret"},
      {"refresh_token", "test-refresh-token"},
      {"token_url", sts_url},
      {"universe_domain", "s3nsapis.fr"},
  };

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce(Return(ByMove(std::move(sts_client))));

  auto const config =
      internal::ExternalAccountConfig(json_external_account.dump(), Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  EXPECT_THAT(credentials->universe_domain(Options{}),
              IsOkAndHolds("s3nsapis.fr"));
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials->GetToken(now);
  EXPECT_THAT(access_token,
              StatusIs(StatusCode::kPermissionDenied, "uh-oh - STS refresh"));
}

TEST(UnifiedRestCredentialsTest, AuthorizedUserParseError) {
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  auto const config = internal::AuthorizedUserConfig("invalid-json", Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  auto access_token = credentials->GetToken(std::chrono::system_clock::now());
  EXPECT_THAT(access_token, Not(IsOk()));
}

TEST(UnifiedRestCredentialsTest, ExternalAccountAuthorizedUserParseError) {
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  auto const config = internal::ExternalAccountConfig(
      R"({"type": "external_account_authorized_user"})", Options{});
  auto credentials = MapCredentials(config, client_factory.AsStdFunction());
  auto access_token = credentials->GetToken(std::chrono::system_clock::now());
  EXPECT_THAT(access_token, Not(IsOk()));
}

TEST(UnifiedRestCredentialsTest, ApiKey) {
  auto creds = MakeApiKeyCredentials("api-key");
  ASSERT_THAT(creds, NotNull());

  auto oauth2_creds = MapCredentials(*creds);
  ASSERT_THAT(oauth2_creds, NotNull());

  auto header =
      oauth2_creds->AuthenticationHeaders(std::chrono::system_clock::now(), "");
  EXPECT_THAT(header,
              IsOkAndHolds(Contains(HttpHeader("x-goog-api-key", "api-key"))));
}

// TODO(#16172): GDCH is not currently supported on Windows.
#ifndef _WIN32

TEST(UnifiedRestCredentialsTest, MakeGDCHServiceAccountUsesAudienceParameter) {
  auto constexpr kAudience = "test-audience";
  auto const post_response = std::string{R"""({
    "access_token":"access-token-value",
    "issued_token_type":"urn:ietf:params:oauth:token-type:access_token",
    "token_type":"Bearer",
    "expires_in":3599
  })"""};

  auto token_client = [=] {
    using PayloadType = std::vector<absl::Span<char const>>;
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = Property(&RestRequest::path, kTokenUri);
    EXPECT_CALL(*mock, Post(_, expected_request, A<PayloadType const&>()))
        .WillOnce([post_response]() {
          auto response = std::make_unique<MockRestResponse>();
          EXPECT_CALL(*response, StatusCode)
              .WillRepeatedly(Return(rest_internal::HttpStatusCode::kOk));
          EXPECT_CALL(std::move(*response), ExtractPayload)
              .WillOnce(
                  Return(ByMove(MakeMockHttpPayloadSuccess(post_response))));
          return std::unique_ptr<rest_internal::RestResponse>(
              std::move(response));
        });
    return mock;
  }();

  MockClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call)
      .WillOnce(Return(ByMove(std::move(token_client))));

  auto creds = MakeGDCHServiceAccountCredentials(
      MakeGDCHServiceAccountContents().dump(), kAudience, {});
  ASSERT_THAT(creds, NotNull());

  auto oauth2_creds =
      MapCredentials(*creds, mock_client_factory.AsStdFunction());
  ASSERT_THAT(oauth2_creds, NotNull());

  auto header = oauth2_creds->AuthenticationHeaders(
      std::chrono::system_clock::now(), "service.googleapis.com");

  EXPECT_THAT(header, IsOkAndHolds(Contains(HttpHeader(
                          "Authorization", "Bearer access-token-value"))));
}

#endif

TEST(UnifiedRestCredentialsTest, LoadError) {
  // Create a name for a non-existing file, try to load it, and verify it
  // returns errors.
  auto const filename = TempKeyFileName();
  ScopedEnvironment env("GOOGLE_APPLICATION_CREDENTIALS", filename);

  auto credentials = MapCredentials(*MakeGoogleDefaultCredentials());
  EXPECT_THAT(credentials->GetToken(std::chrono::system_clock::now()),
              Not(IsOk()));
}

TEST(UnifiedRestCredentialsTest, LoadSuccess) {
  auto const contents = MakeServiceAccountContents();
  auto const filename = TempKeyFileName();
  std::ofstream(filename) << contents.dump(4) << "\n";

  ScopedEnvironment env("GOOGLE_APPLICATION_CREDENTIALS", filename);

  auto credentials = MapCredentials(*MakeGoogleDefaultCredentials());
  // Calling AuthenticationHeader() makes RPCs which would turn this into an
  // integration test, fortunately there are easier ways to verify the file was
  // loaded correctly:
  EXPECT_EQ(kServiceAccountEmail, credentials->AccountEmail());
  EXPECT_EQ(kServiceAccountKeyId, credentials->KeyId());

  std::remove(filename.c_str());
}

constexpr char kP12KeyFileBase64[] =
    "MIIJaQIBAzCCCScGCSqGSIb3DQEHAaCCCRgEggkUMIIJEDCCA8cGCSqGSIb3DQEH"
    "BqCCA7gwggO0AgEAMIIDrQYJKoZIhvcNAQcBMBwGCiqGSIb3DQEMAQMwDgQI60uQ"
    "81Ex/M8CAggAgIIDgEgTHwz0eDLtanhZtU0OX50cJo5e0Pn6vvyGpc2z2k7PmEl0"
    "wd2EdDg2jS5oQDeJuTh4QPpVufQCSlvEOfxh8tpwZLeQvVlxtF3jCmHr87OTm/vC"
    "q+4zkxaYLlhgd6j7dvAFHfA8OS88Zp4LOjuNimBKnIxo5xidW24IBaM4uIKJCPnM"
    "rFsD4v5EPwEfA5i2KxKnG01i5P2WX9Y2nTtCsQuc8/DIHk8QeJ8MX2+8fMZOY6Cm"
    "bDTH+7bCLGEQjQWrvyKagRnugoyQml3McblRy5SSqWgYqA2ESsu+txGVtMw+kdSk"
    "AVn/BVXPis9ftLLDuOjYFehaCsXJcPq9X/uRloWmTmvalxmK/YHJOl6WkJrIBuof"
    "e6kC/2D16hrvGWuPRpKh4dkAN3nGqAnM1YzVSZYt58Qr/tQobJfpAniT3Ub7C6IL"
    "XfPujB/C347+nssfVy+yB5U5UfgTCr8Opc889OeMHwtEHS6y0uKsWaK1JBFz1Wyk"
    "5yJP24Ut24MIp33HtATAtPjrlY9mHbdnZ++ki4bAFhUL7+zdS+MqxBBVFQSU1P3h"
    "9QkW5v+BJnwpXZhewQ950SljG/1BgiDbtR4Gk+K18VLqUuELj+b/eu6C68KhaFHm"
    "0qwDctg/t7L/L6ogbqfKV3kuOKRs1stw+MjLfgwR9n5nTs7QvOCi7+4P9iCTpQCA"
    "QZWOhCHNV5WI8Od9a4FNwhEtqiXji/CQ5pkHrlXVpTRpSg3YWlJ6fbSH1Qa5MNBe"
    "ONRV/CL1XKDbIdbLywda8b8JziH9pzkqapXctlhz4LJ5VlAZt88MIbTI9J4+L0t5"
    "a0Ex+rybJ8yKVyY7J9ZyVnD2PnlBH/WRslc/TsXWIr+MejRepkuaLcURl5aZOtxg"
    "aK73Y5pbPcd1aScr6aGy39zcgp8fKJBPho897ZhN56l1Z9Rc7dpo1LvF4v8V5Leo"
    "uDbylOTbmJZFK/arQL0itUOiCYscVASgShUGzkCa6Yl4euKmZYtYiCvEXYOZN1d4"
    "JexZ7YJqosjQ4Rwz2PSxuG01qDAubNP4Vb3kiKslXznReHjNavMF/PQwUT9l6WOT"
    "Csud7AouXoVQ9jVTWn0r7zuQ0DgNGOcwXlf+C702BputnR1lwQkVt5SH1PBHP3a8"
    "fJzNYkbcmDYlRPHyJ7NMLBcEcJvpa6VmR8G6KQnQ6diurmYLtetCCg9kO+jmMIIF"
    "QQYJKoZIhvcNAQcBoIIFMgSCBS4wggUqMIIFJgYLKoZIhvcNAQwKAQKgggTuMIIE"
    "6jAcBgoqhkiG9w0BDAEDMA4ECPs2yxN6NK2QAgIIAASCBMjBpti2MOrAXyM9t6t0"
    "Wpw2a6cHApTgdkshaXlf/plG/gsKUvCbvs1kGwFFIyDYcv/pspgEyqaO+WeK4Hxj"
    "9KjfiBANuIoezeVc/RydqV4WKwNZrs3AScOMNWeKKlQDDOIPUbddOkpoDxCtpfae"
    "HJSJVZRJIQ63Eix/0rNLgqKG4OcvqWWWKQIeSbYD6Ycck9YZ+B29+k/ExtjCd84z"
    "+YT7rfrEod975rpwBmDNlcPuW3R6iKZxgwGMTZ4qFxjuYJoVGopA2MNyyRIPtzaa"
    "GIbkFdo+Jxht9bDYIuedjZEHuanRTlHLy64vekYO5EqefEufYFNoAuBLzPLuRRmL"
    "6lJ5PbARf42bpNOZAu9SEB6FdBluD46u3zMEuLDVfLjWkhN6X8Unih0eMrsMB6mR"
    "3Nc05WfNT4f00w/ZAb+2o8lf96OcIkWrppMjFOQHTNM9l4ns0ufJ8iPjblwf3MQi"
    "xakq3WbnolVbNu097CgjRWL++lA/2POe1iFQhOWeTAxFiqHJG82EJ0zXfGcw5uaw"
    "JkXFuaFJB+sL0PooJAvTErZ3mb0An7Pjss4qxt6O46DzO0wnGMeVrv1aAUzW2/D4"
    "OqvAOimli1P8MhiOSuVM6DaK+azHtWFE4I0ct3WPtW5itbIUq7ZPsZlTxDq0ksFe"
    "YEpt1cRRlbY5HTTw9Kaf83idHUehXwMefE2/LACesR5KjvdOD6fGQ45m2lpGlhzc"
    "F7q8rbpAsMnUq0FO3IrliVbN1pOZy/vj0feoADJYSoVMs1lIWQQxi1LFG99f66E8"
    "eRoXlYgEtEA9GJTDrhfHOtHe6kt0Pvdl5QtPe5Nd7RyH6kYQGJNSwlkBaFK1+bbc"
    "3gtCFCunc2+F6UMC9vqoVrgVRJ4lLgtM7x2xzc4/AqqhUHhFI1BLlzqq0WPtAgxR"
    "mv2hEO52OBHNvgHVzlXKtaxb8yi89/0J8ZXvj7ySFCwo2hKWgpA9QA1STRIJ4y7s"
    "xNFTX3l1+/nif7qqhBfQArWDF35XARx8gIzjWr4pRtvk3YCc82ilLagih+VfEzK7"
    "tgmYgloG3VP5n+wCytiPjc2KwQ+nnIbb9qmD0OxMyjqmh7vgFFlkek70nVd01iW6"
    "aRkLV0jQNOP3uhnXE+Wow4as/b3ztTRcyHd7kzHXHG9tYudSbSY4aBrs6EUP6QLK"
    "QwmEwt3jIgGre0OW8gDqTwMQ0TKRZaIa9E4JxzGpia4oWC3eGVKQKUxrlhkGwovz"
    "kPiSSJe30KtKUfPncrTVE//JZfwagu3sMtccsZIhBvhiI117ikMiZhgFNksLwZKi"
    "myxjKxa0ytK5s5CNV/ZjA6KjoetWF7+zAlEYWyuy8aoG83AiOc47WaeJJ2F/dTUK"
    "BY2iJJPsbsTqBJZuLZ7TGiBrbo2NIPnvmZcCgx3SecgnFMKn4mlIshnE9JNZgfeo"
    "BKCGXgfkupUOf+XOe2+qyrSKpVvXbZxlvP77yA8DNLPGVznOqEOQcpkEzKXEK2fA"
    "o7rfs5moVvZad+9orWDRJo4aGpw1vF6P1p2bB6453kNUeJNPUPMLXTi/n6UG+m1b"
    "fTk4Fbsdq8OfaIJx07oXlibH81+01+mb17eEGh5eMpc5WZUu18kxxjUnLvOapKNn"
    "RIE3yPaOQ9bVzzkxJTAjBgkqhkiG9w0BCRUxFgQUmwxPSles9AQICQ3YowOuuji3"
    "OI0wOTAhMAkGBSsOAwIaBQAEFMEt0/CjwC4mBiyxJIeQDpBjhY5cBBAFwvJBIrJb"
    "OHKtH9wCa2HvAgIIAA==";

struct ScopedTempFile {
  std::string path;

  explicit ScopedTempFile(std::string p) : path(std::move(p)) {}
  ScopedTempFile(ScopedTempFile&& other) noexcept
      : path(std::exchange(other.path, {})) {}
  ScopedTempFile& operator=(ScopedTempFile&& other) noexcept {
    if (this != &other) {
      if (!path.empty()) (void)std::remove(path.c_str());
      path = std::exchange(other.path, {});
    }
    return *this;
  }
  ScopedTempFile(ScopedTempFile const&) = delete;
  ScopedTempFile& operator=(ScopedTempFile const&) = delete;
  ~ScopedTempFile() {
    if (!path.empty()) (void)std::remove(path.c_str());
  }
};

ScopedTempFile WriteTempP12File() {
  std::string filename = TempKeyFileName();
  StatusOr<std::vector<std::uint8_t>> bytes =
      internal::Base64DecodeToBytes(kP12KeyFileBase64);
  EXPECT_THAT(bytes, IsOk());
  if (bytes) {
    std::ofstream ofs(filename, std::ios::binary);
    ofs.write(reinterpret_cast<char const*>(bytes->data()),
              static_cast<std::streamsize>(bytes->size()));
  }
  return ScopedTempFile{std::move(filename)};
}

TEST(UnifiedRestCredentialsTest,
     ServiceAccountP12FileRejectedInNonDefaultUniverse) {
  ScopedTempFile const p12_file = WriteTempP12File();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "my-ud.net");
    std::shared_ptr<Credentials> creds =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
  }

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::shared_ptr<Credentials> creds = MakeServiceAccountCredentialsFromFile(
        p12_file.path,
        Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
  }
}

TEST(UnifiedRestCredentialsTest,
     ServiceAccountP12FileRejectedWithCallerUniverseDomainOption) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // Caller-level non-default UniverseDomainOption is forwarded when unset on
  // the credential.
  {
    std::shared_ptr<Credentials> creds =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *creds, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
    EXPECT_THAT(mapped->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
  }

  // Empty caller UniverseDomainOption fails closed.
  {
    std::shared_ptr<Credentials> creds =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, client_factory.AsStdFunction(),
                       Options{}.set<internal::UniverseDomainOption>(""));
    EXPECT_THAT(mapped->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }

  // Conflicting credential-level and caller-level UniverseDomainOption fails
  // closed.
  {
    std::shared_ptr<Credentials> creds = MakeServiceAccountCredentialsFromFile(
        p12_file.path,
        Options{}.set<internal::UniverseDomainOption>("cred-ud.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *creds, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("client-ud.net"));
    EXPECT_THAT(
        mapped->GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("cred-ud.net"), HasSubstr("client-ud.net"))));
  }

  // Regression test: credential-level GDU UniverseDomainOption cannot bypass
  // caller-level non-default UniverseDomainOption for P12 service accounts.
  {
    std::shared_ptr<Credentials> creds = MakeServiceAccountCredentialsFromFile(
        p12_file.path,
        Options{}.set<internal::UniverseDomainOption>("googleapis.com"));
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *creds, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    EXPECT_THAT(
        mapped->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(
        mapped->GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }
}

TEST(UnifiedRestCredentialsTest,
     GoogleDefaultCredentialsP12RejectedWithCallerUniverseDomainOption) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();
  ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                  p12_file.path);

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  {
    std::shared_ptr<Credentials> creds = MakeGoogleDefaultCredentials();
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *creds, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
    EXPECT_THAT(mapped->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
  }

  // Regression test: credential-level GDU UniverseDomainOption cannot bypass
  // caller-level non-default UniverseDomainOption for P12 ADC files.
  {
    std::shared_ptr<Credentials> creds = MakeGoogleDefaultCredentials(
        Options{}.set<internal::UniverseDomainOption>("googleapis.com"));
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *creds, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    EXPECT_THAT(
        mapped->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(
        mapped->GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }
}

TEST(UnifiedRestCredentialsTest,
     ServiceAccountOAuthRejectedWithCallerUniverseDomainOption) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  nlohmann::json const contents = MakeServiceAccountContents();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  std::shared_ptr<Credentials> creds = MakeServiceAccountCredentials(
      contents.dump(),
      Options{}.set<oauth2_internal::DisableSelfSignedJWTOption>({}));
  std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
      *creds, client_factory.AsStdFunction(),
      Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(
      mapped->GetToken(std::chrono::system_clock::now()),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("OAuth2 token exchange is not supported"),
                     HasSubstr("my-ud.net"))));
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountForwardsUniverseDomainToBaseP12) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // Parent impersonation UniverseDomainOption forwards to base P12 credential.
  {
    std::shared_ptr<Credentials> base =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), "target@invalid-test-only.iam.gserviceaccount.com",
            Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
  }

  // Caller UniverseDomainOption forwards through impersonation to base P12.
  {
    std::shared_ptr<Credentials> base =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base),
            "target@invalid-test-only.iam.gserviceaccount.com");
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *impersonated, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
    EXPECT_THAT(mapped->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
  }

  // Caller UniverseDomainOption forwards transitively through nested
  // impersonation to base P12.
  {
    std::shared_ptr<Credentials> base =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    std::shared_ptr<Credentials> inner =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), "inner@invalid-test-only.iam.gserviceaccount.com");
    std::shared_ptr<Credentials> outer =
        MakeImpersonateServiceAccountCredentials(
            std::move(inner),
            "outer@invalid-test-only.iam.gserviceaccount.com");
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *outer, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
    EXPECT_THAT(mapped->GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
  }
}

TEST(UnifiedRestCredentialsTest, ImpersonateServiceAccountP12SucceedsInGdu) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();
  std::string const target_sa = "target@example.iam.gserviceaccount.com";
  std::chrono::system_clock::time_point const now =
      std::chrono::time_point_cast<std::chrono::seconds>(
          std::chrono::system_clock::now());
  std::chrono::system_clock::time_point const expire_time =
      now + std::chrono::hours(1);
  nlohmann::json const iam_response{
      {"accessToken", "impersonated-p12-token"},
      {"expireTime", google::cloud::internal::FormatRfc3339(expire_time)},
  };

  auto expect_p12_impersonation = [target_sa, iam_response](
                                      MockClientFactory& client_factory) {
    EXPECT_CALL(client_factory, Call)
        .WillOnce([] {
          auto client = std::make_unique<MockRestClient>();
          using FormDataType = std::vector<std::pair<std::string, std::string>>;
          EXPECT_CALL(*client,
                      Post(_,
                           Property(&RestRequest::path,
                                    "https://oauth2.googleapis.com/token"),
                           A<FormDataType const&>()))
              .WillOnce(Return(ByMove(MakeMockResponse(
                  R"""({"access_token":"p12-base-token","expires_in":3600,"token_type":"Bearer"})"""))));
          return client;
        })
        .WillOnce([target_sa, iam_response] {
          auto client = std::make_unique<MockRestClient>();
          auto expected_request = AllOf(
              Property(&RestRequest::path,
                       absl::StrCat("https://iamcredentials.googleapis.com/"
                                    "v1/projects/-/serviceAccounts/",
                                    target_sa, ":generateAccessToken")),
              Property(&RestRequest::headers,
                       Contains(Pair("authorization",
                                     Contains("Bearer p12-base-token")))));
          using PayloadType = std::vector<absl::Span<char const>>;
          EXPECT_CALL(*client,
                      Post(_, expected_request, A<PayloadType const&>()))
              .WillOnce(Return(ByMove(MakeMockResponse(iam_response.dump()))));
          return client;
        });
  };

  // Explicit MakeServiceAccountCredentialsFromFile(.p12) base.
  {
    MockClientFactory client_factory;
    expect_p12_impersonation(client_factory);

    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentialsFromFile(p12_file.path), target_sa);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds("googleapis.com"));
    EXPECT_THAT(mapped->universe_domain(Options{}),
                IsOkAndHolds("googleapis.com"));
    StatusOr<AccessToken> token = mapped->GetToken(now);
    ASSERT_THAT(token, IsOk());
    EXPECT_THAT(token->token, Eq("impersonated-p12-token"));
    EXPECT_THAT(token->expiration, Eq(expire_time));
  }

  // ADC GOOGLE_APPLICATION_CREDENTIALS pointing to a .p12 file as base.
  {
    ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                    p12_file.path);
    MockClientFactory client_factory;
    expect_p12_impersonation(client_factory);

    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(MakeGoogleDefaultCredentials(),
                                                 target_sa);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->universe_domain(Options{}),
                IsOkAndHolds("googleapis.com"));
    StatusOr<AccessToken> token = mapped->GetToken(now);
    ASSERT_THAT(token, IsOk());
    EXPECT_THAT(token->token, Eq("impersonated-p12-token"));
    EXPECT_THAT(token->expiration, Eq(expire_time));
  }
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountP12FailsClosedInNonDefaultUniverse) {
  ScopedTempFile const p12_file = WriteTempP12File();
  std::string const target_sa = "target@example.iam.gserviceaccount.com";
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // GOOGLE_CLOUD_UNIVERSE_DOMAIN="test-ud.net" fails closed at parse/map time.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.net");
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentialsFromFile(p12_file.path), target_sa);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped->universe_domain(Options{}),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
  }

  // GOOGLE_CLOUD_UNIVERSE_DOMAIN="test-ud.net" set after mapping in GDU still
  // fails closed with zero HTTP calls.
  {
    std::shared_ptr<oauth2_internal::Credentials> mapped;
    {
      ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
      std::shared_ptr<Credentials> impersonated =
          MakeImpersonateServiceAccountCredentials(
              MakeServiceAccountCredentialsFromFile(p12_file.path), target_sa);
      mapped = MapCredentials(*impersonated, client_factory.AsStdFunction());
    }
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.net");
    EXPECT_THAT(
        mapped->universe_domain(Options{}),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }

  // UniverseDomainOption("test-ud.net") on impersonation credentials fails
  // closed.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentialsFromFile(p12_file.path), target_sa,
            Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped->universe_domain(Options{}),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
  }

  // UniverseDomainOption("test-ud.net") on MapCredentials caller Options fails
  // closed.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentialsFromFile(p12_file.path), target_sa);
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *impersonated, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    EXPECT_THAT(
        mapped->universe_domain(Options{}),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
  }

  // Empty UniverseDomainOption on impersonation credentials fails closed.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentialsFromFile(p12_file.path), target_sa,
            Options{}.set<internal::UniverseDomainOption>(""));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->universe_domain(Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }

  // Empty UniverseDomainOption on MapCredentials caller Options fails closed.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentialsFromFile(p12_file.path), target_sa);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction(),
                       Options{}.set<internal::UniverseDomainOption>(""));
    EXPECT_THAT(mapped->universe_domain(Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }
}

TEST(UnifiedRestCredentialsTest,
     AccessTokenCredentialsDoesNotInheritCallerUniverseDomain) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  std::chrono::system_clock::time_point const expiration =
      now + std::chrono::hours(1);

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // Raw GDU access token fails closed when caller requests a different
  // universe domain instead of inheriting caller's UniverseDomainOption.
  {
    std::shared_ptr<Credentials> creds =
        MakeAccessTokenCredentials("token1", expiration);
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *creds, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
    EXPECT_THAT(
        mapped->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("my-ud.net"))));
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }

  // Matching caller UniverseDomainOption (case-insensitive) succeeds and
  // preserves the token's own universe domain.
  {
    std::shared_ptr<Credentials> creds = MakeAccessTokenCredentials(
        "token1", expiration,
        Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *creds, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("MY-UD.NET"));
    EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds(Eq("my-ud.net")));
    StatusOr<AccessToken> token = mapped->GetToken(now);
    ASSERT_THAT(token, IsOk());
    EXPECT_THAT(token->token, Eq("token1"));
  }
}

TEST(UnifiedRestCredentialsTest,
     CallerNonUniverseDomainOptionsDoNotLeakIntoCredentials) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  nlohmann::json const contents = MakeServiceAccountContents();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  std::shared_ptr<Credentials> creds =
      MakeServiceAccountCredentials(contents.dump());
  std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
      *creds, client_factory.AsStdFunction(),
      Options{}.set<oauth2_internal::DisableSelfSignedJWTOption>({}));
  // Self-signed JWT should still be used because DisableSelfSignedJWTOption
  // on caller Options must not leak into credentials.
  StatusOr<AccessToken> token =
      mapped->GetToken(std::chrono::system_clock::now());
  EXPECT_THAT(token, IsOk());
}

TEST(UnifiedRestCredentialsTest,
     ServiceAccountCustomUniverseUsesSelfSignedJwtEvenWithDisableJwtOption) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  nlohmann::json contents = MakeServiceAccountContents();
  contents["universe_domain"] = "my-ud.net";

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  std::shared_ptr<Credentials> creds = MakeServiceAccountCredentials(
      contents.dump(),
      Options{}.set<oauth2_internal::DisableSelfSignedJWTOption>({}));
  std::shared_ptr<oauth2_internal::Credentials> mapped =
      MapCredentials(*creds, client_factory.AsStdFunction());
  EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds(Eq("my-ud.net")));
  StatusOr<AccessToken> token =
      mapped->GetToken(std::chrono::system_clock::now());
  EXPECT_THAT(token, IsOk());
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountAccessTokenRejectsUniverseDomainMismatch) {
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  std::chrono::system_clock::time_point const expiration =
      now + std::chrono::hours(1);

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // Impersonation-level UniverseDomainOption disagrees with default GDU
  // AccessTokenCredentials.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::shared_ptr<Credentials> base =
        MakeAccessTokenCredentials("test-ud-token", expiration);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail,
            Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }

  // Caller-level UniverseDomainOption disagrees with default GDU
  // AccessTokenCredentials.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::shared_ptr<Credentials> base =
        MakeAccessTokenCredentials("test-ud-token", expiration);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(std::move(base),
                                                 kServiceAccountEmail);
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *impersonated, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }

  // GOOGLE_CLOUD_UNIVERSE_DOMAIN set after mapping disagrees with the mapped
  // GDU AccessTokenCredentials at token-fetch time.
  {
    std::shared_ptr<oauth2_internal::Credentials> mapped;
    {
      ScopedEnvironment const unset_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                        std::nullopt);
      std::shared_ptr<Credentials> base =
          MakeAccessTokenCredentials("gdu-token", expiration);
      std::shared_ptr<Credentials> impersonated =
          MakeImpersonateServiceAccountCredentials(std::move(base),
                                                   kServiceAccountEmail);
      mapped = MapCredentials(*impersonated, client_factory.AsStdFunction());
    }
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.net");
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }

  // GOOGLE_CLOUD_UNIVERSE_DOMAIN changed to GDU after mapping non-default
  // universe AccessTokenCredentials fails closed without leaking the token.
  {
    std::shared_ptr<oauth2_internal::Credentials> mapped;
    {
      ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "test-ud.net");
      std::shared_ptr<Credentials> base =
          MakeAccessTokenCredentials("test-ud-token", expiration);
      std::shared_ptr<Credentials> impersonated =
          MakeImpersonateServiceAccountCredentials(std::move(base),
                                                   kServiceAccountEmail);
      mapped = MapCredentials(*impersonated, client_factory.AsStdFunction());
    }
    ScopedEnvironment const gdu_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    "googleapis.com");
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
  }
}

TEST(
    UnifiedRestCredentialsTest,
    ImpersonateServiceAccountRejectsConflictingOrInvalidUniverseDomainOptions) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  std::chrono::system_clock::time_point const expiration =
      now + std::chrono::hours(1);

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // Conflicting impersonation vs. caller UniverseDomainOption.
  {
    std::shared_ptr<Credentials> base = MakeAccessTokenCredentials(
        "token", expiration,
        Options{}.set<internal::UniverseDomainOption>("test-ud-a.net"));
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail,
            Options{}.set<internal::UniverseDomainOption>("test-ud-a.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *impersonated, client_factory.AsStdFunction(),
        Options{}.set<internal::UniverseDomainOption>("test-ud-b.net"));
    EXPECT_THAT(mapped->universe_domain(),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-a.net"),
                               HasSubstr("test-ud-b.net"))));
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }

  // Conflicting nested impersonation UniverseDomainOptions.
  {
    std::shared_ptr<Credentials> base = MakeAccessTokenCredentials(
        "token", expiration,
        Options{}.set<internal::UniverseDomainOption>("test-ud-a.net"));
    std::shared_ptr<Credentials> inner =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), "inner@invalid-test-only.iam.gserviceaccount.com",
            Options{}.set<internal::UniverseDomainOption>("test-ud-a.net"));
    std::shared_ptr<Credentials> outer =
        MakeImpersonateServiceAccountCredentials(
            std::move(inner), "outer@invalid-test-only.iam.gserviceaccount.com",
            Options{}.set<internal::UniverseDomainOption>("test-ud-b.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*outer, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-a.net"),
                               HasSubstr("test-ud-b.net"))));
  }

  // Empty UniverseDomainOption on impersonation credentials fails closed.
  {
    std::shared_ptr<Credentials> base =
        MakeAccessTokenCredentials("token", expiration);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail,
            Options{}.set<internal::UniverseDomainOption>(""));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }

  // Null base credentials fails closed.
  {
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(nullptr, kServiceAccountEmail);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("base_credentials cannot be null")));
  }
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountServiceAccountRejectsUniverseDomainMismatch) {
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // GDU service account JSON with non-default UniverseDomainOption fails
  // closed.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::shared_ptr<Credentials> base =
        MakeServiceAccountCredentials(MakeServiceAccountContents().dump());
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail,
            Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }

  // Non-default universe service account JSON with GDU
  // GOOGLE_CLOUD_UNIVERSE_DOMAIN fails closed.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                "googleapis.com");
    nlohmann::json non_default_contents = MakeServiceAccountContents();
    non_default_contents["universe_domain"] = "test-ud.net";
    std::shared_ptr<Credentials> base =
        MakeServiceAccountCredentials(non_default_contents.dump());
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(std::move(base),
                                                 kServiceAccountEmail);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
  }
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountComputeEngineRejectsUniverseDomainMismatch) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.net");
  // TODO(#16079): Remove conditional when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  // When RAB is enabled, Decorate() calls AllowedLocationsRequest() on the
  // base ComputeEngineCredentials, which queries MDS for the service account
  // metadata.
  auto metadata_client = []() {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request =
        AllOf(Property(&RestRequest::path,
                       "http://metadata.google.internal/"
                       "computeMetadata/v1/instance/service-accounts/default/"),
              Property(&RestRequest::headers,
                       Contains(Pair("metadata-flavor", Contains("Google")))));
    EXPECT_CALL(*client, Get(_, expected_request))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - GCE metadata"}));
    return client;
  }();
#endif

  auto mds_client = []() {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request =
        AllOf(Property(&RestRequest::path,
                       "http://metadata.google.internal/"
                       "computeMetadata/v1/universe/universe-domain"),
              Property(&RestRequest::headers,
                       Contains(Pair("metadata-flavor", Contains("Google")))));
    EXPECT_CALL(*client, Get(_, expected_request)).WillOnce([] {
      auto response = std::make_unique<MockRestResponse>();
      EXPECT_CALL(*response, StatusCode)
          .WillRepeatedly(Return(HttpStatusCode::kNotFound));
      return std::unique_ptr<RestResponse>(std::move(response));
    });
    return client;
  }();

  MockClientFactory client_factory;
  // Neither MDS token retrieval nor IAM Credentials POST may be invoked after
  // universe domain mismatch detection.
  EXPECT_CALL(client_factory, Call)
  // TODO(#16079): Remove conditional when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
      .WillOnce(Return(ByMove(std::move(metadata_client))))
#endif
      .WillOnce(Return(ByMove(std::move(mds_client))));

  std::shared_ptr<Credentials> impersonated =
      MakeImpersonateServiceAccountCredentials(MakeComputeEngineCredentials(),
                                               kServiceAccountEmail);
  std::shared_ptr<oauth2_internal::Credentials> mapped =
      MapCredentials(*impersonated, client_factory.AsStdFunction());
  EXPECT_THAT(
      mapped->GetToken(std::chrono::system_clock::now()),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Universe domain mismatch"),
                     HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
}

nlohmann::json MakeExternalAccountContents(std::string const& universe_domain) {
  nlohmann::json json = {
      {"type", "external_account"},
      {"audience", "test-audience"},
      {"subject_token_type", "test-subject-token-type"},
      {"token_url", "https://sts.example.com/"},
      {"credential_source",
       nlohmann::json{{"url", "https://test-only-oidc.example.com/"}}},
  };
  if (!universe_domain.empty()) json["universe_domain"] = universe_domain;
  return json;
}

nlohmann::json MakeAuthorizedUserContents(std::string const& universe_domain) {
  nlohmann::json json = {
      {"client_id", "a-client-id.example.com"},
      {"client_secret", "a-123456ABCDEF"},
      {"refresh_token", "1/THETOKEN"},
      {"token_uri", "https://oauth2.example.com/token"},
      {"type", "authorized_user"},
  };
  if (!universe_domain.empty()) json["universe_domain"] = universe_domain;
  return json;
}

TEST(UnifiedRestCredentialsTest, ConflictingUniverseDomainOptionsFailClosed) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  Options const cred_opts =
      Options{}.set<internal::UniverseDomainOption>("test-ud-a.net");
  Options const caller_opts =
      Options{}.set<internal::UniverseDomainOption>("test-ud-b.net");
  auto expect_mismatch = [&](Credentials const& creds, Options const& caller) {
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(creds, client_factory.AsStdFunction(), caller);
    EXPECT_THAT(mapped->universe_domain(),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-a.net"),
                               HasSubstr("test-ud-b.net"))));
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-a.net"),
                               HasSubstr("test-ud-b.net"))));
  };

  // GoogleDefaultCredentialsConfig
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    ScopedTempFile const sa_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(sa_file.path, sa_json.dump());
    expect_mismatch(*MakeGoogleDefaultCredentials(cred_opts), caller_opts);
  }

  // ServiceAccountConfig (JSON and file)
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    expect_mismatch(*MakeServiceAccountCredentials(sa_json.dump(), cred_opts),
                    caller_opts);

    ScopedTempFile const sa_file(TempKeyFileName());
    std::ofstream(sa_file.path) << sa_json.dump();
    expect_mismatch(
        *MakeServiceAccountCredentialsFromFile(sa_file.path, cred_opts),
        caller_opts);
  }

  // ExternalAccountConfig
  expect_mismatch(
      *MakeExternalAccountCredentials(
          MakeExternalAccountContents("test-ud-b.net").dump(), cred_opts),
      caller_opts);

  // ComputeEngineCredentialsConfig
  expect_mismatch(*MakeComputeEngineCredentials(cred_opts), caller_opts);

  // AuthorizedUserConfig
  expect_mismatch(
      *internal::MakeUserAccountCredentials(
          MakeAuthorizedUserContents("test-ud-b.net").dump(), cred_opts),
      caller_opts);

  // ImpersonateServiceAccountConfig with base credentials carrying conflicting
  // UniverseDomainOption (REST vs. gRPC parity).
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    std::shared_ptr<Credentials> base =
        MakeServiceAccountCredentials(sa_json.dump(), cred_opts);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail, caller_opts);
    expect_mismatch(*impersonated, Options{});
  }
  {
    std::shared_ptr<Credentials> base = MakeExternalAccountCredentials(
        MakeExternalAccountContents("test-ud-b.net").dump(), cred_opts);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail, caller_opts);
    expect_mismatch(*impersonated, Options{});
  }
  {
    std::shared_ptr<Credentials> base = MakeComputeEngineCredentials(cred_opts);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail, caller_opts);
    expect_mismatch(*impersonated, Options{});
  }
  {
    std::shared_ptr<Credentials> base = internal::MakeUserAccountCredentials(
        MakeAuthorizedUserContents("test-ud-b.net").dump(), cred_opts);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail, caller_opts);
    expect_mismatch(*impersonated, Options{});
  }
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    ScopedTempFile const sa_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(sa_file.path, sa_json.dump());
    std::shared_ptr<Credentials> base = MakeGoogleDefaultCredentials(cred_opts);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail, caller_opts);
    expect_mismatch(*impersonated, Options{});
  }
}

TEST(UnifiedRestCredentialsTest, EmptyUniverseDomainOptionFailsClosed) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  std::chrono::system_clock::time_point const expiration =
      now + std::chrono::hours(1);

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  Options const empty_ud = Options{}.set<internal::UniverseDomainOption>("");
  auto expect_empty_error = [&](Credentials const& creds,
                                Options const& caller) {
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(creds, client_factory.AsStdFunction(), caller);
    EXPECT_THAT(
        mapped->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
    EXPECT_THAT(mapped->GetToken(now), StatusIs(StatusCode::kInvalidArgument,
                                                HasSubstr("cannot be empty")));
  };

  // GoogleDefaultCredentialsConfig
  {
    ScopedTempFile const sa_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(sa_file.path, MakeServiceAccountContents().dump());
    expect_empty_error(*MakeGoogleDefaultCredentials(empty_ud), Options{});
    expect_empty_error(*MakeGoogleDefaultCredentials(), empty_ud);
  }

  // ServiceAccountConfig (JSON and file)
  {
    std::string const sa_json = MakeServiceAccountContents().dump();
    expect_empty_error(*MakeServiceAccountCredentials(sa_json, empty_ud),
                       Options{});
    expect_empty_error(*MakeServiceAccountCredentials(sa_json), empty_ud);

    ScopedTempFile const sa_file(TempKeyFileName());
    std::ofstream(sa_file.path) << sa_json;
    expect_empty_error(
        *MakeServiceAccountCredentialsFromFile(sa_file.path, empty_ud),
        Options{});
    expect_empty_error(*MakeServiceAccountCredentialsFromFile(sa_file.path),
                       empty_ud);
  }

  // ExternalAccountConfig
  {
    std::string const ea_json = MakeExternalAccountContents("").dump();
    expect_empty_error(*MakeExternalAccountCredentials(ea_json, empty_ud),
                       Options{});
    expect_empty_error(*MakeExternalAccountCredentials(ea_json), empty_ud);
  }

  // ComputeEngineCredentialsConfig
  expect_empty_error(*MakeComputeEngineCredentials(empty_ud), Options{});
  expect_empty_error(*MakeComputeEngineCredentials(), empty_ud);

  // AuthorizedUserConfig
  {
    std::string const au_json = MakeAuthorizedUserContents("").dump();
    expect_empty_error(*internal::MakeUserAccountCredentials(au_json, empty_ud),
                       Options{});
    expect_empty_error(*internal::MakeUserAccountCredentials(au_json),
                       empty_ud);
  }

  // AccessTokenConfig
  expect_empty_error(*MakeAccessTokenCredentials("token", expiration, empty_ud),
                     Options{});
  expect_empty_error(*MakeAccessTokenCredentials("token", expiration),
                     empty_ud);

  // ImpersonateServiceAccountConfig
  {
    std::shared_ptr<Credentials> base =
        MakeAccessTokenCredentials("token", expiration);
    expect_empty_error(*MakeImpersonateServiceAccountCredentials(
                           base, kServiceAccountEmail, empty_ud),
                       Options{});
    expect_empty_error(
        *MakeImpersonateServiceAccountCredentials(base, kServiceAccountEmail),
        empty_ud);
  }
}

TEST(UnifiedRestCredentialsTest,
     UniverseDomainEnvVarOverridesConflictingOptions) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  Options const cred_opts =
      Options{}.set<internal::UniverseDomainOption>("test-ud-a.net");
  Options const caller_opts =
      Options{}.set<internal::UniverseDomainOption>("test-ud-b.net");

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // ServiceAccountConfig
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "env-ud.net";
    std::shared_ptr<Credentials> creds =
        MakeServiceAccountCredentials(sa_json.dump(), cred_opts);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, client_factory.AsStdFunction(), caller_opts);
    EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds(Eq("env-ud.net")));
  }

  // GoogleDefaultCredentialsConfig
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "env-ud.net";
    ScopedTempFile const sa_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(sa_file.path, sa_json.dump());
    std::shared_ptr<Credentials> creds =
        MakeGoogleDefaultCredentials(cred_opts);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, client_factory.AsStdFunction(), caller_opts);
    EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds(Eq("env-ud.net")));
  }

  // ExternalAccountConfig
  {
    std::shared_ptr<Credentials> creds = MakeExternalAccountCredentials(
        MakeExternalAccountContents("env-ud.net").dump(), cred_opts);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, client_factory.AsStdFunction(), caller_opts);
    EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds(Eq("env-ud.net")));
  }

  // AuthorizedUserConfig
  {
    std::shared_ptr<Credentials> creds = internal::MakeUserAccountCredentials(
        MakeAuthorizedUserContents("env-ud.net").dump(), cred_opts);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, client_factory.AsStdFunction(), caller_opts);
    EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds(Eq("env-ud.net")));
  }

  // ImpersonateServiceAccountConfig
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "env-ud.net";
    std::shared_ptr<Credentials> base =
        MakeServiceAccountCredentials(sa_json.dump(), cred_opts);
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(
            std::move(base), kServiceAccountEmail, cred_opts);
    std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
        *impersonated, client_factory.AsStdFunction(), caller_opts);
    EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds(Eq("env-ud.net")));
  }

  // ComputeEngineCredentialsConfig
  {
    // TODO(#16079): Remove conditional when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
    auto metadata_client = []() {
      auto client = std::make_unique<MockRestClient>();
      auto expected_request = AllOf(
          Property(&RestRequest::path,
                   "http://metadata.google.internal/"
                   "computeMetadata/v1/instance/service-accounts/default/"),
          Property(&RestRequest::headers,
                   Contains(Pair("metadata-flavor", Contains("Google")))));
      EXPECT_CALL(*client, Get(_, expected_request))
          .WillOnce(Return(
              Status{StatusCode::kPermissionDenied, "uh-oh - GCE metadata"}));
      return client;
    }();
#endif
    auto mds_client = []() {
      auto client = std::make_unique<MockRestClient>();
      auto expected_request = AllOf(
          Property(&RestRequest::path,
                   "http://metadata.google.internal/"
                   "computeMetadata/v1/universe/universe-domain"),
          Property(&RestRequest::headers,
                   Contains(Pair("metadata-flavor", Contains("Google")))));
      EXPECT_CALL(*client, Get(_, expected_request)).WillOnce([] {
        return MakeMockResponse("env-ud.net");
      });
      return client;
    }();

    MockClientFactory mds_client_factory;
    EXPECT_CALL(mds_client_factory, Call)
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
        .WillOnce(Return(ByMove(std::move(metadata_client))))
#endif
        .WillOnce(Return(ByMove(std::move(mds_client))));

    std::shared_ptr<Credentials> creds =
        MakeComputeEngineCredentials(cred_opts);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, mds_client_factory.AsStdFunction(), caller_opts);
    EXPECT_THAT(mapped->universe_domain(), IsOkAndHolds(Eq("env-ud.net")));
  }
}

TEST(UnifiedRestCredentialsTest, AccessTokenEnvVarTimingParityWithGrpc) {
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  std::chrono::system_clock::time_point const expiration =
      now + std::chrono::hours(1);

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // GDU access token created before GOOGLE_CLOUD_UNIVERSE_DOMAIN is set must
  // not adopt the later env var at MapCredentials() time.
  {
    std::shared_ptr<Credentials> creds;
    {
      ScopedEnvironment const unset_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                        std::nullopt);
      creds = MakeAccessTokenCredentials("gdu-token", expiration);
    }
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "test-ud.net");
    std::shared_ptr<oauth2_internal::Credentials> mapped_direct =
        MapCredentials(*creds, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped_direct->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(mapped_direct->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));

    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(creds, kServiceAccountEmail);
    std::shared_ptr<oauth2_internal::Credentials> mapped_impersonated =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped_impersonated->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(
        mapped_impersonated->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }

  // Non-default universe access token created under one
  // GOOGLE_CLOUD_UNIVERSE_DOMAIN must fail closed if the env var is switched
  // to another universe before MapCredentials() time.
  {
    std::shared_ptr<Credentials> creds;
    {
      ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "test-ud.net");
      creds = MakeAccessTokenCredentials("test-ud-token", expiration);
    }
    ScopedEnvironment const other_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                      "other-ud.net");
    std::shared_ptr<oauth2_internal::Credentials> mapped_direct =
        MapCredentials(*creds, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped_direct->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("other-ud.net"))));
    EXPECT_THAT(mapped_direct->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));

    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(creds, kServiceAccountEmail);
    std::shared_ptr<oauth2_internal::Credentials> mapped_impersonated =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(
        mapped_impersonated->universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("other-ud.net"))));
    EXPECT_THAT(
        mapped_impersonated->GetToken(now),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("other-ud.net"))));
  }

  // Non-default universe access token retains its captured universe domain
  // when env var is either unchanged or later unset.
  {
    std::shared_ptr<Credentials> creds;
    {
      ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "test-ud.net");
      creds = MakeAccessTokenCredentials("test-ud-token", expiration);
      std::shared_ptr<oauth2_internal::Credentials> mapped_same_env =
          MapCredentials(*creds, client_factory.AsStdFunction());
      EXPECT_THAT(mapped_same_env->universe_domain(),
                  IsOkAndHolds(Eq("test-ud.net")));
    }
    ScopedEnvironment const unset_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                      std::nullopt);
    std::shared_ptr<oauth2_internal::Credentials> mapped_unset_env =
        MapCredentials(*creds, client_factory.AsStdFunction());
    EXPECT_THAT(mapped_unset_env->universe_domain(),
                IsOkAndHolds(Eq("test-ud.net")));
  }
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountComputeEngineBaseOptionMismatchFailsClosed) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  // TODO(#16079): Remove conditional when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  auto metadata_client = []() {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request =
        AllOf(Property(&RestRequest::path,
                       "http://metadata.google.internal/"
                       "computeMetadata/v1/instance/service-accounts/default/"),
              Property(&RestRequest::headers,
                       Contains(Pair("metadata-flavor", Contains("Google")))));
    EXPECT_CALL(*client, Get(_, expected_request))
        .WillOnce(Return(
            Status{StatusCode::kPermissionDenied, "uh-oh - GCE metadata"}));
    return client;
  }();
#endif

  auto mds_client = []() {
    auto client = std::make_unique<MockRestClient>();
    auto expected_request =
        AllOf(Property(&RestRequest::path,
                       "http://metadata.google.internal/"
                       "computeMetadata/v1/universe/universe-domain"),
              Property(&RestRequest::headers,
                       Contains(Pair("metadata-flavor", Contains("Google")))));
    EXPECT_CALL(*client, Get(_, expected_request)).WillOnce([] {
      return MakeMockResponse("test-ud-b.net");
    });
    return client;
  }();

  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
      .WillOnce(Return(ByMove(std::move(metadata_client))))
#endif
      .WillOnce(Return(ByMove(std::move(mds_client))));

  std::shared_ptr<Credentials> base = MakeComputeEngineCredentials(
      Options{}.set<internal::UniverseDomainOption>("test-ud-a.net"));
  std::shared_ptr<Credentials> impersonated =
      MakeImpersonateServiceAccountCredentials(std::move(base),
                                               kServiceAccountEmail);
  std::shared_ptr<oauth2_internal::Credentials> mapped =
      MapCredentials(*impersonated, client_factory.AsStdFunction());
  EXPECT_THAT(
      mapped->universe_domain(),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Universe domain mismatch"),
                     HasSubstr("test-ud-b.net"), HasSubstr("test-ud-a.net"))));
  EXPECT_THAT(
      mapped->GetToken(std::chrono::system_clock::now()),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Universe domain mismatch"),
                     HasSubstr("test-ud-b.net"), HasSubstr("test-ud-a.net"))));
}

TEST(UnifiedRestCredentialsTest,
     JsonCredentialsRejectConfiguredUniverseDomainMismatch) {
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  Options const ud_a_opts =
      Options{}.set<internal::UniverseDomainOption>("test-ud-a.net");

  auto expect_mismatch = [&](Credentials const& creds, Options const& caller,
                             std::string const& expected_a,
                             std::string const& expected_b) {
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(creds, client_factory.AsStdFunction(), caller);
    EXPECT_THAT(mapped->universe_domain(),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr(expected_a), HasSubstr(expected_b))));
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr(expected_a), HasSubstr(expected_b))));
  };

  // ServiceAccountConfig (self-signed JWT JSON): mismatched cred option,
  // caller option, and GOOGLE_CLOUD_UNIVERSE_DOMAIN env var.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    expect_mismatch(*MakeServiceAccountCredentials(sa_json.dump(), ud_a_opts),
                    Options{}, "test-ud-b.net", "test-ud-a.net");
    expect_mismatch(*MakeServiceAccountCredentials(sa_json.dump()), ud_a_opts,
                    "test-ud-b.net", "test-ud-a.net");
    expect_mismatch(
        *MakeServiceAccountCredentials(MakeServiceAccountContents().dump()),
        ud_a_opts, "googleapis.com", "test-ud-a.net");
  }
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                "test-ud-a.net");
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    expect_mismatch(*MakeServiceAccountCredentials(sa_json.dump()), Options{},
                    "test-ud-b.net", "test-ud-a.net");
  }

  // ExternalAccountConfig: mismatched cred option, caller option, and env var.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::string const ea_json =
        MakeExternalAccountContents("test-ud-b.net").dump();
    expect_mismatch(*MakeExternalAccountCredentials(ea_json, ud_a_opts),
                    Options{}, "test-ud-b.net", "test-ud-a.net");
    expect_mismatch(*MakeExternalAccountCredentials(ea_json), ud_a_opts,
                    "test-ud-b.net", "test-ud-a.net");
  }
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                "test-ud-a.net");
    expect_mismatch(*MakeExternalAccountCredentials(
                        MakeExternalAccountContents("test-ud-b.net").dump()),
                    Options{}, "test-ud-b.net", "test-ud-a.net");
  }

  // AuthorizedUserConfig: mismatched cred option, caller option, and env var.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    std::string const au_json =
        MakeAuthorizedUserContents("test-ud-b.net").dump();
    expect_mismatch(*internal::MakeUserAccountCredentials(au_json, ud_a_opts),
                    Options{}, "test-ud-b.net", "test-ud-a.net");
    expect_mismatch(*internal::MakeUserAccountCredentials(au_json), ud_a_opts,
                    "test-ud-b.net", "test-ud-a.net");
  }
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                "test-ud-a.net");
    expect_mismatch(*internal::MakeUserAccountCredentials(
                        MakeAuthorizedUserContents("test-ud-b.net").dump()),
                    Options{}, "test-ud-b.net", "test-ud-a.net");
  }

  // JSON GoogleDefaultCredentialsConfig (SA, ExternalAccount, AuthorizedUser,
  // and impersonated_service_account ADC): mismatched cred/caller option & env.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    ScopedTempFile const sa_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(sa_file.path, sa_json.dump());
    expect_mismatch(*MakeGoogleDefaultCredentials(ud_a_opts), Options{},
                    "test-ud-b.net", "test-ud-a.net");
    expect_mismatch(*MakeGoogleDefaultCredentials(), ud_a_opts, "test-ud-b.net",
                    "test-ud-a.net");
  }
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                "test-ud-a.net");
    ScopedTempFile const ea_file(TempKeyFileName());
    ScopedEnvironment const adc_env = SetUpAdcFile(
        ea_file.path, MakeExternalAccountContents("test-ud-b.net").dump());
    expect_mismatch(*MakeGoogleDefaultCredentials(), Options{}, "test-ud-b.net",
                    "test-ud-a.net");
  }
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    ScopedTempFile const au_file(TempKeyFileName());
    ScopedEnvironment const adc_env = SetUpAdcFile(
        au_file.path, MakeAuthorizedUserContents("test-ud-b.net").dump());
    expect_mismatch(*MakeGoogleDefaultCredentials(ud_a_opts), Options{},
                    "test-ud-b.net", "test-ud-a.net");
  }
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    nlohmann::json imp_adc = {
        {"type", "impersonated_service_account"},
        {"universe_domain", "test-ud-b.net"},
        {"service_account_impersonation_url",
         absl::StrCat("https://iamcredentials.test-ud-b.net/v1/projects/-/"
                      "serviceAccounts/",
                      kServiceAccountEmail, ":generateAccessToken")},
        {"source_credentials", MakeServiceAccountContents()},
    };
    ScopedTempFile const imp_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(imp_file.path, imp_adc.dump());
    expect_mismatch(*MakeGoogleDefaultCredentials(ud_a_opts), Options{},
                    "test-ud-b.net", "test-ud-a.net");
  }
}

TEST(UnifiedRestCredentialsTest,
     ImpersonateServiceAccountJsonBaseOptionMismatchFailsClosed) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  MockClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  Options const base_opts =
      Options{}.set<internal::UniverseDomainOption>("test-ud-a.net");

  auto expect_impersonation_fails = [&](std::shared_ptr<Credentials> base) {
    std::shared_ptr<Credentials> impersonated =
        MakeImpersonateServiceAccountCredentials(std::move(base),
                                                 kServiceAccountEmail);
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*impersonated, client_factory.AsStdFunction());
    EXPECT_THAT(mapped->universe_domain(),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-b.net"),
                               HasSubstr("test-ud-a.net"))));
    EXPECT_THAT(mapped->GetToken(now),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-b.net"),
                               HasSubstr("test-ud-a.net"))));
  };

  // ServiceAccount base with single-sided conflicting UniverseDomainOption.
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    expect_impersonation_fails(
        MakeServiceAccountCredentials(sa_json.dump(), base_opts));
  }

  // ExternalAccount base with single-sided conflicting UniverseDomainOption.
  expect_impersonation_fails(MakeExternalAccountCredentials(
      MakeExternalAccountContents("test-ud-b.net").dump(), base_opts));

  // AuthorizedUser base with single-sided conflicting UniverseDomainOption.
  expect_impersonation_fails(internal::MakeUserAccountCredentials(
      MakeAuthorizedUserContents("test-ud-b.net").dump(), base_opts));

  // JSON ADC base with single-sided conflicting UniverseDomainOption.
  {
    nlohmann::json sa_json = MakeServiceAccountContents();
    sa_json["universe_domain"] = "test-ud-b.net";
    ScopedTempFile const sa_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(sa_file.path, sa_json.dump());
    expect_impersonation_fails(MakeGoogleDefaultCredentials(base_opts));
  }
}

TEST(UnifiedRestCredentialsTest,
     MapCredentialsStripsUnifiedCredentialsOptionForDefaultRestClient) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  std::shared_ptr<Credentials> error_creds = internal::MakeErrorCredentials(
      internal::FailedPreconditionError("leaked UnifiedCredentialsOption"));

  // AuthorizedUserCredentials does not strip UnifiedCredentialsOption itself,
  // so using the 2-argument MapCredentials() overload with an unroutable
  // non-URL token_uri verifies that MapCredentials()'s default
  // HttpClientFactory strips UnifiedCredentialsOption before calling
  // MakeDefaultRestClient().
  {
    nlohmann::json au_json = MakeAuthorizedUserContents("");
    au_json["token_uri"] = "not-a-valid-url";
    std::shared_ptr<Credentials> creds = internal::MakeUserAccountCredentials(
        au_json.dump(), Options{}.set<UnifiedCredentialsOption>(error_creds));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, Options{});
    // If UnifiedCredentialsOption were not stripped, CurlRestClient would fail
    // with kFailedPrecondition ("leaked UnifiedCredentialsOption") before
    // libcurl parses the URL and returns CURLE_URL_MALFORMAT (kUnknown).
    EXPECT_THAT(mapped->GetToken(now), StatusIs(StatusCode::kUnknown));
  }

  // Same check when the leaked UnifiedCredentialsOption holds non-default
  // universe credentials that would otherwise trigger CurlRestClient's
  // default-GDU mismatch check (kInvalidArgument).
  {
    nlohmann::json au_json = MakeAuthorizedUserContents("");
    au_json["token_uri"] = "not-a-valid-url";
    std::shared_ptr<Credentials> non_default_token = MakeAccessTokenCredentials(
        "tok", now + std::chrono::hours(1),
        Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<Credentials> creds = internal::MakeUserAccountCredentials(
        au_json.dump(),
        Options{}.set<UnifiedCredentialsOption>(std::move(non_default_token)));
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, Options{});
    EXPECT_THAT(mapped->GetToken(now), StatusIs(StatusCode::kUnknown));
  }

  // Call-time options with UnifiedCredentialsOption passed to the 2-argument
  // MapCredentials() overload for ComputeEngineCredentials (as in
  // AddUniverseDomainOption()) must also not leak into the internal REST
  // client.
  {
    ScopedEnvironment const gce_host(internal::GceMetadataHostnameEnvVar(),
                                     "invalid host");
    Options const opts = Options{}.set<UnifiedCredentialsOption>(error_creds);
    std::shared_ptr<Credentials> creds = MakeComputeEngineCredentials();
    std::shared_ptr<oauth2_internal::Credentials> mapped =
        MapCredentials(*creds, opts);
    EXPECT_THAT(mapped->universe_domain(opts), StatusIs(StatusCode::kUnknown));
  }
}

class CountingCredentials : public oauth2_internal::Credentials {
 public:
  CountingCredentials(std::shared_ptr<oauth2_internal::Credentials> impl,
                      int* get_token_calls,
                      std::vector<StatusCode>* observed_codes = nullptr)
      : impl_(std::move(impl)),
        get_token_calls_(get_token_calls),
        observed_codes_(observed_codes) {}

  StatusOr<AccessToken> GetToken(
      std::chrono::system_clock::time_point tp) override {
    ++(*get_token_calls_);
    StatusOr<AccessToken> result = impl_->GetToken(tp);
    if (observed_codes_ != nullptr) {
      observed_codes_->push_back(result.status().code());
    }
    return result;
  }

  StatusOr<std::string> universe_domain() const override {
    return impl_->universe_domain();
  }

  StatusOr<std::string> universe_domain(Options const& options) const override {
    return impl_->universe_domain(options);
  }

  StatusOr<std::string> project_id() const override {
    return impl_->project_id();
  }

  StatusOr<std::string> project_id(Options const& options) const override {
    return impl_->project_id(options);
  }

  AllowedLocationsRequestType AllowedLocationsRequest() const override {
    return impl_->AllowedLocationsRequest();
  }

 private:
  std::shared_ptr<oauth2_internal::Credentials> impl_;
  int* get_token_calls_;
  std::vector<StatusCode>* observed_codes_;
};

oauth2_internal::HttpClientFactory MakeTokenHttpFactory(
    int* http_calls, bool const* fail_refresh = nullptr) {
  return [http_calls,
          fail_refresh](Options const& opts) -> std::unique_ptr<RestClient> {
    EXPECT_FALSE(
        opts.has<oauth2_internal::RefreshCredentialsDecoratorOption>());
    auto mock_client = std::make_unique<MockRestClient>();
    EXPECT_CALL(
        *mock_client,
        Post(_, _,
             A<std::vector<std::pair<std::string, std::string>> const&>()))
        .WillRepeatedly(
            [http_calls, fail_refresh](
                auto&, auto const&,
                auto const&) -> StatusOr<std::unique_ptr<RestResponse>> {
              ++(*http_calls);
              if (fail_refresh != nullptr && *fail_refresh) {
                return internal::UnavailableError("refresh failed",
                                                  GCP_ERROR_INFO());
              }
              nlohmann::json const body = {
                  {"access_token", "token-" + std::to_string(*http_calls)},
                  {"expires_in",
                   oauth2_internal::GoogleOAuthAccessTokenLifetime().count()},
                  {"token_type", "Bearer"},
              };
              return MakeMockResponse(body.dump());
            });
    return mock_client;
  };
}

oauth2_internal::HttpClientFactory MakeCheckingHttpFactory(int* factory_calls) {
  return [factory_calls](Options const& opts) -> std::unique_ptr<RestClient> {
    ++(*factory_calls);
    EXPECT_FALSE(
        opts.has<oauth2_internal::RefreshCredentialsDecoratorOption>());
    auto mock_client = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock_client, Get)
        .Times(::testing::AtLeast(0))
        .WillRepeatedly([](auto&, auto const&) {
          return StatusOr<std::unique_ptr<RestResponse>>(
              internal::PermissionDeniedError("mock get", GCP_ERROR_INFO()));
        });
    EXPECT_CALL(
        *mock_client,
        Post(_, _,
             A<std::vector<std::pair<std::string, std::string>> const&>()))
        .Times(::testing::AtLeast(0))
        .WillRepeatedly([](auto&, auto const&, auto const&) {
          return StatusOr<std::unique_ptr<RestResponse>>(
              internal::PermissionDeniedError("mock form post",
                                              GCP_ERROR_INFO()));
        });
    EXPECT_CALL(*mock_client,
                Post(_, _, A<std::vector<absl::Span<char const>> const&>()))
        .Times(::testing::AtLeast(0))
        .WillRepeatedly([](auto&, auto const&, auto const&) {
          return StatusOr<std::unique_ptr<RestResponse>>(
              internal::PermissionDeniedError("mock payload post",
                                              GCP_ERROR_INFO()));
        });
    return mock_client;
  };
}

TEST(UnifiedRestCredentialsTest,
     RefreshCredentialsDecoratorSitsBelowCachedCredentials) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  int decorate_calls = 0;
  int get_token_calls = 0;
  int http_calls = 0;
  bool fail_refresh = false;
  std::vector<StatusCode> observed_codes;
  Options const caller_opts =
      Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
          [&](std::shared_ptr<oauth2_internal::Credentials> impl) {
            ++decorate_calls;
            return std::shared_ptr<oauth2_internal::Credentials>(
                std::make_shared<CountingCredentials>(
                    std::move(impl), &get_token_calls, &observed_codes));
          });
  std::shared_ptr<Credentials> creds = internal::MakeUserAccountCredentials(
      MakeAuthorizedUserContents("").dump());
  std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
      *creds, MakeTokenHttpFactory(&http_calls, &fail_refresh), caller_opts);
  EXPECT_EQ(decorate_calls, 1);

  StatusOr<AccessToken> first = mapped->GetToken(now);
  ASSERT_STATUS_OK(first);
  EXPECT_EQ(first->token, "token-1");
  EXPECT_EQ(get_token_calls, 1);
  EXPECT_EQ(http_calls, 1);
  EXPECT_THAT(observed_codes, ::testing::ElementsAre(StatusCode::kOk));

  StatusOr<AccessToken> cached =
      mapped->GetToken(now + std::chrono::minutes(1));
  ASSERT_STATUS_OK(cached);
  EXPECT_EQ(cached->token, "token-1");
  EXPECT_EQ(get_token_calls, 1);
  EXPECT_EQ(http_calls, 1);
  EXPECT_THAT(observed_codes, ::testing::ElementsAre(StatusCode::kOk));

  // Inside the soft-expiry window, a failed refresh is still observed by the
  // decorator even though `CachedCredentials` returns the still-unexpired
  // token.
  fail_refresh = true;
  std::chrono::system_clock::time_point const soft_expiry_tp =
      now + oauth2_internal::GoogleOAuthAccessTokenLifetime() -
      oauth2_internal::GoogleOAuthAccessTokenExpirationSlack() +
      std::chrono::seconds(1);
  StatusOr<AccessToken> soft_expiry_fallback = mapped->GetToken(soft_expiry_tp);
  ASSERT_STATUS_OK(soft_expiry_fallback);
  EXPECT_EQ(soft_expiry_fallback->token, "token-1");
  EXPECT_EQ(get_token_calls, 2);
  EXPECT_EQ(http_calls, 2);
  EXPECT_THAT(observed_codes, ::testing::ElementsAre(StatusCode::kOk,
                                                     StatusCode::kUnavailable));

  fail_refresh = false;
  StatusOr<AccessToken> refreshed =
      mapped->GetToken(now + std::chrono::hours(2));
  ASSERT_STATUS_OK(refreshed);
  EXPECT_EQ(refreshed->token, "token-3");
  EXPECT_EQ(get_token_calls, 3);
  EXPECT_EQ(http_calls, 3);
  EXPECT_THAT(observed_codes,
              ::testing::ElementsAre(StatusCode::kOk, StatusCode::kUnavailable,
                                     StatusCode::kOk));
}

TEST(UnifiedRestCredentialsTest,
     RefreshCredentialsDecoratorCallerOverridesConfigAndNullFallback) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  int cfg_calls = 0;
  int caller_calls = 0;
  Options const cfg_opts =
      Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
          [&](std::shared_ptr<oauth2_internal::Credentials> impl) {
            ++cfg_calls;
            return impl;
          });
  Options const caller_opts =
      Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
          [&](std::shared_ptr<oauth2_internal::Credentials> impl) {
            ++caller_calls;
            return impl;
          });
  std::shared_ptr<Credentials> creds = internal::MakeUserAccountCredentials(
      MakeAuthorizedUserContents("").dump(), cfg_opts);

  int http_calls = 0;
  (void)MapCredentials(*creds, MakeTokenHttpFactory(&http_calls), Options{});
  EXPECT_EQ(cfg_calls, 1);
  EXPECT_EQ(caller_calls, 0);

  (void)MapCredentials(*creds, MakeTokenHttpFactory(&http_calls), caller_opts);
  EXPECT_EQ(cfg_calls, 1);
  EXPECT_EQ(caller_calls, 1);

  Options const suppress_opts =
      Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>({});
  (void)MapCredentials(*creds, MakeTokenHttpFactory(&http_calls),
                       suppress_opts);
  EXPECT_EQ(cfg_calls, 1);
  EXPECT_EQ(caller_calls, 1);

  // Returning null from the caller's decorator falls back safely to the
  // original credentials without invoking the credential-level decorator.
  Options const null_decorator_opts =
      Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
          [](std::shared_ptr<oauth2_internal::Credentials> const&) {
            return std::shared_ptr<oauth2_internal::Credentials>{};
          });
  std::shared_ptr<oauth2_internal::Credentials> mapped = MapCredentials(
      *creds, MakeTokenHttpFactory(&http_calls), null_decorator_opts);
  EXPECT_EQ(cfg_calls, 1);
  EXPECT_EQ(caller_calls, 1);
  StatusOr<AccessToken> token = mapped->GetToken(now);
  ASSERT_STATUS_OK(token);
  EXPECT_EQ(token->token, "token-1");
}

TEST(UnifiedRestCredentialsTest,
     RefreshCredentialsDecoratorAppliesAndStripsAcrossRefreshingTypes) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  auto verify_type = [&](std::string const& label,
                         std::function<std::shared_ptr<Credentials>(
                             Options)> const& make_creds) {
    for (bool const via_caller : {false, true}) {
      SCOPED_TRACE(label + (via_caller ? " (caller)" : " (cfg)"));
      int decorate_calls = 0;
      int factory_calls = 0;
      std::weak_ptr<int> weak_sentinel;
      std::shared_ptr<oauth2_internal::Credentials> mapped;
      {
        auto sentinel = std::make_shared<int>(7);
        weak_sentinel = sentinel;
        Options decorator_opts =
            Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
                [&decorate_calls, s = std::move(sentinel)](
                    std::shared_ptr<oauth2_internal::Credentials> impl) {
                  (void)s;
                  ++decorate_calls;
                  return impl;
                });
        Options cfg_opts;
        Options caller_opts;
        if (via_caller) {
          caller_opts = std::move(decorator_opts);
        } else {
          cfg_opts = std::move(decorator_opts);
        }
        std::shared_ptr<Credentials> creds = make_creds(std::move(cfg_opts));
        mapped = MapCredentials(*creds, MakeCheckingHttpFactory(&factory_calls),
                                caller_opts);
      }
      ASSERT_NE(mapped, nullptr);
      EXPECT_EQ(decorate_calls, 1);
      EXPECT_TRUE(weak_sentinel.expired());
      EXPECT_THAT(mapped->GetToken(now),
                  StatusIs(StatusCode::kPermissionDenied));
      EXPECT_GT(factory_calls, 0);
    }
  };

  verify_type("AuthorizedUser", [](Options opts) {
    return internal::MakeUserAccountCredentials(
        MakeAuthorizedUserContents("").dump(), std::move(opts));
  });
  verify_type("ComputeEngine", [](Options opts) {
    return MakeComputeEngineCredentials(std::move(opts));
  });
  verify_type("ServiceAccountJson", [](Options opts) {
    opts.set<oauth2_internal::DisableSelfSignedJWTOption>({});
    return MakeServiceAccountCredentials(MakeServiceAccountContents().dump(),
                                         std::move(opts));
  });
  {
    ScopedTempFile const sa_file(TempKeyFileName());
    std::ofstream(sa_file.path) << MakeServiceAccountContents().dump();
    verify_type("ServiceAccountFile", [&](Options opts) {
      opts.set<oauth2_internal::DisableSelfSignedJWTOption>({});
      return MakeServiceAccountCredentialsFromFile(sa_file.path,
                                                   std::move(opts));
    });
  }
  verify_type("ExternalAccount", [](Options opts) {
    return MakeExternalAccountCredentials(
        MakeExternalAccountContents("").dump(), std::move(opts));
  });
  // TODO(#16172): GDCH is not currently supported on Windows.
#ifndef _WIN32
  verify_type("GDCHServiceAccount", [](Options opts) {
    return MakeGDCHServiceAccountCredentials(
        MakeGDCHServiceAccountContents().dump(), "test-audience",
        std::move(opts));
  });
#endif
  verify_type("ImpersonateServiceAccount", [](Options opts) {
    return MakeImpersonateServiceAccountCredentials(
        MakeServiceAccountCredentials(MakeServiceAccountContents().dump()),
        "target@example.iam.gserviceaccount.com", std::move(opts));
  });
  {
    ScopedTempFile const adc_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(adc_file.path, MakeAuthorizedUserContents("").dump());
    verify_type("GoogleDefaultAuthorizedUserAdc", [](Options opts) {
      return MakeGoogleDefaultCredentials(std::move(opts));
    });
  }
  {
    nlohmann::json const imp_adc = {
        {"type", "impersonated_service_account"},
        {"service_account_impersonation_url",
         absl::StrCat("https://iamcredentials.googleapis.com/v1/projects/-/"
                      "serviceAccounts/",
                      kServiceAccountEmail, ":generateAccessToken")},
        {"source_credentials", MakeServiceAccountContents()},
    };
    ScopedTempFile const imp_file(TempKeyFileName());
    ScopedEnvironment const adc_env =
        SetUpAdcFile(imp_file.path, imp_adc.dump());
    verify_type("GoogleDefaultImpersonatedAdc", [](Options opts) {
      return MakeGoogleDefaultCredentials(std::move(opts));
    });
  }
}

TEST(UnifiedRestCredentialsTest,
     RefreshCredentialsDecoratorImpersonationSuppressesBaseDecorator) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  for (bool const suppress_outer : {false, true}) {
    SCOPED_TRACE(suppress_outer ? "suppress_outer" : "decorate_outer");
    int outer_calls = 0;
    int base_calls = 0;
    int factory_calls = 0;
    std::weak_ptr<int> weak_base_sentinel;
    std::shared_ptr<oauth2_internal::Credentials> mapped;
    {
      auto base_sentinel = std::make_shared<int>(11);
      weak_base_sentinel = base_sentinel;
      Options const base_opts =
          Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
              [&base_calls, s = std::move(base_sentinel)](
                  std::shared_ptr<oauth2_internal::Credentials> impl) {
                (void)s;
                ++base_calls;
                return impl;
              });
      std::shared_ptr<Credentials> base = MakeServiceAccountCredentials(
          MakeServiceAccountContents().dump(), base_opts);
      std::shared_ptr<Credentials> imp =
          MakeImpersonateServiceAccountCredentials(
              std::move(base), "target@example.iam.gserviceaccount.com");
      Options const caller_opts =
          suppress_outer
              ? Options{}
                    .set<oauth2_internal::RefreshCredentialsDecoratorOption>({})
              : Options{}
                    .set<oauth2_internal::RefreshCredentialsDecoratorOption>(
                        [&outer_calls](
                            std::shared_ptr<oauth2_internal::Credentials>
                                impl) {
                          ++outer_calls;
                          return impl;
                        });
      mapped = MapCredentials(*imp, MakeCheckingHttpFactory(&factory_calls),
                              caller_opts);
    }
    ASSERT_NE(mapped, nullptr);
    EXPECT_EQ(outer_calls, suppress_outer ? 0 : 1);
    EXPECT_EQ(base_calls, 0);
    EXPECT_TRUE(weak_base_sentinel.expired());
    EXPECT_THAT(mapped->GetToken(now), StatusIs(StatusCode::kPermissionDenied));
    EXPECT_GT(factory_calls, 0);
  }
}

TEST(UnifiedRestCredentialsTest,
     RefreshCredentialsDecoratorSkippedForNonRefreshingAndErrorCredentials) {
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  int decorate_calls = 0;
  Options const caller_opts =
      Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
          [&](std::shared_ptr<oauth2_internal::Credentials> impl) {
            ++decorate_calls;
            return impl;
          });
  auto noop_factory = [](Options const&) -> std::unique_ptr<RestClient> {
    return std::make_unique<MockRestClient>();
  };
  (void)MapCredentials(*MakeInsecureCredentials(), noop_factory, caller_opts);
  (void)MapCredentials(*MakeApiKeyCredentials("test-key"), noop_factory,
                       caller_opts);
  std::weak_ptr<int> access_token_sentinel;
  std::shared_ptr<oauth2_internal::Credentials> mapped_access_token;
  {
    auto sentinel = std::make_shared<int>(7);
    access_token_sentinel = sentinel;
    Options const cfg_opts =
        Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
            [&decorate_calls, s = std::move(sentinel)](
                std::shared_ptr<oauth2_internal::Credentials> impl) {
              (void)s;
              ++decorate_calls;
              return impl;
            });
    std::shared_ptr<Credentials> access_token_creds =
        MakeAccessTokenCredentials("tok", now + std::chrono::hours(1),
                                   cfg_opts);
    mapped_access_token =
        MapCredentials(*access_token_creds, noop_factory, caller_opts);
  }
  ASSERT_NE(mapped_access_token, nullptr);
  EXPECT_TRUE(access_token_sentinel.expired());
  EXPECT_THAT(mapped_access_token->GetToken(now),
              IsOkAndHolds(AccessToken{"tok", now + std::chrono::hours(1)}));
  (void)MapCredentials(
      *internal::MakeErrorCredentials(internal::UnavailableError("err")),
      noop_factory, caller_opts);
  internal::ServiceAccountConfig const empty_sa(std::nullopt, std::nullopt,
                                                Options{});
  std::shared_ptr<oauth2_internal::Credentials> mapped_empty_sa =
      MapCredentials(empty_sa, noop_factory, caller_opts);
  EXPECT_THAT(mapped_empty_sa->GetToken(now), StatusIs(StatusCode::kInternal));
  EXPECT_EQ(decorate_calls, 0);
}

TEST(UnifiedRestCredentialsTest, DecorateNullCredentialsReturnsNull) {
  int decorate_calls = 0;
  Options const opts =
      Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
          [&](std::shared_ptr<oauth2_internal::Credentials> impl) {
            ++decorate_calls;
            return impl;
          });
  std::shared_ptr<oauth2_internal::Credentials> decorated =
      oauth2_internal::Decorate(nullptr, oauth2_internal::HttpClientFactory{},
                                opts);
  EXPECT_EQ(decorated, nullptr);
  EXPECT_EQ(decorate_calls, 0);
}

TEST(UnifiedRestCredentialsTest,
     DecorateUnsetsRefreshDecoratorForRegionalAccessBoundary) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  class RabCredentials : public oauth2_internal::Credentials {
   public:
    explicit RabCredentials(std::chrono::system_clock::time_point now)
        : now_(now) {}

    StatusOr<AccessToken> GetToken(
        std::chrono::system_clock::time_point) override {
      return AccessToken{"rab-tok", now_ + std::chrono::hours(1)};
    }

    StatusOr<std::string> universe_domain() const override {
      return std::string("googleapis.com");
    }

    StatusOr<std::string> universe_domain(Options const&) const override {
      return std::string("googleapis.com");
    }

    AllowedLocationsRequestType AllowedLocationsRequest() const override {
      return oauth2_internal::ServiceAccountAllowedLocationsRequest{
          "sa@example.com"};
    }

   private:
    std::chrono::system_clock::time_point now_;
  };

  for (bool const direct_rab : {false, true}) {
    SCOPED_TRACE(direct_rab ? "WithRegionalAccessBoundary" : "Decorate");
    int decorate_calls = 0;
    auto factory_done = std::make_shared<google::cloud::promise<bool>>();
    auto factory_notified = std::make_shared<std::atomic<bool>>(false);
    google::cloud::future<bool> factory_future = factory_done->get_future();
    std::weak_ptr<int> weak_sentinel;
    std::shared_ptr<oauth2_internal::Credentials> decorated;
    {
      auto sentinel = std::make_shared<int>(99);
      weak_sentinel = sentinel;
      Options const opts =
          Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
              [&decorate_calls, s = std::move(sentinel)](
                  std::shared_ptr<oauth2_internal::Credentials> impl) {
                (void)s;
                ++decorate_calls;
                return impl;
              });
      oauth2_internal::HttpClientFactory const rab_factory =
          [factory_done, factory_notified](Options const& factory_opts) {
            bool const has_decorator =
                factory_opts
                    .has<oauth2_internal::RefreshCredentialsDecoratorOption>();
            auto mock_client = std::make_unique<MockRestClient>();
            EXPECT_CALL(*mock_client, Get).WillOnce([](auto&, auto const&) {
              return MakeMockResponse(
                  R"({"locations":["us-central1"],"encodedLocations":"0x1"})");
            });
            if (!factory_notified->exchange(true)) {
              factory_done->set_value(has_decorator);
            }
            return std::unique_ptr<RestClient>(std::move(mock_client));
          };
      decorated =
          direct_rab
              ? oauth2_internal::WithRegionalAccessBoundary(
                    std::make_shared<RabCredentials>(now), rab_factory, opts)
              : oauth2_internal::Decorate(std::make_shared<RabCredentials>(now),
                                          rab_factory, opts);
    }
    ASSERT_NE(decorated, nullptr);
    EXPECT_EQ(decorate_calls, direct_rab ? 0 : 1);
    EXPECT_TRUE(weak_sentinel.expired());

    StatusOr<HttpHeader> const header =
        decorated->AllowedLocations(now, "https://storage.googleapis.com");
    ASSERT_STATUS_OK(header);
    ASSERT_EQ(factory_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);
    EXPECT_FALSE(factory_future.get());
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

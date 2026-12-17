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

#include "google/cloud/internal/oauth2_service_account_credentials.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/oauth2_credential_constants.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/internal/parse_service_account_p12_file.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/internal/sign_using_sha256.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/mock_http_payload.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/mock_rest_response.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/str_split.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <optional>
#include <random>
#include <utility>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::internal::Base64DecodeToBytes;
using ::google::cloud::internal::SignUsingSha256;
using ::google::cloud::internal::UrlsafeBase64Decode;
using ::google::cloud::rest_internal::RestRequest;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MakeMockHttpPayloadSuccess;
using ::google::cloud::testing_util::MockRestClient;
using ::google::cloud::testing_util::MockRestResponse;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::ByMove;
using ::testing::Contains;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::MatcherCast;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::Property;
using ::testing::Return;
using ::testing::VariantWith;

using MockHttpClientFactory =
    ::testing::MockFunction<std::unique_ptr<rest_internal::RestClient>(
        Options const&)>;

constexpr char kScopeForTest0[] =
    "https://www.googleapis.com/auth/devstorage.full_control";
constexpr char kScopeForTest1[] =
    "https://www.googleapis.com/auth/cloud-platform";
constexpr std::time_t kFixedJwtTimestamp = 1530060324;
constexpr char kGrantParamUnescaped[] =
    "urn:ietf:params:oauth:grant-type:jwt-bearer";
constexpr char kSubjectForGrant[] = "user@foo.bar";

auto constexpr kProjectId = "test-only-project-id";
auto constexpr kPrivateKeyId = "a1a111aa1111a11a11a11aa111a111a1a1111111";
// This is an invalidated private key. It was created using the Google Cloud
// Platform console, but then the key (and service account) were deleted.
auto constexpr kPrivateKey = R"""(-----BEGIN PRIVATE KEY-----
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
auto constexpr kClientEmail =
    "test-only-email@test-only-project-id.iam.gserviceaccount.com";
auto constexpr kClientId = "100000000000000000001";
auto constexpr kAuthUri = "https://accounts.google.com/o/oauth2/auth";
auto constexpr kTokenUri = "https://oauth2.googleapis.com/token";
auto constexpr kAuthProviderX509CerlUrl =
    "https://www.googleapis.com/oauth2/v1/certs";
auto constexpr kClientX509CertUrl =
    "https://www.googleapis.com/robot/v1/metadata/x509/"
    "foo-email%40foo-project.iam.gserviceaccount.com";

nlohmann::json TestContents() {
  return nlohmann::json{
      {"type", "service_account"},
      {"project_id", kProjectId},
      {"private_key_id", kPrivateKeyId},
      {"private_key", kPrivateKey},
      {"client_email", kClientEmail},
      {"client_id", kClientId},
      {"auth_uri", kAuthUri},
      {"token_uri", kTokenUri},
      {"auth_provider_x509_cert_url", kAuthProviderX509CerlUrl},
      {"client_x509_cert_url", kClientX509CertUrl},
  };
}

std::string MakeTestContents() { return TestContents().dump(); }

auto constexpr kUniverseDomain = "test-domain.net";
std::string MakeUniverseDomainTestContents() {
  auto json = TestContents();
  json["universe_domain"] = kUniverseDomain;
  return json.dump();
}

MATCHER_P(RequestServiceAccountEmailIs, email, "has service account email") {
  return email == arg.service_account_email;
}

void CheckInfoYieldsExpectedAssertion(ServiceAccountCredentialsInfo const& info,
                                      std::string const& assertion,
                                      std::time_t assertion_time) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const post_response = std::string{R"""({
      "token_type": "Type",
      "access_token": "access-token-value",
      "expires_in": 1234
  })"""};

  auto token_client = [=] {
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto mock = std::make_unique<MockRestClient>();
    auto expected_request = Property(&RestRequest::path, info.token_uri);
    auto expected_form_data = MatcherCast<FormDataType const&>(
        AllOf(Contains(Pair("assertion", assertion)),
              Contains(Pair("grant_type", kGrantParamUnescaped))));
    EXPECT_CALL(*mock, Post(_, expected_request, expected_form_data))
        .WillOnce([assertion, post_response]() {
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

  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call)
      .WillOnce(Return(ByMove(std::move(token_client))));

  auto const tp = std::chrono::system_clock::from_time_t(assertion_time);
  ServiceAccountCredentials credentials(info, Options{},
                                        mock_client_factory.AsStdFunction());
  // Calls Refresh to obtain the access token for our authorization header.
  auto token = credentials.GetToken(tp);
  ASSERT_STATUS_OK(token);
  EXPECT_EQ(token->token, "access-token-value");
  EXPECT_EQ(token->expiration, tp + std::chrono::seconds(1234));
  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  EXPECT_THAT(credentials.AllowedLocationsRequest(),
              VariantWith<ServiceAccountAllowedLocationsRequest>(
                  RequestServiceAccountEmailIs(kClientEmail)));
#else
  EXPECT_THAT(credentials.AllowedLocationsRequest(),
              VariantWith<std::monostate>(std::monostate()));
#endif
}

TEST(ServiceAccountCredentialsTest, ServiceAccountUseOAuth) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  EXPECT_FALSE(ServiceAccountUseOAuth(*info));

  {
    ScopedEnvironment disable_self_signed_jwt(
        "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", "1");
    EXPECT_TRUE(ServiceAccountUseOAuth(*info));
  }

  auto jwt_enabled_info = *info;
  jwt_enabled_info.enable_self_signed_jwt = true;
  EXPECT_FALSE(ServiceAccountUseOAuth(jwt_enabled_info));

  auto p12_info = *info;
  p12_info.private_key_id = "--unknown--";
  EXPECT_TRUE(ServiceAccountUseOAuth(p12_info));

  auto ud_info =
      ParseServiceAccountCredentials(MakeUniverseDomainTestContents(), "test");
  ASSERT_STATUS_OK(ud_info);
  EXPECT_FALSE(ServiceAccountUseOAuth(*ud_info));

  {
    ScopedEnvironment disable_self_signed_jwt(
        "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", "1");
    auto gdu_info = *ud_info;
    gdu_info.universe_domain = GoogleDefaultUniverseDomain();
    EXPECT_TRUE(ServiceAccountUseOAuth(gdu_info));
  }
}

TEST(ServiceAccountCredentialsTest, MakeSelfSignedJWT) {
  auto info =
      ParseServiceAccountCredentials(MakeUniverseDomainTestContents(), "test");
  ASSERT_STATUS_OK(info);
  auto const now = std::chrono::system_clock::now();
  auto actual = MakeSelfSignedJWT(*info, now);
  ASSERT_STATUS_OK(actual);

  std::vector<std::string> components = absl::StrSplit(*actual, '.');
  std::vector<std::string> decoded(components.size());
  std::transform(components.begin(), components.end(), decoded.begin(),
                 [](std::string const& e) {
                   auto v = UrlsafeBase64Decode(e).value();
                   return std::string{v.begin(), v.end()};
                 });
  ASSERT_THAT(3, decoded.size());
  auto const header = nlohmann::json::parse(decoded[0], nullptr);
  ASSERT_FALSE(header.is_null()) << "header=" << decoded[0];
  auto const payload = nlohmann::json::parse(decoded[1], nullptr);
  ASSERT_FALSE(payload.is_null()) << "payload=" << decoded[1];

  auto const expected_header = nlohmann::json{
      {"alg", "RS256"}, {"typ", "JWT"}, {"kid", info->private_key_id}};

  auto const iat =
      std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch());
  auto const exp = iat + std::chrono::hours(1);
  auto const expected_payload = nlohmann::json{
      {"iss", info->client_email},
      {"sub", info->client_email},
      {"iat", iat.count()},
      {"exp", exp.count()},
      {"scope", "https://www.googleapis.com/auth/cloud-platform"},
  };

  ASSERT_EQ(expected_header, header) << "header=" << header;
  ASSERT_EQ(expected_payload, payload) << "payload=" << payload;

  auto signature = internal::SignUsingSha256(
      components[0] + '.' + components[1], info->private_key);
  ASSERT_STATUS_OK(signature);
  EXPECT_THAT(*signature,
              ElementsAreArray(decoded[2].begin(), decoded[2].end()));
}

TEST(ServiceAccountCredentialsTest, MakeSelfSignedJWTWithScopes) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  info->scopes = std::set<std::string>{"test-only-s1", "test-only-s2"};

  auto const now = std::chrono::system_clock::now();
  auto actual = MakeSelfSignedJWT(*info, now);
  ASSERT_STATUS_OK(actual);

  std::vector<std::string> components = absl::StrSplit(*actual, '.');
  std::vector<std::string> decoded(components.size());
  std::transform(components.begin(), components.end(), decoded.begin(),
                 [](std::string const& e) {
                   auto v = UrlsafeBase64Decode(e).value();
                   return std::string{v.begin(), v.end()};
                 });
  ASSERT_THAT(3, decoded.size());
  auto const header = nlohmann::json::parse(decoded[0], nullptr);
  ASSERT_FALSE(header.is_null()) << "header=" << decoded[0];
  auto const payload = nlohmann::json::parse(decoded[1], nullptr);
  ASSERT_FALSE(payload.is_null()) << "payload=" << decoded[1];

  auto const expected_header = nlohmann::json{
      {"alg", "RS256"}, {"typ", "JWT"}, {"kid", info->private_key_id}};

  auto const iat =
      std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch());
  auto const exp = iat + std::chrono::hours(1);
  auto const expected_payload = nlohmann::json{
      {"iss", info->client_email},
      {"sub", info->client_email},
      {"iat", iat.count()},
      {"exp", exp.count()},
      {"scope", "test-only-s1 test-only-s2"},
  };

  ASSERT_EQ(expected_header, header) << "header=" << header;
  ASSERT_EQ(expected_payload, payload) << "payload=" << payload;

  auto signature = internal::SignUsingSha256(
      components[0] + '.' + components[1], info->private_key);
  ASSERT_STATUS_OK(signature);
  EXPECT_THAT(*signature,
              ElementsAreArray(decoded[2].begin(), decoded[2].end()));
}

/// @test Verify that we can create service account credentials from a keyfile.
TEST(ServiceAccountCredentialsTest,
     RefreshingSendsCorrectRequestBodyAndParsesResponse) {
  ScopedEnvironment disable_self_signed_jwt(
      "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", "1");

  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  EXPECT_EQ(info->client_email, kClientEmail);
  EXPECT_EQ(info->private_key_id, kPrivateKeyId);
  EXPECT_EQ(info->private_key, kPrivateKey);
  EXPECT_EQ(info->token_uri, kTokenUri);

  auto const expected_header =
      nlohmann::json{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", kPrivateKeyId}};

  auto const iat = static_cast<std::intmax_t>(kFixedJwtTimestamp);
  auto const exp = iat + 3600;
  auto const expected_payload = nlohmann::json{
      {"iss", kClientEmail},
      {"scope", "https://www.googleapis.com/auth/cloud-platform"},
      {"aud", kTokenUri},
      {"iat", iat},
      {"exp", exp},
  };

  auto const assertion = MakeJWTAssertion(expected_header.dump(),
                                          expected_payload.dump(), kPrivateKey);
  CheckInfoYieldsExpectedAssertion(*info, assertion, kFixedJwtTimestamp);
}

/// @test Verify that ServiceAccountCredentials defaults to self-signed JWTs.
TEST(ServiceAccountCredentialsTest, RefreshWithSelfSignedJWT) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment disable_self_signed_jwt(
      "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", std::nullopt);

  auto info =
      ParseServiceAccountCredentials(MakeUniverseDomainTestContents(), "test");
  ASSERT_STATUS_OK(info);

  auto const expected_header =
      nlohmann::json{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", kPrivateKeyId}};

  std::string response = R"""({
      "token_type": "Type",
      "access_token": "access-token-value",
      "expires_in": 1234
  })""";

  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());
  auto const now = std::chrono::system_clock::now();
  auto access_token = credentials.GetToken(now);
  ASSERT_STATUS_OK(access_token);

  auto token = MakeSelfSignedJWT(*info, now);
  ASSERT_STATUS_OK(token);

  EXPECT_EQ(access_token->token, *token);
}

/// @test Verify that we can create service account credentials from a keyfile.
TEST(ServiceAccountCredentialsTest,
     RefreshingSendsCorrectRequestBodyAndParsesResponseForNonDefaultVals) {
  ScopedEnvironment disable_self_signed_jwt(
      "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", "1");

  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  info->scopes = {kScopeForTest0};
  info->subject = std::string(kSubjectForGrant);

  auto const expected_header =
      nlohmann::json{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", kPrivateKeyId}};

  auto const iat = static_cast<std::intmax_t>(kFixedJwtTimestamp);
  auto const exp = iat + 3600;
  auto const expected_payload = nlohmann::json{
      {"iss", kClientEmail}, {"scope", kScopeForTest0},
      {"aud", kTokenUri},    {"iat", iat},
      {"exp", exp},          {"sub", kSubjectForGrant},
  };

  auto const assertion = MakeJWTAssertion(expected_header.dump(),
                                          expected_payload.dump(), kPrivateKey);
  CheckInfoYieldsExpectedAssertion(*info, assertion, kFixedJwtTimestamp);
}

TEST(ServiceAccountCredentialsTest, MultipleScopes) {
  ScopedEnvironment disable_self_signed_jwt(
      "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", "1");

  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  auto expected_info = *info;
  // .scopes is a `std::set<std::string>` so we need to preserve order.
  ASSERT_LT(std::string{kScopeForTest1}, kScopeForTest0);
  expected_info.scopes = {std::string{kScopeForTest1} + " " + kScopeForTest0};
  expected_info.subject = std::string(kSubjectForGrant);
  auto const now = std::chrono::system_clock::now();
  auto const expected_components =
      AssertionComponentsFromInfo(expected_info, now);

  auto actual_info = *info;
  actual_info.scopes = {kScopeForTest0, kScopeForTest1};
  actual_info.subject = std::string(kSubjectForGrant);
  auto const actual_components = AssertionComponentsFromInfo(actual_info, now);
  EXPECT_EQ(actual_components, expected_components);
}

/// @test Verify that `nlohmann::json::parse()` failures are reported as
/// is_discarded.
TEST(ServiceAccountCredentialsTest, ParseInvalidJson) {
  std::string config = R"""( not-a-valid-json-string )""";
  // The documentation for `nlohmann::json::parse()` is a bit ambiguous, so
  // wrote a little test to verify it works as I expected.
  auto parsed = nlohmann::json::parse(config, nullptr, false);
  EXPECT_TRUE(parsed.is_discarded());
  EXPECT_FALSE(parsed.is_null());
}

/// @test Verify that parsing a service account JSON string works.
TEST(ServiceAccountCredentialsTest, ParseSimple) {
  std::string contents = R"""({
      "type": "service_account",
      "private_key_id": "not-a-key-id-just-for-testing",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com",
      "token_uri": "https://oauth2.googleapis.com/test_endpoint",
      "universe_domain": "test-domain.net",
      "project_id": "test-only-invalid-project-id"
})""";

  auto actual =
      ParseServiceAccountCredentials(contents, "test-data", "unused-uri");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ("not-a-key-id-just-for-testing", actual->private_key_id);
  EXPECT_EQ("not-a-valid-key-just-for-testing", actual->private_key);
  EXPECT_EQ("test-only@test-group.example.com", actual->client_email);
  EXPECT_EQ("https://oauth2.googleapis.com/test_endpoint", actual->token_uri);
  EXPECT_EQ("test-domain.net", actual->universe_domain);
  EXPECT_EQ("test-only-invalid-project-id", actual->project_id);
}

/// @test Verify that parsing a service account JSON string works.
TEST(ServiceAccountCredentialsTest, ParseUsesExplicitDefaultTokenUri) {
  // No token_uri attribute here, so the default passed below should be used.
  std::string contents = R"""({
      "type": "service_account",
      "private_key_id": "not-a-key-id-just-for-testing",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com"
})""";

  auto actual = ParseServiceAccountCredentials(
      contents, "test-data", "https://oauth2.googleapis.com/test_endpoint");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ("not-a-key-id-just-for-testing", actual->private_key_id);
  EXPECT_EQ("not-a-valid-key-just-for-testing", actual->private_key);
  EXPECT_EQ("test-only@test-group.example.com", actual->client_email);
  EXPECT_EQ("https://oauth2.googleapis.com/test_endpoint", actual->token_uri);
}

/// @test Verify that parsing a service account JSON string works.
TEST(ServiceAccountCredentialsTest, ParseUsesImplicitDefaultTokenUri) {
  // No token_uri attribute here.
  std::string contents = R"""({
      "type": "service_account",
      "private_key_id": "not-a-key-id-just-for-testing",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com"
})""";

  // No token_uri passed in here, either.
  auto actual = ParseServiceAccountCredentials(contents, "test-data");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ("not-a-key-id-just-for-testing", actual->private_key_id);
  EXPECT_EQ("not-a-valid-key-just-for-testing", actual->private_key);
  EXPECT_EQ("test-only@test-group.example.com", actual->client_email);
  EXPECT_EQ(std::string(GoogleOAuthRefreshEndpoint()), actual->token_uri);
}

TEST(ServiceAccountCredentialsTest, ParseUsesDefaultUniverseDomain) {
  // No token_uri attribute here.
  std::string contents = R"""({
      "type": "service_account",
      "private_key_id": "not-a-key-id-just-for-testing",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com"
})""";

  // No token_uri passed in here, either.
  auto actual = ParseServiceAccountCredentials(contents, "test-data");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ("not-a-key-id-just-for-testing", actual->private_key_id);
  EXPECT_EQ("not-a-valid-key-just-for-testing", actual->private_key);
  EXPECT_EQ("test-only@test-group.example.com", actual->client_email);
  EXPECT_EQ(GoogleDefaultUniverseDomain(), actual->universe_domain);
}

TEST(ServiceAccountCredentialsTest, ParseMissingProjectId) {
  std::string contents = R"""({
      "type": "service_account",
      "private_key_id": "not-a-key-id-just-for-testing",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com",
      "token_uri": "https://oauth2.googleapis.com/test_endpoint",
      "universe_domain": "test-domain.net"
})""";

  auto actual =
      ParseServiceAccountCredentials(contents, "test-data", "unused-uri");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->project_id, std::nullopt);
}

/// @test Verify that invalid contents result in a readable error.
TEST(ServiceAccountCredentialsTest, ParseInvalidContentsFails) {
  std::string config = R"""( not-a-valid-json-string )""";

  auto actual = ParseServiceAccountCredentials(config, "test-as-a-source");
  EXPECT_THAT(actual,
              StatusIs(Not(StatusCode::kOk),
                       AllOf(HasSubstr("Invalid ServiceAccountCredentials"),
                             HasSubstr("test-as-a-source"))));
}

/// @test Parsing a service account JSON string should detect empty fields.
TEST(ServiceAccountCredentialsTest, ParseEmptyFieldFails) {
  std::string contents = R"""({
      "type": "service_account",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com",
      "token_uri": "https://oauth2.googleapis.com/token"
})""";

  for (auto const& field : {"private_key", "client_email", "token_uri",
                            "universe_domain", "project_id"}) {
    auto json = nlohmann::json::parse(contents);
    json[field] = "";
    auto actual = ParseServiceAccountCredentials(json.dump(), "test-data", "");
    EXPECT_THAT(actual,
                StatusIs(Not(StatusCode::kOk),
                         AllOf(HasSubstr(field), HasSubstr(" field is empty"),
                               HasSubstr("test-data"))));
  }
}

/// @test Parsing a service account JSON string should detect invalid fields.
TEST(ServiceAccountCredentialsTest, ParseInvalidTypeFieldFails) {
  std::string contents = R"""({
      "type": "service_account",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com",
      "token_uri": "https://oauth2.googleapis.com/token"
})""";

  for (auto const& field : {"private_key", "private_key_id", "client_email",
                            "token_uri", "universe_domain", "project_id"}) {
    auto json = nlohmann::json::parse(contents);
    json[field] = true;
    auto actual = ParseServiceAccountCredentials(json.dump(), "test-data", "");
    EXPECT_THAT(
        actual,
        StatusIs(Not(StatusCode::kOk),
                 AllOf(HasSubstr(field),
                       HasSubstr(" field is present and is not a string"),
                       HasSubstr("test-data"))));
  }
}

/// @test Parsing a service account JSON string should detect missing fields.
TEST(ServiceAccountCredentialsTest, ParseMissingFieldFails) {
  std::string contents = R"""({
      "type": "service_account",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com",
      "token_uri": "https://oauth2.googleapis.com/token"
})""";

  for (auto const& field : {"private_key", "client_email"}) {
    auto json = nlohmann::json::parse(contents);
    json.erase(field);
    auto actual = ParseServiceAccountCredentials(json.dump(), "test-data", "");
    EXPECT_THAT(actual,
                StatusIs(Not(StatusCode::kOk),
                         AllOf(HasSubstr(field), HasSubstr(" field is missing"),
                               HasSubstr("test-data"))));
  }
}

/// @test Parsing a service account JSON string allows an optional field.
TEST(ServiceAccountCredentialsTest, ParseOptionalField) {
  std::string contents = R"""({
      "type": "service_account",
      "private_key_id": "",
      "private_key": "not-a-valid-key-just-for-testing",
      "client_email": "test-only@test-group.example.com",
      "token_uri": "https://oauth2.googleapis.com/token"
})""";

  auto json = nlohmann::json::parse(contents);
  auto actual = ParseServiceAccountCredentials(json.dump(), "test-data", "");
  ASSERT_STATUS_OK(actual.status());
}

/// @test Verify that we can create sign blobs using a service account.
TEST(ServiceAccountCredentialsTest, SignBlob) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());

  std::string blob = R"""(GET
rmYdCNHKFXam78uCt7xQLw==
text/plain
1388534400
x-goog-encryption-algorithm:AES256
x-goog-meta-foo:bar,baz
/bucket/objectname)""";

  auto actual = credentials.SignBlob(info->client_email, blob);
  ASSERT_STATUS_OK(actual);

  // To generate the expected output I used:
  //   `openssl dgst -sha256 -sign private.pem blob.txt | openssl base64 -A`
  // where `blob.txt` contains the `blob` string, and `private.pem` contains
  // the private key embedded in `kJsonKeyfileContents`.
  std::string expected_signed =
      "Zsy8o5ci07DQTvO/"
      "SVr47PKsCXvN+"
      "FzXga0iYrReAnngdZYewHdcAnMQ8bZvFlTM8HY3msrRw64Jc6hoXVL979An5ugXoZ1ol/"
      "DT1KlKp3l9E0JSIbqL88ogpElTxFvgPHOtHOUsy2mzhqOVrNSXSj4EM50gKHhvHKSbFq8Pcj"
      "lAkROtq5gqp5t0OFd7EMIaRH+tekVUZjQPfFT/"
      "hRW9bSCCV8w1Ex+"
      "QxmB5z7P7zZn2pl7JAcL850emTo8f2tfv1xXWQGhACvIJeMdPmyjbc04Ye4M8Ljpkg3YhE6l"
      "4GwC2MnI8TkuoHe4Bj2MvA8mM8TVwIvpBs6Etsj6Jdaz4rg==";
  internal::Base64Encoder encoder;
  for (auto const& c : *actual) {
    encoder.PushBack(c);
  }
  EXPECT_EQ(expected_signed, std::move(encoder).FlushAndPad());
}

/// @test Verify that signing blobs fails with invalid e-mail.
TEST(ServiceAccountCredentialsTest, SignBlobFailure) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());

  auto actual = credentials.SignBlob("fake@fake.com", "test-blob");
  EXPECT_THAT(
      actual,
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("The current_credentials cannot sign blobs for ")));
}

TEST(ServiceAccountCredentialsTest, UniverseDomainAccessorDefaultGDU) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());
  auto actual = credentials.universe_domain();
  EXPECT_THAT(actual, IsOkAndHolds(GoogleDefaultUniverseDomain()));
}

TEST(ServiceAccountCredentialsTest, UniverseDomainAccessorCustom) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto info =
      ParseServiceAccountCredentials(MakeUniverseDomainTestContents(), "test");
  ASSERT_STATUS_OK(info);
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());
  auto actual = credentials.universe_domain();
  EXPECT_THAT(actual, IsOkAndHolds(kUniverseDomain));
}

TEST(ServiceAccountCredentialsTest, UniverseDomainAccessorFailure) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  info->universe_domain = std::nullopt;
  ASSERT_STATUS_OK(info);
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());
  auto actual = credentials.universe_domain();
  EXPECT_THAT(
      actual,
      StatusIs(StatusCode::kNotFound,
               HasSubstr("universe_domain is not present in the credentials")));
}

TEST(ServiceAccountCredentialsTest, ProjectIdUndefined) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  info->project_id.reset();
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);

  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());
  EXPECT_THAT(credentials.project_id(),
              StatusIs(StatusCode::kNotFound, HasSubstr("project_id")));
  EXPECT_THAT(credentials.project_id({}),
              StatusIs(StatusCode::kNotFound, HasSubstr("project_id")));
}

TEST(ServiceAccountCredentialsTest, ProjectIdDefined) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);

  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());
  EXPECT_THAT(credentials.project_id(), IsOkAndHolds("test-only-project-id"));
  EXPECT_THAT(credentials.project_id({}), IsOkAndHolds("test-only-project-id"));
}

/// @test Verify that we can get the client id from a service account.
TEST(ServiceAccountCredentialsTest, ClientId) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());

  EXPECT_EQ(kClientEmail, credentials.AccountEmail());
  EXPECT_EQ(kPrivateKeyId, credentials.KeyId());
}

/// @test Verify we can obtain JWT assertion components given the info parsed
/// from a keyfile.
TEST(ServiceAccountCredentialsTest, AssertionComponentsFromInfo) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  auto const now = std::chrono::system_clock::now();
  auto components = AssertionComponentsFromInfo(*info, now);

  auto header = nlohmann::json::parse(components.first);
  EXPECT_EQ("RS256", header.value("alg", ""));
  EXPECT_EQ("JWT", header.value("typ", ""));
  EXPECT_EQ(info->private_key_id, header.value("kid", ""));

  auto payload = nlohmann::json::parse(components.second);
  EXPECT_EQ(std::chrono::system_clock::to_time_t(now), payload.value("iat", 0));
  EXPECT_EQ(
      std::chrono::system_clock::to_time_t(now + std::chrono::seconds(3600)),
      payload.value("exp", 0));
  EXPECT_EQ(info->client_email, payload.value("iss", ""));
  EXPECT_EQ(info->token_uri, payload.value("aud", ""));
}

/// @test Verify we can construct a JWT assertion given the info parsed from a
/// keyfile.
TEST(ServiceAccountCredentialsTest, MakeJWTAssertion) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);

  auto const tp = std::chrono::system_clock::from_time_t(kFixedJwtTimestamp);
  auto components = AssertionComponentsFromInfo(*info, tp);
  auto assertion =
      MakeJWTAssertion(components.first, components.second, info->private_key);

  std::vector<std::string> actual_tokens = absl::StrSplit(assertion, '.');
  ASSERT_EQ(actual_tokens.size(), 3);
  std::vector<std::vector<std::uint8_t>> decoded(actual_tokens.size());
  std::transform(
      actual_tokens.begin(), actual_tokens.end(), decoded.begin(),
      [](std::string const& e) { return UrlsafeBase64Decode(e).value(); });

  // Verify this is a valid key.
  auto const signature =
      SignUsingSha256(actual_tokens[0] + '.' + actual_tokens[1], kPrivateKey);
  ASSERT_STATUS_OK(signature);
  EXPECT_EQ(*signature, decoded[2]);

  // Verify the header and payloads are valid.
  auto const header =
      nlohmann::json::parse(decoded[0].begin(), decoded[0].end());
  auto const expected_header =
      nlohmann::json{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", kPrivateKeyId}};
  EXPECT_EQ(header, expected_header);

  auto const payload = nlohmann::json::parse(decoded[1]);
  auto const iat = static_cast<std::intmax_t>(kFixedJwtTimestamp);
  auto const exp = iat + 3600;
  auto const expected_payload = nlohmann::json{
      {"iss", kClientEmail},
      {"scope", "https://www.googleapis.com/auth/cloud-platform"},
      {"aud", kTokenUri},
      {"iat", iat},
      {"exp", exp},
  };

  EXPECT_EQ(payload, expected_payload);
}

/// @test Verify we can construct a service account refresh payload given the
/// info parsed from a keyfile.
TEST(ServiceAccountCredentialsTest, CreateServiceAccountRefreshPayload) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);
  auto const now = std::chrono::system_clock::now();
  auto components = AssertionComponentsFromInfo(*info, now);
  auto assertion =
      MakeJWTAssertion(components.first, components.second, info->private_key);
  auto actual_payload = CreateServiceAccountRefreshPayload(*info, now);

  EXPECT_THAT(actual_payload, Contains(std::pair<std::string, std::string>(
                                  "assertion", assertion)));
  EXPECT_THAT(actual_payload, Contains(std::pair<std::string, std::string>(
                                  "grant_type", kGrantParamUnescaped)));
}

/// @test Parsing a refresh response with missing fields results in failure.
TEST(ServiceAccountCredentialsTest,
     ParseServiceAccountRefreshResponseMissingFields) {
  ScopedEnvironment disable_self_signed_jwt(
      "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", "1");

  std::string r1 = R"""({})""";
  // Does not have access_token.
  std::string r2 = R"""({
    "token_type": "Type",
    "id_token": "id-token-value",
    "expires_in": 1000
})""";

  auto mock_response1 = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*mock_response1, StatusCode)
      .WillRepeatedly(Return(rest_internal::HttpStatusCode::kBadRequest));
  EXPECT_CALL(std::move(*mock_response1), ExtractPayload)
      .WillOnce(Return(ByMove(MakeMockHttpPayloadSuccess(r1))));

  auto mock_response2 = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*mock_response2, StatusCode)
      .WillRepeatedly(Return(rest_internal::HttpStatusCode::kBadRequest));
  EXPECT_CALL(std::move(*mock_response2), ExtractPayload)
      .WillOnce(Return(ByMove(MakeMockHttpPayloadSuccess(r2))));

  auto const now = std::chrono::system_clock::now();
  auto status = ParseServiceAccountRefreshResponse(*mock_response1, now);
  EXPECT_THAT(status,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Could not find all required fields")));

  status = ParseServiceAccountRefreshResponse(*mock_response2, now);
  EXPECT_THAT(status,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Could not find all required fields")));
}

/// @test Parsing a refresh response yields an access token.
TEST(ServiceAccountCredentialsTest, ParseServiceAccountRefreshResponse) {
  ScopedEnvironment disable_self_signed_jwt(
      "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", "1");

  auto const expires_in = std::chrono::seconds(1000);
  std::string r1 = R"""({
    "token_type": "Type",
    "access_token": "access-token-r1",
    "expires_in": 1000
})""";

  auto mock_response1 = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*mock_response1, StatusCode)
      .WillRepeatedly(Return(rest_internal::HttpStatusCode::kOk));
  EXPECT_CALL(std::move(*mock_response1), ExtractPayload)
      .WillOnce(Return(ByMove(MakeMockHttpPayloadSuccess(r1))));

  auto const now = std::chrono::system_clock::now();
  auto status = ParseServiceAccountRefreshResponse(*mock_response1, now);
  EXPECT_STATUS_OK(status);
  auto token = *status;
  EXPECT_EQ(token.expiration, now + expires_in);
  EXPECT_EQ(token.token, "access-token-r1");
}

TEST(ServiceAccountCredentialsTest,
     ApplyServiceAccountCredentialsInfoOverrides) {
  auto info = ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_STATUS_OK(info);

  auto options = Options{}
                     .set<google::cloud::ScopesOption>(std::vector<std::string>(
                         {"https://www.googleapis.com/auth/userinfo.email",
                          "https://www.googleapis.com/auth/cloud-platform"}))
                     .set<google::cloud::SubjectOption>("my-subject");

  ApplyServiceAccountCredentialsInfoOverrides(options, *info);

  auto const tp = std::chrono::system_clock::from_time_t(kFixedJwtTimestamp);
  auto components = AssertionComponentsFromInfo(*info, tp);
  auto assertion =
      MakeJWTAssertion(components.first, components.second, info->private_key);

  std::vector<std::string> actual_tokens = absl::StrSplit(assertion, '.');
  ASSERT_EQ(actual_tokens.size(), 3);
  std::vector<std::vector<std::uint8_t>> decoded(actual_tokens.size());
  std::transform(
      actual_tokens.begin(), actual_tokens.end(), decoded.begin(),
      [](std::string const& e) { return UrlsafeBase64Decode(e).value(); });

  // Verify this is a valid key.
  auto const signature =
      SignUsingSha256(actual_tokens[0] + '.' + actual_tokens[1], kPrivateKey);
  ASSERT_STATUS_OK(signature);
  EXPECT_EQ(*signature, decoded[2]);

  // Verify the header and payloads are valid.
  auto const header =
      nlohmann::json::parse(decoded[0].begin(), decoded[0].end());
  auto const expected_header =
      nlohmann::json{{"alg", "RS256"}, {"typ", "JWT"}, {"kid", kPrivateKeyId}};
  EXPECT_EQ(header, expected_header);

  auto const payload = nlohmann::json::parse(decoded[1]);
  auto const iat = static_cast<std::intmax_t>(kFixedJwtTimestamp);
  auto const exp = iat + 3600;
  auto const expected_payload = nlohmann::json{
      {"iss", kClientEmail},
      {"scope",
       "https://www.googleapis.com/auth/cloud-platform "
       "https://www.googleapis.com/auth/userinfo.email"},
      {"aud", kTokenUri},
      {"iat", iat},
      {"exp", exp},
      {"sub", "my-subject"},
  };

  EXPECT_EQ(payload, expected_payload);
}

// A base64-encoded PKCS#12 (.p12) file wrapping the invalidated `kPrivateKey`
// above with subject `/CN=104849618361176160538` and passphrase `notasecret`,
// encrypted with PBE-SHA1-3DES so it works on OpenSSL 1.1/3.x, BoringSSL, and
// Windows CryptoAPI.
constexpr char kP12ServiceAccountId[] = "104849618361176160538";
constexpr char kP12KeyFileBase64[] =
    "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"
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
  static auto generator =
      google::cloud::internal::DefaultPRNG(std::random_device{}());
  std::string filename = google::cloud::internal::PathAppend(
      ::testing::TempDir(),
      google::cloud::internal::Sample(generator, 16,
                                      "abcdefghijklmnopqrstuvwxyz0123456789") +
          ".p12");
  StatusOr<std::vector<std::uint8_t>> bytes =
      Base64DecodeToBytes(kP12KeyFileBase64);
  EXPECT_THAT(bytes, IsOk());
  if (bytes) {
    std::ofstream ofs(filename, std::ios::binary);
    ofs.write(reinterpret_cast<char const*>(bytes->data()),
              static_cast<std::streamsize>(bytes->size()));
  }
  return ScopedTempFile{std::move(filename)};
}

TEST(ServiceAccountCredentialsTest,
     ServiceAccountUseOAuthRespectsCaseInsensitiveGduAndNonGdu) {
  StatusOr<ServiceAccountCredentialsInfo> ud_info =
      ParseServiceAccountCredentials(MakeUniverseDomainTestContents(), "test");
  ASSERT_THAT(ud_info, IsOk());

  {
    ScopedEnvironment const disable_self_signed_jwt(
        "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", "1");
    EXPECT_FALSE(ServiceAccountUseOAuth(*ud_info));

    ServiceAccountCredentialsInfo upper_gdu_info = *ud_info;
    upper_gdu_info.universe_domain = "GOOGLEAPIS.COM";
    EXPECT_TRUE(ServiceAccountUseOAuth(upper_gdu_info));
  }
}

TEST(ServiceAccountCredentialsTest,
     DisableSelfSignedJWTOptionDoesNotOverrideCustomUniverseDomain) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountCredentials(MakeUniverseDomainTestContents(), "test");
  ASSERT_THAT(info, IsOk());

  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);

  ServiceAccountCredentials credentials(
      *info, Options{}.set<DisableSelfSignedJWTOption>({}),
      mock_http_client_factory.AsStdFunction());
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  StatusOr<AccessToken> access_token = credentials.GetToken(now);
  ASSERT_THAT(access_token, IsOk());

  StatusOr<std::string> expected_jwt = MakeSelfSignedJWT(*info, now);
  ASSERT_THAT(expected_jwt, IsOk());
  EXPECT_THAT(access_token->token, Eq(*expected_jwt));
}

TEST(ServiceAccountCredentialsTest,
     DisableSelfSignedJWTOptionStillUsesOAuthInGdu) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment const disable_jwt_env(
      "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT", std::nullopt);
  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_THAT(info, IsOk());

  std::string const post_response = R"""({
      "token_type": "Type",
      "access_token": "oauth-access-token",
      "expires_in": 1234
  })""";
  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).WillOnce([post_response] {
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Post(_, Property(&RestRequest::path, kTokenUri),
                            MatcherCast<FormDataType const&>(_)))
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
  });

  ServiceAccountCredentials credentials(
      *info, Options{}.set<DisableSelfSignedJWTOption>({}),
      mock_client_factory.AsStdFunction());
  std::chrono::system_clock::time_point const tp =
      std::chrono::system_clock::from_time_t(kFixedJwtTimestamp);
  StatusOr<AccessToken> token = credentials.GetToken(tp);
  ASSERT_THAT(token, IsOk());
  EXPECT_THAT(token->token, Eq("oauth-access-token"));
}

TEST(ServiceAccountCredentialsTest,
     ParseNonDefaultUniverseDomainWithoutTokenUriDoesNotDefaultToGdu) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  nlohmann::json contents = TestContents();
  contents.erase("token_uri");
  contents["universe_domain"] = kUniverseDomain;

  StatusOr<ServiceAccountCredentialsInfo> actual =
      ParseServiceAccountCredentials(contents.dump(), "test-data");
  ASSERT_THAT(actual, IsOk());
  EXPECT_THAT(actual->universe_domain, Eq(kUniverseDomain));
  EXPECT_THAT(actual->token_uri, IsEmpty());

  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *actual, Options{}.set<DisableSelfSignedJWTOption>({}),
      mock_client_factory.AsStdFunction());
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  StatusOr<AccessToken> token = credentials.GetToken(now);
  ASSERT_THAT(token, IsOk());
  StatusOr<std::string> expected_jwt = MakeSelfSignedJWT(*actual, now);
  ASSERT_THAT(expected_jwt, IsOk());
  EXPECT_THAT(token->token, Eq(*expected_jwt));
}

TEST(ServiceAccountCredentialsTest,
     GetTokenOAuthFailsClosedUnderNonDefaultUniverseEnvVar) {
  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_THAT(info, IsOk());
  info->private_key_id = P12PrivateKeyIdMarker();
  info->enable_self_signed_jwt = false;
  info->universe_domain = std::nullopt;

  // Test env var set at construction time (and unset before GetToken).
  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).Times(0);
  std::unique_ptr<ServiceAccountCredentials> creds_from_ctor_env;
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                kUniverseDomain);
    creds_from_ctor_env = std::make_unique<ServiceAccountCredentials>(
        *info, Options{}, mock_client_factory.AsStdFunction());
  }
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    EXPECT_THAT(
        creds_from_ctor_env->GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("OAuth2 token exchange is not supported"),
                       HasSubstr(kUniverseDomain))));
  }

  // Test env var set after construction, before GetToken.
  std::unique_ptr<ServiceAccountCredentials> creds_from_call_env;
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    creds_from_call_env = std::make_unique<ServiceAccountCredentials>(
        *info, Options{}, mock_client_factory.AsStdFunction());
  }
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                kUniverseDomain);
    EXPECT_THAT(
        creds_from_call_env->GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("OAuth2 token exchange is not supported"),
                       HasSubstr(kUniverseDomain))));
  }
}

TEST(ServiceAccountCredentialsTest,
     GetTokenOAuthFailsClosedUnderNonDefaultUniverseOption) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_THAT(info, IsOk());
  info->private_key_id = P12PrivateKeyIdMarker();
  info->enable_self_signed_jwt = false;
  info->universe_domain = std::nullopt;

  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).Times(0);

  ServiceAccountCredentials credentials(
      *info, Options{}.set<internal::UniverseDomainOption>(kUniverseDomain),
      mock_client_factory.AsStdFunction());
  EXPECT_THAT(
      credentials.GetToken(std::chrono::system_clock::now()),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("OAuth2 token exchange is not supported"),
                     HasSubstr(kUniverseDomain))));

  ServiceAccountCredentials empty_ud_credentials(
      *info, Options{}.set<internal::UniverseDomainOption>(""),
      mock_client_factory.AsStdFunction());
  EXPECT_THAT(empty_ud_credentials.GetToken(std::chrono::system_clock::now()),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("universe_domain option cannot be empty")));
}

TEST(ServiceAccountCredentialsTest,
     GetTokenOAuthFailsClosedForGduJsonWithDisableJwtUnderNonDefaultUniverse) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", kUniverseDomain);
  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_THAT(info, IsOk());

  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).Times(0);

  ServiceAccountCredentials credentials(
      *info, Options{}.set<DisableSelfSignedJWTOption>({}),
      mock_client_factory.AsStdFunction());
  EXPECT_THAT(
      credentials.GetToken(std::chrono::system_clock::now()),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("OAuth2 token exchange is not supported"),
                     HasSubstr(kUniverseDomain))));
}

TEST(ServiceAccountCredentialsTest, GetTokenOAuthRejectsEmptyTokenUri) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).Times(0);

  {
    StatusOr<ServiceAccountCredentialsInfo> info =
        ParseServiceAccountCredentials(MakeTestContents(), "test");
    ASSERT_THAT(info, IsOk());
    info->token_uri.clear();
    ServiceAccountCredentials credentials(
        *info, Options{}.set<DisableSelfSignedJWTOption>({}),
        mock_client_factory.AsStdFunction());
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("token_uri cannot be empty")));
  }

  {
    StatusOr<ServiceAccountCredentialsInfo> info =
        ParseServiceAccountCredentials(MakeTestContents(), "test");
    ASSERT_THAT(info, IsOk());
    ServiceAccountCredentials credentials(
        *info,
        Options{}
            .set<DisableSelfSignedJWTOption>({})
            .set<ServiceAccountCredentialsTokenUriOption>(""),
        mock_client_factory.AsStdFunction());
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("token_uri cannot be empty")));
  }
}

TEST(ServiceAccountCredentialsTest, UniverseDomainAccessorEmptyFails) {
  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountCredentials(MakeTestContents(), "test");
  ASSERT_THAT(info, IsOk());
  info->universe_domain = "";
  MockHttpClientFactory mock_http_client_factory;
  EXPECT_CALL(mock_http_client_factory, Call).Times(0);
  ServiceAccountCredentials credentials(
      *info, Options{}, mock_http_client_factory.AsStdFunction());
  EXPECT_THAT(
      credentials.universe_domain(),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("universe_domain field in ServiceAccountCredentials "
                         "cannot be empty")));
  EXPECT_THAT(
      credentials.GetToken(std::chrono::system_clock::now()),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("universe_domain field in ServiceAccountCredentials "
                         "cannot be empty")));
}

TEST(ServiceAccountCredentialsTest, ParseP12FileSucceedsInGdu) {
  ScopedTempFile const p12_file = WriteTempP12File();

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    StatusOr<ServiceAccountCredentialsInfo> info =
        ParseServiceAccountP12File(p12_file.path, Options{});
    ASSERT_THAT(info, IsOk());
    EXPECT_THAT(info->client_email, Eq(kP12ServiceAccountId));
    EXPECT_THAT(info->private_key_id, Eq(P12PrivateKeyIdMarker()));
    EXPECT_THAT(info->token_uri, Eq(GoogleOAuthRefreshEndpoint()));
    EXPECT_FALSE(info->enable_self_signed_jwt);
    EXPECT_THAT(info->universe_domain,
                Optional(Eq(GoogleDefaultUniverseDomain())));
    EXPECT_TRUE(ServiceAccountUseOAuth(*info));

    std::string const post_response = R"""({
        "token_type": "Bearer",
        "access_token": "p12-oauth-access-token",
        "expires_in": 3600
    })""";
    auto token_client = [post_response]() {
      using FormDataType = std::vector<std::pair<std::string, std::string>>;
      auto mock = std::make_unique<MockRestClient>();
      auto expected_request =
          Property(&RestRequest::path, GoogleOAuthRefreshEndpoint());
      auto expected_form_data = MatcherCast<FormDataType const&>(
          Contains(Pair("grant_type", kGrantParamUnescaped)));
      EXPECT_CALL(*mock, Post(_, expected_request, expected_form_data))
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
    MockHttpClientFactory mock_client_factory;
    EXPECT_CALL(mock_client_factory, Call)
        .WillOnce(Return(ByMove(std::move(token_client))));

    ServiceAccountCredentials credentials(*info, Options{},
                                          mock_client_factory.AsStdFunction());
    EXPECT_THAT(credentials.universe_domain(),
                IsOkAndHolds(GoogleDefaultUniverseDomain()));
    EXPECT_THAT(credentials.universe_domain(Options{}),
                IsOkAndHolds(GoogleDefaultUniverseDomain()));
    StatusOr<AccessToken> token =
        credentials.GetToken(std::chrono::system_clock::now());
    ASSERT_THAT(token, IsOk());
    EXPECT_THAT(token->token, Eq("p12-oauth-access-token"));
  }

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                "GOOGLEAPIS.COM");
    StatusOr<ServiceAccountCredentialsInfo> info = ParseServiceAccountP12File(
        p12_file.path,
        Options{}.set<internal::UniverseDomainOption>(kUniverseDomain));
    ASSERT_THAT(info, IsOk());
    EXPECT_THAT(info->client_email, Eq(kP12ServiceAccountId));
    EXPECT_THAT(info->universe_domain,
                Optional(Eq(GoogleDefaultUniverseDomain())));
  }
}

TEST(ServiceAccountCredentialsTest,
     ParseP12FileRejectsNonDefaultUniverseDomain) {
  ScopedTempFile const p12_file = WriteTempP12File();

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                kUniverseDomain);
    StatusOr<ServiceAccountCredentialsInfo> info =
        ParseServiceAccountP12File(p12_file.path, Options{});
    EXPECT_THAT(info, StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("PKCS#12"),
                                     HasSubstr(kUniverseDomain))));
  }

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    StatusOr<ServiceAccountCredentialsInfo> info = ParseServiceAccountP12File(
        p12_file.path,
        Options{}.set<internal::UniverseDomainOption>(kUniverseDomain));
    EXPECT_THAT(info, StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("PKCS#12"),
                                     HasSubstr(kUniverseDomain))));
  }

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    StatusOr<ServiceAccountCredentialsInfo> info = ParseServiceAccountP12File(
        p12_file.path, Options{}.set<internal::UniverseDomainOption>(""));
    EXPECT_THAT(info,
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }
}

TEST(ServiceAccountCredentialsTest,
     CreateFromFilePathRejectsP12InNonDefaultUniverseDomain) {
  ScopedTempFile const p12_file = WriteTempP12File();
  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).Times(0);

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                kUniverseDomain);
    StatusOr<std::shared_ptr<Credentials>> creds =
        CreateServiceAccountCredentialsFromFilePath(
            p12_file.path, Options{}, mock_client_factory.AsStdFunction());
    EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument,
                                AllOf(HasSubstr("PKCS#12"),
                                      HasSubstr(kUniverseDomain))));
  }

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    StatusOr<std::shared_ptr<Credentials>> creds =
        CreateServiceAccountCredentialsFromP12FilePath(
            p12_file.path,
            Options{}.set<internal::UniverseDomainOption>(kUniverseDomain),
            mock_client_factory.AsStdFunction());
    EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument,
                                AllOf(HasSubstr("PKCS#12"),
                                      HasSubstr(kUniverseDomain))));
  }
}

TEST(ServiceAccountCredentialsTest,
     ParseInvalidFileInNonDefaultUniverseReportsParseError) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", kUniverseDomain);
  static auto generator =
      google::cloud::internal::DefaultPRNG(std::random_device{}());
  ScopedTempFile const bad_file{google::cloud::internal::PathAppend(
      ::testing::TempDir(),
      google::cloud::internal::Sample(generator, 16,
                                      "abcdefghijklmnopqrstuvwxyz0123456789") +
          ".json")};
  std::ofstream(bad_file.path) << "not-a-valid-p12-or-json";

  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountP12File(bad_file.path, Options{});
  EXPECT_THAT(info, StatusIs(StatusCode::kInvalidArgument,
                             Not(HasSubstr("non-default universe domain"))));
}

TEST(ServiceAccountCredentialsTest,
     UniverseDomainValidatesConfiguredOptionsAndEnv) {
  nlohmann::json non_default_contents = TestContents();
  non_default_contents["universe_domain"] = kUniverseDomain;
  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountCredentials(non_default_contents.dump(), "test");
  ASSERT_THAT(info, IsOk());

  MockHttpClientFactory mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).Times(0);

  // Case-insensitive match succeeds for both universe_domain() and GetToken().
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    ServiceAccountCredentials credentials(
        *info, Options{}.set<internal::UniverseDomainOption>("TEST-DOMAIN.NET"),
        mock_client_factory.AsStdFunction());
    EXPECT_THAT(credentials.universe_domain(), IsOkAndHolds(kUniverseDomain));
    EXPECT_THAT(
        credentials.universe_domain(
            Options{}.set<internal::UniverseDomainOption>("TEST-DOMAIN.NET")),
        IsOkAndHolds(kUniverseDomain));
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()), IsOk());
  }

  // Mismatched credential UniverseDomainOption fails closed on both
  // universe_domain() and self-signed JWT GetToken().
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    ServiceAccountCredentials credentials(
        *info, Options{}.set<internal::UniverseDomainOption>("other-ud.net"),
        mock_client_factory.AsStdFunction());
    EXPECT_THAT(
        credentials.universe_domain(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr(kUniverseDomain), HasSubstr("other-ud.net"))));
    EXPECT_THAT(
        credentials.GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr(kUniverseDomain), HasSubstr("other-ud.net"))));
  }

  // Mismatched call-time option and empty option fail closed.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    ServiceAccountCredentials credentials(*info, Options{},
                                          mock_client_factory.AsStdFunction());
    EXPECT_THAT(
        credentials.universe_domain(
            Options{}.set<internal::UniverseDomainOption>("other-ud.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr(kUniverseDomain), HasSubstr("other-ud.net"))));
    EXPECT_THAT(credentials.universe_domain(
                    Options{}.set<internal::UniverseDomainOption>("")),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }

  // GOOGLE_CLOUD_UNIVERSE_DOMAIN mismatch fails closed even on non-default
  // universe JWT keys.
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                "googleapis.com");
    ServiceAccountCredentials credentials(*info, Options{},
                                          mock_client_factory.AsStdFunction());
    EXPECT_THAT(credentials.universe_domain(),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr(kUniverseDomain),
                               HasSubstr("googleapis.com"))));
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr(kUniverseDomain),
                               HasSubstr("googleapis.com"))));
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

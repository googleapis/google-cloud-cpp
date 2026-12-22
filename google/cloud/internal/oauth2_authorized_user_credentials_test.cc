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

#include "google/cloud/internal/oauth2_authorized_user_credentials.h"
#include "google/cloud/internal/oauth2_credential_constants.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/mock_http_payload.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/mock_rest_response.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <optional>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::rest_internal::RestRequest;
using ::google::cloud::rest_internal::RestResponse;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MakeMockHttpPayloadSuccess;
using ::google::cloud::testing_util::MockRestClient;
using ::google::cloud::testing_util::MockRestResponse;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::ByMove;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsSupersetOf;
using ::testing::MatcherCast;
using ::testing::Not;
using ::testing::Pair;
using ::testing::Property;
using ::testing::Return;

using MockHttpClientFactory =
    ::testing::MockFunction<std::unique_ptr<rest_internal::RestClient>(
        Options const&)>;

class AuthorizedUserCredentialsTest : public ::testing::Test {
 protected:
  AuthorizedUserCredentialsTest()
      : ud_env_("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt) {}
  void SetUp() override {
    mock_rest_client_ = std::make_unique<MockRestClient>();
  }
  ScopedEnvironment ud_env_;
  std::unique_ptr<MockRestClient> mock_rest_client_;
};

/// @test Verify that we can create credentials from a JWT string.
TEST_F(AuthorizedUserCredentialsTest, Simple) {
  std::string response_payload = R"""({
    "token_type": "Type",
    "access_token": "access-token-value",
    "expires_in": 1234
})""";

  auto client = [&]() {
    auto response = std::make_unique<MockRestResponse>();
    EXPECT_CALL(*response, StatusCode)
        .WillRepeatedly(Return(rest_internal::HttpStatusCode::kOk));
    EXPECT_CALL(std::move(*response), ExtractPayload)
        .WillOnce(Return(ByMove(MakeMockHttpPayloadSuccess(response_payload))));

    auto client = std::make_unique<MockRestClient>();
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto expected_request =
        Property(&RestRequest::path, GoogleOAuthRefreshEndpoint());
    auto expected_form_data = MatcherCast<FormDataType const&>(IsSupersetOf({
        Pair("grant_type", "refresh_token"),
        Pair("client_id", "a-client-id.example.com"),
        Pair("client_secret", "a-123456ABCDEF"),
        Pair("refresh_token", "1/THETOKEN"),
    }));
    EXPECT_CALL(*client, Post(_, expected_request, expected_form_data))
        .WillOnce(
            Return(ByMove(std::unique_ptr<RestResponse>(std::move(response)))));
    return client;
  }();

  std::string config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "magic_type"
})""";

  auto info = ParseAuthorizedUserCredentials(config, "test");
  ASSERT_STATUS_OK(info);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce(Return(ByMove(std::move(client))));
  AuthorizedUserCredentials credentials(*info, {},
                                        client_factory.AsStdFunction());
  auto token = credentials.GetToken(std::chrono::system_clock::now());
  ASSERT_STATUS_OK(token);
  EXPECT_EQ(token->token, "access-token-value");
}

/// @test Verify that parsing an authorized user account JSON string works.
TEST_F(AuthorizedUserCredentialsTest, ParseSimple) {
  std::string config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "token_uri": "https://oauth2.googleapis.com/test_endpoint",
      "type": "magic_type"
})""";

  auto actual =
      ParseAuthorizedUserCredentials(config, "test-data", "unused-uri");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ("a-client-id.example.com", actual->client_id);
  EXPECT_EQ("a-123456ABCDEF", actual->client_secret);
  EXPECT_EQ("1/THETOKEN", actual->refresh_token);
  EXPECT_EQ("https://oauth2.googleapis.com/test_endpoint", actual->token_uri);
  EXPECT_EQ(actual->universe_domain, GoogleDefaultUniverseDomain());
}

/// @test Verify that parsing an authorized user account JSON string with a
/// non-empty universe_domain works.
TEST_F(AuthorizedUserCredentialsTest, ParseSimpleWithUniverseDomain) {
  std::string config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "token_uri": "https://oauth2.my-ud.net/test_endpoint",
      "type": "magic_type",
      "universe_domain": "my-ud.net"
})""";

  auto actual =
      ParseAuthorizedUserCredentials(config, "test-data", "unused-uri");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ("a-client-id.example.com", actual->client_id);
  EXPECT_EQ("a-123456ABCDEF", actual->client_secret);
  EXPECT_EQ("1/THETOKEN", actual->refresh_token);
  EXPECT_EQ("https://oauth2.my-ud.net/test_endpoint", actual->token_uri);
  EXPECT_EQ(actual->universe_domain, "my-ud.net");
}

/// @test Verify that parsing an authorized user account JSON string with a
/// non-empty universe_domain works.
TEST_F(AuthorizedUserCredentialsTest, ParseSimpleWithEmptyUniverseDomain) {
  std::string config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "token_uri": "https://oauth2.googleapis.com/test_endpoint",
      "type": "magic_type",
      "universe_domain": ""
})""";

  auto actual =
      ParseAuthorizedUserCredentials(config, "test-data", "unused-uri");
  EXPECT_THAT(
      actual,
      StatusIs(
          StatusCode::kInvalidArgument,
          HasSubstr(
              "universe_domain field in credentials file cannot be empty")));
}

/// @test Verify that parsing an authorized user account JSON string works.
TEST_F(AuthorizedUserCredentialsTest, ParseUsesExplicitDefaultTokenUri) {
  // No token_uri attribute here, so the default passed below should be used.
  std::string config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "magic_type"
})""";

  auto actual = ParseAuthorizedUserCredentials(
      config, "test-data", "https://oauth2.googleapis.com/test_endpoint");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ("a-client-id.example.com", actual->client_id);
  EXPECT_EQ("a-123456ABCDEF", actual->client_secret);
  EXPECT_EQ("1/THETOKEN", actual->refresh_token);
  EXPECT_EQ("https://oauth2.googleapis.com/test_endpoint", actual->token_uri);
}

/// @test Verify that parsing an authorized user account JSON string works.
TEST_F(AuthorizedUserCredentialsTest, ParseUsesImplicitDefaultTokenUri) {
  // No token_uri attribute here.
  std::string config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "magic_type"
})""";

  // No token_uri passed in here, either.
  auto actual = ParseAuthorizedUserCredentials(config, "test-data");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ("a-client-id.example.com", actual->client_id);
  EXPECT_EQ("a-123456ABCDEF", actual->client_secret);
  EXPECT_EQ("1/THETOKEN", actual->refresh_token);
  EXPECT_EQ(std::string(GoogleOAuthRefreshEndpoint()), actual->token_uri);
}

/// @test Verify that invalid contents result in a readable error.
TEST_F(AuthorizedUserCredentialsTest, ParseInvalidContentsFails) {
  std::string config = R"""( not-a-valid-json-string })""";

  auto info = ParseAuthorizedUserCredentials(config, "test-as-a-source");
  EXPECT_THAT(info,
              StatusIs(Not(StatusCode::kOk),
                       AllOf(HasSubstr("Invalid AuthorizedUserCredentials"),
                             HasSubstr("test-as-a-source"))));
}

/// @test Parsing a service account JSON string should detect empty fields.
TEST_F(AuthorizedUserCredentialsTest, ParseEmptyFieldFails) {
  std::string contents = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "magic_type"
})""";

  for (auto const& field : {"client_id", "client_secret", "refresh_token"}) {
    auto json = nlohmann::json::parse(contents);
    json[field] = "";
    auto info = ParseAuthorizedUserCredentials(json.dump(), "test-data");
    EXPECT_THAT(info,
                StatusIs(Not(StatusCode::kOk),
                         AllOf(HasSubstr(field), HasSubstr(" field is empty"),
                               HasSubstr("test-data"))));
  }
}

/// @test Parsing a service account JSON string should detect missing fields.
TEST_F(AuthorizedUserCredentialsTest, ParseMissingFieldFails) {
  std::string contents = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "magic_type"
})""";

  for (auto const& field : {"client_id", "client_secret", "refresh_token"}) {
    auto json = nlohmann::json::parse(contents);
    json.erase(field);
    auto info = ParseAuthorizedUserCredentials(json.dump(), "test-data");
    EXPECT_THAT(info,
                StatusIs(Not(StatusCode::kOk),
                         AllOf(HasSubstr(field), HasSubstr(" field is missing"),
                               HasSubstr("test-data"))));
  }
}

/// @test Parsing a refresh response with missing fields results in failure.
TEST_F(AuthorizedUserCredentialsTest,
       ParseAuthorizedUserRefreshResponseMissingFields) {
  std::string r1 = R"""({})""";
  // Does not have access_token.
  std::string r2 = R"""({
    "token_type": "Type",
    "expires_in": 1000
})""";

  auto mock_response1 = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*mock_response1, StatusCode)
      .WillRepeatedly(Return(rest_internal::HttpStatusCode::kBadRequest));
  EXPECT_CALL(std::move(*mock_response1), ExtractPayload).WillOnce([&] {
    return MakeMockHttpPayloadSuccess(r1);
  });

  auto mock_response2 = std::make_unique<MockRestResponse>();
  //  EXPECT_CALL(*mock_response2, Headers).WillOnce(Return(headers_));
  EXPECT_CALL(*mock_response2, StatusCode)
      .WillRepeatedly(Return(rest_internal::HttpStatusCode::kBadRequest));
  EXPECT_CALL(std::move(*mock_response2), ExtractPayload).WillOnce([&] {
    return MakeMockHttpPayloadSuccess(r2);
  });

  auto status = ParseAuthorizedUserRefreshResponse(
      *mock_response1, std::chrono::system_clock::from_time_t(1000));
  EXPECT_THAT(status,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Could not find all required fields")));

  status = ParseAuthorizedUserRefreshResponse(*mock_response2,
                                              std::chrono::system_clock::now());
  EXPECT_THAT(status,
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Could not find all required fields")));
}

/// @test Parsing a refresh response yields an access token.
TEST_F(AuthorizedUserCredentialsTest, ParseAuthorizedUserRefreshResponse) {
  std::string r1 = R"""({
    "token_type": "Type",
    "access_token": "access-token-r1",
    "expires_in": 1000
})""";

  auto mock_response = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*mock_response, StatusCode)
      .WillRepeatedly(Return(rest_internal::HttpStatusCode::kOk));
  EXPECT_CALL(std::move(*mock_response), ExtractPayload).WillOnce([&] {
    return MakeMockHttpPayloadSuccess(r1);
  });

  auto const now = std::chrono::system_clock::now();
  auto const expires_in = std::chrono::seconds(1000);
  auto status = ParseAuthorizedUserRefreshResponse(*mock_response, now);
  EXPECT_STATUS_OK(status);
  auto token = *status;
  EXPECT_EQ(token.expiration, now + expires_in);
  EXPECT_EQ(token.token, "access-token-r1");
}

TEST_F(AuthorizedUserCredentialsTest, UniverseDomainDefault) {
  std::string const config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "authorized_user"
})""";

  StatusOr<AuthorizedUserCredentialsInfo> info =
      ParseAuthorizedUserCredentials(config, "test-data");
  ASSERT_STATUS_OK(info);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  AuthorizedUserCredentials credentials(*info, Options{},
                                        client_factory.AsStdFunction());
  EXPECT_THAT(credentials.universe_domain(),
              IsOkAndHolds(GoogleDefaultUniverseDomain()));
  EXPECT_THAT(credentials.universe_domain(Options{}),
              IsOkAndHolds(GoogleDefaultUniverseDomain()));
}

TEST_F(AuthorizedUserCredentialsTest, UniverseDomainCustom) {
  std::string const config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "token_uri": "https://oauth2.my-ud.net/token",
      "type": "authorized_user",
      "universe_domain": "my-ud.net"
})""";

  StatusOr<AuthorizedUserCredentialsInfo> info =
      ParseAuthorizedUserCredentials(config, "test-data");
  ASSERT_STATUS_OK(info);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  AuthorizedUserCredentials credentials(*info, Options{},
                                        client_factory.AsStdFunction());
  EXPECT_THAT(credentials.universe_domain(), IsOkAndHolds("my-ud.net"));
  EXPECT_THAT(credentials.universe_domain(Options{}),
              IsOkAndHolds("my-ud.net"));
}

TEST_F(AuthorizedUserCredentialsTest,
       ParseNonDefaultUniverseDomainRequiresTokenUri) {
  std::string const config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "authorized_user",
      "universe_domain": "my-ud.net"
})""";

  StatusOr<AuthorizedUserCredentialsInfo> actual =
      ParseAuthorizedUserCredentials(config, "test-data");
  EXPECT_THAT(actual,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("token_uri"), HasSubstr("my-ud.net"),
                             HasSubstr("test-data"))));

  StatusOr<AuthorizedUserCredentialsInfo> actual_with_default =
      ParseAuthorizedUserCredentials(config, "test-data",
                                     "https://oauth2.googleapis.com/token");
  EXPECT_THAT(actual_with_default,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("token_uri"), HasSubstr("my-ud.net"),
                             HasSubstr("test-data"))));
}

TEST_F(AuthorizedUserCredentialsTest,
       ParseDefaultUniverseDomainCaseInsensitiveAllowsMissingTokenUri) {
  std::string const config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "authorized_user",
      "universe_domain": "GOOGLEAPIS.COM"
})""";

  StatusOr<AuthorizedUserCredentialsInfo> actual =
      ParseAuthorizedUserCredentials(config, "test-data");
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(actual->universe_domain, Eq("GOOGLEAPIS.COM"));
  EXPECT_THAT(actual->token_uri, Eq(std::string(GoogleOAuthRefreshEndpoint())));
}

TEST_F(AuthorizedUserCredentialsTest, ParseEmptyTokenUriFails) {
  std::string const config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "token_uri": "",
      "type": "authorized_user"
})""";

  StatusOr<AuthorizedUserCredentialsInfo> actual =
      ParseAuthorizedUserCredentials(config, "test-data");
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("token_uri"), HasSubstr("empty"),
                                     HasSubstr("test-data"))));
}

TEST_F(AuthorizedUserCredentialsTest, ParseNonStringTokenUriFails) {
  for (char const* const bad_value : {"123", "null", "[]", "{}"}) {
    std::string const config = std::string(R"""({
        "client_id": "a-client-id.example.com",
        "client_secret": "a-123456ABCDEF",
        "refresh_token": "1/THETOKEN",
        "token_uri": )""") + bad_value +
                               R"""(,
        "type": "authorized_user"
    })""";

    StatusOr<AuthorizedUserCredentialsInfo> actual =
        ParseAuthorizedUserCredentials(config, "test-data");
    EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                                 AllOf(HasSubstr("token_uri"),
                                       HasSubstr("not a string"),
                                       HasSubstr("test-data"))));
  }
}

TEST_F(AuthorizedUserCredentialsTest, ParseNonObjectJsonFails) {
  StatusOr<AuthorizedUserCredentialsInfo> actual =
      ParseAuthorizedUserCredentials("[]", "test-data");
  EXPECT_THAT(actual,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Invalid AuthorizedUserCredentials"),
                             HasSubstr("test-data"))));
}

TEST_F(AuthorizedUserCredentialsTest,
       ParseNonDefaultUniverseDomainRejectsGduTokenUri) {
  auto make_config = [](std::string const& ud, std::string const& token_uri) {
    nlohmann::json j = {
        {"client_id", "a-client-id.example.com"},
        {"client_secret", "a-123456ABCDEF"},
        {"refresh_token", "1/THETOKEN"},
        {"token_uri", token_uri},
        {"type", "authorized_user"},
        {"universe_domain", ud},
    };
    return j.dump();
  };

  for (char const* const gdu_uri : {
           "https://oauth2.googleapis.com/token",
           "HTTPS://OAUTH2.GOOGLEAPIS.COM/token",
           "https://oauth2.googleapis.com:443/token",
           "https://oauth2.googleapis.com./token",
           "https://oauth2.googleapis.com.:443/token",
           "https://accounts.googleapis.com/token",
           "https://accounts.google.com/o/oauth2/token",
           "HTTPS://ACCOUNTS.GOOGLE.COM/o/oauth2/token",
           "https://accounts.google.com:443/o/oauth2/token",
           "https://accounts.google.com./o/oauth2/token",
           "https://googleapis.com/token",
           "http://oauth2.googleapis.com/token",
       }) {
    SCOPED_TRACE(gdu_uri);
    StatusOr<AuthorizedUserCredentialsInfo> actual =
        ParseAuthorizedUserCredentials(make_config("my-ud.net", gdu_uri),
                                       "test-data");
    EXPECT_THAT(actual,
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("token_uri"), HasSubstr("my-ud.net"),
                               HasSubstr("test-data"))));
  }

  StatusOr<AuthorizedUserCredentialsInfo> gdu_lower =
      ParseAuthorizedUserCredentials(
          make_config("googleapis.com", "https://oauth2.googleapis.com/token"),
          "test-data");
  ASSERT_STATUS_OK(gdu_lower);
  EXPECT_THAT(gdu_lower->token_uri, Eq("https://oauth2.googleapis.com/token"));
  EXPECT_THAT(gdu_lower->universe_domain, Eq("googleapis.com"));

  StatusOr<AuthorizedUserCredentialsInfo> gdu_legacy =
      ParseAuthorizedUserCredentials(
          make_config("googleapis.com",
                      "https://accounts.google.com/o/oauth2/token"),
          "test-data");
  ASSERT_STATUS_OK(gdu_legacy);
  EXPECT_THAT(gdu_legacy->token_uri,
              Eq("https://accounts.google.com/o/oauth2/token"));
  EXPECT_THAT(gdu_legacy->universe_domain, Eq("googleapis.com"));

  StatusOr<AuthorizedUserCredentialsInfo> gdu_upper =
      ParseAuthorizedUserCredentials(
          make_config("GOOGLEAPIS.COM", "https://oauth2.googleapis.com/token"),
          "test-data");
  ASSERT_STATUS_OK(gdu_upper);
  EXPECT_THAT(gdu_upper->token_uri, Eq("https://oauth2.googleapis.com/token"));
  EXPECT_THAT(gdu_upper->universe_domain, Eq("GOOGLEAPIS.COM"));

  StatusOr<AuthorizedUserCredentialsInfo> non_default_valid =
      ParseAuthorizedUserCredentials(
          make_config("my-ud.net", "https://oauth2.my-ud.net/token"),
          "test-data");
  ASSERT_STATUS_OK(non_default_valid);
  EXPECT_THAT(non_default_valid->token_uri,
              Eq("https://oauth2.my-ud.net/token"));
  EXPECT_THAT(non_default_valid->universe_domain, Eq("my-ud.net"));
}

TEST_F(AuthorizedUserCredentialsTest,
       ParseNonDefaultUniverseDomainRejectsMalformedTokenUri) {
  auto make_config = [](std::string const& ud, std::string const& token_uri) {
    nlohmann::json j = {
        {"client_id", "a-client-id.example.com"},
        {"client_secret", "a-123456ABCDEF"},
        {"refresh_token", "1/THETOKEN"},
        {"token_uri", token_uri},
        {"type", "authorized_user"},
        {"universe_domain", ud},
    };
    return j.dump();
  };

  for (char const* const malformed_uri : {
           "https:///oauth2.googleapis.com/token",
           "https://\\oauth2.googleapis.com/token",
           "https://oauth2.google%61pis.com/token",
           "https://oauth2.my-ud.net@oauth2.googleapis.com/token",
           " https://oauth2.googleapis.com/token",
           "https://oauth2.googleapis.com\t/token",
           "https://oauth2.googleapis.com../token",
           "oauth2.googleapis.com/token",
           "https://:443/token",
           "https://oauth2.my-ud.net:notaport/token",
           "https://[invalid]/token",
       }) {
    SCOPED_TRACE(malformed_uri);
    StatusOr<AuthorizedUserCredentialsInfo> actual =
        ParseAuthorizedUserCredentials(make_config("my-ud.net", malformed_uri),
                                       "test-data");
    EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                                 AllOf(HasSubstr("malformed token_uri"),
                                       HasSubstr("my-ud.net"),
                                       HasSubstr("test-data"))));
  }

  for (char const* const valid_uri : {
           "https://oauth2.my-ud.net:8443/token",
           "http://127.0.0.1:8080/token",
           "http://[::1]:8080/token",
       }) {
    SCOPED_TRACE(valid_uri);
    StatusOr<AuthorizedUserCredentialsInfo> actual =
        ParseAuthorizedUserCredentials(make_config("my-ud.net", valid_uri),
                                       "test-data");
    ASSERT_STATUS_OK(actual);
    EXPECT_THAT(actual->token_uri, Eq(valid_uri));
  }
}

TEST_F(AuthorizedUserCredentialsTest,
       GetTokenDirectConstructionValidatesTokenUri) {
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  auto make_info = [](std::string ud, std::string token_uri) {
    AuthorizedUserCredentialsInfo info;
    info.client_id = "a-client-id.example.com";
    info.client_secret = "a-123456ABCDEF";
    info.refresh_token = "1/THETOKEN";
    info.token_uri = std::move(token_uri);
    info.universe_domain = std::move(ud);
    return info;
  };

  // Empty token_uri fails closed for both GDU and non-GDU credentials.
  for (std::string const& ud :
       {GoogleDefaultUniverseDomain(), std::string{"test-ud.net"}}) {
    SCOPED_TRACE(ud);
    AuthorizedUserCredentials credentials(make_info(ud, ""), Options{},
                                          client_factory.AsStdFunction());
    EXPECT_THAT(credentials.GetToken(std::chrono::system_clock::now()),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("token_uri"), HasSubstr("empty"))));
  }

  // Non-default universe_domain rejects GDU and malformed token_uri values even
  // when constructed directly without ParseAuthorizedUserCredentials().
  for (char const* const bad_uri : {
           "https://oauth2.googleapis.com/token",
           "https://accounts.google.com/o/oauth2/token",
           "https:///oauth2.googleapis.com/token",
           "https://oauth2.google%61pis.com/token",
       }) {
    SCOPED_TRACE(bad_uri);
    AuthorizedUserCredentials credentials(make_info("test-ud.net", bad_uri),
                                          Options{},
                                          client_factory.AsStdFunction());
    EXPECT_THAT(
        credentials.GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("token_uri"), HasSubstr("test-ud.net"))));
  }
}

TEST_F(AuthorizedUserCredentialsTest, UniverseDomainEmptyInfoError) {
  AuthorizedUserCredentialsInfo info;
  info.client_id = "a-client-id.example.com";
  info.client_secret = "a-123456ABCDEF";
  info.refresh_token = "1/THETOKEN";
  info.token_uri = std::string(GoogleOAuthRefreshEndpoint());
  info.universe_domain = "";

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  AuthorizedUserCredentials credentials(info, Options{},
                                        client_factory.AsStdFunction());
  EXPECT_THAT(
      credentials.universe_domain(),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  EXPECT_THAT(
      credentials.universe_domain(Options{}),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  EXPECT_THAT(
      credentials.GetToken(std::chrono::system_clock::now()),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
}

TEST_F(AuthorizedUserCredentialsTest, GetTokenCapturesEnvVarAtConstruction) {
  std::string const gdu_config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "type": "authorized_user"
})""";
  StatusOr<AuthorizedUserCredentialsInfo> gdu_info =
      ParseAuthorizedUserCredentials(gdu_config, "test-data");
  ASSERT_STATUS_OK(gdu_info);

  {
    MockHttpClientFactory client_factory;
    EXPECT_CALL(client_factory, Call).Times(0);
    std::unique_ptr<AuthorizedUserCredentials> credentials;
    {
      ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                  "test-ud.net");
      credentials = std::make_unique<AuthorizedUserCredentials>(
          *gdu_info, Options{}, client_factory.AsStdFunction());
    }
    EXPECT_THAT(
        credentials->GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }

  std::string const non_default_config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "token_uri": "https://oauth2.test-ud.net/token",
      "type": "authorized_user",
      "universe_domain": "test-ud.net"
})""";
  StatusOr<AuthorizedUserCredentialsInfo> non_default_info =
      ParseAuthorizedUserCredentials(non_default_config, "test-data");
  ASSERT_STATUS_OK(non_default_info);

  {
    std::string const response_payload = R"""({
      "token_type": "Bearer",
      "access_token": "test-ud-access-token",
      "expires_in": 1234
})""";
    auto response = std::make_unique<MockRestResponse>();
    EXPECT_CALL(*response, StatusCode)
        .WillRepeatedly(Return(rest_internal::HttpStatusCode::kOk));
    EXPECT_CALL(std::move(*response), ExtractPayload)
        .WillOnce(Return(ByMove(MakeMockHttpPayloadSuccess(response_payload))));

    auto client = std::make_unique<MockRestClient>();
    using FormDataType = std::vector<std::pair<std::string, std::string>>;
    auto expected_request =
        Property(&RestRequest::path, Eq("https://oauth2.test-ud.net/token"));
    auto expected_form_data = MatcherCast<FormDataType const&>(IsSupersetOf({
        Pair("grant_type", "refresh_token"),
        Pair("client_id", "a-client-id.example.com"),
        Pair("client_secret", "a-123456ABCDEF"),
        Pair("refresh_token", "1/THETOKEN"),
    }));
    EXPECT_CALL(*client, Post(_, expected_request, expected_form_data))
        .WillOnce(
            Return(ByMove(std::unique_ptr<RestResponse>(std::move(response)))));

    MockHttpClientFactory client_factory;
    EXPECT_CALL(client_factory, Call)
        .WillOnce(Return(ByMove(std::move(client))));
    AuthorizedUserCredentials credentials(
        *non_default_info,
        Options{}.set<internal::UniverseDomainOption>("TEST-UD.NET"),
        client_factory.AsStdFunction());
    StatusOr<AccessToken> token =
        credentials.GetToken(std::chrono::system_clock::now());
    ASSERT_STATUS_OK(token);
    EXPECT_THAT(token->token, Eq("test-ud-access-token"));
  }
}

TEST_F(AuthorizedUserCredentialsTest,
       UniverseDomainValidatesConfiguredOptionsAndEnv) {
  std::string const config = R"""({
      "client_id": "a-client-id.example.com",
      "client_secret": "a-123456ABCDEF",
      "refresh_token": "1/THETOKEN",
      "token_uri": "https://oauth2.test-ud-b.net/token",
      "type": "authorized_user",
      "universe_domain": "test-ud-b.net"
})""";
  StatusOr<AuthorizedUserCredentialsInfo> info =
      ParseAuthorizedUserCredentials(config, "test-data");
  ASSERT_STATUS_OK(info);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // Case-insensitive match succeeds.
  {
    AuthorizedUserCredentials credentials(
        *info, Options{}.set<internal::UniverseDomainOption>("TEST-UD-B.NET"),
        client_factory.AsStdFunction());
    EXPECT_THAT(credentials.universe_domain(), IsOkAndHolds("test-ud-b.net"));
    EXPECT_THAT(
        credentials.universe_domain(
            Options{}.set<internal::UniverseDomainOption>("test-ud-b.net")),
        IsOkAndHolds("test-ud-b.net"));
  }

  // Mismatched credential option fails closed on both universe_domain() and
  // GetToken() without making any HTTP request.
  {
    AuthorizedUserCredentials credentials(
        *info, Options{}.set<internal::UniverseDomainOption>("test-ud-a.net"),
        client_factory.AsStdFunction());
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
    AuthorizedUserCredentials credentials(*info, Options{},
                                          client_factory.AsStdFunction());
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
    AuthorizedUserCredentials credentials(*info, Options{},
                                          client_factory.AsStdFunction());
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
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

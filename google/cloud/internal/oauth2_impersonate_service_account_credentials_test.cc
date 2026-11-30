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

#include "google/cloud/internal/oauth2_impersonate_service_account_credentials.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <memory>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::AccessToken;
using ::google::cloud::AccessTokenLifetimeOption;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::std::chrono::minutes;
using ::std::chrono::seconds;
using ::testing::AllOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Optional;
using ::testing::Return;
using ::testing::VariantWith;

auto constexpr kFullValidConfig = R"""({
  "service_account_impersonation_url": "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken",
  "delegates": [
    "sa1@developer.gserviceaccount.com",
    "sa2@developer.gserviceaccount.com"
  ],
  "quota_project_id": "my-project",
  "source_credentials": {
    "type": "authorized_user"
  },
  "type": "impersonated_service_account"
})""";

auto constexpr kFullValidConfigNoAction = R"""({
  "service_account_impersonation_url": "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/sa3@developer.gserviceaccount.com",
  "delegates": [
    "sa1@developer.gserviceaccount.com",
    "sa2@developer.gserviceaccount.com"
  ],
  "quota_project_id": "my-project",
  "source_credentials": {
    "type": "authorized_user"
  },
  "type": "impersonated_service_account"
})""";

auto constexpr kWithScopes = R"""({
  "service_account_impersonation_url": "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken",
  "scopes": [
    "https://www.googleapis.com/auth/cloud-platform",
    "https://www.googleapis.com/auth/trace.append"
  ],
  "source_credentials": {
    "type": "authorized_user"
  },
  "type": "impersonated_service_account"
})""";

TEST(ParseImpersonatedServiceAccountCredentials, WithScopes) {
  auto actual =
      ParseImpersonatedServiceAccountCredentials(kWithScopes, "test-data");
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(actual->scopes,
              ElementsAre("https://www.googleapis.com/auth/cloud-platform",
                          "https://www.googleapis.com/auth/trace.append"));
}

TEST(ParseImpersonatedServiceAccountCredentials, MalformedScopes) {
  auto json = nlohmann::json::parse(kFullValidConfig);
  json["scopes"] = "not-an-array";
  auto actual = ParseImpersonatedServiceAccountCredentials(json.dump(), "");
  EXPECT_THAT(actual,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Malformed"), HasSubstr("scopes"))));
}

TEST(ParseImpersonatedServiceAccountCredentials, Success) {
  auto actual =
      ParseImpersonatedServiceAccountCredentials(kFullValidConfig, "test-data");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->service_account, "sa3@developer.gserviceaccount.com");
  EXPECT_EQ(actual->universe_domain, "googleapis.com");
  EXPECT_THAT(actual->delegates,
              ElementsAre("sa1@developer.gserviceaccount.com",
                          "sa2@developer.gserviceaccount.com"));
  EXPECT_THAT(actual->quota_project_id, Optional<std::string>("my-project"));
  EXPECT_THAT(actual->source_credentials,
              AllOf(HasSubstr("type"), HasSubstr("authorized_user")));
}

TEST(ParseImpersonatedServiceAccountCredentials, MissingRequiredFieldsError) {
  for (auto const& required_field :
       {"service_account_impersonation_url", "source_credentials"}) {
    auto json = nlohmann::json::parse(kFullValidConfig);
    json.erase(required_field);
    auto actual = ParseImpersonatedServiceAccountCredentials(json.dump(), "");
    EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                                 AllOf(HasSubstr("Missing"),
                                       HasSubstr(required_field))));
  }
}

TEST(ParseImpersonatedServiceAccountCredentials, MissingOptionalFieldsIsOk) {
  for (auto const& optional_field : {"delegates", "quota_project_id"}) {
    auto json = nlohmann::json::parse(kFullValidConfig);
    json.erase(optional_field);
    auto actual = ParseImpersonatedServiceAccountCredentials(json.dump(), "");
    EXPECT_STATUS_OK(actual);
  }
}

TEST(ParseImpersonatedServiceAccountCredentials, MalformedServiceAccountPath) {
  auto json = nlohmann::json::parse(kFullValidConfig);
  json["service_account_impersonation_url"] = "not-a-valid-url-path";
  auto actual = ParseImpersonatedServiceAccountCredentials(json.dump(), "");
  EXPECT_THAT(actual,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Malformed"),
                             HasSubstr("service_account_impersonation_url"),
                             HasSubstr("contents"))));
}

TEST(ParseImpersonatedServiceAccountCredentials, MalformedJsonFields) {
  for (auto const& non_int_field :
       {"service_account_impersonation_url", "delegates", "quota_project_id",
        "source_credentials"}) {
    auto json = nlohmann::json::parse(kFullValidConfig);
    json[non_int_field] = 0;  // Provide an unexpected JSON type
    auto actual = ParseImpersonatedServiceAccountCredentials(json.dump(), "");
    EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument,
                                 AllOf(HasSubstr("Malformed"),
                                       HasSubstr(non_int_field))));
  }
}

TEST(ParseImpersonatedServiceAccountCredentials,
     TopLevelUniverseDomainPropagatedToSourceCredentials) {
  nlohmann::json json = nlohmann::json::parse(kFullValidConfig);
  json["universe_domain"] = "my-tpc-universe.com";
  json["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> actual =
      ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data");
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->service_account, "sa3@developer.gserviceaccount.com");
  EXPECT_EQ(actual->universe_domain, "my-tpc-universe.com");
  nlohmann::json source_json =
      nlohmann::json::parse(actual->source_credentials);
  EXPECT_EQ(source_json.value("universe_domain", ""), "my-tpc-universe.com");
}

TEST(ParseImpersonatedServiceAccountCredentials,
     UniverseDomainDerivedFromUrlWhenTopLevelOmitted) {
  nlohmann::json json = nlohmann::json::parse(kFullValidConfig);
  json["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> actual =
      ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data");
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->universe_domain, "my-tpc-universe.com");
  nlohmann::json source_json =
      nlohmann::json::parse(actual->source_credentials);
  EXPECT_EQ(source_json.value("universe_domain", ""), "my-tpc-universe.com");
}

TEST(ParseImpersonatedServiceAccountCredentials,
     UrlNormalizationAndGenerateIdToken) {
  struct Case {
    std::string url;
    std::string expected_universe_domain;
  };
  std::vector<Case> const cases = {
      {
          "HTTPS://IAMCREDENTIALS.MY-TPC.COM:443/v1/projects/-/"
          "serviceAccounts/sa3@developer.gserviceaccount.com:"
          "generateAccessToken",
          "my-tpc.com",
      },
      {
          "https://iamcredentials.my-tpc.com./v1/projects/-/serviceAccounts/"
          "sa3@developer.gserviceaccount.com:generateIdToken",
          "my-tpc.com",
      },
  };
  for (Case const& test_case : cases) {
    nlohmann::json json = nlohmann::json::parse(kFullValidConfig);
    json["service_account_impersonation_url"] = test_case.url;
    StatusOr<ImpersonatedServiceAccountCredentialsInfo> actual =
        ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data");
    ASSERT_THAT(actual, IsOk()) << "url=" << test_case.url;
    EXPECT_EQ(actual->service_account, "sa3@developer.gserviceaccount.com");
    EXPECT_EQ(actual->universe_domain, test_case.expected_universe_domain);
  }
}

TEST(ParseImpersonatedServiceAccountCredentials,
     MatchingExplicitSourceUniverseDomainSucceeds) {
  nlohmann::json json = nlohmann::json::parse(kFullValidConfig);
  json["universe_domain"] = "my-tpc-universe.com";
  json["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  json["source_credentials"]["universe_domain"] = "my-tpc-universe.com";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> actual =
      ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data");
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->universe_domain, "my-tpc-universe.com");
}

TEST(ParseImpersonatedServiceAccountCredentials, InvalidUniverseDomainField) {
  nlohmann::json empty_top = nlohmann::json::parse(kFullValidConfig);
  empty_top["universe_domain"] = "";
  EXPECT_THAT(
      ParseImpersonatedServiceAccountCredentials(empty_top.dump(), "test-data"),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("universe_domain field in credentials file cannot be "
                         "empty")));

  nlohmann::json bad_type_top = nlohmann::json::parse(kFullValidConfig);
  bad_type_top["universe_domain"] = 42;
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(bad_type_top.dump(),
                                                         "test-data"),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Invalid type for universe_domain field")));

  nlohmann::json empty_source = nlohmann::json::parse(kFullValidConfig);
  empty_source["source_credentials"]["universe_domain"] = "";
  EXPECT_THAT(
      ParseImpersonatedServiceAccountCredentials(empty_source.dump(),
                                                 "test-data"),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("universe_domain field in credentials file cannot be "
                         "empty")));

  nlohmann::json bad_type_source = nlohmann::json::parse(kFullValidConfig);
  bad_type_source["source_credentials"]["universe_domain"] = true;
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(bad_type_source.dump(),
                                                         "test-data"),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Invalid type for universe_domain field")));
}

TEST(ParseImpersonatedServiceAccountCredentials, UniverseDomainMismatchesFail) {
  // Top-level universe_domain disagrees with URL host.
  nlohmann::json top_vs_url = nlohmann::json::parse(kFullValidConfig);
  top_vs_url["universe_domain"] = "my-tpc-universe.com";
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(top_vs_url.dump(),
                                                         "test-data"),
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Universe domain mismatch"),
                             HasSubstr("my-tpc-universe.com"),
                             HasSubstr("googleapis.com"))));

  // Top-level GDU disagrees with TPC URL host.
  nlohmann::json gdu_top_vs_tpc_url = nlohmann::json::parse(kFullValidConfig);
  gdu_top_vs_tpc_url["universe_domain"] = "googleapis.com";
  gdu_top_vs_tpc_url["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(
                  gdu_top_vs_tpc_url.dump(), "test-data"),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Universe domain mismatch")));

  // Source universe_domain disagrees with URL host (top-level omitted).
  nlohmann::json url_vs_source = nlohmann::json::parse(kFullValidConfig);
  url_vs_source["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  url_vs_source["source_credentials"]["universe_domain"] = "googleapis.com";
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(url_vs_source.dump(),
                                                         "test-data"),
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Universe domain mismatch"),
                             HasSubstr("source_credentials"))));

  // Source TPC universe_domain disagrees with GDU URL host.
  nlohmann::json gdu_url_vs_tpc_source =
      nlohmann::json::parse(kFullValidConfig);
  gdu_url_vs_tpc_source["source_credentials"]["universe_domain"] =
      "my-tpc-universe.com";
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(
                  gdu_url_vs_tpc_source.dump(), "test-data"),
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Universe domain mismatch"),
                             HasSubstr("source_credentials"))));
}

TEST(ParseImpersonatedServiceAccountCredentials, MalformedImpersonationUrls) {
  std::string const path =
      "/v1/projects/-/serviceAccounts/"
      "sa@p.iam.gserviceaccount.com:generateAccessToken";
  std::string const missing_sa_path =
      "/v1/projects/-/serviceAccounts/:generateAccessToken";
  std::vector<std::string> const bad_urls = {
      "http://iamcredentials.googleapis.com" + path,
      "https://evil.example.com" + path,
      "https://iamcredentials.googleapis.com:8443" + path,
      "https://iamcredentials.googleapis.com@evil.com" + path,
      "https://iamcredentials." + path,
      "https://iamcredentials..googleapis.com" + path,
      "https://iamcredentials.-bad.com" + path,
      "https://iamcredentials.googleapis.com.." + path,
      "https://iamcredentials.googleapis.com",
      "https://iamcredentials.googleapis.com/",
      "https://iamcredentials.googleapis.com" + missing_sa_path,
      "https://iamcredentials.googleapis.com" + path + "?foo=bar",
      "https://iamcredentials.googleapis.com" + path + "#frag",
  };
  for (std::string const& url : bad_urls) {
    nlohmann::json json = nlohmann::json::parse(kFullValidConfig);
    json["service_account_impersonation_url"] = url;
    EXPECT_THAT(
        ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data"),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Malformed"),
                       HasSubstr("service_account_impersonation_url"))))
        << "url=" << url;
  }
}

TEST(ParseImpersonatedServiceAccountCredentials,
     CanonicalizesUniverseDomainCasing) {
  nlohmann::json json = nlohmann::json::parse(kFullValidConfig);
  json["universe_domain"] = "GOOGLEAPIS.COM";
  json["source_credentials"]["universe_domain"] = "GoogleAPIs.Com";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> actual =
      ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data");
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->universe_domain, "googleapis.com");
  nlohmann::json source_json =
      nlohmann::json::parse(actual->source_credentials);
  EXPECT_EQ(source_json.value("universe_domain", ""), "googleapis.com");

  nlohmann::json tpc = nlohmann::json::parse(kFullValidConfig);
  tpc["universe_domain"] = "MY-TPC-UNIVERSE.COM";
  tpc["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  tpc["source_credentials"]["universe_domain"] = "My-Tpc-Universe.Com";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> tpc_actual =
      ParseImpersonatedServiceAccountCredentials(tpc.dump(), "test-data");
  ASSERT_THAT(tpc_actual, IsOk());
  EXPECT_EQ(tpc_actual->universe_domain, "my-tpc-universe.com");
  nlohmann::json tpc_source =
      nlohmann::json::parse(tpc_actual->source_credentials);
  EXPECT_EQ(tpc_source.value("universe_domain", ""), "my-tpc-universe.com");
}

TEST(ParseImpersonatedServiceAccountCredentials, RejectsMtlsAndRegionalHosts) {
  std::string const path =
      "/v1/projects/-/serviceAccounts/"
      "sa@p.iam.gserviceaccount.com:generateAccessToken";
  std::vector<std::string> const unsupported_urls = {
      "https://iamcredentials.mtls.googleapis.com" + path,
      "https://iamcredentials.mtls.my-tpc-universe.com" + path,
      "https://iamcredentials.us-central1.rep.googleapis.com" + path,
      "https://iamcredentials.us-central1.rep.mtls.googleapis.com" + path,
      "https://iamcredentials.us-central1.rep.my-tpc-universe.com" + path,
      "https://iamcredentials.rep.googleapis.com" + path,
  };
  for (std::string const& url : unsupported_urls) {
    nlohmann::json json = nlohmann::json::parse(kFullValidConfig);
    json["service_account_impersonation_url"] = url;
    EXPECT_THAT(
        ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data"),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Malformed"),
                       HasSubstr("service_account_impersonation_url"),
                       HasSubstr("mTLS and regional hosts are not supported"))))
        << "url=" << url;
  }
}

class MockMinimalIamCredentialsRest : public MinimalIamCredentialsRest {
 public:
  MOCK_METHOD(StatusOr<google::cloud::AccessToken>, GenerateAccessToken,
              (GenerateAccessTokenRequest const&), (override));
  MOCK_METHOD(StatusOr<AllowedLocationsResponse>, AllowedLocations,
              (ServiceAccountAllowedLocationsRequest const&), (override));
  MOCK_METHOD(StatusOr<AllowedLocationsResponse>, AllowedLocations,
              (WorkloadIdentityAllowedLocationsRequest const&), (override));
  MOCK_METHOD(StatusOr<AllowedLocationsResponse>, AllowedLocations,
              (WorkforceIdentityAllowedLocationsRequest const&), (override));
  MOCK_METHOD(StatusOr<std::string>, universe_domain, (Options const& options),
              (override, const));
};

MATCHER_P(RequestServiceAccountEmailIs, email, "has service account email") {
  return email == arg.service_account_email;
}

TEST(ImpersonateServiceAccountCredentialsTest, Basic) {
  auto const now = std::chrono::system_clock::now();

  auto constexpr kExpectedUniverseDomain = "my-ud.net";
  StatusOr<std::string> universe_domain{kExpectedUniverseDomain};
  auto mock = std::make_shared<MockMinimalIamCredentialsRest>();
  EXPECT_CALL(*mock, GenerateAccessToken)
      .WillOnce(
          Return(make_status_or(AccessToken{"token1", now + minutes(30)})))
      .WillOnce(Return(Status(StatusCode::kPermissionDenied, "")));
  EXPECT_CALL(*mock, universe_domain).WillRepeatedly(Return(universe_domain));

  auto config = google::cloud::internal::ImpersonateServiceAccountConfig(
      google::cloud::MakeGoogleDefaultCredentials(),
      "test-only-invalid@test.invalid",
      Options{}.set<AccessTokenLifetimeOption>(std::chrono::minutes(15)));

  ImpersonateServiceAccountCredentials under_test(config, mock);

  EXPECT_THAT(under_test.universe_domain(),
              IsOkAndHolds(kExpectedUniverseDomain));
  EXPECT_THAT(under_test.universe_domain({}),
              IsOkAndHolds(kExpectedUniverseDomain));

  auto token = under_test.GetToken(now + minutes(1));
  ASSERT_THAT(token, IsOk());
  EXPECT_THAT(token->token, "token1");

  token = under_test.GetToken(now + minutes(45));
  ASSERT_THAT(token, StatusIs(StatusCode::kPermissionDenied));
  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  EXPECT_THAT(
      under_test.AllowedLocationsRequest(),
      VariantWith<ServiceAccountAllowedLocationsRequest>(
          RequestServiceAccountEmailIs("test-only-invalid@test.invalid")));
#else
  EXPECT_THAT(under_test.AllowedLocationsRequest(),
              VariantWith<std::monostate>(std::monostate()));
#endif
}

TEST(ParseImpersonatedServiceAccountCredentialsWithoutAction, Success) {
  auto actual = ParseImpersonatedServiceAccountCredentials(
      kFullValidConfigNoAction, "test-data");
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(actual->service_account, "sa3@developer.gserviceaccount.com");
  EXPECT_EQ(actual->universe_domain, "googleapis.com");
  EXPECT_THAT(actual->delegates,
              ElementsAre("sa1@developer.gserviceaccount.com",
                          "sa2@developer.gserviceaccount.com"));
  EXPECT_THAT(actual->quota_project_id, Optional<std::string>("my-project"));
  EXPECT_THAT(actual->source_credentials,
              AllOf(HasSubstr("type"), HasSubstr("authorized_user")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

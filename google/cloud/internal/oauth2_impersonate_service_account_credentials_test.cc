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
#include "google/cloud/credentials.h"
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/oauth2_decorate_credentials.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/types/span.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::AccessToken;
using ::google::cloud::AccessTokenLifetimeOption;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::ScopedEnvironment;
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
  json["universe_domain"] = "test-ud.net";
  json["service_account_impersonation_url"] =
      "https://iamcredentials.test-ud.net/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> actual =
      ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data");
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->service_account, "sa3@developer.gserviceaccount.com");
  EXPECT_EQ(actual->universe_domain, "test-ud.net");
  nlohmann::json source_json =
      nlohmann::json::parse(actual->source_credentials);
  EXPECT_EQ(source_json.value("universe_domain", ""), "test-ud.net");
}

TEST(ParseImpersonatedServiceAccountCredentials,
     UniverseDomainDerivedFromUrlWhenTopLevelOmitted) {
  nlohmann::json json = nlohmann::json::parse(kFullValidConfig);
  json["service_account_impersonation_url"] =
      "https://iamcredentials.test-ud.net/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> actual =
      ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data");
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->universe_domain, "test-ud.net");
  nlohmann::json source_json =
      nlohmann::json::parse(actual->source_credentials);
  EXPECT_EQ(source_json.value("universe_domain", ""), "test-ud.net");
}

TEST(ParseImpersonatedServiceAccountCredentials,
     UrlNormalizationAndGenerateIdToken) {
  struct Case {
    std::string url;
    std::string expected_universe_domain;
  };
  std::vector<Case> const cases = {
      {
          "HTTPS://IAMCREDENTIALS.TEST-UD.NET:443/v1/projects/-/"
          "serviceAccounts/sa3@developer.gserviceaccount.com:"
          "generateAccessToken",
          "test-ud.net",
      },
      {
          "https://iamcredentials.test-ud.net./v1/projects/-/serviceAccounts/"
          "sa3@developer.gserviceaccount.com:generateIdToken",
          "test-ud.net",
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
  json["universe_domain"] = "test-ud.net";
  json["service_account_impersonation_url"] =
      "https://iamcredentials.test-ud.net/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  json["source_credentials"]["universe_domain"] = "test-ud.net";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> actual =
      ParseImpersonatedServiceAccountCredentials(json.dump(), "test-data");
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->universe_domain, "test-ud.net");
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
  top_vs_url["universe_domain"] = "test-ud.net";
  EXPECT_THAT(
      ParseImpersonatedServiceAccountCredentials(top_vs_url.dump(),
                                                 "test-data"),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Universe domain mismatch"),
                     HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));

  // Top-level GDU disagrees with non-default universe URL host.
  nlohmann::json gdu_top_vs_non_default_url =
      nlohmann::json::parse(kFullValidConfig);
  gdu_top_vs_non_default_url["universe_domain"] = "googleapis.com";
  gdu_top_vs_non_default_url["service_account_impersonation_url"] =
      "https://iamcredentials.test-ud.net/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(
                  gdu_top_vs_non_default_url.dump(), "test-data"),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Universe domain mismatch")));

  // Source universe_domain disagrees with URL host (top-level omitted).
  nlohmann::json url_vs_source = nlohmann::json::parse(kFullValidConfig);
  url_vs_source["service_account_impersonation_url"] =
      "https://iamcredentials.test-ud.net/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  url_vs_source["source_credentials"]["universe_domain"] = "googleapis.com";
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(url_vs_source.dump(),
                                                         "test-data"),
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Universe domain mismatch"),
                             HasSubstr("source_credentials"))));

  // Source non-default universe_domain disagrees with GDU URL host.
  nlohmann::json gdu_url_vs_non_default_source =
      nlohmann::json::parse(kFullValidConfig);
  gdu_url_vs_non_default_source["source_credentials"]["universe_domain"] =
      "test-ud.net";
  EXPECT_THAT(ParseImpersonatedServiceAccountCredentials(
                  gdu_url_vs_non_default_source.dump(), "test-data"),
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

  nlohmann::json non_default = nlohmann::json::parse(kFullValidConfig);
  non_default["universe_domain"] = "TEST-UD.NET";
  non_default["service_account_impersonation_url"] =
      "https://iamcredentials.test-ud.net/v1/projects/-/"
      "serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken";
  non_default["source_credentials"]["universe_domain"] = "Test-Ud.Net";
  StatusOr<ImpersonatedServiceAccountCredentialsInfo> non_default_actual =
      ParseImpersonatedServiceAccountCredentials(non_default.dump(),
                                                 "test-data");
  ASSERT_THAT(non_default_actual, IsOk());
  EXPECT_EQ(non_default_actual->universe_domain, "test-ud.net");
  nlohmann::json non_default_source =
      nlohmann::json::parse(non_default_actual->source_credentials);
  EXPECT_EQ(non_default_source.value("universe_domain", ""), "test-ud.net");
}

TEST(ParseImpersonatedServiceAccountCredentials, RejectsMtlsAndRegionalHosts) {
  std::string const path =
      "/v1/projects/-/serviceAccounts/"
      "sa@p.iam.gserviceaccount.com:generateAccessToken";
  std::vector<std::string> const unsupported_urls = {
      "https://iamcredentials.mtls.googleapis.com" + path,
      "https://iamcredentials.mtls.test-ud.net" + path,
      "https://iamcredentials.us-central1.rep.googleapis.com" + path,
      "https://iamcredentials.us-central1.rep.mtls.googleapis.com" + path,
      "https://iamcredentials.us-central1.rep.test-ud.net" + path,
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

constexpr char kP12KeyFileBase64[] =
    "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"
    "OHKtH9wCa2HvAgIIAA==";

TEST(ImpersonateServiceAccountCredentialsTest,
     ForwardsUniverseDomainToBaseP12Credentials) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  static auto generator =
      google::cloud::internal::DefaultPRNG(std::random_device{}());
  struct ScopedTempFile {
    std::string path;
    explicit ScopedTempFile(std::string p) : path(std::move(p)) {}
    ScopedTempFile(ScopedTempFile const&) = delete;
    ScopedTempFile& operator=(ScopedTempFile const&) = delete;
    ~ScopedTempFile() {
      if (!path.empty()) (void)std::remove(path.c_str());
    }
  } const p12_file{google::cloud::internal::PathAppend(
      ::testing::TempDir(),
      google::cloud::internal::Sample(generator, 16,
                                      "abcdefghijklmnopqrstuvwxyz0123456789") +
          ".p12")};
  StatusOr<std::vector<std::uint8_t>> bytes =
      google::cloud::internal::Base64DecodeToBytes(kP12KeyFileBase64);
  ASSERT_THAT(bytes, IsOk());
  {
    std::ofstream ofs(p12_file.path, std::ios::binary);
    ofs.write(reinterpret_cast<char const*>(bytes->data()),
              static_cast<std::streamsize>(bytes->size()));
  }

  ::testing::MockFunction<std::unique_ptr<rest_internal::RestClient>(
      Options const&)>
      mock_client_factory;
  EXPECT_CALL(mock_client_factory, Call).Times(0);

  google::cloud::internal::ImpersonateServiceAccountConfig const config(
      google::cloud::MakeServiceAccountCredentialsFromFile(p12_file.path),
      "test-only-invalid@test.invalid",
      Options{}.set<google::cloud::internal::UniverseDomainOption>(
          "my-ud.net"));
  ImpersonateServiceAccountCredentials under_test(
      config, mock_client_factory.AsStdFunction());

  EXPECT_THAT(under_test.GetToken(std::chrono::system_clock::now()),
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
}

TEST(ImpersonateServiceAccountCredentialsTest,
     DropsRefreshCredentialsDecoratorOptionInMakeStub) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  for (bool const with_base : {true, false}) {
    SCOPED_TRACE(with_base ? "with base credentials" : "null base credentials");
    int factory_calls = 0;
    std::weak_ptr<int> weak_sentinel;
    std::unique_ptr<ImpersonateServiceAccountCredentials> under_test;
    {
      auto sentinel = std::make_shared<int>(42);
      weak_sentinel = sentinel;
      Options const opts = Options{}.set<RefreshCredentialsDecoratorOption>(
          [s = std::move(sentinel)](std::shared_ptr<Credentials> impl) {
            (void)s;
            return impl;
          });
      std::shared_ptr<google::cloud::Credentials> base_creds =
          with_base ? MakeAccessTokenCredentials("base-token",
                                                 now + std::chrono::hours(1))
                    : nullptr;
      google::cloud::internal::ImpersonateServiceAccountConfig const config(
          std::move(base_creds), "target@example.iam.gserviceaccount.com",
          opts);
      HttpClientFactory const factory =
          [&factory_calls](Options const& factory_opts)
          -> std::unique_ptr<rest_internal::RestClient> {
        ++factory_calls;
        EXPECT_FALSE(factory_opts.has<RefreshCredentialsDecoratorOption>());
        auto mock_client = std::make_unique<testing_util::MockRestClient>();
        EXPECT_CALL(
            *mock_client,
            Post(::testing::_, ::testing::_,
                 ::testing::A<std::vector<absl::Span<char const>> const&>()))
            .WillOnce([](auto&, auto const&, auto const&) {
              return StatusOr<std::unique_ptr<rest_internal::RestResponse>>(
                  Status(StatusCode::kUnavailable, "mock-iam-error"));
            });
        return mock_client;
      };
      under_test = std::make_unique<ImpersonateServiceAccountCredentials>(
          config, factory);
    }
    EXPECT_TRUE(weak_sentinel.expired());
    StatusOr<AccessToken> token = under_test->GetToken(now);
    EXPECT_THAT(token, StatusIs(with_base ? StatusCode::kUnavailable
                                          : StatusCode::kInvalidArgument));
    EXPECT_EQ(factory_calls, with_base ? 1 : 0);
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

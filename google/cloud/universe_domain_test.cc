// Copyright 2024 Google LLC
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

#include "google/cloud/universe_domain.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_authorized_user_credentials.h"
#include "google/cloud/internal/oauth2_google_application_default_credentials_file.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <chrono>
#include <fstream>
#include <optional>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::Eq;
using ::testing::NotNull;

auto constexpr kAuthorizedUserCredContents = R"""({
  "client_id": "test-invalid-test-invalid.apps.googleusercontent.com",
  "client_secret": "invalid-invalid-invalid",
  "refresh_token": "1/test-test-test",
  "type": "authorized_user"
})""";

std::string TempFileName() {
  static auto generator =
      google::cloud::internal::DefaultPRNG(std::random_device{}());
  return google::cloud::internal::PathAppend(
      ::testing::TempDir(),
      ::google::cloud::internal::Sample(
          generator, 16, "abcdefghijlkmnopqrstuvwxyz0123456789") +
          ".json");
}

/// @test AuthorizedUser credentials without an explicit universe_domain should
/// return the Google Default Universe (GDU).
TEST(AddUniverseDomainOption, GoogleDefaultCredentialsAuthorizedUser) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const filename = TempFileName();
  std::ofstream(filename) << kAuthorizedUserCredContents;
  auto const env =
      ScopedEnvironment(oauth2_internal::GoogleAdcEnvVar(), filename.c_str());
  auto result_options = AddUniverseDomainOption(Options{});
  (void)std::remove(filename.c_str());

  ASSERT_STATUS_OK(result_options);
  auto creds = result_options->get<UnifiedCredentialsOption>();
  EXPECT_THAT(creds.get(), NotNull());
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("googleapis.com"));
}

auto constexpr kServiceAccountCredContents = R"""({
    "type": "service_account",
    "project_id": "foo-project",
    "private_key_id": "a1a111aa1111a11a11a11aa111a111a1a1111111",
    "private_key": "-----BEGIN PRIVATE KEY-----\nMIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCltiF2oP3KJJ+S\ntTc1McylY+TuAi3AdohX7mmqIjd8a3eBYDHs7FlnUrFC4CRijCr0rUqYfg2pmk4a\n6TaKbQRAhWDJ7XD931g7EBvCtd8+JQBNWVKnP9ByJUaO0hWVniM50KTsWtyX3up/\nfS0W2R8Cyx4yvasE8QHH8gnNGtr94iiORDC7De2BwHi/iU8FxMVJAIyDLNfyk0hN\neheYKfIDBgJV2v6VaCOGWaZyEuD0FJ6wFeLybFBwibrLIBE5Y/StCrZoVZ5LocFP\nT4o8kT7bU6yonudSCyNMedYmqHj/iF8B2UN1WrYx8zvoDqZk0nxIglmEYKn/6U7U\ngyETGcW9AgMBAAECggEAC231vmkpwA7JG9UYbviVmSW79UecsLzsOAZnbtbn1VLT\nPg7sup7tprD/LXHoyIxK7S/jqINvPU65iuUhgCg3Rhz8+UiBhd0pCH/arlIdiPuD\n2xHpX8RIxAq6pGCsoPJ0kwkHSw8UTnxPV8ZCPSRyHV71oQHQgSl/WjNhRi6PQroB\nSqc/pS1m09cTwyKQIopBBVayRzmI2BtBxyhQp9I8t5b7PYkEZDQlbdq0j5Xipoov\n9EW0+Zvkh1FGNig8IJ9Wp+SZi3rd7KLpkyKPY7BK/g0nXBkDxn019cET0SdJOHQG\nDiHiv4yTRsDCHZhtEbAMKZEpku4WxtQ+JjR31l8ueQKBgQDkO2oC8gi6vQDcx/CX\nZ23x2ZUyar6i0BQ8eJFAEN+IiUapEeCVazuxJSt4RjYfwSa/p117jdZGEWD0GxMC\n+iAXlc5LlrrWs4MWUc0AHTgXna28/vii3ltcsI0AjWMqaybhBTTNbMFa2/fV2OX2\nUimuFyBWbzVc3Zb9KAG4Y7OmJQKBgQC5324IjXPq5oH8UWZTdJPuO2cgRsvKmR/r\n9zl4loRjkS7FiOMfzAgUiXfH9XCnvwXMqJpuMw2PEUjUT+OyWjJONEK4qGFJkbN5\n3ykc7p5V7iPPc7Zxj4mFvJ1xjkcj+i5LY8Me+gL5mGIrJ2j8hbuv7f+PWIauyjnp\nNx/0GVFRuQKBgGNT4D1L7LSokPmFIpYh811wHliE0Fa3TDdNGZnSPhaD9/aYyy78\nLkxYKuT7WY7UVvLN+gdNoVV5NsLGDa4cAV+CWPfYr5PFKGXMT/Wewcy1WOmJ5des\nAgMC6zq0TdYmMBN6WpKUpEnQtbmh3eMnuvADLJWxbH3wCkg+4xDGg2bpAoGAYRNk\nMGtQQzqoYNNSkfus1xuHPMA8508Z8O9pwKU795R3zQs1NAInpjI1sOVrNPD7Ymwc\nW7mmNzZbxycCUL/yzg1VW4P1a6sBBYGbw1SMtWxun4ZbnuvMc2CTCh+43/1l+FHe\nMmt46kq/2rH2jwx5feTbOE6P6PINVNRJh/9BDWECgYEAsCWcH9D3cI/QDeLG1ao7\nrE2NcknP8N783edM07Z/zxWsIsXhBPY3gjHVz2LDl+QHgPWhGML62M0ja/6SsJW3\nYvLLIc82V7eqcVJTZtaFkuht68qu/Jn1ezbzJMJ4YXDYo1+KFi+2CAGR06QILb+I\nlUtj+/nH3HDQjM4ltYfTPUg=\n-----END PRIVATE KEY-----\n",
    "client_email": "foo-email@foo-project.iam.gserviceaccount.com",
    "client_id": "100000000000000000001",
    "auth_uri": "https://accounts.google.com/o/oauth2/auth",
    "token_uri": "https://accounts.google.com/o/oauth2/token",
    "auth_provider_x509_cert_url": "https://www.googleapis.com/oauth2/v1/certs",
    "client_x509_cert_url": "https://www.googleapis.com/robot/v1/metadata/x509/foo-email%40foo-project.iam.gserviceaccount.com",
    "universe_domain": "test-ud.net"
})""";

/// @test ServiceAccount credentials support universe_domain and should
/// return the universe_domain, if present.
TEST(AddUniverseDomainOption, GoogleDefaultCredentialsServiceAccount) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  auto const filename = TempFileName();
  std::ofstream(filename) << kServiceAccountCredContents;
  auto const env =
      ScopedEnvironment(oauth2_internal::GoogleAdcEnvVar(), filename.c_str());
  auto result_options = AddUniverseDomainOption(Options{});
  (void)std::remove(filename.c_str());

  ASSERT_STATUS_OK(result_options);
  auto creds = result_options->get<UnifiedCredentialsOption>();
  EXPECT_THAT(creds.get(), NotNull());
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("test-ud.net"));
}

TEST(AddUniverseDomainOption, CredentialsSpecified) {
  auto expected_creds = MakeInsecureCredentials();
  auto options = Options{}.set<UnifiedCredentialsOption>(expected_creds);
  auto result_options = AddUniverseDomainOption(options);

  ASSERT_STATUS_OK(result_options);
  auto const& creds = result_options->get<UnifiedCredentialsOption>();
  EXPECT_THAT(expected_creds, Eq(creds));
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("googleapis.com"));
}

TEST(AddUniverseDomainOption, ErrorCredentials) {
  auto options =
      Options{}.set<UnifiedCredentialsOption>(internal::MakeErrorCredentials(
          internal::FailedPreconditionError("error")));
  auto result_options = AddUniverseDomainOption(options);
  EXPECT_THAT(result_options, StatusIs(StatusCode::kFailedPrecondition));
}

auto constexpr kTpcImpersonatedServiceAccountCredContents = R"""({
  "type": "impersonated_service_account",
  "universe_domain": "test-tpc.net",
  "service_account_impersonation_url": "https://iamcredentials.test-tpc.net/v1/projects/-/serviceAccounts/target@foo-project.iam.gserviceaccount.com:generateAccessToken",
  "source_credentials": {
    "type": "external_account_authorized_user",
    "audience": "//iam.googleapis.com/locations/global/workforcePools/pool-id/providers/provider-id",
    "client_id": "test-client-id",
    "client_secret": "test-client-secret",
    "refresh_token": "test-refresh-token",
    "token_url": "https://sts.test-tpc.net/v1/oauthtoken"
  }
})""";

TEST(AddUniverseDomainOption,
     GoogleDefaultCredentialsTpcImpersonatedServiceAccount) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::string const filename = TempFileName();
  std::ofstream(filename) << kTpcImpersonatedServiceAccountCredContents;
  ScopedEnvironment const env(oauth2_internal::GoogleAdcEnvVar(),
                              filename.c_str());
  StatusOr<Options> result_options = AddUniverseDomainOption(Options{});
  (void)std::remove(filename.c_str());

  ASSERT_STATUS_OK(result_options);
  EXPECT_THAT(result_options->get<UnifiedCredentialsOption>().get(), NotNull());
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("test-tpc.net"));
}

auto constexpr kAuthorizedUserCustomUniverseDomainCredContents = R"""({
  "client_id": "test-invalid-test-invalid.apps.googleusercontent.com",
  "client_secret": "invalid-invalid-invalid",
  "refresh_token": "1/test-test-test",
  "token_uri": "https://oauth2.test-ud.net/token",
  "type": "authorized_user",
  "universe_domain": "test-ud.net"
})""";

TEST(AddUniverseDomainOption,
     GoogleDefaultCredentialsAuthorizedUserWithUniverseDomain) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::string const filename = TempFileName();
  std::ofstream(filename) << kAuthorizedUserCustomUniverseDomainCredContents;
  ScopedEnvironment const env(oauth2_internal::GoogleAdcEnvVar(),
                              filename.c_str());
  StatusOr<Options> result_options = AddUniverseDomainOption(Options{});
  (void)std::remove(filename.c_str());

  ASSERT_STATUS_OK(result_options);
  EXPECT_THAT(result_options->get<UnifiedCredentialsOption>().get(), NotNull());
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("test-ud.net"));
}

TEST(AddUniverseDomainOption, AccessTokenCredentialsDefaultUniverse) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::shared_ptr<Credentials> creds = MakeAccessTokenCredentials(
      "test-token", std::chrono::system_clock::now() + std::chrono::hours(1));
  StatusOr<Options> result_options = AddUniverseDomainOption(
      Options{}.set<UnifiedCredentialsOption>(std::move(creds)));

  ASSERT_STATUS_OK(result_options);
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("googleapis.com"));
}

TEST(AddUniverseDomainOption, AccessTokenCredentialsWithUniverseDomainEnvVar) {
  std::shared_ptr<Credentials> creds;
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
    creds = MakeAccessTokenCredentials(
        "test-token", std::chrono::system_clock::now() + std::chrono::hours(1));
  }
  ScopedEnvironment const unset_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    std::nullopt);
  StatusOr<Options> result_options = AddUniverseDomainOption(
      Options{}.set<UnifiedCredentialsOption>(std::move(creds)));

  ASSERT_STATUS_OK(result_options);
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("env-ud.net"));
}

TEST(AddUniverseDomainOption, AccessTokenCredentialsWithUniverseDomain) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::shared_ptr<Credentials> creds = MakeAccessTokenCredentials(
      "test-token", std::chrono::system_clock::now() + std::chrono::hours(1),
      Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
  StatusOr<Options> result_options = AddUniverseDomainOption(
      Options{}.set<UnifiedCredentialsOption>(std::move(creds)));

  ASSERT_STATUS_OK(result_options);
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("test-ud.net"));
}

TEST(AddUniverseDomainOption, ApiKeyCredentials) {
  std::shared_ptr<Credentials> creds = MakeApiKeyCredentials("test-api-key");
  StatusOr<Options> result_options = AddUniverseDomainOption(
      Options{}.set<UnifiedCredentialsOption>(std::move(creds)));
  EXPECT_THAT(result_options, StatusIs(StatusCode::kUnimplemented));
}

// TODO(#16172): GDCH is not currently supported on Windows.
#ifndef _WIN32
auto constexpr kGdchServiceAccountCredContents = R"""({
  "project": "test-project-id",
  "private_key_id": "a1a111aa1111a11a11a11aa111a111a1a1111111",
  "private_key": "-----BEGIN EC PRIVATE KEY-----\nMHcCAQEEIDGD4hNeIBG3lo4BKS1k4jpYhbnJSZwAuUwyK8wEiOP5oAoGCCqGSM49\nAwEHoUQDQgAEWK7gDAGAAzOfl6pHhpmvjbTeUPyclQk7+HgAWE6uGUtox/U8/sQQ\nX3IM7YomoAWiNKWwBVskpXWj7L9dLkqhyQ==\n-----END EC PRIVATE KEY-----\n",
  "name": "test-service-identity",
  "ca_cert_path": "/test/ca.crt",
  "token_uri": "https://gdc.token.uri/v1/token"
})""";

TEST(AddUniverseDomainOption, GDCHServiceAccountCredentials) {
  std::shared_ptr<Credentials> creds = MakeGDCHServiceAccountCredentials(
      kGdchServiceAccountCredContents, "test-audience", Options{});
  StatusOr<Options> result_options = AddUniverseDomainOption(
      Options{}.set<UnifiedCredentialsOption>(std::move(creds)));
  EXPECT_THAT(result_options, StatusIs(StatusCode::kUnimplemented));
}
#endif

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

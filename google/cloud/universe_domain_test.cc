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
#include "google/cloud/internal/base64_transforms.h"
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
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <optional>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AllOf;
using ::testing::Eq;
using ::testing::HasSubstr;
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

auto constexpr kNonDefaultUniverseImpersonatedServiceAccountCredContents =
    R"""({
  "type": "impersonated_service_account",
  "universe_domain": "test-ud.net",
  "service_account_impersonation_url": "https://iamcredentials.test-ud.net/v1/projects/-/serviceAccounts/target@foo-project.iam.gserviceaccount.com:generateAccessToken",
  "source_credentials": {
    "type": "external_account_authorized_user",
    "audience": "//iam.googleapis.com/locations/global/workforcePools/pool-id/providers/provider-id",
    "client_id": "test-client-id",
    "client_secret": "test-client-secret",
    "refresh_token": "test-refresh-token",
    "token_url": "https://sts.test-ud.net/v1/oauthtoken"
  }
})""";

TEST(AddUniverseDomainOption,
     GoogleDefaultCredentialsNonDefaultUniverseImpersonatedServiceAccount) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::string const filename = TempFileName();
  std::ofstream(filename)
      << kNonDefaultUniverseImpersonatedServiceAccountCredContents;
  ScopedEnvironment const env(oauth2_internal::GoogleAdcEnvVar(),
                              filename.c_str());
  StatusOr<Options> result_options = AddUniverseDomainOption(Options{});
  (void)std::remove(filename.c_str());

  ASSERT_STATUS_OK(result_options);
  EXPECT_THAT(result_options->get<UnifiedCredentialsOption>().get(), NotNull());
  EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
              Eq("test-ud.net"));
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
  std::string filename = TempFileName();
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

TEST(AddUniverseDomainOption, ServiceAccountP12FileInGdu) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();

  // Explicit MakeServiceAccountCredentialsFromFile(.p12).
  {
    std::shared_ptr<Credentials> creds =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    EXPECT_THAT(GetUniverseDomain(*creds, Options{}),
                IsOkAndHolds("googleapis.com"));
    StatusOr<Options> result_options = AddUniverseDomainOption(
        Options{}.set<UnifiedCredentialsOption>(std::move(creds)));
    ASSERT_THAT(result_options, IsOk());
    EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
                Eq("googleapis.com"));
  }

  // ADC GOOGLE_APPLICATION_CREDENTIALS pointing to a .p12 file.
  {
    ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                    p12_file.path);
    EXPECT_THAT(GetUniverseDomain(*MakeGoogleDefaultCredentials(), Options{}),
                IsOkAndHolds("googleapis.com"));
    StatusOr<Options> result_options = AddUniverseDomainOption(Options{});
    ASSERT_THAT(result_options, IsOk());
    EXPECT_THAT(result_options->get<UnifiedCredentialsOption>().get(),
                NotNull());
    EXPECT_THAT(result_options->get<internal::UniverseDomainOption>(),
                Eq("googleapis.com"));
  }
}

TEST(AddUniverseDomainOption, ServiceAccountP12FileRejectsNonDefaultUniverse) {
  ScopedTempFile const p12_file = WriteTempP12File();

  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "test-ud.net");
    std::shared_ptr<Credentials> creds =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    StatusOr<Options> result_options = AddUniverseDomainOption(
        Options{}.set<UnifiedCredentialsOption>(std::move(creds)));
    EXPECT_THAT(result_options, StatusIs(StatusCode::kInvalidArgument,
                                         AllOf(HasSubstr("PKCS#12"),
                                               HasSubstr("test-ud.net"))));
  }

  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds = MakeServiceAccountCredentialsFromFile(
        p12_file.path,
        Options{}.set<internal::UniverseDomainOption>("test-ud.net"));
    StatusOr<Options> result_options = AddUniverseDomainOption(
        Options{}.set<UnifiedCredentialsOption>(std::move(creds)));
    EXPECT_THAT(result_options, StatusIs(StatusCode::kInvalidArgument,
                                         AllOf(HasSubstr("PKCS#12"),
                                               HasSubstr("test-ud.net"))));
  }

  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "test-ud.net");
    ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                    p12_file.path);
    StatusOr<Options> result_options = AddUniverseDomainOption(Options{});
    EXPECT_THAT(result_options, StatusIs(StatusCode::kInvalidArgument,
                                         AllOf(HasSubstr("PKCS#12"),
                                               HasSubstr("test-ud.net"))));
  }

  // Caller-level non-default UniverseDomainOption with explicit .p12 creds.
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    EXPECT_THAT(
        GetUniverseDomain(*creds, Options{}.set<internal::UniverseDomainOption>(
                                      "test-ud.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(
        AddUniverseDomainOption(
            Options{}
                .set<UnifiedCredentialsOption>(std::move(creds))
                .set<internal::UniverseDomainOption>("test-ud.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
  }

  // Caller-level empty UniverseDomainOption with explicit .p12 creds.
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds =
        MakeServiceAccountCredentialsFromFile(p12_file.path);
    EXPECT_THAT(GetUniverseDomain(
                    *creds, Options{}.set<internal::UniverseDomainOption>("")),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
    EXPECT_THAT(AddUniverseDomainOption(
                    Options{}
                        .set<UnifiedCredentialsOption>(std::move(creds))
                        .set<internal::UniverseDomainOption>("")),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }

  // Caller-level non-default and empty UniverseDomainOption with explicit ADC
  // pointing to a .p12 file.
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                    p12_file.path);
    std::shared_ptr<Credentials> creds = MakeGoogleDefaultCredentials();
    EXPECT_THAT(
        GetUniverseDomain(*creds, Options{}.set<internal::UniverseDomainOption>(
                                      "test-ud.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(GetUniverseDomain(
                    *creds, Options{}.set<internal::UniverseDomainOption>("")),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
    EXPECT_THAT(
        AddUniverseDomainOption(
            Options{}
                .set<UnifiedCredentialsOption>(creds)
                .set<internal::UniverseDomainOption>("test-ud.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(AddUniverseDomainOption(
                    Options{}
                        .set<UnifiedCredentialsOption>(std::move(creds))
                        .set<internal::UniverseDomainOption>("")),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
    EXPECT_THAT(
        AddUniverseDomainOption(
            Options{}.set<internal::UniverseDomainOption>("test-ud.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("PKCS#12"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(AddUniverseDomainOption(
                    Options{}.set<internal::UniverseDomainOption>("")),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

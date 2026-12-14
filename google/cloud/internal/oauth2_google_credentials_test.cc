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

#include "google/cloud/internal/oauth2_google_credentials.h"
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/compute_engine_util.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/format_time_point.h"
#include "google/cloud/internal/oauth2_anonymous_credentials.h"
#include "google/cloud/internal/oauth2_authorized_user_credentials.h"
#include "google/cloud/internal/oauth2_compute_engine_credentials.h"
#include "google/cloud/internal/oauth2_external_account_credentials.h"
#include "google/cloud/internal/oauth2_google_application_default_credentials_file.h"
#include "google/cloud/internal/oauth2_impersonate_service_account_credentials.h"
#include "google/cloud/internal/oauth2_service_account_credentials.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/internal/rest_request.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/testing_util/mock_http_payload.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/mock_rest_response.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <cstdio>
#include <fstream>
#include <optional>
#include <string_view>
#include <vector>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::rest_internal::RestContext;
using ::google::cloud::rest_internal::RestRequest;
using ::google::cloud::rest_internal::RestResponse;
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
using ::testing::Contains;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::NotNull;
using ::testing::Return;
using ::testing::WhenDynamicCastTo;

using MockHttpClientFactory =
    ::testing::MockFunction<std::unique_ptr<rest_internal::RestClient>(
        Options const&)>;

class GoogleCredentialsTest : public ::testing::Test {
 public:
  // Make sure other higher-precedence credentials (ADC env var, gcloud ADC from
  // well-known path) aren't loaded.
  GoogleCredentialsTest()
      : home_env_var_(GoogleAdcHomeEnvVar(), {}),
        adc_env_var_(GoogleAdcEnvVar(), {}),
        ud_env_var_("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt) {}

 protected:
  ScopedEnvironment home_env_var_;
  ScopedEnvironment adc_env_var_;
  ScopedEnvironment ud_env_var_;
};

auto constexpr kAuthorizedUserCredContents = R"""({
  "client_id": "test-invalid-test-invalid.apps.googleusercontent.com",
  "client_secret": "invalid-invalid-invalid",
  "refresh_token": "1/test-test-test",
  "type": "authorized_user"
})""";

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
    "client_x509_cert_url": "https://www.googleapis.com/robot/v1/metadata/x509/foo-email%40foo-project.iam.gserviceaccount.com"
})""";

auto constexpr kExternalAccountContents = R"""({
  "type": "external_account",
  "audience": "test-audience",
  "subject_token_type": "test-subject-token-type",
  "token_url": "https://sts.example.com/",
  "credential_source": {"url": "https://subject.example.com/"}
})""";

auto constexpr kExternalAccountAuthorizedUserContents = R"""({
  "type": "external_account_authorized_user",
  "audience": "//iam.googleapis.com/locations/global/workforcePools/pool-id/providers/provider-id",
  "client_id": "test-client-id",
  "client_secret": "test-client-secret",
  "refresh_token": "test-refresh-token",
  "token_url": "https://sts.example.com/v1/oauthtoken"
})""";

auto constexpr kImpersonatedServiceAccountContents = R"""({
  "service_account_impersonation_url": "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/sa3@developer.gserviceaccount.com:generateAccessToken",
  "delegates": [
    "sa1@developer.gserviceaccount.com",
    "sa2@developer.gserviceaccount.com"
  ],
  "source_credentials": {
    "client_id": "test-invalid-test-invalid.apps.googleusercontent.com",
    "client_secret": "invalid-invalid-invalid",
    "refresh_token": "1/test-test-test",
    "type": "authorized_user"
  },
  "type": "impersonated_service_account"
})""";

std::string TempDirName() {
  static auto generator =
      google::cloud::internal::DefaultPRNG(std::random_device{}());
  return google::cloud::internal::PathAppend(
      ::testing::TempDir(),
      ::google::cloud::internal::Sample(
          generator, 16, "abcdefghijlkmnopqrstuvwxyz0123456789"));
}

std::string TempFileName() { return TempDirName() + ".json"; }

int MakeDir(std::string const& path) {
#ifdef _WIN32
  return _mkdir(path.c_str());
#else
  return mkdir(path.c_str(), 0700);
#endif
}

int RemoveDir(std::string const& path) {
#ifdef _WIN32
  return _rmdir(path.c_str());
#else
  return rmdir(path.c_str());
#endif
}

class ScopedGcloudAdcFile {
 public:
  explicit ScopedGcloudAdcFile(std::string_view contents)
      : root_(TempDirName()), home_env_(GoogleAdcHomeEnvVar(), root_) {
    EXPECT_EQ(MakeDir(root_), 0);
#ifdef _WIN32
    std::string const gcloud_dir = root_ + "/gcloud";
    EXPECT_EQ(MakeDir(gcloud_dir), 0);
    dirs_ = {gcloud_dir, root_};
    path_ = gcloud_dir + "/application_default_credentials.json";
#else
    std::string const config_dir = root_ + "/.config";
    std::string const gcloud_dir = config_dir + "/gcloud";
    EXPECT_EQ(MakeDir(config_dir), 0);
    EXPECT_EQ(MakeDir(gcloud_dir), 0);
    dirs_ = {gcloud_dir, config_dir, root_};
    path_ = gcloud_dir + "/application_default_credentials.json";
#endif
    std::ofstream(path_) << contents;
  }

  ~ScopedGcloudAdcFile() {
    (void)std::remove(path_.c_str());
    for (std::string const& dir : dirs_) {
      (void)RemoveDir(dir);
    }
  }

  ScopedGcloudAdcFile(ScopedGcloudAdcFile const&) = delete;
  ScopedGcloudAdcFile& operator=(ScopedGcloudAdcFile const&) = delete;

 private:
  std::string root_;
  ScopedEnvironment home_env_;
  std::vector<std::string> dirs_;
  std::string path_;
};

/**
 * @test Verify `GoogleDefaultCredentials()` loads authorized user credentials.
 *
 * This test only verifies the right type of object is created, the unit tests
 * for `AuthorizedUserCredentials` already check that once loaded the class
 * works correctly. Testing here would be redundant. Furthermore, calling
 * `AuthenticationHeader()` initiates the key verification workflow, that
 * requires valid keys and contacting Google's production servers, and would
 * make this an integration test.
 */
TEST_F(GoogleCredentialsTest, LoadValidAuthorizedUserCredentialsViaEnvVar) {
  auto const filename = TempFileName();
  std::ofstream(filename) << kAuthorizedUserCredContents;
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  // Test that the authorized user credentials are loaded as the default when
  // specified via the well-known environment variable.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<AuthorizedUserCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest, LoadValidAuthorizedUserCredentialsViaGcloudFile) {
  ScopedGcloudAdcFile const gcloud_file(kAuthorizedUserCredContents);
  // Test that the authorized user credentials are loaded as the default when
  // stored in the well-known gcloud ADC file path.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<AuthorizedUserCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest, LoadValidExternalAccountCredentialsViaEnvVar) {
  auto const filename = TempFileName();
  std::ofstream(filename) << kExternalAccountContents;
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  // Test that the authorized user credentials are loaded as the default when
  // specified via the well-known environment variable.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<ExternalAccountCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest,
       LoadValidExternalAccountCredentialsViaGcloudFile) {
  ScopedGcloudAdcFile const gcloud_file(kExternalAccountContents);

  // Test that the external account credentials are loaded as the default when
  // stored in the well-known gcloud ADC file path.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<ExternalAccountCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest,
       LoadValidExternalAccountAuthorizedUserCredentialsViaEnvVar) {
  auto const filename = TempFileName();
  std::ofstream(filename) << kExternalAccountAuthorizedUserContents;
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<ExternalAccountCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest,
       LoadValidExternalAccountAuthorizedUserCredentialsViaGcloudFile) {
  ScopedGcloudAdcFile const gcloud_file(kExternalAccountAuthorizedUserContents);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<ExternalAccountCredentials*>(NotNull()));
}

/**
 * @test Verify `GoogleDefaultCredentials()` loads service account credentials.
 *
 * This test only verifies the right type of object is created, the unit tests
 * for `ServiceAccountCredentials` already check that once loaded the class
 * works correctly. Testing here would be redundant. Furthermore, calling
 * `AuthenticationHeader()` initiates the key verification workflow, that
 * requires valid keys and contacting Google's production servers, and would
 * make this an integration test.
 */

TEST_F(GoogleCredentialsTest, LoadValidServiceAccountCredentialsViaEnvVar) {
  auto const filename = TempFileName();
  std::ofstream(filename) << kServiceAccountCredContents;
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  // Test that the service account credentials are loaded as the default when
  // specified via the well-known environment variable.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<ServiceAccountCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest, LoadValidServiceAccountCredentialsViaGcloudFile) {
  ScopedGcloudAdcFile const gcloud_file(kServiceAccountCredContents);

  // Test that the service account credentials are loaded as the default when
  // stored in the well-known gcloud ADC file path.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<ServiceAccountCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest,
       LoadValidImpersonatedServiceAccountCredentialsViaEnvVar) {
  auto const filename = TempFileName();
  std::ofstream(filename) << kImpersonatedServiceAccountContents;
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  // Test that the impersonated service account credentials are loaded as the
  // default when specified via the well-known environment variable.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(
      creds->get(),
      WhenDynamicCastTo<ImpersonateServiceAccountCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest,
       LoadValidImpersonatedServiceAccountCredentialsViaGcloudFile) {
  ScopedGcloudAdcFile const gcloud_file(kImpersonatedServiceAccountContents);

  // Test that the impersonated service account credentials are loaded as the
  // default when stored in the well-known gcloud ADC file path.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(
      creds->get(),
      WhenDynamicCastTo<ImpersonateServiceAccountCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest, LoadComputeEngineCredentialsFromADCFlow) {
  // Developers may have an ADC file in $HOME/.config/gcloud, point the home
  // env var at a non-existent directory so no gcloud ADC file is found.
  ScopedEnvironment const env(GoogleAdcHomeEnvVar(), TempDirName());
  // If the ADC flow thinks we're on a GCE instance, it should return
  // ComputeEngineCredentials.
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  ASSERT_STATUS_OK(creds);
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<ComputeEngineCredentials*>(NotNull()));
}

TEST_F(GoogleCredentialsTest, LoadUnknownTypeCredentials) {
  auto const filename = TempFileName();
  std::ofstream(filename) << R"""({"type": "unknown_type"})""";
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  EXPECT_THAT(creds, StatusIs(Not(StatusCode::kOk),
                              AllOf(HasSubstr("Unsupported credential type"),
                                    HasSubstr(filename))));
}

TEST_F(GoogleCredentialsTest, LoadInvalidCredentials) {
  auto const filename = TempFileName();
  std::ofstream(filename) << R"""( not-a-json-object-string )""";
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument,
                              HasSubstr("credentials file " + filename)));
  (void)std::remove(filename.c_str());
}

TEST_F(GoogleCredentialsTest, LoadInvalidAuthorizedUserCredentialsViaADC) {
  auto const filename = TempFileName();
  std::ofstream(filename) << R"""("type": "authorized_user")""";
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument));
  (void)std::remove(filename.c_str());
}

TEST_F(GoogleCredentialsTest, LoadInvalidServiceAccountCredentialsViaADC) {
  auto const filename = TempFileName();
  std::ofstream(filename) << R"""("type": "service_account")""";
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument));
  (void)std::remove(filename.c_str());
}

TEST_F(GoogleCredentialsTest,
       LoadInvalidExternalAccountAuthorizedUserCredentials) {
  auto const filename = TempFileName();
  std::ofstream(filename)
      << R"""({"type": "external_account_authorized_user"})""";
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument));
  (void)std::remove(filename.c_str());
}

TEST_F(GoogleCredentialsTest,
       LoadInvalidImpersonatedServiceAccountCredentials) {
  auto const filename = TempFileName();
  std::ofstream(filename) << R"""({"type": "impersonated_service_account"})""";
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument));
  (void)std::remove(filename.c_str());
}

TEST_F(GoogleCredentialsTest,
       LoadImpersonatedServiceAccountCredentialsWithInvalidPathUrl) {
  auto const filename = TempFileName();
  std::ofstream(filename) << R"""({
  "service_account_impersonation_url": "invalid-url",
  "source_credentials": {},
  "type": "impersonated_service_account"
})""";
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument));
  (void)std::remove(filename.c_str());
}

TEST_F(GoogleCredentialsTest,
       LoadImpersonatedServiceAccountWithInvalidSourceCredentials) {
  auto const filename = TempFileName();
  std::ofstream(filename) << R"""({
  "service_account_impersonation_url": "invalid-string",
  "source_credentials": {
    "type": "user_account"
  },
  "type": "impersonated_service_account"
})""";
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument));
  (void)std::remove(filename.c_str());
}

TEST_F(GoogleCredentialsTest, MissingCredentialsViaEnvVar) {
  auto const filename = TempFileName();
  auto const env = ScopedEnvironment(GoogleAdcEnvVar(), filename);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  auto creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  EXPECT_THAT(creds, StatusIs(Not(StatusCode::kOk),
                              AllOf(HasSubstr("Cannot open credentials file"),
                                    HasSubstr(filename))));
}

TEST_F(GoogleCredentialsTest, MissingCredentialsViaGcloudFilePath) {
  // The method to create default credentials should see that no file exists at
  // the well-known gcloud path, then continue trying to load the other
  // credential types, eventually finding no valid credentials and hitting a
  // runtime error.
  ScopedEnvironment const home_env(GoogleAdcHomeEnvVar(), TempDirName());
  auto const gce_host_env = ScopedEnvironment(
      internal::GceMetadataHostnameEnvVar(), "invalid.google.internal");

  auto const options = Options{}.set<UserProjectOption>("test-only");
  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillRepeatedly([](Options const& o) {
    EXPECT_EQ(o.get<UserProjectOption>(), "test-only");
    auto mock = std::make_unique<MockRestClient>();
    EXPECT_CALL(*mock, Get).WillOnce([] {
      return Status{StatusCode::kUnavailable, "bad hostname"};
    });
    return mock;
  });
  auto creds =
      GoogleDefaultCredentials(options, client_factory.AsStdFunction());
  ASSERT_STATUS_OK(creds);
  ASSERT_THAT(*creds, NotNull());
  auto token = (*creds)->GetToken(std::chrono::system_clock::now());
  EXPECT_THAT(token,
              StatusIs(StatusCode::kUnavailable, HasSubstr("bad hostname")));
}

std::unique_ptr<RestResponse> MakeOkResponse(std::string payload) {
  auto response = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*response, StatusCode)
      .WillRepeatedly(Return(rest_internal::HttpStatusCode::kOk));
  EXPECT_CALL(std::move(*response), ExtractPayload)
      .WillOnce([payload = std::move(payload)]() mutable {
        return MakeMockHttpPayloadSuccess(std::move(payload));
      });
  return response;
}

std::unique_ptr<RestResponse> MakeImpersonationTokenResponse(
    std::string const& access_token,
    std::chrono::system_clock::time_point expire_time) {
  nlohmann::json body = nlohmann::json::object();
  body["accessToken"] = access_token;
  body["expireTime"] = google::cloud::internal::FormatRfc3339(expire_time);
  return MakeOkResponse(body.dump());
}

TEST_F(GoogleCredentialsTest,
       TpcImpersonatedServiceAccountRoutesToTpcEndpointWithTopLevelUniverse) {
  auto constexpr kTpcAdc = R"""({
    "type": "impersonated_service_account",
    "universe_domain": "my-tpc-universe.com",
    "service_account_impersonation_url": "https://iamcredentials.my-tpc-universe.com/v1/projects/-/serviceAccounts/target@my-project.iam.gserviceaccount.com:generateAccessToken",
    "delegates": ["delegate@my-project.iam.gserviceaccount.com"],
    "scopes": ["https://www.googleapis.com/auth/cloud-platform"],
    "source_credentials": {
      "type": "external_account_authorized_user",
      "audience": "//iam.googleapis.com/locations/global/workforcePools/pool-id/providers/provider-id",
      "client_id": "test-client-id",
      "client_secret": "test-client-secret",
      "refresh_token": "test-refresh-token",
      "token_url": "https://sts.my-tpc-universe.com/v1/oauthtoken"
    }
  })""";
  std::string const filename = TempFileName();
  std::ofstream(filename) << kTpcAdc;
  ScopedEnvironment const env(GoogleAdcEnvVar(), filename.c_str());

  std::chrono::system_clock::time_point const now =
      std::chrono::time_point_cast<std::chrono::seconds>(
          std::chrono::system_clock::now());
  std::chrono::system_clock::time_point const expire_time =
      now + std::chrono::hours(1);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce([](Options const&) {
        auto client = std::make_unique<MockRestClient>();
        using FormDataType = std::vector<std::pair<std::string, std::string>>;
        EXPECT_CALL(*client, Post(_, _, A<FormDataType const&>()))
            .WillOnce([](RestContext&, RestRequest const& request,
                         FormDataType const&) {
              EXPECT_THAT(request.path(),
                          Eq("https://sts.my-tpc-universe.com/v1/oauthtoken"));
              return MakeOkResponse(
                  R"""({"access_token":"tpc-source-token","expires_in":3600})""");
            });
        return std::unique_ptr<rest_internal::RestClient>(std::move(client));
      })
      .WillOnce([expire_time](Options const&) {
        auto client = std::make_unique<MockRestClient>();
        EXPECT_CALL(*client,
                    Post(_, _, A<std::vector<absl::Span<char const>> const&>()))
            .WillOnce([expire_time](
                          RestContext&, RestRequest const& request,
                          std::vector<absl::Span<char const>> const&) {
              EXPECT_THAT(
                  request.path(),
                  Eq("https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
                     "serviceAccounts/"
                     "target@my-project.iam.gserviceaccount.com:"
                     "generateAccessToken"));
              EXPECT_THAT(request.GetHeader("authorization").values(),
                          Contains(Eq("Bearer tpc-source-token")));
              return MakeImpersonationTokenResponse("tpc-impersonated-token",
                                                    expire_time);
            });
        return std::unique_ptr<rest_internal::RestClient>(std::move(client));
      });

  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(creds, IsOk());
  EXPECT_THAT((*creds)->universe_domain(), IsOkAndHolds("my-tpc-universe.com"));
  EXPECT_THAT((*creds)->universe_domain(Options{}),
              IsOkAndHolds("my-tpc-universe.com"));

  StatusOr<AccessToken> token = (*creds)->GetToken(now);
  ASSERT_THAT(token, IsOk());
  EXPECT_THAT(token->token, Eq("tpc-impersonated-token"));
  EXPECT_THAT(token->expiration, Eq(expire_time));
}

TEST_F(GoogleCredentialsTest,
       TpcImpersonatedServiceAccountDerivesUniverseFromUrlOnly) {
  auto constexpr kTpcAdc = R"""({
    "type": "impersonated_service_account",
    "service_account_impersonation_url": "https://iamcredentials.my-tpc-universe.com/v1/projects/-/serviceAccounts/target@my-project.iam.gserviceaccount.com:generateAccessToken",
    "source_credentials": {
      "type": "external_account_authorized_user",
      "audience": "//iam.googleapis.com/locations/global/workforcePools/pool-id/providers/provider-id",
      "client_id": "test-client-id",
      "client_secret": "test-client-secret",
      "refresh_token": "test-refresh-token",
      "token_url": "https://sts.my-tpc-universe.com/v1/oauthtoken"
    }
  })""";
  std::string const filename = TempFileName();
  std::ofstream(filename) << kTpcAdc;
  ScopedEnvironment const env(GoogleAdcEnvVar(), filename.c_str());

  std::chrono::system_clock::time_point const now =
      std::chrono::time_point_cast<std::chrono::seconds>(
          std::chrono::system_clock::now());
  std::chrono::system_clock::time_point const expire_time =
      now + std::chrono::hours(1);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce([](Options const&) {
        auto client = std::make_unique<MockRestClient>();
        using FormDataType = std::vector<std::pair<std::string, std::string>>;
        EXPECT_CALL(*client, Post(_, _, A<FormDataType const&>()))
            .WillOnce([](RestContext&, RestRequest const& request,
                         FormDataType const&) {
              EXPECT_THAT(request.path(),
                          Eq("https://sts.my-tpc-universe.com/v1/oauthtoken"));
              return MakeOkResponse(
                  R"""({"access_token":"tpc-source-token","expires_in":3600})""");
            });
        return std::unique_ptr<rest_internal::RestClient>(std::move(client));
      })
      .WillOnce([expire_time](Options const&) {
        auto client = std::make_unique<MockRestClient>();
        EXPECT_CALL(*client,
                    Post(_, _, A<std::vector<absl::Span<char const>> const&>()))
            .WillOnce([expire_time](
                          RestContext&, RestRequest const& request,
                          std::vector<absl::Span<char const>> const&) {
              EXPECT_THAT(
                  request.path(),
                  Eq("https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
                     "serviceAccounts/"
                     "target@my-project.iam.gserviceaccount.com:"
                     "generateAccessToken"));
              EXPECT_THAT(request.GetHeader("authorization").values(),
                          Contains(Eq("Bearer tpc-source-token")));
              return MakeImpersonationTokenResponse("tpc-impersonated-token",
                                                    expire_time);
            });
        return std::unique_ptr<rest_internal::RestClient>(std::move(client));
      });

  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(creds, IsOk());
  EXPECT_THAT((*creds)->universe_domain(), IsOkAndHolds("my-tpc-universe.com"));
  EXPECT_THAT((*creds)->universe_domain(Options{}),
              IsOkAndHolds("my-tpc-universe.com"));

  StatusOr<AccessToken> token = (*creds)->GetToken(now);
  ASSERT_THAT(token, IsOk());
  EXPECT_THAT(token->token, Eq("tpc-impersonated-token"));
  EXPECT_THAT(token->expiration, Eq(expire_time));
}

TEST_F(GoogleCredentialsTest,
       TpcImpersonatedServiceAccountWithServiceAccountSourceRoutesToTpc) {
  nlohmann::json adc = nlohmann::json::object();
  adc["type"] = "impersonated_service_account";
  adc["universe_domain"] = "my-tpc-universe.com";
  adc["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/"
      "target@my-project.iam.gserviceaccount.com:generateAccessToken";
  adc["source_credentials"] =
      nlohmann::json::parse(kServiceAccountCredContents);
  std::string const filename = TempFileName();
  std::ofstream(filename) << adc.dump();
  ScopedEnvironment const env(GoogleAdcEnvVar(), filename.c_str());

  std::chrono::system_clock::time_point const now =
      std::chrono::time_point_cast<std::chrono::seconds>(
          std::chrono::system_clock::now());
  std::chrono::system_clock::time_point const expire_time =
      now + std::chrono::hours(1);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).WillOnce([expire_time](Options const&) {
    auto client = std::make_unique<MockRestClient>();
    EXPECT_CALL(*client,
                Post(_, _, A<std::vector<absl::Span<char const>> const&>()))
        .WillOnce([expire_time](RestContext&, RestRequest const& request,
                                std::vector<absl::Span<char const>> const&) {
          EXPECT_THAT(
              request.path(),
              Eq("https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
                 "serviceAccounts/"
                 "target@my-project.iam.gserviceaccount.com:"
                 "generateAccessToken"));
          EXPECT_THAT(request.GetHeader("authorization").values(),
                      Contains(HasSubstr("Bearer ")));
          return MakeImpersonationTokenResponse("tpc-impersonated-token",
                                                expire_time);
        });
    return std::unique_ptr<rest_internal::RestClient>(std::move(client));
  });

  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(creds, IsOk());
  EXPECT_THAT((*creds)->universe_domain(), IsOkAndHolds("my-tpc-universe.com"));

  StatusOr<AccessToken> token = (*creds)->GetToken(now);
  ASSERT_THAT(token, IsOk());
  EXPECT_THAT(token->token, Eq("tpc-impersonated-token"));
  EXPECT_THAT(token->expiration, Eq(expire_time));
}

TEST_F(GoogleCredentialsTest,
       TpcImpersonatedServiceAccountRejectsAuthorizedUserSource) {
  nlohmann::json adc = nlohmann::json::object();
  adc["type"] = "impersonated_service_account";
  adc["universe_domain"] = "my-tpc-universe.com";
  adc["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/"
      "target@my-project.iam.gserviceaccount.com:generateAccessToken";
  adc["source_credentials"] =
      nlohmann::json::parse(kAuthorizedUserCredContents);
  std::string const filename = TempFileName();
  std::ofstream(filename) << adc.dump();
  ScopedEnvironment const env(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument,
                              AllOf(HasSubstr("token_uri"),
                                    HasSubstr("my-tpc-universe.com"))));
}

TEST_F(GoogleCredentialsTest,
       TpcImpersonatedServiceAccountRejectsGduAuthorizedUserSource) {
  nlohmann::json source = nlohmann::json::parse(kAuthorizedUserCredContents);
  source["universe_domain"] = "googleapis.com";
  nlohmann::json adc = nlohmann::json::object();
  adc["type"] = "impersonated_service_account";
  adc["universe_domain"] = "my-tpc-universe.com";
  adc["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/"
      "target@my-project.iam.gserviceaccount.com:generateAccessToken";
  adc["source_credentials"] = std::move(source);
  std::string const filename = TempFileName();
  std::ofstream(filename) << adc.dump();
  ScopedEnvironment const env(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument,
                              AllOf(HasSubstr("Universe domain mismatch"),
                                    HasSubstr("my-tpc-universe.com"),
                                    HasSubstr("googleapis.com"))));
}

TEST_F(GoogleCredentialsTest,
       TpcImpersonatedServiceAccountWithAuthorizedUserSourceRoutesToTpc) {
  nlohmann::json source = nlohmann::json::parse(kAuthorizedUserCredContents);
  source["token_uri"] = "https://oauth2.my-tpc-universe.com/token";
  nlohmann::json adc = nlohmann::json::object();
  adc["type"] = "impersonated_service_account";
  adc["universe_domain"] = "my-tpc-universe.com";
  adc["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/"
      "target@my-project.iam.gserviceaccount.com:generateAccessToken";
  adc["source_credentials"] = std::move(source);
  std::string const filename = TempFileName();
  std::ofstream(filename) << adc.dump();
  ScopedEnvironment const env(GoogleAdcEnvVar(), filename.c_str());

  std::chrono::system_clock::time_point const now =
      std::chrono::time_point_cast<std::chrono::seconds>(
          std::chrono::system_clock::now());
  std::chrono::system_clock::time_point const expire_time =
      now + std::chrono::hours(1);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call)
      .WillOnce([](Options const&) {
        auto client = std::make_unique<MockRestClient>();
        using FormDataType = std::vector<std::pair<std::string, std::string>>;
        EXPECT_CALL(*client, Post(_, _, A<FormDataType const&>()))
            .WillOnce([](RestContext&, RestRequest const& request,
                         FormDataType const&) {
              EXPECT_THAT(request.path(),
                          Eq("https://oauth2.my-tpc-universe.com/token"));
              return MakeOkResponse(
                  R"""({"access_token":"tpc-user-token","expires_in":3600,"token_type":"Bearer"})""");
            });
        return std::unique_ptr<rest_internal::RestClient>(std::move(client));
      })
      .WillOnce([expire_time](Options const&) {
        auto client = std::make_unique<MockRestClient>();
        EXPECT_CALL(*client,
                    Post(_, _, A<std::vector<absl::Span<char const>> const&>()))
            .WillOnce([expire_time](
                          RestContext&, RestRequest const& request,
                          std::vector<absl::Span<char const>> const&) {
              EXPECT_THAT(
                  request.path(),
                  Eq("https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
                     "serviceAccounts/"
                     "target@my-project.iam.gserviceaccount.com:"
                     "generateAccessToken"));
              EXPECT_THAT(request.GetHeader("authorization").values(),
                          Contains(Eq("Bearer tpc-user-token")));
              return MakeImpersonationTokenResponse("tpc-impersonated-token",
                                                    expire_time);
            });
        return std::unique_ptr<rest_internal::RestClient>(std::move(client));
      });

  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(creds, IsOk());
  EXPECT_THAT((*creds)->universe_domain(), IsOkAndHolds("my-tpc-universe.com"));
  EXPECT_THAT((*creds)->universe_domain(Options{}),
              IsOkAndHolds("my-tpc-universe.com"));

  StatusOr<AccessToken> token = (*creds)->GetToken(now);
  ASSERT_THAT(token, IsOk());
  EXPECT_THAT(token->token, Eq("tpc-impersonated-token"));
  EXPECT_THAT(token->expiration, Eq(expire_time));
}

TEST_F(GoogleCredentialsTest,
       NestedImpersonatedServiceAccountRejectsUniverseMismatch) {
  nlohmann::json inner = nlohmann::json::object();
  inner["type"] = "impersonated_service_account";
  inner["service_account_impersonation_url"] =
      "https://iamcredentials.my-tpc-universe.com/v1/projects/-/"
      "serviceAccounts/"
      "inner@my-project.iam.gserviceaccount.com:generateAccessToken";
  inner["source_credentials"] =
      nlohmann::json::parse(kServiceAccountCredContents);

  nlohmann::json adc = nlohmann::json::object();
  adc["type"] = "impersonated_service_account";
  adc["service_account_impersonation_url"] =
      "https://iamcredentials.googleapis.com/v1/projects/-/serviceAccounts/"
      "outer@my-project.iam.gserviceaccount.com:generateAccessToken";
  adc["source_credentials"] = std::move(inner);

  std::string const filename = TempFileName();
  std::ofstream(filename) << adc.dump();
  ScopedEnvironment const env(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  EXPECT_THAT(creds, StatusIs(StatusCode::kInvalidArgument,
                              HasSubstr("Universe domain mismatch")));
}

// Base64-encoded PKCS#12 (.p12) file wrapping an invalidated RSA private key
// with subject `/CN=104849618361176160538` and passphrase `notasecret`
// (encrypted with PBE-SHA1-3DES).
constexpr char kP12KeyFileBase64[] =
    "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"
    "OHKtH9wCa2HvAgIIAA==";

std::string WriteTempP12File() {
  std::string const filename = TempFileName();
  StatusOr<std::vector<std::uint8_t>> bytes =
      google::cloud::internal::Base64DecodeToBytes(kP12KeyFileBase64);
  EXPECT_THAT(bytes, IsOk());
  if (bytes) {
    std::ofstream ofs(filename, std::ios::binary);
    ofs.write(reinterpret_cast<char const*>(bytes->data()),
              static_cast<std::streamsize>(bytes->size()));
  }
  return filename;
}

TEST_F(GoogleCredentialsTest, LoadP12CredentialsSucceedsInGdu) {
  std::string const filename = WriteTempP12File();
  ScopedEnvironment const adc_env(GoogleAdcEnvVar(), filename.c_str());
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(creds, IsOk());
  EXPECT_THAT(creds->get(),
              WhenDynamicCastTo<ServiceAccountCredentials*>(NotNull()));
  EXPECT_THAT((*creds)->universe_domain(), IsOkAndHolds("googleapis.com"));
  EXPECT_THAT((*creds)->universe_domain(Options{}),
              IsOkAndHolds("googleapis.com"));
}

TEST_F(GoogleCredentialsTest,
       LoadP12CredentialsRejectsNonDefaultUniverseEnvVar) {
  std::string const filename = WriteTempP12File();
  ScopedEnvironment const adc_env(GoogleAdcEnvVar(), filename.c_str());
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                 "my-tpc-universe.com");

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  EXPECT_THAT(
      creds,
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("PKCS#12"), HasSubstr("my-tpc-universe.com"),
                     Not(HasSubstr("nor can be parsed as a PKCS#12 file")))));
}

TEST_F(GoogleCredentialsTest,
       LoadP12CredentialsRejectsNonDefaultUniverseOption) {
  std::string const filename = WriteTempP12File();
  ScopedEnvironment const adc_env(GoogleAdcEnvVar(), filename.c_str());
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds = GoogleDefaultCredentials(
      Options{}.set<internal::UniverseDomainOption>("my-tpc-universe.com"),
      client_factory.AsStdFunction());
  EXPECT_THAT(
      creds,
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("PKCS#12"), HasSubstr("my-tpc-universe.com"),
                     Not(HasSubstr("nor can be parsed as a PKCS#12 file")))));

  StatusOr<std::shared_ptr<Credentials>> empty_ud_creds =
      GoogleDefaultCredentials(
          Options{}.set<internal::UniverseDomainOption>(""),
          client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  EXPECT_THAT(
      empty_ud_creds,
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("universe_domain option cannot be empty"),
                     Not(HasSubstr("nor can be parsed as a PKCS#12 file")))));
}

TEST_F(GoogleCredentialsTest,
       LoadInvalidFileInNonDefaultUniverseReportsParseError) {
  std::string const filename = TempFileName();
  std::ofstream(filename) << "not-a-valid-p12-or-json";
  ScopedEnvironment const adc_env(GoogleAdcEnvVar(), filename.c_str());
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                 "my-tpc-universe.com");

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);
  StatusOr<std::shared_ptr<Credentials>> creds =
      GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
  (void)std::remove(filename.c_str());
  EXPECT_THAT(creds,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("nor can be parsed as a PKCS#12 file"),
                             Not(HasSubstr("non-default universe domain")))));
}

TEST_F(GoogleCredentialsTest,
       AuthorizedUserAdcRejectsMismatchedUniverseDomainOnGetToken) {
  std::string const filename = TempFileName();
  std::ofstream(filename) << kAuthorizedUserCredContents;
  ScopedEnvironment const adc_env(GoogleAdcEnvVar(), filename.c_str());

  MockHttpClientFactory client_factory;
  EXPECT_CALL(client_factory, Call).Times(0);

  // Env var set at creation time is captured and enforced even if unset before
  // GetToken().
  {
    StatusOr<std::shared_ptr<Credentials>> creds;
    {
      ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "my-tpc.net");
      creds =
          GoogleDefaultCredentials(Options{}, client_factory.AsStdFunction());
    }
    ASSERT_THAT(creds, IsOk());
    EXPECT_THAT(
        (*creds)->GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("my-tpc.net"))));
  }

  // Explicit UniverseDomainOption passed to GoogleDefaultCredentials() fails
  // closed on GetToken() with zero HTTP calls.
  {
    StatusOr<std::shared_ptr<Credentials>> creds = GoogleDefaultCredentials(
        Options{}.set<internal::UniverseDomainOption>("my-tpc.net"),
        client_factory.AsStdFunction());
    ASSERT_THAT(creds, IsOk());
    EXPECT_THAT(
        (*creds)->GetToken(std::chrono::system_clock::now()),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("my-tpc.net"))));
  }

  (void)std::remove(filename.c_str());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

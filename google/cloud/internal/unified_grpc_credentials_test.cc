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

#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_error_delegate.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/log.h"
#include "google/cloud/options.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "google/cloud/universe_domain_options.h"
#include "google/iam/credentials/v1/iamcredentials.grpc.pb.h"
#include <gmock/gmock.h>
#if __has_include(<grpcpp/version_info.h>)
#include <grpcpp/version_info.h>
#endif
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <grpcpp/server_context.h>
#include <grpcpp/support/server_callback.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::testing::AllOf;
using ::testing::ByMove;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::IsNull;
using ::testing::MockFunction;
using ::testing::NotNull;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::Return;
using ::testing::StartsWith;

TEST(UnifiedGrpcCredentialsTest, GrpcCredentialOption) {
  CompletionQueue cq;
  auto result = CreateAuthenticationStrategy(
      cq,
      Options{}.set<GrpcCredentialOption>(grpc::InsecureChannelCredentials()));
  EXPECT_FALSE(result->RequiresConfigureContext());
}

TEST(UnifiedGrpcCredentialsTest, UnifiedCredentialsOption) {
  auto const expiration =
      std::chrono::system_clock::now() + std::chrono::hours(1);
  CompletionQueue cq;
  auto result = CreateAuthenticationStrategy(
      cq, Options{}
              .set<UnifiedCredentialsOption>(
                  MakeAccessTokenCredentials("test-token", expiration))
              .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials()));
  // Verify `UnifiedCredentialsOption` is used before `GrpcCredentialOption`
  EXPECT_TRUE(result->RequiresConfigureContext());
}

TEST(UnifiedGrpcCredentialsTest, WithGrpcCredentials) {
  auto result =
      CreateAuthenticationStrategy(grpc::InsecureChannelCredentials());
  ASSERT_NE(nullptr, result.get());
  grpc::ClientContext context;
  auto status = result->ConfigureContext(context);
  ASSERT_EQ(nullptr, context.credentials());
}

TEST(UnifiedGrpcCredentialsTest, WithInsecureCredentials) {
  CompletionQueue cq;
  auto result = CreateAuthenticationStrategy(*MakeInsecureCredentials(), cq);
  ASSERT_NE(nullptr, result.get());
  grpc::ClientContext context;
  auto status = result->ConfigureContext(context);
  EXPECT_THAT(status, IsOk());
  ASSERT_EQ(nullptr, context.credentials());
}

TEST(UnifiedGrpcCredentialsTest, WithDefaultCredentials) {
  // Create a filename for a file that (most likely) does not exist. We just
  // want to initialize the default credentials, the filename won't be used by
  // the test.
  ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS", "unused.json");
  ScopedEnvironment const home("HOME", std::nullopt);
  ScopedEnvironment const appdata("APPDATA", std::nullopt);
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  CompletionQueue cq;
  auto result =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
  ASSERT_NE(nullptr, result.get());
  grpc::ClientContext context;
  auto status = result->ConfigureContext(context);
  EXPECT_THAT(status, IsOk());
  ASSERT_EQ(nullptr, context.credentials());
}

TEST(UnifiedGrpcCredentialsTest, WithAccessTokenCredentials) {
  auto const expiration =
      std::chrono::system_clock::now() + std::chrono::hours(1);
  CompletionQueue cq;
  auto result = CreateAuthenticationStrategy(
      *MakeAccessTokenCredentials("test-token", expiration), cq);
  ASSERT_NE(nullptr, result.get());
  grpc::ClientContext context;
  auto status = result->ConfigureContext(context);
  EXPECT_THAT(status, IsOk());
  ASSERT_NE(nullptr, context.credentials());
}

TEST(UnifiedGrpcCredentialsTest, WithErrorCredentials) {
  Status const error_status{StatusCode::kFailedPrecondition,
                            "Precondition failed."};
  CompletionQueue cq;
  auto result = CreateAuthenticationStrategy(
      *internal::MakeErrorCredentials(error_status), cq);
  ASSERT_NE(nullptr, result.get());
  EXPECT_TRUE(result->RequiresConfigureContext());
  grpc::ClientContext context;
  auto configured_context = result->ConfigureContext(context);
  EXPECT_THAT(configured_context, StatusIs(error_status.code()));
  auto async_configured_context =
      result->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
          .get();
  EXPECT_THAT(async_configured_context, StatusIs(error_status.code()));
  auto channel = result->CreateChannel(std::string{}, grpc::ChannelArguments{});
  EXPECT_THAT(channel.get(), Not(IsNull()));
}

TEST(UnifiedGrpcCredentialsTest, WithApiKeyCredentials) {
  CompletionQueue cq;
  auto creds = ApiKeyConfig("api-key", Options{});
  auto auth = CreateAuthenticationStrategy(creds, cq);
  ASSERT_THAT(auth, NotNull());

  grpc::ClientContext context;
  auto status = auth->ConfigureContext(context);
  EXPECT_STATUS_OK(status);
  EXPECT_THAT(context.credentials(), IsNull());

  ValidateMetadataFixture fixture;
  auto headers = fixture.GetMetadata(context);
  EXPECT_THAT(headers, Contains(Pair("x-goog-api-key", "api-key")));
}

TEST(UnifiedGrpcCredentialsTest, WithAuthorizedUserCredentials) {
  CompletionQueue cq;
  auto creds = AuthorizedUserConfig("{}", Options{});
  auto auth = CreateAuthenticationStrategy(creds, cq);
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());

  grpc::ClientContext context;
  auto configured_context = auth->ConfigureContext(context);
  EXPECT_THAT(configured_context, StatusIs(StatusCode::kUnimplemented));
}

TEST(UnifiedGrpcCredentialsTest, WithExternalAccountCredentialsInvalid) {
  CompletionQueue cq;
  auto creds = ExternalAccountConfig("{}", Options{});
  auto auth = CreateAuthenticationStrategy(creds, cq);
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());

  grpc::ClientContext context;
  auto configured_context = auth->ConfigureContext(context);
  EXPECT_THAT(configured_context, StatusIs(StatusCode::kInvalidArgument));
}

TEST(UnifiedGrpcCredentialsTest, WithExternalAccountAuthorizedUserCredentials) {
  CompletionQueue cq;
  std::string const json = R"({
    "type": "external_account_authorized_user",
    "client_id": "test-client-id",
    "client_secret": "test-client-secret",
    "refresh_token": "test-refresh-token",
    "token_url": "https://sts.googleapis.com/v1/oauthtoken"
  })";
  auto creds = ExternalAccountConfig(json, Options{});
  auto auth = CreateAuthenticationStrategy(creds, cq);
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());

  grpc::ClientContext context;
  auto configured_context = auth->ConfigureContext(context);
  EXPECT_THAT(configured_context, StatusIs(StatusCode::kInvalidArgument));
}

TEST(UnifiedGrpcCredentialsTest, LoadCAInfoNotSet) {
  auto contents = LoadCAInfo(Options{});
  EXPECT_FALSE(contents.has_value());
}

std::string CreateRandomFileName() {
  static DefaultPRNG generator = MakeDefaultPRNG();
  // When running on the internal Google CI systems we cannot write to the local
  // directory, GTest has a good temporary directory in that case.
  return google::cloud::internal::PathAppend(
      ::testing::TempDir(),
      Sample(generator, 8, "abcdefghijklmnopqrstuvwxyz0123456789"));
}

TEST(UnifiedGrpcCredentialsTest, LoadCAInfoNotExist) {
  auto filename = CreateRandomFileName();
  auto contents = LoadCAInfo(Options{}.set<CARootsFilePathOption>(filename));
  ASSERT_TRUE(contents.has_value());
  EXPECT_THAT(*contents, IsEmpty());
}

TEST(UnifiedGrpcCredentialsTest, LoadCAInfoContents) {
  auto filename = CreateRandomFileName();
  auto const expected =
      std::string{"The quick brown fox jumps over the lazy dog"};
  std::ofstream(filename) << expected;
  auto contents = LoadCAInfo(Options{}.set<CARootsFilePathOption>(filename));
  (void)std::remove(filename.c_str());  // remove the temporary file
  ASSERT_TRUE(contents.has_value());
  EXPECT_EQ(*contents, expected);
}

auto constexpr kWellFormattedECKey = R"""(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIDGD4hNeIBG3lo4BKS1k4jpYhbnJSZwAuUwyK8wEiOP5oAoGCCqGSM49
AwEHoUQDQgAEWK7gDAGAAzOfl6pHhpmvjbTeUPyclQk7+HgAWE6uGUtox/U8/sQQ
X3IM7YomoAWiNKWwBVskpXWj7L9dLkqhyQ==
-----END EC PRIVATE KEY-----
)""";

std::string MakeGDCHServiceAccountContents(std::string_view ca_cert_path) {
  nlohmann::json j{
      {"type", "gdch_service_account"},
      {"format_version", "1"},
      {"project", "test-project"},
      {"private_key_id", "test-private-key-id"},
      {"private_key", kWellFormattedECKey},
      {"name", "test-name"},
      {"token_uri", "https://test-token-uri.com/token"},
  };
  if (!ca_cert_path.empty()) {
    j["ca_cert_path"] = ca_cert_path;
  }
  return j.dump();
}

std::string MakeGDCHServiceAccountContents() {
  return MakeGDCHServiceAccountContents("");
}

TEST(UnifiedGrpcCredentialsTest, WithGDCHServiceAccountCredentialsFromJson) {
#if !defined(GRPC_CPP_VERSION_MAJOR) || \
    (GRPC_CPP_VERSION_MAJOR < 1 ||      \
     (GRPC_CPP_VERSION_MAJOR == 1 && GRPC_CPP_VERSION_MINOR < 84))
  GTEST_SKIP() << "GDCH credentials require gRPC >= 1.84.0";
#endif
  CompletionQueue cq;
  std::string json_contents = MakeGDCHServiceAccountContents();
  std::shared_ptr<Credentials> creds = MakeGDCHServiceAccountCredentials(
      json_contents, "https://my-audience.com");
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*creds, cq);
  ASSERT_THAT(auth, NotNull());

  grpc::ClientContext context;
  Status status = auth->ConfigureContext(context);
  EXPECT_THAT(status, IsOk());
  EXPECT_THAT(context.credentials(), IsNull());
}

TEST(UnifiedGrpcCredentialsTest, WithGDCHServiceAccountCredentialsFromFile) {
#if !defined(GRPC_CPP_VERSION_MAJOR) || \
    (GRPC_CPP_VERSION_MAJOR < 1 ||      \
     (GRPC_CPP_VERSION_MAJOR == 1 && GRPC_CPP_VERSION_MINOR < 84))
  GTEST_SKIP() << "GDCH credentials require gRPC >= 1.84.0";
#endif
  std::string filename = CreateRandomFileName();
  std::ofstream(filename) << MakeGDCHServiceAccountContents();
  ScopedEnvironment env("GOOGLE_APPLICATION_CREDENTIALS", filename);

  CompletionQueue cq;
  std::shared_ptr<Credentials> creds =
      MakeGDCHServiceAccountCredentials("https://my-audience.com");
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*creds, cq);
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());

  grpc::ClientContext context;
  Status status = auth->ConfigureContext(context);
  EXPECT_THAT(status, IsOk());
  EXPECT_THAT(context.credentials(), IsNull());
}

TEST(UnifiedGrpcCredentialsTest, WithGDCHServiceAccountCredentialsMissingFile) {
#if !defined(GRPC_CPP_VERSION_MAJOR) || \
    (GRPC_CPP_VERSION_MAJOR < 1 ||      \
     (GRPC_CPP_VERSION_MAJOR == 1 && GRPC_CPP_VERSION_MINOR < 84))
  GTEST_SKIP() << "GDCH credentials require gRPC >= 1.84.0";
#endif
  std::string filename = CreateRandomFileName();
  ScopedEnvironment env("GOOGLE_APPLICATION_CREDENTIALS", filename);

  CompletionQueue cq;
  std::shared_ptr<Credentials> creds =
      MakeGDCHServiceAccountCredentials("https://my-audience.com");
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*creds, cq);
  ASSERT_THAT(auth, NotNull());

  grpc::ClientContext context;
  Status status = auth->ConfigureContext(context);
  EXPECT_THAT(status, StatusIs(StatusCode::kUnknown));
}

TEST(UnifiedGrpcCredentialsTest, WithGDCHServiceAccountCredentialsInvalidJson) {
#if !defined(GRPC_CPP_VERSION_MAJOR) || \
    (GRPC_CPP_VERSION_MAJOR < 1 ||      \
     (GRPC_CPP_VERSION_MAJOR == 1 && GRPC_CPP_VERSION_MINOR < 84))
  GTEST_SKIP() << "GDCH credentials require gRPC >= 1.84.0";
#endif
  CompletionQueue cq;
  std::shared_ptr<Credentials> creds = MakeGDCHServiceAccountCredentials(
      "invalid json", "https://my-audience.com");
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*creds, cq);
  ASSERT_THAT(auth, NotNull());

  grpc::ClientContext context;
  Status status = auth->ConfigureContext(context);
  EXPECT_THAT(status, StatusIs(StatusCode::kInternal));
}

auto constexpr kCACertificate = R"""(
-----BEGIN CERTIFICATE-----
MIIEPTCCAyWgAwIBAgIUXa/2HsbYrolo1Cox/1SOqLDnNYQwDQYJKoZIhvcNAQEL
BQAwga0xCzAJBgNVBAYTAlVTMREwDwYDVQQIDAhOZXcgWW9yazERMA8GA1UEBwwI
TmV3IFlvcmsxGjAYBgNVBAoMEVRlc3QtT25seSBJbnZhbGlkMRIwEAYDVQQLDAlU
ZXN0LU9ubHkxGjAYBgNVBAMMEVRlc3QtT25seSBJbnZhbGlkMSwwKgYJKoZIhvcN
AQkBFh10ZXN0LW9ubHlAaW52YWxpZC5leGFtcGxlLmNvbTAeFw0yMTA1MjUxOTQy
MTdaFw0zMTA1MjMxOTQyMTdaMIGtMQswCQYDVQQGEwJVUzERMA8GA1UECAwITmV3
IFlvcmsxETAPBgNVBAcMCE5ldyBZb3JrMRowGAYDVQQKDBFUZXN0LU9ubHkgSW52
YWxpZDESMBAGA1UECwwJVGVzdC1Pbmx5MRowGAYDVQQDDBFUZXN0LU9ubHkgSW52
YWxpZDEsMCoGCSqGSIb3DQEJARYddGVzdC1vbmx5QGludmFsaWQuZXhhbXBsZS5j
b20wggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQDL66K2V2OQHcb2Ab7o
ucWqb3iOF1IGvc6lzC2XeqrqCvYF5HB9jK+cWHDmeGjJMoYI35S2fp+Wzh3Qek0Y
ilQBylUq91y2ZnqAmFu7gc83wWgWPHCkKPKTS5tcK5sQTbhBuaQBQs5hWCeNfZOy
AtAU2ysNde79DwSXfq/e8NLRvaKsS8etqiLyfIuDWfXHzIDgAgyyi49m67fYnLYx
y2W555Zh0vAnd4MQYh0SYQ64BgaUg59WLRYhsHN5r9D06JEur9uxMLmtiQy7UyL2
xuw6u2y/+vcdTb9L9zaNEnITPl+3N23TG5KgBxLfKkHzNE7gS/w7ljS0ljNExuUO
UZutAgMBAAGjUzBRMB0GA1UdDgQWBBS7T7DuKDv1Hz1e693kY7gLXSu8PjAfBgNV
HSMEGDAWgBS7T7DuKDv1Hz1e693kY7gLXSu8PjAPBgNVHRMBAf8EBTADAQH/MA0G
CSqGSIb3DQEBCwUAA4IBAQC/4HmQwp7KjKF5FEnlHG5Chqob/yiPkwbMDV1yKA+i
ZMknQFgm8h0X4kLAbOiao71MPI5Zi5OQge6GoSXJJQYkesgdakPw6xkFfz9MsfCp
zMKm7sKIIGNaPMMqMJJ/cciCRIzXKl6gcOkZLlIFU1T2uE764Lc08yXIY7eXkVo1
8w4Gv6nH7uaQiESa2wt3TWGISG9wdDkcVG01tTr4jzq77yWuC1Ela2UvQK7AIWbK
OB6Sby1bvjYv0kqjinu9AcSCHUHJ1sJaPD5DvAyKP7W01YedP4iqLxkTlIRjaikD
KlXA1yQW/ClmnHVg57SN1g1rvOJCcnHBnSbT7kGFqUol
-----END CERTIFICATE-----
)""";

TEST(UnifiedGrpcCredentialsTest,
     WithGDCHServiceAccountCredentialsCustomCACertPath) {
#if !defined(GRPC_CPP_VERSION_MAJOR) || \
    (GRPC_CPP_VERSION_MAJOR < 1 ||      \
     (GRPC_CPP_VERSION_MAJOR == 1 && GRPC_CPP_VERSION_MINOR < 84))
  GTEST_SKIP() << "GDCH credentials require gRPC >= 1.84.0";
#endif
  std::string ca_filename = CreateRandomFileName();
  std::ofstream(ca_filename) << kCACertificate;

  std::string json_contents = MakeGDCHServiceAccountContents(ca_filename);
  CompletionQueue cq;
  std::shared_ptr<Credentials> creds = MakeGDCHServiceAccountCredentials(
      json_contents, "https://my-audience.com");
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*creds, cq);
  (void)std::remove(ca_filename.c_str());
  ASSERT_THAT(auth, NotNull());

  grpc::ClientContext context;
  Status status = auth->ConfigureContext(context);
  EXPECT_THAT(status, IsOk());
  EXPECT_THAT(context.credentials(), IsNull());
}

TEST(UnifiedGrpcCredentialsTest,
     WithGDCHServiceAccountCredentialsMissingCACertFile) {
#if !defined(GRPC_CPP_VERSION_MAJOR) || \
    (GRPC_CPP_VERSION_MAJOR < 1 ||      \
     (GRPC_CPP_VERSION_MAJOR == 1 && GRPC_CPP_VERSION_MINOR < 84))
  GTEST_SKIP() << "GDCH credentials require gRPC >= 1.84.0";
#endif
  std::string ca_filename = CreateRandomFileName();
  std::string json_contents = MakeGDCHServiceAccountContents(ca_filename);
  CompletionQueue cq;
  std::shared_ptr<Credentials> creds = MakeGDCHServiceAccountCredentials(
      json_contents, "https://my-audience.com");
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*creds, cq);
  ASSERT_THAT(auth, NotNull());

  grpc::ClientContext context;
  Status status = auth->ConfigureContext(context);
  EXPECT_THAT(status, StatusIs(StatusCode::kUnknown,
                               HasSubstr("Cannot open CA certificate file")));
}

// The private key in this JSON object was invalidated (deleted) a long time
// ago. The service account and key it was created for were deleted too, and do
// not match the attributes listed here. gRPC parses the key when creating
// `ServiceAccountJWTAccessCredentials`, so it must be well-formed.
constexpr std::string_view kServiceAccountContents = R"""({
      "type": "service_account",
      "project_id": "foo-project",
      "private_key_id": "a1a111aa1111a11a11a11aa111a111a1a1111111",
      "private_key": "-----BEGIN PRIVATE KEY-----\nMIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCltiF2oP3KJJ+S\ntTc1McylY+TuAi3AdohX7mmqIjd8a3eBYDHs7FlnUrFC4CRijCr0rUqYfg2pmk4a\n6TaKbQRAhWDJ7XD931g7EBvCtd8+JQBNWVKnP9ByJUaO0hWVniM50KTsWtyX3up/\nfS0W2R8Cyx4yvasE8QHH8gnNGtr94iiORDC7De2BwHi/iU8FxMVJAIyDLNfyk0hN\neheYKfIDBgJV2v6VaCOGWaZyEuD0FJ6wFeLybFBwibrLIBE5Y/StCrZoVZ5LocFP\nT4o8kT7bU6yonudSCyNMedYmqHj/iF8B2UN1WrYx8zvoDqZk0nxIglmEYKn/6U7U\ngyETGcW9AgMBAAECggEAC231vmkpwA7JG9UYbviVmSW79UecsLzsOAZnbtbn1VLT\nPg7sup7tprD/LXHoyIxK7S/jqINvPU65iuUhgCg3Rhz8+UiBhd0pCH/arlIdiPuD\n2xHpX8RIxAq6pGCsoPJ0kwkHSw8UTnxPV8ZCPSRyHV71oQHQgSl/WjNhRi6PQroB\nSqc/pS1m09cTwyKQIopBBVayRzmI2BtBxyhQp9I8t5b7PYkEZDQlbdq0j5Xipoov\n9EW0+Zvkh1FGNig8IJ9Wp+SZi3rd7KLpkyKPY7BK/g0nXBkDxn019cET0SdJOHQG\nDiHiv4yTRsDCHZhtEbAMKZEpku4WxtQ+JjR31l8ueQKBgQDkO2oC8gi6vQDcx/CX\nZ23x2ZUyar6i0BQ8eJFAEN+IiUapEeCVazuxJSt4RjYfwSa/p117jdZGEWD0GxMC\n+iAXlc5LlrrWs4MWUc0AHTgXna28/vii3ltcsI0AjWMqaybhBTTNbMFa2/fV2OX2\nUimuFyBWbzVc3Zb9KAG4Y7OmJQKBgQC5324IjXPq5oH8UWZTdJPuO2cgRsvKmR/r\n9zl4loRjkS7FiOMfzAgUiXfH9XCnvwXMqJpuMw2PEUjUT+OyWjJONEK4qGFJkbN5\n3ykc7p5V7iPPc7Zxj4mFvJ1xjkcj+i5LY8Me+gL5mGIrJ2j8hbuv7f+PWIauyjnp\nNx/0GVFRuQKBgGNT4D1L7LSokPmFIpYh811wHliE0Fa3TDdNGZnSPhaD9/aYyy78\nLkxYKuT7WY7UVvLN+gdNoVV5NsLGDa4cAV+CWPfYr5PFKGXMT/Wewcy1WOmJ5des\nAgMC6zq0TdYmMBN6WpKUpEnQtbmh3eMnuvADLJWxbH3wCkg+4xDGg2bpAoGAYRNk\nMGtQQzqoYNNSkfus1xuHPMA8508Z8O9pwKU795R3zQs1NAInpjI1sOVrNPD7Ymwc\nW7mmNzZbxycCUL/yzg1VW4P1a6sBBYGbw1SMtWxun4ZbnuvMc2CTCh+43/1l+FHe\nMmt46kq/2rH2jwx5feTbOE6P6PINVNRJh/9BDWECgYEAsCWcH9D3cI/QDeLG1ao7\nrE2NcknP8N783edM07Z/zxWsIsXhBPY3gjHVz2LDl+QHgPWhGML62M0ja/6SsJW3\nYvLLIc82V7eqcVJTZtaFkuht68qu/Jn1ezbzJMJ4YXDYo1+KFi+2CAGR06QILb+I\nlUtj+/nH3HDQjM4ltYfTPUg=\n-----END PRIVATE KEY-----\n",
      "client_email": "foo-email@foo-project.iam.gserviceaccount.com",
      "client_id": "100000000000000000001",
      "auth_uri": "https://accounts.google.com/o/oauth2/auth",
      "token_uri": "https://oauth2.googleapis.com/token",
      "auth_provider_x509_cert_url": "https://www.googleapis.com/oauth2/v1/certs",
      "client_x509_cert_url": "https://www.googleapis.com/robot/v1/metadata/x509/foo-email%40foo-project.iam.gserviceaccount.com"
})""";

constexpr std::string_view kAuthorizedUserContents = R"""({
      "type": "authorized_user",
      "client_id": "test-client-id.apps.googleusercontent.com",
      "client_secret": "test-client-secret",
      "refresh_token": "test-refresh-token"
})""";

// The minimum gRPC needs to create file-sourced external account credentials;
// the subject token file is only read when a token is requested.
constexpr std::string_view kExternalAccountContents = R"""({
      "type": "external_account",
      "audience": "//iam.googleapis.com/projects/123456/locations/global/workloadIdentityPools/test-pool/providers/test-provider",
      "subject_token_type": "urn:ietf:params:oauth:token-type:jwt",
      "token_url": "https://sts.googleapis.com/v1/token",
      "credential_source": {"file": "/var/run/secrets/test-subject-token"}
})""";

std::string WriteTempFile(std::string_view contents) {
  std::string const filename = CreateRandomFileName();
  std::ofstream(filename) << contents;
  return filename;
}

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
      : root_(CreateRandomFileName()),
#ifdef _WIN32
        home_env_("APPDATA", root_) {
    EXPECT_EQ(MakeDir(root_), 0);
    std::string const gcloud_dir = root_ + "/gcloud";
    EXPECT_EQ(MakeDir(gcloud_dir), 0);
    dirs_ = {gcloud_dir, root_};
    path_ = gcloud_dir + "/application_default_credentials.json";
#else
        home_env_("HOME", root_) {
    EXPECT_EQ(MakeDir(root_), 0);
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

  std::string const& path() const { return path_; }

 private:
  std::string root_;
  ScopedEnvironment home_env_;
  std::vector<std::string> dirs_;
  std::string path_;
};

// Tests of the library's own ADC lookup pin both of its locations, so a
// developer's real gcloud credentials can never leak into them, and clear
// `GOOGLE_CLOUD_UNIVERSE_DOMAIN` by default so host universe configuration does
// not interfere with ADC tests.
// `AdcEnvironment` points `GOOGLE_APPLICATION_CREDENTIALS` at @p adc_file (or
// unsets it when empty), points `HOME` and `APPDATA` at a directory that does
// not exist, and sets `GOOGLE_CLOUD_UNIVERSE_DOMAIN` to @p universe_domain
// (unset by default).
struct AdcEnvironment {
  explicit AdcEnvironment(std::optional<std::string> const& adc_file)
      : AdcEnvironment(adc_file, std::nullopt) {}
  AdcEnvironment(std::optional<std::string> const& adc_file,
                 std::optional<std::string> const& universe_domain)
      : env("GOOGLE_APPLICATION_CREDENTIALS", adc_file),
        home("HOME", CreateRandomFileName()),
        appdata("APPDATA", CreateRandomFileName()),
        universe("GOOGLE_CLOUD_UNIVERSE_DOMAIN", universe_domain) {}
  ScopedEnvironment env;
  ScopedEnvironment home;
  ScopedEnvironment appdata;
  ScopedEnvironment universe;
};

Options TlsOnlyOptions() {
  return Options{}.set<GrpcGoogleDefaultTlsOnlyOption>(true);
}

/// @test Verify the lookup reads the file named by the environment variable
/// and classifies a service account key.
TEST(UnifiedGrpcCredentialsTest, LookupAdcServiceAccount) {
  std::string const filename = WriteTempFile(kServiceAccountContents);
  AdcEnvironment adc(filename);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kServiceAccount);
  EXPECT_EQ(lookup->path, filename);
  EXPECT_EQ(lookup->contents, kServiceAccountContents);
  EXPECT_EQ(lookup->type, "service_account");
}

/// @test Verify the lookup classifies a gcloud user credentials file.
TEST(UnifiedGrpcCredentialsTest, LookupAdcAuthorizedUser) {
  std::string const filename = WriteTempFile(kAuthorizedUserContents);
  AdcEnvironment adc(filename);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kAuthorizedUser);
  EXPECT_EQ(lookup->type, "authorized_user");
}

/// @test Verify the lookup classifies an external account file.
TEST(UnifiedGrpcCredentialsTest, LookupAdcExternalAccount) {
  std::string const filename = WriteTempFile(kExternalAccountContents);
  AdcEnvironment adc(filename);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kExternalAccount);
  EXPECT_EQ(lookup->type, "external_account");
}

class UnifiedGrpcCredentialsAdcTypeTest
    : public ::testing::TestWithParam<std::optional<std::string>> {};

/// @test Verify the `type` values that gRPC's Google Default credentials do
/// not support are reported as unsupported, including
/// `external_account_authorized_user`, which the REST credentials accept, an
/// empty `type`, and a missing one, which is reported as unset.
TEST_P(UnifiedGrpcCredentialsAdcTypeTest, LookupAdcUnsupportedType) {
  std::optional<std::string> const& type = GetParam();
  nlohmann::json contents{{"client_id", "test-client-id"}};
  if (type) contents["type"] = *type;
  std::string const filename = WriteTempFile(contents.dump());
  AdcEnvironment adc(filename);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kUnsupportedType);
  EXPECT_EQ(lookup->type, type);
}

INSTANTIATE_TEST_SUITE_P(
    UnifiedGrpcCredentialsTest, UnifiedGrpcCredentialsAdcTypeTest,
    ::testing::Values("external_account_authorized_user",
                      "impersonated_service_account", "gdch_service_account",
                      "not-a-known-type", "", std::nullopt),
    [](::testing::TestParamInfo<std::optional<std::string>> const& info) {
      if (!info.param) return std::string{"MissingType"};
      if (info.param->empty()) return std::string{"EmptyType"};
      std::string name = *info.param;
      std::replace(name.begin(), name.end(), '-', '_');
      return name;
    });

/// @test Verify a `type` that is not a string is treated as absent rather than
/// read as a string, which would throw inside the JSON library.
TEST(UnifiedGrpcCredentialsTest, LookupAdcNonStringType) {
  std::string const filename = WriteTempFile(R"""({"type": 42})""");
  AdcEnvironment adc(filename);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kUnsupportedType);
  EXPECT_EQ(lookup->type, std::nullopt);
}

struct AdcNonObjectContentsTestCase {
  std::string test_name;
  std::string contents;
};

class UnifiedGrpcCredentialsAdcContentsTest
    : public ::testing::TestWithParam<AdcNonObjectContentsTestCase> {};

/// @test Verify that files that do not hold a JSON object are reported as
/// such, rather than as an unsupported type or a crash. The contents are kept,
/// so an empty file is distinguishable from no file at all.
TEST_P(UnifiedGrpcCredentialsAdcContentsTest, LookupAdcNotJsonObject) {
  std::string const filename = WriteTempFile(GetParam().contents);
  AdcEnvironment adc(filename);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  (void)std::remove(filename.c_str());
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kNotJsonObject);
  EXPECT_EQ(lookup->path, filename);
  EXPECT_EQ(lookup->contents, GetParam().contents);
}

INSTANTIATE_TEST_SUITE_P(
    UnifiedGrpcCredentialsTest, UnifiedGrpcCredentialsAdcContentsTest,
    ::testing::Values(AdcNonObjectContentsTestCase{"InvalidJson", "not json"},
                      AdcNonObjectContentsTestCase{"JsonArray", "[]"},
                      AdcNonObjectContentsTestCase{"JsonString",
                                                   R"("a string")"},
                      AdcNonObjectContentsTestCase{"JsonNumber", "42"},
                      AdcNonObjectContentsTestCase{"EmptyFile", ""}),
    [](::testing::TestParamInfo<AdcNonObjectContentsTestCase> const& info) {
      return info.param.test_name;
    });

/// @test Verify a configured file that cannot be opened is an error, as in the
/// REST credentials, rather than a silent fallback.
TEST(UnifiedGrpcCredentialsTest, LookupAdcMissingFile) {
  std::string const filename = CreateRandomFileName();
  AdcEnvironment adc(filename);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  EXPECT_THAT(lookup, StatusIs(StatusCode::kUnknown,
                               HasSubstr("Cannot open credentials file")));
}

/// @test Verify the gcloud file is used when the environment variable is not
/// set.
TEST(UnifiedGrpcCredentialsTest, LookupAdcWellKnownGcloudFile) {
  ScopedEnvironment env("GOOGLE_APPLICATION_CREDENTIALS", std::nullopt);
  ScopedGcloudAdcFile const gcloud(kServiceAccountContents);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kServiceAccount);
  EXPECT_EQ(lookup->path, gcloud.path());
}

/// @test Verify a missing gcloud file is not an error: the lookup reports that
/// there is no file, which selects Compute Engine credentials.
TEST(UnifiedGrpcCredentialsTest, LookupAdcNoFile) {
  AdcEnvironment adc(std::nullopt);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kNone);
  EXPECT_EQ(lookup->path, std::nullopt);
  EXPECT_EQ(lookup->contents, std::nullopt);
}

/// @test Verify an empty environment variable is treated as unset, as the
/// REST credentials and gRPC do.
TEST(UnifiedGrpcCredentialsTest, LookupAdcEmptyEnvVarFallsThrough) {
  ScopedEnvironment env("GOOGLE_APPLICATION_CREDENTIALS", "");
  ScopedGcloudAdcFile const gcloud(kAuthorizedUserContents);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kAuthorizedUser);
}

/// @test Verify the lookup copes with no home directory at all. Both `HOME`
/// and `APPDATA` are unset so the test is hermetic on every platform.
TEST(UnifiedGrpcCredentialsTest, LookupAdcNoHome) {
  ScopedEnvironment env("GOOGLE_APPLICATION_CREDENTIALS", std::nullopt);
  ScopedEnvironment home("HOME", std::nullopt);
  ScopedEnvironment appdata("APPDATA", std::nullopt);
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kNone);
}

/// @test Verify that the lookup consults the gcloud file in the home
/// directory, and that its absence means there is no credentials file. `HOME`
/// and `APPDATA` both name a directory that does not exist, so the test is
/// hermetic on every platform.
TEST(UnifiedGrpcCredentialsTest, LookupAdcNoGcloudFileInHome) {
  ScopedEnvironment env("GOOGLE_APPLICATION_CREDENTIALS", std::nullopt);
  ScopedEnvironment home("HOME", CreateRandomFileName());
  ScopedEnvironment appdata("APPDATA", CreateRandomFileName());
  StatusOr<AdcLookup> lookup = LookupApplicationDefaultCredentials();
  ASSERT_STATUS_OK(lookup);
  EXPECT_EQ(lookup->source, AdcSource::kNone);
}

/// @test Verify `GrpcGoogleDefaultTlsOnlyOption` is ignored unless set: with
/// the option false the strategy is `grpc::GoogleDefaultCredentials()`, whose
/// own handling of a missing credentials file falls through to the gcloud file
/// and the metadata server instead of failing, so the strategy is created.
TEST(UnifiedGrpcCredentialsTest, WithDefaultCredentialsTlsOnlyFalseIgnoresAdc) {
  AdcEnvironment adc(CreateRandomFileName());
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeGoogleDefaultCredentials(), cq,
          Options{}.set<GrpcGoogleDefaultTlsOnlyOption>(false));
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), IsNull());
}

/// @test Verify a service account key yields channel-level credentials: no
/// per-call configuration, as with `grpc::GoogleDefaultCredentials()`.
TEST(UnifiedGrpcCredentialsTest, WithDefaultCredentialsTlsOnlyServiceAccount) {
  std::string const filename = WriteTempFile(kServiceAccountContents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), IsNull());
}

/// @test Verify gcloud user credentials yield channel-level credentials.
TEST(UnifiedGrpcCredentialsTest, WithDefaultCredentialsTlsOnlyAuthorizedUser) {
  std::string const filename = WriteTempFile(kAuthorizedUserContents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
}

/// @test Verify a well-formed external account configuration yields
/// channel-level credentials: TLS composed with gRPC's call credentials, so no
/// per-call configuration is needed.
TEST(UnifiedGrpcCredentialsTest, WithExternalAccountCredentials) {
  CompletionQueue cq;
  ExternalAccountConfig const creds(std::string(kExternalAccountContents),
                                    Options{});
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(creds, cq);
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), IsNull());
}

/// @test Verify an external account file yields channel-level credentials.
TEST(UnifiedGrpcCredentialsTest, WithDefaultCredentialsTlsOnlyExternalAccount) {
  std::string const filename = WriteTempFile(kExternalAccountContents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
}

/// @test Verify no credentials file selects Compute Engine credentials without
/// contacting the metadata server, as the REST credentials do.
TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsTlsOnlyComputeEngineFallback) {
  AdcEnvironment adc(std::nullopt);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
}

struct UnsupportedTypeTestCase {
  std::string test_name;
  std::string contents;
  std::string expected_type;  // As printed in the error message.
};

class UnifiedGrpcCredentialsUnsupportedTypeTest
    : public ::testing::TestWithParam<UnsupportedTypeTestCase> {};

/// @test Verify a type that gRPC's Google Default credentials reject is
/// reported with the same message as the REST credentials: the `type` as
/// found, `()` for an empty string, and `(no type given)` when the member is
/// absent or not a string.
TEST_P(UnifiedGrpcCredentialsUnsupportedTypeTest,
       WithDefaultCredentialsTlsOnlyUnsupportedType) {
  std::string const filename = WriteTempFile(GetParam().contents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Unsupported credential type (" +
                                 GetParam().expected_type + ")")));
}

INSTANTIATE_TEST_SUITE_P(
    UnifiedGrpcCredentialsTest, UnifiedGrpcCredentialsUnsupportedTypeTest,
    ::testing::Values(
        UnsupportedTypeTestCase{
            "ExternalAccountAuthorizedUser",
            R"""({"type": "external_account_authorized_user"})""",
            "external_account_authorized_user"},
        UnsupportedTypeTestCase{"MissingType",
                                R"""({"client_id": "test-client-id"})""",
                                "no type given"},
        UnsupportedTypeTestCase{"NonStringType", R"""({"type": 42})""",
                                "no type given"},
        UnsupportedTypeTestCase{"EmptyType", R"""({"type": ""})""", ""}),
    [](::testing::TestParamInfo<UnsupportedTypeTestCase> const& info) {
      return info.param.test_name;
    });

/// @test Verify a service account file with a supported `type` but no usable
/// key is an error rather than a null credentials object handed to gRPC.
TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsTlsOnlyServiceAccountInvalid) {
  std::string const filename =
      WriteTempFile(R"""({"type": "service_account"})""");
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("grpc::ServiceAccountJWTAccessCredentials")));
}

/// @test Verify a user credentials file without a refresh token is an error.
TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsTlsOnlyAuthorizedUserInvalid) {
  std::string const filename =
      WriteTempFile(R"""({"type": "authorized_user"})""");
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("grpc::GoogleRefreshTokenCredentials")));
}

/// @test Verify an external account file without a credential source is an
/// error.
TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsTlsOnlyExternalAccountInvalid) {
  std::string const filename =
      WriteTempFile(R"""({"type": "external_account"})""");
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("grpc::ExternalAccountCredentials")));
}

/// @test Verify a file that is not a JSON object is reported as such.
TEST(UnifiedGrpcCredentialsTest, WithDefaultCredentialsTlsOnlyNotJsonObject) {
  std::string const filename = WriteTempFile("not json");
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("does not contain a JSON object")));
}

/// @test Verify a configured file that cannot be opened fails every RPC with
/// the same status as the REST credentials.
TEST(UnifiedGrpcCredentialsTest, WithDefaultCredentialsTlsOnlyMissingFile) {
  AdcEnvironment adc(CreateRandomFileName());
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   TlsOnlyOptions());
  ASSERT_THAT(auth, NotNull());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context),
              StatusIs(StatusCode::kUnknown,
                       HasSubstr("Cannot open credentials file")));
}

/// @test Verify the strategy is created when `CARootsFilePathOption` names a
/// readable file. Whether the roots are used is verified by the loopback
/// handshake test below.
TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsTlsOnlyCustomCACertPath) {
  std::string const ca_filename = WriteTempFile(kCACertificate);
  std::string const filename = WriteTempFile(kServiceAccountContents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeGoogleDefaultCredentials(), cq,
          TlsOnlyOptions().set<CARootsFilePathOption>(ca_filename));
  (void)std::remove(ca_filename.c_str());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
}

/// @test Verify the strategy is created when `CARootsFilePathOption` names a
/// missing file, as it is for the other TLS strategies (`LoadCAInfo()` yields
/// empty roots).
TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsTlsOnlyMissingCACertFile) {
  std::string const filename = WriteTempFile(kServiceAccountContents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeGoogleDefaultCredentials(), cq,
          TlsOnlyOptions().set<CARootsFilePathOption>(CreateRandomFileName()));
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
}

// A throwaway certificate chain for the loopback TLS server below: a CA and a
// leaf for `localhost`, both EC P-256, valid for 100 years so the test does not
// rot. Generated with
//   openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes
//     -keyout ca.key -out ca.pem -days 36500 -subj "/CN=Test-Only Invalid CA"
//     -addext "basicConstraints=critical,CA:TRUE"
//   openssl req -new -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes
//     -keyout server.key -out server.csr -subj "/CN=localhost"
//   openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial
//     -out server.pem -days 36500
//     -extfile <(echo "subjectAltName=DNS:localhost,IP:127.0.0.1,IP:::1")
// The keys were created for this test and are used nowhere else.
constexpr std::string_view kTestCACertificate = R"""(-----BEGIN CERTIFICATE-----
MIIB3jCCAYOgAwIBAgIUGgdWlyrdqVC6SB7IqHHL4f/EHGcwCgYIKoZIzj0EAwIw
OzEaMBgGA1UECgwRVGVzdC1Pbmx5IEludmFsaWQxHTAbBgNVBAMMFFRlc3QtT25s
eSBJbnZhbGlkIENBMCAXDTI2MTAyODA5MjkwNFoYDzIxMjYxMDA0MDkyOTA0WjA7
MRowGAYDVQQKDBFUZXN0LU9ubHkgSW52YWxpZDEdMBsGA1UEAwwUVGVzdC1Pbmx5
IEludmFsaWQgQ0EwWTATBgcqhkjOPQIBBggqhkjOPQMBBwNCAATWO1bj6lDqEdh8
9PlqSV7bMKm3P4ixev/nfnumdwn2lQhx/Nckk+94jKXEOMUBv0Ilvo2sNgVmOcUZ
vqICpJeio2MwYTAdBgNVHQ4EFgQU0AIjsZUDLU/twvWi/omRpZyaCa8wHwYDVR0j
BBgwFoAU0AIjsZUDLU/twvWi/omRpZyaCa8wDwYDVR0TAQH/BAUwAwEB/zAOBgNV
HQ8BAf8EBAMCAQYwCgYIKoZIzj0EAwIDSQAwRgIhAI3eAc1hdKSyMr0HIeFXCQA5
+GRlfoR87VmVxat53/MwAiEAq5V/wLaYb6DCprrb2K4+lcCb28hWfeCyq8ui8Coq
+D4=
-----END CERTIFICATE-----
)""";

constexpr std::string_view kTestServerCertificate =
    R"""(-----BEGIN CERTIFICATE-----
MIICFTCCAbqgAwIBAgIUGr/yJFruXynjDkWbnUnnjA+A454wCgYIKoZIzj0EAwIw
OzEaMBgGA1UECgwRVGVzdC1Pbmx5IEludmFsaWQxHTAbBgNVBAMMFFRlc3QtT25s
eSBJbnZhbGlkIENBMCAXDTI2MTAyODA5MjkwNFoYDzIxMjYxMDA0MDkyOTA0WjAw
MRowGAYDVQQKDBFUZXN0LU9ubHkgSW52YWxpZDESMBAGA1UEAwwJbG9jYWxob3N0
MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEGTEMyVXEeMa0qGVchcNT1OhG62AG
bUZuZzCY9UjCIUurZ6UhyWUCcgsygBQRgtqYqF+2ym51wChnxjyaMgY1+qOBpDCB
oTAMBgNVHRMBAf8EAjAAMA4GA1UdDwEB/wQEAwIHgDATBgNVHSUEDDAKBggrBgEF
BQcDATAsBgNVHREEJTAjgglsb2NhbGhvc3SHBH8AAAGHEAAAAAAAAAAAAAAAAAAA
AAEwHQYDVR0OBBYEFMHpLnTOgcbHS4L3lhwvtg3pCOv+MB8GA1UdIwQYMBaAFNAC
I7GVAy1P7cL1ov6JkaWcmgmvMAoGCCqGSM49BAMCA0kAMEYCIQDui5YFlxXHmreM
IEQ0ff+Evhh2GfW1GYN3xi6P6v1cmwIhAO9Konn0DUEQ4BfOUn6sz9VI4NSbS3Al
2tCUCwuh8AbG
-----END CERTIFICATE-----
)""";

constexpr std::string_view kTestServerKey = R"""(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQg4q4eba/bxYvpXw3S
oWV15dRs6eZBBi5mWfwgFC8f8jmhRANCAAQZMQzJVcR4xrSoZVyFw1PU6EbrYAZt
Rm5nMJj1SMIhS6tnpSHJZQJyCzKAFBGC2pioX7bKbnXAKGfGPJoyBjX6
-----END PRIVATE KEY-----
)""";

// Records the `authorization` metadata of the last `GenerateAccessToken()`
// call, so a test can tell whether call credentials were attached to the
// channel. `IAMCredentials` is used only because `grpc_utils` already links
// its proto; any unary RPC would do.
class RecordingIamCredentialsService
    : public google::iam::credentials::v1::IAMCredentials::CallbackService {
 public:
  grpc::ServerUnaryReactor* GenerateAccessToken(
      grpc::CallbackServerContext* context,
      google::iam::credentials::v1::GenerateAccessTokenRequest const*,
      google::iam::credentials::v1::GenerateAccessTokenResponse*) override {
    std::multimap<grpc::string_ref, grpc::string_ref> const& metadata =
        context->client_metadata();
    auto const it = metadata.find("authorization");
    {
      std::scoped_lock<std::mutex> lk(mu_);
      if (it == metadata.end()) {
        authorization_ = std::nullopt;
      } else {
        authorization_.emplace(it->second.data(), it->second.size());
      }
    }
    grpc::ServerUnaryReactor* reactor = context->DefaultReactor();
    reactor->Finish(grpc::Status::OK);
    return reactor;
  }

  std::optional<std::string> authorization() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return authorization_;
  }

 private:
  mutable std::mutex mu_;
  std::optional<std::string> authorization_;
};

// A TLS server on a loopback port that presents `kTestServerCertificate`.
class TlsTestServer {
 public:
  TlsTestServer() {
    grpc::SslServerCredentialsOptions ssl_options;
    ssl_options.pem_key_cert_pairs.push_back(
        {std::string(kTestServerKey), std::string(kTestServerCertificate)});
    grpc::ServerBuilder builder;
    builder.AddListeningPort("localhost:0",
                             grpc::SslServerCredentials(ssl_options), &port_);
    builder.RegisterService(&service_);
    server_ = builder.BuildAndStart();
  }
  ~TlsTestServer() { server_->Shutdown(); }

  std::string endpoint() const { return "localhost:" + std::to_string(port_); }
  RecordingIamCredentialsService const& service() const { return service_; }

 private:
  RecordingIamCredentialsService service_;
  int port_ = 0;
  std::unique_ptr<grpc::Server> server_;
};

// Sends one empty RPC to @p server over a channel created by @p auth; only
// the TLS handshake and channel-level metadata are under test.
Status CallOverTls(GrpcAuthenticationStrategy& auth,
                   TlsTestServer const& server, grpc::ClientContext& context) {
  std::shared_ptr<grpc::Channel> channel =
      auth.CreateChannel(server.endpoint(), grpc::ChannelArguments{});
  std::unique_ptr<google::iam::credentials::v1::IAMCredentials::Stub> stub =
      google::iam::credentials::v1::IAMCredentials::NewStub(channel);
  Status configured = auth.ConfigureContext(context);
  if (!configured.ok()) return configured;
  google::iam::credentials::v1::GenerateAccessTokenRequest request;
  google::iam::credentials::v1::GenerateAccessTokenResponse response;
  return MakeStatusFromRpcError(
      stub->GenerateAccessToken(&context, request, &response));
}

/// @test Verify the strategy uses TLS with the roots from
/// `CARootsFilePathOption` and attaches the ADC call credentials at the
/// channel level: an RPC to a loopback server presenting a test-only
/// certificate completes, and the server receives a bearer token.
/// `grpc::GoogleDefaultCredentials()` cannot pass this test because it ignores
/// `CARootsFilePathOption` (see the next test).
TEST(UnifiedGrpcCredentialsTest, WithDefaultCredentialsTlsOnlyHandshakes) {
  TlsTestServer server;
  std::string const ca_filename = WriteTempFile(kTestCACertificate);
  std::string const filename = WriteTempFile(kServiceAccountContents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeGoogleDefaultCredentials(), cq,
          TlsOnlyOptions().set<CARootsFilePathOption>(ca_filename));
  (void)std::remove(ca_filename.c_str());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  grpc::ClientContext context;
  // Connecting to ourselves can be slow under CI load; wait for the channel
  // rather than failing fast, with a generous deadline.
  context.set_wait_for_ready(true);
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(30));
  EXPECT_THAT(CallOverTls(*auth, server, context), IsOk());
  EXPECT_THAT(server.service().authorization(),
              Optional(StartsWith("Bearer ")));
}

/// @test Verify the control for the previous test: with the option false the
/// strategy is `grpc::GoogleDefaultCredentials()`, which ignores
/// `CARootsFilePathOption`, so the loopback server's certificate is rejected
/// and the RPC fails before reaching the service.
TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsTlsOnlyFalseIgnoresCustomRoots) {
  TlsTestServer server;
  std::string const ca_filename = WriteTempFile(kTestCACertificate);
  std::string const filename = WriteTempFile(kServiceAccountContents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeGoogleDefaultCredentials(), cq,
          Options{}
              .set<GrpcGoogleDefaultTlsOnlyOption>(false)
              .set<CARootsFilePathOption>(ca_filename));
  (void)std::remove(ca_filename.c_str());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  grpc::ClientContext context;
  // Fail fast: a rejected handshake puts the channel in TRANSIENT_FAILURE, and
  // waiting for it to become ready would only run into the deadline.
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(30));
  EXPECT_THAT(CallOverTls(*auth, server, context),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(server.service().authorization(), Eq(std::nullopt));
}

/// @test Verify the option only affects Google Default credentials: an
/// explicit credential type keeps its per-call strategy.
TEST(UnifiedGrpcCredentialsTest,
     WithAccessTokenCredentialsIgnoresTlsOnlyOption) {
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeAccessTokenCredentials(
              "test-token",
              std::chrono::system_clock::now() + std::chrono::minutes(15)),
          cq, TlsOnlyOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), NotNull());
}

/// @test Verify the option reaches the base credentials of impersonated
/// credentials, which are built with the same options for the IAM channel: a
/// missing credentials file surfaces as the TLS strategy's error instead of
/// being handled by `grpc::GoogleDefaultCredentials()`. The error is produced
/// before any RPC is attempted; the completion queue only delivers it, so the
/// test needs no network.
TEST(UnifiedGrpcCredentialsTest,
     WithImpersonateServiceAccountCredentialsTlsOnlyBaseCredentials) {
  AdcEnvironment adc(CreateRandomFileName());
  AutomaticallyCreatedBackgroundThreads background;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeImpersonateServiceAccountCredentials(
              MakeGoogleDefaultCredentials(),
              "test-only@test-project.iam.gserviceaccount.com"),
          background.cq(), TlsOnlyOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context),
              StatusIs(StatusCode::kUnknown,
                       HasSubstr("Cannot open credentials file")));
}

TEST(UnifiedGrpcCredentialsTest, WithServiceAccountCredentialsMissingFile) {
  CompletionQueue cq;
  std::shared_ptr<Credentials> creds =
      MakeServiceAccountCredentialsFromFile(CreateRandomFileName());
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*creds, cq);
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context),
              StatusIs(StatusCode::kUnknown,
                       HasSubstr("Cannot open credentials file")));
}

std::string MakeAuthorizedUserJson(
    std::optional<std::string> const& universe_domain,
    std::optional<std::string> const& token_uri) {
  nlohmann::json j{
      {"type", "authorized_user"},
      {"client_id", "test-client-id.apps.googleusercontent.com"},
      {"client_secret", "test-client-secret"},
      {"refresh_token", "test-refresh-token"},
  };
  if (universe_domain.has_value()) j["universe_domain"] = *universe_domain;
  if (token_uri.has_value()) j["token_uri"] = *token_uri;
  return j.dump();
}

class UnifiedGrpcCredentialsAuthorizedUserUniverseTest
    : public ::testing::TestWithParam<bool> {
 protected:
  static Options BaseOptions() {
    return Options{}.set<GrpcGoogleDefaultTlsOnlyOption>(GetParam());
  }
};

INSTANTIATE_TEST_SUITE_P(UnifiedGrpcCredentialsTest,
                         UnifiedGrpcCredentialsAuthorizedUserUniverseTest,
                         ::testing::Values(false, true),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "TlsOnly" : "Default";
                         });

TEST_P(UnifiedGrpcCredentialsAuthorizedUserUniverseTest, AllowsGduCases) {
  {
    // Omitted universe_domain with no configured universe.
    std::string const filename =
        WriteTempFile(MakeAuthorizedUserJson(std::nullopt, std::nullopt));
    AdcEnvironment const adc(filename);
    CompletionQueue cq;
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                     BaseOptions());
    (void)std::remove(filename.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(
        auth->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
            .get(),
        IsOk());
  }
  {
    // Explicit GDU universe_domain (case-insensitive) with matching option.
    std::string const filename =
        WriteTempFile(MakeAuthorizedUserJson("GOOGLEAPIS.COM", std::nullopt));
    AdcEnvironment const adc(filename);
    CompletionQueue cq;
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(
                Options{}.set<UniverseDomainOption>("googleapis.com")),
            cq, BaseOptions().set<UniverseDomainOption>("googleapis.com"));
    (void)std::remove(filename.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    // GOOGLE_CLOUD_UNIVERSE_DOMAIN=googleapis.com takes precedence over a
    // non-GDU UniverseDomainOption.
    std::string const filename =
        WriteTempFile(MakeAuthorizedUserJson(std::nullopt, std::nullopt));
    AdcEnvironment const adc(filename, "googleapis.com");
    CompletionQueue cq;
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(), cq,
            BaseOptions().set<UniverseDomainOption>("test-ud.net"));
    (void)std::remove(filename.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
}

TEST_P(UnifiedGrpcCredentialsAuthorizedUserUniverseTest,
       RejectsNonGduJsonWithoutTokenUri) {
  std::string const filename =
      WriteTempFile(MakeAuthorizedUserJson("test-ud.net", std::nullopt));
  AdcEnvironment const adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   BaseOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(
      auth->ConfigureContext(context),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("authorized_user"), HasSubstr("test-ud.net"),
                     HasSubstr("oauth2.googleapis.com"))));
  EXPECT_THAT(
      auth->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
          .get(),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("test-ud.net")));
  EXPECT_THAT(auth->CreateChannel("example.com:443", grpc::ChannelArguments{}),
              NotNull());
}

TEST_P(UnifiedGrpcCredentialsAuthorizedUserUniverseTest,
       RejectedStrategyChannelDoesNotReachServer) {
  TlsTestServer server;
  std::string const filename = WriteTempFile(MakeAuthorizedUserJson(
      "test-ud.net", "https://oauth2.test-ud.net/token"));
  AdcEnvironment const adc(filename);
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   BaseOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());

  // Even bypassing ConfigureContext(), CreateChannel() returns an "error:///"
  // channel that fails without contacting the target server.
  std::shared_ptr<grpc::Channel> channel =
      auth->CreateChannel(server.endpoint(), grpc::ChannelArguments{});
  ASSERT_THAT(channel, NotNull());
  std::unique_ptr<google::iam::credentials::v1::IAMCredentials::Stub> stub =
      google::iam::credentials::v1::IAMCredentials::NewStub(channel);
  grpc::ClientContext context;
  google::iam::credentials::v1::GenerateAccessTokenRequest request;
  google::iam::credentials::v1::GenerateAccessTokenResponse response;
  Status const rpc_status = MakeStatusFromRpcError(
      stub->GenerateAccessToken(&context, request, &response));
  EXPECT_THAT(rpc_status, Not(IsOk()));
  EXPECT_THAT(server.service().authorization(), Eq(std::nullopt));
}

TEST_P(UnifiedGrpcCredentialsAuthorizedUserUniverseTest,
       RejectsNonGduJsonWithTokenUriAndMatchingUniverseOption) {
  std::string const filename = WriteTempFile(MakeAuthorizedUserJson(
      "test-ud.net", "https://oauth2.test-ud.net/token"));
  AdcEnvironment const adc(filename);
  CompletionQueue cq;
  // Mirrors the Options produced by `AddUniverseDomainOption()`.
  Options const opts =
      BaseOptions()
          .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials())
          .set<UniverseDomainOption>("test-ud.net");
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(cq, opts);
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(
      auth->ConfigureContext(context),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("authorized_user"), HasSubstr("test-ud.net"),
                     HasSubstr("oauth2.googleapis.com"))));
}

TEST_P(UnifiedGrpcCredentialsAuthorizedUserUniverseTest,
       RejectsEmptyAndNonStringJsonUniverseDomain) {
  {
    std::string const filename =
        WriteTempFile(MakeAuthorizedUserJson("", std::nullopt));
    AdcEnvironment const adc(filename);
    CompletionQueue cq;
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                     BaseOptions());
    (void)std::remove(filename.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
  {
    nlohmann::json j = nlohmann::json::parse(
        MakeAuthorizedUserJson(std::nullopt, std::nullopt));
    j["universe_domain"] = 42;
    std::string const filename = WriteTempFile(j.dump());
    AdcEnvironment const adc(filename);
    CompletionQueue cq;
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                     BaseOptions());
    (void)std::remove(filename.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("expected string")));
  }
}

TEST_P(UnifiedGrpcCredentialsAuthorizedUserUniverseTest,
       RejectsGduJsonWhenNonGduOrInvalidUniverseConfigured) {
  std::string const filename =
      WriteTempFile(MakeAuthorizedUserJson(std::nullopt, std::nullopt));
  AdcEnvironment const adc(filename);
  CompletionQueue cq;
  {
    // GOOGLE_CLOUD_UNIVERSE_DOMAIN set to non-GDU.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "env-ud.net");
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                     BaseOptions());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("env-ud.net"))));
  }
  {
    // Non-GDU UniverseDomainOption on MakeGoogleDefaultCredentials().
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(
                Options{}.set<UniverseDomainOption>("cred-ud.net")),
            cq, BaseOptions());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("cred-ud.net"))));
  }
  {
    // Non-GDU UniverseDomainOption on caller options (with empty env var
    // falling through).
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "");
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(), cq,
            BaseOptions().set<UniverseDomainOption>("caller-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("caller-ud.net"))));
  }
  {
    // Empty UniverseDomainOption on credential options.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(
                Options{}.set<UniverseDomainOption>("")),
            cq, BaseOptions());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
  {
    // Empty UniverseDomainOption on caller options.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(), cq,
            BaseOptions().set<UniverseDomainOption>(""));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
  {
    // Conflicting UniverseDomainOption between credentials and caller.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(
                Options{}.set<UniverseDomainOption>("googleapis.com")),
            cq, BaseOptions().set<UniverseDomainOption>("caller-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }
  (void)std::remove(filename.c_str());
}

TEST_P(UnifiedGrpcCredentialsAuthorizedUserUniverseTest,
       RejectsNonGduWellKnownGcloudAdcFile) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS", std::nullopt);
  ScopedGcloudAdcFile const gcloud(MakeAuthorizedUserJson(
      "gcloud-ud.net", "https://oauth2.gcloud-ud.net/token"));
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                   BaseOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(
      auth->ConfigureContext(context),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("authorized_user"), HasSubstr("gcloud-ud.net"),
                     HasSubstr("oauth2.googleapis.com"))));
}

TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsFallbackToNonGduWellKnownAuthorizedUserRejected) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedGcloudAdcFile const gcloud(MakeAuthorizedUserJson(
      "fallback-ud.net", "https://oauth2.fallback-ud.net/token"));
  CompletionQueue cq;
  {
    // Missing GOOGLE_APPLICATION_CREDENTIALS falls through in gRPC to the
    // well-known gcloud file.
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS",
                                CreateRandomFileName());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("authorized_user"),
                               HasSubstr("fallback-ud.net"))));
  }
  {
    // Malformed service_account in GOOGLE_APPLICATION_CREDENTIALS falls through
    // in gRPC to the well-known gcloud file.
    std::string const broken_sa =
        WriteTempFile(R"""({"type": "service_account"})""");
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS", broken_sa);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    (void)std::remove(broken_sa.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("authorized_user"),
                               HasSubstr("fallback-ud.net"))));
  }
  {
    // Malformed GDU authorized_user in GOOGLE_APPLICATION_CREDENTIALS falls
    // through in gRPC to the well-known gcloud file.
    std::string const broken_user =
        WriteTempFile(R"""({"type": "authorized_user"})""");
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS", broken_user);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    (void)std::remove(broken_user.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("authorized_user"),
                               HasSubstr("fallback-ud.net"))));
  }
}

TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsValidEnvAdcDoesNotRejectWellKnownNonGduUser) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedGcloudAdcFile const gcloud(MakeAuthorizedUserJson(
      "unused-ud.net", "https://oauth2.unused-ud.net/token"));
  CompletionQueue cq;
  {
    std::string const sa_filename = WriteTempFile(kServiceAccountContents);
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS", sa_filename);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    (void)std::remove(sa_filename.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    std::string const ea_filename = WriteTempFile(kExternalAccountContents);
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS", ea_filename);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    (void)std::remove(ea_filename.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    std::string const user_filename = WriteTempFile(kAuthorizedUserContents);
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS",
                                user_filename);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    (void)std::remove(user_filename.c_str());
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
}

class ScopedTempFile {
 public:
  explicit ScopedTempFile(std::string_view contents)
      : path_(CreateRandomFileName()) {
    std::ofstream ofs(path_, std::ios::binary);
    ofs.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  }
  ScopedTempFile(ScopedTempFile const&) = delete;
  ScopedTempFile& operator=(ScopedTempFile const&) = delete;
  ~ScopedTempFile() {
    if (!path_.empty()) (void)std::remove(path_.c_str());
  }

  std::string const& path() const { return path_; }

 private:
  std::string path_;
};

std::string MakeServiceAccountJson(
    std::optional<std::string> const& universe_domain) {
  nlohmann::json j = nlohmann::json::parse(kServiceAccountContents);
  if (universe_domain.has_value()) j["universe_domain"] = *universe_domain;
  return j.dump();
}

std::string MakeExternalAccountJson(
    std::optional<std::string> const& universe_domain) {
  nlohmann::json j = nlohmann::json::parse(kExternalAccountContents);
  if (universe_domain.has_value()) {
    j["universe_domain"] = *universe_domain;
    if (!universe_domain->empty()) {
      j["token_url"] = "https://sts." + *universe_domain + "/v1/token";
    }
  }
  return j.dump();
}

class UnifiedGrpcCredentialsServiceAccountUniverseTest
    : public ::testing::TestWithParam<bool> {
 protected:
  static std::shared_ptr<Credentials> MakeCredentials(
      std::string const& contents, Options opts,
      std::unique_ptr<ScopedTempFile>& file_out) {
    if (GetParam()) {
      file_out = std::make_unique<ScopedTempFile>(contents);
      return MakeServiceAccountCredentialsFromFile(file_out->path(),
                                                   std::move(opts));
    }
    return MakeServiceAccountCredentials(contents, std::move(opts));
  }
};

INSTANTIATE_TEST_SUITE_P(UnifiedGrpcCredentialsTest,
                         UnifiedGrpcCredentialsServiceAccountUniverseTest,
                         ::testing::Values(false, true),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "FromFile" : "FromJson";
                         });

TEST_P(UnifiedGrpcCredentialsServiceAccountUniverseTest, AllowsMatchingCases) {
  CompletionQueue cq;
  {
    // GDU JSON (omitted universe_domain) with unset universe configuration.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson(std::nullopt), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
    auto async_ctx = std::make_shared<grpc::ClientContext>();
    EXPECT_THAT(auth->AsyncConfigureContext(async_ctx).get(), IsOk());
    EXPECT_THAT(async_ctx->credentials(), NotNull());
  }
  {
    // Explicit GDU (case-insensitive) with unset universe configuration.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds = MakeCredentials(
        MakeServiceAccountJson("GOOGLEAPIS.COM"), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Non-default universe JSON with matching caller UniverseDomainOption
    // (case-insensitive).
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson("TEST-UD.NET"), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("test-ud.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Non-default universe JSON with matching credential and caller
    // UniverseDomainOption (case-insensitive).
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds = MakeCredentials(
        MakeServiceAccountJson("test-ud.net"),
        Options{}.set<UniverseDomainOption>("Test-Ud.Net"), file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("TEST-UD.NET"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // GDU JSON with credential-only GDU UniverseDomainOption on default-GDU
    // client succeeds.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds = MakeCredentials(
        MakeServiceAccountJson(std::nullopt),
        Options{}.set<UniverseDomainOption>("GOOGLEAPIS.COM"), file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Non-default universe JSON with matching GOOGLE_CLOUD_UNIVERSE_DOMAIN
    // (takes precedence over mismatched UniverseDomainOption).
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "TEST-UD.NET");
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson("test-ud.net"), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("other-ud.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
}

TEST_P(UnifiedGrpcCredentialsServiceAccountUniverseTest,
       RejectsMismatchAndInvalidConfig) {
  CompletionQueue cq;
  {
    // Non-default universe JSON with unset UD (defaults to GDU) fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson("test-ud.net"), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
    EXPECT_THAT(context.credentials(), IsNull());
    auto async_ctx = std::make_shared<grpc::ClientContext>();
    EXPECT_THAT(auth->AsyncConfigureContext(async_ctx).get(),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
    EXPECT_THAT(async_ctx->credentials(), IsNull());
  }
  {
    // Credential-only non-default UniverseDomainOption cannot override default
    // GDU client target.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds = MakeCredentials(
        MakeServiceAccountJson("test-ud.net"),
        Options{}.set<UniverseDomainOption>("test-ud.net"), file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // GDU JSON with non-default caller UniverseDomainOption fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson(std::nullopt), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("test-ud.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // GDU JSON with non-default GOOGLE_CLOUD_UNIVERSE_DOMAIN fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "env-ud.net");
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson(std::nullopt), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("env-ud.net"))));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // Empty universe_domain in JSON fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson(""), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // Non-string universe_domain in JSON fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    nlohmann::json j = nlohmann::json::parse(kServiceAccountContents);
    j["universe_domain"] = 42;
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(j.dump(), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("expected string")));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // Empty UniverseDomainOption on cred options fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson(std::nullopt),
                        Options{}.set<UniverseDomainOption>(""), file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
  {
    // Empty UniverseDomainOption on caller options fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(MakeServiceAccountJson(std::nullopt), Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq,
                                     Options{}.set<UniverseDomainOption>(""));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
  {
    // Conflicting cred vs caller UniverseDomainOption fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds = MakeCredentials(
        MakeServiceAccountJson("test-ud.net"),
        Options{}.set<UniverseDomainOption>("test-ud.net"), file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("other-ud.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }
}

TEST_P(UnifiedGrpcCredentialsServiceAccountUniverseTest,
       RejectsMalformedJsonP12AndUnusableKeyWithoutSendingRpc) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  TlsTestServer server;
  CompletionQueue cq;
  std::vector<std::pair<std::string, std::string>> const cases = {
      {"not-json", "does not contain a JSON object"},
      {std::string("\x30\x82\x01\x02\x00not-json", 13),
       "does not contain a JSON object"},
      {R"""({"type": "service_account"})""",
       "grpc::ServiceAccountJWTAccessCredentials"},
  };
  for (auto const& [payload, expected_substr] : cases) {
    std::unique_ptr<ScopedTempFile> file;
    std::shared_ptr<Credentials> creds =
        MakeCredentials(payload, Options{}, file);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());

    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr(expected_substr)));
    EXPECT_THAT(context.credentials(), IsNull());

    auto async_ctx = std::make_shared<grpc::ClientContext>();
    EXPECT_THAT(
        auth->AsyncConfigureContext(async_ctx).get(),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr(expected_substr)));
    EXPECT_THAT(async_ctx->credentials(), IsNull());

    // Even bypassing ConfigureContext(), CreateChannel() returns an "error:///"
    // channel that fails without sending an unauthenticated RPC to the server.
    std::shared_ptr<grpc::Channel> channel =
        auth->CreateChannel(server.endpoint(), grpc::ChannelArguments{});
    ASSERT_THAT(channel, NotNull());
    std::unique_ptr<google::iam::credentials::v1::IAMCredentials::Stub> stub =
        google::iam::credentials::v1::IAMCredentials::NewStub(channel);
    grpc::ClientContext rpc_context;
    google::iam::credentials::v1::GenerateAccessTokenRequest request;
    google::iam::credentials::v1::GenerateAccessTokenResponse response;
    Status const rpc_status = MakeStatusFromRpcError(
        stub->GenerateAccessToken(&rpc_context, request, &response));
    EXPECT_THAT(rpc_status, Not(IsOk()));
    EXPECT_THAT(server.service().authorization(), Eq(std::nullopt));
  }
}

TEST(UnifiedGrpcCredentialsTest, ExternalAccountUniverseDomainValidation) {
  CompletionQueue cq;
  {
    // GDU JSON (omitted and explicit case-insensitive) with unset UD succeeds.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    for (std::optional<std::string> const& ud :
         {std::optional<std::string>{},
          std::optional<std::string>{"GOOGLEAPIS.COM"}}) {
      std::shared_ptr<Credentials> creds =
          MakeExternalAccountCredentials(MakeExternalAccountJson(ud));
      std::shared_ptr<GrpcAuthenticationStrategy> auth =
          CreateAuthenticationStrategy(*creds, cq);
      ASSERT_THAT(auth, NotNull());
      EXPECT_FALSE(auth->RequiresConfigureContext());
      grpc::ClientContext context;
      EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    }
  }
  {
    // Non-default universe JSON with matching caller UniverseDomainOption
    // (case-insensitive).
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(MakeExternalAccountJson("TEST-UD.NET"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("test-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    // Non-default universe JSON with matching cred and caller
    // UniverseDomainOption.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds = MakeExternalAccountCredentials(
        MakeExternalAccountJson("test-ud.net"),
        Options{}.set<UniverseDomainOption>("Test-Ud.Net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("TEST-UD.NET"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    // Credential-only non-default UniverseDomainOption cannot override default
    // GDU client target.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds = MakeExternalAccountCredentials(
        MakeExternalAccountJson("test-ud.net"),
        Options{}.set<UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
  }
  {
    // Non-default universe JSON with matching GOOGLE_CLOUD_UNIVERSE_DOMAIN.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "TEST-UD.NET");
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(MakeExternalAccountJson("test-ud.net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    // Non-default universe JSON with unset UD (default GDU) fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(MakeExternalAccountJson("test-ud.net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
    EXPECT_THAT(
        auth->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
            .get(),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Universe domain mismatch")));
  }
  {
    // GDU JSON with non-default caller UniverseDomainOption fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(MakeExternalAccountJson(std::nullopt));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("test-ud.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }
  {
    // GDU JSON with non-default GOOGLE_CLOUD_UNIVERSE_DOMAIN fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "env-ud.net");
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(MakeExternalAccountJson(std::nullopt));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("env-ud.net"))));
  }
  {
    // Empty, non-string, and non-object JSON fail closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    {
      std::shared_ptr<Credentials> creds =
          MakeExternalAccountCredentials(MakeExternalAccountJson(""));
      std::shared_ptr<GrpcAuthenticationStrategy> auth =
          CreateAuthenticationStrategy(*creds, cq);
      ASSERT_THAT(auth, NotNull());
      grpc::ClientContext context;
      EXPECT_THAT(
          auth->ConfigureContext(context),
          StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
    }
    {
      nlohmann::json j = nlohmann::json::parse(kExternalAccountContents);
      j["universe_domain"] = 42;
      std::shared_ptr<Credentials> creds =
          MakeExternalAccountCredentials(j.dump());
      std::shared_ptr<GrpcAuthenticationStrategy> auth =
          CreateAuthenticationStrategy(*creds, cq);
      ASSERT_THAT(auth, NotNull());
      grpc::ClientContext context;
      EXPECT_THAT(
          auth->ConfigureContext(context),
          StatusIs(StatusCode::kInvalidArgument, HasSubstr("expected string")));
    }
    {
      std::shared_ptr<Credentials> creds =
          MakeExternalAccountCredentials("not-json");
      std::shared_ptr<GrpcAuthenticationStrategy> auth =
          CreateAuthenticationStrategy(*creds, cq);
      ASSERT_THAT(auth, NotNull());
      grpc::ClientContext context;
      EXPECT_THAT(auth->ConfigureContext(context),
                  StatusIs(StatusCode::kInvalidArgument,
                           HasSubstr("does not contain a JSON object")));
    }
  }
  {
    // Empty or conflicting UniverseDomainOption fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    {
      std::shared_ptr<Credentials> creds = MakeExternalAccountCredentials(
          MakeExternalAccountJson(std::nullopt),
          Options{}.set<UniverseDomainOption>(""));
      std::shared_ptr<GrpcAuthenticationStrategy> auth =
          CreateAuthenticationStrategy(*creds, cq);
      ASSERT_THAT(auth, NotNull());
      grpc::ClientContext context;
      EXPECT_THAT(
          auth->ConfigureContext(context),
          StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
    }
    {
      std::shared_ptr<Credentials> creds = MakeExternalAccountCredentials(
          MakeExternalAccountJson("test-ud.net"),
          Options{}.set<UniverseDomainOption>("test-ud.net"));
      std::shared_ptr<GrpcAuthenticationStrategy> auth =
          CreateAuthenticationStrategy(
              *creds, cq, Options{}.set<UniverseDomainOption>("other-ud.net"));
      ASSERT_THAT(auth, NotNull());
      grpc::ClientContext context;
      EXPECT_THAT(auth->ConfigureContext(context),
                  StatusIs(StatusCode::kInvalidArgument,
                           HasSubstr("Universe domain mismatch")));
    }
  }
}

TEST(UnifiedGrpcCredentialsTest, ExternalAccountUrlValidation) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  CompletionQueue cq;
  std::string const sa_path =
      "/v1/projects/-/serviceAccounts/"
      "sa@proj.iam.gserviceaccount.com:generateAccessToken";

  // Non-default universe JSON with GDU, empty, missing, non-string, or
  // malformed token_url fails closed.
  {
    std::vector<nlohmann::json> bad_token_urls;
    for (std::string const& bad_url : std::vector<std::string>{
             "https://sts.googleapis.com/v1/token",
             "HTTPS://STS.GOOGLEAPIS.COM:443/v1/token",
             "https://accounts.google.com/o/oauth2/token",
             "https://googleapis.com/v1/token",
             "",
             "sts.my-ud.net/v1/token",
             "https://sts.my-ud.net@sts.googleapis.com/v1/token",
             "https://sts.google%61pis.com/v1/token",
         }) {
      nlohmann::json j =
          nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
      j["token_url"] = bad_url;
      bad_token_urls.push_back(std::move(j));
    }
    {
      nlohmann::json j =
          nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
      j.erase("token_url");
      bad_token_urls.push_back(std::move(j));
    }
    {
      nlohmann::json j =
          nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
      j["token_url"] = 123;
      bad_token_urls.push_back(std::move(j));
    }
    for (nlohmann::json const& j : bad_token_urls) {
      SCOPED_TRACE(j.dump());
      std::shared_ptr<Credentials> creds =
          MakeExternalAccountCredentials(j.dump());
      std::shared_ptr<GrpcAuthenticationStrategy> auth =
          CreateAuthenticationStrategy(
              *creds, cq, Options{}.set<UniverseDomainOption>("my-ud.net"));
      ASSERT_THAT(auth, NotNull());
      EXPECT_TRUE(auth->RequiresConfigureContext());
      grpc::ClientContext context;
      EXPECT_THAT(
          auth->ConfigureContext(context),
          StatusIs(StatusCode::kInvalidArgument, HasSubstr("token_url")));
    }
  }

  // Non-default universe JSON with GDU service_account_impersonation_url fails
  // closed.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["service_account_impersonation_url"] =
        "https://iamcredentials.googleapis.com" + sa_path;
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(j.dump());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("my-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("my-ud.net"))));
  }

  // GDU JSON with non-default universe or malformed
  // service_account_impersonation_url fails closed.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson(std::nullopt));
    j["service_account_impersonation_url"] =
        "https://iamcredentials.my-ud.net" + sa_path;
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(j.dump());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("my-ud.net"), HasSubstr("googleapis.com"))));
  }
  for (nlohmann::json const& bad_imp : std::vector<nlohmann::json>{
           "http://iamcredentials.googleapis.com" + sa_path,
           "https://iamcredentials.mtls.googleapis.com" + sa_path,
           "https://evil.example.com" + sa_path,
           42,
       }) {
    SCOPED_TRACE(bad_imp.dump());
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson(std::nullopt));
    j["service_account_impersonation_url"] = bad_imp;
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(j.dump());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("service_account_impersonation_url")));
  }

  // Valid non-default universe JSON with matching token_url and impersonation
  // URL succeeds.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["service_account_impersonation_url"] =
        "https://iamcredentials.my-ud.net" + sa_path;
    std::shared_ptr<Credentials> creds =
        MakeExternalAccountCredentials(j.dump());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("my-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
}

TEST(UnifiedGrpcCredentialsTest, AccessTokenUniverseDomainValidation) {
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::hours(1);
  CompletionQueue cq;
  {
    // GDU token + unset UD -> OK.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds =
        MakeAccessTokenCredentials("test-token", expiration);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Non-default universe token via env var captured at creation + matching
    // caller UD -> OK.
    std::shared_ptr<Credentials> creds;
    {
      ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "TEST-UD.NET");
      creds = MakeAccessTokenCredentials("test-token", expiration);
    }
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("test-ud.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Non-default universe token via UniverseDomainOption on cred + matching
    // caller UD -> OK.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds = MakeAccessTokenCredentials(
        "test-token", expiration,
        Options{}.set<UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("TEST-UD.NET"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Non-default universe token via UniverseDomainOption on cred + matching
    // env var -> OK.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "test-ud.net");
    std::shared_ptr<Credentials> creds = MakeAccessTokenCredentials(
        "test-token", expiration,
        Options{}.set<UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Non-default universe token (via cred option) + unset caller UD (default
    // GDU) fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds = MakeAccessTokenCredentials(
        "test-token", expiration,
        Options{}.set<UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
    EXPECT_THAT(context.credentials(), IsNull());
    auto async_ctx = std::make_shared<grpc::ClientContext>();
    EXPECT_THAT(auth->AsyncConfigureContext(async_ctx).get(),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
    EXPECT_THAT(async_ctx->credentials(), IsNull());
  }
  {
    // Non-default universe token (via env var captured at creation, then
    // unset) + unset caller UD fails closed.
    std::shared_ptr<Credentials> creds;
    {
      ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "captured-ud.net");
      creds = MakeAccessTokenCredentials("test-token", expiration);
    }
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("captured-ud.net"),
                               HasSubstr("googleapis.com"))));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // GDU token + non-default caller UniverseDomainOption fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds =
        MakeAccessTokenCredentials("test-token", expiration);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *creds, cq, Options{}.set<UniverseDomainOption>("test-ud.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // GDU token + non-default GOOGLE_CLOUD_UNIVERSE_DOMAIN fails closed.
    std::shared_ptr<Credentials> creds;
    {
      ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt);
      creds = MakeAccessTokenCredentials("test-token", expiration);
    }
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "env-ud.net");
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("env-ud.net"))));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // Empty UniverseDomainOption on cred fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds = MakeAccessTokenCredentials(
        "test-token", expiration, Options{}.set<UniverseDomainOption>(""));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // Empty UniverseDomainOption on caller fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<Credentials> creds =
        MakeAccessTokenCredentials("test-token", expiration);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq,
                                     Options{}.set<UniverseDomainOption>(""));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
    EXPECT_THAT(context.credentials(), IsNull());
  }
}

class UnifiedGrpcCredentialsGoogleDefaultUniverseTest
    : public ::testing::TestWithParam<bool> {
 protected:
  static Options BaseOptions() {
    return Options{}.set<GrpcGoogleDefaultTlsOnlyOption>(GetParam());
  }
};

INSTANTIATE_TEST_SUITE_P(UnifiedGrpcCredentialsTest,
                         UnifiedGrpcCredentialsGoogleDefaultUniverseTest,
                         ::testing::Values(false, true),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "TlsOnly" : "Default";
                         });

TEST_P(UnifiedGrpcCredentialsGoogleDefaultUniverseTest,
       ServiceAccountAndExternalAccountAdcEnvVar) {
  CompletionQueue cq;
  auto const test_adc_type =
      [&](std::function<std::string(std::optional<std::string> const&)> const&
              make_json) {
        {
          // Matching GDU (omitted UD + unset UD) -> OK.
          ScopedTempFile const file(make_json(std::nullopt));
          AdcEnvironment const adc(file.path());
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                           BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_FALSE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context), IsOk());
        }
        {
          // Matching non-default universe (caller UniverseDomainOption,
          // case-insensitive) -> OK.
          ScopedTempFile const file(make_json("TEST-UD.NET"));
          AdcEnvironment const adc(file.path());
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(
                  *MakeGoogleDefaultCredentials(), cq,
                  BaseOptions().set<UniverseDomainOption>("test-ud.net"));
          ASSERT_THAT(auth, NotNull());
          EXPECT_FALSE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context), IsOk());
        }
        {
          // Matching non-default universe (GOOGLE_CLOUD_UNIVERSE_DOMAIN) -> OK.
          ScopedTempFile const file(make_json("test-ud.net"));
          AdcEnvironment const adc(file.path(), "test-ud.net");
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                           BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_FALSE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context), IsOk());
        }
        {
          // Non-default universe ADC + unset UD (default GDU) -> fails closed.
          ScopedTempFile const file(make_json("test-ud.net"));
          AdcEnvironment const adc(file.path());
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                           BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_TRUE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context),
                      StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("Universe domain mismatch"),
                                     HasSubstr("test-ud.net"),
                                     HasSubstr("googleapis.com"))));
        }
        {
          // Credential-only non-default UniverseDomainOption on ADC cannot
          // override default GDU client target.
          ScopedTempFile const file(make_json("test-ud.net"));
          AdcEnvironment const adc(file.path());
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(
                  *MakeGoogleDefaultCredentials(
                      Options{}.set<UniverseDomainOption>("test-ud.net")),
                  cq, BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_TRUE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context),
                      StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("Universe domain mismatch"),
                                     HasSubstr("test-ud.net"),
                                     HasSubstr("googleapis.com"))));
        }
        {
          // GDU ADC + non-default caller UniverseDomainOption -> fails closed.
          ScopedTempFile const file(make_json(std::nullopt));
          AdcEnvironment const adc(file.path());
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(
                  *MakeGoogleDefaultCredentials(), cq,
                  BaseOptions().set<UniverseDomainOption>("test-ud.net"));
          ASSERT_THAT(auth, NotNull());
          EXPECT_TRUE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context),
                      StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("Universe domain mismatch"),
                                     HasSubstr("googleapis.com"),
                                     HasSubstr("test-ud.net"))));
        }
        {
          // GDU ADC + non-default GOOGLE_CLOUD_UNIVERSE_DOMAIN -> fails closed.
          ScopedTempFile const file(make_json(std::nullopt));
          AdcEnvironment const adc(file.path(), "env-ud.net");
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                           BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_TRUE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context),
                      StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("Universe domain mismatch"),
                                     HasSubstr("googleapis.com"),
                                     HasSubstr("env-ud.net"))));
        }
        {
          // Empty universe_domain in ADC JSON -> fails closed.
          ScopedTempFile const file(make_json(""));
          AdcEnvironment const adc(file.path());
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                           BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_TRUE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context),
                      StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("cannot be empty")));
        }
        {
          // Non-string universe_domain in ADC JSON -> fails closed.
          nlohmann::json j = nlohmann::json::parse(make_json(std::nullopt));
          j["universe_domain"] = 42;
          ScopedTempFile const file(j.dump());
          AdcEnvironment const adc(file.path());
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                           BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_TRUE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context),
                      StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("expected string")));
        }
      };

  test_adc_type(MakeServiceAccountJson);
  test_adc_type(MakeExternalAccountJson);
}

TEST_P(UnifiedGrpcCredentialsGoogleDefaultUniverseTest,
       ServiceAccountAndExternalAccountWellKnownGcloudAdc) {
  CompletionQueue cq;
  auto const test_well_known =
      [&](std::function<std::string(std::optional<std::string> const&)> const&
              make_json) {
        ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS",
                                    std::nullopt);
        {
          // Non-default universe well-known ADC + unset UD -> fails closed.
          ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                         std::nullopt);
          ScopedGcloudAdcFile const gcloud(make_json("gcloud-ud.net"));
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                           BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_TRUE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context),
                      StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("Universe domain mismatch"),
                                     HasSubstr("gcloud-ud.net"),
                                     HasSubstr("googleapis.com"))));
        }
        {
          // Non-default universe well-known ADC + matching caller UD -> OK.
          ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                         std::nullopt);
          ScopedGcloudAdcFile const gcloud(make_json("gcloud-ud.net"));
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(
                  *MakeGoogleDefaultCredentials(), cq,
                  BaseOptions().set<UniverseDomainOption>("gcloud-ud.net"));
          ASSERT_THAT(auth, NotNull());
          EXPECT_FALSE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context), IsOk());
        }
        {
          // GDU well-known ADC + non-default UD -> fails closed.
          ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                         "env-ud.net");
          ScopedGcloudAdcFile const gcloud(make_json(std::nullopt));
          std::shared_ptr<GrpcAuthenticationStrategy> auth =
              CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                           BaseOptions());
          ASSERT_THAT(auth, NotNull());
          EXPECT_TRUE(auth->RequiresConfigureContext());
          grpc::ClientContext context;
          EXPECT_THAT(auth->ConfigureContext(context),
                      StatusIs(StatusCode::kInvalidArgument,
                               AllOf(HasSubstr("Universe domain mismatch"),
                                     HasSubstr("googleapis.com"),
                                     HasSubstr("env-ud.net"))));
        }
      };

  test_well_known(MakeServiceAccountJson);
  test_well_known(MakeExternalAccountJson);
}

TEST_P(UnifiedGrpcCredentialsGoogleDefaultUniverseTest,
       ExternalAccountAdcUrlValidation) {
  CompletionQueue cq;
  std::string const sa_path =
      "/v1/projects/-/serviceAccounts/"
      "sa@proj.iam.gserviceaccount.com:generateAccessToken";

  // Non-default universe ADC with GDU token_url fails closed.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["token_url"] = "https://sts.googleapis.com/v1/token";
    ScopedTempFile const file(j.dump());
    AdcEnvironment const adc(file.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(), cq,
            BaseOptions().set<UniverseDomainOption>("my-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("token_url"), HasSubstr("my-ud.net"))));
  }
  // Non-default universe ADC with missing or malformed token_url fails closed.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j.erase("token_url");
    ScopedTempFile const file(j.dump());
    AdcEnvironment const adc(file.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(), cq,
            BaseOptions().set<UniverseDomainOption>("my-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument, HasSubstr("token_url")));
  }
  // Non-default universe ADC with GDU service_account_impersonation_url fails
  // closed.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["service_account_impersonation_url"] =
        "https://iamcredentials.googleapis.com" + sa_path;
    ScopedTempFile const file(j.dump());
    AdcEnvironment const adc(file.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(), cq,
            BaseOptions().set<UniverseDomainOption>("my-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("my-ud.net"))));
  }
  // GDU ADC with non-default universe or malformed
  // service_account_impersonation_url fails closed.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson(std::nullopt));
    j["service_account_impersonation_url"] =
        "https://iamcredentials.my-ud.net" + sa_path;
    ScopedTempFile const file(j.dump());
    AdcEnvironment const adc(file.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                     BaseOptions());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("my-ud.net"), HasSubstr("googleapis.com"))));
  }
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson(std::nullopt));
    j["service_account_impersonation_url"] =
        "http://iamcredentials.googleapis.com" + sa_path;
    ScopedTempFile const file(j.dump());
    AdcEnvironment const adc(file.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                     BaseOptions());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("service_account_impersonation_url")));
  }
  // Valid non-default universe ADC with matching token_url and impersonation
  // URL succeeds.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["service_account_impersonation_url"] =
        "https://iamcredentials.my-ud.net" + sa_path;
    ScopedTempFile const file(j.dump());
    AdcEnvironment const adc(file.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(), cq,
            BaseOptions().set<UniverseDomainOption>("my-ud.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
}

TEST_P(UnifiedGrpcCredentialsGoogleDefaultUniverseTest,
       ComputeEngineFallbackUniverseDomainValidation) {
  AdcEnvironment const adc(std::nullopt);
  CompletionQueue cq;
  {
    // Unset UD -> OK.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq,
                                     BaseOptions());
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    // Matching non-default universe options -> OK.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(
                Options{}.set<UniverseDomainOption>("test-ud.net")),
            cq, BaseOptions().set<UniverseDomainOption>("TEST-UD.NET"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    // Empty UniverseDomainOption on cred options -> fails closed.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(
                Options{}.set<UniverseDomainOption>("")),
            cq, BaseOptions());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
  {
    // Empty UniverseDomainOption on caller options -> fails closed.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(), cq,
            BaseOptions().set<UniverseDomainOption>(""));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
  {
    // Credential-only non-default UniverseDomainOption on GCE fallback cannot
    // override default GDU client target.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(
                Options{}.set<UniverseDomainOption>("test-ud.net")),
            cq, BaseOptions());
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
  }
  {
    // Conflicting cred vs caller UniverseDomainOption -> fails closed.
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeGoogleDefaultCredentials(
                Options{}.set<UniverseDomainOption>("test-ud-a.net")),
            cq, BaseOptions().set<UniverseDomainOption>("test-ud-b.net"));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-a.net"),
                               HasSubstr("test-ud-b.net"))));
  }
}

TEST(
    UnifiedGrpcCredentialsTest,
    WithDefaultCredentialsValidNonDefaultUniverseEnvAdcIgnoresWellKnownGduUser) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.net");
  ScopedGcloudAdcFile const gcloud(
      MakeAuthorizedUserJson(std::nullopt, std::nullopt));
  CompletionQueue cq;
  {
    ScopedTempFile const sa_file(MakeServiceAccountJson("test-ud.net"));
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS",
                                sa_file.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
  {
    ScopedTempFile const ea_file(MakeExternalAccountJson("test-ud.net"));
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS",
                                ea_file.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_FALSE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  }
}

TEST(UnifiedGrpcCredentialsTest,
     WithDefaultCredentialsFallbackToMismatchedWellKnownSaOrEaRejected) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  CompletionQueue cq;
  {
    ScopedGcloudAdcFile const gcloud(
        MakeServiceAccountJson("fallback-sa-ud.net"));
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS",
                                CreateRandomFileName());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("fallback-sa-ud.net"))));
  }
  {
    ScopedGcloudAdcFile const gcloud(
        MakeExternalAccountJson("fallback-ea-ud.net"));
    ScopedTempFile const broken_sa(R"""({"type": "service_account"})""");
    ScopedEnvironment const env("GOOGLE_APPLICATION_CREDENTIALS",
                                broken_sa.path());
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeGoogleDefaultCredentials(), cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("fallback-ea-ud.net"))));
  }
}

TEST(UnifiedGrpcCredentialsTest, ComputeEngineUniverseDomainValidation) {
  CompletionQueue cq;
  {
    // Default GDU -> OK.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeComputeEngineCredentials(), cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Caller non-default UniverseDomainOption -> OK.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeComputeEngineCredentials(), cq,
            Options{}.set<UniverseDomainOption>("test-ud.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Matching cred and caller UniverseDomainOption (case-insensitive) -> OK.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeComputeEngineCredentials(
                Options{}.set<UniverseDomainOption>("test-ud.net")),
            cq, Options{}.set<UniverseDomainOption>("TEST-UD.NET"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Credential-only GDU UniverseDomainOption on default GDU client -> OK.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeComputeEngineCredentials(
                Options{}.set<UniverseDomainOption>("GOOGLEAPIS.COM")),
            cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // GOOGLE_CLOUD_UNIVERSE_DOMAIN overrides options -> OK.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "env-ud.net");
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeComputeEngineCredentials(
                Options{}.set<UniverseDomainOption>("other-ud.net")),
            cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
  }
  {
    // Credential-only non-default UniverseDomainOption cannot override default
    // GDU client target.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeComputeEngineCredentials(
                Options{}.set<UniverseDomainOption>("test-ud.net")),
            cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
    EXPECT_THAT(context.credentials(), IsNull());
    auto async_ctx = std::make_shared<grpc::ClientContext>();
    EXPECT_THAT(auth->AsyncConfigureContext(async_ctx).get(),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
    EXPECT_THAT(async_ctx->credentials(), IsNull());
  }
  {
    // Empty UniverseDomainOption on cred -> fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeComputeEngineCredentials(
                Options{}.set<UniverseDomainOption>("")),
            cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // Empty UniverseDomainOption on caller -> fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeComputeEngineCredentials(), cq,
                                     Options{}.set<UniverseDomainOption>(""));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
    EXPECT_THAT(context.credentials(), IsNull());
  }
  {
    // Conflicting cred vs caller UniverseDomainOption -> fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeComputeEngineCredentials(
                Options{}.set<UniverseDomainOption>("test-ud-a.net")),
            cq, Options{}.set<UniverseDomainOption>("test-ud-b.net"));
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-a.net"),
                               HasSubstr("test-ud-b.net"))));
    EXPECT_THAT(context.credentials(), IsNull());
  }
}

TEST(UnifiedGrpcCredentialsTest,
     ImpersonateServiceAccountDefaultGduRejectsNonDefaultUniverse) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  CompletionQueue cq;
  constexpr std::string_view kTarget =
      "target@test-project.iam.gserviceaccount.com";

  {
    // Default GDU client rejects impersonation with non-default universe base
    // credentials.
    std::shared_ptr<Credentials> creds =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentials(
                MakeServiceAccountJson("test-ud.net")),
            std::string(kTarget));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
    EXPECT_THAT(context.credentials(), IsNull());
    auto async_ctx = std::make_shared<grpc::ClientContext>();
    EXPECT_THAT(auth->AsyncConfigureContext(async_ctx).get(),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
    EXPECT_THAT(async_ctx->credentials(), IsNull());
  }
  {
    // Credential-only non-default UniverseDomainOption on impersonation cannot
    // override default GDU client target.
    std::shared_ptr<Credentials> creds =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentials(
                MakeServiceAccountJson("test-ud.net")),
            std::string(kTarget),
            Options{}.set<UniverseDomainOption>("test-ud.net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
    EXPECT_THAT(context.credentials(), IsNull());
  }
}

// An empty directory that `HOME` and `APPDATA` name while the object is alive:
// a home directory without the gcloud file. Create it after `AdcEnvironment`,
// which points both variables at a directory that does not exist.
class ScopedEmptyHome {
 public:
  ScopedEmptyHome()
      : path_(CreateRandomFileName()),
        home_env_("HOME", path_),
        appdata_env_("APPDATA", path_) {
    EXPECT_EQ(MakeDir(path_), 0) << "path=" << path_;
  }
  ~ScopedEmptyHome() { (void)RemoveDir(path_); }

  ScopedEmptyHome(ScopedEmptyHome const&) = delete;
  ScopedEmptyHome& operator=(ScopedEmptyHome const&) = delete;

  std::string const& path() const { return path_; }

 private:
  std::string path_;
  ScopedEnvironment home_env_;
  ScopedEnvironment appdata_env_;
};

/// @test Verify any `GOOGLE_APPLICATION_CREDENTIALS` value blocks delegation,
/// even a path that does not exist. gRPC would skip such a file, but the check
/// must not depend on how gRPC validates it.
TEST(UnifiedGrpcCredentialsTest, ComputeEngineFallbackReasonEnvVarMissingFile) {
  AdcEnvironment adc(CreateRandomFileName());
  EXPECT_THAT(ComputeEngineGoogleDefaultFallbackReason(Options{}),
              Optional(HasSubstr("GOOGLE_APPLICATION_CREDENTIALS is set")));
}

/// @test Verify an empty `GOOGLE_APPLICATION_CREDENTIALS` is treated as unset,
/// as gRPC does. The home directory does not exist, so there is no gcloud file
/// either.
TEST(UnifiedGrpcCredentialsTest, ComputeEngineFallbackReasonEmptyEnvVar) {
  AdcEnvironment adc("");
  EXPECT_THAT(ComputeEngineGoogleDefaultFallbackReason(Options{}),
              Eq(std::nullopt));
}

/// @test Verify there is no file to find when the environment names no home
/// directory, which is where gRPC looks for the gcloud file.
TEST(UnifiedGrpcCredentialsTest, ComputeEngineFallbackReasonNoHome) {
  AdcEnvironment adc(std::nullopt);
  ScopedEnvironment home("HOME", std::nullopt);
  ScopedEnvironment appdata("APPDATA", std::nullopt);
  EXPECT_THAT(ComputeEngineGoogleDefaultFallbackReason(Options{}),
              Eq(std::nullopt));
}

/// @test Verify a home directory without the gcloud file reports no fallback
/// reason.
TEST(UnifiedGrpcCredentialsTest, ComputeEngineFallbackReasonNoGcloudFile) {
  AdcEnvironment adc(std::nullopt);
  ScopedEmptyHome home;
  EXPECT_THAT(ComputeEngineGoogleDefaultFallbackReason(Options{}),
              Eq(std::nullopt));
}

/// @test Verify the gcloud file in the home directory is reported.
TEST(UnifiedGrpcCredentialsTest, ComputeEngineFallbackReasonGcloudFileInHome) {
  AdcEnvironment adc(std::nullopt);
  ScopedGcloudAdcFile const gcloud(kAuthorizedUserContents);
  EXPECT_THAT(
      ComputeEngineGoogleDefaultFallbackReason(Options{}),
      Optional(HasSubstr(
          "well-known gcloud Application Default Credentials file exists")));
}

// The next three tests depend on POSIX error codes, permissions and path
// limits.
#ifndef _WIN32

/// @test Verify a home directory that is not a directory, as with
/// `HOME=/dev/null` in some containers, reports no fallback reason: nothing can
/// exist below it.
TEST(UnifiedGrpcCredentialsTest,
     ComputeEngineFallbackReasonHomeIsNotADirectory) {
  std::string const filename = WriteTempFile("not a directory");
  AdcEnvironment adc(std::nullopt);
  ScopedEnvironment home("HOME", filename);
  std::optional<std::string> const reason =
      ComputeEngineGoogleDefaultFallbackReason(Options{});
  (void)std::remove(filename.c_str());
  EXPECT_THAT(reason, Eq(std::nullopt));
}

/// @test Verify the check assumes the gcloud file is there when it cannot look
/// inside the home directory, for example when a service runs with the home
/// directory of another user.
TEST(UnifiedGrpcCredentialsTest, ComputeEngineFallbackReasonUnsearchableHome) {
  if (::geteuid() == 0) GTEST_SKIP() << "root can search any directory";
  AdcEnvironment adc(std::nullopt);
  ScopedEmptyHome home;
  ASSERT_EQ(0, ::chmod(home.path().c_str(), 0));
  EXPECT_THAT(ComputeEngineGoogleDefaultFallbackReason(Options{}),
              Optional(HasSubstr(
                  "cannot determine whether the well-known gcloud Application "
                  "Default Credentials file exists")));
}

/// @test Verify the check assumes the gcloud file is there when querying it
/// fails for a reason other than a missing path. The home directory is longer
/// than any path the system accepts.
TEST(UnifiedGrpcCredentialsTest, ComputeEngineFallbackReasonStatusError) {
  std::string const home_dir =
      PathAppend(::testing::TempDir(), std::string(8192, 'a'));
  AdcEnvironment adc(std::nullopt);
  ScopedEnvironment home("HOME", home_dir);
  EXPECT_THAT(ComputeEngineGoogleDefaultFallbackReason(Options{}),
              Optional(HasSubstr("cannot inspect the well-known gcloud "
                                 "Application Default Credentials path")));
}

#endif  // _WIN32

Options ComputeEngineUseGoogleDefaultOptions() {
  return Options{}.set<GrpcComputeEngineUseGoogleDefaultOption>(true);
}

struct ComputeEngineFallbackReasonTestCase {
  std::string test_name;
  Options options;
  std::optional<std::string> expected_reason;
};

class UnifiedGrpcCredentialsComputeEngineOptionsTest
    : public ::testing::TestWithParam<ComputeEngineFallbackReasonTestCase> {};

/// @test Verify the option guards of
/// `ComputeEngineGoogleDefaultFallbackReason()`. With no credentials file in
/// the environment it returns `std::nullopt` unless `CARootsFilePathOption` is
/// set, which gRPC's credentials cannot honor (an empty path counts, as it
/// does for `LoadCAInfo()`), or `GrpcGoogleDefaultTlsOnlyOption` is enabled.
/// This does not depend on gRPC or on the host, so every option guard is
/// verified on every platform.
TEST_P(UnifiedGrpcCredentialsComputeEngineOptionsTest,
       ComputeEngineGoogleDefaultFallbackReason) {
  AdcEnvironment adc(std::nullopt);
  std::optional<std::string> const reason =
      ComputeEngineGoogleDefaultFallbackReason(GetParam().options);
  if (GetParam().expected_reason) {
    EXPECT_THAT(reason, Optional(HasSubstr(*GetParam().expected_reason)));
  } else {
    EXPECT_THAT(reason, Eq(std::nullopt));
  }
}

INSTANTIATE_TEST_SUITE_P(
    UnifiedGrpcCredentialsTest, UnifiedGrpcCredentialsComputeEngineOptionsTest,
    ::testing::Values(
        ComputeEngineFallbackReasonTestCase{"Clean", Options{}, std::nullopt},
        ComputeEngineFallbackReasonTestCase{
            "CARootsFilePath",
            Options{}.set<CARootsFilePathOption>("test-only-roots.pem"),
            "CARootsFilePathOption is set"},
        ComputeEngineFallbackReasonTestCase{
            "EmptyCARootsFilePath", Options{}.set<CARootsFilePathOption>(""),
            "CARootsFilePathOption is set"},
        ComputeEngineFallbackReasonTestCase{
            "GoogleDefaultTlsOnly",
            Options{}.set<GrpcGoogleDefaultTlsOnlyOption>(true),
            "GrpcGoogleDefaultTlsOnlyOption is enabled"},
        ComputeEngineFallbackReasonTestCase{
            "GoogleDefaultTlsOnlyFalse",
            Options{}.set<GrpcGoogleDefaultTlsOnlyOption>(false),
            std::nullopt}),
    [](::testing::TestParamInfo<ComputeEngineFallbackReasonTestCase> const&
           info) { return info.param.test_name; });

// Captures log records with their severity, unlike `testing_util::ScopedLog`
// which retains only the message text.
class ScopedLogRecords {
 public:
  ScopedLogRecords()
      : backend_(std::make_shared<Backend>()),
        id_(LogSink::Instance().AddBackend(backend_)) {}
  ~ScopedLogRecords() { LogSink::Instance().RemoveBackend(id_); }

  std::vector<LogRecord> ExtractRecords() { return backend_->ExtractRecords(); }

 private:
  class Backend : public LogBackend {
   public:
    std::vector<LogRecord> ExtractRecords() {
      std::scoped_lock<std::mutex> lk(mu_);
      std::vector<LogRecord> result;
      result.swap(records_);
      return result;
    }

    void Process(LogRecord const& lr) override {
      std::scoped_lock<std::mutex> lk(mu_);
      records_.push_back(lr);
    }

    void ProcessWithOwnership(LogRecord lr) override {
      std::scoped_lock<std::mutex> lk(mu_);
      records_.push_back(std::move(lr));
    }

   private:
    std::mutex mu_;
    std::vector<LogRecord> records_;
  };

  std::shared_ptr<Backend> backend_;
  LogSink::BackendId id_;
};

/// @test Verify Compute Engine credentials attach the metadata server's
/// credentials to each RPC by default and emit no diagnostic log when the
/// opt-in option is unset or explicitly false. The environment has no
/// credentials file, so only the disabled option keeps
/// `grpc::GoogleDefaultCredentials()` out of the strategy.
TEST(UnifiedGrpcCredentialsTest, WithComputeEngineCredentials) {
  AdcEnvironment adc(std::nullopt);
  CompletionQueue cq;
  {
    ScopedLogRecords log;
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*MakeComputeEngineCredentials(), cq,
                                     Options{});
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
    EXPECT_THAT(log.ExtractRecords(), IsEmpty());
  }
  {
    ScopedLogRecords log;
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(
            *MakeComputeEngineCredentials(), cq,
            Options{}.set<GrpcComputeEngineUseGoogleDefaultOption>(false));
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context), IsOk());
    EXPECT_THAT(context.credentials(), NotNull());
    EXPECT_THAT(log.ExtractRecords(), IsEmpty());
  }
}

/// @test Verify the factory `CreateAuthenticationStrategy()` passes for
/// Compute Engine credentials agrees with `grpc::GoogleDefaultCredentials()`
/// on this host: the strategy uses channel credentials exactly when a direct
/// call returns some. Only gRPC can produce those credentials, so this test
/// alone depends on what gRPC returns here. On a host where gRPC returns none
/// it cannot tell that factory from one that always returns null. The
/// `MakeComputeEngineAuthenticationStrategy*` tests below cover each outcome
/// on every host with a factory the test controls.
TEST(UnifiedGrpcCredentialsTest, WithComputeEngineCredentialsUseGoogleDefault) {
  AdcEnvironment adc(std::nullopt);
  bool const grpc_has_credentials = grpc::GoogleDefaultCredentials() != nullptr;
  CompletionQueue cq;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeComputeEngineCredentials(), cq,
                                   ComputeEngineUseGoogleDefaultOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_EQ(auth->RequiresConfigureContext(), !grpc_has_credentials);
}

using MockGoogleDefaultCredentialsFactory =
    MockFunction<std::shared_ptr<grpc::ChannelCredentials>()>;

/// @test Verify `GrpcComputeEngineUseGoogleDefaultOption` selects the channel
/// credentials the factory returns when no credentials file can change their
/// identity, and logs that at `INFO`. Insecure credentials stand in for those
/// of `grpc::GoogleDefaultCredentials()`: the strategy only hands them to gRPC
/// when it creates a channel. The factory gives up its only reference, so the
/// credentials outlive the call only if the strategy keeps them.
TEST(UnifiedGrpcCredentialsTest,
     MakeComputeEngineAuthenticationStrategyUsesGoogleDefault) {
  AdcEnvironment adc(std::nullopt);
  std::shared_ptr<grpc::ChannelCredentials> credentials =
      grpc::InsecureChannelCredentials();
  std::weak_ptr<grpc::ChannelCredentials> const factory_credentials =
      credentials;
  MockGoogleDefaultCredentialsFactory factory;
  EXPECT_CALL(factory, Call).WillOnce(Return(ByMove(std::move(credentials))));
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      MakeComputeEngineAuthenticationStrategy(
          ComputeEngineUseGoogleDefaultOptions(), factory.AsStdFunction());
  ASSERT_THAT(auth, NotNull());
  EXPECT_FALSE(factory_credentials.expired());
  EXPECT_FALSE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), IsNull());
  EXPECT_THAT(
      log.ExtractRecords(),
      ElementsAre(AllOf(Field(&LogRecord::severity, Severity::GCP_LS_INFO),
                        Field(&LogRecord::message,
                              HasSubstr("Compute Engine credentials using "
                                        "grpc::GoogleDefaultCredentials()")))));
}

/// @test Verify the strategy keeps the default for Compute Engine credentials
/// and logs a warning when the factory returns null, as
/// `grpc::GoogleDefaultCredentials()` does on a host where gRPC finds no
/// metadata server.
TEST(UnifiedGrpcCredentialsTest,
     MakeComputeEngineAuthenticationStrategyNullGoogleDefault) {
  AdcEnvironment adc(std::nullopt);
  MockGoogleDefaultCredentialsFactory factory;
  EXPECT_CALL(factory, Call).WillOnce(Return(nullptr));
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      MakeComputeEngineAuthenticationStrategy(
          ComputeEngineUseGoogleDefaultOptions(), factory.AsStdFunction());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), NotNull());
  EXPECT_THAT(
      log.ExtractRecords(),
      ElementsAre(AllOf(
          Field(&LogRecord::severity, Severity::GCP_LS_WARNING),
          Field(&LogRecord::message,
                AllOf(HasSubstr("falling back to TLS-only"),
                      HasSubstr("grpc::GoogleDefaultCredentials() returned "
                                "null"))))));
}

struct ComputeEngineOptionDisabledTestCase {
  std::string test_name;
  Options options;
};

class UnifiedGrpcCredentialsComputeEngineFactoryTest
    : public ::testing::TestWithParam<ComputeEngineOptionDisabledTestCase> {};

/// @test Verify the factory is not called while the option is disabled.
/// `grpc::GoogleDefaultCredentials()` reads credentials files and may wait for
/// the metadata server, a cost clients that keep the default strategy must not
/// pay.
TEST_P(UnifiedGrpcCredentialsComputeEngineFactoryTest,
       KeepsDefaultStrategyWithoutCallingFactory) {
  AdcEnvironment adc(std::nullopt);
  MockGoogleDefaultCredentialsFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      MakeComputeEngineAuthenticationStrategy(GetParam().options,
                                              factory.AsStdFunction());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
}

INSTANTIATE_TEST_SUITE_P(
    UnifiedGrpcCredentialsTest, UnifiedGrpcCredentialsComputeEngineFactoryTest,
    ::testing::Values(
        ComputeEngineOptionDisabledTestCase{"OptionUnset", Options{}},
        ComputeEngineOptionDisabledTestCase{
            "OptionFalse",
            Options{}.set<GrpcComputeEngineUseGoogleDefaultOption>(false)}),
    [](::testing::TestParamInfo<ComputeEngineOptionDisabledTestCase> const&
           info) { return info.param.test_name; });

/// @test Verify the strategy keeps the default for Compute Engine credentials
/// and logs a warning naming `GOOGLE_APPLICATION_CREDENTIALS` when that
/// variable is set. The credentials file is one gRPC accepts on any host, so
/// `grpc::GoogleDefaultCredentials()` would return credentials for the
/// identity in that file if the strategy called it.
TEST(UnifiedGrpcCredentialsTest,
     WithComputeEngineCredentialsUseGoogleDefaultAdcFile) {
  std::string const filename = WriteTempFile(kAuthorizedUserContents);
  AdcEnvironment adc(filename);
  CompletionQueue cq;
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeComputeEngineCredentials(), cq,
                                   ComputeEngineUseGoogleDefaultOptions());
  (void)std::remove(filename.c_str());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), NotNull());
  EXPECT_THAT(
      log.ExtractRecords(),
      ElementsAre(AllOf(
          Field(&LogRecord::severity, Severity::GCP_LS_WARNING),
          Field(&LogRecord::message,
                AllOf(HasSubstr("falling back to TLS-only"),
                      HasSubstr("GOOGLE_APPLICATION_CREDENTIALS is set"))))));
}

/// @test Verify the strategy keeps the default for Compute Engine credentials
/// and logs a warning naming the well-known gcloud location when that file
/// exists.
TEST(UnifiedGrpcCredentialsTest,
     WithComputeEngineCredentialsUseGoogleDefaultGcloudAdcFile) {
  AdcEnvironment adc(std::nullopt);
  ScopedGcloudAdcFile const gcloud(kAuthorizedUserContents);
  CompletionQueue cq;
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeComputeEngineCredentials(), cq,
                                   ComputeEngineUseGoogleDefaultOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), NotNull());
  EXPECT_THAT(log.ExtractRecords(),
              ElementsAre(AllOf(
                  Field(&LogRecord::severity, Severity::GCP_LS_WARNING),
                  Field(&LogRecord::message,
                        AllOf(HasSubstr("falling back to TLS-only"),
                              HasSubstr("well-known gcloud Application Default "
                                        "Credentials file exists"))))));
}

struct ComputeEngineFallbackLogTestCase {
  std::string test_name;
  Options options;
  std::string expected_reason;
};

class UnifiedGrpcCredentialsComputeEngineFallbackLogTest
    : public ::testing::TestWithParam<ComputeEngineFallbackLogTestCase> {};

/// @test Verify each option-level guard keeps Compute Engine credentials on
/// the TLS-only strategy, logs a warning naming the blocking option, and does
/// not call the factory.
TEST_P(UnifiedGrpcCredentialsComputeEngineFallbackLogTest,
       LogsWarningWhenOptionGuardBlocksGoogleDefault) {
  AdcEnvironment adc(std::nullopt);
  MockGoogleDefaultCredentialsFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      MakeComputeEngineAuthenticationStrategy(GetParam().options,
                                              factory.AsStdFunction());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), NotNull());
  EXPECT_THAT(
      log.ExtractRecords(),
      ElementsAre(AllOf(Field(&LogRecord::severity, Severity::GCP_LS_WARNING),
                        Field(&LogRecord::message,
                              AllOf(HasSubstr("falling back to TLS-only"),
                                    HasSubstr(GetParam().expected_reason))))));
}

INSTANTIATE_TEST_SUITE_P(
    UnifiedGrpcCredentialsTest,
    UnifiedGrpcCredentialsComputeEngineFallbackLogTest,
    ::testing::Values(
        ComputeEngineFallbackLogTestCase{
            "CARootsFilePath",
            ComputeEngineUseGoogleDefaultOptions().set<CARootsFilePathOption>(
                "test-only-roots.pem"),
            "CARootsFilePathOption is set"},
        ComputeEngineFallbackLogTestCase{"EmptyCARootsFilePath",
                                         ComputeEngineUseGoogleDefaultOptions()
                                             .set<CARootsFilePathOption>(""),
                                         "CARootsFilePathOption is set"},
        ComputeEngineFallbackLogTestCase{
            "GoogleDefaultTlsOnly",
            ComputeEngineUseGoogleDefaultOptions()
                .set<GrpcGoogleDefaultTlsOnlyOption>(true),
            "GrpcGoogleDefaultTlsOnlyOption is enabled"}),
    [](::testing::TestParamInfo<ComputeEngineFallbackLogTestCase> const& info) {
      return info.param.test_name;
    });

#ifndef _WIN32

/// @test Verify an unsearchable home directory keeps Compute Engine
/// credentials on TLS-only and logs a warning explaining that the well-known
/// gcloud file could not be checked.
TEST(UnifiedGrpcCredentialsTest,
     WithComputeEngineCredentialsUseGoogleDefaultUnsearchableHome) {
  if (::geteuid() == 0) GTEST_SKIP() << "root can search any directory";
  AdcEnvironment adc(std::nullopt);
  ScopedEmptyHome home;
  ASSERT_EQ(0, ::chmod(home.path().c_str(), 0));
  CompletionQueue cq;
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeComputeEngineCredentials(), cq,
                                   ComputeEngineUseGoogleDefaultOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), NotNull());
  EXPECT_THAT(
      log.ExtractRecords(),
      ElementsAre(AllOf(
          Field(&LogRecord::severity, Severity::GCP_LS_WARNING),
          Field(&LogRecord::message,
                AllOf(HasSubstr("falling back to TLS-only"),
                      HasSubstr("cannot determine whether the well-known "
                                "gcloud Application Default Credentials file "
                                "exists"))))));
}

/// @test Verify an unexpected `status()` error keeps Compute Engine
/// credentials on TLS-only and logs a warning explaining that the well-known
/// gcloud path could not be inspected.
TEST(UnifiedGrpcCredentialsTest,
     WithComputeEngineCredentialsUseGoogleDefaultStatusError) {
  std::string const home_dir =
      PathAppend(::testing::TempDir(), std::string(8192, 'a'));
  AdcEnvironment adc(std::nullopt);
  ScopedEnvironment home("HOME", home_dir);
  CompletionQueue cq;
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*MakeComputeEngineCredentials(), cq,
                                   ComputeEngineUseGoogleDefaultOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), NotNull());
  EXPECT_THAT(
      log.ExtractRecords(),
      ElementsAre(AllOf(
          Field(&LogRecord::severity, Severity::GCP_LS_WARNING),
          Field(&LogRecord::message,
                AllOf(HasSubstr("falling back to TLS-only"),
                      HasSubstr("cannot inspect the well-known gcloud "
                                "Application Default Credentials path"))))));
}

#endif  // _WIN32

/// @test Verify the option only affects Compute Engine credentials: another
/// credential type keeps its per-call strategy and emits no diagnostic log.
TEST(UnifiedGrpcCredentialsTest,
     WithAccessTokenCredentialsIgnoresComputeEngineUseGoogleDefaultOption) {
  AdcEnvironment adc(std::nullopt);
  CompletionQueue cq;
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeAccessTokenCredentials(
              "test-token",
              std::chrono::system_clock::now() + std::chrono::minutes(15)),
          cq, ComputeEngineUseGoogleDefaultOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(auth->ConfigureContext(context), IsOk());
  EXPECT_THAT(context.credentials(), NotNull());
  EXPECT_THAT(log.ExtractRecords(), IsEmpty());
}

/// @test Verify universe-domain validation for Compute Engine credentials runs
/// before `GrpcComputeEngineUseGoogleDefaultOption`, so a misconfigured
/// universe domain fails closed without consulting
/// `grpc::GoogleDefaultCredentials()` or logging a DirectPath diagnostic.
TEST(UnifiedGrpcCredentialsTest,
     ComputeEngineUniverseDomainValidationRunsBeforeGoogleDefault) {
  AdcEnvironment adc(std::nullopt);
  CompletionQueue cq;
  ScopedLogRecords log;
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(
          *MakeComputeEngineCredentials(
              Options{}.set<UniverseDomainOption>("my-tpc.com")),
          cq, ComputeEngineUseGoogleDefaultOptions());
  ASSERT_THAT(auth, NotNull());
  EXPECT_TRUE(auth->RequiresConfigureContext());
  grpc::ClientContext context;
  EXPECT_THAT(
      auth->ConfigureContext(context),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Universe domain mismatch"),
                     HasSubstr("my-tpc.com"), HasSubstr("googleapis.com"))));
  EXPECT_THAT(context.credentials(), IsNull());
  EXPECT_THAT(log.ExtractRecords(), IsEmpty());
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

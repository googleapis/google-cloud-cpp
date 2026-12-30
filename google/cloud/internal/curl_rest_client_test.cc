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

#include "google/cloud/internal/curl_rest_client.h"
#include "google/cloud/access_token.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/curl_handle_factory.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/internal/oauth2_decorate_credentials.h"
#include "google/cloud/internal/oauth2_google_application_default_credentials_file.h"
#include "google/cloud/internal/parse_service_account_p12_file.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/internal/rest_context.h"
#include "google/cloud/internal/rest_request.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#ifndef _WIN32
#include "google/cloud/internal/http_payload.h"
#include "google/cloud/testing_util/loopback_http_server.h"
#endif

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::Not;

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
  static auto generator = internal::DefaultPRNG(std::random_device{}());
  std::string filename = internal::PathAppend(
      ::testing::TempDir(),
      internal::Sample(generator, 16, "abcdefghijklmnopqrstuvwxyz0123456789") +
          ".p12");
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

ScopedTempFile WriteTempJsonFile(std::string_view contents) {
  static auto generator = internal::DefaultPRNG(std::random_device{}());
  std::string filename = internal::PathAppend(
      ::testing::TempDir(),
      internal::Sample(generator, 16, "abcdefghijklmnopqrstuvwxyz0123456789") +
          ".json");
  std::ofstream ofs(filename);
  ofs << contents;
  return ScopedTempFile{std::move(filename)};
}

std::string MakeServiceAccountJson(
    std::optional<std::string_view> universe_domain) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();
  StatusOr<oauth2_internal::ServiceAccountCredentialsInfo> p12_info =
      oauth2_internal::ParseServiceAccountP12File(p12_file.path, Options{});
  EXPECT_THAT(p12_info, IsOk());
  nlohmann::json sa = {
      {"type", "service_account"},
      {"project_id", "foo-project"},
      {"private_key_id", "a1a111aa1111a11a11a11aa111a111a1a1111111"},
      {"private_key", p12_info ? p12_info->private_key : std::string{}},
      {"client_email", "foo-email@foo-project.iam.gserviceaccount.com"},
      {"client_id", "100000000000000000001"},
  };
  if (universe_domain.has_value()) {
    sa["universe_domain"] = std::string(*universe_domain);
  }
  return sa.dump();
}

constexpr char kGduAuthorizedUserJson[] = R"""({
  "client_id": "test-client-id.apps.googleusercontent.com",
  "client_secret": "test-client-secret",
  "refresh_token": "1/test-refresh-token",
  "type": "authorized_user"
})""";

constexpr char kNonDefaultUniverseAuthorizedUserJson[] = R"""({
  "client_id": "test-client-id.apps.googleusercontent.com",
  "client_secret": "test-client-secret",
  "refresh_token": "1/test-refresh-token",
  "token_uri": "https://oauth2.test-ud.net/token",
  "type": "authorized_user",
  "universe_domain": "test-ud.net"
})""";

constexpr char kGduExternalAccountJson[] = R"""({
  "type": "external_account",
  "audience": "test-audience",
  "subject_token_type": "test-subject-token-type",
  "token_url": "https://sts.googleapis.com/v1/token",
  "credential_source": {"url": "https://subject.invalid/"}
})""";

constexpr char kNonDefaultUniverseExternalAccountJson[] = R"""({
  "type": "external_account",
  "audience": "test-audience",
  "subject_token_type": "test-subject-token-type",
  "token_url": "https://sts.test-ud.net/v1/token",
  "credential_source": {"url": "https://subject.invalid/"},
  "universe_domain": "test-ud.net"
})""";

TEST(CurlRestClientStandaloneFunctions, HostHeader) {
  struct Test {
    std::string endpoint;
    std::string authority;
    std::string expected;
  } cases[] = {
      {"https://storage.googleapis.com", "storage.googleapis.com",
       "host: storage.googleapis.com"},
      {"https://storage.googleapis.com", "", "host: storage.googleapis.com"},
      {"https://storage.googleapis.com", "auth", "host: auth"},
      {"https://storage.googleapis.com:443", "storage.googleapis.com",
       "host: storage.googleapis.com"},
      {"https://restricted.googleapis.com", "storage.googleapis.com",
       "host: storage.googleapis.com"},
      {"https://private.googleapis.com", "storage.googleapis.com",
       "host: storage.googleapis.com"},
      {"https://restricted.googleapis.com", "iamcredentials.googleapis.com",
       "host: iamcredentials.googleapis.com"},
      {"https://private.googleapis.com", "iamcredentials.googleapis.com",
       "host: iamcredentials.googleapis.com"},
      {"http://localhost:8080", "", ""},
      {"http://localhost:8080", "auth", "host: auth"},
      {"http://[::1]", "", ""},
      {"http://[::1]/", "", ""},
      {"http://[::1]/foo/bar", "", ""},
      {"http://[::1]:8080/", "", ""},
      {"http://[::1]:8080/foo/bar", "", ""},
      {"http://localhost:8080", "", ""},
      {"https://storage-download.127.0.0.1.nip.io/xmlapi/", "", ""},
      {"https://gcs.127.0.0.1.nip.io/storage/v1/", "", ""},
      {"https://gcs.127.0.0.1.nip.io:4443/upload/storage/v1/", "", ""},
      {"https://gcs.127.0.0.1.nip.io:4443/upload/storage/v1/", "", ""},
  };

  for (auto const& test : cases) {
    SCOPED_TRACE("Testing for " + test.endpoint + ", " + test.authority);
    Options options;
    if (!test.authority.empty()) options.set<AuthorityOption>(test.authority);
    auto const actual = CurlRestClient::HostHeader(options, test.endpoint);
    EXPECT_EQ(test.expected, std::string(actual));
  }
}

TEST(CurlRestClientTest, ForwardsUniverseDomainToExplicitP12Credentials) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();

  Options options =
      Options{}
          .set<internal::UniverseDomainOption>("my-ud.net")
          .set<UnifiedCredentialsOption>(
              MakeServiceAccountCredentialsFromFile(p12_file.path));
  std::unique_ptr<RestClient> client =
      MakeDefaultRestClient("https://storage.my-ud.net", std::move(options));

  RestContext context;
  RestRequest request;
  StatusOr<std::unique_ptr<RestResponse>> response =
      client->Get(context, request);
  EXPECT_THAT(response,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
}

TEST(CurlRestClientTest,
     ForwardsUniverseDomainToExplicitGoogleDefaultCredentialsP12) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();
  ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                  p12_file.path);

  Options options =
      Options{}
          .set<internal::UniverseDomainOption>("my-ud.net")
          .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials());
  std::unique_ptr<RestClient> client =
      MakeDefaultRestClient("https://storage.my-ud.net", std::move(options));

  RestContext context;
  RestRequest request;
  StatusOr<std::unique_ptr<RestResponse>> response =
      client->Get(context, request);
  EXPECT_THAT(response,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
}

TEST(CurlRestClientTest, ForwardsUniverseDomainToImpersonatedP12Credentials) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const p12_file = WriteTempP12File();

  std::shared_ptr<Credentials> creds = MakeImpersonateServiceAccountCredentials(
      MakeServiceAccountCredentialsFromFile(p12_file.path),
      "target@invalid-test-only.iam.gserviceaccount.com");
  Options options = Options{}
                        .set<internal::UniverseDomainOption>("my-ud.net")
                        .set<UnifiedCredentialsOption>(std::move(creds));
  std::unique_ptr<RestClient> client =
      MakeDefaultRestClient("https://storage.my-ud.net", std::move(options));

  RestContext context;
  RestRequest request;
  StatusOr<std::unique_ptr<RestResponse>> response =
      client->Get(context, request);
  EXPECT_THAT(response,
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("PKCS#12"), HasSubstr("my-ud.net"))));
}

TEST(CurlRestClientTest, DefaultGduClientRejectsNonDefaultUniverseCredentials) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const exp =
      std::chrono::system_clock::now() + std::chrono::hours(1);

  auto expect_rejected = [](std::shared_ptr<Credentials> creds) {
    std::unique_ptr<RestClient> client = MakeDefaultRestClient(
        "https://storage.googleapis.com",
        Options{}.set<UnifiedCredentialsOption>(std::move(creds)));
    RestContext context;
    RestRequest request;
    StatusOr<std::unique_ptr<RestResponse>> response =
        client->Get(context, request);
    EXPECT_THAT(response, StatusIs(StatusCode::kInvalidArgument,
                                   AllOf(HasSubstr("Universe domain mismatch"),
                                         HasSubstr("test-ud.net"),
                                         HasSubstr("googleapis.com"))));
  };

  std::string const non_default_sa_json = MakeServiceAccountJson("test-ud.net");

  expect_rejected(internal::MakeUserAccountCredentials(
      kNonDefaultUniverseAuthorizedUserJson));
  expect_rejected(MakeServiceAccountCredentials(non_default_sa_json));
  expect_rejected(
      MakeExternalAccountCredentials(kNonDefaultUniverseExternalAccountJson));
  expect_rejected(MakeAccessTokenCredentials(
      "tok", exp,
      Options{}.set<internal::UniverseDomainOption>("test-ud.net")));
  expect_rejected(MakeImpersonateServiceAccountCredentials(
      MakeServiceAccountCredentials(non_default_sa_json),
      "target@invalid-test-only.iam.gserviceaccount.com"));

  for (std::string_view const adc_json :
       {std::string_view(kNonDefaultUniverseAuthorizedUserJson),
        std::string_view(non_default_sa_json),
        std::string_view(kNonDefaultUniverseExternalAccountJson)}) {
    ScopedTempFile const adc_file = WriteTempJsonFile(adc_json);
    ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                    adc_file.path);
    expect_rejected(MakeGoogleDefaultCredentials());
  }
}

TEST(CurlRestClientTest, NonDefaultUniverseClientOptionRejectsGduCredentials) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const exp =
      std::chrono::system_clock::now() + std::chrono::hours(1);

  auto expect_rejected = [](std::shared_ptr<Credentials> creds) {
    std::unique_ptr<RestClient> client = MakeDefaultRestClient(
        "https://storage.test-ud.net",
        Options{}
            .set<internal::UniverseDomainOption>("test-ud.net")
            .set<UnifiedCredentialsOption>(std::move(creds)));
    RestContext context;
    RestRequest request;
    StatusOr<std::unique_ptr<RestResponse>> response =
        client->Get(context, request);
    EXPECT_THAT(response, StatusIs(StatusCode::kInvalidArgument,
                                   AllOf(HasSubstr("Universe domain mismatch"),
                                         HasSubstr("googleapis.com"),
                                         HasSubstr("test-ud.net"))));
  };

  expect_rejected(internal::MakeUserAccountCredentials(kGduAuthorizedUserJson));
  expect_rejected(
      MakeServiceAccountCredentials(MakeServiceAccountJson(std::nullopt)));
  expect_rejected(MakeExternalAccountCredentials(kGduExternalAccountJson));
  expect_rejected(MakeAccessTokenCredentials("tok", exp));

  ScopedTempFile const adc_file = WriteTempJsonFile(kGduAuthorizedUserJson);
  ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                  adc_file.path);
  expect_rejected(MakeGoogleDefaultCredentials());
}

TEST(CurlRestClientTest, NonDefaultUniverseEnvVarRejectsGduCredentials) {
  std::chrono::system_clock::time_point const exp =
      std::chrono::system_clock::now() + std::chrono::hours(1);
  // Create the GDU access token while GOOGLE_CLOUD_UNIVERSE_DOMAIN is unset so
  // it defaults to GDU rather than capturing the non-default universe env var
  // at construction.
  std::shared_ptr<Credentials> gdu_access_token;
  {
    ScopedEnvironment const unset_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                      std::nullopt);
    gdu_access_token = MakeAccessTokenCredentials("tok", exp);
  }

  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.net");

  auto expect_rejected = [](std::shared_ptr<Credentials> creds) {
    std::unique_ptr<RestClient> client = MakeDefaultRestClient(
        "https://storage.test-ud.net",
        Options{}.set<UnifiedCredentialsOption>(std::move(creds)));
    RestContext context;
    RestRequest request;
    StatusOr<std::unique_ptr<RestResponse>> response =
        client->Get(context, request);
    EXPECT_THAT(response, StatusIs(StatusCode::kInvalidArgument,
                                   AllOf(HasSubstr("Universe domain mismatch"),
                                         HasSubstr("googleapis.com"),
                                         HasSubstr("test-ud.net"))));
  };

  expect_rejected(internal::MakeUserAccountCredentials(kGduAuthorizedUserJson));
  expect_rejected(
      MakeServiceAccountCredentials(MakeServiceAccountJson(std::nullopt)));
  expect_rejected(MakeExternalAccountCredentials(kGduExternalAccountJson));
  expect_rejected(std::move(gdu_access_token));

  ScopedTempFile const adc_file = WriteTempJsonFile(kGduAuthorizedUserJson);
  ScopedEnvironment const adc_env(oauth2_internal::GoogleAdcEnvVar(),
                                  adc_file.path);
  expect_rejected(MakeGoogleDefaultCredentials());
}

TEST(CurlRestClientTest, EmptyUniverseDomainOptionFailsClosed) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const exp =
      std::chrono::system_clock::now() + std::chrono::hours(1);

  auto expect_rejected = [](std::shared_ptr<Credentials> creds) {
    std::unique_ptr<RestClient> client = MakeDefaultRestClient(
        "https://storage.googleapis.com",
        Options{}
            .set<internal::UniverseDomainOption>("")
            .set<UnifiedCredentialsOption>(std::move(creds)));
    RestContext context;
    RestRequest request;
    StatusOr<std::unique_ptr<RestResponse>> response =
        client->Get(context, request);
    EXPECT_THAT(response,
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  };

  expect_rejected(internal::MakeUserAccountCredentials(kGduAuthorizedUserJson));
  expect_rejected(
      MakeServiceAccountCredentials(MakeServiceAccountJson(std::nullopt)));
  expect_rejected(MakeAccessTokenCredentials("tok", exp));
}

TEST(CurlRestClientTest, RejectsInvalidHeadersAcrossAllHttpMethods) {
  auto pool = std::make_shared<PooledCurlHandleFactory>(2);
  CurlRestClient client("https://storage.googleapis.com", pool, Options{});
  std::string const payload = "{}";

  auto make_bad_request = [] {
    RestRequest request("/storage/v1/b/my-bucket");
    request.AddHeader("If-None-Match",
                      "\"etag\"\r\nx-goog-user-project: probe");
    return request;
  };

  {
    RestContext context;
    EXPECT_THAT(
        client.Get(context, make_bad_request()),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'if-none-match'")));
  }
  {
    RestContext context;
    EXPECT_THAT(
        client.Delete(context, make_bad_request()),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'if-none-match'")));
  }
  {
    RestContext context;
    EXPECT_THAT(
        client.Put(context, make_bad_request(), {absl::MakeConstSpan(payload)}),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'if-none-match'")));
  }
  {
    RestContext context;
    EXPECT_THAT(
        client.Patch(context, make_bad_request(),
                     {absl::MakeConstSpan(payload)}),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'if-none-match'")));
  }
  {
    RestContext context;
    EXPECT_THAT(
        client.Post(context, make_bad_request(),
                    {absl::MakeConstSpan(payload)}),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'if-none-match'")));
  }
  {
    RestContext context;
    EXPECT_THAT(
        client.Post(context, make_bad_request(),
                    std::vector<std::pair<std::string, std::string>>{
                        {"grant_type", "refresh_token"}}),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'if-none-match'")));
  }
  // Validation happens before borrowing a CURL handle from the pool.
  EXPECT_EQ(pool->CurrentHandleCount(), 0);
}

TEST(CurlRestClientTest, RejectsInvalidContextRequestHostUserAgentAndAuth) {
  auto pool = std::make_shared<PooledCurlHandleFactory>(2);
  CurlRestClient client("https://storage.googleapis.com", pool, Options{});

  // Invalid RestContext header value (e.g., UserProjectOption / SetMetadata).
  {
    RestContext context;
    context.AddHeader("x-goog-user-project", "proj\nx-injected: 1");
    RestRequest request("/storage/v1/b/my-bucket");
    EXPECT_THAT(
        client.Get(context, request),
        StatusIs(
            StatusCode::kInvalidArgument,
            AllOf(HasSubstr(
                      "Invalid HTTP header value for 'x-goog-user-project'"),
                  Not(HasSubstr("x-injected")))));
  }

  // Embedded NUL in RestRequest header value (e.g., simple upload ContentType).
  {
    RestContext context;
    RestRequest request("/upload/storage/v1/b/my-bucket/o");
    request.AddHeader("Content-Type",
                      std::string("text/plain\0x-probe: 1", 21));
    EXPECT_THAT(
        client.Post(context, request, std::vector<absl::Span<char const>>{}),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'content-type'")));
  }

  // Invalid header names (empty, colon, semicolon, whitespace, CRLF).
  for (std::string const& bad_name :
       {std::string(""), std::string("x-bad: name"), std::string("x-bad;"),
        std::string("x bad"), std::string("x-bad\r\nx-injected")}) {
    RestContext context;
    RestRequest request("/storage/v1/b/my-bucket");
    request.AddHeader(bad_name, "value");
    EXPECT_THAT(client.Get(context, request),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Invalid HTTP header name")));
  }

  // Invalid AuthorityOption (Host header).
  {
    RestContext context(Options{}.set<AuthorityOption>(
        "storage.googleapis.com\r\nx-injected: 1"));
    RestRequest request("/storage/v1/b/my-bucket");
    EXPECT_THAT(client.Get(context, request),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Invalid HTTP header value for 'host'")));
  }

  // Invalid UserAgentProductsOption (CURLOPT_USERAGENT).
  {
    RestContext context(Options{}.set<UserAgentProductsOption>(
        {"my-app/1.0\r\nx-injected: 1"}));
    RestRequest request("/storage/v1/b/my-bucket");
    EXPECT_THAT(
        client.Get(context, request),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'user-agent'")));
  }
  EXPECT_EQ(pool->CurrentHandleCount(), 0);

  // Invalid credential header values (caught before hitting the wire without
  // leaking the secret or discarding the pooled handle).
  std::chrono::system_clock::time_point const exp =
      std::chrono::system_clock::now() + std::chrono::hours(1);
  {
    CurlRestClient auth_client(
        "https://storage.googleapis.com", pool,
        Options{}.set<UnifiedCredentialsOption>(
            MakeAccessTokenCredentials("secret-tok\r\nx-injected: 1", exp)));
    RestContext context;
    RestRequest request("/storage/v1/b/my-bucket");
    EXPECT_THAT(
        auth_client.Get(context, request),
        StatusIs(
            StatusCode::kInvalidArgument,
            AllOf(HasSubstr("Invalid HTTP header value for 'authorization'"),
                  Not(HasSubstr("secret-tok")))));
    EXPECT_EQ(pool->CurrentHandleCount(), 1);
  }
  {
    CurlRestClient api_key_client(
        "https://storage.googleapis.com", pool,
        Options{}.set<UnifiedCredentialsOption>(
            MakeApiKeyCredentials("secret-key\nx-injected: 1")));
    RestContext context;
    RestRequest request("/storage/v1/b/my-bucket");
    EXPECT_THAT(
        api_key_client.Get(context, request),
        StatusIs(
            StatusCode::kInvalidArgument,
            AllOf(HasSubstr("Invalid HTTP header value for 'x-goog-api-key'"),
                  Not(HasSubstr("secret-key")))));
    EXPECT_EQ(pool->CurrentHandleCount(), 1);
  }
}

#ifndef _WIN32
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::LoopbackHttpServer;

/// @test A test can configure status, headers, and body across connections.
TEST(CurlRestClientTest, ReadsConfiguredLoopbackResponse) {
  ScopedEnvironment const http_proxy("http_proxy", std::nullopt);
  ScopedEnvironment const http_proxy_upper("HTTP_PROXY", std::nullopt);
  ScopedEnvironment const all_proxy("all_proxy", std::nullopt);
  ScopedEnvironment const all_proxy_upper("ALL_PROXY", std::nullopt);

  // Build the response in an inner scope so LoopbackHttpServer must own its
  // copy rather than retain a view into local storage.
  std::optional<LoopbackHttpServer> server;
  {
    std::string const raw_response =
        "HTTP/1.1 201 Created\r\n"
        "ETag: \"v1\"\r\n"
        "Content-Length: 7\r\n"
        "Connection: close\r\n\r\n"
        "created";
    server.emplace(raw_response);
  }
  ASSERT_TRUE(server->is_valid());
  std::unique_ptr<RestClient> client =
      MakeDefaultRestClient(server->endpoint(), Options{});

  {
    RestContext context;
    StatusOr<std::unique_ptr<RestResponse>> response =
        client->Get(context, RestRequest("/first"));
    ASSERT_THAT(response, IsOk());
    EXPECT_THAT((*response)->StatusCode(),
                ::testing::Eq(HttpStatusCode::kCreated));
    EXPECT_THAT((*response)->Headers(),
                ::testing::Contains(::testing::Pair("etag", "\"v1\"")));
    EXPECT_THAT(ReadAll(std::move(**response).ExtractPayload()),
                IsOkAndHolds("created"));
    EXPECT_THAT(server->connection_count(), ::testing::Eq(1));
    EXPECT_THAT(server->last_request(), HasSubstr("GET /first "));
  }
  {
    RestContext context;
    StatusOr<std::unique_ptr<RestResponse>> response =
        client->Get(context, RestRequest("/second"));
    ASSERT_THAT(response, IsOk());
    EXPECT_THAT((*response)->StatusCode(),
                ::testing::Eq(HttpStatusCode::kCreated));
    EXPECT_THAT((*response)->Headers(),
                ::testing::Contains(::testing::Pair("etag", "\"v1\"")));
    EXPECT_THAT(ReadAll(std::move(**response).ExtractPayload()),
                IsOkAndHolds("created"));
    EXPECT_THAT(server->connection_count(), ::testing::Eq(2));
    EXPECT_THAT(server->last_request(), HasSubstr("GET /second "));
  }
}

TEST(CurlRestClientTest, WireLevelBlocksHeaderInjectionAndAllowsValidHeaders) {
  ScopedEnvironment const http_proxy("http_proxy", std::nullopt);
  ScopedEnvironment const http_proxy_upper("HTTP_PROXY", std::nullopt);
  ScopedEnvironment const all_proxy("all_proxy", std::nullopt);
  ScopedEnvironment const all_proxy_upper("ALL_PROXY", std::nullopt);

  LoopbackHttpServer server;
  ASSERT_TRUE(server.is_valid());

  std::unique_ptr<RestClient> client =
      MakeDefaultRestClient(server.endpoint(), Options{});

  // CRLF, bare LF, and embedded NUL injections must never touch the wire.
  for (std::string const& bad_value :
       {std::string("\"etag\"\r\nx-goog-user-project: probe"),
        std::string("\"etag\"\nx-goog-user-project: probe"),
        std::string("text/plain\0x-probe: 1", 21)}) {
    RestContext context;
    RestRequest request("/test");
    request.AddHeader("If-None-Match", bad_value);
    EXPECT_THAT(
        client->Get(context, request),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'if-none-match'")));
  }
  {
    RestContext context(
        Options{}.set<UserAgentProductsOption>({"app/1.0\r\nx-injected: 1"}));
    RestRequest request("/test");
    EXPECT_THAT(
        client->Get(context, request),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Invalid HTTP header value for 'user-agent'")));
  }
  EXPECT_EQ(server.connection_count(), 0);

  // Valid headers (including HTAB, obs-text, and empty Transfer-Encoding)
  // proceed cleanly over the wire.
  RestContext context;
  RestRequest valid_request("/test");
  valid_request.AddHeader("If-None-Match", "\"etag\"");
  valid_request.AddHeader("X-Tab", "a\tb");
  valid_request.AddHeader("X-Obs-Text", "obs-\xc3\xa9");
  valid_request.AddHeader("Transfer-Encoding", "");
  StatusOr<std::unique_ptr<RestResponse>> response =
      client->Get(context, valid_request);
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ((*response)->StatusCode(), HttpStatusCode::kOk);
  EXPECT_THAT(ReadAll(std::move(**response).ExtractPayload()),
              IsOkAndHolds("ok"));
  EXPECT_EQ(server.connection_count(), 1);
  EXPECT_THAT(server.last_request(),
              AllOf(HasSubstr("if-none-match: \"etag\"\r\n"),
                    HasSubstr("x-tab: a\tb\r\n"),
                    HasSubstr("x-obs-text: obs-\xc3\xa9\r\n"),
                    Not(HasSubstr("transfer-encoding")),
                    Not(HasSubstr("Transfer-Encoding"))));
}
#endif

TEST(CurlRestClientTest, AppliesAndReleasesRefreshCredentialsDecoratorOption) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  // CurlRestClient must unset RefreshCredentialsDecoratorOption across all
  // credential paths (non-refreshing credentials, no credentials, and invalid
  // universe domain) so the closure is released immediately.
  auto verify_releases_decorator = [](std::string const& label,
                                      Options base_opts) {
    SCOPED_TRACE(label);
    std::weak_ptr<int> weak_sentinel;
    std::unique_ptr<RestClient> client;
    {
      auto sentinel = std::make_shared<int>(42);
      weak_sentinel = sentinel;
      base_opts.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
          [s = std::move(sentinel)](
              std::shared_ptr<oauth2_internal::Credentials> impl) {
            (void)s;
            return impl;
          });
      client = MakeDefaultRestClient("https://storage.googleapis.com",
                                     std::move(base_opts));
    }
    EXPECT_NE(client, nullptr);
    EXPECT_TRUE(weak_sentinel.expired());
  };
  verify_releases_decorator(
      "non_refreshing_credentials",
      Options{}.set<UnifiedCredentialsOption>(MakeInsecureCredentials()));
  verify_releases_decorator("no_credentials", Options{});
  verify_releases_decorator(
      "invalid_universe_domain",
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<internal::UniverseDomainOption>(""));

  // CurlRestClient also drops UnifiedCredentialsOption after mapping so any
  // credential-level RefreshCredentialsDecoratorOption closure (for example on
  // MakeAccessTokenCredentials) expires while the client is still alive.
  {
    std::weak_ptr<int> weak_sentinel;
    std::unique_ptr<RestClient> client;
    {
      auto sentinel = std::make_shared<int>(99);
      weak_sentinel = sentinel;
      Options const cred_opts =
          Options{}.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
              [s = std::move(sentinel)](
                  std::shared_ptr<oauth2_internal::Credentials> impl) {
                (void)s;
                return impl;
              });
      std::shared_ptr<Credentials> creds = MakeAccessTokenCredentials(
          "static-token",
          std::chrono::system_clock::now() + std::chrono::hours(1), cred_opts);
      client = MakeDefaultRestClient(
          "https://storage.googleapis.com",
          Options{}.set<UnifiedCredentialsOption>(std::move(creds)));
    }
    EXPECT_NE(client, nullptr);
    EXPECT_TRUE(weak_sentinel.expired());
  }

  // For refreshing credentials, CurlRestClient forwards
  // RefreshCredentialsDecoratorOption to MapCredentials() and invokes the
  // wrapped credentials on token refresh.
  {
    class InterceptCredentials : public oauth2_internal::Credentials {
     public:
      InterceptCredentials(std::shared_ptr<oauth2_internal::Credentials> impl,
                           int* refresh_calls)
          : impl_(std::move(impl)), refresh_calls_(refresh_calls) {}

      StatusOr<AccessToken> GetToken(
          std::chrono::system_clock::time_point tp) override {
        ++(*refresh_calls_);
        return impl_->GetToken(tp);
      }

      StatusOr<std::string> universe_domain() const override {
        return impl_->universe_domain();
      }

      StatusOr<std::string> universe_domain(
          Options const& options) const override {
        return impl_->universe_domain(options);
      }

      AllowedLocationsRequestType AllowedLocationsRequest() const override {
        return impl_->AllowedLocationsRequest();
      }

     private:
      std::shared_ptr<oauth2_internal::Credentials> impl_;
      int* refresh_calls_;
    };

    int decorate_calls = 0;
    int refresh_calls = 0;
    nlohmann::json const au_json = {
        {"client_id", "a-client-id.example.com"},
        {"client_secret", "a-123456ABCDEF"},
        {"refresh_token", "1/THETOKEN"},
        {"token_uri", "not-a-valid-url"},
        {"type", "authorized_user"},
    };
    Options const opts =
        Options{}
            .set<UnifiedCredentialsOption>(
                internal::MakeUserAccountCredentials(au_json.dump()))
            .set<oauth2_internal::RefreshCredentialsDecoratorOption>(
                [&](std::shared_ptr<oauth2_internal::Credentials> impl) {
                  ++decorate_calls;
                  return std::shared_ptr<oauth2_internal::Credentials>(
                      std::make_shared<InterceptCredentials>(std::move(impl),
                                                             &refresh_calls));
                });
    std::unique_ptr<RestClient> client =
        MakeDefaultRestClient("https://storage.googleapis.com", opts);
    EXPECT_EQ(decorate_calls, 1);
    EXPECT_EQ(refresh_calls, 0);

    RestContext context;
    StatusOr<std::unique_ptr<RestResponse>> response =
        client->Get(context, RestRequest("/test"));
    EXPECT_THAT(response, StatusIs(StatusCode::kUnknown));
    EXPECT_EQ(refresh_calls, 1);
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

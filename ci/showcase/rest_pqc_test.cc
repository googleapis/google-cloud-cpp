// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/api_client_header.h"
#include "google/cloud/internal/curl_options.h"  // for HttpVersionOption
#include "google/cloud/internal/rest_background_threads_impl.h"
#include "google/cloud/internal/rest_client.h"
#include "google/cloud/rest_options.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "google/showcase/v1beta1/echo_client.h"
#include "google/showcase/v1beta1/internal/echo_option_defaults.h"
#include "google/showcase/v1beta1/internal/echo_rest_connection_impl.h"
#include "google/showcase/v1beta1/internal/echo_rest_metadata_decorator.h"
#include "google/showcase/v1beta1/internal/echo_rest_stub.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <openssl/ssl.h>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace v1beta1 {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::rest_internal::RestClient;
using ::google::cloud::rest_internal::RestContext;
using ::google::cloud::rest_internal::RestRequest;
using ::google::cloud::rest_internal::RestResponse;
using ::testing::Contains;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::Not;

class HeaderInterceptingRestClient : public RestClient {
 public:
  HeaderInterceptingRestClient(
      std::shared_ptr<RestClient> delegate,
      std::function<void(std::multimap<std::string, std::string> const&)>
          header_callback)
      : delegate_(std::move(delegate)),
        header_callback_(std::move(header_callback)) {}

  StatusOr<std::unique_ptr<RestResponse>> Delete(
      RestContext& context, RestRequest const& request) override {
    auto response = delegate_->Delete(context, request);
    if (response) header_callback_((*response)->Headers());
    return response;
  }

  StatusOr<std::unique_ptr<RestResponse>> Get(
      RestContext& context, RestRequest const& request) override {
    auto response = delegate_->Get(context, request);
    if (response) header_callback_((*response)->Headers());
    return response;
  }

  StatusOr<std::unique_ptr<RestResponse>> Patch(
      RestContext& context, RestRequest const& request,
      std::vector<absl::Span<char const>> const& payload) override {
    auto response = delegate_->Patch(context, request, payload);
    if (response) header_callback_((*response)->Headers());
    return response;
  }

  StatusOr<std::unique_ptr<RestResponse>> Post(
      RestContext& context, RestRequest const& request,
      std::vector<absl::Span<char const>> const& payload) override {
    auto response = delegate_->Post(context, request, payload);
    if (response) header_callback_((*response)->Headers());
    return response;
  }

  StatusOr<std::unique_ptr<RestResponse>> Post(
      RestContext& context, RestRequest const& request,
      std::vector<std::pair<std::string, std::string>> const& form_data)
      override {
    auto response = delegate_->Post(context, request, form_data);
    if (response) header_callback_((*response)->Headers());
    return response;
  }

  StatusOr<std::unique_ptr<RestResponse>> Put(
      RestContext& context, RestRequest const& request,
      std::vector<absl::Span<char const>> const& payload) override {
    auto response = delegate_->Put(context, request, payload);
    if (response) header_callback_((*response)->Headers());
    return response;
  }

 private:
  std::shared_ptr<RestClient> delegate_;
  std::function<void(std::multimap<std::string, std::string> const&)>
      header_callback_;
};

std::string ResolveCaPath(char const* env_var,
                          std::string const& default_filename) {
  if (auto const* ca_env = std::getenv(env_var);
      ca_env != nullptr && *ca_env != '\0') {
    return ca_env;
  }
  auto const* test_srcdir = std::getenv("TEST_SRCDIR");
  if (test_srcdir == nullptr || *test_srcdir == '\0') return {};
  return absl::StrCat(test_srcdir, "/_main/ci/showcase/", default_filename);
}

std::string ResolvePort(char const* env_var, std::string const& default_port) {
  if (auto const* port_env = std::getenv(env_var);
      port_env != nullptr && *port_env != '\0') {
    return port_env;
  }
  return default_port;
}

std::string GetHeaderValue(
    std::multimap<std::string, std::string> const& headers,
    std::string const& key) {
  for (auto const& [k, v] : headers) {
    if (absl::EqualsIgnoreCase(k, key)) {
      return v;
    }
  }
  return {};
}

std::vector<std::string> SplitGroups(std::string const& header) {
  return absl::StrSplit(header, ',', absl::SkipEmpty());
}

std::optional<EchoClient> MakeInterceptingRestEchoClient(
    std::string const& endpoint, Options options,
    std::multimap<std::string, std::string>& intercepted_headers) {
  options = v1beta1_internal::EchoDefaultOptions(std::move(options));

  auto header_callback =
      [&intercepted_headers](
          std::multimap<std::string, std::string> const& headers) {
        intercepted_headers = headers;
      };

  auto real_client = rest_internal::MakePooledRestClient(endpoint, options);
  if (real_client == nullptr) return std::nullopt;

  auto intercepting_client = std::make_shared<HeaderInterceptingRestClient>(
      std::move(real_client), std::move(header_callback));

  std::shared_ptr<v1beta1_internal::EchoRestStub> stub =
      std::make_shared<v1beta1_internal::DefaultEchoRestStub>(
          intercepting_client, intercepting_client, options);

  // Append "rest/" to the API client header to satisfy showcase REST checks.
  std::string api_client_header = absl::StrCat(
      "rest/1.0.0 ", google::cloud::internal::GeneratedLibClientHeader());
  stub = std::make_shared<v1beta1_internal::EchoRestMetadata>(
      std::move(stub), std::move(api_client_header));

  auto background = std::make_unique<
      rest_internal::AutomaticallyCreatedRestBackgroundThreads>();
  auto connection = std::make_shared<v1beta1_internal::EchoRestConnectionImpl>(
      std::move(background), std::move(stub), std::move(options));

  return EchoClient(std::move(connection));
}

TEST(EchoRestIntegrationTest, EchoSuccessRestWithPqcVerification) {
  std::string const ca_path = ResolveCaPath("SHOWCASE_CA_CERT", "showcase.pem");
  ASSERT_THAT(ca_path, Not(IsEmpty())) << "SHOWCASE_CA_CERT/TEST_SRCDIR unset";

  std::ifstream ca_file(ca_path);
  ASSERT_TRUE(ca_file.good()) << "Failed to open CA file at " << ca_path;

  std::string const endpoint =
      absl::StrCat("https://localhost:", ResolvePort("SHOWCASE_PORT", "7469"));

  auto credentials = MakeAccessTokenCredentials(
      "dummy-token", std::chrono::system_clock::now() + std::chrono::hours(1));

  // Force HTTP/1.1 to make sure showcase multiplexer routes to REST.
  // Use https:// prefix for TLS.
  auto options =
      Options{}
          .set<EndpointOption>(endpoint)
          .set<CARootsFilePathOption>(ca_path)
          .set<UnifiedCredentialsOption>(credentials)
          .set<google::cloud::rest_internal::HttpVersionOption>("1.1");

  std::multimap<std::string, std::string> intercepted_headers;
  std::optional<EchoClient> client = MakeInterceptingRestEchoClient(
      endpoint, std::move(options), intercepted_headers);
  ASSERT_TRUE(client.has_value()) << "Failed to create real REST client";

  ::google::showcase::v1beta1::EchoRequest request;
  request.set_content("Hello from C++ GAPIC REST!");

  StatusOr<google::showcase::v1beta1::EchoResponse> response =
      client->Echo(request);
  ASSERT_STATUS_OK(response);
  EXPECT_THAT(response->content(), Eq("Hello from C++ GAPIC REST!"));

  std::string const tls_group =
      GetHeaderValue(intercepted_headers, "x-showcase-tls-group");
  std::string const supported_groups = GetHeaderValue(
      intercepted_headers, "x-showcase-tls-client-supported-groups");

  EXPECT_THAT(tls_group, Not(IsEmpty()))
      << "x-showcase-tls-group header not found";
  EXPECT_THAT(supported_groups, Not(IsEmpty()))
      << "x-showcase-tls-client-supported-groups header not found";

  // Assert hybrid PQC was used by default.
  EXPECT_THAT(tls_group, Eq("X25519MLKEM768"));
  EXPECT_THAT(SplitGroups(supported_groups), Contains("X25519MLKEM768"));
}

// Note: A negative REST test (default client failing against a server pinned to
// ML-KEM-1024 / 0x0202) is intentionally omitted for now. Today,
// `google/cloud/internal/ssl_ec_curves.cc` (via
// `google/cloud/internal/openssl/ssl_ec_curves.cc`) queries all implemented TLS
// groups (including MLKEM1024) and passes them to `CURLOPT_SSL_EC_CURVES`, so
// an unconfigured REST client currently succeeds against `--tls-groups 0x0202`.
// Once `ssl_ec_curves.cc` stops advertising MLKEM1024 by default, add a REST
// negative test (and an `OPENSSL_CONF` test on OpenSSL >= 3.5 builds).
TEST(EchoRestIntegrationTest, EchoSuccessRestWithMlKem1024OptIn) {
  std::string const ca_path =
      ResolveCaPath("SHOWCASE_MLKEM1024_CA_CERT", "showcase_mlkem1024.pem");
  ASSERT_THAT(ca_path, Not(IsEmpty()))
      << "SHOWCASE_MLKEM1024_CA_CERT/TEST_SRCDIR unset";

  std::ifstream ca_file(ca_path);
  ASSERT_TRUE(ca_file.good()) << "Failed to open CA file at " << ca_path;

  std::string const endpoint = absl::StrCat(
      "https://localhost:", ResolvePort("SHOWCASE_MLKEM1024_PORT", "7471"));

  auto credentials = MakeAccessTokenCredentials(
      "dummy-token", std::chrono::system_clock::now() + std::chrono::hours(1));

  // libcurl runs `CURLOPT_SSL_CTX_FUNCTION` after `CURLOPT_SSL_EC_CURVES`,
  // allowing `SSL_CTX_set1_groups_list` to override the SDK's default group
  // list. Because `SslCtxCallbackOption` causes `CurlHandleFactory` to skip
  // `CARootsFilePathOption`, load the Showcase CA cert inside the callback.
  auto ssl_ctx_callback = [ca_path](void* /*curl*/, void* ssl_ctx,
                                    void* /*userptr*/) -> int {
    constexpr int kCurleOk = 0;
    constexpr int kCurleAbortedByCallback = 42;
    auto* ctx = static_cast<SSL_CTX*>(ssl_ctx);
    if (ctx == nullptr) return kCurleAbortedByCallback;
    if (SSL_CTX_load_verify_locations(ctx, ca_path.c_str(), nullptr) != 1) {
      return kCurleAbortedByCallback;
    }
    if (SSL_CTX_set1_groups_list(ctx, "MLKEM1024") != 1) {
      return kCurleAbortedByCallback;
    }
    return kCurleOk;
  };

  auto options =
      Options{}
          .set<EndpointOption>(endpoint)
          .set<UnifiedCredentialsOption>(credentials)
          .set<google::cloud::experimental::SslCtxCallbackOption>(
              std::move(ssl_ctx_callback))
          .set<google::cloud::rest_internal::HttpVersionOption>("1.1");

  std::multimap<std::string, std::string> intercepted_headers;
  std::optional<EchoClient> client = MakeInterceptingRestEchoClient(
      endpoint, std::move(options), intercepted_headers);
  ASSERT_TRUE(client.has_value()) << "Failed to create real REST client";

  ::google::showcase::v1beta1::EchoRequest request;
  request.set_content("Hello ML-KEM-1024 from C++ GAPIC REST!");

  StatusOr<google::showcase::v1beta1::EchoResponse> response =
      client->Echo(request);
  ASSERT_STATUS_OK(response);
  EXPECT_THAT(response->content(),
              Eq("Hello ML-KEM-1024 from C++ GAPIC REST!"));

  std::string const tls_group =
      GetHeaderValue(intercepted_headers, "x-showcase-tls-group");
  std::string const supported_groups = GetHeaderValue(
      intercepted_headers, "x-showcase-tls-client-supported-groups");

  EXPECT_THAT(tls_group, Eq("MLKEM1024"));
  EXPECT_THAT(supported_groups, Eq("MLKEM1024"));
}

}  // namespace
}  // namespace v1beta1
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

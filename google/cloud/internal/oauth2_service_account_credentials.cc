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
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_jwt_assertion.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_google_credentials.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/internal/parse_service_account_p12_file.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/internal/sign_using_sha256.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

using ::google::cloud::internal::MakeJWTAssertionNoThrow;

StatusOr<ServiceAccountCredentialsInfo> ParseServiceAccountCredentials(
    std::string const& content, std::string const& source,
    std::string const& default_token_uri) {
  auto credentials = nlohmann::json::parse(content, nullptr, false);
  if (credentials.is_discarded()) {
    return internal::InvalidArgumentError(
        absl::StrCat("Invalid ServiceAccountCredentials, parsing failed on ",
                     "data loaded from ", source));
  }

  using Validator =
      std::function<Status(std::string_view name, nlohmann::json::iterator)>;
  using Store = std::function<void(ServiceAccountCredentialsInfo&,
                                   nlohmann::json::iterator const&)>;

  auto optional_field = [](std::string_view, nlohmann::json::iterator const&) {
    return Status{};
  };
  auto non_empty_field = [&](std::string_view name,
                             nlohmann::json::iterator const& l) {
    if (l == credentials.end()) return Status{};
    if (!l->get<std::string>().empty()) return Status{};
    return internal::InvalidArgumentError(
        absl::StrCat("Invalid ServiceAccountCredentials, the ", name,
                     " field is empty on data loaded from ", source));
  };
  auto required_field = [&](std::string_view name,
                            nlohmann::json::iterator const& l) {
    if (l == credentials.end()) {
      return internal::InvalidArgumentError(
          absl::StrCat("Invalid ServiceAccountCredentials, the ", name,
                       " field is missing on data loaded from ", source));
    }
    return non_empty_field(name, l);
  };

  struct Field {
    std::string name;
    Validator validator;
    Store store;
  };
  std::vector<Field> fields{
      {"client_email", required_field,
       [](ServiceAccountCredentialsInfo& info,
          nlohmann::json::iterator const& l) {
         info.client_email = l->get<std::string>();
       }},
      {"private_key", required_field,
       [](ServiceAccountCredentialsInfo& info,
          nlohmann::json::iterator const& l) {
         info.private_key = l->get<std::string>();
       }},
      {"private_key_id", optional_field,
       [&](ServiceAccountCredentialsInfo& info,
           nlohmann::json::iterator const& l) {
         if (l == credentials.end()) return;
         info.private_key_id = l->get<std::string>();
       }},
      {"universe_domain", non_empty_field,
       [&](ServiceAccountCredentialsInfo& info,
           nlohmann::json::iterator const& l) {
         info.universe_domain = l == credentials.end()
                                    ? GoogleDefaultUniverseDomain()
                                    : l->get<std::string>();
       }},
      // Some credential formats (e.g. gcloud's ADC file) don't contain a
      // "token_uri" attribute in the JSON object. In this case, we use the
      // default value for the Google Default Universe. Non-default universes
      // only use self-signed JWTs and must not default to the GDU OAuth2
      // endpoint.
      {"token_uri", non_empty_field,
       [&](ServiceAccountCredentialsInfo& info,
           nlohmann::json::iterator const& l) {
         if (l != credentials.end()) {
           info.token_uri = l->get<std::string>();
         } else if (info.universe_domain.has_value() &&
                    IsGoogleDefaultUniverseDomain(*info.universe_domain)) {
           info.token_uri = default_token_uri;
         }
       }},
      {"project_id", non_empty_field,
       [&](ServiceAccountCredentialsInfo& info,
           nlohmann::json::iterator const& l) {
         if (l == credentials.end()) return;
         info.project_id = l->get<std::string>();
       }},
  };

  auto info = ServiceAccountCredentialsInfo{};
  info.enable_self_signed_jwt = true;
  for (auto& f : fields) {
    auto l = credentials.find(f.name);
    if (l != credentials.end() && !l->is_string()) {
      return internal::InvalidArgumentError(absl::StrCat(
          "Invalid ServiceAccountCredentials, the ", f.name,
          " field is present and is not a string, on data loaded from ",
          source));
    }
    auto status = f.validator(f.name, l);
    if (!status.ok()) return status;
    f.store(info, l);
  }
  return info;
}

void ApplyServiceAccountCredentialsInfoOverrides(
    Options const& options, ServiceAccountCredentialsInfo& info) {
  if (options.has<ScopesOption>()) {
    auto const& s = options.get<ScopesOption>();
    std::set<std::string> scopes{s.begin(), s.end()};
    info.scopes = std::move(scopes);
  }

  if (options.has<SubjectOption>()) {
    info.subject = options.get<SubjectOption>();
  }
}

std::pair<std::string, std::string> AssertionComponentsFromInfo(
    ServiceAccountCredentialsInfo const& info,
    std::chrono::system_clock::time_point now) {
  nlohmann::json assertion_header = {{"alg", "RS256"}, {"typ", "JWT"}};
  if (!info.private_key_id.empty()) {
    assertion_header["kid"] = info.private_key_id;
  }

  // Scopes must be specified in a space separated string:
  //    https://google.aip.dev/auth/4112
  auto scopes = [&info]() -> std::string {
    if (!info.scopes) return GoogleOAuthScopeCloudPlatform();
    return absl::StrJoin(*(info.scopes), " ");
  }();

  auto expiration = now + GoogleOAuthAccessTokenLifetime();
  // As much as possible, do the time arithmetic using the std::chrono types.
  // Convert to an integer only when we are dealing with timestamps since the
  // epoch. Note that we cannot use `time_t` directly because that might be a
  // floating point.
  auto const now_from_epoch =
      static_cast<std::intmax_t>(std::chrono::system_clock::to_time_t(now));
  auto const expiration_from_epoch = static_cast<std::intmax_t>(
      std::chrono::system_clock::to_time_t(expiration));
  nlohmann::json assertion_payload = {
      {"iss", info.client_email},
      {"scope", scopes},
      {"aud", info.token_uri},
      {"iat", now_from_epoch},
      // Resulting access token should expire after one hour.
      {"exp", expiration_from_epoch}};
  if (info.subject) {
    assertion_payload["sub"] = *(info.subject);
  }

  // Note: we don't move here as it would prevent copy elision.
  return std::make_pair(assertion_header.dump(), assertion_payload.dump());
}

std::string MakeJWTAssertion(std::string const& header,
                             std::string const& payload,
                             std::string const& pem_contents) {
  return internal::MakeJWTAssertionNoThrow(header, payload, pem_contents)
      .value();
}

std::vector<std::pair<std::string, std::string>>
CreateServiceAccountRefreshPayload(ServiceAccountCredentialsInfo const& info,
                                   std::chrono::system_clock::time_point now) {
  std::string header;
  std::string payload;
  std::tie(header, payload) = AssertionComponentsFromInfo(info, now);
  return {{"grant_type", "urn:ietf:params:oauth:grant-type:jwt-bearer"},
          {"assertion", MakeJWTAssertion(header, payload, info.private_key)}};
}

StatusOr<AccessToken> ParseServiceAccountRefreshResponse(
    rest_internal::RestResponse& response,
    std::chrono::system_clock::time_point now) {
  auto status_code = response.StatusCode();
  auto payload = rest_internal::ReadAll(std::move(response).ExtractPayload());
  if (!payload.ok()) return std::move(payload).status();
  auto access_token = nlohmann::json::parse(*payload, nullptr, false);
  if (access_token.is_discarded() || access_token.count("access_token") == 0 ||
      access_token.count("expires_in") == 0 ||
      access_token.count("token_type") == 0) {
    auto error_payload =
        *payload +
        "Could not find all required fields in response (access_token,"
        " expires_in, token_type) while trying to obtain an access token for"
        " service account credentials.";
    return AsStatus(status_code, error_payload);
  }

  auto expires_in = std::chrono::seconds(access_token.value("expires_in", 0));
  return AccessToken{access_token.value("access_token", ""), now + expires_in};
}

StatusOr<std::string> MakeSelfSignedJWT(
    ServiceAccountCredentialsInfo const& info,
    std::chrono::system_clock::time_point tp) {
  auto scope = [&info]() -> std::string {
    if (!info.scopes.has_value()) return GoogleOAuthScopeCloudPlatform();
    if (info.scopes->empty()) return GoogleOAuthScopeCloudPlatform();
    return absl::StrJoin(*info.scopes, " ");
  };

  auto const header = nlohmann::json{
      {"alg", "RS256"}, {"typ", "JWT"}, {"kid", info.private_key_id}};
  // As much as possible, do the time arithmetic using the std::chrono types.
  // Convert to an integer only when we are dealing with timestamps since the
  // epoch. Note that we cannot use `time_t` directly because that might be a
  // floating point.
  auto const expiration = tp + GoogleOAuthAccessTokenLifetime();
  auto const iat =
      static_cast<std::intmax_t>(std::chrono::system_clock::to_time_t(tp));
  auto const exp = static_cast<std::intmax_t>(
      std::chrono::system_clock::to_time_t(expiration));
  auto payload = nlohmann::json{
      {"iss", info.client_email},
      {"sub", info.client_email},
      {"iat", iat},
      {"exp", exp},
      {"scope", scope()},
  };

  return MakeJWTAssertionNoThrow(header.dump(), payload.dump(),
                                 info.private_key);
}

StatusOr<std::shared_ptr<Credentials>>
CreateServiceAccountCredentialsFromJsonContents(
    std::string const& contents, Options const& options,
    HttpClientFactory client_factory) {
  auto info = ParseServiceAccountCredentials(contents, "memory");
  if (!info) return info.status();
  ApplyServiceAccountCredentialsInfoOverrides(options, *info);
  // Verify this is usable before returning it.
  auto const tp = std::chrono::system_clock::time_point{};
  auto const components = AssertionComponentsFromInfo(*info, tp);
  auto jwt = MakeJWTAssertionNoThrow(components.first, components.second,
                                     info->private_key);
  if (!jwt) return jwt.status();
  return StatusOr<std::shared_ptr<Credentials>>(
      std::make_shared<ServiceAccountCredentials>(*info, options,
                                                  std::move(client_factory)));
}

StatusOr<std::shared_ptr<Credentials>>
CreateServiceAccountCredentialsFromJsonFilePath(
    std::string const& path, Options const& options,
    HttpClientFactory client_factory) {
  std::ifstream is(path);
  if (!is.is_open()) {
    // We use kUnknown here because we don't know if the file does not exist, or
    // if we were unable to open it for some other reason.
    return internal::UnknownError("Cannot open credentials file " + path,
                                  GCP_ERROR_INFO());
  }
  std::string contents(std::istreambuf_iterator<char>{is}, {});
  return CreateServiceAccountCredentialsFromJsonContents(
      std::move(contents), options, std::move(client_factory));
}

StatusOr<std::shared_ptr<Credentials>>
CreateServiceAccountCredentialsFromP12FilePath(
    std::string const& path, Options const& options,
    HttpClientFactory client_factory) {
  StatusOr<ServiceAccountCredentialsInfo> info =
      ParseServiceAccountP12File(path, options);
  if (!info) return std::move(info).status();
  ApplyServiceAccountCredentialsInfoOverrides(options, *info);
  return StatusOr<std::shared_ptr<Credentials>>(
      std::make_shared<ServiceAccountCredentials>(*info, options,
                                                  std::move(client_factory)));
}

StatusOr<std::shared_ptr<Credentials>>
CreateServiceAccountCredentialsFromFilePath(std::string const& path,
                                            Options const& options,
                                            HttpClientFactory client_factory) {
  auto credentials = CreateServiceAccountCredentialsFromJsonFilePath(
      path, options, client_factory);
  if (credentials) return *credentials;
  return CreateServiceAccountCredentialsFromP12FilePath(
      path, options, std::move(client_factory));
}

ServiceAccountCredentials::ServiceAccountCredentials(
    ServiceAccountCredentialsInfo info, Options options,
    HttpClientFactory client_factory)
    : info_(std::move(info)),
      options_(internal::MergeOptions(
          std::move(options),
          Options{}.set<ServiceAccountCredentialsTokenUriOption>(
              info_.token_uri))),
      client_factory_(std::move(client_factory)) {
  std::optional<std::string> env_ud =
      internal::GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (env_ud && !env_ud->empty()) {
    options_.set<internal::UniverseDomainOption>(*std::move(env_ud));
  }
}

StatusOr<AccessToken> ServiceAccountCredentials::GetToken(
    std::chrono::system_clock::time_point tp) {
  if (info_.universe_domain.has_value() && info_.universe_domain->empty()) {
    return internal::InvalidArgumentError(
        "universe_domain field in ServiceAccountCredentials cannot be empty",
        GCP_ERROR_INFO());
  }
  if (UseOAuth()) return GetTokenOAuth(tp);
  return GetTokenSelfSigned(tp);
}

StatusOr<std::vector<std::uint8_t>> ServiceAccountCredentials::SignBlob(
    std::optional<std::string> const& signing_account,
    std::string const& blob) const {
  if (signing_account.has_value() &&
      signing_account.value() != info_.client_email) {
    return internal::InvalidArgumentError(
        "The current_credentials cannot sign blobs for " +
            signing_account.value(),
        GCP_ERROR_INFO());
  }
  return internal::SignUsingSha256(blob, info_.private_key);
}

StatusOr<std::string> ServiceAccountCredentials::universe_domain() const {
  return universe_domain(Options{});
}

StatusOr<std::string> ServiceAccountCredentials::universe_domain(
    Options const& options) const {
  if (!info_.universe_domain.has_value()) {
    return internal::NotFoundError(
        "universe_domain is not present in the credentials");
  }
  if (info_.universe_domain->empty()) {
    return internal::InvalidArgumentError(
        "universe_domain field in ServiceAccountCredentials cannot be empty",
        GCP_ERROR_INFO());
  }
  StatusOr<std::optional<std::string>> configured_ud =
      internal::ResolveExplicitConfiguredUniverseDomain(options_, options);
  if (!configured_ud) return std::move(configured_ud).status();
  if (configured_ud->has_value()) {
    Status match = internal::CheckUniverseDomainMatch(
        *info_.universe_domain, "ServiceAccountCredentials universe_domain",
        **configured_ud, "configured universe_domain");
    if (!match.ok()) return match;
  }
  return *info_.universe_domain;
}

StatusOr<std::string> ServiceAccountCredentials::project_id() const {
  if (!info_.project_id.has_value()) {
    return internal::NotFoundError(
        "project_id is not present in the credentials");
  }
  return *info_.project_id;
}

StatusOr<std::string> ServiceAccountCredentials::project_id(
    Options const&) const {
  // project_id() is stored locally, so any retry options are unnecessary.
  return project_id();
}

Credentials::AllowedLocationsRequestType
ServiceAccountCredentials::AllowedLocationsRequest() const {
  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  return ServiceAccountAllowedLocationsRequest{info_.client_email};
#else
  return std::monostate{};
#endif
}

bool ServiceAccountUseOAuth(ServiceAccountCredentialsInfo const& info) {
  // Custom universe domains are only supported with JWT, not OAuth tokens.
  if (info.universe_domain.has_value() &&
      !IsGoogleDefaultUniverseDomain(*info.universe_domain)) {
    return false;
  }
  if (info.private_key_id == P12PrivateKeyIdMarker() ||
      !info.enable_self_signed_jwt) {
    return true;
  }
  auto disable_jwt = google::cloud::internal::GetEnv(
      "GOOGLE_CLOUD_CPP_EXPERIMENTAL_DISABLE_SELF_SIGNED_JWT");
  return disable_jwt.has_value();
}

bool ServiceAccountCredentials::UseOAuth() {
  // Custom universe domains are only supported with JWT, not OAuth tokens.
  if (info_.universe_domain.has_value() &&
      !IsGoogleDefaultUniverseDomain(*info_.universe_domain)) {
    return false;
  }
  if (options_.has<DisableSelfSignedJWTOption>()) return true;
  return ServiceAccountUseOAuth(info_);
}

StatusOr<AccessToken> ServiceAccountCredentials::GetTokenOAuth(
    std::chrono::system_clock::time_point tp) const {
  // GetToken() rejects an empty info_.universe_domain and UseOAuth() only
  // routes here when info_.universe_domain is unset or GDU. Still validate
  // the configured environment/option universe domain so OAuth2 token
  // exchange fails closed in non-default universes.
  StatusOr<std::string> configured_ud =
      ResolveConfiguredUniverseDomain(options_);
  if (!configured_ud) return std::move(configured_ud).status();
  if (!IsGoogleDefaultUniverseDomain(*configured_ud)) {
    return internal::InvalidArgumentError(
        absl::StrCat("OAuth2 token exchange is not supported for non-default "
                     "universe domain (",
                     *configured_ud, ")"),
        GCP_ERROR_INFO());
  }
  std::string const& token_uri =
      options_.get<ServiceAccountCredentialsTokenUriOption>();
  if (token_uri.empty()) {
    return internal::InvalidArgumentError(
        "token_uri cannot be empty for OAuth2 token exchange",
        GCP_ERROR_INFO());
  }
  auto client = client_factory_(options_);
  rest_internal::RestRequest request;
  request.SetPath(token_uri);
  auto payload = CreateServiceAccountRefreshPayload(info_, tp);
  rest_internal::RestContext context;
  auto response = client->Post(context, request, payload);
  if (!response) return std::move(response).status();
  if (IsHttpError(**response)) return AsStatus(std::move(**response));
  return ParseServiceAccountRefreshResponse(**response, tp);
}

StatusOr<AccessToken> ServiceAccountCredentials::GetTokenSelfSigned(
    std::chrono::system_clock::time_point tp) const {
  if (info_.universe_domain.has_value()) {
    StatusOr<std::string> ud = universe_domain();
    if (!ud) return std::move(ud).status();
  }
  auto token = MakeSelfSignedJWT(info_, tp);
  if (!token) return std::move(token).status();
  return AccessToken{*token, tp + GoogleOAuthAccessTokenLifetime()};
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

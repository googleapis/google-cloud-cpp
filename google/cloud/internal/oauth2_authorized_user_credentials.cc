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
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

bool IsValidHostname(std::string_view host) {
  if (host.empty()) return false;
  for (std::string_view const label : absl::StrSplit(host, '.')) {
    if (label.empty()) return false;
    if (label.front() == '-' || label.back() == '-') return false;
    for (char const c : label) {
      if (!absl::ascii_isalnum(static_cast<unsigned char>(c)) && c != '-') {
        return false;
      }
    }
  }
  return true;
}

bool IsValidPort(std::string_view port) {
  if (port.empty()) return false;
  return std::all_of(port.begin(), port.end(), [](char c) {
    return absl::ascii_isdigit(static_cast<unsigned char>(c));
  });
}

bool IsValidIpv6Literal(std::string_view literal) {
  if (literal.empty()) return false;
  return std::all_of(literal.begin(), literal.end(), [](char c) {
    auto const uc = static_cast<unsigned char>(c);
    return absl::ascii_isxdigit(uc) || c == ':' || c == '.';
  });
}

std::optional<std::string_view> ExtractValidatedTokenUriHost(
    std::string_view uri) {
  for (char const c : uri) {
    auto const uc = static_cast<unsigned char>(c);
    if (uc <= 0x20 || uc == 0x7f) return std::nullopt;
  }

  constexpr std::string_view kHttpsPrefix = "https://";
  constexpr std::string_view kHttpPrefix = "http://";
  if (absl::StartsWithIgnoreCase(uri, kHttpsPrefix)) {
    uri.remove_prefix(kHttpsPrefix.size());
  } else if (absl::StartsWithIgnoreCase(uri, kHttpPrefix)) {
    uri.remove_prefix(kHttpPrefix.size());
  } else {
    return std::nullopt;
  }

  std::size_t const authority_end = uri.find_first_of("/?#\\");
  std::string_view const authority = uri.substr(0, authority_end);
  if (authority.empty()) return std::nullopt;
  if (authority.find_first_of("@%") != std::string_view::npos) {
    return std::nullopt;
  }

  if (authority.front() == '[') {
    std::size_t const close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos) return std::nullopt;
    std::string_view const literal = authority.substr(1, close_bracket - 1);
    if (!IsValidIpv6Literal(literal)) return std::nullopt;
    std::string_view const rest = authority.substr(close_bracket + 1);
    if (!rest.empty()) {
      if (rest.front() != ':' || !IsValidPort(rest.substr(1))) {
        return std::nullopt;
      }
    }
    return authority.substr(0, close_bracket + 1);
  }

  std::string_view host = authority;
  if (std::size_t const port_pos = authority.find(':');
      port_pos != std::string_view::npos) {
    if (!IsValidPort(authority.substr(port_pos + 1))) return std::nullopt;
    host = authority.substr(0, port_pos);
  }
  if (!host.empty() && host.back() == '.') host.remove_suffix(1);
  if (!IsValidHostname(host)) return std::nullopt;
  return host;
}

bool IsGoogleDefaultUniverseHost(std::string_view host) {
  return internal::IsGoogleDefaultUniverseDomain(host) ||
         absl::EndsWithIgnoreCase(
             host,
             absl::StrCat(".", internal::GoogleDefaultUniverseDomain())) ||
         absl::EqualsIgnoreCase(host, "accounts.google.com") ||
         absl::EndsWithIgnoreCase(host, ".accounts.google.com");
}

Status ValidateAuthorizedUserTokenUri(std::string_view token_uri,
                                      std::string_view universe_domain,
                                      std::string_view source) {
  std::string const source_suffix =
      source.empty() ? std::string{}
                     : absl::StrCat(" on data loaded from ", source);
  if (token_uri.empty()) {
    return internal::InvalidArgumentError(
        absl::StrCat("Invalid AuthorizedUserCredentials, the token_uri field "
                     "is empty",
                     source_suffix),
        GCP_ERROR_INFO());
  }
  if (internal::IsGoogleDefaultUniverseDomain(universe_domain)) {
    return Status{};
  }
  std::optional<std::string_view> const host =
      ExtractValidatedTokenUriHost(token_uri);
  if (!host.has_value()) {
    return internal::InvalidArgumentError(
        absl::StrCat("Invalid AuthorizedUserCredentials, malformed token_uri "
                     "for non-default universe_domain (",
                     universe_domain, ")", source_suffix),
        GCP_ERROR_INFO());
  }
  if (IsGoogleDefaultUniverseHost(*host)) {
    return internal::InvalidArgumentError(
        absl::StrCat("Invalid AuthorizedUserCredentials, non-default "
                     "universe_domain (",
                     universe_domain,
                     ") cannot use a Google Default Universe token_uri",
                     source_suffix),
        GCP_ERROR_INFO());
  }
  return Status{};
}

}  // namespace

StatusOr<AuthorizedUserCredentialsInfo> ParseAuthorizedUserCredentials(
    std::string const& content, std::string const& source,
    std::string const& default_token_uri) {
  nlohmann::json credentials = nlohmann::json::parse(content, nullptr, false);
  if (credentials.is_discarded() || !credentials.is_object()) {
    return internal::InvalidArgumentError(
        "Invalid AuthorizedUserCredentials, parsing failed on data from " +
            source,
        GCP_ERROR_INFO());
  }

  std::string const client_id_key = "client_id";
  std::string const client_secret_key = "client_secret";
  std::string const refresh_token_key = "refresh_token";
  for (auto const& key :
       {client_id_key, client_secret_key, refresh_token_key}) {
    if (credentials.count(key) == 0) {
      return internal::InvalidArgumentError(
          "Invalid AuthorizedUserCredentials, the " + std::string(key) +
              " field is missing on data loaded from " + source,
          GCP_ERROR_INFO());
    }
    if (credentials.value(key, "").empty()) {
      return internal::InvalidArgumentError(
          "Invalid AuthorizedUserCredentials, the " + std::string(key) +
              " field is empty on data loaded from " + source,
          GCP_ERROR_INFO());
    }
  }

  StatusOr<std::string> universe_domain =
      GetUniverseDomainFromCredentialsJson(credentials);
  if (!universe_domain.ok()) return std::move(universe_domain).status();

  std::string token_uri;
  auto const token_uri_it = credentials.find("token_uri");
  if (token_uri_it != credentials.end()) {
    if (!token_uri_it->is_string()) {
      return internal::InvalidArgumentError(
          "Invalid AuthorizedUserCredentials, the token_uri field is not a "
          "string on data loaded from " +
              source,
          GCP_ERROR_INFO());
    }
    token_uri = token_uri_it->get<std::string>();
    Status token_uri_status =
        ValidateAuthorizedUserTokenUri(token_uri, *universe_domain, source);
    if (!token_uri_status.ok()) return token_uri_status;
  } else {
    if (!internal::IsGoogleDefaultUniverseDomain(*universe_domain)) {
      return internal::InvalidArgumentError(
          absl::StrCat("Invalid AuthorizedUserCredentials, the token_uri field "
                       "is missing for non-default universe_domain (",
                       *universe_domain, ") on data loaded from ", source),
          GCP_ERROR_INFO());
    }
    // Some credential formats (e.g. gcloud's ADC file) don't contain a
    // "token_uri" attribute in the JSON object. In this case, we use the
    // default value for the Google Default Universe.
    token_uri = default_token_uri;
  }

  return AuthorizedUserCredentialsInfo{credentials.value(client_id_key, ""),
                                       credentials.value(client_secret_key, ""),
                                       credentials.value(refresh_token_key, ""),
                                       std::move(token_uri),
                                       *std::move(universe_domain)};
}

StatusOr<AccessToken> ParseAuthorizedUserRefreshResponse(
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
        " expires_in, token_type) while trying to obtain an access"
        " token for service account credentials.";
    return AsStatus(status_code, error_payload);
  }
  auto expires_in = std::chrono::seconds(access_token.value("expires_in", 0));
  return AccessToken{access_token.value("access_token", ""), now + expires_in};
}

AuthorizedUserCredentials::AuthorizedUserCredentials(
    AuthorizedUserCredentialsInfo info, Options options,
    HttpClientFactory client_factory)
    : info_(std::move(info)),
      options_(std::move(options)),
      client_factory_(std::move(client_factory)) {
  std::optional<std::string> env_ud =
      internal::GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (env_ud && !env_ud->empty()) {
    options_.set<internal::UniverseDomainOption>(*std::move(env_ud));
  }
}

StatusOr<AccessToken> AuthorizedUserCredentials::GetToken(
    std::chrono::system_clock::time_point tp) {
  if (info_.universe_domain.empty()) {
    return internal::InvalidArgumentError(
        "universe_domain field in AuthorizedUserCredentials cannot be empty",
        GCP_ERROR_INFO());
  }
  StatusOr<std::optional<std::string>> configured_ud =
      internal::ResolveExplicitConfiguredUniverseDomain(options_, Options{});
  if (!configured_ud) return std::move(configured_ud).status();
  if (configured_ud->has_value()) {
    Status match = internal::CheckUniverseDomainMatch(
        info_.universe_domain, "AuthorizedUserCredentials universe_domain",
        **configured_ud, "configured universe_domain");
    if (!match.ok()) return match;
  }
  Status token_uri_status = ValidateAuthorizedUserTokenUri(
      info_.token_uri, info_.universe_domain, "");
  if (!token_uri_status.ok()) return token_uri_status;
  rest_internal::RestRequest request;
  request.SetPath(info_.token_uri);
  request.AddHeader("content-type", "application/x-www-form-urlencoded");
  std::vector<std::pair<std::string, std::string>> form_data;
  form_data.emplace_back("grant_type", "refresh_token");
  form_data.emplace_back("client_id", info_.client_id);
  form_data.emplace_back("client_secret", info_.client_secret);
  form_data.emplace_back("refresh_token", info_.refresh_token);
  auto client = client_factory_(options_);
  rest_internal::RestContext unused;
  auto response = client->Post(unused, request, form_data);
  if (!response.ok()) return std::move(response).status();
  if (IsHttpError(**response)) return AsStatus(std::move(**response));
  return ParseAuthorizedUserRefreshResponse(**response, tp);
}

StatusOr<std::string> AuthorizedUserCredentials::universe_domain() const {
  return universe_domain(Options{});
}

StatusOr<std::string> AuthorizedUserCredentials::universe_domain(
    Options const& options) const {
  if (info_.universe_domain.empty()) {
    return internal::InvalidArgumentError(
        "universe_domain field in AuthorizedUserCredentials cannot be empty",
        GCP_ERROR_INFO());
  }
  StatusOr<std::optional<std::string>> configured_ud =
      internal::ResolveExplicitConfiguredUniverseDomain(options_, options);
  if (!configured_ud) return std::move(configured_ud).status();
  if (configured_ud->has_value()) {
    Status match = internal::CheckUniverseDomainMatch(
        info_.universe_domain, "AuthorizedUserCredentials universe_domain",
        **configured_ud, "configured universe_domain");
    if (!match.ok()) return match;
  }
  return info_.universe_domain;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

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
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_credential_constants.h"
#include "google/cloud/internal/oauth2_error_credentials.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/internal/unified_rest_credentials.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include <nlohmann/json.hpp>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

GenerateAccessTokenRequest MakeRequest(
    google::cloud::internal::ImpersonateServiceAccountConfig const& config) {
  return GenerateAccessTokenRequest{
      /*.service_account=*/config.target_service_account(),
      /*.lifetime=*/config.lifetime(),
      /*.scopes=*/config.scopes(),
      /*.delegates=*/config.delegates(),
  };
}

std::shared_ptr<MinimalIamCredentialsRest> MakeStub(
    google::cloud::internal::ImpersonateServiceAccountConfig const& config,
    HttpClientFactory client_factory) {
  if (!config.base_credentials()) {
    return MakeMinimalIamCredentialsRestStub(
        std::make_shared<ErrorCredentials>(internal::InvalidArgumentError(
            "ImpersonateServiceAccountCredentials base_credentials cannot be "
            "null",
            GCP_ERROR_INFO())),
        config.options(), std::move(client_factory));
  }
  std::shared_ptr<Credentials> base = rest_internal::MapCredentials(
      *config.base_credentials(), client_factory, config.options());
  return MakeMinimalIamCredentialsRestStub(std::move(base), config.options(),
                                           std::move(client_factory));
}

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

struct ParsedImpersonationUrl {
  std::string universe_domain;
  std::string service_account;
};

StatusOr<ParsedImpersonationUrl> ParseImpersonationUrl(
    std::string_view url, std::string const& source) {
  auto malformed_url = [&](std::string_view detail) {
    return internal::InvalidArgumentError(
        absl::StrCat("Malformed `service_account_impersonation_url` field "
                     "contents on data from ",
                     source, detail.empty() ? "" : ": ", detail),
        GCP_ERROR_INFO());
  };

  constexpr std::string_view kHttpsPrefix = "https://";
  if (url.size() < kHttpsPrefix.size() ||
      !absl::EqualsIgnoreCase(url.substr(0, kHttpsPrefix.size()),
                              kHttpsPrefix)) {
    return malformed_url("must use the https scheme");
  }
  std::string_view const without_scheme = url.substr(kHttpsPrefix.size());
  std::size_t const path_start = without_scheme.find('/');
  if (path_start == std::string_view::npos) {
    return malformed_url("missing path");
  }

  std::string_view authority = without_scheme.substr(0, path_start);
  std::string_view const path = without_scheme.substr(path_start);
  if (authority.empty() ||
      authority.find_first_of("@?#\\") != std::string_view::npos) {
    return malformed_url("invalid host");
  }
  if (std::size_t const port_pos = authority.find(':');
      port_pos != std::string_view::npos) {
    if (authority.substr(port_pos) != ":443") {
      return malformed_url("unsupported port");
    }
    authority = authority.substr(0, port_pos);
  }

  std::string host = absl::AsciiStrToLower(authority);
  if (!host.empty() && host.back() == '.') host.pop_back();
  std::string_view universe_domain = host;
  if (!absl::ConsumePrefix(&universe_domain, "iamcredentials.") ||
      !IsValidHostname(universe_domain)) {
    return malformed_url("host must be `iamcredentials.<universe_domain>`");
  }
  if (absl::StartsWith(universe_domain, "mtls.") ||
      absl::StartsWith(universe_domain, "rep.") ||
      absl::StrContains(universe_domain, ".rep.")) {
    return malformed_url(
        "mTLS and regional hosts are not supported; host must be "
        "`iamcredentials.<universe_domain>`");
  }

  if (path.find_first_of("?#") != std::string_view::npos) {
    return malformed_url("unexpected query or fragment");
  }
  std::size_t const last_slash = path.rfind('/');
  // In the url, after the last slash, it is in the format of
  // `service_account[:action]`.
  std::string_view const service_account_action = path.substr(last_slash + 1);
  std::size_t const colon = service_account_action.rfind(':');
  std::size_t const end =
      colon == std::string_view::npos ? service_account_action.size() : colon;
  std::string_view const service_account =
      service_account_action.substr(0, end);
  if (service_account.empty()) {
    return malformed_url("missing service account");
  }

  return ParsedImpersonationUrl{
      /*.universe_domain=*/std::string(universe_domain),
      /*.service_account=*/std::string(service_account),
  };
}

StatusOr<std::optional<std::string>> ParseOptionalUniverseDomain(
    nlohmann::json const& json) {
  if (!json.contains("universe_domain")) return std::optional<std::string>{};
  StatusOr<std::string> ud = GetUniverseDomainFromCredentialsJson(json);
  if (!ud) return std::move(ud).status();
  return std::optional<std::string>(*std::move(ud));
}

}  // namespace

StatusOr<ImpersonatedServiceAccountCredentialsInfo>
ParseImpersonatedServiceAccountCredentials(std::string const& content,
                                           std::string const& source) {
  nlohmann::json credentials = nlohmann::json::parse(content, nullptr, false);
  if (credentials.is_discarded() || !credentials.is_object()) {
    return internal::InvalidArgumentError(
        "Invalid ImpersonateServiceAccountCredentials, parsing failed on data "
        "from " +
            source,
        GCP_ERROR_INFO());
  }

  ImpersonatedServiceAccountCredentialsInfo info;

  auto it = credentials.find("service_account_impersonation_url");
  if (it == credentials.end()) {
    return internal::InvalidArgumentError(
        "Missing `service_account_impersonation_url` field on data from " +
            source,
        GCP_ERROR_INFO());
  }
  if (!it->is_string()) {
    return internal::InvalidArgumentError(
        "Malformed `service_account_impersonation_url` field is not a string "
        "on data from " +
            source,
        GCP_ERROR_INFO());
  }
  StatusOr<ParsedImpersonationUrl> parsed_url =
      ParseImpersonationUrl(it->get<std::string>(), source);
  if (!parsed_url) return std::move(parsed_url).status();
  info.service_account = std::move(parsed_url->service_account);

  StatusOr<std::optional<std::string>> top_universe_domain =
      ParseOptionalUniverseDomain(credentials);
  if (!top_universe_domain) return std::move(top_universe_domain).status();
  if (top_universe_domain->has_value() &&
      !absl::EqualsIgnoreCase(**top_universe_domain,
                              parsed_url->universe_domain)) {
    return internal::InvalidArgumentError(
        absl::StrCat("Universe domain mismatch between `universe_domain` (",
                     **top_universe_domain,
                     ") and `service_account_impersonation_url` host (",
                     parsed_url->universe_domain, ") on data from ", source),
        GCP_ERROR_INFO());
  }
  info.universe_domain = std::move(parsed_url->universe_domain);

  it = credentials.find("delegates");
  if (it != credentials.end()) {
    if (!it->is_array()) {
      return internal::InvalidArgumentError(
          "Malformed `delegates` field is not an array on data from " + source,
          GCP_ERROR_INFO());
    }
    for (auto const& delegate : it->items()) {
      info.delegates.push_back(delegate.value().get<std::string>());
    }
  }

  it = credentials.find("scopes");
  if (it != credentials.end()) {
    if (!it->is_array()) {
      return internal::InvalidArgumentError(
          "Malformed `scopes` field is not an array on data from " + source,
          GCP_ERROR_INFO());
    }
    for (auto const& scope : it->items()) {
      info.scopes.push_back(scope.value().get<std::string>());
    }
  }

  it = credentials.find("quota_project_id");
  if (it != credentials.end()) {
    if (!it->is_string()) {
      return internal::InvalidArgumentError(
          "Malformed `quota_project_id` field is not a string on data from " +
              source,
          GCP_ERROR_INFO());
    }
    info.quota_project_id = it->get<std::string>();
  }

  it = credentials.find("source_credentials");
  if (it == credentials.end()) {
    return internal::InvalidArgumentError(
        "Missing `source_credentials` field on data from " + source,
        GCP_ERROR_INFO());
  }
  if (!it->is_object()) {
    return internal::InvalidArgumentError(
        "Malformed `source_credentials` field is not an object on data from " +
            source,
        GCP_ERROR_INFO());
  }
  StatusOr<std::optional<std::string>> source_universe_domain =
      ParseOptionalUniverseDomain(*it);
  if (!source_universe_domain) {
    return std::move(source_universe_domain).status();
  }
  if (source_universe_domain->has_value() &&
      !absl::EqualsIgnoreCase(**source_universe_domain, info.universe_domain)) {
    return internal::InvalidArgumentError(
        absl::StrCat("Universe domain mismatch between impersonated "
                     "credentials (",
                     info.universe_domain, ") and `source_credentials` (",
                     **source_universe_domain, ") on data from ", source),
        GCP_ERROR_INFO());
  }
  (*it)["universe_domain"] = info.universe_domain;
  info.source_credentials = it->dump();

  return info;
}

ImpersonateServiceAccountCredentials::ImpersonateServiceAccountCredentials(
    google::cloud::internal::ImpersonateServiceAccountConfig const& config,
    HttpClientFactory client_factory)
    : ImpersonateServiceAccountCredentials(
          config, MakeStub(config, std::move(client_factory))) {}

ImpersonateServiceAccountCredentials::ImpersonateServiceAccountCredentials(
    google::cloud::internal::ImpersonateServiceAccountConfig const& config,
    std::shared_ptr<MinimalIamCredentialsRest> stub)
    : stub_(std::move(stub)),
      access_token_request_(MakeRequest(config)),
      allowed_locations_request_({config.target_service_account()}) {}

StatusOr<AccessToken> ImpersonateServiceAccountCredentials::GetToken(
    std::chrono::system_clock::time_point /*tp*/) {
  return stub_->GenerateAccessToken(access_token_request_);
}

Credentials::AllowedLocationsRequestType
ImpersonateServiceAccountCredentials::AllowedLocationsRequest() const {
  // TODO(#16079): Remove conditional and else clause when GA.
#ifdef GOOGLE_CLOUD_CPP_TESTING_ENABLE_RAB
  return allowed_locations_request_;
#else
  return std::monostate{};
#endif
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

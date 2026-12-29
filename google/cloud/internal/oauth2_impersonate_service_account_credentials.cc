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
#include "google/cloud/internal/oauth2_decorate_credentials.h"
#include "google/cloud/internal/oauth2_error_credentials.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/internal/unified_rest_credentials.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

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
  Options stub_options = config.options();
  stub_options.unset<RefreshCredentialsDecoratorOption>();
  if (!config.base_credentials()) {
    return MakeMinimalIamCredentialsRestStub(
        std::make_shared<ErrorCredentials>(internal::InvalidArgumentError(
            "ImpersonateServiceAccountCredentials base_credentials cannot be "
            "null",
            GCP_ERROR_INFO())),
        std::move(stub_options), std::move(client_factory));
  }
  // Set an empty callable (rather than unsetting) so `MapCredentials`
  // suppresses any decorator attached to `base_credentials` itself while
  // keeping `stub_options` clean for `MinimalIamCredentialsRestStub`.
  Options base_options = stub_options;
  base_options.set<RefreshCredentialsDecoratorOption>({});
  std::shared_ptr<Credentials> base = rest_internal::MapCredentials(
      *config.base_credentials(), client_factory, base_options);
  return MakeMinimalIamCredentialsRestStub(
      std::move(base), std::move(stub_options), std::move(client_factory));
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
  StatusOr<internal::ParsedIamImpersonationUrl> parsed_url =
      internal::ParseIamImpersonationUrl(it->get<std::string>(), source);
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

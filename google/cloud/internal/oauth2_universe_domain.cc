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

#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {
auto constexpr kGoogleDefaultUniverse = "googleapis.com";
}  // namespace

std::string GoogleDefaultUniverseDomain() { return kGoogleDefaultUniverse; }

bool IsGoogleDefaultUniverseDomain(std::string_view universe_domain) {
  return absl::EqualsIgnoreCase(universe_domain, kGoogleDefaultUniverse);
}

StatusOr<std::string> ResolveConfiguredUniverseDomain(Options const& options) {
  std::optional<std::string> env_ud =
      internal::GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (env_ud && !env_ud->empty()) return *std::move(env_ud);
  if (options.has<internal::UniverseDomainOption>()) {
    std::string const& ud = options.get<internal::UniverseDomainOption>();
    if (ud.empty()) {
      return internal::InvalidArgumentError(
          "universe_domain option cannot be empty", GCP_ERROR_INFO());
    }
    return ud;
  }
  return GoogleDefaultUniverseDomain();
}

Status ValidateP12UniverseDomain(std::string_view source,
                                 Options const& options) {
  StatusOr<std::string> configured_ud =
      ResolveConfiguredUniverseDomain(options);
  if (!configured_ud) {
    return internal::InvalidArgumentError(
        configured_ud.status().message(),
        GCP_ERROR_INFO().WithReason(
            std::string(kP12UniverseDomainErrorReason)));
  }
  if (!IsGoogleDefaultUniverseDomain(*configured_ud)) {
    return internal::InvalidArgumentError(
        absl::StrCat("PKCS#12 (.p12) service account credentials (", source,
                     ") are not supported for non-default universe domain (",
                     *configured_ud,
                     "). Use JSON service account credentials instead."),
        GCP_ERROR_INFO().WithReason(
            std::string(kP12UniverseDomainErrorReason)));
  }
  return Status{};
}

StatusOr<std::string> GetUniverseDomainFromCredentialsJson(
    nlohmann::json const& credentials) {
  auto universe_domain_iter = credentials.find("universe_domain");
  if (universe_domain_iter == credentials.end()) {
    return GoogleDefaultUniverseDomain();
  }
  if (!universe_domain_iter->is_string()) {
    return internal::InvalidArgumentError(
        "Invalid type for universe_domain field in credentials; expected "
        "string");
  }
  std::string universe_domain = *universe_domain_iter;
  if (!universe_domain.empty()) return universe_domain;
  return internal::InvalidArgumentError(
      "universe_domain field in credentials file cannot be empty");
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

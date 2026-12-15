// Copyright 2023 Google LLC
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

#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {
constexpr std::string_view kGoogleDefaultUniverse = "googleapis.com";
}  // namespace

std::string GoogleDefaultUniverseDomain() {
  return std::string(kGoogleDefaultUniverse);
}

bool IsGoogleDefaultUniverseDomain(std::string_view universe_domain) {
  return absl::EqualsIgnoreCase(universe_domain, kGoogleDefaultUniverse);
}

StatusOr<std::optional<std::string>> GetExplicitUniverseDomainOption(
    Options const& options) {
  if (!options.has<UniverseDomainOption>()) {
    return std::optional<std::string>{};
  }
  std::string const& ud = options.get<UniverseDomainOption>();
  if (ud.empty()) {
    return InvalidArgumentError("universe_domain option cannot be empty",
                                GCP_ERROR_INFO());
  }
  return std::optional<std::string>(ud);
}

Status CheckUniverseDomainMatch(std::string_view lhs, std::string_view lhs_desc,
                                std::string_view rhs,
                                std::string_view rhs_desc) {
  if (absl::EqualsIgnoreCase(lhs, rhs)) return Status{};
  return InvalidArgumentError(
      absl::StrCat("Universe domain mismatch between ", lhs_desc, " (", lhs,
                   ") and ", rhs_desc, " (", rhs, ")"),
      GCP_ERROR_INFO());
}

StatusOr<std::optional<std::string>> ResolveExplicitConfiguredUniverseDomain(
    Options const& cred_options, Options const& caller_options) {
  std::optional<std::string> env_ud = GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (env_ud && !env_ud->empty()) return env_ud;
  StatusOr<std::optional<std::string>> cred_ud =
      GetExplicitUniverseDomainOption(cred_options);
  if (!cred_ud) return std::move(cred_ud).status();
  StatusOr<std::optional<std::string>> caller_ud =
      GetExplicitUniverseDomainOption(caller_options);
  if (!caller_ud) return std::move(caller_ud).status();
  if (cred_ud->has_value() && caller_ud->has_value()) {
    Status match =
        CheckUniverseDomainMatch(**cred_ud, "credentials UniverseDomainOption",
                                 **caller_ud, "caller UniverseDomainOption");
    if (!match.ok()) return match;
    return cred_ud;
  }
  if (cred_ud->has_value()) return cred_ud;
  return caller_ud;
}

StatusOr<std::string> ResolveConfiguredOrDefaultUniverseDomain(
    Options const& cred_options, Options const& caller_options) {
  StatusOr<std::optional<std::string>> configured_ud =
      ResolveExplicitConfiguredUniverseDomain(cred_options, caller_options);
  if (!configured_ud) return std::move(configured_ud).status();
  return configured_ud->value_or(GoogleDefaultUniverseDomain());
}

StatusOr<std::string> ResolveConfiguredUniverseDomain(Options const& options) {
  return ResolveConfiguredOrDefaultUniverseDomain(options, Options{});
}

std::string UniverseDomainEndpoint(std::string gdu_endpoint,
                                   Options const& options) {
  std::optional<std::string> ud = GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (!ud || ud->empty()) {
    if (!options.has<UniverseDomainOption>()) return gdu_endpoint;
    ud = options.get<UniverseDomainOption>();
  }
  // Support both "foo.googleapis.com" and "foo.googleapis.com."
  return absl::StrCat(absl::StripSuffix(absl::StripSuffix(gdu_endpoint, "."),
                                        ".googleapis.com"),
                      ".", *ud);
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

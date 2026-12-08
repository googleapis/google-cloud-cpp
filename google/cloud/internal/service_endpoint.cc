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

StatusOr<std::string> ResolveConfiguredUniverseDomain(Options const& options) {
  std::optional<std::string> env_ud = GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (env_ud && !env_ud->empty()) return *std::move(env_ud);
  if (options.has<UniverseDomainOption>()) {
    std::string const& ud = options.get<UniverseDomainOption>();
    if (ud.empty()) {
      return InvalidArgumentError("universe_domain option cannot be empty",
                                  GCP_ERROR_INFO());
    }
    return ud;
  }
  return GoogleDefaultUniverseDomain();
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

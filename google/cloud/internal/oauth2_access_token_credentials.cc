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

#include "google/cloud/internal/oauth2_access_token_credentials.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/universe_domain_options.h"
#include <optional>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

AccessTokenCredentials::AccessTokenCredentials(
    google::cloud::AccessToken access_token)
    : AccessTokenCredentials(std::move(access_token), Options{}) {}

AccessTokenCredentials::AccessTokenCredentials(
    google::cloud::AccessToken access_token, Options options)
    : access_token_(std::move(access_token)), options_(std::move(options)) {
  std::optional<std::string> env_ud =
      internal::GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (env_ud && !env_ud->empty()) {
    options_.set<internal::UniverseDomainOption>(*std::move(env_ud));
  }
}

StatusOr<AccessToken> AccessTokenCredentials::GetToken(
    std::chrono::system_clock::time_point /*tp*/) {
  return access_token_;
}

StatusOr<std::string> AccessTokenCredentials::universe_domain() const {
  if (options_.has<internal::UniverseDomainOption>()) {
    std::string const& ud = options_.get<internal::UniverseDomainOption>();
    if (ud.empty()) {
      return internal::InvalidArgumentError(
          "universe_domain option in AccessTokenCredentials cannot be empty",
          GCP_ERROR_INFO());
    }
    return ud;
  }
  return GoogleDefaultUniverseDomain();
}

StatusOr<std::string> AccessTokenCredentials::universe_domain(
    Options const&) const {
  // universe_domain is stored locally, so any retry options are unnecessary.
  return universe_domain();
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

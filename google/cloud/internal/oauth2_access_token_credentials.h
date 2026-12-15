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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_ACCESS_TOKEN_CREDENTIALS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_ACCESS_TOKEN_CREDENTIALS_H

#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/options.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * A `Credentials` type representing Bearer Token OAuth 2.0 credentials.
 *
 * Because raw access tokens do not carry universe domain metadata, the
 * universe domain is determined from `internal::UniverseDomainOption` in the
 * `Options` passed to the constructor (an empty value causes
 * `universe_domain()` to return `StatusCode::kInvalidArgument`), defaulting to
 * the Google Default Universe (`"googleapis.com"`). Callers creating access
 * token credentials via `MakeAccessTokenCredentials()` capture
 * `GOOGLE_CLOUD_UNIVERSE_DOMAIN` into `AccessTokenConfig::options()` at
 * creation time.
 */
class AccessTokenCredentials : public oauth2_internal::Credentials {
 public:
  explicit AccessTokenCredentials(google::cloud::AccessToken access_token);
  AccessTokenCredentials(google::cloud::AccessToken access_token,
                         Options options);

  StatusOr<AccessToken> GetToken(
      std::chrono::system_clock::time_point tp) override;

  /// Returns the universe domain configured for these credentials.
  StatusOr<std::string> universe_domain() const override;
  StatusOr<std::string> universe_domain(Options const& options) const override;

 private:
  AccessToken access_token_;
  Options options_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_ACCESS_TOKEN_CREDENTIALS_H

// Copyright 2022 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_CACHED_CREDENTIALS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_CACHED_CREDENTIALS_H

#include "google/cloud/internal/clock.h"
#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/version.h"
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Callback invoked whenever `CachedCredentials` performs an underlying token
 * refresh (not on cache hits or mutex waits).
 *
 * Invoked synchronously on the thread that performed the refresh after
 * releasing the cache mutex, receiving the outcome `Status` of the underlying
 * `Credentials::GetToken()` call (including failures during the soft-expiry
 * window where the unexpired cached token is still returned) and the elapsed
 * refresh duration.
 *
 * Because the cache mutex is released before invocation, concurrent calls to
 * the observer can overlap across threads (for example, consecutive refresh
 * failures under contention, shared `CachedCredentials`, or background refresh
 * threads). Implementations must be thread-safe.
 */
using TokenRefreshObserver =
    std::function<void(Status const&, std::chrono::steady_clock::duration)>;

/**
 * Cache the access token returned by another `Credentials` object.
 *
 * Obtaining an access token can be expensive. It may involve one or more HTTP
 * requests.  Access tokens are time bound, but typically last about 60 minutes.
 * Caching their value until they are about to expire minimizes overhead.
 *
 * Even for tokens that do not require a HTTP request, caching their value may
 * save CPU resources, as creating tokens typically involve some kind of
 * cryptographic signature.
 *
 * @see https://cloud.google.com/docs/authentication/ for an overview of
 * authenticating to Google Cloud Platform APIs.
 */
class CachedCredentials : public Credentials {
 public:
  explicit CachedCredentials(std::shared_ptr<Credentials> impl);
  CachedCredentials(std::shared_ptr<Credentials> impl,
                    TokenRefreshObserver observer);
  CachedCredentials(
      std::shared_ptr<Credentials> impl, TokenRefreshObserver observer,
      std::shared_ptr<google::cloud::internal::SteadyClock> clock);
  ~CachedCredentials() override;

  StatusOr<AccessToken> GetToken(
      std::chrono::system_clock::time_point now) override;
  StatusOr<std::vector<std::uint8_t>> SignBlob(
      std::optional<std::string> const& signing_service_account,
      std::string const& string_to_sign) const override;
  std::string AccountEmail() const override;
  std::string KeyId() const override;
  StatusOr<std::string> universe_domain() const override;
  StatusOr<std::string> universe_domain(Options const& options) const override;
  StatusOr<std::string> project_id() const override;
  StatusOr<std::string> project_id(Options const& options) const override;
  Credentials::AllowedLocationsRequestType AllowedLocationsRequest()
      const override;

 private:
  std::shared_ptr<Credentials> impl_;
  TokenRefreshObserver const observer_;
  std::shared_ptr<google::cloud::internal::SteadyClock> clock_;
  std::mutex mu_;
  AccessToken token_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_CACHED_CREDENTIALS_H

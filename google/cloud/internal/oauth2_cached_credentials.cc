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

#include "google/cloud/internal/oauth2_cached_credentials.h"
#include "google/cloud/internal/oauth2_credential_constants.h"
#include <utility>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

inline bool ExpiringSoon(AccessToken const& token,
                         std::chrono::system_clock::time_point now) {
  return now + GoogleOAuthAccessTokenExpirationSlack() >= token.expiration;
}

inline bool Expired(AccessToken const& token,
                    std::chrono::system_clock::time_point now) {
  return now >= token.expiration;
}

}  // namespace

CachedCredentials::CachedCredentials(std::shared_ptr<Credentials> impl)
    : CachedCredentials(std::move(impl), TokenRefreshObserver{}, nullptr) {}

CachedCredentials::CachedCredentials(std::shared_ptr<Credentials> impl,
                                     TokenRefreshObserver observer)
    : CachedCredentials(std::move(impl), std::move(observer), nullptr) {}

CachedCredentials::CachedCredentials(
    std::shared_ptr<Credentials> impl, TokenRefreshObserver observer,
    std::shared_ptr<google::cloud::internal::SteadyClock> clock)
    : impl_(std::move(impl)),
      observer_(std::move(observer)),
      clock_(clock ? std::move(clock)
                   : std::make_shared<google::cloud::internal::SteadyClock>()) {
}

CachedCredentials::~CachedCredentials() = default;

StatusOr<AccessToken> CachedCredentials::GetToken(
    std::chrono::system_clock::time_point now) {
  std::unique_lock<std::mutex> lk(mu_);
  if (!ExpiringSoon(token_, now)) return token_;
  if (!observer_) {
    StatusOr<AccessToken> refreshed = impl_->GetToken(now);
    if (!refreshed) {
      // Refreshing the token may have failed, but the old token may still be
      // usable.
      if (Expired(token_, now)) return std::move(refreshed).status();
      return token_;
    }
    token_ = *std::move(refreshed);
    return token_;
  }
  std::chrono::steady_clock::time_point const start = clock_->Now();
  StatusOr<AccessToken> refreshed = impl_->GetToken(now);
  std::chrono::steady_clock::duration const elapsed = clock_->Now() - start;
  Status const refresh_status = refreshed.status();
  StatusOr<AccessToken> result = [&]() -> StatusOr<AccessToken> {
    if (!refreshed) {
      // Refreshing the token may have failed, but the old token may still be
      // usable.
      if (Expired(token_, now)) return std::move(refreshed).status();
      return token_;
    }
    token_ = *std::move(refreshed);
    return token_;
  }();
  lk.unlock();
  observer_(refresh_status, elapsed);
  return result;
}

StatusOr<std::vector<std::uint8_t>> CachedCredentials::SignBlob(
    std::optional<std::string> const& signing_service_account,
    std::string const& string_to_sign) const {
  return impl_->SignBlob(signing_service_account, string_to_sign);
}

std::string CachedCredentials::AccountEmail() const {
  return impl_->AccountEmail();
}

std::string CachedCredentials::KeyId() const { return impl_->KeyId(); }

StatusOr<std::string> CachedCredentials::universe_domain() const {
  return impl_->universe_domain();
}

StatusOr<std::string> CachedCredentials::universe_domain(
    Options const& options) const {
  return impl_->universe_domain(options);
}

StatusOr<std::string> CachedCredentials::project_id() const {
  return impl_->project_id();
}

StatusOr<std::string> CachedCredentials::project_id(
    Options const& options) const {
  return impl_->project_id(options);
}

Credentials::AllowedLocationsRequestType
CachedCredentials::AllowedLocationsRequest() const {
  return impl_->AllowedLocationsRequest();
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

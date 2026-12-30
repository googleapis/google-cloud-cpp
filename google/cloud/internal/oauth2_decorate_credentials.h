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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_DECORATE_CREDENTIALS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_DECORATE_CREDENTIALS_H

#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/internal/oauth2_http_client_factory.h"
#include "google/cloud/options.h"
#include "google/cloud/version.h"
#include <functional>
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Optional decorator applied to refreshing credentials below
/// `CachedCredentials`, so only actual token refreshes are observed rather than
/// cache hits or threads waiting on the cache mutex.
///
/// The callable receives the non-null underlying refreshing `Credentials` and
/// returns the decorated `Credentials` (returning null or setting an empty
/// callable leaves the input unchanged and suppresses any decorator stored on
/// credential-level options). Returned wrappers must forward all virtual
/// `Credentials` methods, including non-pure virtuals such as
/// `AllowedLocationsRequest()` and `SignBlob()`. For impersonated credentials,
/// any decorator set only on the base credentials is suppressed during
/// impersonation; set this option on the impersonated credentials (or via
/// call-time mapping options) to observe token refreshes.
struct RefreshCredentialsDecoratorOption {
  using Type =
      std::function<std::shared_ptr<Credentials>(std::shared_ptr<Credentials>)>;
};

/// Add a full stack of refresh decorator (if set in @p opts), logging (if
/// requested in @p opts), caching, and regional access boundary decorators to
/// the credentials. Returns `nullptr` if @p impl is null.
std::shared_ptr<oauth2_internal::Credentials> Decorate(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    HttpClientFactory client_factory, Options const& opts);

/// Add only a logging decorator to the credentials if requested in @p opts
std::shared_ptr<oauth2_internal::Credentials> WithLogging(
    std::shared_ptr<oauth2_internal::Credentials> impl, Options const& opts,
    std::string stage);

/// Add only a caching decorator to the credentials.
std::shared_ptr<oauth2_internal::Credentials> WithCaching(
    std::shared_ptr<oauth2_internal::Credentials> impl);

/// Add regional access boundary decorator to the credentials.
std::shared_ptr<oauth2_internal::Credentials> WithRegionalAccessBoundary(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    HttpClientFactory client_factory, Options options);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_OAUTH2_DECORATE_CREDENTIALS_H

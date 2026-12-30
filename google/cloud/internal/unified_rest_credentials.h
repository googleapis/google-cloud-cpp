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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_UNIFIED_REST_CREDENTIALS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_UNIFIED_REST_CREDENTIALS_H

#include "google/cloud/credentials.h"
#include "google/cloud/internal/oauth2_cached_credentials.h"
#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/internal/oauth2_http_client_factory.h"
#include "google/cloud/options.h"
#include "google/cloud/version.h"
#include <memory>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Maps a GUAC `google::cloud::Credentials` type to its corresponding OAuth 2.0
 * `google::cloud::oauth2_internal::Credentials` type.
 */
std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials);

/**
 * Maps a GUAC `google::cloud::Credentials` type to its corresponding OAuth 2.0
 * `google::cloud::oauth2_internal::Credentials` type, resolving
 * `internal::UniverseDomainOption` consistently with @p options and
 * `GOOGLE_CLOUD_UNIVERSE_DOMAIN`.
 *
 * `GoogleDefaultCredentialsConfig`, `ImpersonateServiceAccountConfig`,
 * `ServiceAccountConfig`, `ExternalAccountConfig`,
 * `ComputeEngineCredentialsConfig`, and `AuthorizedUserConfig` merge and
 * validate `UniverseDomainOption` via
 * `internal::ResolveExplicitConfiguredUniverseDomain()`, failing closed with
 * `ErrorCredentials` when options are empty or disagree. JSON-backed
 * credentials (`ServiceAccountCredentials`, `ExternalAccountCredentials`,
 * `AuthorizedUserCredentials`, and JSON ADC) additionally validate their JSON
 * `universe_domain` against the configured universe domain in both
 * `universe_domain()` and `GetToken()`. `ComputeEngineCredentials` validates
 * the configured universe domain against the Metadata Server in
 * `universe_domain()` (intentionally not in direct `GetToken()` calls, to avoid
 * an extra MDS round-trip on token fetch). `AccessTokenConfig` defines its own
 * universe domain at creation time and does not inherit caller
 * `UniverseDomainOption`, but still fails closed at mapping time when its
 * universe domain disagrees with an explicitly configured universe domain.
 */
std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials, Options const& options);

/**
 * @copydoc MapCredentials(google::cloud::Credentials const&, Options const&)
 *
 * Attaches @p observer to `CachedCredentials` for refreshing credential types
 * so callers can observe actual underlying token refreshes without observing
 * cache hits, mutex waits, or nested helper clients. Ignored for non-refreshing
 * and error credentials.
 */
std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials, Options const& options,
    oauth2_internal::TokenRefreshObserver observer);

/**
 * @copydoc MapCredentials(google::cloud::Credentials const&)
 *
 * This is used in tests, where the HTTP client needs to be mocked.
 */
std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials,
    oauth2_internal::HttpClientFactory client_factory);

/**
 * @copydoc MapCredentials(google::cloud::Credentials const&, Options const&)
 *
 * This is used in tests, where the HTTP client needs to be mocked.
 */
std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials,
    oauth2_internal::HttpClientFactory client_factory, Options const& options);

/**
 * @copydoc MapCredentials(google::cloud::Credentials const&, Options const&,
 * oauth2_internal::TokenRefreshObserver)
 *
 * This is used in tests, where the HTTP client needs to be mocked.
 */
std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials,
    oauth2_internal::HttpClientFactory client_factory, Options const& options,
    oauth2_internal::TokenRefreshObserver observer);

/**
 * Resolves `UnifiedCredentialsOption` and `internal::UniverseDomainOption`
 * from @p options and maps them to `oauth2_internal::Credentials`.
 *
 * Returns `nullptr` if @p options does not carry a non-null
 * `UnifiedCredentialsOption`, or `ErrorCredentials` if universe domain
 * resolution fails.
 */
std::shared_ptr<oauth2_internal::Credentials> MapRestCredentials(
    Options const& options);

/**
 * @copydoc MapRestCredentials(Options const&)
 *
 * Attaches @p observer to refreshing credential caches.
 */
std::shared_ptr<oauth2_internal::Credentials> MapRestCredentials(
    Options const& options, oauth2_internal::TokenRefreshObserver observer);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_UNIFIED_REST_CREDENTIALS_H

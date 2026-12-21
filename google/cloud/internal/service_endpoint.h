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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_SERVICE_ENDPOINT_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_SERVICE_ENDPOINT_H

#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

/// Returns the value of the Google Default Universe (GDU), "googleapis.com".
std::string GoogleDefaultUniverseDomain();

/// Returns true if @p universe_domain matches the Google Default Universe
/// (`googleapis.com`), ignoring ASCII case.
bool IsGoogleDefaultUniverseDomain(std::string_view universe_domain);

/**
 * Returns true if @p host is `googleapis.com` or a subdomain thereof
 * (`*.googleapis.com`), ignoring ASCII case.
 *
 * Expects a valid bare hostname with no scheme, port, or trailing `.` (such as
 * a value returned by `ExtractValidatedAuthorityHost()`). Does not match
 * `accounts.google.com`.
 */
bool IsGoogleapisHost(std::string_view host);

/**
 * Validates a `host[:port]` (or bracketed IPv6 `[addr][:port]`) authority and
 * returns the host portion as a view into @p authority (preserving brackets for
 * IPv6 hosts, e.g., `"[::1]:8443"` returns `"[::1]"`), or `std::nullopt` if
 * invalid.
 *
 * Rejects empty values, whitespace or control characters, `@`, `%`, `/`, `?`,
 * `#`, `\`, empty or non-numeric ports, malformed bracketed IPv6 authorities
 * (checks matching brackets, an optional numeric port, and non-empty
 * `[0-9a-fA-F:.]` contents rather than full RFC 4291 syntax), and invalid DNS
 * labels. For non-IPv6 hostnames, strips at most one trailing `.`.
 */
std::optional<std::string_view> ExtractValidatedAuthorityHost(
    std::string_view authority);

/**
 * Extracts `UniverseDomainOption` from @p options if present, failing closed if
 * it is empty.
 */
StatusOr<std::optional<std::string>> GetExplicitUniverseDomainOption(
    Options const& options);

/**
 * Verifies that @p lhs and @p rhs match (case-insensitively), returning
 * `InvalidArgumentError` describing the mismatch otherwise.
 */
Status CheckUniverseDomainMatch(std::string_view lhs, std::string_view lhs_desc,
                                std::string_view rhs,
                                std::string_view rhs_desc);

/**
 * Resolves an explicitly configured universe domain from (in priority order):
 * 1. A non-empty `GOOGLE_CLOUD_UNIVERSE_DOMAIN` environment variable.
 * 2. `UniverseDomainOption` in @p cred_options and/or @p caller_options
 *    (failing closed if either is empty, or if both are set and disagree).
 * Returns `std::nullopt` when none of these are configured.
 */
StatusOr<std::optional<std::string>> ResolveExplicitConfiguredUniverseDomain(
    Options const& cred_options, Options const& caller_options);

/**
 * Resolves the configured universe domain from `GOOGLE_CLOUD_UNIVERSE_DOMAIN`,
 * @p cred_options, or @p caller_options, defaulting to
 * `GoogleDefaultUniverseDomain()`.
 */
StatusOr<std::string> ResolveConfiguredOrDefaultUniverseDomain(
    Options const& cred_options, Options const& caller_options);

/**
 * Resolves the configured universe domain from the
 * `GOOGLE_CLOUD_UNIVERSE_DOMAIN` environment variable or `UniverseDomainOption`
 * in @p options, defaulting to `GoogleDefaultUniverseDomain()`.
 *
 * Precedence:
 * 1. A non-empty `GOOGLE_CLOUD_UNIVERSE_DOMAIN` environment variable.
 * 2. `UniverseDomainOption` in @p options (returns an `InvalidArgumentError` if
 *    present and empty).
 * 3. `GoogleDefaultUniverseDomain()` (`"googleapis.com"`).
 */
StatusOr<std::string> ResolveConfiguredUniverseDomain(Options const& options);

/// Parsed components of an IAM Credentials `service_account_impersonation_url`.
struct ParsedIamImpersonationUrl {
  std::string universe_domain;
  std::string service_account;
};

/**
 * Validates and parses a `service_account_impersonation_url` of the form
 * `https://iamcredentials.<universe_domain>/.../<service_account>[:action]`.
 *
 * Rejects control characters and whitespace, non-HTTPS schemes, non-443 ports,
 * authority characters `@`, `%`, `?`, `#`, `\`, mTLS/regional hosts (`mtls.`,
 * `rep.`, `*.rep.*`), invalid hostnames, query/fragment components, and missing
 * service account segments.
 */
StatusOr<ParsedIamImpersonationUrl> ParseIamImpersonationUrl(
    std::string_view url, std::string_view source);

/**
 * Validates a token endpoint URI (`token_uri` or `token_url`) against
 * @p universe_domain.
 *
 * Rejects empty URIs unconditionally. For non-default universe domains,
 * rejects malformed URIs and Google Default Universe hosts (`googleapis.com`,
 * `*.googleapis.com`, `accounts.google.com`, `*.accounts.google.com`).
 */
Status ValidateTokenUriForUniverseDomain(std::string_view token_uri,
                                         std::string_view universe_domain,
                                         std::string_view credential_type,
                                         std::string_view field_name,
                                         std::string_view source);

/**
 * Returns the default endpoint, respecting `GOOGLE_CLOUD_UNIVERSE_DOMAIN` and
 * `UniverseDomainOption`.
 *
 * If the `GOOGLE_CLOUD_UNIVERSE_DOMAIN` environment variable is set to a
 * non-empty value, it takes precedence over `UniverseDomainOption`.
 *
 * For example:
 *
 * @code
 * auto options = Options{}.set<UniverseDomainOption>("my-ud.net");
 * auto endpoint = UniverseDomainEndpoint("foo.googleapis.com", options);
 * EXPECT_EQ(endpoint, "foo.my-ud.net");
 * @endcode
 */
std::string UniverseDomainEndpoint(std::string gdu_endpoint,
                                   Options const& options);

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_SERVICE_ENDPOINT_H

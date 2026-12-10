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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_UNIFIED_GRPC_CREDENTIALS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_UNIFIED_GRPC_CREDENTIALS_H

#include "google/cloud/completion_queue.h"
#include "google/cloud/credentials.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include <grpcpp/grpcpp.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

/**
 * Use TLS channel credentials for `MakeGoogleDefaultCredentials()`.
 *
 * `grpc::GoogleDefaultCredentials()` selects ALTS for the endpoints of xDS
 * clusters that are not fronted by Google's edge proxies. Some such clusters,
 * for example DirectPath over Interconnect, serve hosts outside Google Cloud,
 * where ALTS is unavailable. With this option the authentication strategy for
 * Google Default credentials composes `grpc::SslCredentials()` with the call
 * credentials that Application Default Credentials resolve to, attached at the
 * channel level so that gRPC's control-plane channels (such as RLS) inherit
 * them.
 *
 * Libraries set this option for endpoints known to require TLS; it is not
 * intended for applications.
 */
struct GrpcGoogleDefaultTlsOnlyOption {
  using Type = bool;
};

/**
 * Use `grpc::GoogleDefaultCredentials()` for `MakeComputeEngineCredentials()`.
 *
 * The authentication strategy for Compute Engine credentials creates TLS
 * channels and attaches the metadata server's tokens to each RPC. DirectPath
 * backends require ALTS, and the channel credentials from
 * `grpc::GoogleDefaultCredentials()` negotiate it with them. With this option
 * the strategy uses those channel credentials when
 * `ComputeEngineGoogleDefaultFallbackReason()` returns `std::nullopt`:
 *
 * - neither `GOOGLE_APPLICATION_CREDENTIALS` nor the well-known gcloud
 *   Application Default Credentials file can be loaded by gRPC, so gRPC's
 *   lookup ends at the metadata server and the identity does not change,
 * - `CARootsFilePathOption` is not set, because
 *   `grpc::GoogleDefaultCredentials()` cannot use custom roots, and
 * - `GrpcGoogleDefaultTlsOnlyOption` is not enabled, because it requires TLS.
 *
 * In any other case, or if gRPC cannot create the credentials, the strategy
 * logs a warning with the reason and keeps the default TLS-only strategy.
 *
 * Libraries set this option for endpoints known to require ALTS; it is not
 * intended for applications.
 */
struct GrpcComputeEngineUseGoogleDefaultOption {
  using Type = bool;
};

/**
 * The outcome of the Application Default Credentials file lookup, classified
 * the way gRPC's Google Default credentials classify it.
 */
enum class AdcSource {
  kNone,  ///< No file found; use Compute Engine credentials.
  kServiceAccount,
  kAuthorizedUser,
  kExternalAccount,
  kNotJsonObject,    ///< The file does not contain a JSON object.
  kUnsupportedType,  ///< A `type` gRPC's Google Default credentials reject.
};

/// The parsed result of `LookupApplicationDefaultCredentials()`.
struct AdcLookup {
  AdcSource source = AdcSource::kNone;
  std::optional<std::string> path;      ///< Set unless `source` is `kNone`.
  std::optional<std::string> contents;  ///< Set unless `source` is `kNone`.
  std::optional<std::string> type;      ///< The JSON `type`, if it is a string.
};

/**
 * Finds and reads the Application Default Credentials file.
 *
 * Uses the same search order as the REST credentials and gRPC's Google Default
 * credentials: `GOOGLE_APPLICATION_CREDENTIALS`, then the gcloud file at the
 * well-known location, which is used only if it exists. Returns an error only
 * when a configured file cannot be opened; every other outcome is described by
 * `AdcLookup::source`.
 */
StatusOr<AdcLookup> LookupApplicationDefaultCredentials();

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
 * Resolves and validates the `universe_domain` of a JSON credential payload
 * against any explicitly configured universe domain
 * (`GOOGLE_CLOUD_UNIVERSE_DOMAIN`, @p cred_options, or @p caller_options).
 */
StatusOr<std::string> ResolveJsonCredentialUniverseDomain(
    std::string const& contents, std::string_view source,
    Options const& cred_options, Options const& caller_options);

/**
 * Validates that an `authorized_user` Application Default Credentials payload
 * is restricted to the Google Default Universe (`googleapis.com`) and matches
 * any explicitly configured universe domain.
 *
 * Fails closed with `InvalidArgumentError` on non-default, empty, or invalid
 * `universe_domain` values (whether in JSON, `GOOGLE_CLOUD_UNIVERSE_DOMAIN`,
 * @p cred_options, or @p caller_options), because gRPC's refresh token
 * credentials always send requests to `oauth2.googleapis.com`.
 */
StatusOr<std::string> ResolveAuthorizedUserAdcUniverseDomain(
    std::string const& contents, std::string_view source,
    Options const& cred_options, Options const& caller_options);

/**
 * Returns a diagnostic reason if @p options or the environment prevent Compute
 * Engine credentials from using `grpc::GoogleDefaultCredentials()`, or
 * `std::nullopt` if all guards pass.
 *
 * Checks the conditions listed for `GrpcComputeEngineUseGoogleDefaultOption`
 * (assuming that option is enabled): `GrpcGoogleDefaultTlsOnlyOption`,
 * `CARootsFilePathOption`, and whether gRPC's Google Default credentials may
 * load an Application Default Credentials file from
 * `GOOGLE_APPLICATION_CREDENTIALS` or the well-known gcloud location instead
 * of the metadata server. The file check is conservative: it treats any
 * non-empty `GOOGLE_APPLICATION_CREDENTIALS` value (even a missing path) and
 * any inconclusive filesystem check as present, and does not open either
 * file.
 *
 * Even when this returns `std::nullopt`, the authentication strategy still
 * falls back to its default if gRPC cannot create the credentials.
 */
std::optional<std::string> ComputeEngineGoogleDefaultFallbackReason(
    Options const& options);

class GrpcAuthenticationStrategy {
 public:
  virtual ~GrpcAuthenticationStrategy() = default;

  virtual std::shared_ptr<grpc::Channel> CreateChannel(
      std::string const& endpoint, grpc::ChannelArguments const& arguments) = 0;
  virtual bool RequiresConfigureContext() const = 0;
  virtual Status ConfigureContext(grpc::ClientContext& context) = 0;
  virtual future<StatusOr<std::shared_ptr<grpc::ClientContext>>>
  AsyncConfigureContext(std::shared_ptr<grpc::ClientContext> context) = 0;
};

std::shared_ptr<GrpcAuthenticationStrategy> CreateAuthenticationStrategy(
    google::cloud::CompletionQueue cq, Options const& options);

std::shared_ptr<GrpcAuthenticationStrategy> CreateAuthenticationStrategy(
    Credentials const& credentials, CompletionQueue cq, Options options = {});

std::shared_ptr<GrpcAuthenticationStrategy> CreateAuthenticationStrategy(
    std::shared_ptr<grpc::ChannelCredentials> const& credentials);

/**
 * Creates the authentication strategy for `MakeComputeEngineCredentials()`.
 *
 * Returns the default strategy, TLS channels with the metadata server's tokens
 * attached to each RPC, unless `GrpcComputeEngineUseGoogleDefaultOption` is
 * enabled in @p options. With the option, and if
 * `ComputeEngineGoogleDefaultFallbackReason()` finds no reason against it, the
 * strategy uses the channel credentials @p google_default_credentials_factory
 * returns, or the default strategy if the factory returns null.
 *
 * `CreateAuthenticationStrategy()` passes `grpc::GoogleDefaultCredentials()`
 * as the factory. What that function returns depends on the host, so the
 * factory is a parameter and tests can supply each outcome. The factory must
 * not be empty. It is called only if the option is enabled and no other
 * condition rules its credentials out.
 */
std::shared_ptr<GrpcAuthenticationStrategy>
MakeComputeEngineAuthenticationStrategy(
    Options const& options,
    std::function<std::shared_ptr<grpc::ChannelCredentials>()> const&
        google_default_credentials_factory);

std::optional<std::string> LoadCAInfo(Options const& opts);

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_UNIFIED_GRPC_CREDENTIALS_H

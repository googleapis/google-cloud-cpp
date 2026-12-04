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
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include <grpcpp/grpcpp.h>
#include <memory>
#include <optional>
#include <string>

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
 * the strategy uses those channel credentials when all of the following hold:
 *
 * - `HasAmbientGrpcAdcFile()` is false, so gRPC's own lookup of Application
 *   Default Credentials ends at the metadata server and the identity does not
 *   change,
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
 * Uses the same search order as the REST credentials:
 * `GOOGLE_APPLICATION_CREDENTIALS`, then the gcloud file (the
 * `GOOGLE_GCLOUD_ADC_PATH_OVERRIDE` path or the well-known location), which
 * is used only if it exists. gRPC's Google Default credentials search the same
 * locations, minus the override. Returns an error only when a configured file
 * cannot be opened; every other outcome is described by `AdcLookup::source`.
 */
StatusOr<AdcLookup> LookupApplicationDefaultCredentials();

/**
 * Returns true if gRPC's Google Default credentials may load an Application
 * Default Credentials file instead of using the metadata server.
 *
 * `grpc::GoogleDefaultCredentials()` tries `GOOGLE_APPLICATION_CREDENTIALS`,
 * then the gcloud file in its well-known location, and only then the metadata
 * server. A false return means that, at the time of the call,
 * `GOOGLE_APPLICATION_CREDENTIALS` is unset or empty and the gcloud file does
 * not exist. The check is conservative: it also returns true for a
 * `GOOGLE_APPLICATION_CREDENTIALS` path that does not exist, for a file gRPC
 * would reject, and when it cannot tell whether the gcloud file exists. It
 * does not open either file.
 *
 * Unlike `LookupApplicationDefaultCredentials()`, this ignores
 * `GOOGLE_GCLOUD_ADC_PATH_OVERRIDE`, as gRPC does.
 */
bool HasAmbientGrpcAdcFile();

/**
 * Returns true if @p options and the environment allow the authentication
 * strategy for Compute Engine credentials to use
 * `grpc::GoogleDefaultCredentials()`.
 *
 * This checks the conditions listed for
 * `GrpcComputeEngineUseGoogleDefaultOption`. The strategy still falls back to
 * its default if gRPC cannot create the credentials.
 */
bool ComputeEngineMayUseGoogleDefault(Options const& options);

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

std::optional<std::string> LoadCAInfo(Options const& opts);

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_UNIFIED_GRPC_CREDENTIALS_H

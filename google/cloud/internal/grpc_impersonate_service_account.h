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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_GRPC_IMPERSONATE_SERVICE_ACCOUNT_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_GRPC_IMPERSONATE_SERVICE_ACCOUNT_H

#include "google/cloud/completion_queue.h"
#include "google/cloud/internal/grpc_async_access_token_cache.h"
#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

class MinimalIamCredentialsStub;

/**
 * Resolves the universe domain for gRPC credentials given fallback caller
 * @p options.
 *
 * Inspects @p credentials:
 * - JSON `"universe_domain"` for `ServiceAccountConfig`,
 *   `ExternalAccountConfig`, and Application Default Credentials files.
 * - Credential `Options` / `GOOGLE_CLOUD_UNIVERSE_DOMAIN` for
 *   `AccessTokenConfig` (which does not inherit caller `UniverseDomainOption`),
 *   `ComputeEngineCredentialsConfig`, `InsecureCredentialsConfig` (resolving
 *   explicit `Options`/env var with GDU fallback, unlike REST's
 *   `AnonymousCredentials::universe_domain()`, which always returns
 *   `"googleapis.com"`), and `ImpersonateServiceAccountConfig` (recursively).
 *
 * Fails closed on unsupported credential types (including non-default universe
 * `authorized_user` ADC, because gRPC refresh token credentials hardcode
 * `oauth2.googleapis.com`), malformed or empty `universe_domain` values, or
 * mismatches across credentials, options, and `GOOGLE_CLOUD_UNIVERSE_DOMAIN`.
 *
 * @note `ComputeEngineCredentialsConfig` and GCE-fallback Application Default
 * Credentials (`AdcSource::kNone`) do not query the GCE metadata server here
 * (`google_cloud_cpp_grpc_utils` does not link `google_cloud_cpp_rest_internal`
 * / `libcurl`). In non-default universes, metadata-backed credentials require
 * `GOOGLE_CLOUD_UNIVERSE_DOMAIN` or `UniverseDomainOption` (for example, via
 * `AddUniverseDomainOption()`); otherwise they default to `"googleapis.com"`.
 */
StatusOr<std::string> ResolveGrpcCredentialsUniverseDomain(
    Credentials const& credentials, Options const& options);

/**
 * Computes the `Options` used for the internal IAM Credentials gRPC stub of
 * `GrpcImpersonateServiceAccount`, resolving `EndpointOption` to
 * `iamcredentials.<universe_domain>` from @p config and caller @p options.
 */
StatusOr<Options> MakeImpersonateIamCredentialsOptions(
    ImpersonateServiceAccountConfig const& config, Options const& options);

class GrpcImpersonateServiceAccount
    : public GrpcAuthenticationStrategy,
      public std::enable_shared_from_this<GrpcImpersonateServiceAccount> {
 public:
  static std::shared_ptr<GrpcImpersonateServiceAccount> Create(
      CompletionQueue cq, ImpersonateServiceAccountConfig const& config,
      Options const& options = {});
  ~GrpcImpersonateServiceAccount() override;

  std::shared_ptr<grpc::Channel> CreateChannel(
      std::string const& endpoint,
      grpc::ChannelArguments const& arguments) override;
  bool RequiresConfigureContext() const override;
  Status ConfigureContext(grpc::ClientContext&) override;
  future<StatusOr<std::shared_ptr<grpc::ClientContext>>> AsyncConfigureContext(
      std::shared_ptr<grpc::ClientContext>) override;

 private:
  GrpcImpersonateServiceAccount(CompletionQueue cq,
                                ImpersonateServiceAccountConfig const& config,
                                Options const& opts);

  std::shared_ptr<grpc::CallCredentials> UpdateCallCredentials(
      std::string token);
  StatusOr<std::shared_ptr<grpc::ClientContext>> OnGetCallCredentials(
      std::shared_ptr<grpc::ClientContext> context,
      StatusOr<AccessToken> result);

  std::weak_ptr<GrpcImpersonateServiceAccount> WeakFromThis() {
    return shared_from_this();
  }

  Status error_status_;
  std::shared_ptr<GrpcAsyncAccessTokenCache> cache_;
  std::mutex mu_;
  std::string access_token_;
  std::shared_ptr<grpc::CallCredentials> credentials_;
  grpc::SslCredentialsOptions ssl_options_;
};

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_GRPC_IMPERSONATE_SERVICE_ACCOUNT_H

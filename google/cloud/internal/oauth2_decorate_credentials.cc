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

#include "google/cloud/internal/oauth2_decorate_credentials.h"
#include "google/cloud/common_options.h"
#include "google/cloud/internal/oauth2_background_credentials.h"
#include "google/cloud/internal/oauth2_cached_credentials.h"
#include "google/cloud/internal/oauth2_logging_credentials.h"
#include "google/cloud/internal/oauth2_regional_access_boundary_token_manager.h"

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

std::shared_ptr<oauth2_internal::Credentials> Decorate(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    HttpClientFactory client_factory, Options const& opts) {
  return Decorate(std::move(impl), std::move(client_factory), opts,
                  TokenRefreshObserver{});
}

std::shared_ptr<oauth2_internal::Credentials> Decorate(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    HttpClientFactory client_factory, Options const& opts,
    TokenRefreshObserver observer) {
  if (!impl) return nullptr;
  impl = WithLogging(std::move(impl), opts, "refresh");
  impl = WithCaching(std::move(impl), std::move(observer));
  impl = WithLogging(std::move(impl), opts, "cached");
  if (!std::holds_alternative<std::monostate>(
          impl->AllowedLocationsRequest())) {
    impl = WithRegionalAccessBoundary(std::move(impl),
                                      std::move(client_factory), opts);
    impl = WithLogging(std::move(impl), opts, "rab");
  }
  return impl;
}

std::shared_ptr<oauth2_internal::Credentials> WithLogging(
    std::shared_ptr<oauth2_internal::Credentials> impl, Options const& opts,
    std::string stage) {
  if (opts.get<LoggingComponentsOption>().count("auth") == 0) return impl;
  return std::make_shared<oauth2_internal::LoggingCredentials>(std::move(stage),
                                                               std::move(impl));
}

std::shared_ptr<oauth2_internal::Credentials> WithCaching(
    std::shared_ptr<oauth2_internal::Credentials> impl) {
  return WithCaching(std::move(impl), TokenRefreshObserver{});
}

std::shared_ptr<oauth2_internal::Credentials> WithCaching(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    TokenRefreshObserver observer) {
  return std::make_shared<oauth2_internal::CachedCredentials>(
      std::move(impl), std::move(observer));
}

std::shared_ptr<oauth2_internal::Credentials> WithRegionalAccessBoundary(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    HttpClientFactory client_factory, Options options) {
  auto background = std::make_unique<
      rest_internal::AutomaticallyCreatedRestPureBackgroundThreads>();
  auto rab = RegionalAccessBoundaryTokenManager::Create(
      std::move(impl), std::move(client_factory), background->cq(),
      std::move(options));
  return std::make_shared<BackgroundCredentials>(std::move(background),
                                                 std::move(rab));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

// Copyright 2026 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_CREDENTIALS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_CREDENTIALS_H

#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/access_token.h"
#include "google/cloud/internal/clock.h"
#include "google/cloud/internal/http_header.h"
#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/options.h"
#include "google/cloud/status_or.h"
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// `oauth2_internal::Credentials` decorator that records
/// `gcp.storage.client.auth.credential_refresh.duration` via
/// `DebugRequestMetrics`.
///
/// Intended to wrap the inner refresh `Credentials` below `CachedCredentials`
/// so that threads waiting on the cache mutex are not counted as refreshes.
/// `DebugRequestMetrics::RecordAuthCredentialRefreshDuration` also retains a
/// `< 1ms` guard for successful calls as defense-in-depth against cache hits.
/// Only `GetToken()` and `Authorization()` are timed (delegating directly to
/// `impl_->Authorization()`); `AllowedLocations()` and metadata methods forward
/// without recording. `error.type` is reported as `"OK"`, `"CANCELLED"`,
/// `"TIMEOUT"`, or `"AUTHENTICATION_ERROR"` for all other failures.
class MetricsCredentials : public oauth2_internal::Credentials {
 public:
  MetricsCredentials(
      std::shared_ptr<oauth2_internal::Credentials> impl,
      std::shared_ptr<DebugRequestMetrics> metrics,
      std::shared_ptr<google::cloud::internal::SteadyClock> clock);
  ~MetricsCredentials() override = default;

  StatusOr<AccessToken> GetToken(
      std::chrono::system_clock::time_point tp) override;
  StatusOr<rest_internal::HttpHeader> Authorization(
      std::chrono::system_clock::time_point tp) override;
  StatusOr<std::vector<std::uint8_t>> SignBlob(
      std::optional<std::string> const& signing_service_account,
      std::string const& string_to_sign) const override;
  std::string AccountEmail() const override;
  std::string KeyId() const override;
  StatusOr<std::string> universe_domain() const override;
  StatusOr<std::string> universe_domain(Options const& options) const override;
  StatusOr<std::string> project_id() const override;
  StatusOr<std::string> project_id(Options const& options) const override;
  StatusOr<rest_internal::HttpHeader> AllowedLocations(
      std::chrono::system_clock::time_point tp,
      std::string_view endpoint) override;
  oauth2_internal::Credentials::AllowedLocationsRequestType
  AllowedLocationsRequest() const override;

 private:
  std::shared_ptr<oauth2_internal::Credentials> impl_;
  std::shared_ptr<DebugRequestMetrics> metrics_;
  std::shared_ptr<google::cloud::internal::SteadyClock> clock_;
};

/// Wraps @p impl in a `MetricsCredentials` using a real `SteadyClock` if both
/// @p impl and @p metrics are non-null; otherwise returns @p impl unchanged.
std::shared_ptr<oauth2_internal::Credentials> MakeMetricsCredentials(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    std::shared_ptr<DebugRequestMetrics> metrics);

/// Wraps @p impl in a `MetricsCredentials` using @p clock (or a real
/// `SteadyClock` if @p clock is null) if both @p impl and @p metrics are
/// non-null; otherwise returns @p impl unchanged.
std::shared_ptr<oauth2_internal::Credentials> MakeMetricsCredentials(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    std::shared_ptr<DebugRequestMetrics> metrics,
    std::shared_ptr<google::cloud::internal::SteadyClock> clock);

/// Sets `oauth2_internal::RefreshCredentialsDecoratorOption` on @p options to
/// wrap refreshing credentials in `MakeMetricsCredentials(..., metrics)` using
/// a real `SteadyClock` when @p metrics is non-null; otherwise returns
/// @p options unchanged.
Options WithAuthRefreshMetrics(Options options,
                               std::shared_ptr<DebugRequestMetrics> metrics);

/// Sets `oauth2_internal::RefreshCredentialsDecoratorOption` on @p options to
/// wrap refreshing credentials in `MakeMetricsCredentials(..., metrics, clock)`
/// when @p metrics is non-null; otherwise returns @p options unchanged.
Options WithAuthRefreshMetrics(
    Options options, std::shared_ptr<DebugRequestMetrics> metrics,
    std::shared_ptr<google::cloud::internal::SteadyClock> clock);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_CREDENTIALS_H

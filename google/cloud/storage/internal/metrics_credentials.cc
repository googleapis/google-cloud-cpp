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

#include "google/cloud/storage/internal/metrics_credentials.h"
#include "google/cloud/storage/internal/metrics_error_type.h"
#include "google/cloud/internal/oauth2_decorate_credentials.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

std::string_view AuthRefreshErrorType(Status const& status) {
  std::string const error_type = ComputeErrorType(status);
  if (error_type == "OK") return "OK";
  if (error_type == "CANCELLED") return "CANCELLED";
  if (error_type == "TIMEOUT") return "TIMEOUT";
  return "AUTHENTICATION_ERROR";
}

template <typename Fn>
auto RecordRefresh(std::shared_ptr<DebugRequestMetrics> const& metrics,
                   google::cloud::internal::SteadyClock& clock, Fn&& fn) {
  if (!metrics) return std::forward<Fn>(fn)();
  std::chrono::steady_clock::time_point const start = clock.Now();
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto result = std::forward<Fn>(fn)();
  std::chrono::steady_clock::duration const elapsed = clock.Now() - start;
  metrics->RecordAuthCredentialRefreshDuration(
      AuthRefreshErrorType(result.status()), elapsed, ctx);
  return result;
}

}  // namespace

MetricsCredentials::MetricsCredentials(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    std::shared_ptr<DebugRequestMetrics> metrics,
    std::shared_ptr<google::cloud::internal::SteadyClock> clock)
    : impl_(std::move(impl)),
      metrics_(std::move(metrics)),
      clock_(clock ? std::move(clock)
                   : std::make_shared<google::cloud::internal::SteadyClock>()) {
}

StatusOr<AccessToken> MetricsCredentials::GetToken(
    std::chrono::system_clock::time_point tp) {
  return RecordRefresh(metrics_, *clock_, [&] { return impl_->GetToken(tp); });
}

StatusOr<rest_internal::HttpHeader> MetricsCredentials::Authorization(
    std::chrono::system_clock::time_point tp) {
  return RecordRefresh(metrics_, *clock_,
                       [&] { return impl_->Authorization(tp); });
}

StatusOr<std::vector<std::uint8_t>> MetricsCredentials::SignBlob(
    std::optional<std::string> const& signing_service_account,
    std::string const& string_to_sign) const {
  return impl_->SignBlob(signing_service_account, string_to_sign);
}

std::string MetricsCredentials::AccountEmail() const {
  return impl_->AccountEmail();
}

std::string MetricsCredentials::KeyId() const { return impl_->KeyId(); }

StatusOr<std::string> MetricsCredentials::universe_domain() const {
  return impl_->universe_domain();
}

StatusOr<std::string> MetricsCredentials::universe_domain(
    Options const& options) const {
  return impl_->universe_domain(options);
}

StatusOr<std::string> MetricsCredentials::project_id() const {
  return impl_->project_id();
}

StatusOr<std::string> MetricsCredentials::project_id(
    Options const& options) const {
  return impl_->project_id(options);
}

StatusOr<rest_internal::HttpHeader> MetricsCredentials::AllowedLocations(
    std::chrono::system_clock::time_point tp, std::string_view endpoint) {
  return impl_->AllowedLocations(tp, endpoint);
}

oauth2_internal::Credentials::AllowedLocationsRequestType
MetricsCredentials::AllowedLocationsRequest() const {
  return impl_->AllowedLocationsRequest();
}

std::shared_ptr<oauth2_internal::Credentials> MakeMetricsCredentials(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    std::shared_ptr<DebugRequestMetrics> metrics) {
  return MakeMetricsCredentials(std::move(impl), std::move(metrics), nullptr);
}

std::shared_ptr<oauth2_internal::Credentials> MakeMetricsCredentials(
    std::shared_ptr<oauth2_internal::Credentials> impl,
    std::shared_ptr<DebugRequestMetrics> metrics,
    std::shared_ptr<google::cloud::internal::SteadyClock> clock) {
  if (!impl || !metrics) return impl;
  return std::make_shared<MetricsCredentials>(
      std::move(impl), std::move(metrics), std::move(clock));
}

Options WithAuthRefreshMetrics(Options options,
                               std::shared_ptr<DebugRequestMetrics> metrics) {
  return WithAuthRefreshMetrics(std::move(options), std::move(metrics),
                                nullptr);
}

Options WithAuthRefreshMetrics(
    Options options, std::shared_ptr<DebugRequestMetrics> metrics,
    std::shared_ptr<google::cloud::internal::SteadyClock> clock) {
  if (!metrics) return options;
  options.set<oauth2_internal::RefreshCredentialsDecoratorOption>(
      [metrics = std::move(metrics), clock = std::move(clock)](
          std::shared_ptr<oauth2_internal::Credentials> impl) {
        return MakeMetricsCredentials(std::move(impl), metrics, clock);
      });
  return options;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

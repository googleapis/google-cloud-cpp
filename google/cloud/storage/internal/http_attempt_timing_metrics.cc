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

#include "google/cloud/storage/internal/http_attempt_timing_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_constants.h"
#include "google/cloud/version.h"
#include "absl/strings/match.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/context.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

bool IsJsonApiPath(std::string_view trimmed_path) {
  return absl::StartsWith(trimmed_path, "storage/v1/") ||
         absl::StartsWith(trimmed_path, "upload/storage/v1/") ||
         absl::StartsWith(trimmed_path, "download/storage/v1/");
}

std::string_view PlaceholderForCollection(std::string_view collection) {
  if (collection == "b") return "{bucket}";
  if (collection == "o") return "{object}";
  if (collection == "acl" || collection == "defaultObjectAcl") {
    return "{entity}";
  }
  if (collection == "notificationConfigs") return "{notification}";
  if (collection == "hmacKeys") return "{accessId}";
  if (collection == "projects") return "{project}";
  if (collection == "folders" || collection == "managedFolders") {
    return "{folder}";
  }
  if (collection == "anywhereCaches") return "{anywhereCacheId}";
  if (collection == "operations") return "{operation}";
  return {};
}

bool IsKnownJsonLiteralSegment(std::string_view segment) {
  if (!PlaceholderForCollection(segment).empty()) return true;
  constexpr std::array<std::string_view, 17> kAllowed = {{
      "storage",
      "v1",
      "upload",
      "download",
      "iam",
      "testPermissions",
      "serviceAccount",
      "lockRetentionPolicy",
      "rewriteTo",
      "copyTo",
      "moveTo",
      "compose",
      "restore",
      "renameTo",
      "disable",
      "pause",
      "resume",
  }};
  return std::any_of(
      kAllowed.begin(), kAllowed.end(),
      [segment](std::string_view allowed) { return segment == allowed; });
}

// Normalizes a JSON API path (without leading '/') into a canonical
// leading-'/' template with bounded cardinality.
std::string NormalizeJsonPath(std::string_view trimmed_path) {
  // The longest GCS JSON API route (rewriteTo/copyTo) has 11 segments; cap
  // depth so caller-supplied upload session URLs cannot create unbounded
  // labels.
  constexpr std::size_t kMaxJsonPathSegments = 12;
  // Longest known literal segment (19 chars) plus leading '/'.
  constexpr std::size_t kMaxLiteralSegmentBytes = 20;
  std::string result;
  result.reserve((std::min)(trimmed_path.size() + 1,
                            kMaxJsonPathSegments * kMaxLiteralSegmentBytes));
  std::string_view pending_placeholder;
  std::size_t segments = 0;
  std::size_t pos = 0;
  while (pos < trimmed_path.size()) {
    std::size_t const end = trimmed_path.find('/', pos);
    std::string_view const segment = end == std::string_view::npos
                                         ? trimmed_path.substr(pos)
                                         : trimmed_path.substr(pos, end - pos);
    if (segment.empty()) {
      // Collapse consecutive slashes and reset pending placeholder so an empty
      // resource segment cannot shift subsequent segments out of phase.
      pending_placeholder = {};
    } else {
      if (segments == kMaxJsonPathSegments) return "/{other}";
      ++segments;
      result.push_back('/');
      if (!pending_placeholder.empty()) {
        result.append(pending_placeholder);
        pending_placeholder = {};
      } else if (IsKnownJsonLiteralSegment(segment)) {
        result.append(segment);
        pending_placeholder = PlaceholderForCollection(segment);
      } else {
        result.append("{segment}");
      }
    }
    if (end == std::string_view::npos) break;
    pos = end + 1;
  }
  return result;
}

bool IsVirtualHostedHost(std::string_view host) {
  std::size_t const colon = host.find(':');
  if (colon != std::string_view::npos) host = host.substr(0, colon);
  constexpr std::string_view kSuffix = ".storage.googleapis.com";
  return host.size() > kSuffix.size() &&
         absl::EndsWithIgnoreCase(host, kSuffix);
}

}  // namespace

std::string ComputeUrlTemplate(std::string_view path, std::string_view host) {
  std::size_t const sep = path.find_first_of("?#");
  if (sep != std::string_view::npos) path = path.substr(0, sep);

  // Handle full URLs (e.g. resumable upload session URLs passed to RestStub).
  // Only treat `://` as a scheme when it appears before the first `/`.
  std::size_t const scheme_end = path.find("://");
  if (scheme_end != std::string_view::npos && scheme_end < path.find('/')) {
    std::string_view const after_scheme = path.substr(scheme_end + 3);
    std::size_t const path_start = after_scheme.find('/');
    if (path_start == std::string_view::npos) return "/";
    if (host.empty()) host = after_scheme.substr(0, path_start);
    path = after_scheme.substr(path_start);
  }

  std::size_t const first = path.find_first_not_of('/');
  if (first == std::string_view::npos) return "/";
  std::string_view const trimmed = path.substr(first);

  if (IsVirtualHostedHost(host)) return "/{object}";
  if (IsJsonApiPath(trimmed)) return NormalizeJsonPath(trimmed);
  std::size_t const slash = trimmed.find('/');
  if (slash == std::string_view::npos ||
      trimmed.find_first_not_of('/', slash) == std::string_view::npos) {
    return "/{bucket}";
  }
  return "/{bucket}/{object}";
}

HttpAttemptTimingMetrics::HttpAttemptTimingMetrics(
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider,
    std::string server_address)
    : client_version_(SemanticVersionString()),
      server_address_(std::move(server_address)) {
  if (!provider) return;
  meter_ =
      provider->GetMeter(kStorageMeterName, google::cloud::version_string());
  if (!meter_) return;
  http_request_duration_ = meter_->CreateDoubleHistogram(
      ToNostd(kHttpRequestDurationMetric),
      "Duration of a single HTTP request attempt.", "s");
}

void HttpAttemptTimingMetrics::RecordHttpRequestDuration(
    HttpRequestDurationLabels const& labels,
    std::chrono::steady_clock::duration elapsed,
    opentelemetry::context::Context const& ctx) const {
  if (!http_request_duration_) return;
  auto const attrs = MakeStorageMetricAttributes(
      client_version_, server_address_, "http",
      MetricAttribute{"http.request.method", ToNostd(labels.request_method)},
      MetricAttribute{"url.template", ToNostd(labels.url_template)},
      MetricAttribute{"http.response.status_code", labels.http_status_code},
      MetricAttribute{"error.type", ToNostd(labels.error_type)},
      MetricAttribute{"network.path", ToNostd(labels.network_path)});
  http_request_duration_->Record(
      DurationToNonNegativeSeconds(elapsed),
      opentelemetry::common::MakeKeyValueIterableView(attrs), ctx);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

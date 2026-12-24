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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_HTTP_ATTEMPT_TIMING_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_HTTP_ATTEMPT_TIMING_METRICS_H

#include "google/cloud/storage/version.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Normalizes a Storage HTTP request path into a low-cardinality `url.template`
/// by replacing resource identifiers (bucket, object, entity, etc.) with
/// placeholders.
///
/// Supports JSON API paths (`/storage/v1/...`, `/upload/storage/v1/...`,
/// `/download/storage/v1/...`), full URLs (such as resumable upload session
/// URLs), XML virtual-hosted-style paths
/// (`<bucket>.storage.googleapis.com/<object>`), and XML path-style paths
/// (`/<bucket>/<object>`). JSON API paths exceeding 12 segments collapse to
/// `"/{other}"` to bound path depth and initial buffer allocation for arbitrary
/// upload session URLs.
std::string ComputeUrlTemplate(std::string_view path,
                               std::string_view host = "");

/// Labels for recording per-attempt HTTP request duration
/// (`http.client.request.duration`).
struct HttpRequestDurationLabels {
  std::string_view request_method;
  std::string_view url_template;
  std::int64_t http_status_code = 0;
  std::string_view error_type;
  std::string_view network_path;
};

/// Thread-safe recorder for the `http.client.request.duration` OpenTelemetry
/// Storage histogram.
/// When constructed with a null provider, all methods are no-ops.
class HttpAttemptTimingMetrics {
 public:
  HttpAttemptTimingMetrics(
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider,
      std::string server_address);

  /// Records the duration of a single HTTP request attempt (`elapsed` spans
  /// from request start until the response body finishes or closes, or until
  /// the request fails). Callers should leave `labels.http_status_code` as `0`
  /// when no HTTP response was received.
  void RecordHttpRequestDuration(
      HttpRequestDurationLabels const& labels,
      std::chrono::steady_clock::duration elapsed,
      opentelemetry::context::Context const& ctx) const;

 private:
  std::string client_version_;
  std::string server_address_;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter_;
  opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>
      http_request_duration_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_HTTP_ATTEMPT_TIMING_METRICS_H

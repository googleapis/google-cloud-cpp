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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_BUILTIN_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_BUILTIN_METRICS_H

#include "google/cloud/internal/clock.h"
#include "google/cloud/status.h"
#include "google/cloud/version.h"
#include <grpcpp/grpcpp.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

struct PreCallParams {
  SteadyClock::time_point attempt_start;
  bool first_attempt;
};

struct PostCallParams {
  SteadyClock::time_point attempt_end;
  Status attempt_status;
};

struct OnDoneParams {
  SteadyClock::time_point operation_end;
  Status operation_status;
};

/**
 * Service-agnostic base interface for built-in client-side metrics.
 *
 * Concrete service libraries (e.g., Bigtable, Spanner) subclass this interface
 * to record per-attempt and per-operation telemetry driven by
 * `OperationContext` lifecycle hooks.
 */
class Metric {
 public:
  using LatencyDuration = std::chrono::duration<double, std::milli>;

  virtual ~Metric() = 0;

  virtual void PreCall(opentelemetry::context::Context const&,
                       PreCallParams const&) {}
  virtual void PostCall(opentelemetry::context::Context const&,
                        grpc::ClientContext const&, PostCallParams const&) {}
  virtual void OnDone(opentelemetry::context::Context const&,
                      OnDoneParams const&) {}
};

/**
 * Composable helper for recording end-to-end operation latency histograms.
 *
 * `Record()` always emits durations in milliseconds
 * (`Metric::LatencyDuration`), so callers specifying a non-empty @p unit should
 * pass `"ms"`. Passing a null
 * @p provider (or one returning a null meter/histogram) produces a no-op
 * helper. `Record()` is also a no-op if `OnPreCall()` was never invoked with
 * `first_attempt == true`.
 */
class OperationLatencyHelper {
 public:
  OperationLatencyHelper(
      std::string_view instrumentation_scope,
      std::string_view instrumentation_scope_version,
      std::string_view metric_name, std::string_view description,
      std::string_view unit,
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider);

  void OnPreCall(PreCallParams const& p);

  template <typename Attributes>
  void Record(opentelemetry::context::Context const& context,
              OnDoneParams const& p, Attributes const& attributes) const {
    if (!histogram_ || !operation_start_.has_value()) return;
    Metric::LatencyDuration const elapsed =
        std::chrono::duration_cast<Metric::LatencyDuration>(p.operation_end -
                                                            *operation_start_);
    histogram_->Record(elapsed.count(), attributes, context);
  }

 private:
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
      histogram_;
  std::optional<SteadyClock::time_point> operation_start_;
};

/**
 * Composable helper for recording per-attempt latency histograms.
 *
 * `Record()` always emits durations in milliseconds
 * (`Metric::LatencyDuration`), so callers specifying a non-empty @p unit should
 * pass `"ms"`. Passing a null
 * @p provider (or one returning a null meter/histogram) produces a no-op
 * helper.
 */
class AttemptLatencyHelper {
 public:
  AttemptLatencyHelper(
      std::string_view instrumentation_scope,
      std::string_view instrumentation_scope_version,
      std::string_view metric_name, std::string_view description,
      std::string_view unit,
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider);

  void OnPreCall(PreCallParams const& p);

  template <typename Attributes>
  void Record(opentelemetry::context::Context const& context,
              PostCallParams const& p, Attributes const& attributes) const {
    if (!histogram_) return;
    Metric::LatencyDuration const elapsed =
        std::chrono::duration_cast<Metric::LatencyDuration>(p.attempt_end -
                                                            attempt_start_);
    histogram_->Record(elapsed.count(), attributes, context);
  }

 private:
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
      histogram_;
  SteadyClock::time_point attempt_start_;
};

/// Returns true if @p metadata contains at least one `"server-timing"` entry.
bool HasServerTimingInMetadata(
    std::multimap<grpc::string_ref, grpc::string_ref> const& metadata);

/// Returns true if @p client_context has a `"server-timing"` header in initial
/// or trailing server metadata.
bool HasServerTiming(grpc::ClientContext const& client_context);

/**
 * Extracts the `dur=<ms>` value for @p metric_name from `"server-timing"`
 * entries in @p metadata.
 *
 * Supports multiple `"server-timing"` headers, comma-separated entries, and
 * decimal durations; ignores malformed entries.
 */
std::optional<double> ParseServerTimingFromMetadata(
    std::multimap<grpc::string_ref, grpc::string_ref> const& metadata,
    std::string_view metric_name);

/**
 * Extracts the `dur=<ms>` value for @p metric_name from initial or trailing
 * `"server-timing"` metadata on @p client_context (preferring initial
 * metadata).
 */
std::optional<double> ParseServerTiming(
    grpc::ClientContext const& client_context, std::string_view metric_name);

/// Generates a random 16-character lowercase alphanumeric client identifier.
std::string GenerateClientUid();

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_BUILTIN_METRICS_H

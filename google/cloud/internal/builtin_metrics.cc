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

#include "google/cloud/internal/builtin_metrics.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/random.h"
#include "absl/strings/ascii.h"
#include "absl/strings/charconv.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include <opentelemetry/nostd/string_view.h>
#include <cmath>
#include <cstddef>
#include <system_error>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

opentelemetry::nostd::string_view ToOtelStringView(std::string_view sv) {
  return opentelemetry::nostd::string_view{sv.data(), sv.size()};
}

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
CreateLatencyHistogram(
    std::string_view instrumentation_scope,
    std::string_view instrumentation_scope_version,
    std::string_view metric_name, std::string_view description,
    std::string_view unit,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider) {
  return provider
      ->GetMeter(ToOtelStringView(instrumentation_scope),
                 ToOtelStringView(instrumentation_scope_version))
      ->CreateDoubleHistogram(ToOtelStringView(metric_name),
                              ToOtelStringView(description),
                              ToOtelStringView(unit));
}

}  // namespace

Metric::~Metric() = default;

OperationLatencyHelper::OperationLatencyHelper(
    std::string_view instrumentation_scope,
    std::string_view instrumentation_scope_version,
    std::string_view metric_name, std::string_view description,
    std::string_view unit,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : histogram_(CreateLatencyHistogram(
          instrumentation_scope, instrumentation_scope_version, metric_name,
          description, unit, provider)) {}

void OperationLatencyHelper::OnPreCall(PreCallParams const& p) {
  if (p.first_attempt) operation_start_ = p.attempt_start;
}

AttemptLatencyHelper::AttemptLatencyHelper(
    std::string_view instrumentation_scope,
    std::string_view instrumentation_scope_version,
    std::string_view metric_name, std::string_view description,
    std::string_view unit,
    opentelemetry::nostd::shared_ptr<
        opentelemetry::metrics::MeterProvider> const& provider)
    : histogram_(CreateLatencyHistogram(
          instrumentation_scope, instrumentation_scope_version, metric_name,
          description, unit, provider)) {}

void AttemptLatencyHelper::OnPreCall(PreCallParams const& p) {
  attempt_start_ = p.attempt_start;
}

bool HasServerTimingInMetadata(
    std::multimap<grpc::string_ref, grpc::string_ref> const& metadata) {
  return metadata.find("server-timing") != metadata.end();
}

bool HasServerTiming(grpc::ClientContext const& client_context) {
  return HasServerTimingInMetadata(client_context.GetServerInitialMetadata()) ||
         HasServerTimingInMetadata(client_context.GetServerTrailingMetadata());
}

std::optional<double> ParseServerTimingFromMetadata(
    std::multimap<grpc::string_ref, grpc::string_ref> const& metadata,
    std::string_view metric_name) {
  auto const [begin, end] = metadata.equal_range("server-timing");
  for (auto it = begin; it != end; ++it) {
    std::string_view const value{it->second.data(), it->second.length()};
    for (std::string_view entry : absl::StrSplit(value, ',')) {
      entry = absl::StripAsciiWhitespace(entry);
      std::vector<std::string_view> const parts = absl::StrSplit(entry, ';');
      if (parts.empty()) continue;
      if (absl::StripAsciiWhitespace(parts[0]) != metric_name) continue;
      for (std::size_t i = 1; i < parts.size(); ++i) {
        std::string_view param = absl::StripAsciiWhitespace(parts[i]);
        if (!absl::ConsumePrefix(&param, "dur=")) continue;
        double dur_value = 0.0;
        auto const result = absl::from_chars(
            param.data(), param.data() + param.size(), dur_value);
        if (result.ec == std::errc() &&
            result.ptr == param.data() + param.size() &&
            std::isfinite(dur_value) && dur_value >= 0.0) {
          return dur_value;
        }
      }
    }
  }
  return std::nullopt;
}

std::optional<double> ParseServerTiming(
    grpc::ClientContext const& client_context, std::string_view metric_name) {
  std::optional<double> const initial = ParseServerTimingFromMetadata(
      client_context.GetServerInitialMetadata(), metric_name);
  if (initial.has_value()) return initial;
  return ParseServerTimingFromMetadata(
      client_context.GetServerTrailingMetadata(), metric_name);
}

std::string GenerateClientUid() {
  DefaultPRNG gen = MakeDefaultPRNG();
  return Sample(gen, 16, "abcdefghijklmnopqrstuvwxyz0123456789");
}

bool ShouldEnableMetricsExport() {
  return !GetEnv("TEST_TMPDIR").has_value() ||
         GetEnv("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR").has_value();
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

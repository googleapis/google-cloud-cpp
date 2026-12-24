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
#include "google/cloud/internal/random.h"
#include "absl/strings/ascii.h"
#include "absl/strings/charconv.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include <opentelemetry/nostd/string_view.h>
#include <cmath>
#include <system_error>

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
  if (!provider) return {};
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter =
      provider->GetMeter(ToOtelStringView(instrumentation_scope),
                         ToOtelStringView(instrumentation_scope_version));
  if (!meter) return {};
  return meter->CreateDoubleHistogram(ToOtelStringView(metric_name),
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
      bool matched_name = false;
      bool first_part = true;
      for (std::string_view part : absl::StrSplit(entry, ';')) {
        part = absl::StripAsciiWhitespace(part);
        if (first_part) {
          first_part = false;
          if (part != metric_name) break;
          matched_name = true;
          continue;
        }
        if (!matched_name || !absl::ConsumePrefix(&part, "dur=")) continue;
        double dur_value = 0.0;
        auto const result =
            absl::from_chars(part.data(), part.data() + part.size(), dur_value);
        if (result.ec == std::errc() &&
            result.ptr == part.data() + part.size() &&
            std::isfinite(dur_value) && !std::signbit(dur_value)) {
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

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

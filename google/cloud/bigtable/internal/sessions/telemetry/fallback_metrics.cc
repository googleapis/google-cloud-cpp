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

#include "google/cloud/bigtable/internal/sessions/telemetry/fallback_metrics.h"
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "absl/container/flat_hash_map.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <cstdint>
#endif
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace telemetry {
namespace {

class NoOpPoolFallbackListener final : public PoolFallbackListener {
 public:
  void OnFallback(std::string_view, std::string_view,
                  ChannelFallbackReason) override {}
};

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
constexpr std::string_view kMetricNamePrefix =
    "bigtable.googleapis.com/internal/client/";
constexpr std::string_view kChannelFallbackCountName = "channel_fallback_count";
constexpr std::string_view kChannelFallbackCountDescription =
    "Number of fallback occurrences.";
constexpr std::string_view kChannelFallbackCountUnit = "1";

absl::flat_hash_map<std::string, std::string> MakeBaseAttributes(
    ChannelFallbackMetricConfig const& config) {
  absl::flat_hash_map<std::string, std::string> attrs;
  attrs.reserve(13);
  attrs["project_id"] = config.project_id;
  attrs["instance"] = config.instance_id;
  attrs["app_profile"] = config.app_profile_id;
  attrs["client_name"] = config.client_name;
  attrs["client_uid"] = config.client_uid;
  if (!config.client_project.empty()) {
    attrs["client_project"] = config.client_project;
  }
  attrs["region"] = config.region;
  attrs["cloud_platform"] = config.cloud_platform;
  attrs["host_id"] = config.host_id;
  if (!config.host_name.empty()) {
    attrs["host_name"] = config.host_name;
  }
  return attrs;
}

class OtelPoolFallbackListener final : public PoolFallbackListener {
 public:
  OtelPoolFallbackListener(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
          meter_provider,
      opentelemetry::nostd::unique_ptr<
          opentelemetry::metrics::Counter<std::uint64_t>>
          counter,
      absl::flat_hash_map<std::string, std::string> base_attributes)
      : meter_provider_(std::move(meter_provider)),
        counter_(std::move(counter)),
        base_attributes_(std::move(base_attributes)) {}

  ~OtelPoolFallbackListener() override {
    // Destroy the counter before releasing the owning MeterProvider.
    counter_.reset();
    meter_provider_.reset();
  }

  void OnFallback(std::string_view from, std::string_view to,
                  ChannelFallbackReason reason) override {
    absl::flat_hash_map<std::string, std::string> attrs = base_attributes_;
    attrs["from"] = std::string(from);
    attrs["to"] = std::string(to);
    attrs["reason"] = std::string(ChannelFallbackReasonToString(reason));
    counter_->Add(
        std::uint64_t{1},
        opentelemetry::common::KeyValueIterableView<decltype(attrs)>(attrs),
        opentelemetry::context::RuntimeContext::GetCurrent());
  }

 private:
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      meter_provider_;
  opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::Counter<std::uint64_t>>
      counter_;
  absl::flat_hash_map<std::string, std::string> base_attributes_;
};
#endif

}  // namespace

std::string_view ChannelFallbackReasonToString(ChannelFallbackReason reason) {
  switch (reason) {
    case ChannelFallbackReason::kErrorRate:
      return "ERROR_RATE";
    case ChannelFallbackReason::kFallbackDisable:
      return "FALLBACK_DISABLE";
  }
  return "UNKNOWN";
}

std::shared_ptr<PoolFallbackListener> MakeNoOpPoolFallbackListener() {
  return std::make_shared<NoOpPoolFallbackListener>();
}

std::shared_ptr<PoolFallbackListener> MakeChannelFallbackMetricListener(
    ChannelFallbackMetricConfig const& config) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      provider = GetMeterProvider(config.meter_provider);
  if (!provider) return MakeNoOpPoolFallbackListener();

  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter =
      provider->GetMeter("google-cloud-cpp-bigtable-sessions", "1.0.0");
  if (!meter) return MakeNoOpPoolFallbackListener();

  std::string instrument_name;
  if (!config.use_short_instrument_names) {
    instrument_name.append(kMetricNamePrefix);
  }
  instrument_name.append(kChannelFallbackCountName);

  opentelemetry::nostd::unique_ptr<
      opentelemetry::metrics::Counter<std::uint64_t>>
      counter = meter->CreateUInt64Counter(
          instrument_name,
          opentelemetry::nostd::string_view(
              kChannelFallbackCountDescription.data(),
              kChannelFallbackCountDescription.size()),
          opentelemetry::nostd::string_view(kChannelFallbackCountUnit.data(),
                                            kChannelFallbackCountUnit.size()));
  if (!counter) return MakeNoOpPoolFallbackListener();

  return std::make_shared<OtelPoolFallbackListener>(
      std::move(provider), std::move(counter), MakeBaseAttributes(config));
#else
  (void)config;
  return MakeNoOpPoolFallbackListener();
#endif
}

}  // namespace telemetry
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

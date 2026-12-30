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

#include "google/cloud/bigtable/internal/sessions/telemetry/session_tracer.h"
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "absl/container/flat_hash_map.h"
#include <opentelemetry/common/key_value_iterable_view.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/sync_instruments.h>
#endif
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace telemetry {

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
struct MeterProviderHolder {
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      provider;
};

std::shared_ptr<MeterProviderHolder> MakeMeterProviderHolder(
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
        provider) {
  if (!provider) return nullptr;
  auto holder = std::make_shared<MeterProviderHolder>();
  holder->provider = std::move(provider);
  return holder;
}

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
GetMeterProvider(std::shared_ptr<MeterProviderHolder> const& holder) {
  if (!holder) return nullptr;
  return holder->provider;
}
#else
struct MeterProviderHolder {};
#endif

namespace {

template <typename Attributes>
Attributes ApplySessionDefaults(Attributes attrs,
                                SessionTracerConfig const& config) {
  if (attrs.session_type.empty()) {
    attrs.session_type = config.session_type;
  }
  if (attrs.session_name.empty()) {
    attrs.session_name = config.session_name;
  }
  return attrs;
}

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
struct OtelState {
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      meter_provider;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
      open_latencies_histogram;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
      durations_histogram;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
      uptime_histogram;
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Histogram<double>>
      transport_latencies_histogram;
  absl::flat_hash_map<std::string, std::string> base_attributes;

  ~OtelState() {
    open_latencies_histogram.reset();
    durations_histogram.reset();
    uptime_histogram.reset();
    transport_latencies_histogram.reset();
    meter_provider.reset();
  }
};

absl::flat_hash_map<std::string, std::string> MakeBaseAttributes(
    SessionTracerConfig const& config) {
  absl::flat_hash_map<std::string, std::string> map;
  map.reserve(16);
  map["project_id"] = config.project_id;
  map["instance"] = config.instance_id;
  map["app_profile"] = config.app_profile_id;
  map["client_name"] = config.client_name;
  map["client_uid"] = config.client_uid;
  if (!config.client_project.empty()) {
    map["client_project"] = config.client_project;
  }
  map["region"] = config.region;
  map["cloud_platform"] = config.cloud_platform;
  map["host_id"] = config.host_id;
  if (!config.host_name.empty()) {
    map["host_name"] = config.host_name;
  }
  return map;
}

std::shared_ptr<OtelState const> MakeOtelState(
    SessionTracerConfig const& config) {
  if (!config.meter_provider || !config.meter_provider->provider) {
    return nullptr;
  }
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter =
      config.meter_provider->provider->GetMeter(
          "google-cloud-cpp-bigtable-sessions", "1.0.0");
  if (!meter) return nullptr;

  auto state = std::make_shared<OtelState>();
  state->meter_provider = config.meter_provider->provider;
  std::string const prefix = config.use_short_instrument_names
                                 ? ""
                                 : "bigtable.googleapis.com/internal/client/";
  state->open_latencies_histogram = opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::Histogram<double>>(meter->CreateDoubleHistogram(
      prefix + "session/open_latencies",
      "Time taken for a session to transition from Starting to Ready", "ms"));
  state->durations_histogram = opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::Histogram<double>>(meter->CreateDoubleHistogram(
      prefix + "session/durations",
      "Total lifetime duration of closed sessions", "ms"));
  state->uptime_histogram = opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::Histogram<double>>(meter->CreateDoubleHistogram(
      prefix + "session/uptime", "Active uptime of sessions", "ms"));
  state->transport_latencies_histogram = opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::Histogram<double>>(meter->CreateDoubleHistogram(
      prefix + "transport_latencies",
      "Wire transport latency (E2E wire minus server backend latency)", "ms"));
  state->base_attributes = MakeBaseAttributes(config);
  return state;
}
#endif

}  // namespace

struct SessionTracer::Impl {
  mutable std::mutex mu;
  SessionTracerConfig config;
  SessionTracerSnapshot snapshot;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  // Declared after `config` and reset first in `~Impl()` so histograms are
  // always destroyed before any `MeterProvider` held by `config`.
  std::shared_ptr<OtelState const> otel_state;

  ~Impl() { otel_state.reset(); }
#endif
};

SessionTracer::SessionTracer() : impl_(std::make_unique<Impl>()) {}

SessionTracer::SessionTracer(SessionTracerConfig config) : SessionTracer() {
  Configure(std::move(config));
}

SessionTracer::~SessionTracer() = default;

void SessionTracer::Configure(SessionTracerConfig config) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  std::shared_ptr<OtelState const> new_otel_state = MakeOtelState(config);
  std::shared_ptr<OtelState const> old_otel_state;
#endif
  SessionTracerConfig old_config;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
    old_otel_state = std::move(impl_->otel_state);
    impl_->otel_state = std::move(new_otel_state);
#endif
    old_config = std::move(impl_->config);
    impl_->config = std::move(config);
  }
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  // Reset old histograms before `old_config` releases the previous
  // `meter_provider`.
  old_otel_state.reset();
#endif
}

void SessionTracer::RecordSessionOpenLatencyMs(double ms) {
  RecordSessionOpenLatencyMs(ms, OpenLatencyAttributes{});
}

void SessionTracer::RecordSessionOpenLatencyMs(
    double ms, OpenLatencyAttributes const& attrs) {
  OpenLatencyAttributes resolved;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  std::shared_ptr<OtelState const> otel_state;
#endif
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    resolved = ApplySessionDefaults(attrs, impl_->config);
    ++impl_->snapshot.open_count;
    impl_->snapshot.last_open_latency_ms = ms;
    impl_->snapshot.last_open_attributes = resolved;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
    otel_state = impl_->otel_state;
#endif
  }
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  if (otel_state && otel_state->open_latencies_histogram) {
    absl::flat_hash_map<std::string, std::string> map =
        otel_state->base_attributes;
    map["transport_type"] = resolved.transport_type;
    map["status"] = resolved.status;
    map["session_type"] = resolved.session_type;
    map["afe_location"] = resolved.afe_location;
    map["session_name"] = resolved.session_name;
    otel_state->open_latencies_histogram->Record(
        ms, opentelemetry::common::KeyValueIterableView<decltype(map)>(map),
        opentelemetry::context::RuntimeContext::GetCurrent());
  }
#endif
}

void SessionTracer::RecordSessionDurationMs(double duration_ms) {
  RecordSessionDurationMs(duration_ms, DurationAttributes{});
}

void SessionTracer::RecordSessionDurationMs(double duration_ms,
                                            DurationAttributes const& attrs) {
  DurationAttributes resolved;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  std::shared_ptr<OtelState const> otel_state;
#endif
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    resolved = ApplySessionDefaults(attrs, impl_->config);
    ++impl_->snapshot.close_count;
    impl_->snapshot.last_duration_ms = duration_ms;
    impl_->snapshot.last_duration_attributes = resolved;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
    otel_state = impl_->otel_state;
#endif
  }
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  if (otel_state && otel_state->durations_histogram) {
    absl::flat_hash_map<std::string, std::string> map =
        otel_state->base_attributes;
    map["transport_type"] = resolved.transport_type;
    map["status"] = resolved.status;
    map["session_type"] = resolved.session_type;
    map["afe_location"] = resolved.afe_location;
    map["session_name"] = resolved.session_name;
    map["closing_reason"] = resolved.closing_reason;
    map["vrpcs"] = resolved.vrpcs;
    map["ready"] = resolved.ready;
    otel_state->durations_histogram->Record(
        duration_ms,
        opentelemetry::common::KeyValueIterableView<decltype(map)>(map),
        opentelemetry::context::RuntimeContext::GetCurrent());
  }
#endif
}

void SessionTracer::RecordSessionUptimeMs(double uptime_ms) {
  RecordSessionUptimeMs(uptime_ms, UptimeAttributes{});
}

void SessionTracer::RecordSessionUptimeMs(double uptime_ms,
                                          UptimeAttributes const& attrs) {
  UptimeAttributes resolved;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  std::shared_ptr<OtelState const> otel_state;
#endif
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    resolved = ApplySessionDefaults(attrs, impl_->config);
    ++impl_->snapshot.uptime_sample_count;
    impl_->snapshot.last_uptime_ms = uptime_ms;
    impl_->snapshot.last_uptime_attributes = resolved;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
    otel_state = impl_->otel_state;
#endif
  }
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  if (otel_state && otel_state->uptime_histogram) {
    absl::flat_hash_map<std::string, std::string> map =
        otel_state->base_attributes;
    map["transport_type"] = resolved.transport_type;
    map["session_type"] = resolved.session_type;
    map["ready"] = resolved.ready;
    map["afe_location"] = resolved.afe_location;
    map["session_name"] = resolved.session_name;
    otel_state->uptime_histogram->Record(
        uptime_ms,
        opentelemetry::common::KeyValueIterableView<decltype(map)>(map),
        opentelemetry::context::RuntimeContext::GetCurrent());
  }
#endif
}

void SessionTracer::RecordTransportLatencyMs(double transport_latency_ms) {
  RecordTransportLatencyMs(transport_latency_ms, TransportLatencyAttributes{});
}

void SessionTracer::RecordTransportLatencyMs(
    double transport_latency_ms, TransportLatencyAttributes const& attrs) {
  TransportLatencyAttributes resolved;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  std::shared_ptr<OtelState const> otel_state;
#endif
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    resolved = ApplySessionDefaults(attrs, impl_->config);
    ++impl_->snapshot.vrpc_count;
    impl_->snapshot.last_transport_latency_ms = transport_latency_ms;
    impl_->snapshot.last_transport_attributes = resolved;
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
    otel_state = impl_->otel_state;
#endif
  }
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  if (otel_state && otel_state->transport_latencies_histogram) {
    absl::flat_hash_map<std::string, std::string> map =
        otel_state->base_attributes;
    map["transport_type"] = resolved.transport_type;
    map["session_type"] = resolved.session_type;
    map["afe_location"] = resolved.afe_location;
    map["session_name"] = resolved.session_name;
    map["method"] = resolved.method;
    otel_state->transport_latencies_histogram->Record(
        transport_latency_ms,
        opentelemetry::common::KeyValueIterableView<decltype(map)>(map),
        opentelemetry::context::RuntimeContext::GetCurrent());
  }
#endif
}

std::uint64_t SessionTracer::open_count() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.open_count;
}

std::uint64_t SessionTracer::close_count() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.close_count;
}

std::uint64_t SessionTracer::uptime_sample_count() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.uptime_sample_count;
}

std::uint64_t SessionTracer::vrpc_count() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.vrpc_count;
}

double SessionTracer::last_open_latency_ms() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.last_open_latency_ms;
}

double SessionTracer::last_duration_ms() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.last_duration_ms;
}

double SessionTracer::last_uptime_ms() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.last_uptime_ms;
}

double SessionTracer::last_transport_latency_ms() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.last_transport_latency_ms;
}

OpenLatencyAttributes SessionTracer::last_open_attributes() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.last_open_attributes;
}

DurationAttributes SessionTracer::last_duration_attributes() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.last_duration_attributes;
}

UptimeAttributes SessionTracer::last_uptime_attributes() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.last_uptime_attributes;
}

TransportLatencyAttributes SessionTracer::last_transport_attributes() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot.last_transport_attributes;
}

SessionTracerSnapshot SessionTracer::snapshot() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->snapshot;
}

SessionTracerConfig SessionTracer::config() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->config;
}

}  // namespace telemetry
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

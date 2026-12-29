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

#include "google/cloud/bigtable/internal/sessions/pool/metrics_collector.h"
#include "google/cloud/bigtable/internal/sessions/logging_helper.h"
#include "google/cloud/status.h"
#include "absl/strings/str_cat.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {
constexpr std::chrono::nanoseconds kDefaultExportInterval =
    std::chrono::seconds(10);

double ToMs(std::chrono::nanoseconds d) {
  return std::chrono::duration<double, std::milli>(d).count();
}
}  // namespace

void LoggingMetricsExporter::Export(MetricsSnapshot const& snapshot) {
  std::string err_str;
  for (auto const& [code, count] : snapshot.error_counts) {
    absl::StrAppend(&err_str, " ", google::cloud::StatusCodeToString(code), ":",
                    count);
  }
  ::google::cloud::bigtable_internal::sessions::internal::LogVerbose(
      1, "MetricsExporter",
      absl::StrCat("Pool Metrics: active_sessions=", snapshot.active_sessions,
                   " pending_queue=", snapshot.pending_queue_size,
                   " active_calls=", snapshot.active_calls,
                   " peak_ewma_latency_ms=", ToMs(snapshot.peak_ewma_latency),
                   " success=", snapshot.success_count,
                   " server_cancelled=", snapshot.server_cancelled_count,
                   " queue_p50_ms=", ToMs(snapshot.queue_latency.p50),
                   " queue_p99_ms=", ToMs(snapshot.queue_latency.p99),
                   " stream_p50_ms=", ToMs(snapshot.stream_latency.p50),
                   " stream_p99_ms=", ToMs(snapshot.stream_latency.p99),
                   " errors=[", err_str, " ]"));
}

// === ReservoirSampler ===

MetricsCollector::ReservoirSampler::ReservoirSampler()
    : ReservoirSampler(kDefaultCapacity) {}

MetricsCollector::ReservoirSampler::ReservoirSampler(std::size_t max_samples)
    : max_samples_(max_samples),
      rng_(google::cloud::internal::MakeDefaultPRNG()) {
  samples_.reserve(max_samples_);
}

void MetricsCollector::ReservoirSampler::Add(std::chrono::nanoseconds sample) {
  if (max_samples_ == 0) return;
  std::chrono::nanoseconds const clamped =
      (std::max)(sample, std::chrono::nanoseconds(0));
  std::lock_guard<std::mutex> lock(mu_);
  if (total_samples_ < (std::numeric_limits<std::uint64_t>::max)()) {
    ++total_samples_;
  }
  if (samples_.size() < max_samples_) {
    samples_.push_back(clamped);
    return;
  }
  std::uniform_int_distribution<std::uint64_t> dist(0, total_samples_ - 1);
  std::uint64_t const idx = dist(rng_);
  if (idx < max_samples_) {
    samples_[static_cast<std::size_t>(idx)] = clamped;
  }
}

std::vector<std::chrono::nanoseconds>
MetricsCollector::ReservoirSampler::GetSortedSamples() const {
  std::vector<std::chrono::nanoseconds> sorted;
  {
    std::lock_guard<std::mutex> lock(mu_);
    sorted = samples_;
  }
  std::sort(sorted.begin(), sorted.end());
  return sorted;
}

std::vector<std::chrono::nanoseconds>
MetricsCollector::ReservoirSampler::TakeSortedSamples() {
  std::vector<std::chrono::nanoseconds> sorted;
  {
    std::lock_guard<std::mutex> lock(mu_);
    sorted = samples_;
    samples_.clear();
    total_samples_ = 0;
  }
  std::sort(sorted.begin(), sorted.end());
  return sorted;
}

void MetricsCollector::ReservoirSampler::Reset() {
  std::lock_guard<std::mutex> lock(mu_);
  samples_.clear();
  total_samples_ = 0;
}

// === MetricsCollector ===

std::shared_ptr<MetricsCollector> MetricsCollector::Create(
    ScheduleFn scheduler) {
  return Create(std::move(scheduler), kDefaultExportInterval);
}

std::shared_ptr<MetricsCollector> MetricsCollector::Create(
    ScheduleFn scheduler, std::chrono::nanoseconds export_interval) {
  return std::shared_ptr<MetricsCollector>(
      new MetricsCollector(std::move(scheduler), export_interval));
}

MetricsCollector::MetricsCollector(ScheduleFn scheduler,
                                   std::chrono::nanoseconds export_interval)
    : scheduler_(std::move(scheduler)), export_interval_(export_interval) {}

void MetricsCollector::AddExporter(std::unique_ptr<MetricsExporter> exporter) {
  if (!exporter) return;
  std::lock_guard<std::mutex> l(mutex_);
  exporters_.push_back(std::move(exporter));
}

void MetricsCollector::OnRequestStart() {
  global_latency_tracker_.OnRequestStart();
}

void MetricsCollector::OnRequestComplete(std::chrono::nanoseconds latency,
                                         google::cloud::Status const& status) {
  RecordRequestComplete(std::nullopt, latency, status, false);
}

void MetricsCollector::OnRequestComplete(std::chrono::nanoseconds latency,
                                         google::cloud::Status const& status,
                                         bool is_server_cancelled) {
  RecordRequestComplete(std::nullopt, latency, status, is_server_cancelled);
}

void MetricsCollector::OnRequestComplete(
    std::chrono::nanoseconds queue_latency,
    std::chrono::nanoseconds stream_latency,
    google::cloud::Status const& status) {
  RecordRequestComplete(queue_latency, stream_latency, status, false);
}

void MetricsCollector::OnRequestComplete(
    std::chrono::nanoseconds queue_latency,
    std::chrono::nanoseconds stream_latency,
    google::cloud::Status const& status, bool is_server_cancelled) {
  RecordRequestComplete(queue_latency, stream_latency, status,
                        is_server_cancelled);
}

void MetricsCollector::RecordRequestComplete(
    std::optional<std::chrono::nanoseconds> queue_latency,
    std::chrono::nanoseconds stream_latency,
    google::cloud::Status const& status, bool is_server_cancelled) {
  if (status.ok()) {
    global_latency_tracker_.OnRequestComplete(stream_latency);
    if (queue_latency.has_value()) {
      queue_latency_sampler_.Add(*queue_latency);
    }
    stream_latency_sampler_.Add(stream_latency);
    success_count_.fetch_add(1, std::memory_order_relaxed);
  } else {
    global_latency_tracker_.OnRequestFailed();
    auto const code_idx = static_cast<std::size_t>(status.code());
    if (code_idx < kNumStatusCodes) {
      error_counts_[code_idx].fetch_add(1, std::memory_order_relaxed);
    }
  }

  if (is_server_cancelled) {
    server_cancelled_count_.fetch_add(1, std::memory_order_relaxed);
  }
}

void MetricsCollector::OnSessionCreated() {
  active_sessions_.fetch_add(1, std::memory_order_relaxed);
}

void MetricsCollector::OnSessionClosed() {
  int cur = active_sessions_.load(std::memory_order_relaxed);
  while (cur > 0 && !active_sessions_.compare_exchange_weak(
                        cur, cur - 1, std::memory_order_relaxed)) {
  }
}

void MetricsCollector::SetPendingQueueSize(int size) {
  pending_queue_size_.store(size, std::memory_order_relaxed);
}

void MetricsCollector::SetActiveSessions(int count) {
  active_sessions_.store(count, std::memory_order_relaxed);
}

void MetricsCollector::SetActiveCalls(int count) {
  active_calls_.store(count, std::memory_order_relaxed);
}

void MetricsCollector::Start() {
  if (scheduler_ == nullptr ||
      export_interval_ <= std::chrono::nanoseconds(0)) {
    return;
  }
  std::uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> l(mutex_);
    if (running_) return;
    running_ = true;
    generation = ++generation_;
  }
  ScheduleNextExport(generation);
}

void MetricsCollector::Stop() {
  std::lock_guard<std::mutex> l(mutex_);
  running_ = false;
  ++generation_;
}

void MetricsCollector::ScheduleNextExport(std::uint64_t generation) {
  if (scheduler_ == nullptr ||
      export_interval_ <= std::chrono::nanoseconds(0)) {
    return;
  }
  scheduler_(export_interval_, [weak_self = weak_from_this(), generation]() {
    if (auto self = weak_self.lock()) {
      self->ExportMetrics(generation);
    }
  });
}

void MetricsCollector::ExportMetrics(std::uint64_t generation) {
  std::vector<MetricsExporter*> exporters_to_run;
  {
    std::lock_guard<std::mutex> l(mutex_);
    if (!running_ || generation != generation_) return;

    exporters_to_run.reserve(exporters_.size());
    for (std::unique_ptr<MetricsExporter> const& exporter : exporters_) {
      exporters_to_run.push_back(exporter.get());
    }
  }

  if (!exporters_to_run.empty()) {
    MetricsSnapshot snapshot;
    snapshot.active_sessions = active_sessions_.load(std::memory_order_relaxed);
    snapshot.pending_queue_size =
        pending_queue_size_.load(std::memory_order_relaxed);
    snapshot.active_calls = active_calls_.load(std::memory_order_relaxed);
    snapshot.peak_ewma_latency = global_latency_tracker_.GetCurrentEwma();
    snapshot.success_count = success_count_.load(std::memory_order_relaxed);
    snapshot.server_cancelled_count =
        server_cancelled_count_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kNumStatusCodes; ++i) {
      std::int64_t const count =
          error_counts_[i].load(std::memory_order_relaxed);
      if (count > 0) {
        snapshot.error_counts[static_cast<google::cloud::StatusCode>(i)] =
            count;
      }
    }

    snapshot.queue_latency =
        CalculatePercentiles(queue_latency_sampler_.TakeSortedSamples());
    snapshot.stream_latency =
        CalculatePercentiles(stream_latency_sampler_.TakeSortedSamples());

    for (MetricsExporter* exporter : exporters_to_run) {
      exporter->Export(snapshot);
    }
  }

  bool should_reschedule = false;
  {
    std::lock_guard<std::mutex> l(mutex_);
    should_reschedule = running_ && generation == generation_;
  }
  if (should_reschedule) {
    ScheduleNextExport(generation);
  }
}

LatencyPercentiles MetricsCollector::GetQueuePercentiles() const {
  return CalculatePercentiles(queue_latency_sampler_.GetSortedSamples());
}

LatencyPercentiles MetricsCollector::GetStreamPercentiles() const {
  return CalculatePercentiles(stream_latency_sampler_.GetSortedSamples());
}

LatencyPercentiles MetricsCollector::CalculatePercentiles(
    std::vector<std::chrono::nanoseconds> const& sorted) {
  LatencyPercentiles p;
  if (sorted.empty()) return p;

  auto get_perc = [&](double percentile) {
    auto const idx = static_cast<std::size_t>(
        std::round(percentile * static_cast<double>(sorted.size() - 1)));
    return sorted[(std::min)(idx, sorted.size() - 1)];
  };

  p.p50 = get_perc(0.50);
  p.p90 = get_perc(0.90);
  p.p99 = get_perc(0.99);
  p.p999 = get_perc(0.999);
  return p;
}

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

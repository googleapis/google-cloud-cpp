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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_METRICS_COLLECTOR_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_METRICS_COLLECTOR_H

#include "google/cloud/bigtable/internal/sessions/transport/peak_ewma_tracker.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/status.h"
#include "google/cloud/version.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {

/// Summary latency percentiles computed from sampled observations.
struct LatencyPercentiles {
  std::chrono::nanoseconds p50{0};
  std::chrono::nanoseconds p90{0};
  std::chrono::nanoseconds p99{0};
  std::chrono::nanoseconds p999{0};
};

/// Point-in-time snapshot of session pool gauges, counters, and latencies.
///
/// `active_sessions`, `pending_queue_size`, and `active_calls` are
/// instantaneous gauges, and `peak_ewma_latency` is an exponentially decaying
/// peak EWMA. `error_counts`, `success_count`, and `server_cancelled_count` are
/// cumulative over the lifetime of the collector. `queue_latency` and
/// `stream_latency` are windowed over samples recorded since the previous
/// export to at least one registered exporter (or since construction).
struct MetricsSnapshot {
  int active_sessions = 0;
  int pending_queue_size = 0;
  int active_calls = 0;
  std::chrono::nanoseconds peak_ewma_latency{0};
  std::map<google::cloud::StatusCode, std::int64_t> error_counts;
  std::int64_t success_count = 0;
  std::int64_t server_cancelled_count = 0;

  LatencyPercentiles queue_latency;
  LatencyPercentiles stream_latency;
};

/// Sink interface receiving periodic `MetricsSnapshot` exports.
///
/// `Export()` is invoked without holding `MetricsCollector`'s internal mutex.
/// Because `Stop()` does not wait for an in-flight export and a subsequent
/// `Start()` may trigger a new export before the prior one returns,
/// implementations must be thread-safe if `Start()`/`Stop()` can overlap with
/// scheduled exports.
class MetricsExporter {
 public:
  virtual ~MetricsExporter() = default;
  virtual void Export(MetricsSnapshot const& snapshot) = 0;
};

/// Default exporter that logs pool metrics at verbose debug level.
class LoggingMetricsExporter : public MetricsExporter {
 public:
  void Export(MetricsSnapshot const& snapshot) override;
};

/// Thread-safe metrics collector for session pools with periodic export.
///
/// Gauges and counters use relaxed atomics; latency tracking
/// (`PeakEwmaTracker` and `ReservoirSampler`) uses internal mutexes, with
/// sample sorting performed outside the lock. Instances must be constructed via
/// `Create()` so scheduled export callbacks can safely hold a `std::weak_ptr`.
class MetricsCollector : public std::enable_shared_from_this<MetricsCollector> {
 public:
  /// Fixed-capacity, thread-safe reservoir sampler for latency percentile
  /// tracking.
  class ReservoirSampler {
   public:
    ReservoirSampler();
    explicit ReservoirSampler(std::size_t max_samples);

    /// Adds a latency observation, clamping negative values to `0ns`.
    void Add(std::chrono::nanoseconds sample);

    /// Returns a sorted copy of the currently retained samples.
    std::vector<std::chrono::nanoseconds> GetSortedSamples() const;

    /// Atomically snapshots and clears the retained samples, returning them
    /// sorted while preserving the reserved buffer capacity.
    std::vector<std::chrono::nanoseconds> TakeSortedSamples();

    /// Clears all retained samples and resets the observation count.
    void Reset();

   private:
    static constexpr std::size_t kDefaultCapacity = 10000;

    std::size_t const max_samples_;
    mutable std::mutex mu_;
    std::vector<std::chrono::nanoseconds> samples_;
    std::uint64_t total_samples_{0};
    google::cloud::internal::DefaultPRNG rng_;
  };

  /// Callback used to schedule the next export after the given positive delay.
  ///
  /// Invoked without holding `MetricsCollector`'s internal mutex. Must be safe
  /// to call concurrently (across `Stop()`/`Start()` transitions), must invoke
  /// the callback asynchronously after the delay (or drop it on shutdown), and
  /// may receive a trailing call after `Stop()` (whose callback becomes a
  /// no-op).
  using ScheduleFn =
      std::function<void(std::chrono::nanoseconds, std::function<void()>)>;

  /// Creates a collector with the default 10-second export interval.
  /// If `scheduler` is null, periodic exports are disabled.
  static std::shared_ptr<MetricsCollector> Create(ScheduleFn scheduler);

  /// Creates a collector with the given `export_interval`.
  /// If `scheduler` is null or `export_interval <= 0`, periodic exports are
  /// disabled (`Start()` is a no-op).
  static std::shared_ptr<MetricsCollector> Create(
      ScheduleFn scheduler, std::chrono::nanoseconds export_interval);

  ~MetricsCollector() = default;

  void AddExporter(std::unique_ptr<MetricsExporter> exporter);

  /// Forwards a request start to the internal `PeakEwmaTracker` to keep its
  /// in-flight counter balanced with `OnRequestComplete()`. Does not update the
  /// exported `active_calls` gauge (use `SetActiveCalls()`), and
  /// `MetricsCollector` currently only reads
  /// `PeakEwmaTracker::GetCurrentEwma()`.
  void OnRequestStart();

  /// Records completion of a request without a queue-latency observation (does
  /// not add a sample to `queue_latency`).
  void OnRequestComplete(std::chrono::nanoseconds latency,
                         google::cloud::Status const& status);
  void OnRequestComplete(std::chrono::nanoseconds latency,
                         google::cloud::Status const& status,
                         bool is_server_cancelled);

  /// Records completion of a request with separate queue and stream latencies.
  void OnRequestComplete(std::chrono::nanoseconds queue_latency,
                         std::chrono::nanoseconds stream_latency,
                         google::cloud::Status const& status);
  void OnRequestComplete(std::chrono::nanoseconds queue_latency,
                         std::chrono::nanoseconds stream_latency,
                         google::cloud::Status const& status,
                         bool is_server_cancelled);
  void OnSessionCreated();
  /// Decrements `active_sessions`, clamping at `0`.
  void OnSessionClosed();

  // Setters for gauge metrics
  void SetPendingQueueSize(int size);
  void SetActiveSessions(int count);
  void SetActiveCalls(int count);

  /// Starts periodic exports if not already running and both a non-null
  /// scheduler and a positive `export_interval` were configured.
  void Start();

  /// Stops future periodic exports and invalidates previously scheduled
  /// callbacks. Does not wait for an in-flight `MetricsExporter::Export()` call
  /// to finish; a concurrent `ExportMetrics()` may still issue one trailing
  /// `ScheduleFn` call whose callback will be ignored.
  void Stop();

  /// Returns latency percentiles for the current export window without
  /// resetting the underlying sampler.
  LatencyPercentiles GetQueuePercentiles() const;
  LatencyPercentiles GetStreamPercentiles() const;

 private:
  static constexpr std::size_t kDefaultMaxSamples = 50000;
  static constexpr std::size_t kNumStatusCodes =
      static_cast<std::size_t>(google::cloud::StatusCode::kUnauthenticated) + 1;

  MetricsCollector(ScheduleFn scheduler,
                   std::chrono::nanoseconds export_interval);

  void RecordRequestComplete(
      std::optional<std::chrono::nanoseconds> queue_latency,
      std::chrono::nanoseconds stream_latency,
      google::cloud::Status const& status, bool is_server_cancelled);

  void ExportMetrics(std::uint64_t generation);
  void ScheduleNextExport(std::uint64_t generation);
  static LatencyPercentiles CalculatePercentiles(
      std::vector<std::chrono::nanoseconds> const& sorted);

  ScheduleFn scheduler_;
  std::chrono::nanoseconds export_interval_;

  std::mutex mutex_;
  bool running_ = false;
  std::uint64_t generation_{0};

  std::vector<std::unique_ptr<MetricsExporter>> exporters_;

  // Metrics data (lock-free gauges)
  std::atomic<int> active_sessions_{0};
  std::atomic<int> pending_queue_size_{0};
  std::atomic<int> active_calls_{0};

  PeakEwmaTracker global_latency_tracker_;
  ReservoirSampler queue_latency_sampler_{kDefaultMaxSamples};
  ReservoirSampler stream_latency_sampler_{kDefaultMaxSamples};

  std::array<std::atomic<std::int64_t>, kNumStatusCodes> error_counts_{};
  std::atomic<std::int64_t> success_count_{0};
  std::atomic<std::int64_t> server_cancelled_count_{0};
};

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_METRICS_COLLECTOR_H

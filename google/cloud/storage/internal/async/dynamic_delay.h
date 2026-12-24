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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_DYNAMIC_DELAY_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_DYNAMIC_DELAY_H

#include "google/cloud/version.h"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Dynamically tracks a configurable target latency percentile using
 * Multiplicative Increase / Multiplicative Decrease (MIMD).
 *
 * Precomputes `increase_factor` and `decrease_factor` from `target_percentile`
 * (`p` in `(0.0, 1.0)`) such that:
 * `(increase_factor ^ (1 - p)) * (decrease_factor ^ p) = 1`.
 *
 * - On an observed latency sample `latency`:
 *   if `latency > value`, increases `value`; otherwise decreases `value`.
 * - On a stall timeout or slow-chunk near-miss, `IncreaseIfAtGeneration()`
 *   raises `value` at most once per correlated burst using a monotonic
 *   `increase_generation` that advances only on increases (never on decreases).
 *
 * `Value()` and `GetSnapshot()` reads are O(1) and lock-free.
 */
class DynamicDelay {
 public:
  using Rep = std::chrono::milliseconds::rep;

  /// Consistent snapshot of the raw adaptive delay and its increase generation,
  /// used for burst-coalesced `IncreaseIfAtGeneration()`.
  struct Snapshot {
    std::chrono::milliseconds delay{0};
    std::uint64_t increase_generation = 0;
  };

  static constexpr double kDefaultTargetPercentile = 0.99;
  static constexpr std::chrono::milliseconds kDefaultMaxDelay =
      std::chrono::seconds(120);
  // Hard upper bound preventing signed integer / floating-point overflow when
  // callers pass extreme durations (e.g. `std::chrono::milliseconds::max()`),
  // while still permitting explicit `max_delay` / `min_delay` above 120s.
  static constexpr std::chrono::milliseconds kHardMaxDelay =
      std::chrono::hours(1);

  /**
   * Creates a `DynamicDelay` initialized at the clamped @p min_delay.
   *
   * - @p min_delay is clamped to `[1ms, kHardMaxDelay]` (so `<= 0ms` becomes
   *   `1ms`, unlike `OpenStream` where `<= 0ms` disables timeouts).
   * - @p max_delay is clamped to `[min_delay, kHardMaxDelay]`.
   * - @p target_percentile must be finite and strictly in `(0.0, 1.0)`; invalid
   *   values fall back to `kDefaultTargetPercentile` (`0.99`).
   */
  DynamicDelay(std::chrono::milliseconds min_delay,
               std::chrono::milliseconds max_delay, double target_percentile);

  /// Constructs a `DynamicDelay` using `kDefaultTargetPercentile`.
  DynamicDelay(std::chrono::milliseconds min_delay,
               std::chrono::milliseconds max_delay);

  DynamicDelay(DynamicDelay const&) = delete;
  DynamicDelay& operator=(DynamicDelay const&) = delete;

  /// Lock-free O(1) read of the current adaptive delay.
  std::chrono::milliseconds Value() const {
    return Unpack(packed_state_.load(std::memory_order_relaxed)).delay;
  }

  /// Lock-free O(1) read respecting a per-call floor override (clamped to
  /// `kHardMaxDelay`).
  std::chrono::milliseconds Value(std::chrono::milliseconds min_override) const;

  /// Lock-free O(1) snapshot of the current raw adaptive delay and increase
  /// generation.
  Snapshot GetSnapshot() const {
    return Unpack(packed_state_.load(std::memory_order_relaxed));
  }

  /// Unconditionally steps the adaptive delay upward by one multiplicative
  /// factor and advances `increase_generation`.
  void Increase();

  /**
   * Increases the adaptive delay only if `increase_generation` still matches
   * @p expected_generation.
   *
   * Because `increase_generation` advances only on increases (never on
   * decreases), correlated stalls or near-misses armed against the same
   * generation coalesce into a single multiplicative step—at any delay
   * granularity (`1ms`–`1h`) and regardless of per-call floor overrides—while
   * unrelated fast samples arriving concurrently never suppress a stall step.
   */
  void IncreaseIfAtGeneration(std::uint64_t expected_generation);

  /// Updates the adaptive delay from an observed latency sample.
  void Update(std::chrono::nanoseconds latency);

  double target_percentile() const { return target_percentile_; }
  std::chrono::milliseconds min_delay() const { return min_delay_; }
  std::chrono::milliseconds max_delay() const { return max_delay_; }

 private:
  // Pack `(increase_generation << kDelayBits) | delay_ms` into one atomic
  // uint64_t so both `Value()` and `GetSnapshot()` are lock-free.
  static constexpr unsigned kDelayBits = 22;
  static constexpr std::uint64_t kDelayMask =
      (std::uint64_t{1} << kDelayBits) - 1;
  static_assert(static_cast<std::uint64_t>(kHardMaxDelay.count()) <= kDelayMask,
                "kHardMaxDelay must fit in kDelayBits");

  static std::uint64_t Pack(std::uint64_t generation, Rep delay_ms) {
    return (generation << kDelayBits) |
           (static_cast<std::uint64_t>(delay_ms) & kDelayMask);
  }
  static Snapshot Unpack(std::uint64_t packed) {
    return Snapshot{
        std::chrono::milliseconds(static_cast<Rep>(packed & kDelayMask)),
        packed >> kDelayBits};
  }

  static std::chrono::milliseconds ClampDelay(std::chrono::milliseconds d);
  static double SanitizeTargetPercentile(double target_percentile);
  static double ComputeIncreaseFactor();
  static double ComputeDecreaseFactor(double increase_factor,
                                      double target_percentile);

  void IncreaseLocked();
  void DecreaseLocked();
  void PublishLocked();

  std::chrono::milliseconds const min_delay_;
  std::chrono::milliseconds const max_delay_;
  double const min_delay_ns_;
  double const max_delay_ns_;
  double const target_percentile_;
  double const increase_factor_;
  double const decrease_factor_;

  mutable std::mutex mu_;
  double value_ns_;
  std::uint64_t increase_generation_ = 0;
  std::atomic<std::uint64_t> packed_state_;
  std::atomic<bool> at_min_delay_{true};
};

/**
 * Manages per-bucket `DynamicDelay` instances on an `AsyncConnectionImpl`, so
 * slow objects or latency spikes in one bucket do not distort stall thresholds
 * for other buckets.
 *
 * Tracks up to `kMaxTrackedBuckets` distinct buckets without eviction. Any
 * additional buckets beyond that cap share a single bounded `overflow_delay_`
 * instance, capping memory growth in multi-tenant clients.
 */
class BucketDelayManager {
 public:
  static constexpr std::size_t kMaxTrackedBuckets = 1024;

  BucketDelayManager(std::chrono::milliseconds min_delay,
                     std::chrono::milliseconds max_delay,
                     double target_percentile);

  BucketDelayManager(BucketDelayManager const&) = delete;
  BucketDelayManager& operator=(BucketDelayManager const&) = delete;

  /// Returns (creating if needed) the `DynamicDelay` for @p bucket.
  /// Intended to be called once at `ObjectDescriptor` open time.
  std::shared_ptr<DynamicDelay> GetDelay(std::string const& bucket);

  double target_percentile() const {
    return overflow_delay_->target_percentile();
  }

  std::chrono::milliseconds max_delay() const {
    return overflow_delay_->max_delay();
  }

  std::size_t TrackedBucketCount() const;

 private:
  std::chrono::milliseconds const min_delay_;
  std::chrono::milliseconds const max_delay_;
  double const target_percentile_;
  std::shared_ptr<DynamicDelay> overflow_delay_;

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::shared_ptr<DynamicDelay>> delays_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_DYNAMIC_DELAY_H

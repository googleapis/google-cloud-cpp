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

#include "google/cloud/bigtable/internal/sessions/transport/peak_ewma_tracker.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <ratio>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

// Floor applied when scoring an uninitialized, near-zero, or long-idle tracker
// so asymptotic decay neither collapses the (active_requests + 1) weighting nor
// jumps discontinuously when double underflows to 0.0.
constexpr double kMinScoreEwmaNs = 1e6;  // 1 ms

double ElapsedNanos(PeakEwmaTracker::TimePoint later,
                    PeakEwmaTracker::TimePoint earlier) {
  if (later <= earlier) return 0.0;
  std::chrono::duration<double, std::nano> const later_ns =
      later.time_since_epoch();
  std::chrono::duration<double, std::nano> const earlier_ns =
      earlier.time_since_epoch();
  return (later_ns - earlier_ns).count();
}

double DecayFactor(double dt_ns, std::int64_t decay_time_ns) {
  if (dt_ns <= 0.0 || decay_time_ns <= 0) return 1.0;
  return std::exp(-dt_ns / static_cast<double>(decay_time_ns));
}

}  // namespace

PeakEwmaTracker::PeakEwmaTracker() : PeakEwmaTracker(std::chrono::seconds(1)) {}

PeakEwmaTracker::PeakEwmaTracker(std::chrono::nanoseconds decay_time)
    : decay_time_ns_(decay_time.count()) {}

void PeakEwmaTracker::SetDecayTime(std::chrono::nanoseconds decay_time) {
  std::lock_guard<std::mutex> lock(mu_);
  decay_time_ns_ = decay_time.count();
}

void PeakEwmaTracker::OnRequestStart() {
  active_requests_.fetch_add(1, std::memory_order_relaxed);
}

void PeakEwmaTracker::DecrementActiveRequests() {
  int cur = active_requests_.load(std::memory_order_relaxed);
  while (cur > 0 && !active_requests_.compare_exchange_weak(
                        cur, cur - 1, std::memory_order_relaxed)) {
  }
}

void PeakEwmaTracker::OnRequestFailed() { DecrementActiveRequests(); }

void PeakEwmaTracker::OnRequestComplete(std::chrono::nanoseconds latency) {
  OnRequestComplete(latency, Clock::now());
}

void PeakEwmaTracker::OnRequestComplete(std::chrono::nanoseconds latency,
                                        TimePoint now) {
  DecrementActiveRequests();

  double const lat_ns = (std::max)(0.0, static_cast<double>(latency.count()));

  std::lock_guard<std::mutex> lock(mu_);
  if (!last_update_time_.has_value()) {
    ewma_ns_ = lat_ns;
    last_update_time_ = now;
    return;
  }
  if (now > *last_update_time_) {
    if (lat_ns > ewma_ns_) {
      ewma_ns_ = lat_ns;
    } else {
      double const w =
          DecayFactor(ElapsedNanos(now, *last_update_time_), decay_time_ns_);
      ewma_ns_ = ewma_ns_ * w + lat_ns * (1.0 - w);
    }
    last_update_time_ = now;
    return;
  }
  double const w =
      DecayFactor(ElapsedNanos(*last_update_time_, now), decay_time_ns_);
  ewma_ns_ = (std::max)(ewma_ns_, lat_ns * w);
}

double PeakEwmaTracker::GetDecayedEwmaNsLocked(TimePoint now) const {
  if (!last_update_time_.has_value() || ewma_ns_ <= 0.0) return 0.0;
  double const w =
      DecayFactor(ElapsedNanos(now, *last_update_time_), decay_time_ns_);
  return ewma_ns_ * w;
}

std::chrono::nanoseconds PeakEwmaTracker::GetCurrentEwma() const {
  return GetCurrentEwma(Clock::now());
}

std::chrono::nanoseconds PeakEwmaTracker::GetCurrentEwma(TimePoint now) const {
  std::lock_guard<std::mutex> lock(mu_);
  return std::chrono::nanoseconds(
      static_cast<std::int64_t>(std::llround(GetDecayedEwmaNsLocked(now))));
}

double PeakEwmaTracker::GetScore() const { return GetScore(Clock::now()); }

double PeakEwmaTracker::GetScore(TimePoint now) const {
  double ewma_ns = 0.0;
  {
    std::lock_guard<std::mutex> lock(mu_);
    ewma_ns = GetDecayedEwmaNsLocked(now);
  }
  ewma_ns = (std::max)(ewma_ns, kMinScoreEwmaNs);
  int const active =
      (std::max)(0, active_requests_.load(std::memory_order_relaxed));
  return ewma_ns * (active + 1);
}

int PeakEwmaTracker::active_requests() const {
  return (std::max)(0, active_requests_.load(std::memory_order_relaxed));
}

void PeakEwmaTracker::Reset() {
  std::lock_guard<std::mutex> lock(mu_);
  ewma_ns_ = 0.0;
  last_update_time_.reset();
  active_requests_.store(0, std::memory_order_relaxed);
}

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

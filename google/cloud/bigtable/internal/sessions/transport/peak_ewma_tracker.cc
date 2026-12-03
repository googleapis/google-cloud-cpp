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

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {

std::int64_t PeakEwmaTracker::ToNanos(TimePoint tp) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             tp.time_since_epoch())
      .count();
}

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

void PeakEwmaTracker::OnRequestFailed() {
  int cur = active_requests_.load(std::memory_order_relaxed);
  while (cur > 0 && !active_requests_.compare_exchange_weak(
                        cur, cur - 1, std::memory_order_relaxed)) {
  }
}

void PeakEwmaTracker::OnRequestComplete(std::chrono::nanoseconds latency) {
  OnRequestComplete(latency, Clock::now());
}

void PeakEwmaTracker::OnRequestComplete(std::chrono::nanoseconds latency,
                                        TimePoint now) {
  OnRequestFailed();

  double const lat_ns = (std::max)(0.0, static_cast<double>(latency.count()));
  std::int64_t const now_ns = ToNanos(now);

  std::lock_guard<std::mutex> lock(mu_);
  if (ewma_ns_ <= 0.0) {
    ewma_ns_ = lat_ns;
    last_update_time_ns_ = now_ns;
    return;
  }
  if (now_ns > last_update_time_ns_) {
    double const decayed_ns = GetDecayedEwmaNsLocked(now);
    ewma_ns_ = (std::max)(decayed_ns, lat_ns);
    last_update_time_ns_ = now_ns;
  } else {
    std::int64_t const dt_ns = last_update_time_ns_ - now_ns;
    double decayed_lat_ns = lat_ns;
    if (dt_ns > 0 && decay_time_ns_ > 0) {
      double const exponent =
          -static_cast<double>(dt_ns) / static_cast<double>(decay_time_ns_);
      decayed_lat_ns = lat_ns * std::exp(exponent);
    }
    ewma_ns_ = (std::max)(ewma_ns_, decayed_lat_ns);
  }
}

double PeakEwmaTracker::GetDecayedEwmaNsLocked(TimePoint now) const {
  if (ewma_ns_ <= 0.0) return 0.0;
  std::int64_t const now_ns = ToNanos(now);
  std::int64_t const dt_ns = now_ns - last_update_time_ns_;
  if (dt_ns <= 0 || decay_time_ns_ <= 0) return ewma_ns_;
  double const exponent =
      -static_cast<double>(dt_ns) / static_cast<double>(decay_time_ns_);
  return ewma_ns_ * std::exp(exponent);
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
  if (ewma_ns == 0.0) {
    ewma_ns = static_cast<double>(
        std::chrono::nanoseconds(std::chrono::milliseconds(1)).count());
  }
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
  last_update_time_ns_ = 0;
  active_requests_.store(0, std::memory_order_release);
}

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

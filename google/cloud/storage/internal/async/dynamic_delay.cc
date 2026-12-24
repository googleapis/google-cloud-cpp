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

#include "google/cloud/storage/internal/async/dynamic_delay.h"
#include <algorithm>
#include <cmath>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

// Number of consecutive multiplicative increases required to double the delay,
// matching `google-cloud-go`'s `dynamicDelay`.
double constexpr kIncreaseStepsToDouble = 15.0;

}  // namespace

DynamicDelay::DynamicDelay(std::chrono::milliseconds min_delay,
                           std::chrono::milliseconds max_delay,
                           double target_percentile)
    : min_delay_(ClampDelay(min_delay)),
      max_delay_((std::max)(min_delay_, ClampDelay(max_delay))),
      min_delay_ns_(static_cast<double>(min_delay_.count()) * 1e6),
      max_delay_ns_(static_cast<double>(max_delay_.count()) * 1e6),
      target_percentile_(SanitizeTargetPercentile(target_percentile)),
      increase_factor_(ComputeIncreaseFactor()),
      decrease_factor_(
          ComputeDecreaseFactor(increase_factor_, target_percentile_)),
      value_ns_(min_delay_ns_),
      packed_state_(Pack(0, min_delay_.count())) {}

DynamicDelay::DynamicDelay(std::chrono::milliseconds min_delay,
                           std::chrono::milliseconds max_delay)
    : DynamicDelay(min_delay, max_delay, kDefaultTargetPercentile) {}

std::chrono::milliseconds DynamicDelay::Value(
    std::chrono::milliseconds min_override) const {
  using ms = std::chrono::milliseconds;
  ms const clamped = (std::clamp)(min_override, ms(0), kHardMaxDelay);
  return (std::max)(clamped, Value());
}

void DynamicDelay::Increase() {
  std::lock_guard<std::mutex> lk(mu_);
  IncreaseLocked();
}

void DynamicDelay::IncreaseIfAtGeneration(std::uint64_t expected_generation) {
  std::lock_guard<std::mutex> lk(mu_);
  if (increase_generation_ == expected_generation) IncreaseLocked();
}

void DynamicDelay::Update(std::chrono::nanoseconds latency) {
  if (latency < std::chrono::nanoseconds::zero()) return;
  auto const sample_ns = static_cast<double>(latency.count());
  // Fast path: in steady-state healthy traffic `value_ns_` sits at
  // `min_delay_ns_` and fast samples are no-ops, so skip acquiring `mu_`.
  if (sample_ns <= min_delay_ns_ &&
      at_min_delay_.load(std::memory_order_relaxed)) {
    return;
  }
  std::lock_guard<std::mutex> lk(mu_);
  if (sample_ns > value_ns_) {
    IncreaseLocked();
  } else {
    DecreaseLocked();
  }
}

std::chrono::milliseconds DynamicDelay::ClampDelay(
    std::chrono::milliseconds d) {
  if (d < std::chrono::milliseconds(1)) return std::chrono::milliseconds(1);
  if (d > kHardMaxDelay) return kHardMaxDelay;
  return d;
}

double DynamicDelay::SanitizeTargetPercentile(double target_percentile) {
  if (!std::isfinite(target_percentile) || target_percentile <= 0.0 ||
      target_percentile >= 1.0) {
    return kDefaultTargetPercentile;
  }
  return target_percentile;
}

double DynamicDelay::ComputeIncreaseFactor() {
  return std::exp(std::log(2.0) / kIncreaseStepsToDouble);
}

double DynamicDelay::ComputeDecreaseFactor(double increase_factor,
                                           double target_percentile) {
  // Clamp strictly below 1.0 (while preserving exact equilibrium up to P99.9+
  // where exp(-ln(increase_factor) * (1 - p) / p) ~= 0.999954).
  double const factor = std::exp(-std::log(increase_factor) *
                                 (1.0 - target_percentile) / target_percentile);
  return (std::min)(0.999999, factor);
}

void DynamicDelay::IncreaseLocked() {
  value_ns_ = (std::min)(max_delay_ns_, value_ns_ * increase_factor_);
  ++increase_generation_;
  at_min_delay_.store(value_ns_ <= min_delay_ns_, std::memory_order_relaxed);
  PublishLocked();
}

void DynamicDelay::DecreaseLocked() {
  value_ns_ = (std::max)(min_delay_ns_, value_ns_ * decrease_factor_);
  at_min_delay_.store(value_ns_ <= min_delay_ns_, std::memory_order_relaxed);
  PublishLocked();
}

void DynamicDelay::PublishLocked() {
  auto const rounded_ms = static_cast<Rep>(std::llround(value_ns_ / 1000000.0));
  Rep const clamped_ms =
      (std::clamp)(rounded_ms, min_delay_.count(), max_delay_.count());
  std::uint64_t const next_packed = Pack(increase_generation_, clamped_ms);
  if (next_packed != packed_state_.load(std::memory_order_relaxed)) {
    packed_state_.store(next_packed, std::memory_order_relaxed);
  }
}

BucketDelayManager::BucketDelayManager(std::chrono::milliseconds min_delay,
                                       std::chrono::milliseconds max_delay,
                                       double target_percentile)
    : min_delay_(min_delay),
      max_delay_(max_delay),
      target_percentile_(target_percentile),
      overflow_delay_(std::make_shared<DynamicDelay>(min_delay_, max_delay_,
                                                     target_percentile_)) {}

std::shared_ptr<DynamicDelay> BucketDelayManager::GetDelay(
    std::string const& bucket) {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = delays_.find(bucket);
  if (it != delays_.end()) return it->second;
  if (delays_.size() >= kMaxTrackedBuckets) return overflow_delay_;
  auto delay = std::make_shared<DynamicDelay>(min_delay_, max_delay_,
                                              target_percentile_);
  delays_.emplace(bucket, delay);
  return delay;
}

std::size_t BucketDelayManager::TrackedBucketCount() const {
  std::lock_guard<std::mutex> lk(mu_);
  return delays_.size();
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

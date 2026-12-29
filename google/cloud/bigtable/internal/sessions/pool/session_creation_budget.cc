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

#include "google/cloud/bigtable/internal/sessions/pool/session_creation_budget.h"
#include <google/protobuf/duration.pb.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

// Cap penalty duration to prevent int64 nanosecond overflow when converting
// server-supplied protobuf durations or adding to steady_clock timestamps.
constexpr std::chrono::nanoseconds kMaxPenaltyDuration =
    std::chrono::hours(24 * 365);
constexpr std::int64_t kMaxPenaltySeconds =
    std::chrono::duration_cast<std::chrono::seconds>(kMaxPenaltyDuration)
        .count();

std::chrono::nanoseconds ClampPenalty(std::chrono::nanoseconds penalty) {
  return std::clamp(penalty, std::chrono::nanoseconds(0), kMaxPenaltyDuration);
}

SessionCreationBudget::TimePoint AddCapped(SessionCreationBudget::TimePoint now,
                                           std::chrono::nanoseconds delta) {
  if (delta <= std::chrono::nanoseconds(0)) return now;
  if (now >= (SessionCreationBudget::TimePoint::max)() - delta) {
    return (SessionCreationBudget::TimePoint::max)();
  }
  return now + delta;
}

}  // namespace

SessionCreationBudget::SessionCreationBudget(int max_concurrent_requests,
                                             std::chrono::nanoseconds penalty)
    : max_concurrent_requests_((std::max)(0, max_concurrent_requests)),
      penalty_duration_(ClampPenalty(penalty)) {}

void SessionCreationBudget::UpdateConfig(
    google::bigtable::v2::SessionClientConfiguration::
        SessionPoolConfiguration const& config) {
  std::lock_guard<std::mutex> l(mutex_);
  if (config.new_session_creation_budget() > 0) {
    max_concurrent_requests_ =
        static_cast<int>(config.new_session_creation_budget());
  }
  if (config.has_new_session_creation_penalty()) {
    auto const& d = config.new_session_creation_penalty();
    if (d.seconds() > kMaxPenaltySeconds) {
      penalty_duration_ = kMaxPenaltyDuration;
    } else if (d.seconds() >= 0) {
      auto const penalty = std::chrono::seconds(d.seconds()) +
                           std::chrono::nanoseconds(d.nanos());
      if (penalty > std::chrono::nanoseconds(0)) {
        penalty_duration_ = (std::min)(penalty, kMaxPenaltyDuration);
      }
    }
  }
}

bool SessionCreationBudget::TryReserve() { return TryReserve(Clock::now()); }

bool SessionCreationBudget::TryReserve(TimePoint now) {
  std::lock_guard<std::mutex> l(mutex_);
  auto const limit = static_cast<std::size_t>(max_concurrent_requests_);
  if (in_flight_creations_ >= limit) return false;
  std::size_t const allowed_delayed = limit - in_flight_creations_;
  if (delayed_creation_tokens_.size() >= allowed_delayed) {
    DrainCreationFailuresLocked(now);
    if (delayed_creation_tokens_.size() >= allowed_delayed) return false;
  }
  ++in_flight_creations_;
  return true;
}

void SessionCreationBudget::ForceReserve() {
  std::lock_guard<std::mutex> l(mutex_);
  ++in_flight_creations_;
}

void SessionCreationBudget::OnSuccess() {
  std::lock_guard<std::mutex> l(mutex_);
  if (in_flight_creations_ > 0) --in_flight_creations_;
}

void SessionCreationBudget::OnFailure() { OnFailure(Clock::now()); }

void SessionCreationBudget::OnFailure(TimePoint now) {
  std::lock_guard<std::mutex> l(mutex_);
  DrainCreationFailuresLocked(now);
  if (in_flight_creations_ > 0) --in_flight_creations_;
  TimePoint const exp = AddCapped(now, penalty_duration_);
  auto const max_tokens =
      static_cast<std::size_t>((std::max)(1, max_concurrent_requests_));
  if (delayed_creation_tokens_.size() >= max_tokens) {
    delayed_creation_tokens_.back() =
        (std::max)(delayed_creation_tokens_.back(), exp);
  } else if (delayed_creation_tokens_.empty() ||
             delayed_creation_tokens_.back() <= exp) {
    delayed_creation_tokens_.push_back(exp);
  } else {
    auto it = std::upper_bound(delayed_creation_tokens_.begin(),
                               delayed_creation_tokens_.end(), exp);
    delayed_creation_tokens_.insert(it, exp);
  }
}

SessionCreationBudget::TimePoint SessionCreationBudget::NextAvailableTime()
    const {
  return NextAvailableTime(Clock::now());
}

SessionCreationBudget::TimePoint SessionCreationBudget::NextAvailableTime(
    TimePoint now) const {
  std::lock_guard<std::mutex> l(mutex_);
  auto const limit = static_cast<std::size_t>(max_concurrent_requests_);
  if (in_flight_creations_ >= limit) return now;
  std::size_t const allowed_delayed = limit - in_flight_creations_;
  if (delayed_creation_tokens_.size() < allowed_delayed) return now;
  std::size_t const idx = delayed_creation_tokens_.size() - allowed_delayed;
  return (std::max)(now, delayed_creation_tokens_[idx]);
}

int SessionCreationBudget::max_concurrent_requests() const {
  std::lock_guard<std::mutex> l(mutex_);
  return max_concurrent_requests_;
}

void SessionCreationBudget::DrainCreationFailuresLocked(TimePoint now) {
  while (!delayed_creation_tokens_.empty() &&
         delayed_creation_tokens_.front() <= now) {
    delayed_creation_tokens_.pop_front();
  }
}

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

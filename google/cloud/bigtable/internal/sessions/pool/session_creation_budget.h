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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_SESSION_CREATION_BUDGET_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_SESSION_CREATION_BUDGET_H

#include "google/cloud/version.h"
#include "google/bigtable/v2/session.pb.h"
#include <chrono>
#include <cstddef>
#include <deque>
#include <mutex>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {

/// Rate-limits concurrent session handshakes using server-tuned capacity
/// budgets and cooldown penalties on failure.
class SessionCreationBudget {
 public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  /// Initializes the controller with configured budget limits and failure
  /// penalties. Negative values are clamped to zero, and `penalty` is capped
  /// to avoid signed-duration overflow when added to a clock timestamp.
  SessionCreationBudget(int max_concurrent_requests,
                        std::chrono::nanoseconds penalty);

  /// Updates budget settings from server configuration payloads. Non-positive
  /// values are ignored.
  void UpdateConfig(google::bigtable::v2::SessionClientConfiguration::
                        SessionPoolConfiguration const& config);

  /// Attempts to acquire a single session creation slot.
  ///
  /// Returns true if budget is available and no active or penalty tokens fill
  /// the limit.
  bool TryReserve();
  bool TryReserve(TimePoint now);

  /// Reserves a slot unconditionally (used during startup pre-warming).
  void ForceReserve();

  /// Releases an active in-flight reservation slot upon successful stream
  /// opening. Extra calls when no reservations are in flight are ignored and do
  /// not affect pending cooldown penalty tokens.
  void OnSuccess();

  /// Converts an active reservation slot into a cooldown penalty token.
  ///
  /// The caller must hold a reservation acquired via `TryReserve` or
  /// `ForceReserve`. Pending penalty tokens are bounded to
  /// `max(1, max_concurrent_requests())` so burst failures recover after a
  /// single penalty window once in-flight attempts finish.
  void OnFailure();
  void OnFailure(TimePoint now);

  /// Returns the earliest timestamp at which enough cooldown tokens will have
  /// expired to drop total usage (in-flight reservations plus unexpired
  /// cooldown tokens) below `max_concurrent_requests()`. Returns `now` if
  /// capacity is already available, or whenever in-flight reservations alone
  /// are `>= max_concurrent_requests()` (even when penalty timers are also
  /// present, e.g., after `ForceReserve()`, or when
  /// `max_concurrent_requests() == 0`).
  TimePoint NextAvailableTime() const;
  TimePoint NextAvailableTime(TimePoint now) const;

  int max_concurrent_requests() const;

 private:
  void DrainCreationFailuresLocked(TimePoint now);

  mutable std::mutex mutex_;
  int max_concurrent_requests_;
  std::chrono::nanoseconds penalty_duration_;
  // Active in-flight reservations (tracked separately from cooldown tokens so
  // extra OnSuccess() calls cannot erode pending penalties).
  std::size_t in_flight_creations_{0};
  // Sorted in non-decreasing expiration order.
  std::deque<TimePoint> delayed_creation_tokens_;
};

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_SESSION_CREATION_BUDGET_H

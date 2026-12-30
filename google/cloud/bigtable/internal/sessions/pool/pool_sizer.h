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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_POOL_SIZER_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_POOL_SIZER_H

#include "google/cloud/version.h"
#include "google/bigtable/v2/session.pb.h"
#include <cstddef>
#include <mutex>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {

/// Computes the target session pool capacity from active and pending load:
/// - `EffectivePending = ceil(pending_count / q_len)` where `q_len` defaults to
///   `PoolSizer::kDefaultNewSessionQueueLength` when
///   `new_session_queue_length == 0`
/// - `SessionsInUse = in_use_count + EffectivePending`
/// - `IdleHeadroom = max(1, ceil(SessionsInUse * headroom_ratio))`
/// - `DesiredCapacity = clamp(SessionsInUse + IdleHeadroom, min_sessions,
///   effective_max)`
///
/// If `max_sessions < min_sessions`, `effective_max` is `min_sessions`.
/// Negative or non-finite `headroom_ratio` values are treated as `0.0` (so
/// `IdleHeadroom` is `1`). Arithmetic saturates at `effective_max` without
/// integer or float-to-integer overflow.
std::size_t ComputeDesiredPoolCapacity(std::size_t in_use_count,
                                       std::size_t pending_count,
                                       std::size_t new_session_queue_length,
                                       double headroom_ratio,
                                       std::size_t min_sessions,
                                       std::size_t max_sessions);

/// Thread-safe helper that computes target session scale-up deltas from active
/// load, queued demand, and configured headroom.
class PoolSizer {
 public:
  static constexpr float kDefaultHeadroom = 0.10F;
  static constexpr int kDefaultNewSessionQueueLength = 10;

  /// Initializes the sizer with `kDefaultHeadroom` and
  /// `kDefaultNewSessionQueueLength`.
  PoolSizer(int min_sessions, int max_sessions);

  /// Initializes the sizer with explicit session bounds, headroom, and queue
  /// length divisor. `min_sessions` is clamped to `>= 0`, `max_sessions` to
  /// `>= min_sessions`, `headroom` to `>= 0.0F` (non-finite becomes `0.0F`),
  /// and `new_session_queue_length` to `>= 1`.
  PoolSizer(int min_sessions, int max_sessions, float headroom,
            int new_session_queue_length);

  PoolSizer(PoolSizer const&) = delete;
  PoolSizer& operator=(PoolSizer const&) = delete;

  /// Updates sizing bounds, headroom, and queue length divisor from server
  /// configuration payloads. Non-positive values (and non-finite `headroom`)
  /// are ignored, and `max_sessions()` is raised if needed so it remains
  /// `>= min_sessions()`.
  void UpdateConfig(google::bigtable::v2::SessionClientConfiguration::
                        SessionPoolConfiguration const& config);

  /// Computes the number of additional sessions needed to satisfy active
  /// in-use and queued demand using `ComputeDesiredPoolCapacity()`. Negative
  /// counts are clamped to `0`, and `ready_count + connecting_count` is
  /// compared without signed overflow.
  int GetScaleDelta(int ready_count, int connecting_count, int in_use_count,
                    int pending_count) const;

  /// Returns the configured minimum session count (`>= 0`).
  int min_sessions() const;

  /// Returns the configured maximum session count (`>= min_sessions()`).
  int max_sessions() const;

  /// Returns the configured headroom ratio (finite, `>= 0.0F`).
  float headroom() const;

  /// Returns the configured new session queue length divisor (`>= 1`).
  int new_session_queue_length() const;

 private:
  mutable std::mutex mutex_;
  int min_sessions_;
  int max_sessions_;
  float headroom_;
  int new_session_queue_length_;
};

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_POOL_SIZER_H

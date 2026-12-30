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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_SESSION_LIST_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_SESSION_LIST_H

#include "google/cloud/status.h"
#include "google/cloud/version.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace pool {

/// OK-gated, sample-decayed Peak-EWMA latency tracker for backend connection
/// groups.
///
/// Unlike `PeakEwmaTracker` (which is mutex-backed, time-decayed, and tracks a
/// single latency series plus in-flight concurrency), `OkGatedPeakEwma` tracks
/// both wire end-to-end latency (seeded at 1000 us) and estimated transport
/// latency (seeded at 500 us) using a fixed per-sample smoothing factor `alpha`
/// and atomic compare-exchange updates (lock-free on platforms with lock-free
/// 64-bit atomics). Updates occur only on `status.ok()` with finite latency
/// inputs so fast-failing peers never appear to have near-zero latency.
class OkGatedPeakEwma {
 public:
  static constexpr double kDefaultAlpha = 0.2;
  static constexpr double kDefaultE2eSeedUs = 1000.0;       // 1 ms
  static constexpr double kDefaultTransportSeedUs = 500.0;  // 500 us

  /// Constructs a tracker using `kDefaultAlpha`.
  OkGatedPeakEwma() : OkGatedPeakEwma(kDefaultAlpha) {}

  /// Constructs a tracker with smoothing factor `alpha` clamped to `[0.0, 1.0]`
  /// (non-finite values fall back to `kDefaultAlpha`).
  explicit OkGatedPeakEwma(double alpha);

  OkGatedPeakEwma(OkGatedPeakEwma const&) = delete;
  OkGatedPeakEwma& operator=(OkGatedPeakEwma const&) = delete;

  /// Records a completed request outcome in microseconds.
  ///
  /// Non-OK statuses and calls with any non-finite latency argument are
  /// ignored. Negative latency arguments are clamped to `0.0` before computing
  /// `wire_e2e_us = max(0, total_elapsed_us - pool_wait_us)` and
  /// `transport_us = max(0, wire_e2e_us - backend_latency_us)`. Safe to call
  /// concurrently with other `RecordOutcome()` calls and readers.
  void RecordOutcome(Status const& status, double total_elapsed_us,
                     double pool_wait_us, double backend_latency_us);

  /// Returns the current wire end-to-end Peak-EWMA estimate in microseconds.
  double e2e_ewma_us() const {
    return e2e_ewma_us_.load(std::memory_order_relaxed);
  }

  /// Returns the current transport Peak-EWMA estimate in microseconds.
  double transport_ewma_us() const {
    return transport_ewma_us_.load(std::memory_order_relaxed);
  }

 private:
  double alpha_;
  std::atomic<double> e2e_ewma_us_{kDefaultE2eSeedUs};
  std::atomic<double> transport_ewma_us_{kDefaultTransportSeedUs};
};

/// Thread-safe, per-peer session registry and creation-budget reservation
/// tracker for a session pool shard.
///
/// Handles must be created with `NewStartingHandle()`. Null handle pointers
/// passed to transition methods are safely ignored.
class SessionList {
 public:
  /// Lifecycle state of a tracked `SessionHandle`.
  enum class HandleState {
    kNotRegistered = 0,
    kIdle = 1,
    kInFlight = 2,
    kClosing = 3,
    kClosed = 4,
  };

  /// Per-session tracking handle owned jointly by `SessionList` and the pool.
  struct SessionHandle {
    std::int64_t session_id = 0;
    /// Written once by `OnSessionReady()` under `SessionList`'s mutex before
    /// `state` transitions to `kIdle` with release ordering.
    std::int64_t peer_id = 0;
    std::size_t shard_index = 0;
    std::atomic<HandleState> state{HandleState::kNotRegistered};
    std::atomic<bool> in_expected_count{false};
    std::atomic<bool> counted_in_group_in_flight{false};
    /// Guarded by the owning `SessionList`'s mutex; true iff `OnSessionReady()`
    /// incremented the peer group's `ref_count` and `OnSessionClosed()` has not
    /// yet decremented it.
    bool registered_in_group = false;
  };

  /// Per-peer accounting entry and idle-session queue.
  struct ConnectionGroupHandle {
    std::int64_t peer_id = 0;
    std::size_t ref_count = 0;
    std::size_t in_flight_count = 0;
    std::deque<std::shared_ptr<SessionHandle>> idle_sessions;
  };

  SessionList() = default;
  SessionList(SessionList const&) = delete;
  SessionList& operator=(SessionList const&) = delete;

  /// Lock-free fast-path transition (`kIdle -> kInFlight`) for a session
  /// acquired directly from an external snapshot without locking `SessionList`.
  ///
  /// Leaves the handle in its group's `idle_sessions` queue with
  /// `counted_in_group_in_flight == false`; `CheckoutFromPeer()` skips it and
  /// `GetConnectionGroupsSnapshot()` classifies it under `in_flight_count`.
  /// Returns `true` if this call performed the transition.
  static bool MarkHandleInFlightFast(SessionHandle* handle) {
    if (handle == nullptr) return false;
    HandleState expected = HandleState::kIdle;
    return handle->state.compare_exchange_strong(
        expected, HandleState::kInFlight, std::memory_order_acq_rel);
  }

  /// Lock-free fast-path transition (`kInFlight -> kIdle`) paired with
  /// `MarkHandleInFlightFast()`.
  ///
  /// Returns `false` without modifying `state` if `handle` is null, was checked
  /// out via `CheckoutFromPeer()` (which must be released via
  /// `ReleaseToPool()`), is no longer in `expected_capacity()`, or is not
  /// currently `kInFlight`.
  static bool ReleaseToPoolFast(SessionHandle* handle) {
    if (handle == nullptr ||
        handle->counted_in_group_in_flight.load(std::memory_order_acquire) ||
        !handle->in_expected_count.load(std::memory_order_acquire)) {
      return false;
    }
    HandleState expected = HandleState::kInFlight;
    return handle->state.compare_exchange_strong(expected, HandleState::kIdle,
                                                 std::memory_order_acq_rel);
  }

  /// Registers a new starting handle on `shard_index`, increments
  /// `expected_capacity()`, and records a creation-budget reservation.
  std::shared_ptr<SessionHandle> NewStartingHandle(std::int64_t session_id,
                                                   std::size_t shard_index);

  /// Releases the creation-budget reservation on handshake completion, binds
  /// `peer_id`, increments the peer group's `ref_count`, and enqueues `handle`
  /// into its `idle_sessions`.
  ///
  /// Idempotent and ignored (aside from clearing any held creation-budget
  /// reservation) if `handle` is no longer in `kNotRegistered` (for example,
  /// already ready, closing, or closed).
  void OnSessionReady(std::shared_ptr<SessionHandle> const& handle,
                      std::int64_t peer_id);

  /// Checks out the first `kIdle` session for `peer_id` (`kIdle -> kInFlight`),
  /// skipping handles currently marked `kInFlight` via
  /// `MarkHandleInFlightFast()`. Returns `nullptr` if none is available.
  /// Callers must return the handle via `ReleaseToPool()`.
  std::shared_ptr<SessionHandle> CheckoutFromPeer(std::int64_t peer_id);

  /// Returns a copied snapshot of all active connection groups, classifying any
  /// queued handles marked `kInFlight` via `MarkHandleInFlightFast()` under
  /// `in_flight_count` rather than `idle_sessions`.
  std::unordered_map<std::int64_t, ConnectionGroupHandle>
  GetConnectionGroupsSnapshot() const;

  /// Returns a completed in-flight session to its connection group's idle
  /// queue (`kInFlight -> kIdle`).
  ///
  /// Works for handles acquired via either `CheckoutFromPeer()` or
  /// `MarkHandleInFlightFast()`. If `OnSessionClosing()` (e.g., `GOAWAY`) or
  /// `OnSessionClosed()` occurred while the session was in flight, the handle
  /// is not re-enqueued and this returns `false`.
  bool ReleaseToPool(std::shared_ptr<SessionHandle> const& handle);

  /// Transitions a session to `kClosing` (e.g., when `GOAWAY` is received):
  /// removes it from `idle_sessions` if queued, clears `in_expected_count`,
  /// and decrements `expected_capacity()`.
  ///
  /// Does not decrement the peer group's `ref_count` (only `OnSessionClosed()`
  /// does), preventing spurious scale-up bursts during the drain window. Also
  /// retains any held creation-budget reservation until `OnSessionClosed()` (or
  /// `OnSessionReady()`).
  void OnSessionClosing(std::shared_ptr<SessionHandle> const& handle);

  /// Transitions a session to `kClosed`, unconditionally releases any held
  /// creation-budget reservation, removes the handle from `idle_sessions` if
  /// queued, and (if previously registered via `OnSessionReady()`) decrements
  /// the peer group's `ref_count`, erasing the group once empty.
  void OnSessionClosed(std::shared_ptr<SessionHandle> const& handle);

  /// Returns the number of handles currently stored in peer `idle_sessions`
  /// queues (including any temporarily marked `kInFlight` via
  /// `MarkHandleInFlightFast()`).
  std::size_t ready_count() const;

  /// Returns the count of starting, idle, and in-flight handles not yet
  /// transitioned to `kClosing` or `kClosed`.
  std::size_t expected_capacity() const;

  /// Returns the number of handles currently holding a creation-budget
  /// reservation.
  std::size_t sessions_holding_budget_count() const;

  /// Returns the registered `ref_count` for `peer_id`, or `0` if absent.
  std::size_t peer_ref_count(std::int64_t peer_id) const;

 private:
  void DetachFromGroupLocked(std::shared_ptr<SessionHandle> const& handle,
                             bool release_ref);

  mutable std::mutex mu_;
  std::unordered_map<std::int64_t, ConnectionGroupHandle> connection_groups_;
  std::unordered_set<std::shared_ptr<SessionHandle>> sessions_holding_budget_;
  std::size_t ready_count_ = 0;
  std::size_t expected_capacity_ = 0;
};

}  // namespace pool
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_POOL_SESSION_LIST_H

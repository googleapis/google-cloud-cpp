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

#include "google/cloud/bigtable/internal/sessions/pool/session_list.h"
#include <algorithm>
#include <cmath>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace pool {
namespace {

double SanitizeAlpha(double alpha) {
  if (!std::isfinite(alpha)) return OkGatedPeakEwma::kDefaultAlpha;
  return std::clamp(alpha, 0.0, 1.0);
}

void UpdatePeakEwma(std::atomic<double>& target, double sample, double alpha) {
  double cur = target.load(std::memory_order_relaxed);
  while (true) {
    double const next =
        (sample > cur) ? sample : (alpha * sample + (1.0 - alpha) * cur);
    if (target.compare_exchange_weak(cur, next, std::memory_order_relaxed,
                                     std::memory_order_relaxed)) {
      return;
    }
  }
}

}  // namespace

OkGatedPeakEwma::OkGatedPeakEwma(double alpha) : alpha_(SanitizeAlpha(alpha)) {}

void OkGatedPeakEwma::RecordOutcome(Status const& status,
                                    double total_elapsed_us,
                                    double pool_wait_us,
                                    double backend_latency_us) {
  if (!status.ok()) return;
  if (!std::isfinite(total_elapsed_us) || !std::isfinite(pool_wait_us) ||
      !std::isfinite(backend_latency_us)) {
    return;
  }
  double const clamped_total = (std::max)(0.0, total_elapsed_us);
  double const clamped_wait = (std::max)(0.0, pool_wait_us);
  double const clamped_backend = (std::max)(0.0, backend_latency_us);
  double const wire_e2e_us = (std::max)(0.0, clamped_total - clamped_wait);
  double const transport_us = (std::max)(0.0, wire_e2e_us - clamped_backend);

  UpdatePeakEwma(e2e_ewma_us_, wire_e2e_us, alpha_);
  UpdatePeakEwma(transport_ewma_us_, transport_us, alpha_);
}

std::shared_ptr<SessionList::SessionHandle> SessionList::NewStartingHandle(
    std::int64_t session_id, std::size_t shard_index) {
  auto handle = std::make_shared<SessionHandle>();
  handle->session_id = session_id;
  handle->shard_index = shard_index;
  handle->state.store(HandleState::kNotRegistered, std::memory_order_relaxed);
  handle->in_expected_count.store(true, std::memory_order_relaxed);

  std::lock_guard<std::mutex> lock(mu_);
  ++expected_capacity_;
  sessions_holding_budget_.insert(handle);
  return handle;
}

void SessionList::OnSessionReady(std::shared_ptr<SessionHandle> const& handle,
                                 std::int64_t peer_id) {
  if (handle == nullptr) return;
  std::lock_guard<std::mutex> lock(mu_);
  sessions_holding_budget_.erase(handle);
  HandleState const st = handle->state.load(std::memory_order_acquire);
  if (st != HandleState::kNotRegistered) return;

  handle->peer_id = peer_id;
  handle->registered_in_group = true;
  handle->state.store(HandleState::kIdle, std::memory_order_release);
  ConnectionGroupHandle& group = connection_groups_[peer_id];
  group.peer_id = peer_id;
  ++group.ref_count;
  group.idle_sessions.push_back(handle);
  ++ready_count_;
}

std::shared_ptr<SessionList::SessionHandle> SessionList::CheckoutFromPeer(
    std::int64_t peer_id) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = connection_groups_.find(peer_id);
  if (it == connection_groups_.end()) return nullptr;

  ConnectionGroupHandle& group = it->second;
  std::deque<std::shared_ptr<SessionHandle>>& queue = group.idle_sessions;
  for (auto q_it = queue.begin(); q_it != queue.end(); ++q_it) {
    std::shared_ptr<SessionHandle> handle = *q_it;
    if (handle == nullptr) continue;
    HandleState expected = HandleState::kIdle;
    if (!handle->state.compare_exchange_strong(expected, HandleState::kInFlight,
                                               std::memory_order_acq_rel)) {
      continue;
    }
    queue.erase(q_it);
    handle->counted_in_group_in_flight.store(true, std::memory_order_release);
    ++group.in_flight_count;
    if (ready_count_ > 0) --ready_count_;
    return handle;
  }
  return nullptr;
}

std::unordered_map<std::int64_t, SessionList::ConnectionGroupHandle>
SessionList::GetConnectionGroupsSnapshot() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::unordered_map<std::int64_t, ConnectionGroupHandle> copy =
      connection_groups_;
  for (auto& [peer_id, cg] : copy) {
    (void)peer_id;
    std::deque<std::shared_ptr<SessionHandle>> still_idle;
    for (std::shared_ptr<SessionHandle> const& h : cg.idle_sessions) {
      if (h == nullptr) continue;
      HandleState const st = h->state.load(std::memory_order_acquire);
      if (st == HandleState::kInFlight) {
        ++cg.in_flight_count;
      } else if (st == HandleState::kIdle) {
        still_idle.push_back(h);
      }
    }
    cg.idle_sessions = std::move(still_idle);
  }
  return copy;
}

bool SessionList::ReleaseToPool(std::shared_ptr<SessionHandle> const& handle) {
  if (handle == nullptr) return false;
  std::lock_guard<std::mutex> lock(mu_);
  auto it = handle->registered_in_group
                ? connection_groups_.find(handle->peer_id)
                : connection_groups_.end();
  if (handle->counted_in_group_in_flight.exchange(false,
                                                  std::memory_order_acq_rel) &&
      it != connection_groups_.end() && it->second.in_flight_count > 0) {
    --it->second.in_flight_count;
  }
  if (it == connection_groups_.end() ||
      !handle->in_expected_count.load(std::memory_order_acquire)) {
    return false;
  }
  HandleState expected = HandleState::kInFlight;
  if (!handle->state.compare_exchange_strong(expected, HandleState::kIdle,
                                             std::memory_order_acq_rel)) {
    return false;
  }
  std::deque<std::shared_ptr<SessionHandle>>& queue = it->second.idle_sessions;
  if (std::find(queue.begin(), queue.end(), handle) == queue.end()) {
    queue.push_back(handle);
    ++ready_count_;
  }
  return true;
}

void SessionList::OnSessionClosing(
    std::shared_ptr<SessionHandle> const& handle) {
  if (handle == nullptr) return;
  std::lock_guard<std::mutex> lock(mu_);
  HandleState const st = handle->state.load(std::memory_order_acquire);
  if (st == HandleState::kClosed || st == HandleState::kClosing) return;

  // Transition state before clearing in_expected_count so concurrent fast-path
  // CAS calls cannot succeed after observing a closing handle.
  handle->state.store(HandleState::kClosing, std::memory_order_release);
  if (handle->in_expected_count.exchange(false, std::memory_order_acq_rel) &&
      expected_capacity_ > 0) {
    --expected_capacity_;
  }
  if (handle->registered_in_group) {
    DetachFromGroupLocked(handle, /*release_ref=*/false);
  } else {
    handle->counted_in_group_in_flight.store(false, std::memory_order_release);
  }
}

void SessionList::OnSessionClosed(
    std::shared_ptr<SessionHandle> const& handle) {
  if (handle == nullptr) return;
  std::lock_guard<std::mutex> lock(mu_);
  HandleState const st = handle->state.load(std::memory_order_acquire);
  if (st == HandleState::kClosed) return;

  handle->state.store(HandleState::kClosed, std::memory_order_release);
  sessions_holding_budget_.erase(handle);
  if (handle->in_expected_count.exchange(false, std::memory_order_acq_rel) &&
      expected_capacity_ > 0) {
    --expected_capacity_;
  }
  if (handle->registered_in_group) {
    handle->registered_in_group = false;
    DetachFromGroupLocked(handle, /*release_ref=*/true);
  } else {
    handle->counted_in_group_in_flight.store(false, std::memory_order_release);
  }
}

std::size_t SessionList::ready_count() const {
  std::lock_guard<std::mutex> lock(mu_);
  return ready_count_;
}

std::size_t SessionList::expected_capacity() const {
  std::lock_guard<std::mutex> lock(mu_);
  return expected_capacity_;
}

std::size_t SessionList::sessions_holding_budget_count() const {
  std::lock_guard<std::mutex> lock(mu_);
  return sessions_holding_budget_.size();
}

std::size_t SessionList::peer_ref_count(std::int64_t peer_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = connection_groups_.find(peer_id);
  return it != connection_groups_.end() ? it->second.ref_count : 0;
}

void SessionList::DetachFromGroupLocked(
    std::shared_ptr<SessionHandle> const& handle, bool release_ref) {
  auto it = connection_groups_.find(handle->peer_id);
  bool const was_counted = handle->counted_in_group_in_flight.exchange(
      false, std::memory_order_acq_rel);
  if (it == connection_groups_.end()) return;

  ConnectionGroupHandle& group = it->second;
  if (was_counted && group.in_flight_count > 0) --group.in_flight_count;

  std::deque<std::shared_ptr<SessionHandle>>& queue = group.idle_sessions;
  std::size_t const old_size = queue.size();
  queue.erase(std::remove(queue.begin(), queue.end(), handle), queue.end());
  std::size_t const removed = old_size - queue.size();
  ready_count_ = (removed >= ready_count_) ? 0 : (ready_count_ - removed);

  if (release_ref && group.ref_count > 0) {
    --group.ref_count;
    if (group.ref_count == 0 && queue.empty() && group.in_flight_count == 0) {
      connection_groups_.erase(it);
    }
  }
}

}  // namespace pool
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

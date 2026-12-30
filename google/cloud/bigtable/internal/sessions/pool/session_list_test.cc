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
#include "google/cloud/internal/make_status.h"
#include <gtest/gtest.h>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace pool {
namespace {

using HandlePtr = std::shared_ptr<SessionList::SessionHandle>;
using HandleState = SessionList::HandleState;

TEST(OkGatedPeakEwmaTest, IgnoresErrorsAndSubtractsPoolWait) {
  OkGatedPeakEwma ewma;
  EXPECT_DOUBLE_EQ(ewma.e2e_ewma_us(), OkGatedPeakEwma::kDefaultE2eSeedUs);
  EXPECT_DOUBLE_EQ(ewma.transport_ewma_us(),
                   OkGatedPeakEwma::kDefaultTransportSeedUs);

  // Non-OK status must not pull the EWMA toward zero.
  ewma.RecordOutcome(google::cloud::internal::UnavailableError("fail"), 10.0,
                     0.0, 0.0);
  EXPECT_DOUBLE_EQ(ewma.e2e_ewma_us(), 1000.0);
  EXPECT_DOUBLE_EQ(ewma.transport_ewma_us(), 500.0);

  // 5000 us total - 2000 us pool wait = 3000 us wire e2e;
  // 3000 us - 1200 us backend = 1800 us transport (both above seed -> peak).
  ewma.RecordOutcome(Status{}, 5000.0, 2000.0, 1200.0);
  EXPECT_DOUBLE_EQ(ewma.e2e_ewma_us(), 3000.0);
  EXPECT_DOUBLE_EQ(ewma.transport_ewma_us(), 1800.0);
}

TEST(OkGatedPeakEwmaTest, DecaysBelowPeakAndClampsInputs) {
  OkGatedPeakEwma ewma(/*alpha=*/0.5);
  // wire_e2e = 600 (< 1000) -> 0.5*600 + 0.5*1000 = 800;
  // transport = 200 (< 500) -> 0.5*200 + 0.5*500 = 350.
  ewma.RecordOutcome(Status{}, 2000.0, 1400.0, 400.0);
  EXPECT_DOUBLE_EQ(ewma.e2e_ewma_us(), 800.0);
  EXPECT_DOUBLE_EQ(ewma.transport_ewma_us(), 350.0);

  // Negative wait/backend are clamped to 0 (must not inflate wire/transport).
  ewma.RecordOutcome(Status{}, 400.0, -500.0, -200.0);
  EXPECT_DOUBLE_EQ(ewma.e2e_ewma_us(), 600.0);
  EXPECT_DOUBLE_EQ(ewma.transport_ewma_us(), 400.0);

  // Wait exceeding total clamps both wire and transport to 0.
  ewma.RecordOutcome(Status{}, 100.0, 500.0, 50.0);
  EXPECT_DOUBLE_EQ(ewma.e2e_ewma_us(), 300.0);
  EXPECT_DOUBLE_EQ(ewma.transport_ewma_us(), 200.0);

  // Non-finite samples are ignored without poisoning the tracker.
  double const nan = std::numeric_limits<double>::quiet_NaN();
  double const inf = std::numeric_limits<double>::infinity();
  ewma.RecordOutcome(Status{}, nan, 0.0, 0.0);
  ewma.RecordOutcome(Status{}, 1000.0, inf, 0.0);
  ewma.RecordOutcome(Status{}, 1000.0, 0.0, -inf);
  EXPECT_DOUBLE_EQ(ewma.e2e_ewma_us(), 300.0);
  EXPECT_DOUBLE_EQ(ewma.transport_ewma_us(), 200.0);
}

TEST(OkGatedPeakEwmaTest, SanitizesAlpha) {
  OkGatedPeakEwma zero_alpha(/*alpha=*/-1.0);
  zero_alpha.RecordOutcome(Status{}, 0.0, 0.0, 0.0);
  EXPECT_DOUBLE_EQ(zero_alpha.e2e_ewma_us(), 1000.0);

  OkGatedPeakEwma one_alpha(/*alpha=*/2.5);
  one_alpha.RecordOutcome(Status{}, 250.0, 0.0, 100.0);
  EXPECT_DOUBLE_EQ(one_alpha.e2e_ewma_us(), 250.0);
  EXPECT_DOUBLE_EQ(one_alpha.transport_ewma_us(), 150.0);

  OkGatedPeakEwma nan_alpha(std::numeric_limits<double>::quiet_NaN());
  nan_alpha.RecordOutcome(Status{}, 0.0, 0.0, 0.0);
  EXPECT_DOUBLE_EQ(nan_alpha.e2e_ewma_us(),
                   (1.0 - OkGatedPeakEwma::kDefaultAlpha) * 1000.0);
}

void RunEwmaWorker(OkGatedPeakEwma& ewma, int thread_id, int iterations) {
  for (int i = 0; i < iterations; ++i) {
    double const total =
        500.0 + static_cast<double>((thread_id * 37 + i) % 5000);
    Status const status = (i % 5 == 0)
                              ? google::cloud::internal::UnavailableError("err")
                              : Status{};
    ewma.RecordOutcome(status, total, 100.0, 200.0);
  }
}

TEST(OkGatedPeakEwmaTest, ConcurrentUpdatesStayFiniteAndBounded) {
  OkGatedPeakEwma ewma(/*alpha=*/0.25);
  constexpr int kThreads = 4;
  constexpr int kIterations = 500;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t] { RunEwmaWorker(ewma, t, kIterations); });
  }
  for (std::thread& worker : workers) worker.join();

  EXPECT_TRUE(std::isfinite(ewma.e2e_ewma_us()));
  EXPECT_TRUE(std::isfinite(ewma.transport_ewma_us()));
  EXPECT_GE(ewma.e2e_ewma_us(), 400.0);
  EXPECT_LE(ewma.e2e_ewma_us(), 5400.0);
  EXPECT_GE(ewma.transport_ewma_us(), 200.0);
  EXPECT_LE(ewma.transport_ewma_us(), 5200.0);
}

TEST(SessionListTest, EnforcesBudgetRefCountAndClosingReleaseInvariants) {
  SessionList list;
  HandlePtr h1 = list.NewStartingHandle(/*session_id=*/1, /*shard_index=*/3);
  ASSERT_NE(h1, nullptr);
  EXPECT_EQ(h1->session_id, 1);
  EXPECT_EQ(h1->shard_index, 3U);
  EXPECT_EQ(h1->state.load(), HandleState::kNotRegistered);
  EXPECT_EQ(list.sessions_holding_budget_count(), 1U);
  EXPECT_EQ(list.expected_capacity(), 1U);

  // Handshake completes -> budget slot released, peer ref_count = 1.
  list.OnSessionReady(h1, /*peer_id=*/101);
  EXPECT_EQ(list.sessions_holding_budget_count(), 0U);
  EXPECT_EQ(list.peer_ref_count(101), 1U);
  EXPECT_EQ(list.ready_count(), 1U);

  // Duplicate OnSessionReady is ignored and does not double-count or rebind.
  list.OnSessionReady(h1, /*peer_id=*/202);
  EXPECT_EQ(h1->peer_id, 101);
  EXPECT_EQ(list.peer_ref_count(101), 1U);
  EXPECT_EQ(list.peer_ref_count(202), 0U);
  EXPECT_EQ(list.ready_count(), 1U);

  // Checkout -> kInFlight; normal ReleaseToPool returns it once.
  HandlePtr checked_out = list.CheckoutFromPeer(101);
  ASSERT_EQ(checked_out, h1);
  EXPECT_EQ(list.ready_count(), 0U);
  EXPECT_EQ(list.CheckoutFromPeer(101), nullptr);
  EXPECT_FALSE(SessionList::ReleaseToPoolFast(h1.get()));
  EXPECT_TRUE(list.ReleaseToPool(h1));
  EXPECT_FALSE(list.ReleaseToPool(h1));
  EXPECT_EQ(list.ready_count(), 1U);

  // GOAWAY while in-flight drops expected_capacity without dropping
  // peer_ref_count, and blocks ReleaseToPool.
  ASSERT_EQ(list.CheckoutFromPeer(101), h1);
  list.OnSessionClosing(h1);
  list.OnSessionClosing(h1);
  EXPECT_EQ(list.expected_capacity(), 0U);
  EXPECT_EQ(list.peer_ref_count(101), 1U);
  EXPECT_FALSE(list.ReleaseToPool(h1));
  EXPECT_EQ(list.ready_count(), 0U);

  // Final close decrements peer_ref_count to 0 and erases the group.
  list.OnSessionClosed(h1);
  list.OnSessionClosed(h1);
  EXPECT_EQ(list.peer_ref_count(101), 0U);
  EXPECT_TRUE(list.GetConnectionGroupsSnapshot().empty());
}

TEST(SessionListTest, ClosingBeforeReadyDoesNotCorruptPeerZeroRefCount) {
  SessionList list;
  HandlePtr active_peer_zero = list.NewStartingHandle(1, 0);
  list.OnSessionReady(active_peer_zero, /*peer_id=*/0);
  EXPECT_EQ(list.peer_ref_count(0), 1U);

  // A starting handle (default peer_id == 0) that transitions kNotRegistered ->
  // kClosing -> kClosed must not decrement peer 0's ref_count.
  HandlePtr aborted = list.NewStartingHandle(2, 0);
  EXPECT_EQ(list.sessions_holding_budget_count(), 1U);
  EXPECT_EQ(list.expected_capacity(), 2U);

  list.OnSessionClosing(aborted);
  EXPECT_EQ(list.expected_capacity(), 1U);
  EXPECT_EQ(list.sessions_holding_budget_count(), 1U);
  EXPECT_EQ(list.peer_ref_count(0), 1U);

  // Late OnSessionReady after OnSessionClosing clears the budget slot without
  // registering the handle.
  list.OnSessionReady(aborted, /*peer_id=*/55);
  EXPECT_EQ(list.sessions_holding_budget_count(), 0U);
  EXPECT_EQ(list.peer_ref_count(55), 0U);
  EXPECT_EQ(list.ready_count(), 1U);

  list.OnSessionClosed(aborted);
  EXPECT_EQ(list.peer_ref_count(0), 1U);
  EXPECT_EQ(list.peer_ref_count(55), 0U);
  EXPECT_EQ(list.expected_capacity(), 1U);

  // Direct kNotRegistered -> kClosed also releases the budget slot cleanly.
  HandlePtr failed = list.NewStartingHandle(3, 0);
  list.OnSessionClosed(failed);
  EXPECT_EQ(list.sessions_holding_budget_count(), 0U);
  EXPECT_EQ(list.peer_ref_count(0), 1U);

  list.OnSessionClosed(active_peer_zero);
  EXPECT_EQ(list.peer_ref_count(0), 0U);
  EXPECT_EQ(list.ready_count(), 0U);
}

TEST(SessionListTest,
     FastPathTransitionsInteractSafelyWithCheckoutAndSnapshot) {
  SessionList list;
  HandlePtr h1 = list.NewStartingHandle(1, 0);
  HandlePtr h2 = list.NewStartingHandle(2, 0);
  EXPECT_FALSE(SessionList::MarkHandleInFlightFast(h1.get()));
  list.OnSessionReady(h1, /*peer_id=*/7);
  list.OnSessionReady(h2, /*peer_id=*/7);

  EXPECT_TRUE(SessionList::MarkHandleInFlightFast(h1.get()));
  EXPECT_FALSE(SessionList::MarkHandleInFlightFast(h1.get()));

  // Snapshot reports fast-path h1 as in-flight and h2 as idle.
  std::unordered_map<std::int64_t, SessionList::ConnectionGroupHandle> snap =
      list.GetConnectionGroupsSnapshot();
  ASSERT_EQ(snap.count(7), 1U);
  EXPECT_EQ(snap[7].ref_count, 2U);
  EXPECT_EQ(snap[7].in_flight_count, 1U);
  ASSERT_EQ(snap[7].idle_sessions.size(), 1U);
  EXPECT_EQ(snap[7].idle_sessions.front(), h2);

  // CheckoutFromPeer skips fast-path in-flight h1 and returns h2.
  EXPECT_EQ(list.CheckoutFromPeer(7), h2);
  EXPECT_EQ(list.CheckoutFromPeer(7), nullptr);

  // Releasing fast-path h1 via ReleaseToPool does not duplicate it in the
  // queue or alter h2's counted in-flight slot.
  EXPECT_TRUE(list.ReleaseToPool(h1));
  EXPECT_EQ(list.ready_count(), 1U);
  snap = list.GetConnectionGroupsSnapshot();
  EXPECT_EQ(snap[7].in_flight_count, 1U);
  EXPECT_EQ(snap[7].idle_sessions.size(), 1U);

  // Fast-path acquire + fast-path release, then close blocks fast-path release.
  EXPECT_TRUE(SessionList::MarkHandleInFlightFast(h1.get()));
  EXPECT_TRUE(SessionList::ReleaseToPoolFast(h1.get()));
  EXPECT_TRUE(SessionList::MarkHandleInFlightFast(h1.get()));
  list.OnSessionClosing(h1);
  EXPECT_FALSE(SessionList::ReleaseToPoolFast(h1.get()));
  EXPECT_EQ(list.ready_count(), 0U);

  EXPECT_TRUE(list.ReleaseToPool(h2));
  EXPECT_EQ(list.ready_count(), 1U);
  list.OnSessionClosed(h1);
  list.OnSessionClosed(h2);
  EXPECT_TRUE(list.GetConnectionGroupsSnapshot().empty());
}

TEST(SessionListTest, IgnoresNullHandlesAndUnknownPeers) {
  SessionList list;
  EXPECT_FALSE(SessionList::MarkHandleInFlightFast(nullptr));
  EXPECT_FALSE(SessionList::ReleaseToPoolFast(nullptr));
  list.OnSessionReady(nullptr, 1);
  EXPECT_FALSE(list.ReleaseToPool(nullptr));
  list.OnSessionClosing(nullptr);
  list.OnSessionClosed(nullptr);
  EXPECT_EQ(list.CheckoutFromPeer(42), nullptr);
  EXPECT_EQ(list.peer_ref_count(42), 0U);

  HandlePtr unregistered = list.NewStartingHandle(1, 0);
  EXPECT_FALSE(list.ReleaseToPool(unregistered));
  list.OnSessionClosed(unregistered);
}

void RunSessionListWorker(SessionList& list, int thread_id, int iterations) {
  std::int64_t const peer_id = thread_id % 3;
  std::vector<HandlePtr> owned;
  owned.reserve(static_cast<std::size_t>(iterations));

  for (int i = 0; i < iterations; ++i) {
    std::int64_t const sid = static_cast<std::int64_t>(thread_id) * 100000 + i;
    HandlePtr h =
        list.NewStartingHandle(sid, static_cast<std::size_t>(peer_id));
    if (i % 7 == 0) {
      list.OnSessionClosing(h);
      list.OnSessionClosed(h);
      continue;
    }
    list.OnSessionReady(h, peer_id);
    owned.push_back(h);

    if (i % 4 == 0 && SessionList::MarkHandleInFlightFast(h.get())) {
      (void)SessionList::ReleaseToPoolFast(h.get());
      continue;
    }
    HandlePtr out = list.CheckoutFromPeer(peer_id);
    if (out == nullptr) continue;
    if (i % 5 == 0) {
      list.OnSessionClosing(out);
      EXPECT_FALSE(list.ReleaseToPool(out));
    } else {
      (void)list.ReleaseToPool(out);
    }
  }

  (void)list.GetConnectionGroupsSnapshot();
  for (HandlePtr const& h : owned) list.OnSessionClosed(h);
}

TEST(SessionListTest, ConcurrentLifecyclePreservesAccountingInvariants) {
  SessionList list;
  constexpr int kThreads = 6;
  constexpr int kIterations = 200;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back(
        [&, t] { RunSessionListWorker(list, t, kIterations); });
  }
  for (std::thread& worker : workers) worker.join();

  EXPECT_EQ(list.ready_count(), 0U);
  EXPECT_EQ(list.expected_capacity(), 0U);
  EXPECT_EQ(list.sessions_holding_budget_count(), 0U);
  EXPECT_TRUE(list.GetConnectionGroupsSnapshot().empty());
}

}  // namespace
}  // namespace pool
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

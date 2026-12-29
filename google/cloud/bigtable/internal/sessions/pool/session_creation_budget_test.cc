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
#include <gmock/gmock.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

using TimePoint = SessionCreationBudget::TimePoint;
using ::std::chrono::hours;
using ::std::chrono::milliseconds;
using ::std::chrono::nanoseconds;
using ::std::chrono::seconds;

constexpr TimePoint kBaseTime(seconds(1000));

TEST(SessionCreationBudgetTest, TryReserveEnforcesLimitAndOnSuccessReleases) {
  SessionCreationBudget budget(2, milliseconds(50));
  EXPECT_EQ(budget.max_concurrent_requests(), 2);

  EXPECT_TRUE(budget.TryReserve(kBaseTime));
  EXPECT_TRUE(budget.TryReserve(kBaseTime));
  EXPECT_FALSE(budget.TryReserve(kBaseTime));
  // Blocked solely on in-flight attempts without penalty timers.
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime), kBaseTime);

  budget.OnSuccess();
  EXPECT_TRUE(budget.TryReserve(kBaseTime));
  EXPECT_FALSE(budget.TryReserve(kBaseTime));

  // Extra OnSuccess calls clamp at zero without going negative.
  budget.OnSuccess();
  budget.OnSuccess();
  budget.OnSuccess();
  EXPECT_TRUE(budget.TryReserve(kBaseTime));
  EXPECT_TRUE(budget.TryReserve(kBaseTime));
  EXPECT_FALSE(budget.TryReserve(kBaseTime));
}

TEST(SessionCreationBudgetTest, ClampsNegativeConstructorArguments) {
  SessionCreationBudget budget(-3, milliseconds(-10));
  EXPECT_EQ(budget.max_concurrent_requests(), 0);
  EXPECT_FALSE(budget.TryReserve(kBaseTime));
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime), kBaseTime);

  // Negative penalty clamps to 0, so a failed slot is immediately reusable.
  SessionCreationBudget zero_penalty(1, milliseconds(-10));
  ASSERT_TRUE(zero_penalty.TryReserve(kBaseTime));
  zero_penalty.OnFailure(kBaseTime);
  EXPECT_EQ(zero_penalty.NextAvailableTime(kBaseTime), kBaseTime);
  EXPECT_TRUE(zero_penalty.TryReserve(kBaseTime));
}

TEST(SessionCreationBudgetTest,
     ExtraOnSuccessDoesNotErodePendingPenaltyOrInFlightSlots) {
  SessionCreationBudget budget(2, milliseconds(50));
  ASSERT_TRUE(budget.TryReserve(kBaseTime));
  budget.OnFailure(kBaseTime);  // in_flight=0, delayed=[+50ms]

  // Extra OnSuccess calls must not consume the pending cooldown token.
  budget.OnSuccess();
  budget.OnSuccess();

  EXPECT_TRUE(budget.TryReserve(kBaseTime));  // in_flight=1, delayed=[+50ms]
  EXPECT_FALSE(budget.TryReserve(kBaseTime));
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime), kBaseTime + milliseconds(50));

  // When the penalty expires, only 1 slot opens; the in-flight slot stays held.
  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(50)));  // in_flight=2
  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(50)));

  // When in-flight reservations alone meet the limit, NextAvailableTime returns
  // `now` even if a penalty token is also pending.
  budget.ForceReserve();                           // in_flight=3
  budget.OnFailure(kBaseTime + milliseconds(50));  // in_flight=2, [+100ms]
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(50)),
            kBaseTime + milliseconds(50));
  budget.OnSuccess();  // in_flight=1, [+100ms]
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(50)),
            kBaseTime + milliseconds(100));
}

TEST(SessionCreationBudgetTest, OnFailureHoldsSlotUntilPenaltyExpires) {
  SessionCreationBudget budget(2, milliseconds(50));
  ASSERT_TRUE(budget.TryReserve(kBaseTime));
  ASSERT_TRUE(budget.TryReserve(kBaseTime));

  budget.OnFailure(kBaseTime);
  budget.OnFailure(kBaseTime + milliseconds(10));

  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(49)));
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(49)),
            kBaseTime + milliseconds(50));

  // First penalty token expires at +50ms; second remains until +60ms.
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(50)),
            kBaseTime + milliseconds(50));
  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(50)));
  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(59)));
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(59)),
            kBaseTime + milliseconds(60));

  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(60)));
  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(60)));
}

TEST(SessionCreationBudgetTest,
     BoundsDelayedTokensAndRecoversAfterSinglePenaltyWindow) {
  SessionCreationBudget budget(3, milliseconds(25));
  for (int i = 0; i < 16; ++i) {
    budget.ForceReserve();
  }
  for (int i = 0; i < 16; ++i) {
    budget.OnFailure(kBaseTime);
  }

  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(24)));
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime), kBaseTime + milliseconds(25));

  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(25)));
  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(25)));
  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(25)));
  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(25)));
}

TEST(SessionCreationBudgetTest,
     BoundedBurstFailuresPreserveRemainingInFlightReservations) {
  SessionCreationBudget budget(2, milliseconds(25));
  for (int i = 0; i < 4; ++i) {
    budget.ForceReserve();
  }
  // Three of the four forced reservations fail; one remains in flight.
  for (int i = 0; i < 3; ++i) {
    budget.OnFailure(kBaseTime);
  }
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime), kBaseTime + milliseconds(25));

  // Once the two bounded penalty tokens expire, only 1 slot is free because
  // the fourth reservation is still in flight.
  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(25)));
  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(25)));

  budget.OnSuccess();
  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(25)));
}

TEST(SessionCreationBudgetTest,
     UpdateConfigAppliesPositiveValuesAndKeepsTokenOrder) {
  SessionCreationBudget budget(2, milliseconds(100));
  ASSERT_TRUE(budget.TryReserve(kBaseTime));
  ASSERT_TRUE(budget.TryReserve(kBaseTime));
  budget.OnFailure(kBaseTime);  // expires at +100ms

  // Non-positive config updates are ignored and preserve the prior penalty.
  for (auto const& [secs, nanos] :
       std::vector<std::pair<std::int64_t, std::int32_t>>{
           {-1, 0}, {0, 0}, {0, -1}}) {
    google::bigtable::v2::SessionClientConfiguration::SessionPoolConfiguration
        ignored;
    ignored.set_new_session_creation_budget(0);
    ignored.mutable_new_session_creation_penalty()->set_seconds(secs);
    ignored.mutable_new_session_creation_penalty()->set_nanos(nanos);
    budget.UpdateConfig(ignored);
    EXPECT_EQ(budget.max_concurrent_requests(), 2);
  }
  budget.OnFailure(kBaseTime + milliseconds(10));  // still 100ms -> +110ms
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(10)),
            kBaseTime + milliseconds(100));
  ASSERT_TRUE(budget.TryReserve(kBaseTime + milliseconds(100)));
  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(109)));
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(100)),
            kBaseTime + milliseconds(110));
  // Re-establish one +100ms penalty token and one in-flight reservation.
  ASSERT_TRUE(budget.TryReserve(kBaseTime + milliseconds(110)));
  TimePoint const t1 = kBaseTime + milliseconds(110);
  budget.OnFailure(t1);  // expires at t1 + 100ms

  google::bigtable::v2::SessionClientConfiguration::SessionPoolConfiguration
      cfg;
  cfg.set_new_session_creation_budget(2);
  cfg.mutable_new_session_creation_penalty()->set_seconds(0);
  cfg.mutable_new_session_creation_penalty()->set_nanos(20'000'000);  // 20ms
  budget.UpdateConfig(cfg);

  // Shorter penalty inserted before the earlier t1 + 100ms token.
  budget.OnFailure(t1 + milliseconds(5));  // expires at t1 + 25ms
  EXPECT_EQ(budget.NextAvailableTime(t1 + milliseconds(5)),
            t1 + milliseconds(25));
  EXPECT_FALSE(budget.TryReserve(t1 + milliseconds(24)));
  EXPECT_TRUE(budget.TryReserve(t1 + milliseconds(25)));
}

TEST(SessionCreationBudgetTest,
     NextAvailableTimeAccountsForShrunkBudgetAndCappedPenalty) {
  SessionCreationBudget budget(3, milliseconds(50));
  ASSERT_TRUE(budget.TryReserve(kBaseTime));
  ASSERT_TRUE(budget.TryReserve(kBaseTime));
  budget.OnFailure(kBaseTime);                     // expires at +50ms
  budget.OnFailure(kBaseTime + milliseconds(20));  // expires at +70ms

  google::bigtable::v2::SessionClientConfiguration::SessionPoolConfiguration
      shrink;
  shrink.set_new_session_creation_budget(1);
  budget.UpdateConfig(shrink);
  // Both tokens must expire before active usage drops below 1.
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime), kBaseTime + milliseconds(70));
  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(69)));
  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(70)));

  // Extreme penalty duration is capped rather than overflowing int64 nanos.
  google::bigtable::v2::SessionClientConfiguration::SessionPoolConfiguration
      huge;
  huge.mutable_new_session_creation_penalty()->set_seconds(
      (std::numeric_limits<std::int64_t>::max)());
  budget.UpdateConfig(huge);
  budget.OnFailure(kBaseTime + milliseconds(70));
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(70)),
            kBaseTime + milliseconds(70) + hours(24 * 365));
}

TEST(SessionCreationBudgetTest, DefaultClockWrappersAndMaxTimePoint) {
  SessionCreationBudget budget(1, nanoseconds(1));
  ASSERT_TRUE(budget.TryReserve());
  budget.OnSuccess();
  ASSERT_TRUE(budget.TryReserve());
  budget.OnFailure();
  EXPECT_GE(budget.NextAvailableTime(), TimePoint{});

  SessionCreationBudget saturating(1, seconds(10));
  ASSERT_TRUE(saturating.TryReserve((TimePoint::max)()));
  saturating.OnFailure((TimePoint::max)());
  EXPECT_EQ(saturating.NextAvailableTime(kBaseTime), (TimePoint::max)());

  SessionCreationBudget min_time(1, seconds(10));
  ASSERT_TRUE(min_time.TryReserve((TimePoint::min)()));
  min_time.OnFailure((TimePoint::min)());
  EXPECT_EQ(min_time.NextAvailableTime((TimePoint::min)()),
            (TimePoint::min)() + seconds(10));
  EXPECT_FALSE(min_time.TryReserve((TimePoint::min)() + seconds(9)));
  EXPECT_TRUE(min_time.TryReserve((TimePoint::min)() + seconds(10)));
}

void UpdateAtomicMax(std::atomic<int>& target, int value) {
  int prev = target.load(std::memory_order_relaxed);
  while (value > prev && !target.compare_exchange_weak(
                             prev, value, std::memory_order_relaxed)) {
  }
}

void RunBoundedWorker(SessionCreationBudget& budget, int thread_id,
                      int iterations, std::atomic<int>& in_flight,
                      std::atomic<int>& max_observed) {
  for (int i = 0; i < iterations; ++i) {
    if (!budget.TryReserve()) {
      (void)budget.NextAvailableTime();
      continue;
    }
    int const cur = in_flight.fetch_add(1, std::memory_order_relaxed) + 1;
    UpdateAtomicMax(max_observed, cur);
    in_flight.fetch_sub(1, std::memory_order_relaxed);
    if ((i + thread_id) % 3 == 0) {
      budget.OnFailure();
    } else {
      budget.OnSuccess();
    }
  }
}

void RunMixedWorker(SessionCreationBudget& budget, int thread_id,
                    int iterations) {
  for (int i = 0; i < iterations; ++i) {
    TimePoint const now = kBaseTime + nanoseconds(i * 1000);
    if (i % 5 == 0) {
      budget.ForceReserve();
      budget.OnFailure(now);
    } else if (budget.TryReserve(now)) {
      if ((i + thread_id) % 2 == 0) {
        budget.OnSuccess();
      } else {
        budget.OnFailure(now);
      }
    }
    if (i % 7 == 0) budget.OnSuccess();
    if (i % 11 == 0) {
      google::bigtable::v2::SessionClientConfiguration::SessionPoolConfiguration
          cfg;
      cfg.set_new_session_creation_budget(1 + ((i + thread_id) % 4));
      cfg.mutable_new_session_creation_penalty()->set_nanos(
          1000 * (1 + (thread_id % 3)));
      budget.UpdateConfig(cfg);
    }
    (void)budget.NextAvailableTime(now);
    EXPECT_GE(budget.max_concurrent_requests(), 1);
  }
}

TEST(SessionCreationBudgetTest, ConcurrentAccessRespectsBudget) {
  constexpr int kLimit = 4;
  constexpr int kThreads = 8;
  constexpr int kIterations = 500;

  SessionCreationBudget bounded(kLimit, nanoseconds(100));
  std::atomic<int> in_flight{0};
  std::atomic<int> max_observed{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      RunBoundedWorker(bounded, t, kIterations, in_flight, max_observed);
    });
  }
  for (std::thread& thread : threads) thread.join();
  EXPECT_LE(max_observed.load(std::memory_order_relaxed), kLimit);
}

TEST(SessionCreationBudgetTest, ConcurrentMixedOperations) {
  constexpr int kThreads = 8;
  constexpr int kIterations = 500;

  // Exercise all mutating and read-only methods concurrently under TSan.
  SessionCreationBudget mixed(2, milliseconds(1));
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] { RunMixedWorker(mixed, t, kIterations); });
  }
  for (std::thread& thread : threads) thread.join();
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

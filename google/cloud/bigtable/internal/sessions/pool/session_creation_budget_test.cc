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
#include <chrono>
#include <cstdint>
#include <limits>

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

  // Non-positive config updates are ignored.
  google::bigtable::v2::SessionClientConfiguration::SessionPoolConfiguration
      ignored;
  ignored.set_new_session_creation_budget(0);
  ignored.mutable_new_session_creation_penalty()->set_seconds(-1);
  budget.UpdateConfig(ignored);
  EXPECT_EQ(budget.max_concurrent_requests(), 2);

  google::bigtable::v2::SessionClientConfiguration::SessionPoolConfiguration
      cfg;
  cfg.set_new_session_creation_budget(2);
  cfg.mutable_new_session_creation_penalty()->set_seconds(0);
  cfg.mutable_new_session_creation_penalty()->set_nanos(20'000'000);  // 20ms
  budget.UpdateConfig(cfg);

  // Shorter penalty inserted before the earlier +100ms token.
  budget.OnFailure(kBaseTime + milliseconds(5));  // expires at +25ms
  EXPECT_EQ(budget.NextAvailableTime(kBaseTime + milliseconds(5)),
            kBaseTime + milliseconds(25));
  EXPECT_FALSE(budget.TryReserve(kBaseTime + milliseconds(24)));
  EXPECT_TRUE(budget.TryReserve(kBaseTime + milliseconds(25)));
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
  ASSERT_TRUE(saturating.TryReserve(TimePoint::max()));
  saturating.OnFailure(TimePoint::max());
  EXPECT_EQ(saturating.NextAvailableTime(kBaseTime), TimePoint::max());
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

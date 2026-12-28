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
#include <gmock/gmock.h>
#include <chrono>
#include <cmath>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ms = std::chrono::milliseconds;

TEST(DynamicDelayTest, ClampsBoundsAndSanitizesParameters) {
  DynamicDelay zero_min(ms(0), ms(5000));
  EXPECT_EQ(zero_min.min_delay(), ms(1));
  EXPECT_EQ(zero_min.max_delay(), ms(5000));
  EXPECT_EQ(zero_min.Value(), ms(1));

  DynamicDelay negative_min(ms(-50), ms(5000));
  EXPECT_EQ(negative_min.min_delay(), ms(1));
  EXPECT_EQ(negative_min.Value(), ms(1));

  DynamicDelay inverted(ms(500), ms(100));
  EXPECT_EQ(inverted.min_delay(), ms(500));
  EXPECT_EQ(inverted.max_delay(), ms(500));
  EXPECT_EQ(inverted.Value(), ms(500));

  DynamicDelay huge(ms::max(), ms::max());
  EXPECT_EQ(huge.min_delay(), DynamicDelay::kHardMaxDelay);
  EXPECT_EQ(huge.max_delay(), DynamicDelay::kHardMaxDelay);
  EXPECT_EQ(huge.Value(), DynamicDelay::kHardMaxDelay);

  // Per-call override clamping prevents signed overflow on extreme values and
  // honors `min_delay_ < min_override < Value()`.
  DynamicDelay normal(ms(250), DynamicDelay::kDefaultMaxDelay);
  EXPECT_EQ(normal.Value(ms::max()), DynamicDelay::kHardMaxDelay);
  EXPECT_EQ(normal.Value(ms(-100)), ms(250));
  EXPECT_EQ(normal.Value(ms(1000)), ms(1000));
  normal.Increase();
  ASSERT_GT(normal.Value(), ms(255));
  EXPECT_EQ(normal.Value(ms(255)), normal.Value());

  // Invalid percentiles fall back to 0.99.
  EXPECT_DOUBLE_EQ(DynamicDelay(ms(250), ms(5000), 0.0).target_percentile(),
                   0.99);
  EXPECT_DOUBLE_EQ(DynamicDelay(ms(250), ms(5000), -0.5).target_percentile(),
                   0.99);
  EXPECT_DOUBLE_EQ(DynamicDelay(ms(250), ms(5000), 1.0).target_percentile(),
                   0.99);
  EXPECT_DOUBLE_EQ(
      DynamicDelay(ms(250), ms(5000), std::numeric_limits<double>::quiet_NaN())
          .target_percentile(),
      0.99);
  EXPECT_DOUBLE_EQ(
      DynamicDelay(ms(250), ms(5000), std::numeric_limits<double>::infinity())
          .target_percentile(),
      0.99);
  EXPECT_DOUBLE_EQ(DynamicDelay(ms(250), ms(5000), 0.95).target_percentile(),
                   0.95);

  // Near-1 percentile keeps decrease_factor strictly below 1.0 (0.999999 cap)
  // so sustained fast traffic still decays from an elevated value.
  DynamicDelay near_one(ms(100), ms(5000), 0.99999999);
  near_one.Increase();
  ms const elevated = near_one.Value();
  ASSERT_GT(elevated, ms(100));
  for (int i = 0; i < 50000; ++i) near_one.Update(ms(10));
  EXPECT_LT(near_one.Value(), elevated);
}

TEST(DynamicDelayTest, MimdConvergesToTargetPercentile) {
  // Feed a synthetic distribution: 95% at 50ms, 5% at 500ms.
  // A P99 tracker should converge near 500ms; a P90 tracker with floor below
  // 50ms should converge near 50ms.
  DynamicDelay p99(ms(10), ms(5000), 0.99);
  DynamicDelay p90(ms(10), ms(5000), 0.90);

  for (int i = 0; i < 4000; ++i) {
    ms const sample = (i % 20 == 0) ? ms(500) : ms(50);
    p99.Update(sample);
    p90.Update(sample);
  }
  EXPECT_GE(p99.Value(), ms(400));
  EXPECT_LE(p99.Value(), ms(600));
  EXPECT_GE(p90.Value(), ms(40));
  EXPECT_LE(p90.Value(), ms(70));
}

TEST(DynamicDelayTest, UpdateBoundaryConditionsAndClamps) {
  // 1. Sub-millisecond precision: starting at 5ms (5,000us), one Increase()
  //    moves internal value_ns_ to ~5,236us (still rounding to 5ms). A 5,500us
  //    sample exceeds 5,236us and must advance generation (ms truncation would
  //    treat it as 5ms <= 5ms).
  DynamicDelay sub_ms(ms(5), ms(5000), 0.50);
  sub_ms.Increase();
  std::uint64_t const gen_after_inc = sub_ms.GetSnapshot().increase_generation;
  sub_ms.Update(std::chrono::microseconds(5500));
  EXPECT_EQ(sub_ms.GetSnapshot().increase_generation, gen_after_inc + 1);

  // 2. Exact equality `latency == value_ns_` decreases (does NOT increase).
  DynamicDelay eq_delay(ms(250), ms(5000), 0.50);
  std::uint64_t const eq_gen = eq_delay.GetSnapshot().increase_generation;
  eq_delay.Update(ms(250));
  EXPECT_EQ(eq_delay.GetSnapshot().increase_generation, eq_gen);

  // 3. `0ns` is a valid fast sample (decreases an elevated delay).
  DynamicDelay zero_ns(ms(100), ms(5000), 0.50);
  zero_ns.Increase();
  ms const raised = zero_ns.Value();
  ASSERT_GT(raised, ms(100));
  zero_ns.Update(std::chrono::nanoseconds(0));
  EXPECT_LT(zero_ns.Value(), raised);

  // 4. Floor clamping in `DecreaseLocked()`: many fast updates at floor must
  //    not drift `value_ns_` below `min_delay_ns_`, so a single `Increase()`
  //    immediately lifts `Value()` above `min_delay_`.
  DynamicDelay floor_clamp(ms(250), ms(5000), 0.50);
  for (int i = 0; i < 200; ++i) floor_clamp.Update(ms(1));
  floor_clamp.Increase();
  EXPECT_GT(floor_clamp.Value(), ms(250));

  // 5. Ceiling clamping in `IncreaseLocked()`: many increases past `max_delay_`
  //    must saturate `value_ns_` at `max_delay_ns_`, so a single fast update at
  //    p=0.50 immediately brings `Value()` below `max_delay_`.
  DynamicDelay max_clamp(ms(250), ms(300), 0.50);
  for (int i = 0; i < 200; ++i) max_clamp.Increase();
  ASSERT_EQ(max_clamp.Value(), ms(300));
  max_clamp.Update(ms(10));
  EXPECT_LT(max_clamp.Value(), ms(300));
}

TEST(DynamicDelayTest, GenerationCoalescingBurstAndSmallDelays) {
  // 1. Standard delay: 50 correlated stalls at the same generation apply ONE
  //    multiplicative step.
  DynamicDelay delay(ms(250), ms(60000));
  DynamicDelay reference(ms(250), ms(60000));
  reference.Increase();

  DynamicDelay::Snapshot const snap0 = delay.GetSnapshot();
  EXPECT_EQ(snap0.delay, ms(250));
  for (int i = 0; i < 50; ++i) {
    delay.IncreaseIfAtGeneration(snap0.increase_generation);
  }
  EXPECT_EQ(delay.Value(), reference.Value());
  EXPECT_EQ(delay.GetSnapshot().increase_generation,
            snap0.increase_generation + 1);

  // 2. Small delay (5ms): where 1.04729 * 5ms = 5.236ms rounds back to 5ms,
  //    generation coalescing STILL applies exactly ONE step per burst.
  DynamicDelay small_delay(ms(5), ms(60000));
  DynamicDelay::Snapshot const small_snap = small_delay.GetSnapshot();
  for (int i = 0; i < 50; ++i) {
    small_delay.IncreaseIfAtGeneration(small_snap.increase_generation);
  }
  EXPECT_EQ(small_delay.GetSnapshot().increase_generation,
            small_snap.increase_generation + 1);
  // 1 step on 5ms stays at 5ms (5.236ms), whereas 50 uncoalesced steps would
  // jump to ~50ms.
  EXPECT_EQ(small_delay.Value(), ms(5));
}

TEST(DynamicDelayTest, DecreasesDoNotSuppressPendingGenerationIncrease) {
  DynamicDelay delay(ms(250), ms(60000));
  // Raise above floor so decreases actually move `value_ns_`.
  for (int i = 0; i < 20; ++i) delay.Increase();
  DynamicDelay::Snapshot const snap = delay.GetSnapshot();
  ASSERT_GT(snap.delay, ms(500));

  // Unrelated fast samples decrease the delay but MUST NOT advance
  // `increase_generation`.
  for (int i = 0; i < 50; ++i) delay.Update(ms(10));
  EXPECT_EQ(delay.GetSnapshot().increase_generation, snap.increase_generation);
  ms const after_decreases = delay.Value();

  // The pending stall armed at `snap.increase_generation` still triggers
  // exactly one increase.
  delay.IncreaseIfAtGeneration(snap.increase_generation);
  EXPECT_GT(delay.Value(), after_decreases);
  EXPECT_EQ(delay.GetSnapshot().increase_generation,
            snap.increase_generation + 1);

  // A second stall from the same burst is coalesced.
  ms const after_first = delay.Value();
  delay.IncreaseIfAtGeneration(snap.increase_generation);
  EXPECT_EQ(delay.Value(), after_first);
}

TEST(DynamicDelayTest, NegativeLatencyIgnored) {
  // Use target_percentile = 0.50 so a single unguarded decrease would visibly
  // lower `Value()` from 262ms back to 250ms.
  DynamicDelay delay(ms(250), ms(60000), 0.50);
  delay.Increase();
  ms const before = delay.Value();
  ASSERT_GT(before, ms(250));
  for (int i = 0; i < 20; ++i) {
    delay.Update(std::chrono::nanoseconds(-1));
  }
  EXPECT_EQ(delay.Value(), before);
}

TEST(DynamicDelayTest, ConcurrentUpdatesAreThreadSafe) {
  DynamicDelay delay(ms(250), ms(60000));
  std::vector<std::thread> threads;
  threads.reserve(4);
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&delay, t] {
      for (int i = 0; i < 500; ++i) {
        DynamicDelay::Snapshot const snap = delay.GetSnapshot();
        if ((i + t) % 50 == 0) {
          delay.IncreaseIfAtGeneration(snap.increase_generation);
        } else {
          delay.Update(ms(20 + (i % 100)));
        }
        ms const v = delay.Value();
        EXPECT_GE(v, ms(250));
        EXPECT_LE(v, ms(60000));
      }
    });
  }
  for (auto& th : threads) th.join();
}

TEST(BucketDelayManagerTest, IsolatesBucketsAndCapsTrackedCount) {
  BucketDelayManager manager(ms(250), ms(60000), 0.95);
  EXPECT_DOUBLE_EQ(manager.target_percentile(), 0.95);
  EXPECT_EQ(manager.max_delay(), ms(60000));

  std::shared_ptr<DynamicDelay> a1 =
      manager.GetDelay("projects/_/buckets/bucket-a");
  std::shared_ptr<DynamicDelay> a2 =
      manager.GetDelay("projects/_/buckets/bucket-a");
  std::shared_ptr<DynamicDelay> b =
      manager.GetDelay("projects/_/buckets/bucket-b");
  ASSERT_NE(a1, nullptr);
  EXPECT_EQ(a1, a2);
  EXPECT_NE(a1, b);
  EXPECT_EQ(a1->min_delay(), ms(250));
  EXPECT_EQ(a1->max_delay(), ms(60000));
  EXPECT_DOUBLE_EQ(a1->target_percentile(), 0.95);

  a1->Increase();
  EXPECT_GT(a1->Value(), ms(250));
  EXPECT_EQ(b->Value(), ms(250));

  for (std::size_t i = 0; i < BucketDelayManager::kMaxTrackedBuckets + 50;
       ++i) {
    std::shared_ptr<DynamicDelay> d =
        manager.GetDelay("projects/_/buckets/b-" + std::to_string(i));
    ASSERT_NE(d, nullptr);
  }
  EXPECT_EQ(manager.TrackedBucketCount(),
            BucketDelayManager::kMaxTrackedBuckets);

  // Already-tracked bucket still returns its own isolated instance after cap.
  EXPECT_EQ(manager.GetDelay("projects/_/buckets/bucket-a"), a1);

  std::shared_ptr<DynamicDelay> overflow1 =
      manager.GetDelay("projects/_/buckets/overflow-1");
  std::shared_ptr<DynamicDelay> overflow2 =
      manager.GetDelay("projects/_/buckets/overflow-2");
  ASSERT_NE(overflow1, nullptr);
  EXPECT_EQ(overflow1, overflow2);
  EXPECT_NE(overflow1, a1);
  EXPECT_EQ(overflow1->Value(), ms(250));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/storage/internal/async/bidi_stream_budget.h"
#include <gtest/gtest.h>
#include <atomic>
#include <cstddef>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

TEST(BidiStreamBudgetTest, TryAcquireRespectsCapacityAndReleasesOnDestruction) {
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);
  EXPECT_EQ(budget->max_streams(), 2);
  EXPECT_EQ(budget->in_use(), 0);
  EXPECT_FALSE(budget->IsUnderPressure());

  {
    BidiStreamBudgetLease l1 = budget->TryAcquire();
    ASSERT_TRUE(l1.active());
    EXPECT_EQ(budget->in_use(), 1);
    EXPECT_FALSE(budget->IsUnderPressure());

    BidiStreamBudgetLease l2 = budget->TryAcquire();
    ASSERT_TRUE(l2.active());
    EXPECT_EQ(budget->in_use(), 2);
    EXPECT_TRUE(budget->IsUnderPressure());

    BidiStreamBudgetLease l3 = budget->TryAcquire();
    EXPECT_FALSE(l3.active());
    EXPECT_EQ(budget->in_use(), 2);
  }

  EXPECT_EQ(budget->in_use(), 0);
  EXPECT_FALSE(budget->IsUnderPressure());
}

TEST(BidiStreamBudgetTest, ZeroCapacityRejectsSecondaryButAllowsPrimary) {
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(0);
  EXPECT_EQ(budget->max_streams(), 0);
  EXPECT_TRUE(budget->IsUnderPressure());

  BidiStreamBudgetLease secondary = budget->TryAcquire();
  EXPECT_FALSE(secondary.active());
  EXPECT_EQ(budget->in_use(), 0);

  BidiStreamBudgetLease primary = budget->AcquirePrimary();
  EXPECT_TRUE(primary.active());
  EXPECT_EQ(budget->in_use(), 1);
  EXPECT_TRUE(budget->IsUnderPressure());

  primary.Release();
  EXPECT_EQ(budget->in_use(), 0);
}

TEST(BidiStreamBudgetTest, AcquirePrimaryCountsOvershootWithoutUnderflow) {
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);

  BidiStreamBudgetLease p1 = budget->AcquirePrimary();
  BidiStreamBudgetLease p2 = budget->AcquirePrimary();
  BidiStreamBudgetLease p3 = budget->AcquirePrimary();
  EXPECT_TRUE(p1.active());
  EXPECT_TRUE(p2.active());
  EXPECT_TRUE(p3.active());
  EXPECT_EQ(budget->in_use(), 3);
  EXPECT_TRUE(budget->IsUnderPressure());

  // Closing one primary still leaves 2 streams active, so secondary acquire
  // remains rejected rather than opening over capacity.
  p1.Release();
  EXPECT_EQ(budget->in_use(), 2);
  EXPECT_TRUE(budget->IsUnderPressure());
  EXPECT_FALSE(budget->TryAcquire().active());

  p2.Release();
  EXPECT_EQ(budget->in_use(), 1);
  EXPECT_FALSE(budget->IsUnderPressure());
  EXPECT_TRUE(budget->TryAcquire().active());
}

TEST(BidiStreamBudgetTest, LeaseMoveAndIdempotentRelease) {
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);
  BidiStreamBudgetLease l1 = budget->TryAcquire();
  ASSERT_TRUE(l1.active());
  EXPECT_EQ(budget->in_use(), 1);

  BidiStreamBudgetLease l2(std::move(l1));
  EXPECT_FALSE(l1.active());  // NOLINT(bugprone-use-after-move)
  EXPECT_TRUE(l2.active());
  EXPECT_EQ(budget->in_use(), 1);

  BidiStreamBudgetLease l3 = budget->TryAcquire();
  ASSERT_TRUE(l3.active());
  EXPECT_EQ(budget->in_use(), 2);

  // Move-assigning over an active lease releases the overwritten slot.
  l3 = std::move(l2);
  EXPECT_FALSE(l2.active());  // NOLINT(bugprone-use-after-move)
  EXPECT_TRUE(l3.active());
  EXPECT_EQ(budget->in_use(), 1);

  // Move-assigning an empty lease over an active lease releases its slot.
  l3 = BidiStreamBudgetLease{};
  EXPECT_FALSE(l3.active());
  EXPECT_EQ(budget->in_use(), 0);

  // Releasing an already-inactive lease is a no-op.
  l3.Release();
  l3.Release();
  EXPECT_FALSE(l3.active());
  EXPECT_EQ(budget->in_use(), 0);
}

TEST(BidiStreamBudgetTest, LeaseSafeToDestroyAfterBudget) {
  BidiStreamBudgetLease lease;
  {
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(1);
    lease = budget->TryAcquire();
    ASSERT_TRUE(lease.active());
  }
  EXPECT_TRUE(lease.active());
  lease.Release();
  EXPECT_FALSE(lease.active());
}

TEST(BidiStreamBudgetTest, ConcurrentTryAcquireNeverExceedsCap) {
  std::size_t constexpr kMaxStreams = 8;
  int constexpr kThreads = 8;
  int constexpr kIterations = 500;
  std::shared_ptr<BidiStreamBudget> budget =
      BidiStreamBudget::Create(kMaxStreams);
  std::atomic<std::size_t> max_observed{0};

  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&]() {
      for (int i = 0; i < kIterations; ++i) {
        BidiStreamBudgetLease lease = budget->TryAcquire();
        if (!lease.active()) continue;
        std::size_t const cur = budget->in_use();
        std::size_t prev = max_observed.load(std::memory_order_relaxed);
        while (cur > prev && !max_observed.compare_exchange_weak(prev, cur)) {
        }
        lease.Release();
      }
    });
  }
  for (std::thread& w : workers) w.join();

  EXPECT_LE(max_observed.load(), kMaxStreams);
  EXPECT_EQ(budget->in_use(), 0);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

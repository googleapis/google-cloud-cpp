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
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

// Blocks each caller until `count` threads have arrived, then releases all.
class StartBarrier {
 public:
  explicit StartBarrier(std::size_t count) : remaining_(count) {}

  void Wait() {
    std::unique_lock<std::mutex> lk(mu_);
    if (--remaining_ == 0) {
      cv_.notify_all();
      return;
    }
    cv_.wait(lk, [this] { return remaining_ == 0; });
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::size_t remaining_;
};

template <typename Task>
void RunConcurrently(std::size_t n, Task const& task) {
  StartBarrier barrier(n);
  std::vector<std::thread> workers;
  workers.reserve(n);
  for (std::size_t i = 0; i != n; ++i) {
    workers.emplace_back([&barrier, &task, i] {
      barrier.Wait();
      task(i);
    });
  }
  for (std::thread& w : workers) w.join();
}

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

TEST(BidiStreamBudgetTest, UnlimitedCapacityAllowsSecondaryStreams) {
  std::size_t constexpr kUnlimited = (std::numeric_limits<std::size_t>::max)();
  std::shared_ptr<BidiStreamBudget> budget =
      BidiStreamBudget::Create(kUnlimited);
  EXPECT_EQ(budget->max_streams(), kUnlimited);
  EXPECT_FALSE(budget->IsUnderPressure());

  BidiStreamBudgetLease l1 = budget->TryAcquire();
  BidiStreamBudgetLease l2 = budget->TryAcquire();
  EXPECT_TRUE(l1.active());
  EXPECT_TRUE(l2.active());
  EXPECT_EQ(budget->in_use(), 2);
  EXPECT_FALSE(budget->IsUnderPressure());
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
  std::shared_ptr<BidiStreamBudget> budget_a = BidiStreamBudget::Create(2);
  std::shared_ptr<BidiStreamBudget> budget_b = BidiStreamBudget::Create(2);

  BidiStreamBudgetLease l1 = budget_a->TryAcquire();
  ASSERT_TRUE(l1.active());
  EXPECT_EQ(budget_a->in_use(), 1);

  BidiStreamBudgetLease l2(std::move(l1));
  EXPECT_FALSE(l1.active());  // NOLINT(bugprone-use-after-move)
  EXPECT_TRUE(l2.active());
  EXPECT_EQ(budget_a->in_use(), 1);

  BidiStreamBudgetLease l3 = budget_b->TryAcquire();
  ASSERT_TRUE(l3.active());
  EXPECT_EQ(budget_b->in_use(), 1);

  // Move-assigning over an active lease releases l3's original budget slot
  // while keeping l2's budget slot held by l3.
  l3 = std::move(l2);
  EXPECT_FALSE(l2.active());  // NOLINT(bugprone-use-after-move)
  EXPECT_TRUE(l3.active());
  EXPECT_EQ(budget_b->in_use(), 0);
  EXPECT_EQ(budget_a->in_use(), 1);

  // Self-move-assignment through an alias leaves the lease active.
  BidiStreamBudgetLease& alias = l3;
  l3 = std::move(alias);
  EXPECT_TRUE(l3.active());
  EXPECT_EQ(budget_a->in_use(), 1);

  // Move-assigning an empty lease over an active lease releases its slot.
  l3 = BidiStreamBudgetLease{};
  EXPECT_FALSE(l3.active());
  EXPECT_EQ(budget_a->in_use(), 0);

  // Releasing a fresh active lease clears active() and drops in_use() to 0;
  // a second Release() call is an idempotent no-op.
  BidiStreamBudgetLease fresh = budget_a->TryAcquire();
  ASSERT_TRUE(fresh.active());
  EXPECT_EQ(budget_a->in_use(), 1);
  fresh.Release();
  EXPECT_FALSE(fresh.active());
  EXPECT_EQ(budget_a->in_use(), 0);
  fresh.Release();
  EXPECT_FALSE(fresh.active());
  EXPECT_EQ(budget_a->in_use(), 0);
}

TEST(BidiStreamBudgetTest, LeaseKeepsBudgetAliveAndDropsLastReference) {
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(1);
  std::weak_ptr<BidiStreamBudget> weak = budget;
  {
    BidiStreamBudgetLease lease = budget->TryAcquire();
    ASSERT_TRUE(lease.active());
    budget.reset();
    EXPECT_FALSE(weak.expired());
    EXPECT_EQ(weak.use_count(), 1);
  }  // ~BidiStreamBudgetLease() releases the slot and drops the last ref.
  EXPECT_TRUE(weak.expired());
}

TEST(BidiStreamBudgetTest, ConcurrentTryAcquireAdmitsExactlyMaxStreams) {
  std::size_t constexpr kMaxStreams = 4;
  std::size_t constexpr kThreads = 8;
  std::shared_ptr<BidiStreamBudget> budget =
      BidiStreamBudget::Create(kMaxStreams);
  std::vector<BidiStreamBudgetLease> leases(kThreads);
  std::vector<std::size_t> observed(kThreads, 0);

  RunConcurrently(kThreads, [&](std::size_t i) {
    leases[i] = budget->TryAcquire();
    observed[i] = budget->in_use();
  });

  std::size_t active = 0;
  for (std::size_t i = 0; i != kThreads; ++i) {
    active += leases[i].active() ? 1U : 0U;
    EXPECT_LE(observed[i], kMaxStreams);
  }
  EXPECT_EQ(active, kMaxStreams);
  EXPECT_EQ(budget->in_use(), kMaxStreams);
  EXPECT_FALSE(budget->TryAcquire().active());

  leases.clear();
  EXPECT_EQ(budget->in_use(), 0);
}

TEST(BidiStreamBudgetTest, ConcurrentTryAcquireWithinBudgetAlwaysSucceeds) {
  std::size_t constexpr kMaxStreams = 8;
  std::size_t constexpr kThreads = 8;
  std::size_t constexpr kIterations = 500;
  std::shared_ptr<BidiStreamBudget> budget =
      BidiStreamBudget::Create(kMaxStreams);
  std::vector<std::size_t> admitted(kThreads, 0);
  std::vector<std::size_t> peaks(kThreads, 0);

  RunConcurrently(kThreads, [&](std::size_t i) {
    std::size_t local_admitted = 0;
    std::size_t local_peak = 0;
    for (std::size_t iter = 0; iter != kIterations; ++iter) {
      BidiStreamBudgetLease lease = budget->TryAcquire();
      local_peak = (std::max)(local_peak, budget->in_use());
      local_admitted += lease.active() ? 1U : 0U;
    }
    admitted[i] = local_admitted;
    peaks[i] = local_peak;
  });

  for (std::size_t i = 0; i != kThreads; ++i) {
    EXPECT_EQ(admitted[i], kIterations);
    EXPECT_LE(peaks[i], kMaxStreams);
  }
  EXPECT_EQ(budget->in_use(), 0);
}

TEST(BidiStreamBudgetTest, ConcurrentTryAcquireNeverExceedsCap) {
  std::size_t constexpr kMaxStreams = 4;
  std::size_t constexpr kThreads = 8;
  std::size_t constexpr kIterations = 500;
  std::shared_ptr<BidiStreamBudget> budget =
      BidiStreamBudget::Create(kMaxStreams);
  std::vector<std::size_t> peaks(kThreads, 0);

  RunConcurrently(kThreads, [&](std::size_t i) {
    std::size_t local_peak = 0;
    for (std::size_t iter = 0; iter != kIterations; ++iter) {
      BidiStreamBudgetLease lease = budget->TryAcquire();
      local_peak = (std::max)(local_peak, budget->in_use());
      std::this_thread::yield();
      lease.Release();
    }
    peaks[i] = local_peak;
  });

  for (std::size_t i = 0; i != kThreads; ++i) {
    EXPECT_LE(peaks[i], kMaxStreams);
  }
  EXPECT_EQ(budget->in_use(), 0);
}

TEST(BidiStreamBudgetTest, ConcurrentAcquirePrimaryAndTryAcquireAtCapacity) {
  std::size_t constexpr kMaxStreams = 2;
  std::size_t constexpr kThreads = 8;
  std::shared_ptr<BidiStreamBudget> budget =
      BidiStreamBudget::Create(kMaxStreams);
  BidiStreamBudgetLease primary = budget->AcquirePrimary();
  BidiStreamBudgetLease secondary = budget->TryAcquire();
  ASSERT_TRUE(primary.active());
  ASSERT_TRUE(secondary.active());

  std::vector<BidiStreamBudgetLease> leases(kThreads);
  RunConcurrently(kThreads, [&](std::size_t i) {
    leases[i] = i % 2 == 0 ? budget->AcquirePrimary() : budget->TryAcquire();
  });

  for (std::size_t i = 0; i != kThreads; ++i) {
    EXPECT_EQ(leases[i].active(), i % 2 == 0);
  }
  EXPECT_EQ(budget->in_use(), kMaxStreams + kThreads / 2);
  EXPECT_FALSE(budget->TryAcquire().active());

  leases.clear();
  EXPECT_EQ(budget->in_use(), kMaxStreams);
  EXPECT_FALSE(budget->TryAcquire().active());

  secondary.Release();
  EXPECT_EQ(budget->in_use(), 1);
  EXPECT_TRUE(budget->TryAcquire().active());

  primary.Release();
  EXPECT_EQ(budget->in_use(), 0);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

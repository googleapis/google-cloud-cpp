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

#include "google/cloud/bigtable/internal/sessions/pool/pool_sizer.h"
#include "google/bigtable/v2/session.pb.h"
#include <gtest/gtest.h>
#include <cstddef>
#include <limits>
#include <thread>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

using SessionPoolConfig =
    google::bigtable::v2::SessionClientConfiguration::SessionPoolConfiguration;

TEST(ComputeDesiredPoolCapacityTest, FormulaAndEdgeCases) {
  // EffectivePending = ceil(25 / 10) = 3; SessionsInUse = 13;
  // IdleHeadroom = max(1, ceil(13 * 0.2)) = 3; Desired = 16.
  EXPECT_EQ(ComputeDesiredPoolCapacity(/*in_use_count=*/10,
                                       /*pending_count=*/25,
                                       /*new_session_queue_length=*/10,
                                       /*headroom_ratio=*/0.2,
                                       /*min_sessions=*/4,
                                       /*max_sessions=*/64),
            16U);

  // Zero queue length falls back to kDefaultNewSessionQueueLength (10).
  EXPECT_EQ(ComputeDesiredPoolCapacity(10, 25, 0, 0.2, 4, 64), 16U);

  // Clamps to min and max; inverted bounds raise effective_max to min.
  EXPECT_EQ(ComputeDesiredPoolCapacity(0, 0, 10, 0.2, 4, 64), 4U);
  EXPECT_EQ(ComputeDesiredPoolCapacity(100, 50, 10, 0.2, 4, 64), 64U);
  EXPECT_EQ(ComputeDesiredPoolCapacity(0, 0, 10, 0.2, 8, 2), 8U);
  EXPECT_EQ(ComputeDesiredPoolCapacity(0, 0, 10, 0.2, 0, 0), 0U);

  // Negative and non-finite headroom ratios fall back to 0 (IdleHeadroom = 1).
  double const nan = std::numeric_limits<double>::quiet_NaN();
  double const inf = std::numeric_limits<double>::infinity();
  EXPECT_EQ(ComputeDesiredPoolCapacity(10, 0, 10, -0.5, 1, 64), 11U);
  EXPECT_EQ(ComputeDesiredPoolCapacity(10, 0, 10, nan, 1, 64), 11U);
  EXPECT_EQ(ComputeDesiredPoolCapacity(10, 0, 10, inf, 1, 64), 11U);

  // Saturates cleanly without integer or float-to-integer overflow.
  std::size_t const max_sz = (std::numeric_limits<std::size_t>::max)();
  double const max_dbl = (std::numeric_limits<double>::max)();
  EXPECT_EQ(ComputeDesiredPoolCapacity(max_sz, max_sz, 10, 0.5, 1, 64), 64U);
  EXPECT_EQ(ComputeDesiredPoolCapacity(1, max_sz, 1, 0.5, 1, max_sz), max_sz);
  EXPECT_EQ(ComputeDesiredPoolCapacity(10, 0, 10, max_dbl, 1, 64), 64U);
  EXPECT_EQ(ComputeDesiredPoolCapacity(10, 0, 10, max_dbl, 1, max_sz), max_sz);
}

TEST(PoolSizerTest, EvaluatesScalingDeltaAndAccountsForConnecting) {
  PoolSizer sizer(/*min_sessions=*/1, /*max_sessions=*/10, /*headroom=*/0.2F,
                  /*new_session_queue_length=*/10);
  EXPECT_EQ(sizer.GetScaleDelta(/*ready_count=*/2, /*connecting_count=*/0,
                                /*in_use_count=*/4, /*pending_count=*/0),
            3);
  EXPECT_EQ(sizer.GetScaleDelta(/*ready_count=*/2, /*connecting_count=*/2,
                                /*in_use_count=*/4, /*pending_count=*/0),
            1);
  EXPECT_EQ(sizer.GetScaleDelta(/*ready_count=*/5, /*connecting_count=*/2,
                                /*in_use_count=*/4, /*pending_count=*/0),
            0);
}

TEST(PoolSizerTest, ClampsToMinimumAndMaximumBounds) {
  PoolSizer sizer_min(2, 10, 0.2F, 10);
  EXPECT_EQ(sizer_min.GetScaleDelta(/*ready_count=*/1, /*connecting_count=*/0,
                                    /*in_use_count=*/0, /*pending_count=*/0),
            1);

  PoolSizer sizer_max(1, 5, 0.2F, 10);
  EXPECT_EQ(sizer_max.GetScaleDelta(/*ready_count=*/2, /*connecting_count=*/0,
                                    /*in_use_count=*/100, /*pending_count=*/0),
            3);
}

TEST(PoolSizerTest, DefaultConstructorOverloadAndPendingQueue) {
  PoolSizer sizer(1, 20);
  EXPECT_EQ(sizer.min_sessions(), 1);
  EXPECT_EQ(sizer.max_sessions(), 20);
  EXPECT_FLOAT_EQ(sizer.headroom(), PoolSizer::kDefaultHeadroom);
  EXPECT_EQ(sizer.new_session_queue_length(),
            PoolSizer::kDefaultNewSessionQueueLength);
  EXPECT_EQ(sizer.GetScaleDelta(/*ready_count=*/5, /*connecting_count=*/1,
                                /*in_use_count=*/10, /*pending_count=*/20),
            8);
}

TEST(PoolSizerTest, SanitizesConstructorAndGetScaleDeltaInputs) {
  PoolSizer sizer(/*min_sessions=*/-3, /*max_sessions=*/-1,
                  std::numeric_limits<float>::quiet_NaN(),
                  /*new_session_queue_length=*/0);
  EXPECT_EQ(sizer.min_sessions(), 0);
  EXPECT_EQ(sizer.max_sessions(), 0);
  EXPECT_FLOAT_EQ(sizer.headroom(), 0.0F);
  EXPECT_EQ(sizer.new_session_queue_length(), 1);
  EXPECT_EQ(sizer.GetScaleDelta(-5, -2, -1, -1), 0);

  PoolSizer inverted(/*min_sessions=*/6, /*max_sessions=*/2,
                     /*headroom=*/-0.5F, /*new_session_queue_length=*/-4);
  EXPECT_EQ(inverted.min_sessions(), 6);
  EXPECT_EQ(inverted.max_sessions(), 6);
  EXPECT_FLOAT_EQ(inverted.headroom(), 0.0F);
  EXPECT_EQ(inverted.new_session_queue_length(), 1);

  int const int_max = (std::numeric_limits<int>::max)();
  EXPECT_EQ(inverted.GetScaleDelta(-10, -10, 0, 0), 6);
  EXPECT_EQ(inverted.GetScaleDelta(int_max, int_max, int_max, int_max), 0);
}

TEST(PoolSizerTest, UpdatesConfigurationDynamicallyAndPreservesInvariant) {
  PoolSizer sizer(1, 5, 0.2F, 10);

  SessionPoolConfig config;
  config.set_min_session_count(3);
  config.set_max_session_count(8);
  config.set_headroom(0.5F);
  config.set_new_session_queue_length(5);
  sizer.UpdateConfig(config);

  EXPECT_EQ(sizer.min_sessions(), 3);
  EXPECT_EQ(sizer.max_sessions(), 8);
  EXPECT_FLOAT_EQ(sizer.headroom(), 0.5F);
  EXPECT_EQ(sizer.new_session_queue_length(), 5);
  EXPECT_EQ(sizer.GetScaleDelta(/*ready_count=*/1, /*connecting_count=*/0,
                                /*in_use_count=*/2, /*pending_count=*/5),
            4);

  // Raising min without setting max lifts max_sessions to match min_sessions;
  // non-positive and non-finite fields are ignored.
  SessionPoolConfig partial;
  partial.set_min_session_count(12);
  partial.set_max_session_count(0);
  partial.set_headroom(std::numeric_limits<float>::infinity());
  partial.set_new_session_queue_length(-2);
  sizer.UpdateConfig(partial);

  EXPECT_EQ(sizer.min_sessions(), 12);
  EXPECT_EQ(sizer.max_sessions(), 12);
  EXPECT_FLOAT_EQ(sizer.headroom(), 0.5F);
  EXPECT_EQ(sizer.new_session_queue_length(), 5);

  // Setting max below existing min clamps max to min.
  SessionPoolConfig lower_max;
  lower_max.set_max_session_count(4);
  lower_max.set_headroom(std::numeric_limits<float>::quiet_NaN());
  sizer.UpdateConfig(lower_max);
  EXPECT_EQ(sizer.min_sessions(), 12);
  EXPECT_EQ(sizer.max_sessions(), 12);
  EXPECT_FLOAT_EQ(sizer.headroom(), 0.5F);
}

void RunSizerReader(PoolSizer const& sizer, int iterations) {
  for (int i = 0; i < iterations; ++i) {
    int const delta = sizer.GetScaleDelta(i % 5, 1, i % 16, i % 30);
    EXPECT_GE(delta, 0);
    EXPECT_LE(delta, 32);
  }
}

void RunSizerWriter(PoolSizer& sizer, int iterations) {
  for (int i = 0; i < iterations; ++i) {
    SessionPoolConfig cfg;
    cfg.set_min_session_count(1 + (i % 4));
    cfg.set_max_session_count(8 + (i % 25));
    cfg.set_headroom(0.25F);
    cfg.set_new_session_queue_length(1 + (i % 10));
    sizer.UpdateConfig(cfg);
  }
}

TEST(PoolSizerTest, ConcurrentUpdateAndGetScaleDelta) {
  PoolSizer sizer(1, 16);
  constexpr int kIterations = 200;
  std::vector<std::thread> threads;
  threads.emplace_back([&] { RunSizerWriter(sizer, kIterations); });
  threads.emplace_back([&] { RunSizerReader(sizer, kIterations); });
  threads.emplace_back([&] { RunSizerReader(sizer, kIterations); });
  for (std::thread& t : threads) t.join();
  EXPECT_LE(sizer.min_sessions(), sizer.max_sessions());
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

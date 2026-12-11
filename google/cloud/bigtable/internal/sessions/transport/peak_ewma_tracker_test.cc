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

#include "google/cloud/bigtable/internal/sessions/transport/peak_ewma_tracker.h"
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <memory>
#include <thread>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

double ToDoubleMs(std::chrono::nanoseconds d) {
  return std::chrono::duration<double, std::milli>(d).count();
}

double MsToDoubleNs(double ms) { return ms * 1e6; }

TEST(PeakEwmaTrackerTest, InitialState) {
  PeakEwmaTracker tracker;
  EXPECT_EQ(tracker.active_requests(), 0);
  EXPECT_EQ(tracker.GetCurrentEwma(), std::chrono::nanoseconds(0));
  EXPECT_NEAR(tracker.GetScore(), MsToDoubleNs(1.0), 1.0);
}

TEST(PeakEwmaTrackerTest, TracksActiveRequestsAndFailures) {
  PeakEwmaTracker tracker(std::chrono::seconds(1));
  PeakEwmaTracker::TimePoint const t0(std::chrono::seconds(100));

  tracker.OnRequestStart();
  EXPECT_EQ(tracker.active_requests(), 1);
  tracker.OnRequestStart();
  EXPECT_EQ(tracker.active_requests(), 2);

  // Failing a request decrements active count without updating latency EWMA.
  tracker.OnRequestFailed();
  EXPECT_EQ(tracker.active_requests(), 1);
  EXPECT_EQ(tracker.GetCurrentEwma(t0), std::chrono::nanoseconds(0));

  tracker.OnRequestComplete(std::chrono::milliseconds(10), t0);
  EXPECT_EQ(tracker.active_requests(), 0);
  EXPECT_EQ(tracker.GetCurrentEwma(t0), std::chrono::milliseconds(10));

  // Extra completions never underflow active_requests below 0.
  tracker.OnRequestComplete(std::chrono::milliseconds(10), t0);
  EXPECT_EQ(tracker.active_requests(), 0);
}

TEST(PeakEwmaTrackerTest, UpdatesEwmaAndScore) {
  PeakEwmaTracker::TimePoint const t0(std::chrono::seconds(100));
  PeakEwmaTracker tracker(std::chrono::seconds(1));

  tracker.OnRequestComplete(std::chrono::milliseconds(100), t0);
  EXPECT_EQ(tracker.GetCurrentEwma(t0), std::chrono::milliseconds(100));
  EXPECT_NEAR(tracker.GetScore(t0), MsToDoubleNs(100.0), 1.0);

  PeakEwmaTracker::TimePoint const t1 = t0 + std::chrono::seconds(1);
  double const expected_decayed_ms = 100.0 * std::exp(-1.0);
  EXPECT_NEAR(ToDoubleMs(tracker.GetCurrentEwma(t1)), expected_decayed_ms,
              0.01);
  EXPECT_NEAR(tracker.GetScore(t1), MsToDoubleNs(expected_decayed_ms), 1000.0);
}

TEST(PeakEwmaTrackerTest, PeakBehaviorAndOutOfOrderTimestamps) {
  PeakEwmaTracker::TimePoint const t0(std::chrono::seconds(100));
  PeakEwmaTracker tracker(std::chrono::seconds(1));

  tracker.OnRequestComplete(std::chrono::milliseconds(100), t0);

  // Lower in-order sample blends toward the sample using standard Peak-EWMA.
  PeakEwmaTracker::TimePoint const t1 = t0 + std::chrono::seconds(1);
  double const weight = std::exp(-1.0);
  tracker.OnRequestComplete(std::chrono::milliseconds(10), t1);
  double const expected_blended_ms = 100.0 * weight + 10.0 * (1.0 - weight);
  EXPECT_NEAR(ToDoubleMs(tracker.GetCurrentEwma(t1)), expected_blended_ms,
              0.01);

  // Older timestamp does not regress the stored update time or decay backward,
  // and decays incoming out-of-order latency forward to last_update_time_.
  PeakEwmaTracker::TimePoint const earlier = t0;
  tracker.OnRequestComplete(std::chrono::milliseconds(5), earlier);
  EXPECT_NEAR(ToDoubleMs(tracker.GetCurrentEwma(t1)), expected_blended_ms,
              0.01);

  tracker.OnRequestComplete(std::chrono::milliseconds(200), earlier);
  double const expected_out_of_order_ms = 200.0 * weight;
  EXPECT_NEAR(ToDoubleMs(tracker.GetCurrentEwma(t1)), expected_out_of_order_ms,
              0.01);

  // Higher in-order sample immediately supersedes the current estimate.
  PeakEwmaTracker::TimePoint const t2 = t1 + std::chrono::seconds(1);
  tracker.OnRequestComplete(std::chrono::milliseconds(200), t2);
  EXPECT_EQ(tracker.GetCurrentEwma(t2), std::chrono::milliseconds(200));
}

TEST(PeakEwmaTrackerTest, ScoreFloorAcrossIdleDecayAndSubMillisecondSamples) {
  PeakEwmaTracker::TimePoint const t0(std::chrono::seconds(100));
  PeakEwmaTracker tracker(std::chrono::seconds(1));

  tracker.OnRequestComplete(std::chrono::nanoseconds(0), t0);
  EXPECT_DOUBLE_EQ(tracker.GetScore(t0), MsToDoubleNs(1.0));
  tracker.OnRequestComplete(std::chrono::nanoseconds(1), t0);
  EXPECT_DOUBLE_EQ(tracker.GetScore(t0), MsToDoubleNs(1.0));

  tracker.OnRequestComplete(std::chrono::milliseconds(100), t0);
  tracker.OnRequestStart();
  for (int const idle_seconds : {30, 100, 1000}) {
    PeakEwmaTracker::TimePoint const later =
        t0 + std::chrono::seconds(idle_seconds);
    EXPECT_DOUBLE_EQ(tracker.GetScore(later), MsToDoubleNs(2.0))
        << "idle_seconds=" << idle_seconds;
  }
}

TEST(PeakEwmaTrackerTest, NegativeInputsExtremeTimePointsAndDefaultClock) {
  PeakEwmaTracker::TimePoint const t0 = PeakEwmaTracker::TimePoint::min();
  PeakEwmaTracker::TimePoint const t1 = PeakEwmaTracker::TimePoint::max();
  PeakEwmaTracker tracker(std::chrono::seconds(-1));

  tracker.OnRequestComplete(std::chrono::milliseconds(-5), t0);
  EXPECT_EQ(tracker.GetCurrentEwma(t0), std::chrono::nanoseconds(0));

  // Negative decay time disables exponential decay without overflowing across
  // extreme TimePoint bounds.
  tracker.OnRequestComplete(std::chrono::milliseconds(50), t0);
  EXPECT_EQ(tracker.GetCurrentEwma(t1), std::chrono::milliseconds(50));

  tracker.SetDecayTime(std::chrono::seconds(1));
  tracker.OnRequestComplete(std::chrono::milliseconds(20), t1);
  EXPECT_EQ(tracker.GetCurrentEwma(t1), std::chrono::milliseconds(20));

  tracker.Reset();
  tracker.SetDecayTime(std::chrono::minutes(1));
  tracker.OnRequestStart();
  tracker.OnRequestComplete(std::chrono::milliseconds(100));
  EXPECT_EQ(tracker.active_requests(), 0);
  EXPECT_GT(tracker.GetCurrentEwma(), std::chrono::nanoseconds(0));
}

TEST(PeakEwmaTrackerTest, ScoreAccountsForActiveRequestsSetDecayAndReset) {
  PeakEwmaTracker::TimePoint const t0(std::chrono::seconds(100));
  PeakEwmaTracker tracker(std::chrono::seconds(1));

  tracker.OnRequestComplete(std::chrono::milliseconds(100), t0);
  tracker.OnRequestStart();
  tracker.OnRequestStart();
  EXPECT_NEAR(tracker.GetScore(t0), MsToDoubleNs(300.0), 1.0);

  // Zero decay disables exponential decay.
  tracker.SetDecayTime(std::chrono::nanoseconds(0));
  EXPECT_EQ(tracker.GetCurrentEwma(t0 + std::chrono::seconds(10)),
            std::chrono::milliseconds(100));

  tracker.Reset();
  EXPECT_EQ(tracker.active_requests(), 0);
  EXPECT_EQ(tracker.GetCurrentEwma(t0 + std::chrono::seconds(10)),
            std::chrono::nanoseconds(0));
}

TEST(PeakEwmaTrackerTest, ConcurrentUpdateAndReadDoesNotDoubleDecay) {
  PeakEwmaTracker::TimePoint const t0(std::chrono::seconds(100));
  PeakEwmaTracker::TimePoint const t1 = t0 + std::chrono::seconds(1);
  double const weight = std::exp(-1.0);
  double const expected_before_ms = 100.0 * weight;
  double const expected_after_ms = 100.0 * weight + 10.0 * (1.0 - weight);

  constexpr std::size_t kNumTrackers = 256;
  std::vector<std::unique_ptr<PeakEwmaTracker>> trackers;
  trackers.reserve(kNumTrackers);
  for (std::size_t i = 0; i < kNumTrackers; ++i) {
    auto tracker = std::make_unique<PeakEwmaTracker>(std::chrono::seconds(1));
    tracker->OnRequestComplete(std::chrono::milliseconds(100), t0);
    trackers.push_back(std::move(tracker));
  }

  std::atomic<bool> reader_ready{false};
  std::atomic<std::size_t> current_idx{0};
  std::thread reader([&] {
    reader_ready.store(true, std::memory_order_release);
    while (true) {
      std::size_t const idx = current_idx.load(std::memory_order_acquire);
      if (idx >= kNumTrackers) break;
      double const observed_ms = ToDoubleMs(trackers[idx]->GetCurrentEwma(t1));
      EXPECT_TRUE(std::abs(observed_ms - expected_before_ms) <= 0.01 ||
                  std::abs(observed_ms - expected_after_ms) <= 0.01)
          << "observed_ms=" << observed_ms;
    }
  });

  while (!reader_ready.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  for (std::size_t i = 0; i < kNumTrackers; ++i) {
    current_idx.store(i, std::memory_order_release);
    trackers[i]->OnRequestComplete(std::chrono::milliseconds(10), t1);
  }
  current_idx.store(kNumTrackers, std::memory_order_release);
  reader.join();
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

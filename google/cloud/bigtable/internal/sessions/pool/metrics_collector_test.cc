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

#include "google/cloud/bigtable/internal/sessions/pool/metrics_collector.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/status.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Field;
using ::testing::IsEmpty;
using ::testing::Key;
using ::testing::Pair;

class MockMetricsExporter : public MetricsExporter {
 public:
  MOCK_METHOD(void, Export, (MetricsSnapshot const& snapshot), (override));
};

class CountingMetricsExporter : public MetricsExporter {
 public:
  explicit CountingMetricsExporter(std::atomic<int>& export_count)
      : export_count_(export_count) {}

  void Export(MetricsSnapshot const& snapshot) override {
    EXPECT_GE(snapshot.active_sessions, 0);
    EXPECT_GE(snapshot.queue_latency.p50, std::chrono::nanoseconds(0));
    EXPECT_GE(snapshot.stream_latency.p50, std::chrono::nanoseconds(0));
    export_count_.fetch_add(1, std::memory_order_relaxed);
  }

 private:
  std::atomic<int>& export_count_;
};

TEST(MetricsCollectorTest, CollectsAndExportsMetrics) {
  std::function<void()> export_task;
  auto mock_scheduler = [&](std::chrono::nanoseconds,
                            std::function<void()> task) {
    export_task = std::move(task);
  };

  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(mock_scheduler, std::chrono::seconds(5));
  auto mock_exporter = std::make_unique<MockMetricsExporter>();
  auto* mock_exporter_ptr = mock_exporter.get();
  collector->AddExporter(std::move(mock_exporter));

  collector->Start();
  ASSERT_TRUE(export_task != nullptr);

  collector->OnSessionCreated();
  collector->OnSessionCreated();
  collector->OnSessionClosed();

  collector->SetPendingQueueSize(3);
  collector->SetActiveCalls(5);

  collector->OnRequestStart();
  collector->OnRequestComplete(std::chrono::milliseconds(100),
                               google::cloud::Status());

  collector->OnRequestStart();
  collector->OnRequestComplete(
      std::chrono::milliseconds(200),
      google::cloud::internal::InvalidArgumentError("bad arg"));

  EXPECT_CALL(
      *mock_exporter_ptr,
      Export(
          AllOf(Field(&MetricsSnapshot::active_sessions, 1),
                Field(&MetricsSnapshot::pending_queue_size, 3),
                Field(&MetricsSnapshot::active_calls, 5),
                Field(&MetricsSnapshot::success_count, 1),
                Field(&MetricsSnapshot::server_cancelled_count, 0),
                Field(&MetricsSnapshot::error_counts,
                      Contains(Pair(google::cloud::StatusCode::kInvalidArgument,
                                    1))))));

  export_task();
}

TEST(MetricsCollectorTest, TracksServerCancelled) {
  std::function<void()> export_task;
  auto mock_scheduler = [&](std::chrono::nanoseconds,
                            std::function<void()> task) {
    export_task = std::move(task);
  };

  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(mock_scheduler, std::chrono::seconds(5));
  auto mock_exporter = std::make_unique<MockMetricsExporter>();
  auto* mock_exporter_ptr = mock_exporter.get();
  collector->AddExporter(std::move(mock_exporter));

  collector->Start();
  ASSERT_TRUE(export_task != nullptr);

  collector->OnRequestStart();
  collector->OnRequestComplete(
      std::chrono::milliseconds(100),
      google::cloud::internal::CancelledError("server cancelled"),
      /*is_server_cancelled=*/true);

  EXPECT_CALL(
      *mock_exporter_ptr,
      Export(
          AllOf(Field(&MetricsSnapshot::server_cancelled_count, 1),
                Field(&MetricsSnapshot::error_counts,
                      Contains(Key(google::cloud::StatusCode::kCancelled))))));

  export_task();
}

TEST(MetricsCollectorTest, ComputesQueueAndStreamPercentiles) {
  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(nullptr);

  LatencyPercentiles const empty_queue = collector->GetQueuePercentiles();
  EXPECT_EQ(empty_queue.p50, std::chrono::nanoseconds(0));
  EXPECT_EQ(empty_queue.p99, std::chrono::nanoseconds(0));

  for (int i = 1; i <= 101; ++i) {
    collector->OnRequestStart();
    collector->OnRequestComplete(std::chrono::milliseconds(i),
                                 std::chrono::milliseconds(i * 10),
                                 google::cloud::Status());
  }

  LatencyPercentiles const queue = collector->GetQueuePercentiles();
  EXPECT_EQ(queue.p50, std::chrono::milliseconds(51));
  EXPECT_EQ(queue.p90, std::chrono::milliseconds(91));
  EXPECT_EQ(queue.p99, std::chrono::milliseconds(100));
  EXPECT_EQ(queue.p999, std::chrono::milliseconds(101));

  LatencyPercentiles const stream = collector->GetStreamPercentiles();
  EXPECT_EQ(stream.p50, std::chrono::milliseconds(510));
  EXPECT_EQ(stream.p90, std::chrono::milliseconds(910));
  EXPECT_EQ(stream.p99, std::chrono::milliseconds(1000));
  EXPECT_EQ(stream.p999, std::chrono::milliseconds(1010));
}

TEST(MetricsCollectorTest, StopAndRestartSuppressesStaleExportTasks) {
  std::vector<std::function<void()>> scheduled_tasks;
  std::chrono::nanoseconds last_interval{0};
  auto mock_scheduler = [&](std::chrono::nanoseconds interval,
                            std::function<void()> task) {
    last_interval = interval;
    scheduled_tasks.push_back(std::move(task));
  };

  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(mock_scheduler);
  auto mock_exporter = std::make_unique<MockMetricsExporter>();
  auto* mock_exporter_ptr = mock_exporter.get();
  collector->AddExporter(nullptr);
  collector->AddExporter(std::move(mock_exporter));

  collector->Start();
  // Second Start() while already running is a no-op.
  collector->Start();
  EXPECT_EQ(last_interval, std::chrono::seconds(10));
  ASSERT_EQ(scheduled_tasks.size(), 1U);

  collector->Stop();
  // Task scheduled before Stop() does not export or reschedule.
  EXPECT_CALL(*mock_exporter_ptr, Export).Times(0);
  scheduled_tasks[0]();
  EXPECT_EQ(scheduled_tasks.size(), 1U);

  // Restarting schedules a fresh generation; stale tasks still do nothing.
  collector->Start();
  ASSERT_EQ(scheduled_tasks.size(), 2U);
  scheduled_tasks[0]();
  EXPECT_EQ(scheduled_tasks.size(), 2U);

  EXPECT_CALL(*mock_exporter_ptr, Export).Times(1);
  scheduled_tasks[1]();
  EXPECT_EQ(scheduled_tasks.size(), 3U);
}

TEST(MetricsCollectorTest, ReservoirSamplerHandlesCapacityAndReset) {
  MetricsCollector::ReservoirSampler zero_sampler(0);
  zero_sampler.Add(std::chrono::milliseconds(10));
  EXPECT_THAT(zero_sampler.GetSortedSamples(), IsEmpty());

  MetricsCollector::ReservoirSampler small_sampler(3);
  small_sampler.Add(std::chrono::milliseconds(30));
  small_sampler.Add(std::chrono::milliseconds(10));
  small_sampler.Add(std::chrono::milliseconds(20));
  EXPECT_THAT(
      small_sampler.GetSortedSamples(),
      ElementsAre(std::chrono::milliseconds(10), std::chrono::milliseconds(20),
                  std::chrono::milliseconds(30)));

  for (int i = 0; i < 50; ++i) {
    small_sampler.Add(std::chrono::milliseconds(i));
  }
  EXPECT_EQ(small_sampler.GetSortedSamples().size(), 3U);

  small_sampler.Reset();
  EXPECT_THAT(small_sampler.GetSortedSamples(), IsEmpty());

  // Negative latencies clamp to 0ns, and TakeSortedSamples resets atomically.
  small_sampler.Add(std::chrono::milliseconds(-5));
  small_sampler.Add(std::chrono::milliseconds(15));
  EXPECT_THAT(
      small_sampler.TakeSortedSamples(),
      ElementsAre(std::chrono::nanoseconds(0), std::chrono::milliseconds(15)));
  EXPECT_THAT(small_sampler.GetSortedSamples(), IsEmpty());
}

TEST(MetricsCollectorTest, SingleLatencyOverloadsSkipQueueLatency) {
  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(nullptr);

  collector->OnRequestComplete(std::chrono::milliseconds(50),
                               google::cloud::Status());
  collector->OnRequestComplete(std::chrono::milliseconds(60),
                               google::cloud::Status(),
                               /*is_server_cancelled=*/false);
  EXPECT_EQ(collector->GetQueuePercentiles().p50, std::chrono::nanoseconds(0));
  EXPECT_EQ(collector->GetStreamPercentiles().p99,
            std::chrono::milliseconds(60));

  // Mixing many single-latency calls must not deflate queue percentiles.
  collector->OnRequestComplete(std::chrono::milliseconds(25),
                               std::chrono::milliseconds(70),
                               google::cloud::Status());
  for (int i = 0; i < 20; ++i) {
    collector->OnRequestComplete(std::chrono::milliseconds(80),
                                 google::cloud::Status());
  }
  EXPECT_EQ(collector->GetQueuePercentiles().p50,
            std::chrono::milliseconds(25));
  EXPECT_EQ(collector->GetQueuePercentiles().p99,
            std::chrono::milliseconds(25));
}

TEST(MetricsCollectorTest, ExportResetsLatencyWindowAndSkipsWhenNoExporters) {
  std::vector<std::function<void()>> scheduled_tasks;
  auto mock_scheduler = [&](std::chrono::nanoseconds,
                            std::function<void()> task) {
    scheduled_tasks.push_back(std::move(task));
  };

  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(mock_scheduler, std::chrono::seconds(5));
  collector->OnRequestComplete(std::chrono::milliseconds(10),
                               std::chrono::milliseconds(100),
                               google::cloud::Status());
  collector->Start();
  ASSERT_EQ(scheduled_tasks.size(), 1U);

  // With no exporters, the tick still reschedules without draining samples.
  std::exchange(scheduled_tasks[0], nullptr)();
  ASSERT_EQ(scheduled_tasks.size(), 2U);
  EXPECT_EQ(collector->GetStreamPercentiles().p50,
            std::chrono::milliseconds(100));

  std::vector<MetricsSnapshot> exported;
  auto mock_exporter = std::make_unique<MockMetricsExporter>();
  EXPECT_CALL(*mock_exporter, Export)
      .WillRepeatedly([&](MetricsSnapshot const& s) { exported.push_back(s); });
  collector->AddExporter(std::move(mock_exporter));

  std::exchange(scheduled_tasks[1], nullptr)();
  ASSERT_EQ(exported.size(), 1U);
  EXPECT_EQ(exported[0].success_count, 1);
  EXPECT_EQ(exported[0].queue_latency.p50, std::chrono::milliseconds(10));
  EXPECT_EQ(exported[0].stream_latency.p50, std::chrono::milliseconds(100));
  EXPECT_EQ(collector->GetQueuePercentiles().p50, std::chrono::nanoseconds(0));
  EXPECT_EQ(collector->GetStreamPercentiles().p50, std::chrono::nanoseconds(0));

  // Next window reflects only newly recorded latencies; counters accumulate.
  collector->OnRequestComplete(std::chrono::milliseconds(2),
                               std::chrono::milliseconds(20),
                               google::cloud::Status());
  ASSERT_EQ(scheduled_tasks.size(), 3U);
  std::exchange(scheduled_tasks[2], nullptr)();
  ASSERT_EQ(exported.size(), 2U);
  EXPECT_EQ(exported[1].success_count, 2);
  EXPECT_EQ(exported[1].queue_latency.p50, std::chrono::milliseconds(2));
  EXPECT_EQ(exported[1].stream_latency.p50, std::chrono::milliseconds(20));
}

TEST(MetricsCollectorTest, NonPositiveExportIntervalDisablesScheduling) {
  for (std::chrono::nanoseconds const interval :
       {std::chrono::nanoseconds(0), std::chrono::nanoseconds(-1)}) {
    int schedule_calls = 0;
    auto sync_scheduler = [&](std::chrono::nanoseconds,
                              std::function<void()> const& task) {
      ++schedule_calls;
      task();
    };
    std::shared_ptr<MetricsCollector> collector =
        MetricsCollector::Create(sync_scheduler, interval);
    collector->Start();
    EXPECT_EQ(schedule_calls, 0);
  }
}

TEST(MetricsCollectorTest, PendingExportCallbackNoOpsAfterDestroy) {
  std::function<void()> pending_task;
  int schedule_calls = 0;
  std::atomic<int> export_count{0};
  auto mock_scheduler = [&](std::chrono::nanoseconds,
                            std::function<void()> task) {
    ++schedule_calls;
    pending_task = std::move(task);
  };

  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(mock_scheduler, std::chrono::seconds(5));
  collector->AddExporter(
      std::make_unique<CountingMetricsExporter>(export_count));
  collector->Start();
  ASSERT_EQ(schedule_calls, 1);
  ASSERT_NE(pending_task, nullptr);

  collector.reset();
  pending_task();
  EXPECT_EQ(export_count.load(), 0);
  EXPECT_EQ(schedule_calls, 1);
}

TEST(MetricsCollectorTest, OnSessionClosedClampsAtZero) {
  std::function<void()> export_task;
  auto mock_scheduler = [&](std::chrono::nanoseconds,
                            std::function<void()> task) {
    export_task = std::move(task);
  };
  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(mock_scheduler, std::chrono::seconds(5));
  std::vector<int> observed_sessions;
  auto mock_exporter = std::make_unique<MockMetricsExporter>();
  EXPECT_CALL(*mock_exporter, Export)
      .WillRepeatedly([&](MetricsSnapshot const& s) {
        observed_sessions.push_back(s.active_sessions);
      });
  collector->AddExporter(std::move(mock_exporter));
  collector->Start();

  collector->OnSessionClosed();
  collector->OnSessionCreated();
  collector->OnSessionClosed();
  collector->OnSessionClosed();
  std::exchange(export_task, nullptr)();

  collector->OnSessionCreated();
  ASSERT_NE(export_task, nullptr);
  std::exchange(export_task, nullptr)();
  EXPECT_THAT(observed_sessions, ElementsAre(0, 1));
}

TEST(MetricsCollectorTest, ReservoirSamplerConcurrentAccess) {
  constexpr std::size_t kCapacity = 64;
  constexpr int kThreads = 8;
  constexpr int kIterations = 500;
  MetricsCollector::ReservoirSampler sampler(kCapacity);

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < kIterations; ++i) {
        sampler.Add(std::chrono::milliseconds(1 + ((i + t) % 100)));
        if (i % 10 == 0) {
          std::vector<std::chrono::nanoseconds> const sorted =
              (i % 40 == 0 && t == 0) ? sampler.TakeSortedSamples()
                                      : sampler.GetSortedSamples();
          EXPECT_LE(sorted.size(), kCapacity);
          EXPECT_TRUE(std::is_sorted(sorted.begin(), sorted.end()));
          for (std::chrono::nanoseconds const sample : sorted) {
            EXPECT_GE(sample, std::chrono::milliseconds(1));
          }
        }
        if (i % 100 == 0 && t == 1) sampler.Reset();
      }
    });
  }
  for (std::thread& thread : threads) thread.join();
}

void RecordSampleRequest(MetricsCollector& collector, int iteration) {
  collector.OnRequestStart();
  if (iteration % 3 == 0) {
    collector.OnRequestComplete(std::chrono::milliseconds(1 + (iteration % 10)),
                                std::chrono::milliseconds(5 + (iteration % 20)),
                                google::cloud::Status());
  } else if (iteration % 3 == 1) {
    collector.OnRequestComplete(std::chrono::milliseconds(5 + (iteration % 20)),
                                google::cloud::Status());
  } else {
    collector.OnRequestComplete(
        std::chrono::milliseconds(5),
        google::cloud::internal::UnavailableError("transient"),
        /*is_server_cancelled=*/(iteration % 2 == 0));
  }
}

void RunOnePendingTask(std::mutex& tasks_mu,
                       std::vector<std::function<void()>>& tasks) {
  std::function<void()> task;
  {
    std::lock_guard<std::mutex> lock(tasks_mu);
    if (!tasks.empty()) {
      task = std::move(tasks.back());
      tasks.pop_back();
    }
  }
  if (task) task();
}

void RunCollectorWorker(MetricsCollector& collector, int thread_id,
                        int iterations, std::mutex& tasks_mu,
                        std::vector<std::function<void()>>& tasks) {
  for (int i = 0; i < iterations; ++i) {
    RecordSampleRequest(collector, i);
    if ((i + thread_id) % 2 == 0) {
      collector.OnSessionCreated();
    } else {
      collector.OnSessionClosed();
    }
    collector.SetPendingQueueSize(i % 5);
    collector.SetActiveCalls(i % 7);
    if (i % 25 == 0) {
      (void)collector.GetQueuePercentiles();
      (void)collector.GetStreamPercentiles();
    }
    if (i % 50 == 0 && thread_id == 0) {
      collector.Stop();
      collector.Start();
    }
    if (i % 20 == 0) RunOnePendingTask(tasks_mu, tasks);
  }
}

TEST(MetricsCollectorTest, ConcurrentRecordingAndExportLifecycle) {
  constexpr int kThreads = 6;
  constexpr int kIterations = 300;
  std::mutex tasks_mu;
  std::vector<std::function<void()>> tasks;
  std::atomic<int> export_count{0};

  auto scheduler = [&](std::chrono::nanoseconds, std::function<void()> task) {
    std::lock_guard<std::mutex> lock(tasks_mu);
    tasks.push_back(std::move(task));
  };

  std::shared_ptr<MetricsCollector> collector =
      MetricsCollector::Create(scheduler, std::chrono::milliseconds(10));
  collector->AddExporter(
      std::make_unique<CountingMetricsExporter>(export_count));
  collector->Start();

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      RunCollectorWorker(*collector, t, kIterations, tasks_mu, tasks);
    });
  }
  for (std::thread& thread : threads) thread.join();
  std::vector<std::function<void()>> remaining;
  {
    std::lock_guard<std::mutex> lock(tasks_mu);
    remaining.swap(tasks);
  }
  for (std::function<void()> const& task : remaining) task();
  collector->Stop();
  EXPECT_GE(export_count.load(), 1);
}

TEST(MetricsCollectorTest, LoggingMetricsExporterHandlesErrors) {
  MetricsSnapshot snapshot;
  snapshot.active_sessions = 2;
  snapshot.success_count = 10;
  snapshot.error_counts[google::cloud::StatusCode::kUnavailable] = 3;

  LoggingMetricsExporter exporter;
  exporter.Export(snapshot);
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

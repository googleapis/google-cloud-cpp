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
#include <chrono>
#include <functional>
#include <memory>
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

TEST(MetricsCollectorTest, CollectsAndExportsMetrics) {
  std::function<void()> export_task;
  auto mock_scheduler = [&](std::chrono::nanoseconds,
                            std::function<void()> task) {
    export_task = std::move(task);
  };

  auto collector = std::make_shared<MetricsCollector>(mock_scheduler,
                                                      std::chrono::seconds(5));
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

  auto collector = std::make_shared<MetricsCollector>(mock_scheduler,
                                                      std::chrono::seconds(5));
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
  auto collector = std::make_shared<MetricsCollector>(nullptr);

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

  auto collector = std::make_shared<MetricsCollector>(mock_scheduler);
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

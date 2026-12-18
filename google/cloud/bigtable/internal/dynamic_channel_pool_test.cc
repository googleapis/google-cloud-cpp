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

#include "google/cloud/bigtable/internal/dynamic_channel_pool.h"
#include "google/cloud/bigtable/internal/operation_context.h"
#include "google/cloud/bigtable/testing/mock_bigtable_stub.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/testing_util/fake_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class DynamicChannelPoolTestWrapper {
 public:
  explicit DynamicChannelPoolTestWrapper(
      std::shared_ptr<DynamicChannelPool<BigtableStub>> pool)
      : pool_(std::move(pool)) {}

  using ChannelSelectionData =
      DynamicChannelPool<BigtableStub>::ChannelSelectionData;

  SelectedChannel<BigtableStub> HandleBadChannels(
      std::scoped_lock<std::mutex> const& lk,
      DynamicChannelPool<BigtableStub>::ChannelSelectionData& d) {
    return pool_->HandleBadChannels(lk, d);
  }

  void ScheduleAddChannels(
      std::scoped_lock<std::mutex> const& lk,
      std::function<void(std::vector<int> const&)> const& test_fn) {
    pool_->ScheduleAddChannels(lk, test_fn);
  }

  void AddChannels(std::vector<int> const& new_channel_ids) {
    pool_->AddChannels(new_channel_ids);
  }

  void ScheduleRemoveChannels(std::scoped_lock<std::mutex> const& lk) {
    pool_->ScheduleRemoveChannels(lk);
  }

  void RemoveChannels() { pool_->RemoveChannels(); }

  void EvictBadChannels(
      std::scoped_lock<std::mutex> const& lk,
      std::vector<typename std::vector<
          std::shared_ptr<ChannelUsage<BigtableStub>>>::iterator>&
          bad_channel_iters) {
    pool_->EvictBadChannels(lk, bad_channel_iters);
  }

  void SetSizeDecreaseCooldownTimer(std::scoped_lock<std::mutex> const& lk) {
    pool_->SetSizeDecreaseCooldownTimer(lk);
  }

  void CheckPoolChannelHealth(std::scoped_lock<std::mutex> const& lk) {
    pool_->CheckPoolChannelHealth(lk);
  }

  std::scoped_lock<std::mutex> CreateLock() {
    return std::scoped_lock(pool_->mu_);
  }

  void SetRemoveChannelPollTimer(promise<void>& p) {
    pool_->remove_channel_poll_timer_ = p.get_future();
  }

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> const&
  SetDrainingChannels(std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>>
                          draining_channels) {
    pool_->draining_channels_ = std::move(draining_channels);
    return pool_->draining_channels_;
  }

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>>& channels(
      std::scoped_lock<std::mutex> const&) {
    return pool_->channels_;
  }

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> const&
  draining_channels(std::scoped_lock<std::mutex> const&) const {
    return pool_->draining_channels_;
  }

  std::size_t num_pending_channels() const {
    return pool_->num_pending_channels_;
  }

  DynamicChannelPoolTestWrapper& set_num_pending_channels(std::size_t n) {
    pool_->num_pending_channels_ = n;
    return *this;
  }

 protected:
  std::shared_ptr<DynamicChannelPool<BigtableStub>> pool_;
};

namespace {

using ::google::cloud::bigtable::experimental::DynamicChannelPoolSizingPolicy;
using ::google::cloud::bigtable::testing::MockBigtableStub;
using ::google::cloud::testing_util::FakeCompletionQueueImpl;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::MockFunction;
using ::testing::NotNull;
using ::testing::SizeIs;
using ::testing::UnorderedElementsAre;

class DynamicChannelPoolTest : public ::testing::Test {
 public:
  DynamicChannelPoolTest()
      : fake_cq_impl_(std::make_shared<FakeCompletionQueueImpl>()),
        mock_cq_impl_(std::make_shared<MockCompletionQueueImpl>()),
        thread_([this] { cq_.Run(); }) {}

  ~DynamicChannelPoolTest() override {
    cq_.Shutdown();
    thread_.join();
  }

 protected:
  std::shared_ptr<FakeCompletionQueueImpl> fake_cq_impl_;
  std::shared_ptr<MockCompletionQueueImpl> mock_cq_impl_;
  CompletionQueue cq_;
  std::thread thread_;
};

TEST_F(DynamicChannelPoolTest, SelectLeastUsedFromTwoChannels) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  DynamicChannelPoolSizingPolicy sizing_policy;

  // There should be no attempt to grow the pool.
  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(0);
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  auto stub_factory_fn = [&](int, std::string const&, StubManager::Priming) {
    return std::make_shared<ChannelUsage<BigtableStub>>(
        std::make_shared<MockBigtableStub>(), 20);
  };

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  auto mock_stub_0 = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub_0, CheckAndMutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::CheckAndMutateRowRequest const&,
                   OperationContext&) {
        google::bigtable::v2::CheckAndMutateRowResponse response;
        response.set_predicate_matched(true);
        return response;
      });
  auto mock_stub_1 = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub_1, CheckAndMutateRow).Times(0);
  int initial_rpc_count = 5;
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::move(mock_stub_0), initial_rpc_count++));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::move(mock_stub_1), initial_rpc_count));

  // Pool creation should set the pool size decrease cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  sizing_policy.maximum_channel_pool_size = 2;
  sizing_policy.minimum_channel_pool_size = 2;
  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn, sizing_policy, TransportType::kCloudPath);
  auto selected = pool->GetChannelRandomTwoLeastUsed();
  EXPECT_THAT(selected.outstanding_rpcs, Eq(5));
  grpc::ClientContext context;
  OperationContext default_oc;
  auto response = selected.channel->AcquireStub()->CheckAndMutateRow(
      context, {}, {}, default_oc);
  EXPECT_THAT(selected.channel->instant_outstanding_rpcs(),
              testing_util::IsOkAndHolds(Eq(6)));
  ASSERT_STATUS_OK(response);
  EXPECT_TRUE(response->predicate_matched());

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, OneInitialChannel) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  DynamicChannelPoolSizingPolicy sizing_policy;

  // There should be no attempt to grow the pool after creation.
  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(0);

  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  {  // Pool created with 1 channel.
    auto mock_stub = std::make_shared<MockBigtableStub>();
    MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
        std::uint32_t, std::string const&, StubManager::Priming)>
        stub_factory_fn;
    EXPECT_CALL(stub_factory_fn, Call).Times(0);
    // .WillOnce(::testing::Return(
    //     std::make_shared<ChannelUsage<BigtableStub>>(mock_stub)));

    std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
    auto mock_stub_0 = std::make_shared<MockBigtableStub>();
    EXPECT_CALL(*mock_stub_0, CheckAndMutateRow)
        .WillOnce([](grpc::ClientContext&, Options const&,
                     google::bigtable::v2::CheckAndMutateRowRequest const&,
                     OperationContext&) {
          google::bigtable::v2::CheckAndMutateRowResponse response;
          response.set_predicate_matched(true);
          return response;
        });

    int initial_rpc_count = 0;
    channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
        std::move(mock_stub_0), initial_rpc_count));

    // Pool creation should set the pool size increase cooldown timer.
    EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
        .WillOnce([&](std::chrono::nanoseconds ns) {
          EXPECT_THAT(ns.count(),
                      Eq(std::chrono::nanoseconds(
                             sizing_policy.pool_size_decrease_cooldown_interval)
                             .count()));
          return cq_.MakeRelativeTimer(
              sizing_policy.pool_size_decrease_cooldown_interval);
        });

    sizing_policy.maximum_channel_pool_size = 1;
    sizing_policy.minimum_channel_pool_size = 1;
    auto pool = DynamicChannelPool<BigtableStub>::Create(
        instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
        stub_factory_fn.AsStdFunction(), sizing_policy,
        TransportType::kCloudPath);
    EXPECT_THAT(pool->size(), Eq(1));

    auto selected = pool->GetChannelRandomTwoLeastUsed();
    EXPECT_THAT(selected.outstanding_rpcs, Eq(0));
    grpc::ClientContext context;
    OperationContext default_oc;
    auto response = selected.channel->AcquireStub()->CheckAndMutateRow(
        context, {}, {}, default_oc);
    ASSERT_STATUS_OK(response);
    EXPECT_TRUE(response->predicate_matched());
  }

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, EmptyInitialPool) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  DynamicChannelPoolSizingPolicy sizing_policy;

  // There should be no attempt to grow the pool after creation.
  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(0);
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  {  // Pool created with 0 channels.
    auto mock_stub = std::make_shared<MockBigtableStub>();
    EXPECT_CALL(*mock_stub, CheckAndMutateRow)
        .WillOnce([](grpc::ClientContext&, Options const&,
                     google::bigtable::v2::CheckAndMutateRowRequest const&,
                     OperationContext&) {
          google::bigtable::v2::CheckAndMutateRowResponse response;
          response.set_predicate_matched(true);
          return response;
        });

    MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
        std::uint32_t, std::string const&, StubManager::Priming)>
        stub_factory_fn;
    EXPECT_CALL(stub_factory_fn, Call)
        .Times(1)
        .WillOnce(::testing::Return(
            std::make_shared<ChannelUsage<BigtableStub>>(mock_stub)));

    std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;

    // Pool creation should set the pool size increase cooldown timer.
    EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
        .WillOnce([&](std::chrono::nanoseconds ns) {
          EXPECT_THAT(ns.count(),
                      Eq(std::chrono::nanoseconds(
                             sizing_policy.pool_size_decrease_cooldown_interval)
                             .count()));
          return make_ready_future(StatusOr(std::chrono::system_clock::now()));
        });

    sizing_policy.maximum_channel_pool_size = 1;
    sizing_policy.minimum_channel_pool_size = 0;
    auto pool = DynamicChannelPool<BigtableStub>::Create(
        instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
        stub_factory_fn.AsStdFunction(), sizing_policy,
        TransportType::kCloudPath);

    EXPECT_THAT(*pool, ::testing::IsEmpty());

    auto selected = pool->GetChannelRandomTwoLeastUsed();
    EXPECT_THAT(selected.outstanding_rpcs, Eq(0));
    grpc::ClientContext context;
    OperationContext default_oc;
    auto response = selected.channel->AcquireStub()->CheckAndMutateRow(
        context, {}, {}, default_oc);
    ASSERT_STATUS_OK(response);
    EXPECT_TRUE(response->predicate_matched());

    EXPECT_THAT(pool->size(), Eq(1));
  }
  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, ScheduleAddChannelsPoolUndersized) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;
  sizing_policy.minimum_channel_pool_size = 10;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  // Pool creation should set the pool size increase cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  {
    EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(1);
    auto test_fn = [](std::vector<int> const& new_channel_ids) {
      EXPECT_THAT(new_channel_ids,
                  ::testing::ElementsAreArray({0, 1, 2, 3, 4, 5, 6, 7, 8, 9}));
    };
    auto lk = wrapper.CreateLock();
    wrapper.ScheduleAddChannels(lk, test_fn);
    EXPECT_THAT(wrapper.num_pending_channels(), Eq(10));
  }

  {
    EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(1);
    auto test_fn = [](std::vector<int> const& new_channel_ids) {
      EXPECT_THAT(new_channel_ids,
                  ::testing::ElementsAreArray(
                      {10, 11, 12, 13, 14, 15, 16, 17, 18, 19}));
    };
    auto lk = wrapper.CreateLock();
    wrapper.ScheduleAddChannels(lk, test_fn);
    EXPECT_THAT(wrapper.num_pending_channels(), Eq(20));
  }
}

TEST_F(DynamicChannelPoolTest, ScheduleAddChannelsPoolAtMax) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0));
  DynamicChannelPoolSizingPolicy sizing_policy;
  sizing_policy.minimum_channel_pool_size = 2;
  sizing_policy.maximum_channel_pool_size = 2;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  // Pool creation should set the pool size increase cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(1);
  auto test_fn = [](std::vector<int> const& new_channel_ids) {
    EXPECT_THAT(new_channel_ids, IsEmpty());
  };

  {
    auto lk = wrapper.CreateLock();
    wrapper.ScheduleAddChannels(lk, test_fn);
  }
}

TEST_F(DynamicChannelPoolTest, ScheduleAddChannelsPoolBelowMax) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0));
  DynamicChannelPoolSizingPolicy sizing_policy;
  sizing_policy.minimum_channel_pool_size = 2;
  sizing_policy.maximum_channel_pool_size = 10;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  // Pool creation should set the pool size increase cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(1);
  auto test_fn = [](std::vector<int> const& new_channel_ids) {
    EXPECT_THAT(new_channel_ids, ::testing::ElementsAreArray({2}));
  };

  {
    auto lk = wrapper.CreateLock();
    wrapper.ScheduleAddChannels(lk, test_fn);
  }
}

TEST_F(DynamicChannelPoolTest, AddChannels) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  DynamicChannelPoolSizingPolicy sizing_policy;
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;
  auto mock_stub_0 = std::make_shared<MockBigtableStub>();
  auto mock_stub_1 = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(stub_factory_fn, Call)
      .WillOnce([&](int id, std::string const& instance,
                    StubManager::Priming priming) {
        EXPECT_THAT(id, Eq(0));
        EXPECT_THAT(instance, Eq(instance_name));
        EXPECT_THAT(priming, Eq(StubManager::Priming::kSynchronousPriming));
        return std::make_shared<ChannelUsage<BigtableStub>>(mock_stub_0, 20);
      })
      .WillOnce([&](int id, std::string const& instance,
                    StubManager::Priming priming) {
        EXPECT_THAT(id, Eq(1));
        EXPECT_THAT(instance, Eq(instance_name));
        EXPECT_THAT(priming, Eq(StubManager::Priming::kSynchronousPriming));
        return std::make_shared<ChannelUsage<BigtableStub>>(mock_stub_1, 20);
      });

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  // Pool creation should set the pool size increase cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);
  std::vector<int> new_channel_ids = {0, 1};
  wrapper.set_num_pending_channels(new_channel_ids.size());
  wrapper.AddChannels(new_channel_ids);
  EXPECT_THAT(pool->size(), Eq(2));
  EXPECT_THAT(wrapper.num_pending_channels(), Eq(0));
  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, ScheduleRemoveChannelsAlreadyPending) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  // Pool creation should set the pool size increase cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  promise<void> p;
  wrapper.SetRemoveChannelPollTimer(p);
  {
    auto lk = wrapper.CreateLock();
    wrapper.ScheduleRemoveChannels(lk);
  }

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, ScheduleRemoveChannelsNotAlreadyPending) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  // Pool creation should set the pool size increase cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });
  {
    auto lk = wrapper.CreateLock();
    wrapper.ScheduleRemoveChannels(lk);
  }

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, RemoveChannelsLoneChannelDrained) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  // Pool creation should set the pool size increase cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> draining_channels;
  draining_channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0));
  auto const& d = wrapper.SetDrainingChannels(draining_channels);

  wrapper.RemoveChannels();
  EXPECT_THAT(d, IsEmpty());

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, RemoveChannelsSomeChannelsDrained) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  // Pool creation should set the pool size increase cooldown timer.
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> draining_channels;
  draining_channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 1));
  draining_channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0));
  draining_channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0));
  draining_channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 2));
  auto const& d = wrapper.SetDrainingChannels(draining_channels);

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        // Set a timer that will NOT finish before it is cancelled by the test.
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  wrapper.RemoveChannels();
  ASSERT_THAT(d.size(), Eq(2));
  EXPECT_THAT(d[0]->instant_outstanding_rpcs(), testing_util::IsOkAndHolds(1));
  EXPECT_THAT(d[1]->instant_outstanding_rpcs(), testing_util::IsOkAndHolds(2));

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest,
       RemoveChannelsRetainsUnhealthyChannelsWithActiveRpcs) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      })
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  auto bad_active = std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 1,
      internal::InternalError("bad channel with active rpc"));
  auto bad_idle = std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad idle channel"));
  auto weak_active = bad_active->MakeWeak();
  auto weak_idle = bad_idle->MakeWeak();

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> draining_channels;
  draining_channels.push_back(std::move(bad_active));
  draining_channels.push_back(std::move(bad_idle));
  auto const& d = wrapper.SetDrainingChannels(std::move(draining_channels));

  wrapper.RemoveChannels();
  EXPECT_THAT(weak_idle.lock(), Eq(nullptr));
  ASSERT_THAT(d.size(), Eq(1));
  auto active = weak_active.lock();
  ASSERT_NE(active, nullptr);
  EXPECT_THAT(active->outstanding_rpcs(), Eq(1));

  active->ReleaseStub();
  active.reset();

  wrapper.RemoveChannels();
  EXPECT_THAT(d, IsEmpty());
  EXPECT_THAT(weak_active.lock(), Eq(nullptr));

  fake_cq_impl_->SimulateCompletion(false);
}

void RunRpcMutatorLoop(
    std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> const& channels,
    std::atomic<bool> const& stop) {
  while (!stop.load(std::memory_order_relaxed)) {
    for (auto const& ch : channels) {
      (void)ch->AcquireStub();
    }
    for (auto const& ch : channels) {
      ch->ReleaseStub();
    }
  }
}

void RunRefreshMutatorLoop(
    std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> const& channels,
    std::atomic<bool> const& stop) {
  Status const bad = internal::InternalError("refresh failed");
  bool toggle = false;
  while (!stop.load(std::memory_order_relaxed)) {
    toggle = !toggle;
    for (std::size_t i = 0; i < channels.size(); ++i) {
      bool const set_bad = ((i + (toggle ? 1U : 0U)) % 2 == 0);
      channels[i]->set_last_refresh_status(set_bad ? bad : Status{});
    }
  }
}

TEST_F(DynamicChannelPoolTest, RemoveChannelsConcurrentRpcAndRefreshMutations) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      })
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  constexpr std::size_t kNumDrainingChannels = 32;
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> worker_refs;
  worker_refs.reserve(kNumDrainingChannels);
  for (std::size_t i = 0; i < kNumDrainingChannels; ++i) {
    // Pin 1 baseline RPC per channel during concurrent mutations.
    worker_refs.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
        std::make_shared<MockBigtableStub>(), 1));
  }
  auto const& d = wrapper.SetDrainingChannels(worker_refs);

  std::atomic<bool> stop{false};
  std::thread rpc_mutator(RunRpcMutatorLoop, std::cref(worker_refs),
                          std::cref(stop));
  std::thread refresh_mutator(RunRefreshMutatorLoop, std::cref(worker_refs),
                              std::cref(stop));

  for (int iter = 0; iter < 500; ++iter) {
    wrapper.RemoveChannels();
  }

  stop.store(true, std::memory_order_relaxed);
  rpc_mutator.join();
  refresh_mutator.join();

  // Every channel still holds its 1 baseline RPC, even those whose last
  // refresh status is an error.
  ASSERT_THAT(d.size(), Eq(kNumDrainingChannels));

  // Release baseline RPC on half the channels; RemoveChannels should erase
  // exactly those channels and retain the remaining half.
  for (std::size_t i = 0; i < kNumDrainingChannels / 2; ++i) {
    worker_refs[i]->ReleaseStub();
  }
  wrapper.RemoveChannels();
  EXPECT_THAT(d,
              ElementsAreArray(worker_refs.begin() + kNumDrainingChannels / 2,
                               worker_refs.end()));

  // Release baseline RPC on the remaining channels; RemoveChannels should now
  // drain the vector completely.
  for (std::size_t i = kNumDrainingChannels / 2; i < kNumDrainingChannels;
       ++i) {
    worker_refs[i]->ReleaseStub();
  }
  wrapper.RemoveChannels();
  EXPECT_THAT(d, IsEmpty());

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, RemoveChannelsTimerRepollsUntilDrained) {
  std::string const instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  promise<StatusOr<std::chrono::system_clock::time_point>> first_poll_timer;
  promise<StatusOr<std::chrono::system_clock::time_point>> second_poll_timer;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      })
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return first_poll_timer.get_future();
      })
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return second_poll_timer.get_future();
      });

  std::shared_ptr<DynamicChannelPool<BigtableStub>> pool =
      DynamicChannelPool<BigtableStub>::Create(
          instance_name, CompletionQueue(mock_cq_impl_), channels,
          refresh_state, stub_factory_fn.AsStdFunction(), sizing_policy,
          TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  auto bad_active = std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 1,
      internal::InternalError("bad channel with active rpc"));
  auto bad_idle = std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad idle channel"));
  std::weak_ptr<ChannelUsage<BigtableStub>> weak_active =
      bad_active->MakeWeak();
  std::weak_ptr<ChannelUsage<BigtableStub>> weak_idle = bad_idle->MakeWeak();

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> draining_channels;
  draining_channels.push_back(std::move(bad_active));
  draining_channels.push_back(std::move(bad_idle));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> const& d =
      wrapper.SetDrainingChannels(std::move(draining_channels));

  {
    std::scoped_lock<std::mutex> lk = wrapper.CreateLock();
    wrapper.ScheduleRemoveChannels(lk);
  }

  // First poll fires: erases idle channel, retains active unhealthy channel,
  // and schedules a second poll timer because the first timer slot was reset.
  first_poll_timer.set_value(std::chrono::system_clock::now());
  EXPECT_THAT(weak_idle.lock(), Eq(nullptr));
  ASSERT_THAT(d, SizeIs(1));
  std::shared_ptr<ChannelUsage<BigtableStub>> active = weak_active.lock();
  ASSERT_NE(active, nullptr);
  EXPECT_THAT(active->outstanding_rpcs(), Eq(1));

  // Complete the in-flight RPC and fire the re-scheduled second poll timer.
  active->ReleaseStub();
  active.reset();
  second_poll_timer.set_value(std::chrono::system_clock::now());
  EXPECT_THAT(d, IsEmpty());
  EXPECT_THAT(weak_active.lock(), Eq(nullptr));

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, HandleBadChannelsTwoChannelsOneBad) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      // Pool creation should set the pool size increase cooldown timer.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      // HandleBadChannels will call ScheduleRemoveChannels.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad channel")));

  auto mock_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub, CheckAndMutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::CheckAndMutateRowRequest const&,
                   OperationContext&) {
        google::bigtable::v2::CheckAndMutateRowResponse response;
        response.set_predicate_matched(true);
        return response;
      });

  channels.push_back(
      std::make_shared<ChannelUsage<BigtableStub>>(mock_stub, 1));

  sizing_policy.minimum_channel_pool_size = 2;
  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);
  auto const& draining_channels = wrapper.SetDrainingChannels({});

  SelectedChannel<BigtableStub> selected_stub;
  {
    auto lock = wrapper.CreateLock();
    auto& pool_channels = wrapper.channels(lock);
    DynamicChannelPoolTestWrapper::ChannelSelectionData data;
    for (auto iter = pool_channels.begin(); iter != pool_channels.end();
         ++iter) {
      data.iterators.push_back(iter);
    }
    data.shuffle_iter = data.iterators.begin();
    data.channel_1_iter = *data.shuffle_iter;
    data.channel_1_rpcs = (*data.channel_1_iter)->instant_outstanding_rpcs();
    ++data.shuffle_iter;
    data.channel_2_iter = *data.shuffle_iter;
    data.channel_2_rpcs = (*data.channel_2_iter)->instant_outstanding_rpcs();
    selected_stub = wrapper.HandleBadChannels(lock, data);
  }
  EXPECT_THAT(draining_channels, ElementsAre(channels[0]));

  grpc::ClientContext context;
  OperationContext default_oc;
  auto response = selected_stub.channel->AcquireStub()->CheckAndMutateRow(
      context, {}, {}, default_oc);
  ASSERT_STATUS_OK(response);
  EXPECT_TRUE(response->predicate_matched());
  EXPECT_THAT(pool->size(), Eq(1));

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, HandleBadChannelsTwoChannelsOtherOneBad) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      // Pool creation should set the pool size increase cooldown timer.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      // HandleBadChannels will call ScheduleRemoveChannels.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  auto mock_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub, CheckAndMutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::CheckAndMutateRowRequest const&,
                   OperationContext&) {
        google::bigtable::v2::CheckAndMutateRowResponse response;
        response.set_predicate_matched(true);
        return response;
      });
  channels.push_back(
      std::make_shared<ChannelUsage<BigtableStub>>(mock_stub, 1));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad channel")));

  sizing_policy.minimum_channel_pool_size = 2;
  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);
  auto const& draining_channels = wrapper.SetDrainingChannels({});

  SelectedChannel<BigtableStub> selected_stub;
  {
    auto lock = wrapper.CreateLock();
    auto& pool_channels = wrapper.channels(lock);
    DynamicChannelPoolTestWrapper::ChannelSelectionData data;
    for (auto iter = pool_channels.begin(); iter != pool_channels.end();
         ++iter) {
      data.iterators.push_back(iter);
    }
    data.shuffle_iter = data.iterators.begin();
    data.channel_1_iter = *data.shuffle_iter;
    data.channel_1_rpcs = (*data.channel_1_iter)->instant_outstanding_rpcs();
    ++data.shuffle_iter;
    data.channel_2_iter = *data.shuffle_iter;
    data.channel_2_rpcs = (*data.channel_2_iter)->instant_outstanding_rpcs();
    selected_stub = wrapper.HandleBadChannels(lock, data);
  }
  EXPECT_THAT(draining_channels, ElementsAre(channels[1]));

  grpc::ClientContext context;
  OperationContext default_oc;
  auto response = selected_stub.channel->AcquireStub()->CheckAndMutateRow(
      context, {}, {}, default_oc);
  ASSERT_STATUS_OK(response);
  EXPECT_TRUE(response->predicate_matched());
  EXPECT_THAT(pool->size(), Eq(1));

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, HandleBadChannelsThreeChannelsOneBad) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      // Pool creation should set the pool size increase cooldown timer.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      // HandleBadChannels will call ScheduleRemoveChannels.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  auto mock_stub_0 = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub_0, CheckAndMutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::CheckAndMutateRowRequest const&,
                   OperationContext&) {
        google::bigtable::v2::CheckAndMutateRowResponse response;
        response.set_predicate_matched(true);
        return response;
      });
  channels.push_back(
      std::make_shared<ChannelUsage<BigtableStub>>(mock_stub_0, 1));

  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad channel")));

  auto mock_stub_1 = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub_1, CheckAndMutateRow).Times(0);
  channels.push_back(
      std::make_shared<ChannelUsage<BigtableStub>>(mock_stub_1, 2));

  sizing_policy.minimum_channel_pool_size = 2;
  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);
  auto const& draining_channels = wrapper.SetDrainingChannels({});

  SelectedChannel<BigtableStub> selected_stub;
  {
    auto lock = wrapper.CreateLock();
    auto& pool_channels = wrapper.channels(lock);
    DynamicChannelPoolTestWrapper::ChannelSelectionData data;
    for (auto iter = pool_channels.begin(); iter != pool_channels.end();
         ++iter) {
      data.iterators.push_back(iter);
    }
    data.shuffle_iter = data.iterators.begin();
    data.channel_1_iter = *data.shuffle_iter;
    data.channel_1_rpcs = (*data.channel_1_iter)->instant_outstanding_rpcs();
    ++data.shuffle_iter;
    data.channel_2_iter = *data.shuffle_iter;
    data.channel_2_rpcs = (*data.channel_2_iter)->instant_outstanding_rpcs();
    selected_stub = wrapper.HandleBadChannels(lock, data);
  }
  EXPECT_THAT(draining_channels, ElementsAre(channels[1]));

  grpc::ClientContext context;
  OperationContext default_oc;
  auto response = selected_stub.channel->AcquireStub()->CheckAndMutateRow(
      context, {}, {}, default_oc);
  ASSERT_STATUS_OK(response);
  EXPECT_TRUE(response->predicate_matched());
  EXPECT_THAT(pool->size(), Eq(2));

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, HandleBadChannelsAllChannelsBad) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      // Pool creation should set the pool size increase cooldown timer.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      // HandleBadChannels will call ScheduleRemoveChannels.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  auto mock_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub, CheckAndMutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   google::bigtable::v2::CheckAndMutateRowRequest const&,
                   OperationContext&) {
        google::bigtable::v2::CheckAndMutateRowResponse response;
        response.set_predicate_matched(true);
        return response;
      });

  EXPECT_CALL(stub_factory_fn, Call)
      .WillOnce(
          [&](std::uint32_t id, std::string const&, StubManager::Priming p) {
            EXPECT_THAT(id, Eq(4));
            EXPECT_THAT(p, Eq(StubManager::Priming::kNoPriming));
            return std::make_shared<ChannelUsage<BigtableStub>>(mock_stub);
          });

  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad channel 0")));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad channel 1")));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad channel 2")));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 0,
      internal::InternalError("bad channel 3")));

  sizing_policy.minimum_channel_pool_size = 2;
  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);
  auto const& draining_channels = wrapper.SetDrainingChannels({});

  SelectedChannel<BigtableStub> selected_stub;
  {
    auto lock = wrapper.CreateLock();
    auto& pool_channels = wrapper.channels(lock);
    DynamicChannelPoolTestWrapper::ChannelSelectionData data;
    for (auto iter = pool_channels.begin(); iter != pool_channels.end();
         ++iter) {
      data.iterators.push_back(iter);
    }
    data.shuffle_iter = data.iterators.begin();
    data.channel_1_iter = *data.shuffle_iter;
    data.channel_1_rpcs = (*data.channel_1_iter)->instant_outstanding_rpcs();
    ++data.shuffle_iter;
    data.channel_2_iter = *data.shuffle_iter;
    data.channel_2_rpcs = (*data.channel_2_iter)->instant_outstanding_rpcs();
    selected_stub = wrapper.HandleBadChannels(lock, data);
  }
  EXPECT_THAT(
      draining_channels,
      UnorderedElementsAre(channels[0], channels[1], channels[2], channels[3]));

  grpc::ClientContext context;
  OperationContext default_oc;
  auto response = selected_stub.channel->AcquireStub()->CheckAndMutateRow(
      context, {}, {}, default_oc);
  ASSERT_STATUS_OK(response);
  EXPECT_TRUE(response->predicate_matched());
  EXPECT_THAT(pool->size(), Eq(1));

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest,
       EvictBackChannelInFourChannelPoolAndSubsequentAcquireStub) {
  std::string const instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;
  sizing_policy.minimum_channel_pool_size = 4;
  sizing_policy.maximum_channel_pool_size = 8;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;
  EXPECT_CALL(stub_factory_fn, Call).Times(0);

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  int rpc_calls = 0;
  auto make_healthy_channel = [&](int initial_rpcs) {
    auto stub = std::make_shared<MockBigtableStub>();
    EXPECT_CALL(*stub, CheckAndMutateRow)
        .WillRepeatedly(
            [&rpc_calls](grpc::ClientContext&, Options const&,
                         google::bigtable::v2::CheckAndMutateRowRequest const&,
                         OperationContext&) {
              ++rpc_calls;
              google::bigtable::v2::CheckAndMutateRowResponse response;
              response.set_predicate_matched(true);
              return response;
            });
    return std::make_shared<ChannelUsage<BigtableStub>>(std::move(stub),
                                                        initial_rpcs);
  };

  std::shared_ptr<ChannelUsage<BigtableStub>> ch0 = make_healthy_channel(3);
  std::shared_ptr<ChannelUsage<BigtableStub>> ch1 = make_healthy_channel(3);
  std::shared_ptr<ChannelUsage<BigtableStub>> ch2 = make_healthy_channel(1);
  auto bad_back_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*bad_back_stub, CheckAndMutateRow).Times(0);
  auto ch3_bad = std::make_shared<ChannelUsage<BigtableStub>>(
      std::move(bad_back_stub), 2,
      internal::UnavailableError("transient refresh failure"));

  channels = {ch0, ch1, ch2, ch3_bad};
  std::shared_ptr<DynamicChannelPool<BigtableStub>> pool =
      DynamicChannelPool<BigtableStub>::Create(
          instance_name, CompletionQueue(mock_cq_impl_), std::move(channels),
          refresh_state, stub_factory_fn.AsStdFunction(), sizing_policy,
          TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> const&
      draining_channels = wrapper.SetDrainingChannels({});

  SelectedChannel<BigtableStub> selected_1;
  {
    std::scoped_lock<std::mutex> lock = wrapper.CreateLock();
    std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>>& pool_channels =
        wrapper.channels(lock);
    DynamicChannelPoolTestWrapper::ChannelSelectionData data;
    data.iterators = {pool_channels.begin() + 3, pool_channels.begin() + 2,
                      pool_channels.begin() + 0, pool_channels.begin() + 1};
    data.shuffle_iter = data.iterators.begin();
    data.channel_1_iter = *data.shuffle_iter;
    data.channel_1_rpcs = (*data.channel_1_iter)->instant_outstanding_rpcs();
    ++data.shuffle_iter;
    data.channel_2_iter = *data.shuffle_iter;
    data.channel_2_rpcs = (*data.channel_2_iter)->instant_outstanding_rpcs();
    selected_1 = wrapper.HandleBadChannels(lock, data);
    EXPECT_THAT(pool_channels, Each(NotNull()));
    EXPECT_THAT(pool_channels, ElementsAre(ch0, ch1, ch2));
  }

  ASSERT_THAT(selected_1.channel, Eq(ch2));
  EXPECT_THAT(draining_channels, ElementsAre(ch3_bad));
  EXPECT_THAT(pool->size(), Eq(3));

  grpc::ClientContext context_1;
  OperationContext oc_1;
  StatusOr<google::bigtable::v2::CheckAndMutateRowResponse> response_1 =
      selected_1.channel->AcquireStub()->CheckAndMutateRow(context_1, {}, {},
                                                           oc_1);
  ASSERT_STATUS_OK(response_1);
  EXPECT_TRUE(response_1->predicate_matched());

  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(1);
  SelectedChannel<BigtableStub> selected_2 =
      pool->GetChannelRandomTwoLeastUsed();
  ASSERT_THAT(selected_2.channel, NotNull());
  grpc::ClientContext context_2;
  OperationContext oc_2;
  StatusOr<google::bigtable::v2::CheckAndMutateRowResponse> response_2 =
      selected_2.channel->AcquireStub()->CheckAndMutateRow(context_2, {}, {},
                                                           oc_2);
  ASSERT_STATUS_OK(response_2);
  EXPECT_TRUE(response_2->predicate_matched());
  EXPECT_THAT(rpc_calls, Eq(2));

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest,
       GetChannelOneChannelPoolBadChannelEvictedAndReplaced) {
  std::string const instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  DynamicChannelPoolSizingPolicy sizing_policy;
  sizing_policy.minimum_channel_pool_size = 1;
  sizing_policy.maximum_channel_pool_size = 2;

  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(0);
  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  auto bad_initial_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*bad_initial_stub, CheckAndMutateRow).Times(0);
  auto ch0 = std::make_shared<ChannelUsage<BigtableStub>>(
      std::move(bad_initial_stub), 0);

  auto replacement_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*replacement_stub, CheckAndMutateRow)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         google::bigtable::v2::CheckAndMutateRowRequest const&,
                         OperationContext&) {
        google::bigtable::v2::CheckAndMutateRowResponse response;
        response.set_predicate_matched(true);
        return response;
      });
  auto replacement_ch =
      std::make_shared<ChannelUsage<BigtableStub>>(replacement_stub, 0);

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;
  EXPECT_CALL(stub_factory_fn, Call)
      .WillOnce(
          [&](std::uint32_t id, std::string const&, StubManager::Priming p) {
            EXPECT_THAT(id, Eq(1));
            EXPECT_THAT(p, Eq(StubManager::Priming::kNoPriming));
            return replacement_ch;
          });

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels = {ch0};
  std::shared_ptr<DynamicChannelPool<BigtableStub>> pool =
      DynamicChannelPool<BigtableStub>::Create(
          instance_name, CompletionQueue(mock_cq_impl_), std::move(channels),
          refresh_state, stub_factory_fn.AsStdFunction(), sizing_policy,
          TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  ch0->set_last_refresh_status(
      internal::UnavailableError("sole channel refresh failed"));

  SelectedChannel<BigtableStub> selected_1 =
      pool->GetChannelRandomTwoLeastUsed();
  ASSERT_THAT(selected_1.channel, Eq(replacement_ch));
  EXPECT_THAT(pool->size(), Eq(1));
  {
    std::scoped_lock<std::mutex> lock = wrapper.CreateLock();
    EXPECT_THAT(wrapper.draining_channels(lock), ElementsAre(ch0));
    EXPECT_THAT(wrapper.channels(lock), ElementsAre(replacement_ch));
  }

  grpc::ClientContext context_1;
  OperationContext oc_1;
  StatusOr<google::bigtable::v2::CheckAndMutateRowResponse> response_1 =
      selected_1.channel->AcquireStub()->CheckAndMutateRow(context_1, {}, {},
                                                           oc_1);
  ASSERT_STATUS_OK(response_1);
  EXPECT_TRUE(response_1->predicate_matched());

  SelectedChannel<BigtableStub> selected_2 =
      pool->GetChannelRandomTwoLeastUsed();
  ASSERT_THAT(selected_2.channel, Eq(replacement_ch));
  grpc::ClientContext context_2;
  OperationContext oc_2;
  StatusOr<google::bigtable::v2::CheckAndMutateRowResponse> response_2 =
      selected_2.channel->AcquireStub()->CheckAndMutateRow(context_2, {}, {},
                                                           oc_2);
  ASSERT_STATUS_OK(response_2);
  EXPECT_TRUE(response_2->predicate_matched());

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest,
       GetChannelAllChannelsBadDrainsAllAndSubsequentGetChannelSucceeds) {
  std::string const instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  DynamicChannelPoolSizingPolicy sizing_policy;
  sizing_policy.minimum_channel_pool_size = 4;
  sizing_policy.maximum_channel_pool_size = 8;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  std::vector<std::weak_ptr<ChannelUsage<BigtableStub>>> weak_bad_channels;
  for (int i = 0; i < 4; ++i) {
    auto ch = std::make_shared<ChannelUsage<BigtableStub>>(
        std::make_shared<MockBigtableStub>(), 3,
        internal::UnavailableError("all channels unhealthy"));
    weak_bad_channels.push_back(ch);
    channels.push_back(std::move(ch));
  }

  auto replacement_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*replacement_stub, CheckAndMutateRow)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         google::bigtable::v2::CheckAndMutateRowRequest const&,
                         OperationContext&) {
        google::bigtable::v2::CheckAndMutateRowResponse response;
        response.set_predicate_matched(true);
        return response;
      });
  auto replacement_ch =
      std::make_shared<ChannelUsage<BigtableStub>>(replacement_stub, 0);

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;
  EXPECT_CALL(stub_factory_fn, Call)
      .WillOnce(
          [&](std::uint32_t id, std::string const&, StubManager::Priming p) {
            EXPECT_THAT(id, Eq(4));
            EXPECT_THAT(p, Eq(StubManager::Priming::kNoPriming));
            return replacement_ch;
          });

  std::shared_ptr<DynamicChannelPool<BigtableStub>> pool =
      DynamicChannelPool<BigtableStub>::Create(
          instance_name, CompletionQueue(mock_cq_impl_), std::move(channels),
          refresh_state, stub_factory_fn.AsStdFunction(), sizing_policy,
          TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  SelectedChannel<BigtableStub> selected_1 =
      pool->GetChannelRandomTwoLeastUsed();
  ASSERT_THAT(selected_1.channel, Eq(replacement_ch));
  EXPECT_THAT(pool->size(), Eq(1));
  {
    std::scoped_lock<std::mutex> lock = wrapper.CreateLock();
    EXPECT_THAT(wrapper.draining_channels(lock), SizeIs(4));
    EXPECT_THAT(wrapper.draining_channels(lock), Each(NotNull()));
    EXPECT_THAT(wrapper.channels(lock), ElementsAre(replacement_ch));
  }
  for (std::weak_ptr<ChannelUsage<BigtableStub>> const& weak_ch :
       weak_bad_channels) {
    EXPECT_FALSE(weak_ch.expired());
  }

  grpc::ClientContext context_1;
  OperationContext oc_1;
  StatusOr<google::bigtable::v2::CheckAndMutateRowResponse> response_1 =
      selected_1.channel->AcquireStub()->CheckAndMutateRow(context_1, {}, {},
                                                           oc_1);
  ASSERT_STATUS_OK(response_1);
  EXPECT_TRUE(response_1->predicate_matched());

  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(1);
  SelectedChannel<BigtableStub> selected_2 =
      pool->GetChannelRandomTwoLeastUsed();
  ASSERT_THAT(selected_2.channel, Eq(replacement_ch));
  EXPECT_THAT(wrapper.num_pending_channels(), Eq(3));
  grpc::ClientContext context_2;
  OperationContext oc_2;
  StatusOr<google::bigtable::v2::CheckAndMutateRowResponse> response_2 =
      selected_2.channel->AcquireStub()->CheckAndMutateRow(context_2, {}, {},
                                                           oc_2);
  ASSERT_STATUS_OK(response_2);
  EXPECT_TRUE(response_2->predicate_matched());

  fake_cq_impl_->SimulateCompletion(false);
}

TEST_F(DynamicChannelPoolTest, CheckChannelPoolHealthNeedsIncrease) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      // Pool creation should set the pool size increase cooldown timer.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      // Pool creation should set the pool size increase cooldown timer.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 30));

  {
    sizing_policy.minimum_channel_pool_size = 1;
    sizing_policy.maximum_channel_pool_size = 1;
    auto pool = DynamicChannelPool<BigtableStub>::Create(
        instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
        stub_factory_fn.AsStdFunction(), sizing_policy,
        TransportType::kCloudPath);
    DynamicChannelPoolTestWrapper wrapper(pool);

    // ScheduleAddChannels will NOT be called as the pool has max channels.
    EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(0);
    auto lock = wrapper.CreateLock();
    wrapper.CheckPoolChannelHealth(lock);
    EXPECT_THAT(wrapper.num_pending_channels(), Eq(0));
  }
  {
    sizing_policy.minimum_channel_pool_size = 2;
    sizing_policy.maximum_channel_pool_size = 10;
    auto pool = DynamicChannelPool<BigtableStub>::Create(
        instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
        stub_factory_fn.AsStdFunction(), sizing_policy,
        TransportType::kCloudPath);
    DynamicChannelPoolTestWrapper wrapper(pool);

    // ScheduleAddChannels will be called.
    EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(1);
    auto lock = wrapper.CreateLock();
    wrapper.CheckPoolChannelHealth(lock);
    EXPECT_THAT(wrapper.num_pending_channels(), Eq(1));
  }
}

TEST_F(DynamicChannelPoolTest, CheckChannelPoolHealthNeedsDecrease) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;

  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      // Pool creation should set the pool size increase cooldown timer.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      })
      // ScheduleRemoveChannels should start polling.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.remove_channel_polling_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      })
      // ScheduleRemoveChannels should set the pool size increase cooldown
      // timer.
      .WillOnce([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return cq_.MakeRelativeTimer(std::chrono::seconds(600));
      });

  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 2));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 2));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 2));
  channels.push_back(std::make_shared<ChannelUsage<BigtableStub>>(
      std::make_shared<MockBigtableStub>(), 2));

  sizing_policy.minimum_channel_pool_size = 2;
  sizing_policy.maximum_channel_pool_size = 10;
  sizing_policy.minimum_average_outstanding_rpcs_per_channel = 5;
  auto pool = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  DynamicChannelPoolTestWrapper wrapper(pool);

  // ScheduleAddChannels will NOT be called.
  EXPECT_CALL(*mock_cq_impl_, RunAsync).Times(0);

  {
    auto lock = wrapper.CreateLock();
    wrapper.CheckPoolChannelHealth(lock);
  }

  EXPECT_THAT(wrapper.num_pending_channels(), Eq(0));
  EXPECT_THAT(pool->size(), Eq(3));
}

TEST_F(DynamicChannelPoolTest, TransportType) {
  auto instance_name =
      bigtable::InstanceResource(Project("my-project"), "my-instance")
          .FullName();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl_, std::chrono::milliseconds(1),
      std::chrono::milliseconds(10));
  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> channels;
  DynamicChannelPoolSizingPolicy sizing_policy;
  MockFunction<StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>>(
      std::uint32_t, std::string const&, StubManager::Priming)>
      stub_factory_fn;

  EXPECT_CALL(*mock_cq_impl_, MakeRelativeTimer)
      .WillRepeatedly([&](std::chrono::nanoseconds ns) {
        EXPECT_THAT(ns.count(),
                    Eq(std::chrono::nanoseconds(
                           sizing_policy.pool_size_decrease_cooldown_interval)
                           .count()));
        return make_ready_future(StatusOr(std::chrono::system_clock::now()));
      });

  auto pool_cloud = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kCloudPath);
  EXPECT_THAT(pool_cloud->transport_type(), Eq(TransportType::kCloudPath));

  auto pool_direct = DynamicChannelPool<BigtableStub>::Create(
      instance_name, CompletionQueue(mock_cq_impl_), channels, refresh_state,
      stub_factory_fn.AsStdFunction(), sizing_policy,
      TransportType::kDirectPath);
  EXPECT_THAT(pool_direct->transport_type(), Eq(TransportType::kDirectPath));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

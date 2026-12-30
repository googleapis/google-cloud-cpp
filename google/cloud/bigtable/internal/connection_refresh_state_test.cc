// Copyright 2020 Google LLC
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

#include "google/cloud/bigtable/internal/connection_refresh_state.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/bigtable/testing/mock_bigtable_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/testing_util/fake_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <chrono>
#include <thread>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

using ::google::cloud::bigtable::testing::MockBigtableStub;
using ::google::cloud::testing_util::IsOk;
using ::testing::Eq;
using ::testing::MockFunction;

using TimerFuture = future<StatusOr<std::chrono::system_clock::time_point>>;

class OutstandingTimersTest : public ::testing::Test {
 public:
  OutstandingTimersTest() : thread_([this] { cq_.Run(); }) {}
  ~OutstandingTimersTest() override {
    cq_.Shutdown();
    thread_.join();
  }

 protected:
  CompletionQueue cq_;
  std::thread thread_;
};

TEST_F(OutstandingTimersTest, Trivial) {
  // With MSVC 2019 (19.28.29334) the value from make_shared<>
  // must be captured.
  auto unused = std::make_shared<OutstandingTimers>(
      internal::GetCompletionQueueImpl(cq_));
}

TEST_F(OutstandingTimersTest, TimerFinishes) {
  auto registry = std::make_shared<OutstandingTimers>(
      internal::GetCompletionQueueImpl(cq_));
  promise<void> continuation_promise;
  auto t = cq_.MakeRelativeTimer(std::chrono::milliseconds(2))
               .then([&](TimerFuture fut) {
                 EXPECT_STATUS_OK(fut.get());
                 continuation_promise.set_value();
               });
  registry->RegisterTimer(std::move(t));
  continuation_promise.get_future().get();
  // This should be a noop.
  registry->CancelAll();
  // Calling it twice shouldn't hurt.
  registry->CancelAll();
}

TEST_F(OutstandingTimersTest, TimerIsCancelled) {
  auto registry = std::make_shared<OutstandingTimers>(
      internal::GetCompletionQueueImpl(cq_));
  promise<void> continuation_promise;
  auto t =
      cq_.MakeRelativeTimer(std::chrono::hours(10)).then([&](TimerFuture fut) {
        auto res = fut.get();
        EXPECT_FALSE(res);
        EXPECT_EQ(StatusCode::kCancelled, res.status().code());
        continuation_promise.set_value();
      });
  registry->RegisterTimer(std::move(t));
  registry->CancelAll();
  continuation_promise.get_future().get();
}

TEST_F(OutstandingTimersTest, TimerOutlivesRegistry) {
  auto registry = std::make_shared<OutstandingTimers>(
      internal::GetCompletionQueueImpl(cq_));
  promise<void> continuation_promise;
  auto t = cq_.MakeRelativeTimer(std::chrono::milliseconds(10))
               .then([&](TimerFuture fut) {
                 auto res = fut.get();
                 EXPECT_STATUS_OK(res);
                 continuation_promise.set_value();
               });
  registry->RegisterTimer(std::move(t));
  registry.reset();
  continuation_promise.get_future().get();
}

TEST_F(OutstandingTimersTest, TimerRegisteredAfterCancelAllGetCancelled) {
  auto registry = std::make_shared<OutstandingTimers>(
      internal::GetCompletionQueueImpl(cq_));
  promise<void> continuation_promise;
  auto t =
      cq_.MakeRelativeTimer(std::chrono::hours(10)).then([&](TimerFuture fut) {
        auto res = fut.get();
        EXPECT_FALSE(res);
        EXPECT_EQ(StatusCode::kCancelled, res.status().code());
        continuation_promise.set_value();
      });
  registry->CancelAll();
  registry->RegisterTimer(std::move(t));
  continuation_promise.get_future().get();
}

TEST(ConnectionRefreshState, Enabled) {
  using ms = std::chrono::milliseconds;
  ConnectionRefreshState state(nullptr, ms(0), ms(1000));
  EXPECT_TRUE(state.enabled());
}

TEST(ConnectionRefreshState, Disabled) {
  using ms = std::chrono::milliseconds;
  ConnectionRefreshState state(nullptr, ms(0), ms(0));
  EXPECT_FALSE(state.enabled());
}

TEST(ConnectionRefreshState, ClampsInvalidRanges) {
  using ms = std::chrono::milliseconds;
  ConnectionRefreshState disabled_with_min(nullptr, ms(1000), ms(0));
  EXPECT_FALSE(disabled_with_min.enabled());
  EXPECT_EQ(disabled_with_min.RandomizedRefreshDelay(), ms(0));

  ConnectionRefreshState negative_max(nullptr, ms(1000), ms(-50));
  EXPECT_FALSE(negative_max.enabled());
  EXPECT_EQ(negative_max.RandomizedRefreshDelay(), ms(0));

  ConnectionRefreshState negative_min(nullptr, ms(-100), ms(500));
  EXPECT_TRUE(negative_min.enabled());
  ms const delay = negative_min.RandomizedRefreshDelay();
  EXPECT_GE(delay, ms(0));
  EXPECT_LE(delay, ms(500));

  ConnectionRefreshState inverted(nullptr, ms(1000), ms(500));
  EXPECT_TRUE(inverted.enabled());
  EXPECT_EQ(inverted.RandomizedRefreshDelay(), ms(1000));
}

TEST(ConnectionRefreshState, ScheduleChannelRefreshNoopWhenDisabled) {
  using ms = std::chrono::milliseconds;
  auto mock_cq = std::make_shared<testing_util::MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);
  EXPECT_CALL(*mock_cq, RunAsync).Times(0);

  auto state =
      std::make_shared<ConnectionRefreshState>(mock_cq, ms(1000), ms(0));
  std::shared_ptr<grpc::Channel> channel =
      grpc::CreateChannel("localhost:1", grpc::InsecureChannelCredentials());

  ScheduleChannelRefresh(mock_cq, state, channel);
}

TEST(ConnectionRefreshState, ScheduleStubRefreshNoopWhenDisabled) {
  using ms = std::chrono::milliseconds;
  auto mock_cq = std::make_shared<testing_util::MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);
  EXPECT_CALL(*mock_cq, RunAsync).Times(0);

  auto state =
      std::make_shared<ConnectionRefreshState>(mock_cq, ms(1000), ms(0));
  auto mock_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub, AsyncPingAndWarm).Times(0);

  ScheduleStubRefresh(mock_cq, state, mock_stub,
                      internal::MakeImmutableOptions(Options{}),
                      "projects/my-project/instances/my-instance", {});
}

class ScheduleStubRefreshTest : public ::testing::Test {
 public:
  ScheduleStubRefreshTest() : thread1_([this] { cq_.Run(); }) {}
  ~ScheduleStubRefreshTest() override {
    cq_.Shutdown();
    thread1_.join();
  }

 protected:
  CompletionQueue cq_;
  std::thread thread1_;
};

TEST_F(ScheduleStubRefreshTest, RefreshedUsingAsyncPingAndWarm) {
  auto cq_impl = internal::GetCompletionQueueImpl(cq_);
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      cq_impl, std::chrono::milliseconds(1), std::chrono::milliseconds(2));
  std::string instance_name = "projects/my-project/instances/my-instance";

  // These promises are used to coordinate thread execution to ensure the test
  // does not finish before the CompletionQueue thread executes all the tasks
  // on the queue.
  promise<void> p;
  promise<StatusOr<google::bigtable::v2::PingAndWarmResponse>> p2;

  auto mock_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub, AsyncPingAndWarm)
      .WillRepeatedly(
          [&](CompletionQueue&, std::shared_ptr<grpc::ClientContext> const&,
              internal::ImmutableOptions const&,
              google::bigtable::v2::PingAndWarmRequest const& request,
              auto const&)
              -> future<StatusOr<google::bigtable::v2::PingAndWarmResponse>> {
            EXPECT_THAT(request.name(), Eq(instance_name));
            return p2.get_future();
          });

  MockFunction<void(Status const&)> mock_fn;
  EXPECT_CALL(mock_fn, Call).WillOnce([&p](Status const& s) -> void {
    EXPECT_THAT(s, IsOk());
    p.set_value();
  });

  ScheduleStubRefresh(cq_impl, refresh_state, mock_stub, instance_name,
                      mock_fn.AsStdFunction());
  p2.set_value(google::bigtable::v2::PingAndWarmResponse{});
  p.get_future().get();
}

TEST_F(ScheduleStubRefreshTest, RefreshTimerCancelled) {
  auto cq_impl = internal::GetCompletionQueueImpl(cq_);
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      cq_impl, std::chrono::seconds(60), std::chrono::seconds(120));
  std::string instance_name = "projects/my-project/instances/my-instance";

  auto mock_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub, AsyncPingAndWarm).Times(0);

  MockFunction<void(Status const&)> mock_fn;
  EXPECT_CALL(mock_fn, Call).Times(0);

  ScheduleStubRefresh(cq_impl, refresh_state, mock_stub, instance_name,
                      mock_fn.AsStdFunction());
  cq_impl->CancelAll();
}

TEST(ConnectionRefreshState,
     ScheduleStubRefreshForwardsImmutableOptionsAndEnforcesTimeout) {
  auto fake_cq_impl = std::make_shared<testing_util::FakeCompletionQueueImpl>();
  auto refresh_state = std::make_shared<ConnectionRefreshState>(
      fake_cq_impl, std::chrono::milliseconds(1), std::chrono::milliseconds(2));
  std::string const instance_name = "projects/my-project/instances/my-instance";
  internal::ImmutableOptions const immutable_options =
      internal::MakeImmutableOptions(
          Options{}
              .set<UserProjectOption>("my-quota-project")
              .set<bigtable::AppProfileIdOption>("my-app-profile")
              .set<bigtable::DeadlineOption>(std::chrono::milliseconds(1))
              .set<internal::GrpcSetupOption>([](grpc::ClientContext& ctx) {
                ctx.set_compression_algorithm(GRPC_COMPRESS_GZIP);
                ctx.set_deadline(std::chrono::system_clock::now() +
                                 std::chrono::hours(1));
              }));

  promise<StatusOr<google::bigtable::v2::PingAndWarmResponse>> p2;
  std::chrono::system_clock::time_point before;
  std::chrono::system_clock::time_point captured_deadline;

  auto mock_stub = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock_stub, AsyncPingAndWarm)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    internal::ImmutableOptions const& options,
                    google::bigtable::v2::PingAndWarmRequest const& request,
                    std::shared_ptr<OperationContext> const&) {
        EXPECT_NE(context, nullptr);
        if (context) {
          EXPECT_EQ(context->compression_algorithm(), GRPC_COMPRESS_GZIP);
          captured_deadline = context->deadline();
        }
        EXPECT_NE(options, nullptr);
        if (options) {
          EXPECT_THAT(options->get<UserProjectOption>(),
                      Eq("my-quota-project"));
        }
        EXPECT_THAT(request.name(), Eq(instance_name));
        EXPECT_THAT(request.app_profile_id(), Eq("my-app-profile"));
        return p2.get_future();
      });

  MockFunction<void(Status const&)> mock_fn;
  EXPECT_CALL(mock_fn, Call).WillOnce([](Status const& s) {
    EXPECT_THAT(s, IsOk());
  });

  ScheduleStubRefresh(fake_cq_impl, refresh_state, mock_stub, immutable_options,
                      instance_name, mock_fn.AsStdFunction());
  ASSERT_EQ(fake_cq_impl->size(), 1U);

  before = std::chrono::system_clock::now();
  fake_cq_impl->SimulateCompletion(true);
  std::chrono::system_clock::time_point const after =
      std::chrono::system_clock::now();
  EXPECT_GE(captured_deadline, before + std::chrono::seconds(9));
  EXPECT_LE(captured_deadline, after + std::chrono::seconds(11));

  p2.set_value(google::bigtable::v2::PingAndWarmResponse{});
  refresh_state->timers().CancelAll();
  while (!fake_cq_impl->empty()) {
    fake_cq_impl->SimulateCompletion(false);
  }
}

TEST(ConnectionRefreshState,
     ScheduleStubRefreshDefaultsUnsetAndEmptyAppProfileId) {
  std::string const instance_name = "projects/my-project/instances/my-instance";
  for (internal::ImmutableOptions const& immutable_options : {
           internal::ImmutableOptions{},
           internal::MakeImmutableOptions(Options{}),
           internal::MakeImmutableOptions(
               Options{}.set<bigtable::AppProfileIdOption>("")),
       }) {
    auto fake_cq_impl =
        std::make_shared<testing_util::FakeCompletionQueueImpl>();
    auto refresh_state = std::make_shared<ConnectionRefreshState>(
        fake_cq_impl, std::chrono::milliseconds(1),
        std::chrono::milliseconds(2));

    auto mock_stub = std::make_shared<MockBigtableStub>();
    EXPECT_CALL(*mock_stub, AsyncPingAndWarm)
        .WillOnce([&](CompletionQueue&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      internal::ImmutableOptions const&,
                      google::bigtable::v2::PingAndWarmRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          EXPECT_THAT(request.name(), Eq(instance_name));
          EXPECT_THAT(request.app_profile_id(), Eq("default"));
          return make_ready_future(
              make_status_or(google::bigtable::v2::PingAndWarmResponse{}));
        });

    MockFunction<void(Status const&)> mock_fn;
    EXPECT_CALL(mock_fn, Call).WillOnce([](Status const& s) {
      EXPECT_THAT(s, IsOk());
    });

    ScheduleStubRefresh(fake_cq_impl, refresh_state, mock_stub,
                        immutable_options, instance_name,
                        mock_fn.AsStdFunction());
    ASSERT_EQ(fake_cq_impl->size(), 1U);
    fake_cq_impl->SimulateCompletion(true);

    refresh_state->timers().CancelAll();
    while (!fake_cq_impl->empty()) {
      fake_cq_impl->SimulateCompletion(false);
    }
  }
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

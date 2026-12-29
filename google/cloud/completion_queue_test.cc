// Copyright 2019 Google LLC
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

#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/default_completion_queue_impl.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/fake_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_async_response_reader.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/protobuf/duration.pb.h"
#include "google/protobuf/timestamp.pb.h"
#include <gmock/gmock.h>
#include <grpcpp/completion_queue.h>
#include <grpcpp/support/async_unary_call.h>
#include <grpcpp/support/status.h>
#include <algorithm>
#include <chrono>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::FakeCompletionQueueImpl;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AnyOfArray;
using ::testing::Contains;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::Pair;
using ::testing::StrictMock;

using Request = google::protobuf::Duration;
using Response = google::protobuf::Timestamp;
using MockResponseReader =
    ::google::cloud::testing_util::MockAsyncResponseReader<Response>;

class MockClient {
 public:
  MOCK_METHOD(
      std::unique_ptr<grpc::ClientAsyncResponseReaderInterface<Response>>,
      AsyncGetResponse,
      (grpc::ClientContext*, Request const&, grpc::CompletionQueue* cq));

  MOCK_METHOD(std::unique_ptr<::grpc::ClientAsyncReaderInterface<Response>>,
              AsyncResponseStream,
              (grpc::ClientContext*, Request const&,
               grpc::CompletionQueue* cq));
};

class MockRowReader : public grpc::ClientAsyncReaderInterface<Response> {
 public:
  MOCK_METHOD(void, StartCall, (void*), (override));
  MOCK_METHOD(void, ReadInitialMetadata, (void*), (override));
  MOCK_METHOD(void, Read, (Response*, void*), (override));
  MOCK_METHOD(void, Finish, (grpc::Status*, void*), (override));
};

class MockOperation : public internal::AsyncGrpcOperation {
 public:
  MOCK_METHOD(void, Cancel, (), (override));
  MOCK_METHOD(bool, Notify, (bool), (override));
};

/// @test A regression test for #5141
TEST(CompletionQueueTest, TimerCancel) {
  // The magic numbers in this test (number of iterations, threads, etc.) were
  // originally tuned to repro #5141 in 99 out of 100 runs using the
  // workstations available at the time. Since then, the number of iterations
  // was reduced. The higher numbers were making the test take too long with a
  // new implementation of gRPC C++ Alarms: the new implementation expires the
  // alarm in a I/O thread vs. sometimes using the thread scheduling the alarm.
  // We still expect sufficient signal from this regression test.
  CompletionQueue cq;
  std::vector<std::thread> runners;
  std::generate_n(std::back_inserter(runners), 4, [&cq] {
    return std::thread([](CompletionQueue c) { c.Run(); }, cq);
  });

  using TimerFuture = future<StatusOr<std::chrono::system_clock::time_point>>;
  auto worker = [&](CompletionQueue cq) {
    for (int i = 0; i != 1000; ++i) {
      std::vector<TimerFuture> timers;
      for (int j = 0; j != 10; ++j) {
        timers.push_back(cq.MakeRelativeTimer(std::chrono::microseconds(10)));
      }
      cq.CancelAll();
      for (auto& t : timers) t.cancel();
    }
  };
  std::vector<std::thread> workers;
  std::generate_n(std::back_inserter(workers), 8,
                  [&] { return std::thread(worker, cq); });

  for (auto& t : workers) t.join();
  cq.Shutdown();
  for (auto& t : runners) t.join();
}

/// @test Verify that the basic functionality in a CompletionQueue works.
TEST(CompletionQueueTest, TimerSmokeTest) {
  CompletionQueue cq;
  std::thread t([&cq] { cq.Run(); });

  using ms = std::chrono::milliseconds;
  promise<void> wait_for_sleep;
  cq.MakeRelativeTimer(ms(2))
      .then([&wait_for_sleep](
                future<StatusOr<std::chrono::system_clock::time_point>>) {
        wait_for_sleep.set_value();
      })
      .get();

  auto f = wait_for_sleep.get_future();
  EXPECT_EQ(std::future_status::ready, f.wait_for(ms(0)));
  cq.Shutdown();
  t.join();
}

TEST(CompletionQueueTest, MockSmokeTest) {
  auto mock = std::make_shared<FakeCompletionQueueImpl>();

  CompletionQueue cq(mock);
  using ms = std::chrono::milliseconds;
  promise<void> wait_for_sleep;
  cq.MakeRelativeTimer(ms(20000)).then(
      [&wait_for_sleep](
          future<StatusOr<std::chrono::system_clock::time_point>>) {
        wait_for_sleep.set_value();
      });
  mock->SimulateCompletion(/*ok=*/true);

  auto f = wait_for_sleep.get_future();
  EXPECT_EQ(std::future_status::ready, f.wait_for(ms(0)));
  cq.Shutdown();
}

TEST(CompletionQueueTest, ShutdownWithPending) {
  using ms = std::chrono::milliseconds;

  future<void> timer;
  {
    CompletionQueue cq;
    std::thread runner([&cq] { cq.Run(); });
    // In very rare conditions the timer would expire before we get a chance to
    // call `cq.Shutdown()`, use a little loop to avoid this. In most runs this
    // loop will exit after the first iteration. By my measurements the loop
    // would need to run more than once every 10,000 runs. On the other hand,
    // this should prevent the flake reported in #4384.
    for (auto i = 0; i != 5; ++i) {
      timer = cq.MakeRelativeTimer(ms(500)).then(
          [](future<StatusOr<std::chrono::system_clock::time_point>> f) {
            // Timer still runs to completion after `Shutdown`.
            EXPECT_STATUS_OK(f.get().status());
          });
      if (timer.wait_for(ms(0)) == std::future_status::timeout) break;
      // This should be so rare that it is Okay to fail the test. We expect a
      // the following assertion to fail once every 10^25 runs, if we see even
      // one that means something is terribly wrong with my math and/or the
      // code.
      ASSERT_NE(i, 4);
    }
    cq.Shutdown();
    runner.join();
  }
  EXPECT_EQ(std::future_status::ready, timer.wait_for(ms(0)));
}

TEST(CompletionQueueTest, ShutdownWithPendingFake) {
  using ms = std::chrono::milliseconds;
  CompletionQueue cq(std::make_shared<FakeCompletionQueueImpl>());
  auto timer = cq.MakeRelativeTimer(ms(500));
  cq.CancelAll();
  cq.Shutdown();
  EXPECT_EQ(StatusCode::kCancelled, timer.get().status().code());
}

TEST(CompletionQueueTest, CanCancelAllEvents) {
  CompletionQueue cq;
  promise<void> done;
  std::thread runner([&cq, &done] {
    cq.Run();
    done.set_value();
  });
  for (int i = 0; i < 3; ++i) {
    using hours = std::chrono::hours;
    cq.MakeRelativeTimer(hours(1)).then(
        [](future<StatusOr<std::chrono::system_clock::time_point>> result) {
          // Cancelled timers return CANCELLED status.
          EXPECT_EQ(StatusCode::kCancelled, result.get().status().code());
        });
  }
  using ms = std::chrono::milliseconds;
  auto f = done.get_future();
  EXPECT_EQ(std::future_status::timeout, f.wait_for(ms(1)));
  cq.Shutdown();
  EXPECT_EQ(std::future_status::timeout, f.wait_for(ms(1)));
  cq.CancelAll();
  f.wait();
  EXPECT_TRUE(f.is_ready());
  runner.join();
}

TEST(CompletionQueueTest, MakeUnaryRpc) {
  using ms = std::chrono::milliseconds;

  auto mock_cq = std::make_shared<FakeCompletionQueueImpl>();
  CompletionQueue cq(mock_cq);

  auto mock_reader = std::make_unique<MockResponseReader>();
  EXPECT_CALL(*mock_reader, Finish)
      .WillOnce([](Response* response, grpc::Status* status, void*) {
        response->set_seconds(123);
        response->set_nanos(456);
        *status = grpc::Status::OK;
      });
  MockClient mock_client;
  EXPECT_CALL(mock_client, AsyncGetResponse)
      .WillOnce([&mock_reader](grpc::ClientContext*, Request const& request,
                               grpc::CompletionQueue*) {
        EXPECT_EQ(request.seconds(), 123);
        // This looks like a double delete, but it is not because
        // std::unique_ptr<grpc::ClientAsyncResponseReaderInterface<T>> is
        // specialized to not delete. :shrug:
        return std::unique_ptr<
            grpc::ClientAsyncResponseReaderInterface<Response>>(
            mock_reader.get());
      });

  std::thread runner([&cq] { cq.Run(); });

  Request request;
  request.set_seconds(123);
  future<void> done =
      cq.MakeUnaryRpc(
            [&mock_client](grpc::ClientContext* context, Request const& request,
                           grpc::CompletionQueue* cq) {
              return mock_client.AsyncGetResponse(context, request, cq);
            },
            request, std::make_unique<grpc::ClientContext>())
          .then([](auto f) {
            auto response = f.get();
            ASSERT_STATUS_OK(response);
            EXPECT_EQ(response->seconds(), 123);
            EXPECT_EQ(response->nanos(), 456);
          });

  mock_cq->SimulateCompletion(true);

  EXPECT_EQ(std::future_status::ready, done.wait_for(ms(0)));

  cq.Shutdown();
  runner.join();
}

TEST(CompletionQueueTest, MakeUnaryRpcImpl) {
  using ms = std::chrono::milliseconds;

  auto mock_cq = std::make_shared<FakeCompletionQueueImpl>();
  CompletionQueue cq(mock_cq);

  auto mock_reader = std::make_unique<MockResponseReader>();
  EXPECT_CALL(*mock_reader, Finish)
      .WillOnce([](Response* response, grpc::Status* status, void*) {
        response->set_seconds(123);
        response->set_nanos(456);
        *status = grpc::Status::OK;
      });
  MockClient mock_client;
  EXPECT_CALL(mock_client, AsyncGetResponse)
      .WillOnce([&mock_reader](grpc::ClientContext*, Request const& request,
                               grpc::CompletionQueue*) {
        EXPECT_EQ(request.seconds(), 123);
        // This looks like a double delete, but it is not because
        // std::unique_ptr<grpc::ClientAsyncResponseReaderInterface<T>> is
        // specialized to not delete. :shrug:
        return std::unique_ptr<
            grpc::ClientAsyncResponseReaderInterface<Response>>(
            mock_reader.get());
      });

  std::thread runner([&cq] { cq.Run(); });

  Request request;
  request.set_seconds(123);
  future<void> done =
      internal::MakeUnaryRpcImpl<Request, Response>(
          cq,
          [&mock_client](grpc::ClientContext* context, Request const& request,
                         grpc::CompletionQueue* cq) {
            return mock_client.AsyncGetResponse(context, request, cq);
          },
          request, std::make_shared<grpc::ClientContext>())
          .then([](future<StatusOr<Response>> f) {
            auto response = f.get();
            ASSERT_STATUS_OK(response);
            EXPECT_EQ(response->seconds(), 123);
            EXPECT_EQ(response->nanos(), 456);
          });

  mock_cq->SimulateCompletion(true);

  EXPECT_EQ(std::future_status::ready, done.wait_for(ms(0)));

  cq.Shutdown();
  runner.join();
}

TEST(CompletionQueueTest, MakeStreamingReadRpc) {
  auto mock_cq = std::make_shared<FakeCompletionQueueImpl>();
  CompletionQueue cq(mock_cq);

  auto mock_reader = std::make_unique<MockRowReader>();
  EXPECT_CALL(*mock_reader, StartCall).Times(1);
  EXPECT_CALL(*mock_reader, Read).Times(2);
  EXPECT_CALL(*mock_reader, Finish).Times(1);

  MockClient mock_client;
  EXPECT_CALL(mock_client, AsyncResponseStream)
      .WillOnce([&mock_reader](grpc::ClientContext*, Request const& request,
                               grpc::CompletionQueue*) {
        EXPECT_EQ(request.seconds(), 123);
        return std::unique_ptr<grpc::ClientAsyncReaderInterface<Response>>(
            mock_reader.release());
      });

  std::thread runner([&cq] { cq.Run(); });

  Request request;
  request.set_seconds(123);

  int on_read_counter = 0;
  int on_finish_counter = 0;
  (void)cq.MakeStreamingReadRpc(
      [&mock_client](grpc::ClientContext* context, Request const& request,
                     grpc::CompletionQueue* cq) {
        return mock_client.AsyncResponseStream(context, request, cq);
      },
      request, std::make_unique<grpc::ClientContext>(),
      [&on_read_counter](Response const&) {
        ++on_read_counter;
        return make_ready_future(true);
      },
      [&on_finish_counter](Status const&) { ++on_finish_counter; });

  // Simulate the OnStart() completion
  mock_cq->SimulateCompletion(true);
  // Simulate the first Read() completion
  mock_cq->SimulateCompletion(true);
  EXPECT_EQ(1, on_read_counter);
  EXPECT_EQ(0, on_finish_counter);

  // Simulate a Read() returning false
  mock_cq->SimulateCompletion(false);
  EXPECT_EQ(1, on_read_counter);
  EXPECT_EQ(0, on_finish_counter);

  // Simulate the Finish() call completing asynchronously
  mock_cq->SimulateCompletion(false);
  EXPECT_EQ(1, on_read_counter);
  EXPECT_EQ(1, on_finish_counter);

  cq.Shutdown();
  runner.join();
}

TEST(CompletionQueueTest, MakeRpcsAfterShutdown) {
  using ms = std::chrono::milliseconds;

  auto mock_cq = std::make_shared<FakeCompletionQueueImpl>();
  CompletionQueue cq(mock_cq);

  // Use `StrictMock` to enforce that there are no calls made on the client.
  StrictMock<MockClient> mock_client;
  std::thread runner([&cq] { cq.Run(); });
  cq.Shutdown();

  Request r1;
  r1.set_seconds(123);
  future<void> done =
      internal::MakeUnaryRpcImpl<Request, Response>(
          cq,
          [&mock_client](grpc::ClientContext* context, Request const& request,
                         grpc::CompletionQueue* cq) {
            return mock_client.AsyncGetResponse(context, request, cq);
          },
          r1, std::make_unique<grpc::ClientContext>())
          .then([](future<StatusOr<Response>> f) {
            auto status = f.get().status();
            EXPECT_THAT(status, StatusIs(StatusCode::kCancelled));
            auto const& metadata = status.error_info().metadata();
            EXPECT_THAT(metadata,
                        Contains(Pair("gl-cpp.error.origin", "client")));
          });

  Request r2;
  r2.set_seconds(123);
  (void)cq.MakeStreamingReadRpc(
      [&mock_client](grpc::ClientContext* context, Request const& request,
                     grpc::CompletionQueue* cq) {
        return mock_client.AsyncResponseStream(context, request, cq);
      },
      r2, std::make_unique<grpc::ClientContext>(),
      [](Response const&) {
        ADD_FAILURE() << "OnReadHandler unexpectedly called";
        return make_ready_future(true);
      },
      [](Status const& status) {
        EXPECT_EQ(StatusCode::kCancelled, status.code());
        auto const& metadata = status.error_info().metadata();
        EXPECT_THAT(metadata, Contains(Pair("gl-cpp.error.origin", "client")));
      });

  mock_cq->SimulateCompletion(true);
  EXPECT_EQ(std::future_status::ready, done.wait_for(ms(0)));
  runner.join();
}

TEST(CompletionQueueTest, RunAsync) {
  CompletionQueue cq;

  std::thread runner([&cq] { cq.Run(); });

  std::promise<void> done_promise;
  cq.RunAsync([&done_promise](CompletionQueue&) { done_promise.set_value(); });

  auto done = done_promise.get_future();
  done.get();

  cq.Shutdown();
  runner.join();
}

TEST(CompletionQueueTest, RunAsyncVoid) {
  CompletionQueue cq;

  std::thread runner([&cq] { cq.Run(); });

  std::promise<void> done_promise;
  cq.RunAsync([&done_promise] { done_promise.set_value(); });

  auto done = done_promise.get_future();
  done.get();

  cq.Shutdown();
  runner.join();
}

TEST(CompletionQueueTest, RunAsyncCompletionQueueDestroyed) {
  auto cq_impl = std::make_shared<FakeCompletionQueueImpl>();

  std::promise<void> done_promise;
  {
    CompletionQueue cq(cq_impl);
    cq.RunAsync([&done_promise](CompletionQueue& cq) {
      done_promise.set_value();
      cq.Shutdown();
    });
  }
  cq_impl->SimulateCompletion(true);

  done_promise.get_future().get();
}

TEST(CompletionQueueTest, RunAsyncMoveOnly) {
  struct MoveOnly {
    promise<void> p;
    void operator()(CompletionQueue&) { p.set_value(); }
  };
  static_assert(!std::is_copy_assignable<MoveOnly>::value,
                "MoveOnly test type should not copy-assignable");

  promise<void> p;
  auto done = p.get_future();
  CompletionQueue cq;
  std::thread t{[&cq] { cq.Run(); }};
  cq.RunAsync(MoveOnly{std::move(p)});
  done.get();
  cq.Shutdown();
  t.join();
}

TEST(CompletionQueueTest, RunAsyncMoveOnlyVoid) {
  struct MoveOnly {
    promise<void> p;
    void operator()() { p.set_value(); }
  };
  static_assert(!std::is_copy_assignable<MoveOnly>::value,
                "MoveOnly test type should not copy-assignable");

  promise<void> p;
  auto done = p.get_future();
  CompletionQueue cq;
  std::thread t{[&cq] { cq.Run(); }};
  cq.RunAsync(MoveOnly{std::move(p)});
  done.get();
  cq.Shutdown();
  t.join();
}

TEST(CompletionQueueTest, RunAsyncThread) {
  CompletionQueue cq;

  std::set<std::thread::id> runner_ids;
  auto constexpr kRunners = 8;
  std::vector<std::thread> runners(kRunners);
  for (auto& t : runners) {
    promise<std::thread::id> started;
    auto f = started.get_future();
    t = std::thread(
        [&cq](promise<std::thread::id> p) {
          p.set_value(std::this_thread::get_id());
          cq.Run();
        },
        std::move(started));
    runner_ids.insert(f.get());
  }

  auto constexpr kIterations = 10000;
  std::vector<promise<std::thread::id>> pending(kIterations);
  std::vector<future<std::thread::id>> actual;
  for (int i = 0; i != kIterations; ++i) {
    auto& p = pending[i];
    actual.push_back(p.get_future());
    cq.RunAsync(
        [&p](CompletionQueue&) { p.set_value(std::this_thread::get_id()); });
  }

  for (auto& done : actual) {
    auto id = done.get();
    EXPECT_THAT(runner_ids, Contains(id));
  }

  cq.Shutdown();
  for (auto& t : runners) t.join();
}

using RunAsyncBlocker = ::google::cloud::testing_util::AsyncSequencer<void>;

TEST(CompletionQueueTest, RunAsyncParallel) {
  auto impl = std::make_shared<internal::DefaultCompletionQueueImpl>();
  CompletionQueue cq(impl);
  auto constexpr kRunners = 16;
  std::vector<std::thread> runners(kRunners);
  std::generate(runners.begin(), runners.end(),
                [&cq] { return std::thread{[&cq] { cq.Run(); }}; });

  RunAsyncBlocker blocker;
  auto on_run_async = [&blocker] { blocker.PushBack().get(); };
  auto wait = [&blocker] { return blocker.PopFront(); };

  // Start an async function and block it... this will help us verify that
  // different functions get called in different threads. Start with just one:
  cq.RunAsync(on_run_async);
  wait().set_value();

  // Verify we never exceed 15 threads running in parallel, because we want to
  // reserve 1 thread for the I/O loop.
  auto constexpr kIterations = 100;
  auto constexpr kRepeats = 8;
  for (int i = 0; i != kIterations; ++i) {
    auto const n = kRepeats * kRunners;
    for (int j = 0; j != n; ++j) cq.RunAsync(on_run_async);
    for (int j = 0; j != n; ++j) wait().set_value();
  }
  EXPECT_GT(kRunners, blocker.MaxSize());

  cq.Shutdown();
  for (auto& t : runners) t.join();
  // We do not expect a lot of calls to Notify(), maybe kRunners * kIterations
  // at most, but let's be conservative.
  EXPECT_LE(impl->notify_counter(), kIterations * kRunners * kRepeats / 4);
}

TEST(CompletionQueueTest, RunAsyncSingleThreaded) {
  auto impl = std::make_shared<internal::DefaultCompletionQueueImpl>();
  CompletionQueue cq(impl);
  std::thread t{[&] { cq.Run(); }};

  // Make each function in RunAsync() block under control of this thread.
  RunAsyncBlocker blocker;
  auto on_run_async = [&blocker] { blocker.PushBack().get(); };
  auto wait = [&blocker] { return blocker.PopFront(); };

  // Verify that scheduling multiple async functions works.
  auto constexpr kIterations = 100;
  for (int i = 0; i != kIterations; ++i) cq.RunAsync(on_run_async);
  for (int i = 0; i != kIterations; ++i) wait().set_value();

  cq.Shutdown();
  t.join();
  EXPECT_LT(kIterations / 2, impl->notify_counter());
}

TEST(CompletionQueueTest, RunAsyncSingleThread) {
  CompletionQueue cq;
  std::thread runner{[](CompletionQueue cq) { cq.Run(); }, cq};

  RunAsyncBlocker blocker;
  auto on_run_async = [&blocker] { blocker.PushBack().get(); };
  auto wait = [&blocker] { return blocker.PopFront(); };

  // Verify we can schedule multiple calls and they eventually all finish.
  for (int i = 0; i != 32; ++i) {
    cq.RunAsync(on_run_async);
    wait().set_value();
  }

  cq.Shutdown();
  runner.join();
}

TEST(CompletionQueueTest, NoRunAsyncAfterShutdown) {
  CompletionQueue cq;

  std::thread runner([&cq] { cq.Run(); });

  promise<void> a;
  promise<void> b;
  promise<void> c;
  cq.RunAsync([&] {
    a.set_value();
    b.get_future().wait();
  });
  a.get_future().wait();
  cq.Shutdown();
  b.set_value();
  cq.RunAsync([&c] { c.set_value(); });
  auto f = c.get_future();
  using ms = std::chrono::milliseconds;
  // After runner is joined there will be no activity in the CQ, so this is not
  // likely to flake. If the promise was ever going to be satisfied it would
  // have been
  runner.join();
  EXPECT_EQ(std::future_status::timeout, f.wait_for(ms(0)));
}

class RunAsyncTest : public ::testing::TestWithParam<int> {};

TEST_P(RunAsyncTest, Torture) {
  auto impl = std::make_shared<internal::DefaultCompletionQueueImpl>();
  CompletionQueue cq(impl);

  std::vector<std::thread> runners(GetParam());
  std::generate(runners.begin(), runners.end(),
                [&cq] { return std::thread{[&cq] { cq.Run(); }}; });

  auto constexpr kThreads = 16;
  auto const iterations = GetParam() == 1 ? 50 : 100 * GetParam();
  std::mutex mu;
  std::condition_variable cv;
  int timer_count = kThreads * iterations;
  int async_count = kThreads * iterations;
  auto on_timer = [&](future<StatusOr<std::chrono::system_clock::time_point>>) {
    std::lock_guard<std::mutex> lk(mu);
    if (--timer_count == 0) cv.notify_one();
  };
  auto on_async = [&] {
    std::lock_guard<std::mutex> lk(mu);
    if (--async_count == 0) cv.notify_one();
  };
  auto wait = [&] {
    std::unique_lock<std::mutex> lk(mu);
    cv.wait(lk, [&] { return timer_count == 0 && async_count == 0; });
  };
  auto worker = [&](CompletionQueue cq) {
    for (int i = 0; i != iterations; ++i) {
      cq.MakeRelativeTimer(std::chrono::microseconds(1)).then(on_timer);
      cq.RunAsync(on_async);
    }
  };
  std::vector<std::thread> workers(kThreads);
  std::generate(workers.begin(), workers.end(),
                [&worker, &cq] { return std::thread{worker, cq}; });
  for (auto& w : workers) w.join();
  wait();
  cq.Shutdown();
  for (auto& r : runners) r.join();

  // This test is largely here to trigger (now fixed) race conditions under TSAN
  // and/or deadlocks under load. Just getting here is enough to declare
  // success, but we should verify that at least some interesting stuff
  // happened.
  EXPECT_GE(impl->thread_pool_hwm(), GetParam() / 2);
  // We would like to assert "RunAsync() used a good portion of the available
  // threads". That is flaky when the "available" threads is small. With one
  // thread obviously just 1 gets used. Even with 4 threads, by design it will
  // be at most 3, and at least 1, but it does not always hit 2. It seems all we
  // can do reliably is test for the entire range.
  auto const max_run_async_pool_hwm = GetParam() > 1 ? GetParam() - 1 : 1;
  EXPECT_GE(impl->run_async_pool_hwm(), 1);
  EXPECT_LE(impl->run_async_pool_hwm(), max_run_async_pool_hwm);
  // We expect at least one notify per timer.
  EXPECT_GE(impl->notify_counter(), kThreads * iterations);
  // We expect at most one notify per RunAsync(), because this test sequences
  // the RunAsync() calls we often hit the upper bound.
  EXPECT_LE(impl->notify_counter(),
            kThreads * iterations + kThreads * iterations);
}

TEST_P(RunAsyncTest, TortureBursts) {
  auto impl = std::make_shared<internal::DefaultCompletionQueueImpl>();
  CompletionQueue cq(impl);

  auto constexpr kThreads = 16;
  std::vector<std::thread> tasks(kThreads);
  std::generate(tasks.begin(), tasks.end(), [&cq] {
    return std::thread{[](CompletionQueue cq) { cq.Run(); }, cq};
  });

  auto burst = [&](std::int64_t n) {
    std::mutex mu;
    std::condition_variable cv;
    std::int64_t remaining = n;
    auto on_async = [&] {
      std::unique_lock<std::mutex> lk(mu);
      if (--remaining == 0) cv.notify_one();
      lk.unlock();
    };
    auto wait = [&] {
      std::unique_lock<std::mutex> lk(mu);
      cv.wait(lk, [&] { return remaining == 0; });
    };
    for (std::int64_t i = 0; i != n; ++i) {
      cq.RunAsync(on_async);
    }
    wait();
    return 0;
  };

  auto constexpr kBurstCount = 100;
  auto const burst_size = GetParam() * kThreads * 8;
  for (int i = 0; i != kBurstCount; ++i) {
    // In the single-threaded case, the CQ may have DrainAsyncOnIdle() calls
    // scheduled from the previous iteration. We need to drain them from the
    // queue or they may skew the counts below. We could have just changed the
    // expected count, but that seems like it makes the test less interesting.
    cq.MakeRelativeTimer(std::chrono::microseconds(10)).get();
    cq.MakeRelativeTimer(std::chrono::microseconds(10)).get();
    burst(burst_size);
  }
  cq.Shutdown();

  // This test is largely here to trigger (now fixed) race conditions under TSAN
  // and/or deadlocks under load. If the threads join the test passed.
  for (auto& t : tasks) t.join();

  // At least one of the notifications should be avoided (thus _LT and not _LE):
  EXPECT_LT(impl->notify_counter(), kBurstCount * burst_size);
}

INSTANTIATE_TEST_SUITE_P(RunAsyncTest, RunAsyncTest,
                         ::testing::Values(1, 4, 16));

// Sets up a timer that reschedules itself and verifies we can shut down
// cleanly whether we call `CancelAll()` on the queue first or not.
namespace {
using TimerFuture = future<StatusOr<std::chrono::system_clock::time_point>>;

void RunAndReschedule(CompletionQueue& cq, bool ok,
                      std::chrono::seconds duration) {
  if (ok) {
    cq.MakeRelativeTimer(duration).then([&cq, duration](TimerFuture result) {
      RunAndReschedule(cq, result.get().ok(), duration);
    });
  }
}
}  // namespace

TEST(CompletionQueueTest, ShutdownWithReschedulingTimer) {
  CompletionQueue cq;
  std::thread t([&cq] { cq.Run(); });

  RunAndReschedule(cq, /*ok=*/true, std::chrono::seconds(1));

  cq.Shutdown();
  t.join();
  // This is a "neither crashed nor hung" test. Reaching this point is success.
  SUCCEED();
}

TEST(CompletionQueueTest, ShutdownWithFastReschedulingTimer) {
  auto constexpr kThreadCount = 32;
  auto constexpr kTimerCount = 100;
  CompletionQueue cq;
  std::vector<std::thread> threads(kThreadCount);
  std::generate_n(threads.begin(), threads.size(),
                  [&cq] { return std::thread([&cq] { cq.Run(); }); });

  for (int i = 0; i != kTimerCount; ++i) {
    RunAndReschedule(cq, /*ok=*/true, std::chrono::seconds(0));
  }

  promise<void> wait;
  cq.MakeRelativeTimer(std::chrono::milliseconds(1)).then([&wait](TimerFuture) {
    wait.set_value();
  });
  wait.get_future().get();
  cq.Shutdown();
  for (auto& t : threads) {
    t.join();
  }
  // This is a "neither crashed nor hung" test. Reaching this point is success.
  SUCCEED();
}

TEST(CompletionQueueTest, CancelAndShutdownWithReschedulingTimer) {
  CompletionQueue cq;
  std::thread t([&cq] { cq.Run(); });

  RunAndReschedule(cq, /*ok=*/true, std::chrono::seconds(1));

  cq.CancelAll();
  cq.Shutdown();
  t.join();
  // This is a "neither crashed nor hung" test. Reaching this point is success.
  SUCCEED();
}

TEST(CompletionQueueTest, CancelTimerSimple) {
  CompletionQueue cq;
  std::thread t([&cq] { cq.Run(); });

  using ms = std::chrono::milliseconds;
  auto fut = cq.MakeRelativeTimer(ms(20000));
  fut.cancel();
  auto tp = fut.get();
  EXPECT_THAT(tp, Not(IsOk()));
  cq.Shutdown();
  t.join();
}

TEST(CompletionQueueTest, CancelTimerContinuation) {
  CompletionQueue cq;
  std::thread t([&cq] { cq.Run(); });

  using ms = std::chrono::milliseconds;
  auto fut = cq.MakeRelativeTimer(ms(20000)).then(
      [](future<StatusOr<std::chrono::system_clock::time_point>> f) {
        return f.get().status();
      });
  fut.cancel();
  auto status = fut.get();
  EXPECT_THAT(status, Not(IsOk()));
  cq.Shutdown();
  t.join();
}

TEST(CompletionQueueTest, ImplStartOperationDuplicate) {
  auto impl = std::make_shared<internal::DefaultCompletionQueueImpl>();
  auto op = std::make_shared<MockOperation>();

  impl->StartOperation(op, [](void*) {});

#if GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  EXPECT_THROW(
      try {
        impl->StartOperation(op, [](void*) {});
      } catch (std::exception const& ex) {
        EXPECT_THAT(ex.what(), HasSubstr("duplicate operation"));
        throw;
      },
      std::runtime_error);
#else
  EXPECT_DEATH_IF_SUPPORTED(impl->StartOperation(op, [](void*) {}),
                            "duplicate operation");
#endif  // GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
}

class PlaceholderOperation : public internal::AsyncGrpcOperation {
 public:
  void Cancel() override {}
  bool Notify(bool) override { return true; }
};

/// @test Verify if operation starter doesn't deadlock on CompletionQueue
TEST(CompletionQueueTest, StartOperationMayOperateOnCq) {
  auto impl = std::make_shared<internal::DefaultCompletionQueueImpl>();
  CompletionQueue cq(impl);
  std::thread t([&] { cq.Run(); });
  promise<void> run_async_promise;
  impl->StartOperation(std::make_shared<PlaceholderOperation>(), [&](void*) {
    cq.MakeRelativeTimer(std::chrono::seconds(0))
        .then([&](future<StatusOr<std::chrono::system_clock::time_point>>) {
          run_async_promise.set_value();
        });
  });
  run_async_promise.get_future().get();
  cq.Shutdown();
  t.join();
}

// Reports which threads run and destroy the owning function.
class ThreadReporter {
 public:
  ThreadReporter(promise<std::thread::id> ran,
                 promise<std::thread::id> destroyed)
      : ran_(std::move(ran)), destroyed_(std::move(destroyed)) {}
  ~ThreadReporter() { destroyed_.set_value(std::this_thread::get_id()); }

  void ReportRun() { ran_.set_value(std::this_thread::get_id()); }

 private:
  promise<std::thread::id> ran_;
  promise<std::thread::id> destroyed_;
};

/// @test Verify `RunAsyncOrInline()` on a live queue runs and destroys each
/// function on a thread running the queue, never on the calling thread.
TEST(CompletionQueueTest, RunAsyncOrInlineThread) {
  CompletionQueue cq;

  std::set<std::thread::id> runner_ids;
  int constexpr kRunners = 8;
  std::vector<std::thread> runners(kRunners);
  for (std::thread& t : runners) {
    promise<std::thread::id> started;
    future<std::thread::id> runner_id = started.get_future();
    t = std::thread(
        [&cq](promise<std::thread::id> p) {
          p.set_value(std::this_thread::get_id());
          cq.Run();
        },
        std::move(started));
    runner_ids.insert(runner_id.get());
  }

  // An implementation that arms the alarm before attaching the function
  // (such as a timer followed by `.then()`) runs inline on the calling thread
  // only when the queue wins a race. Schedule enough calls for that race to
  // surface.
  int constexpr kIterations = 10000;
  std::vector<future<std::thread::id>> ran_futures;
  std::vector<future<std::thread::id>> destroyed_futures;
  for (int i = 0; i != kIterations; ++i) {
    promise<std::thread::id> ran_promise;
    promise<std::thread::id> destroyed_promise;
    ran_futures.push_back(ran_promise.get_future());
    destroyed_futures.push_back(destroyed_promise.get_future());
    internal::RunAsyncOrInline(
        cq, [reporter = std::make_unique<ThreadReporter>(
                 std::move(ran_promise), std::move(destroyed_promise))] {
          reporter->ReportRun();
        });
  }

  auto const get_id = [](future<std::thread::id>& f) { return f.get(); };
  std::vector<std::thread::id> ran_ids(ran_futures.size());
  std::transform(ran_futures.begin(), ran_futures.end(), ran_ids.begin(),
                 get_id);
  std::vector<std::thread::id> destroyed_ids(destroyed_futures.size());
  std::transform(destroyed_futures.begin(), destroyed_futures.end(),
                 destroyed_ids.begin(), get_id);
  EXPECT_THAT(ran_ids, Each(AnyOfArray(runner_ids)));
  EXPECT_THAT(destroyed_ids, Each(AnyOfArray(runner_ids)));

  cq.Shutdown();
  for (std::thread& t : runners) t.join();
}

/// @test Verify `RunAsyncOrInline()` called from the thread running the queue
/// returns before the function runs.
TEST(CompletionQueueTest, RunAsyncOrInlineDefersFromQueueThread) {
  CompletionQueue cq;
  std::thread runner([&cq] { cq.Run(); });

  promise<bool> call_returned_first;
  cq.RunAsync([&cq, &call_returned_first] {
    // Only one thread runs the queue, so `call_returned` is read and written
    // exclusively on that thread.
    auto call_returned = std::make_shared<bool>(false);
    internal::RunAsyncOrInline(cq, [&call_returned_first, call_returned] {
      call_returned_first.set_value(*call_returned);
    });
    *call_returned = true;
  });

  EXPECT_TRUE(call_returned_first.get_future().get());
  cq.Shutdown();
  runner.join();
}

/// @test Verify `RunAsyncOrInline()` on a shut-down queue runs its function
/// inside the call.
TEST(CompletionQueueTest, RunAsyncOrInlineRunsInlineAfterShutdown) {
  CompletionQueue cq;
  std::thread runner([&cq] { cq.Run(); });
  cq.Shutdown();
  runner.join();

  std::vector<std::thread::id> ran_on;
  internal::RunAsyncOrInline(
      cq, [&ran_on] { ran_on.push_back(std::this_thread::get_id()); });
  EXPECT_THAT(ran_on, ElementsAre(std::this_thread::get_id()));
}

/// @test Verify a function still pending when `Shutdown()` is called runs on
/// the thread running the queue.
TEST(CompletionQueueTest, RunAsyncOrInlineRunsPendingOnShutdown) {
  CompletionQueue cq;
  std::thread runner([&cq] { cq.Run(); });
  std::thread::id const runner_id = runner.get_id();

  // Park the queue thread so the function scheduled below cannot run before
  // `Shutdown()` is called.
  promise<void> parked;
  promise<void> release;
  internal::RunAsyncOrInline(
      cq, [&parked, released = release.get_future()]() mutable {
        parked.set_value();
        released.get();
      });
  parked.get_future().get();

  // Written by the queue thread and read only after it exits.
  std::vector<std::thread::id> ran_on;
  internal::RunAsyncOrInline(
      cq, [&ran_on] { ran_on.push_back(std::this_thread::get_id()); });
  cq.Shutdown();
  release.set_value();
  runner.join();

  EXPECT_THAT(ran_on, ElementsAre(runner_id));
}

/// @test Verify `RunAsyncOrInline()` runs its function exactly once when
/// another thread calls `Shutdown()` concurrently.
TEST(CompletionQueueTest, RunAsyncOrInlineRacingShutdown) {
  int constexpr kIterations = 64;
  // With no delay, `Shutdown()` can take effect before `RunAsyncOrInline()`
  // schedules the function. Delay it by more yields on each iteration so the
  // iterations cover shutdown before, during, and after the call.
  int constexpr kYieldStep = 64;
  std::vector<int> run_counts(kIterations, 0);
  for (int i = 0; i != kIterations; ++i) {
    CompletionQueue cq;
    std::thread runner([cq]() mutable { cq.Run(); });
    std::thread shutdown([cq, yields = i * kYieldStep]() mutable {
      for (int y = 0; y != yields; ++y) std::this_thread::yield();
      cq.Shutdown();
    });
    // Either this thread (inline) or `runner` runs the function; `run_counts`
    // is read only after `runner` joins.
    int& run_count = run_counts[i];
    internal::RunAsyncOrInline(cq, [&run_count] { ++run_count; });
    shutdown.join();
    runner.join();
  }
  EXPECT_THAT(run_counts, Each(Eq(1)));
}

/// @test Verify `CancelAll()` does not stop a function scheduled with
/// `RunAsyncOrInline()` from running.
TEST(CompletionQueueTest, RunAsyncOrInlineIgnoresCancelAll) {
  CompletionQueue cq;
  promise<void> ran;
  // No thread is running the queue yet, so the function is still pending when
  // `CancelAll()` is called.
  internal::RunAsyncOrInline(cq, [&ran] { ran.set_value(); });
  cq.CancelAll();

  std::thread runner([&cq] { cq.Run(); });
  ran.get_future().get();
  cq.Shutdown();
  runner.join();
}

/// @test Verify a function scheduled with `RunAsyncOrInline()` can re-enter
/// the queue, including to schedule a timer or another function.
TEST(CompletionQueueTest, RunAsyncOrInlineCanReenter) {
  CompletionQueue cq;
  std::thread runner([&cq] { cq.Run(); });

  promise<void> timer_expired;
  promise<void> nested_ran;
  internal::RunAsyncOrInline(cq, [&cq, &timer_expired, &nested_ran] {
    cq.MakeRelativeTimer(std::chrono::microseconds(1))
        .then([&timer_expired](
                  future<StatusOr<std::chrono::system_clock::time_point>>) {
          timer_expired.set_value();
        });
    internal::RunAsyncOrInline(cq, [&nested_ran] { nested_ran.set_value(); });
  });

  timer_expired.get_future().get();
  nested_ran.get_future().get();
  cq.Shutdown();
  runner.join();
}

struct RunAsyncOrInlineTestOption {
  using Type = std::string;
};

// Reports the `RunAsyncOrInlineTestOption` value in effect when the owning
// function runs, and when it is destroyed.
class OptionReporter {
 public:
  OptionReporter(promise<std::string> ran, promise<std::string> destroyed)
      : ran_(std::move(ran)), destroyed_(std::move(destroyed)) {}
  ~OptionReporter() { destroyed_.set_value(CurrentValue()); }

  void ReportRun() { ran_.set_value(CurrentValue()); }

 private:
  static std::string CurrentValue() {
    return internal::CurrentOptions().get<RunAsyncOrInlineTestOption>();
  }

  promise<std::string> ran_;
  promise<std::string> destroyed_;
};

/// @test Verify a function scheduled with `RunAsyncOrInline()` runs, and is
/// destroyed, with the options that were in effect when it was scheduled.
TEST(CompletionQueueTest, RunAsyncOrInlineRestoresOptions) {
  CompletionQueue cq;
  std::thread runner([&cq] { cq.Run(); });

  promise<std::string> ran_promise;
  promise<std::string> destroyed_promise;
  future<std::string> ran_with = ran_promise.get_future();
  future<std::string> destroyed_with = destroyed_promise.get_future();
  {
    internal::OptionsSpan span(
        Options{}.set<RunAsyncOrInlineTestOption>("test-value"));
    internal::RunAsyncOrInline(
        cq, [reporter = std::make_unique<OptionReporter>(
                 std::move(ran_promise), std::move(destroyed_promise))] {
          reporter->ReportRun();
        });
  }

  EXPECT_THAT(ran_with.get(), Eq("test-value"));
  // The function still sees these options when it is destroyed because it is
  // destroyed right after it runs, before the options are reset.
  EXPECT_THAT(destroyed_with.get(), Eq("test-value"));
  cq.Shutdown();
  runner.join();
}

/// @test Verify `RunAsyncOrInline()` accepts move-only functions.
TEST(CompletionQueueTest, RunAsyncOrInlineMoveOnly) {
  struct MoveOnly {
    promise<void> done;
    void operator()() { done.set_value(); }
  };
  static_assert(!std::is_copy_assignable<MoveOnly>::value,
                "MoveOnly test type should not be copy-assignable");

  promise<void> ran;
  future<void> done = ran.get_future();
  CompletionQueue cq;
  std::thread runner([&cq] { cq.Run(); });
  internal::RunAsyncOrInline(cq, MoveOnly{std::move(ran)});
  done.get();
  cq.Shutdown();
  runner.join();
}

class RunAsyncOrInlineFakeTest : public ::testing::TestWithParam<bool> {};

/// @test Verify `FakeCompletionQueueImpl` holds a function scheduled with
/// `RunAsyncOrInline()` until the test simulates a completion, and then runs
/// it whether or not the simulated completion is successful.
TEST_P(RunAsyncOrInlineFakeTest, RunsOnSimulatedCompletion) {
  auto fake = std::make_shared<FakeCompletionQueueImpl>();
  CompletionQueue cq(fake);
  int run_count = 0;
  internal::RunAsyncOrInline(cq, [&run_count] { ++run_count; });
  EXPECT_THAT(run_count, Eq(0));
  EXPECT_THAT(fake->size(), Eq(1U));

  fake->SimulateCompletion(/*ok=*/GetParam());
  EXPECT_THAT(run_count, Eq(1));
  EXPECT_TRUE(fake->empty());
}

INSTANTIATE_TEST_SUITE_P(RunAsyncOrInlineFakeTest, RunAsyncOrInlineFakeTest,
                         ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return std::string(info.param ? "Ok" : "NotOk");
                         });

/// @test Verify shutting down a `FakeCompletionQueueImpl` runs a pending
/// function scheduled with `RunAsyncOrInline()`.
TEST(CompletionQueueTest, RunAsyncOrInlineFakeRunsOnShutdown) {
  CompletionQueue cq(std::make_shared<FakeCompletionQueueImpl>());
  int run_count = 0;
  internal::RunAsyncOrInline(cq, [&run_count] { ++run_count; });
  EXPECT_THAT(run_count, Eq(0));

  cq.Shutdown();
  EXPECT_THAT(run_count, Eq(1));
}

/// @test Verify `CancelAll()` on a `FakeCompletionQueueImpl` does not drop a
/// pending function scheduled with `RunAsyncOrInline()`.
TEST(CompletionQueueTest, RunAsyncOrInlineFakeIgnoresCancelAll) {
  auto fake = std::make_shared<FakeCompletionQueueImpl>();
  CompletionQueue cq(fake);
  int run_count = 0;
  internal::RunAsyncOrInline(cq, [&run_count] { ++run_count; });

  cq.CancelAll();
  EXPECT_THAT(run_count, Eq(0));
  EXPECT_THAT(fake->size(), Eq(1U));

  fake->SimulateCompletion(/*ok=*/true);
  EXPECT_THAT(run_count, Eq(1));
}

/// @test Verify a shut-down `FakeCompletionQueueImpl` runs a function inside
/// the `RunAsyncOrInline()` call, and that the function can re-enter the queue.
TEST(CompletionQueueTest, RunAsyncOrInlineFakeRunsInlineAfterShutdown) {
  CompletionQueue cq(std::make_shared<FakeCompletionQueueImpl>());
  cq.Shutdown();

  int run_count = 0;
  int nested_run_count = 0;
  // Re-entering the queue deadlocks if the fake holds its mutex while running
  // the function.
  internal::RunAsyncOrInline(cq, [&cq, &run_count, &nested_run_count] {
    ++run_count;
    internal::RunAsyncOrInline(cq, [&nested_run_count] { ++nested_run_count; });
  });
  EXPECT_THAT(run_count, Eq(1));
  EXPECT_THAT(nested_run_count, Eq(1));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

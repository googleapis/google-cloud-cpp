// Copyright 2023 Google LLC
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

#include "google/cloud/internal/rest_completion_queue_impl.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;

TEST(RestCompletionQueueImplTest, TimerSmokeTest) {
  auto impl = std::make_unique<RestCompletionQueueImpl>();
  CompletionQueue cq(std::move(impl));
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

TEST(RestCompletionQueueImplTest, RunAsync) {
  auto impl = std::make_unique<RestCompletionQueueImpl>();
  CompletionQueue cq(std::move(impl));

  std::thread runner([&cq] { cq.Run(); });

  std::promise<void> done_promise;
  cq.RunAsync([&done_promise](CompletionQueue&) { done_promise.set_value(); });

  auto done = done_promise.get_future();
  done.get();

  cq.Shutdown();
  runner.join();
}

TEST(RestCompletionQueueImplTest, RunAsyncVoid) {
  auto impl = std::make_unique<RestCompletionQueueImpl>();
  CompletionQueue cq(std::move(impl));

  std::thread runner([&cq] { cq.Run(); });

  std::promise<void> done_promise;
  cq.RunAsync([&done_promise] { done_promise.set_value(); });

  auto done = done_promise.get_future();
  done.get();

  cq.Shutdown();
  runner.join();
}

TEST(RestCompletionQueueImplTest, RunAsyncMoveOnly) {
  struct MoveOnly {
    promise<void> p;
    void operator()(CompletionQueue&) { p.set_value(); }
  };
  static_assert(!std::is_copy_assignable<MoveOnly>::value,
                "MoveOnly test type should not copy-assignable");

  promise<void> p;
  auto done = p.get_future();
  auto impl = std::make_unique<RestCompletionQueueImpl>();
  CompletionQueue cq(std::move(impl));
  std::thread t{[&cq] { cq.Run(); }};
  cq.RunAsync(MoveOnly{std::move(p)});
  done.get();
  cq.Shutdown();
  t.join();
}

TEST(RestCompletionQueueImplTest, RunAsyncMoveOnlyVoid) {
  struct MoveOnly {
    promise<void> p;
    void operator()() { p.set_value(); }
  };
  static_assert(!std::is_copy_assignable<MoveOnly>::value,
                "MoveOnly test type should not copy-assignable");

  promise<void> p;
  auto done = p.get_future();
  auto impl = std::make_unique<RestCompletionQueueImpl>();
  CompletionQueue cq(std::move(impl));
  std::thread t{[&cq] { cq.Run(); }};
  cq.RunAsync(MoveOnly{std::move(p)});
  done.get();
  cq.Shutdown();
  t.join();
}

TEST(RestCompletionQueueImplTest, RunAsyncThread) {
  auto impl = std::make_unique<RestCompletionQueueImpl>();
  CompletionQueue cq(std::move(impl));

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

// The purpose of this test is to model the "LRO per thread" paradigm which
// uses a new thread per LRO operation and only uses the CompletionQueue to
// join the thread after the work has been done.
TEST(RestCompletionQueueImplTest, RunAsyncSingleRunner) {
  auto impl = std::make_shared<RestCompletionQueueImpl>();
  CompletionQueue cq(impl);
  std::thread t{[&] { cq.Run(); }};

  auto constexpr kIterations = 100;
  std::atomic<int> threads_joined{0};
  std::vector<std::pair<future<void>, std::thread>> workers;
  std::vector<promise<void>> work;
  for (int i = 0; i != kIterations; ++i) {
    promise<void> p;
    work.push_back(std::move(p));
  }

  for (int i = 0; i != kIterations; ++i) {
    auto& p = work[i];
    auto f = p.get_future();
    workers.emplace_back(std::move(f), [&work, i]() { work[i].set_value(); });
  }

  std::vector<future<void>> results;
  for (auto& w : workers) {
    auto f = std::move(w.first);
    results.push_back(f.then(
        [t1 = std::move(w.second), cq, &threads_joined](auto f2) mutable {
          cq.RunAsync([t2 = std::move(t1), &threads_joined]() mutable {
            ASSERT_FALSE(std::this_thread::get_id() == t2.get_id());
            t2.join();
            ++threads_joined;
          });
          f2.get();
        }));
  }

  for (auto& r : results) {
    r.get();
  }

  cq.Shutdown();
  t.join();
  EXPECT_THAT(impl->run_async_counter(), Eq(kIterations));
  EXPECT_THAT(threads_joined, Eq(kIterations));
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

// Runs a callback when the owning function is destroyed.
//
// Create the callback and the guard in local variables before capturing the
// guard. MSVC 2022 fails with an internal compiler error (C1001) when the
// callback's lambdas are nested inside a lambda init-capture.
class RunOnDestroy {
 public:
  explicit RunOnDestroy(std::function<void()> callback)
      : callback_(std::move(callback)) {}
  ~RunOnDestroy() { callback_(); }

  RunOnDestroy(RunOnDestroy const&) = delete;
  RunOnDestroy& operator=(RunOnDestroy const&) = delete;

 private:
  std::function<void()> callback_;
};

struct RunAsyncOrInlineTestOption {
  using Type = std::string;
};

// Reports the `RunAsyncOrInlineTestOption` value in effect when the owning
// function runs and when it is destroyed.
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

/// @test Verify `RunAsyncOrInline()` on a live queue runs and destroys its
/// function on the thread running the queue.
TEST(RestCompletionQueueImplTest, RunAsyncOrInlineThread) {
  CompletionQueue cq(std::make_shared<RestCompletionQueueImpl>());
  std::thread runner([&cq] { cq.Run(); });

  promise<std::thread::id> ran_on;
  promise<std::thread::id> destroyed_on;
  future<std::thread::id> ran_future = ran_on.get_future();
  future<std::thread::id> destroyed_future = destroyed_on.get_future();
  internal::RunAsyncOrInline(cq,
                             [reporter = std::make_unique<ThreadReporter>(
                                  std::move(ran_on), std::move(destroyed_on))] {
                               reporter->ReportRun();
                             });

  EXPECT_THAT(ran_future.get(), Eq(runner.get_id()));
  EXPECT_THAT(destroyed_future.get(), Eq(runner.get_id()));
  cq.Shutdown();
  runner.join();
}

/// @test Verify the destructor of a function scheduled on a live queue can
/// re-enter the queue without deadlocking.
TEST(RestCompletionQueueImplTest, RunAsyncOrInlineDestructorCanReenter) {
  CompletionQueue cq(std::make_shared<RestCompletionQueueImpl>());
  std::thread runner([&cq] { cq.Run(); });

  promise<std::thread::id> nested_ran_on;
  future<std::thread::id> nested_future = nested_ran_on.get_future();
  std::function<void()> on_destroy = [&cq, &nested_ran_on] {
    internal::RunAsyncOrInline(cq, [&nested_ran_on] {
      nested_ran_on.set_value(std::this_thread::get_id());
    });
  };
  auto guard = std::make_unique<RunOnDestroy>(std::move(on_destroy));
  internal::RunAsyncOrInline(cq, [guard = std::move(guard)] { (void)guard; });

  EXPECT_THAT(nested_future.get(), Eq(runner.get_id()));
  cq.Shutdown();
  runner.join();
}

/// @test Verify the destructor of a pending function drained during
/// `Shutdown()` can re-enter the queue without deadlocking.
TEST(RestCompletionQueueImplTest,
     RunAsyncOrInlinePendingDestructorCanReenterOnShutdown) {
  CompletionQueue cq(std::make_shared<RestCompletionQueueImpl>());
  std::thread runner([&cq] { cq.Run(); });
  std::thread::id const runner_id = runner.get_id();

  // Park the queue thread so the function scheduled below drains after
  // `Shutdown()` begins.
  promise<void> parked;
  promise<void> release;
  internal::RunAsyncOrInline(
      cq, [&parked, released = release.get_future()]() mutable {
        parked.set_value();
        released.get();
      });
  parked.get_future().get();

  // Written by the queue thread and read only after it exits.
  std::vector<std::thread::id> nested_ran_on;
  std::function<void()> on_destroy = [&cq, &nested_ran_on] {
    internal::RunAsyncOrInline(cq, [&nested_ran_on] {
      nested_ran_on.push_back(std::this_thread::get_id());
    });
  };
  auto guard = std::make_unique<RunOnDestroy>(std::move(on_destroy));
  internal::RunAsyncOrInline(cq, [guard = std::move(guard)] { (void)guard; });
  cq.Shutdown();
  release.set_value();
  runner.join();

  EXPECT_THAT(nested_ran_on, ElementsAre(runner_id));
}

/// @test Verify `RunAsyncOrInline()` runs and destroys its function with the
/// options that were in effect when it was scheduled.
TEST(RestCompletionQueueImplTest, RunAsyncOrInlineRestoresOptions) {
  CompletionQueue cq(std::make_shared<RestCompletionQueueImpl>());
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
  EXPECT_THAT(destroyed_with.get(), Eq("test-value"));
  cq.Shutdown();
  runner.join();
}

/// @test Verify `RunAsyncOrInline()` on a shut-down queue runs its function
/// inside the call.
TEST(RestCompletionQueueImplTest, RunAsyncOrInlineRunsInlineAfterShutdown) {
  CompletionQueue cq(std::make_shared<RestCompletionQueueImpl>());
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
TEST(RestCompletionQueueImplTest, RunAsyncOrInlineRunsPendingOnShutdown) {
  CompletionQueue cq(std::make_shared<RestCompletionQueueImpl>());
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

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

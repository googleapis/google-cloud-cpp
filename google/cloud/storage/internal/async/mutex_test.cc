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

#include "google/cloud/storage/internal/async/mutex.h"
#include "absl/base/thread_annotations.h"
#include <gmock/gmock.h>
#include <thread>
#include <type_traits>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

static_assert(!std::is_copy_constructible_v<Mutex>);
static_assert(!std::is_copy_assignable_v<Mutex>);
static_assert(!std::is_move_constructible_v<Mutex>);
static_assert(!std::is_move_assignable_v<Mutex>);

static_assert(!std::is_copy_constructible_v<MutexLock>);
static_assert(!std::is_copy_assignable_v<MutexLock>);
static_assert(!std::is_move_constructible_v<MutexLock>);
static_assert(!std::is_move_assignable_v<MutexLock>);

static_assert(!std::is_copy_constructible_v<UniqueLock>);
static_assert(!std::is_copy_assignable_v<UniqueLock>);
static_assert(!std::is_move_constructible_v<UniqueLock>);
static_assert(!std::is_move_assignable_v<UniqueLock>);

bool TryLockFromAnotherThread(Mutex& mu) {
  bool locked = false;
  std::thread t([&] {
    if (mu.try_lock()) {
      locked = true;
      mu.unlock();
    }
  });
  t.join();
  return locked;
}

class GuardedCounter {
 public:
  void Increment() {
    MutexLock lk(mu_);
    IncrementLocked();
  }

  bool TryIncrement() {
    if (!mu_.try_lock()) return false;
    IncrementLocked();
    mu_.unlock();
    return true;
  }

  int ValueWithUniqueLock() const {
    UniqueLock lk(mu_);
    lk.unlock();
    lk.lock();
    int const current = value_;
    lk.unlock();
    return current;
  }

 private:
  void IncrementLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) { ++value_; }

  mutable Mutex mu_;
  int value_ ABSL_GUARDED_BY(mu_) = 0;
};

TEST(MutexTest, LockUnlockAndTryLock) {
  Mutex mu;
  if (mu.try_lock()) {
    EXPECT_FALSE(TryLockFromAnotherThread(mu));
    mu.unlock();
  } else {
    FAIL() << "try_lock() failed on unlocked mutex";
  }
  EXPECT_TRUE(TryLockFromAnotherThread(mu));

  mu.lock();
  EXPECT_FALSE(TryLockFromAnotherThread(mu));
  mu.unlock();
  EXPECT_TRUE(TryLockFromAnotherThread(mu));
}

TEST(MutexTest, MutexLock) {
  Mutex mu;
  {
    MutexLock lk(mu);
    EXPECT_FALSE(TryLockFromAnotherThread(mu));
  }
  EXPECT_TRUE(TryLockFromAnotherThread(mu));
}

TEST(MutexTest, UniqueLockUnlockAndRelock) {
  Mutex mu;
  {
    UniqueLock lk(mu);
    EXPECT_TRUE(lk.owns_lock());
    EXPECT_FALSE(TryLockFromAnotherThread(mu));

    lk.unlock();
    EXPECT_FALSE(lk.owns_lock());
    EXPECT_TRUE(TryLockFromAnotherThread(mu));

    lk.lock();
    EXPECT_TRUE(lk.owns_lock());
    EXPECT_FALSE(TryLockFromAnotherThread(mu));
  }
  EXPECT_TRUE(TryLockFromAnotherThread(mu));
}

TEST(MutexTest, GuardedAccessAcrossThreads) {
  GuardedCounter counter;
  static constexpr int kIterations = 1000;
  std::thread t1([&] {
    for (int i = 0; i < kIterations; ++i) counter.Increment();
  });
  std::thread t2([&] {
    for (int i = 0; i < kIterations; ++i) counter.Increment();
  });
  t1.join();
  t2.join();
  EXPECT_TRUE(counter.TryIncrement());
  EXPECT_EQ(counter.ValueWithUniqueLock(), 2 * kIterations + 1);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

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

constexpr int kMaxTryLockAttempts = 100;

bool TryLockEventually(Mutex& mu) ABSL_EXCLUSIVE_TRYLOCK_FUNCTION(true, mu) {
  for (int i = 0; i < kMaxTryLockAttempts; ++i) {
    if (mu.try_lock()) return true;
    std::this_thread::yield();
  }
  return false;
}

bool TryLockFromAnotherThread(Mutex& mu, int attempts) {
  bool locked = false;
  std::thread t([&] {
    for (int i = 0; i < attempts; ++i) {
      if (mu.try_lock()) {
        locked = true;
        mu.unlock();
        return;
      }
      if (i + 1 < attempts) std::this_thread::yield();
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
  if (TryLockEventually(mu)) {
    EXPECT_FALSE(TryLockFromAnotherThread(mu, 1));
    mu.unlock();
  } else {
    FAIL() << "try_lock() failed on unlocked mutex after retries";
  }
  EXPECT_TRUE(TryLockFromAnotherThread(mu, kMaxTryLockAttempts));

  mu.lock();
  EXPECT_FALSE(TryLockFromAnotherThread(mu, 1));
  mu.unlock();
  EXPECT_TRUE(TryLockFromAnotherThread(mu, kMaxTryLockAttempts));
}

TEST(MutexTest, MutexLock) {
  Mutex mu;
  {
    MutexLock lk(mu);
    EXPECT_FALSE(TryLockFromAnotherThread(mu, 1));
  }
  EXPECT_TRUE(TryLockFromAnotherThread(mu, kMaxTryLockAttempts));
}

TEST(MutexTest, UniqueLockUnlockAndRelock) {
  Mutex mu;
  {
    UniqueLock lk(mu);
    EXPECT_TRUE(lk.owns_lock());
    EXPECT_FALSE(TryLockFromAnotherThread(mu, 1));

    lk.unlock();
    EXPECT_FALSE(lk.owns_lock());
    EXPECT_TRUE(TryLockFromAnotherThread(mu, kMaxTryLockAttempts));

    lk.lock();
    EXPECT_TRUE(lk.owns_lock());
    EXPECT_FALSE(TryLockFromAnotherThread(mu, 1));
  }
  EXPECT_TRUE(TryLockFromAnotherThread(mu, kMaxTryLockAttempts));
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
  bool incremented = false;
  for (int i = 0; i < kMaxTryLockAttempts && !incremented; ++i) {
    incremented = counter.TryIncrement();
    if (!incremented) std::this_thread::yield();
  }
  EXPECT_TRUE(incremented);
  EXPECT_EQ(counter.ValueWithUniqueLock(), 2 * kIterations + 1);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

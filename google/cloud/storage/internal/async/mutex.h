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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_MUTEX_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_MUTEX_H

#include "google/cloud/version.h"
#include "absl/base/thread_annotations.h"
#include <mutex>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Thin `std::mutex` wrapper annotated for Clang `-Wthread-safety`.
 *
 * `libstdc++` does not annotate `std::mutex` or `std::unique_lock` with
 * capability attributes. On compilers without thread-safety attributes the
 * annotations expand to nothing.
 */
class ABSL_LOCKABLE Mutex {
 public:
  Mutex() = default;
  ~Mutex() = default;
  Mutex(Mutex const&) = delete;
  Mutex& operator=(Mutex const&) = delete;

  void lock() ABSL_EXCLUSIVE_LOCK_FUNCTION() { mu_.lock(); }
  void unlock() ABSL_UNLOCK_FUNCTION() { mu_.unlock(); }
  bool try_lock() ABSL_EXCLUSIVE_TRYLOCK_FUNCTION(true) {
    return mu_.try_lock();
  }

 private:
  friend class MutexLock;
  friend class UniqueLock;

  std::mutex mu_;
};

/// Scoped lock guard for `Mutex`, annotated for Clang `-Wthread-safety`.
class ABSL_SCOPED_LOCKABLE MutexLock {
 public:
  explicit MutexLock(Mutex& mu) ABSL_EXCLUSIVE_LOCK_FUNCTION(mu)
      : lk_(mu.mu_) {}
  ~MutexLock() ABSL_UNLOCK_FUNCTION() = default;
  MutexLock(MutexLock const&) = delete;
  MutexLock& operator=(MutexLock const&) = delete;

 private:
  std::lock_guard<std::mutex> lk_;
};

/// Scoped lock for `Mutex` supporting explicit `unlock()` and `lock()`.
class ABSL_SCOPED_LOCKABLE UniqueLock {
 public:
  explicit UniqueLock(Mutex& mu) ABSL_EXCLUSIVE_LOCK_FUNCTION(mu)
      : lk_(mu.mu_) {}
  ~UniqueLock() ABSL_UNLOCK_FUNCTION() = default;
  UniqueLock(UniqueLock const&) = delete;
  UniqueLock& operator=(UniqueLock const&) = delete;

  void lock() ABSL_EXCLUSIVE_LOCK_FUNCTION() { lk_.lock(); }
  void unlock() ABSL_UNLOCK_FUNCTION() { lk_.unlock(); }
  bool owns_lock() const noexcept { return lk_.owns_lock(); }

 private:
  std::unique_lock<std::mutex> lk_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_MUTEX_H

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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_BIDI_STREAM_BUDGET_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_BIDI_STREAM_BUDGET_H

#include "google/cloud/version.h"
#include <atomic>
#include <cstddef>
#include <memory>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class BidiStreamBudget;

/**
 * Move-only RAII token representing one reserved bidirectional stream slot in
 * a `BidiStreamBudget`.
 *
 * Destruction or `Release()` atomically decrements the owning budget's slot
 * counter at most once. Individual `BidiStreamBudgetLease` instances have
 * single-owner thread safety (do not mutate the same instance concurrently
 * across threads). A lease shares ownership of its budget, so it may safely
 * outlive the connection that created it.
 */
class [[nodiscard]] BidiStreamBudgetLease {
 public:
  BidiStreamBudgetLease() = default;
  ~BidiStreamBudgetLease();

  BidiStreamBudgetLease(BidiStreamBudgetLease const&) = delete;
  BidiStreamBudgetLease& operator=(BidiStreamBudgetLease const&) = delete;

  BidiStreamBudgetLease(BidiStreamBudgetLease&&) noexcept = default;
  BidiStreamBudgetLease& operator=(BidiStreamBudgetLease&& other) noexcept;

  /// Returns true when this lease holds an active slot in its owning budget.
  bool active() const noexcept { return budget_ != nullptr; }

  /// Releases the reserved slot early. Idempotent.
  void Release() noexcept;

 private:
  friend class BidiStreamBudget;

  explicit BidiStreamBudgetLease(std::shared_ptr<BidiStreamBudget> budget);

  std::shared_ptr<BidiStreamBudget> budget_;
};

/**
 * Connection-level stream budget controller.
 *
 * Uses an atomic counter to limit secondary `BidiReadObject` streams across
 * all descriptors opened on an `AsyncConnectionImpl`. Each stream holds a
 * `BidiStreamBudgetLease` while open:
 *
 * - `AcquirePrimary()` always succeeds, so opening a new descriptor never
 *   fails because of the budget. The primary stream is still counted.
 * - `TryAcquire()` succeeds only while `in_use() < max_streams()`.
 *
 * This limits opening new secondary streams rather than imposing a hard cap on
 * total concurrent streams: primary streams may push `in_use()` above
 * `max_streams()`, and already-active secondary streams remain open until idle
 * or finished. For example, with `max_streams() == 2`, one descriptor holding
 * a primary and a secondary fills the budget; opening a second descriptor
 * brings `in_use()` to 3. No new secondary stream is admitted until `in_use()`
 * drops below `max_streams()`.
 *
 * @par Thread Safety
 * All member functions may be called concurrently from any thread.
 */
class BidiStreamBudget : public std::enable_shared_from_this<BidiStreamBudget> {
 public:
  /**
   * Creates a budget that admits new secondary streams while
   * `in_use() < max_streams`.
   *
   * Passing `0` rejects all secondary streams (`TryAcquire()` always returns
   * an inactive lease) while still allowing primary streams; it does not
   * disable the limit. Pass `std::numeric_limits<std::size_t>::max()` for an
   * effectively unlimited budget.
   */
  static std::shared_ptr<BidiStreamBudget> Create(std::size_t max_streams);

  /// Returns the configured maximum number of concurrent streams.
  std::size_t max_streams() const noexcept { return max_streams_; }

  /// Returns the number of currently active leases (may exceed `max_streams()`
  /// when primary descriptors overshoot the budget).
  std::size_t in_use() const noexcept {
    return in_use_.load(std::memory_order_relaxed);
  }

  /// Returns true when active leases have reached or exceeded `max_streams()`
  /// (always true when `max_streams() == 0`).
  bool IsUnderPressure() const noexcept;

  /// Unconditionally reserves one slot for a primary stream, even when
  /// `in_use() >= max_streams()`. Always returns an active lease.
  BidiStreamBudgetLease AcquirePrimary();

  /// Attempts to reserve one slot for a secondary stream without exceeding
  /// `max_streams()`. Returns an inactive lease when
  /// `in_use() >= max_streams()`.
  BidiStreamBudgetLease TryAcquire();

 private:
  friend class BidiStreamBudgetLease;

  struct PrivateTag {
    explicit PrivateTag() = default;
  };

 public:
  BidiStreamBudget(PrivateTag, std::size_t max_streams);

 private:
  void ReleaseSlot() noexcept;

  std::size_t const max_streams_;
  std::atomic<std::size_t> in_use_{0};
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_BIDI_STREAM_BUDGET_H

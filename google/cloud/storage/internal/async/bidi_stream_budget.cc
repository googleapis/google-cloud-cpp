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

#include "google/cloud/storage/internal/async/bidi_stream_budget.h"
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

BidiStreamBudgetLease::BidiStreamBudgetLease(
    std::shared_ptr<BidiStreamBudget> budget)
    : budget_(std::move(budget)) {}

BidiStreamBudgetLease::~BidiStreamBudgetLease() { Release(); }

BidiStreamBudgetLease& BidiStreamBudgetLease::operator=(
    BidiStreamBudgetLease&& other) noexcept {
  BidiStreamBudgetLease tmp(std::move(other));
  budget_.swap(tmp.budget_);
  return *this;
}

void BidiStreamBudgetLease::Release() noexcept {
  std::shared_ptr<BidiStreamBudget> budget = std::exchange(budget_, nullptr);
  if (!budget) return;
  budget->ReleaseSlot();
}

std::shared_ptr<BidiStreamBudget> BidiStreamBudget::Create(
    std::size_t max_streams) {
  return std::make_shared<BidiStreamBudget>(PrivateTag{}, max_streams);
}

BidiStreamBudget::BidiStreamBudget(PrivateTag, std::size_t max_streams)
    : max_streams_(max_streams) {}

// `in_use_` is a pure counter that publishes no non-atomic state, so
// `memory_order_relaxed` suffices; the CAS loop enforces the secondary cap.
bool BidiStreamBudget::IsUnderPressure() const noexcept {
  return in_use_.load(std::memory_order_relaxed) >= max_streams_;
}

BidiStreamBudgetLease BidiStreamBudget::AcquirePrimary() {
  std::shared_ptr<BidiStreamBudget> self = shared_from_this();
  in_use_.fetch_add(1, std::memory_order_relaxed);
  return BidiStreamBudgetLease(std::move(self));
}

BidiStreamBudgetLease BidiStreamBudget::TryAcquire() {
  std::size_t current = in_use_.load(std::memory_order_relaxed);
  do {
    if (current >= max_streams_) return BidiStreamBudgetLease{};
  } while (!in_use_.compare_exchange_weak(current, current + 1,
                                          std::memory_order_relaxed));
  return BidiStreamBudgetLease(shared_from_this());
}

void BidiStreamBudget::ReleaseSlot() noexcept {
  in_use_.fetch_sub(1, std::memory_order_relaxed);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

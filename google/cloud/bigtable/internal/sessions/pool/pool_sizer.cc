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

#include "google/cloud/bigtable/internal/sessions/pool/pool_sizer.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <mutex>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

float SanitizeHeadroom(float headroom) {
  if (!std::isfinite(headroom) || headroom < 0.0F) return 0.0F;
  return headroom;
}

}  // namespace

std::size_t ComputeDesiredPoolCapacity(std::size_t in_use_count,
                                       std::size_t pending_count,
                                       std::size_t new_session_queue_length,
                                       double headroom_ratio,
                                       std::size_t min_sessions,
                                       std::size_t max_sessions) {
  std::size_t const effective_max = (std::max)(min_sessions, max_sessions);
  std::size_t const q_len =
      (new_session_queue_length == 0)
          ? static_cast<std::size_t>(PoolSizer::kDefaultNewSessionQueueLength)
          : new_session_queue_length;
  std::size_t const effective_pending =
      (pending_count == 0) ? 0 : (1 + (pending_count - 1) / q_len);
  if (in_use_count >= effective_max ||
      effective_pending >= effective_max - in_use_count) {
    return effective_max;
  }

  std::size_t const sessions_in_use = in_use_count + effective_pending;
  std::size_t const remaining = effective_max - sessions_in_use;
  double const clamped_headroom =
      (std::isfinite(headroom_ratio) && headroom_ratio > 0.0) ? headroom_ratio
                                                              : 0.0;
  double const raw_headroom =
      std::ceil(static_cast<double>(sessions_in_use) * clamped_headroom);
  // Guard before casting so large or infinite products cannot overflow size_t.
  if (raw_headroom >= static_cast<double>(remaining)) return effective_max;

  std::size_t idle_headroom = 1;
  if (raw_headroom > 1.0) {
    idle_headroom = static_cast<std::size_t>(raw_headroom);
  }
  std::size_t const raw_desired = (idle_headroom >= remaining)
                                      ? effective_max
                                      : (sessions_in_use + idle_headroom);
  return (std::max)(min_sessions, raw_desired);
}

PoolSizer::PoolSizer(int min_sessions, int max_sessions)
    : PoolSizer(min_sessions, max_sessions, kDefaultHeadroom,
                kDefaultNewSessionQueueLength) {}

PoolSizer::PoolSizer(int min_sessions, int max_sessions, float headroom,
                     int new_session_queue_length)
    : min_sessions_((std::max)(0, min_sessions)),
      max_sessions_((std::max)(min_sessions_, max_sessions)),
      headroom_(SanitizeHeadroom(headroom)),
      new_session_queue_length_((std::max)(1, new_session_queue_length)) {}

void PoolSizer::UpdateConfig(google::bigtable::v2::SessionClientConfiguration::
                                 SessionPoolConfiguration const& config) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (config.min_session_count() > 0) {
    min_sessions_ = static_cast<int>(config.min_session_count());
  }
  if (config.max_session_count() > 0) {
    max_sessions_ = static_cast<int>(config.max_session_count());
  }
  max_sessions_ = (std::max)(min_sessions_, max_sessions_);
  if (std::isfinite(config.headroom()) && config.headroom() > 0.0F) {
    headroom_ = config.headroom();
  }
  if (config.new_session_queue_length() > 0) {
    new_session_queue_length_ =
        static_cast<int>(config.new_session_queue_length());
  }
}

int PoolSizer::GetScaleDelta(int ready_count, int connecting_count,
                             int in_use_count, int pending_count) const {
  int min_sess = 0;
  int max_sess = 0;
  float headrm = 0.0F;
  int queue_len = kDefaultNewSessionQueueLength;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    min_sess = min_sessions_;
    max_sess = max_sessions_;
    headrm = headroom_;
    queue_len = new_session_queue_length_;
  }

  std::size_t const desired = ComputeDesiredPoolCapacity(
      static_cast<std::size_t>((std::max)(0, in_use_count)),
      static_cast<std::size_t>((std::max)(0, pending_count)),
      static_cast<std::size_t>(queue_len), static_cast<double>(headrm),
      static_cast<std::size_t>(min_sess), static_cast<std::size_t>(max_sess));
  auto const ready = static_cast<std::size_t>((std::max)(0, ready_count));
  auto const connecting =
      static_cast<std::size_t>((std::max)(0, connecting_count));
  if (ready >= desired || connecting >= desired - ready) return 0;
  return static_cast<int>(desired - ready - connecting);
}

int PoolSizer::min_sessions() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return min_sessions_;
}

int PoolSizer::max_sessions() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return max_sessions_;
}

float PoolSizer::headroom() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return headroom_;
}

int PoolSizer::new_session_queue_length() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return new_session_queue_length_;
}

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

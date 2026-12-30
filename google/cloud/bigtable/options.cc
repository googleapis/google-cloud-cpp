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

#include "google/cloud/bigtable/options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/options.h"
#include <chrono>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

std::chrono::system_clock::time_point ComputeDeadline(
    std::function<std::chrono::system_clock::time_point()> const& now_fn,
    std::chrono::milliseconds deadline) {
  auto constexpr kEpoch = std::chrono::system_clock::time_point{};
  if (deadline <= std::chrono::milliseconds::zero()) return kEpoch;

  auto constexpr kMaxTimePoint = std::chrono::system_clock::time_point::max();
  auto constexpr kMaxFromEpoch =
      std::chrono::duration_cast<std::chrono::milliseconds>(kMaxTimePoint -
                                                            kEpoch);
  std::chrono::system_clock::time_point now = now_fn();
  // Advance pre-epoch `now` in bounded epoch-sized steps (at most two) so
  // `kMaxTimePoint - now` and `now + deadline` never overflow signed
  // arithmetic.
  while (now < kEpoch && deadline > kMaxFromEpoch) {
    now += kMaxFromEpoch;
    deadline -= kMaxFromEpoch;
  }
  if (now < kEpoch) {
    std::chrono::system_clock::time_point const result = now + deadline;
    return result < kEpoch ? kEpoch : result;
  }
  auto const max_deadline =
      std::chrono::duration_cast<std::chrono::milliseconds>(kMaxTimePoint -
                                                            now);
  if (deadline > max_deadline) return kMaxTimePoint;
  return now + deadline;
}

}  // namespace

Options MergeOptions(Options preferred, Options alternatives) {
  return MergeOptions(std::move(preferred), std::move(alternatives),
                      [] { return std::chrono::system_clock::now(); });
}

Options MergeOptions(
    Options preferred, Options alternatives,
    std::function<std::chrono::system_clock::time_point()> now_fn) {
  auto merged_options =
      internal::MergeOptions(std::move(preferred), std::move(alternatives));

  if (merged_options.has<bigtable::DeadlineOption>()) {
    auto deadline = merged_options.get<bigtable::DeadlineOption>();
    auto existing_fn =
        internal::ExtractOption<internal::GrpcSetupOption>(merged_options);
    if (existing_fn.has_value()) {
      auto apply_deadline = [existing_fn = *std::move(existing_fn),
                             now_fn = std::move(now_fn),
                             deadline](grpc::ClientContext& context) {
        existing_fn(context);
        context.set_deadline(ComputeDeadline(now_fn, deadline));
      };
      merged_options.set<internal::GrpcSetupOption>(apply_deadline);
    } else {
      auto apply_deadline = [now_fn = std::move(now_fn),
                             deadline](grpc::ClientContext& context) {
        context.set_deadline(ComputeDeadline(now_fn, deadline));
      };
      merged_options.set<internal::GrpcSetupOption>(apply_deadline);
    }
  }
  return merged_options;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

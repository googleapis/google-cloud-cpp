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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPTIONS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPTIONS_H

#include "google/cloud/storage/async/options.h"
#include "google/cloud/options.h"
#include "google/cloud/version.h"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Configuration for a single read range to be pre-warmed.
struct ReadRangeConfig {
  std::int64_t offset;
  std::int64_t length;
};

/// Internal option to pass the list of ranges to pre-warm from `AsyncClient` to
/// `Connection`.
struct ReadRangesOption {
  using Type = std::vector<ReadRangeConfig>;
  static char const* name() {
    return "google::cloud::storage::ReadRangesOption";
  }
};

/// Internal option to override the pacing buffer limit (in bytes) for
/// pre-warmed ranges. Primarily used in unit tests to test pacing limits
/// without generating large payloads.
struct PreWarmBufferLimitOption {
  using Type = std::size_t;
  static char const* name() {
    return "google::cloud::storage::PreWarmBufferLimitOption";
  }
};

/// Identifies which public `AsyncClient` rewrite entry point initiated a
/// `RewriteObject` call.
enum class RewriteClientMethod {
  kStartRewrite,
  kResumeRewrite,
};

/// Internal option passing the `AsyncClient` entry point for `RewriteObject`
/// (`StartRewrite` vs `ResumeRewrite`) to `AsyncConnection` decorators.
struct RewriteClientMethodOption {
  using Type = RewriteClientMethod;
  static char const* name() {
    return "google::cloud::storage::RewriteClientMethodOption";
  }
};

inline constexpr std::size_t kDefaultMaxStreamsPerDescriptor = 4;
inline constexpr std::size_t kDefaultBidiStreamBudget = 64;
inline constexpr std::chrono::milliseconds kDefaultIdleSecondaryStreamTimeout{
    15000};
inline constexpr std::size_t kDefaultMultiStreamScaleOutRangeThreshold = 4;
inline constexpr std::int64_t kDefaultMultiStreamScaleOutBytesThreshold =
    16 * 1024 * 1024L;

/// Internal option setting the client-side active-range heuristic per stream
/// above which a stream is treated as saturated for multi-stream scale-out
/// (default: 4). This is a client tuning threshold, not a service-enforced
/// limit.
struct MultiStreamScaleOutRangeThresholdOption {
  using Type = std::size_t;
};

/// Internal option setting the unread-byte backlog threshold per stream that
/// triggers bounded multi-stream scale-out (default 16 MiB).
struct MultiStreamScaleOutBytesThresholdOption {
  using Type = std::int64_t;
};

inline std::size_t EffectiveMaxStreamsPerDescriptor(Options const& options) {
  if (!options.get<storage::EnableMultiStreamOptimizationOption>()) {
    return 1;
  }
  if (!options.has<storage_experimental::MaxStreamsPerDescriptorOption>()) {
    return kDefaultMaxStreamsPerDescriptor;
  }
  return (std::max)(std::size_t{1},
                    options.get<
                        storage_experimental::MaxStreamsPerDescriptorOption>());
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPTIONS_H

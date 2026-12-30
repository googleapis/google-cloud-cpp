// Copyright 2024 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_ASYNC_OPTIONS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_ASYNC_OPTIONS_H

#include "google/cloud/internal/attributes.h"
#include "google/cloud/version.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * If enabled, the client computes (if necessary) and validates the CRC32C
 * checksum of an object during uploads and downloads.
 *
 * The option has no effect if the service does not return a CRC32C hash.
 *
 * @deprecated Use `UploadChecksumValidationOption` and
 * `DownloadChecksumValidationOption` instead.
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED(
    "Use UploadChecksumValidationOption and DownloadChecksumValidationOption "
    "instead") EnableCrc32cValidationOption {
  using Type = bool;
};

/**
 * If this option is present, the client does not compute the MD5 hash of an
 * object during uploads or downloads.
 *
 * Using a known value of the CRC32C checksum can reduce the computation
 * overhead of an object upload or download. It also provides better end to end
 * integrity when the object data is obtained from a source that provides such
 * checksums. Note that this option has no effect if the service does not return
 * or compute a CRC32C checksum.
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED("Use PrecomputedChecksumsOption instead")
    UseCrc32cValueOption {
  using Type = std::uint32_t;
};

/**
 * If enabled, the client computes (if necessary) and validates the MD5 hash
 * of an object during uploads and downloads.
 *
 * The option has no effect for partial downloads or any other circumstance
 * where the service does not return a MD5 hash.
 *
 * @deprecated Use `UploadChecksumValidationOption` and
 * `DownloadChecksumValidationOption` instead.
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED(
    "Use UploadChecksumValidationOption and DownloadChecksumValidationOption "
    "instead") EnableMD5ValidationOption {
  using Type = bool;
};

/**
 * If this option is present, the client does not compute the MD5 hash of an
 * object during uploads or downloads.
 *
 * Using a known value of the MD5 hash can reduce the computation overhead of
 * an object upload or download. It also provides better end to end integrity
 * when the object data is obtained from a source that provides such checksums.
 * Note that this option has no effect if the service does not return or compute
 * a MD5 hash.
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED("Use PrecomputedChecksumsOption instead")
    UseMD5ValueOption {
  using Type = std::string;
};

/**
 * Sets an upper bound (in bytes) on the per-stream unread-byte backlog
 * threshold used by `ObjectDescriptor` to trigger multi-stream scale-out.
 *
 * When set to a positive value smaller than the default 16 MiB unread-byte
 * threshold, a stream is treated as saturated once its remaining unread bytes
 * reach this value. The default (128 MiB) is above the 16 MiB internal
 * threshold, so this option has no effect unless lowered. It does not truncate
 * or split `ObjectDescriptor::Read()` requests.
 *
 * @par Example
 * @code
 * auto client = gcs::AsyncClient(gcs::MakeAsyncConnection(
 *   Options{}.set<MaximumRangeSizeOption>(8L * 1024 * 1024)));
 * @endcode
 */
struct MaximumRangeSizeOption {
  using Type = std::int64_t;
};

/**
 * If enabled, the client uses multiple streams for downloading
 * objects, which can improve performance for large objects.
 *
 * The option has no effect if the service does not support multi-stream
 * uploads or downloads.
 */
struct EnableMultiStreamOptimizationOption {
  using Type = bool;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage

namespace storage_experimental {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Maximum number of concurrent bidirectional read streams opened for a single
 * `storage::ObjectDescriptor` (default: 4).
 *
 * Values smaller than 1 are clamped to 1. Setting this option to 1 (or setting
 * `storage::EnableMultiStreamOptimizationOption` to `false`) disables
 * multi-stream scale-out.
 */
struct MaxStreamsPerDescriptorOption {
  using Type = std::size_t;
};

/**
 * Limit on concurrent bidirectional read streams used when deciding whether to
 * open new secondary streams across all `storage::ObjectDescriptor` instances
 * opened on one `AsyncConnection` (default: 64).
 *
 * Must be set when constructing `AsyncClient` or `MakeAsyncConnection()`;
 * passing this option to `AsyncClient::Open()` has no effect.
 *
 * Primary streams always open and count toward the in-use total, even when
 * active descriptors exceed this value. New secondary streams open only while
 * total active streams are below this limit.
 *
 * Setting this option to `0` rejects all secondary streams (it does not
 * disable the limit). To request an effectively unlimited budget, pass
 * `std::numeric_limits<std::size_t>::max()`.
 */
struct BidiStreamBudgetOption {
  using Type = std::size_t;
};

/**
 * Idle duration after which an unused secondary bidirectional read stream on
 * a `storage::ObjectDescriptor` is closed (default: 15,000 ms).
 *
 * Setting this option to zero or a negative duration disables timeout-based
 * pruning while retaining budget-pressure pruning.
 */
struct IdleSecondaryStreamTimeoutOption {
  using Type = std::chrono::milliseconds;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_experimental
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_ASYNC_OPTIONS_H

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
 * Use this option to limit the size of `ObjectDescriptor::Read()` requests.
 *
 * @par Example
 * @code
 * auto client = gcs::AsyncClient(gcs::MakeAsyncConnection(
 *   Options{}.set<MaximumRangeSizeOption>(128L * 1024 * 1024)));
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
 * Maximum number of concurrent bidirectional read streams targeted across all
 * `storage::ObjectDescriptor` instances owned by one `AsyncConnection`
 * (default: 64).
 *
 * Primary streams always open even if active descriptors exceed this value.
 * Secondary streams open only while active streams remain below this budget.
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

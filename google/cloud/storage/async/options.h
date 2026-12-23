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
 * Configure adaptive active-only mid-stream stall recovery for async BiDi read
 * streams (`AsyncClient::Open()` / `ObjectDescriptor`).
 *
 * When set to a duration `> 0ms` on `AsyncClient`, this option drives the
 * active-only read stall timer dynamically while at least one
 * `ObjectDescriptor::Read()` range is waiting for bytes from GCS. If no
 * message arrives within the effective timeout while ranges are active, the
 * stalled BiDi stream is cancelled and re-opened cleanly, requesting only the
 * remaining unread suffix of each in-flight range.
 *
 * Defaults to `0ms` (disabled). Note that the timer bounds each active gRPC
 * `Read()` message (up to `MAX_READ_CHUNK_BYTES`, 2 MiB), not only initial
 * time-to-first-byte; callers opting in should choose a floor above
 * `2 MiB / expected_per_stream_bandwidth` (e.g. `250ms` for DirectPath streams
 * sustaining >= 8 MiB/s).
 *
 * Internally, the SDK maintains a per-bucket MIMD adaptive delay targeting
 * `ActiveReadStallTargetPercentileOption` (inspired by `google-cloud-go`'s
 * `dynamicDelay`), driven by first-byte latency samples, slow-chunk
 * near-misses, and burst-coalesced stall timeouts. The effective floor is
 * capped at the scaled `DownloadStallTimeoutOption` (when `> 0`) and at a hard
 * upper bound of 1 hour; the adaptive delay never drops below this effective
 * floor. Each stream applies bounded geometric backoff (`1x`, `2x`, `4x` of
 * the bucket delay) before falling back to the scaled
 * `DownloadStallTimeoutOption` (when `> 0`; if `DownloadStallTimeoutOption` is
 * `0`, level 3 disarms with no fallback stall timer other than the RPC
 * deadline). Active stall re-opens are bounded by this 3-level ladder per
 * recovery window and do not consume `ResumePolicy` error budget.
 *
 * Scope:
 * - Client-level: must be `> 0ms` when constructing `AsyncClient` to
 *   initialize the connection-wide per-bucket delay manager. Per-call opt-in
 *   when disabled on the client is a no-op.
 * - Per-call (`AsyncClient::Open()`): setting `<= 0ms` opts out for that
 *   descriptor; setting a duration higher than the client's floor raises the
 *   minimum floor for that descriptor without affecting other descriptors on
 *   the bucket. Positive values below the client's floor do not lower the
 *   shared bucket floor.
 *
 * @par Example
 * @code
 * namespace gcs = ::google::cloud::storage;
 * namespace gcs_ex = ::google::cloud::storage_experimental;
 * auto client = gcs::AsyncClient(
 *     google::cloud::Options{}
 *         .set<gcs_ex::ActiveReadStallTimeoutOption>(
 *             std::chrono::milliseconds(250))
 *         .set<gcs_ex::ActiveReadStallTargetPercentileOption>(0.99));
 * @endcode
 *
 * @ingroup storage-options
 */
struct ActiveReadStallTimeoutOption {
  using Type = std::chrono::milliseconds;
};

/**
 * Target latency percentile in `(0.0, 1.0)` tracked by the per-bucket adaptive
 * delay when `ActiveReadStallTimeoutOption` is enabled on `AsyncClient`.
 *
 * Defaults to `0.99` (P99). Values outside `(0.0, 1.0)` or non-finite values
 * fall back to `0.99`. Strictly client-scoped: applied at `AsyncClient`
 * creation time; per-call overrides are ignored.
 *
 * @ingroup storage-options
 */
struct ActiveReadStallTargetPercentileOption {
  using Type = double;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_experimental
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_ASYNC_OPTIONS_H

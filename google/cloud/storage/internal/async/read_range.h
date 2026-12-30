// Copyright 2024 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_READ_RANGE_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_READ_RANGE_H

#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/internal/async/mutex.h"
#include "google/cloud/storage/internal/async/options.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/hash_validator.h"
#include "google/cloud/future.h"
#include "google/cloud/status.h"
#include "google/cloud/version.h"
#include "absl/base/thread_annotations.h"
#include "google/storage/v2/storage.pb.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

struct DedupedReadRange {
  ReadRangeConfig config;
  std::int64_t read_id;
};

/**
 * Deduplicates a list of ReadRangeConfigs and assigns a sequential
 * read_id to each unique range, starting with initial_id + 1.
 * Returns a vector mapping each assigned read_id to its corresponding range.
 */
std::vector<DedupedReadRange> DeduplicateRanges(
    std::vector<ReadRangeConfig> const& ranges, std::int64_t initial_id = 0);

/**
 * A read range represents a partially completed range download via a
 * `ObjectDescriptor`.
 *
 * An `ObjectDescriptor` may have many active ranges at a time. The data for
 * them may be interleaved, that is, data for ranges requested first may arrive
 * second. The object descriptor implementation will demux these messages to an
 * instance of this class.
 */
class ReadRange {
 public:
  using ReadResponse = storage::AsyncReaderConnection::ReadResponse;

  ReadRange(std::int64_t offset, std::optional<std::int64_t> requested_length,
            std::shared_ptr<storage::internal::HashFunction> hash_function,
            std::unique_ptr<storage::internal::HashValidator> hash_validator,
            std::string bucket_name, std::string object_name)
      : offset_(offset),
        requested_length_(requested_length),
        length_(requested_length.value_or(0)),
        bucket_name_(std::move(bucket_name)),
        object_name_(std::move(object_name)),
        hash_function_(std::move(hash_function)),
        hash_validator_(std::move(hash_validator)) {}

  ReadRange(std::int64_t offset, std::optional<std::int64_t> requested_length,
            std::shared_ptr<storage::internal::HashFunction> hash_function =
                storage::internal::CreateNullHashFunction(),
            std::unique_ptr<storage::internal::HashValidator> hash_validator =
                storage::internal::CreateNullHashValidator())
      : ReadRange(offset, requested_length, std::move(hash_function),
                  std::move(hash_validator), {}, {}) {}

  bool IsDone() const;
  bool IsCancelled() const;
  bool HasError() const;

  std::optional<google::storage::v2::ReadRange> RangeForResume(
      std::int64_t read_id) const;

  future<ReadResponse> Read();
  void OnFinish(Status status);
  // As above, invoking @p before_notify after recording @p status (with `mu_`
  // released) and before fulfilling any pending `Read()`. Not invoked if the
  // range had already finished.
  void OnFinish(Status status, std::function<void()> const& before_notify);

  struct ReadChunkResult {
    struct Overrun {
      std::int64_t bytes = 0;
      std::string bucket_name;
      std::string object_name;
    };
    bool buffered = false;
    bool checksum_error = false;
    std::optional<promise<ReadResponse>> wait;
    std::optional<ReadResponse> response;
    std::optional<Overrun> overrun;
    // Logs any deferred overrun warning and completes the waiting `Read()`
    // without holding any locks.
    void Notify();
  };

  // Applies @p data under `ReadRange::mu_` without logging overrun warnings or
  // notifying any pending `Read()` continuation, so callers holding another
  // lock can update range state before releasing it and calling
  // `ReadChunkResult::Notify()`.
  ReadChunkResult ApplyReadChunk(google::storage::v2::ObjectRangeData data,
                                 bool is_transcoded,
                                 std::optional<std::int64_t> object_size);

  // Returns `true` if @p data was delivered or buffered, or `false` if it was
  // discarded because the range had already finished or failed chunk checksum
  // validation. On a checksum failure a pending `Read()` completes with the
  // error.
  bool OnRead(google::storage::v2::ObjectRangeData data,
              bool is_transcoded = false,
              std::optional<std::int64_t> object_size = std::nullopt);

  // Upgrades a range to perform full-object checksum validation once object
  // metadata is available. No-op if data has already been received or the
  // range has already finished.
  void EnableFullObjectValidation(
      std::shared_ptr<storage::internal::HashFunction> hash_function,
      std::unique_ptr<storage::internal::HashValidator> hash_validator,
      bool is_transcoded, std::optional<std::int64_t> object_size);

 private:
  std::optional<ReadChunkResult::Overrun> ClaimOverrunLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  mutable Mutex mu_;
  std::int64_t offset_ ABSL_GUARDED_BY(mu_);
  std::optional<std::int64_t> const requested_length_;
  std::int64_t length_ ABSL_GUARDED_BY(mu_);
  std::string const bucket_name_;
  std::string const object_name_;
  std::int64_t received_bytes_ ABSL_GUARDED_BY(mu_) = 0;
  bool is_transcoded_ ABSL_GUARDED_BY(mu_) = false;
  bool logged_warning_ ABSL_GUARDED_BY(mu_) = false;
  std::optional<std::int64_t> object_size_ ABSL_GUARDED_BY(mu_);
  std::optional<storage::ReadPayload> payload_ ABSL_GUARDED_BY(mu_);
  std::optional<Status> status_ ABSL_GUARDED_BY(mu_);
  std::optional<promise<ReadResponse>> wait_ ABSL_GUARDED_BY(mu_);
  std::shared_ptr<storage::internal::HashFunction> hash_function_
      ABSL_GUARDED_BY(mu_);
  std::unique_ptr<storage::internal::HashValidator> hash_validator_
      ABSL_GUARDED_BY(mu_);
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_READ_RANGE_H

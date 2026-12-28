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

#include "google/cloud/storage/internal/async/read_range.h"
#include "google/cloud/storage/internal/async/read_payload_impl.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/log.h"
#include "absl/strings/str_cat.h"
#include <iostream>
#include <set>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

std::vector<DedupedReadRange> DeduplicateRanges(
    std::vector<ReadRangeConfig> const& ranges, std::int64_t initial_id) {
  std::vector<DedupedReadRange> deduped;
  deduped.reserve(ranges.size());
  std::int64_t id = initial_id;
  std::set<std::pair<std::int64_t, std::int64_t>> seen_ranges;
  for (auto const& r : ranges) {
    auto range_key = std::make_pair(r.offset, r.length);
    if (!seen_ranges.insert(range_key).second) {
      continue;
    }
    ++id;
    deduped.push_back({r, id});
  }
  return deduped;
}

bool ReadRange::IsDone() const {
  MutexLock lk(mu_);
  return status_.has_value();
}

bool ReadRange::IsCancelled() const {
  MutexLock lk(mu_);
  return status_.has_value() && status_->code() == StatusCode::kCancelled;
}

bool ReadRange::HasError() const {
  MutexLock lk(mu_);
  return status_.has_value() && !status_->ok();
}

std::optional<google::storage::v2::ReadRange> ReadRange::RangeForResume(
    std::int64_t read_id) const {
  auto range = google::storage::v2::ReadRange{};
  range.set_read_id(read_id);
  MutexLock lk(mu_);
  if (status_.has_value()) return std::nullopt;
  if (requested_length_.has_value() && *requested_length_ >= 0 &&
      received_bytes_ >= *requested_length_) {
    return std::nullopt;
  }
  range.set_read_offset(offset_);
  range.set_read_length(length_);
  return range;
}

future<ReadRange::ReadResponse> ReadRange::Read() {
  MutexLock lk(mu_);
  if (!payload_ && !status_) {
    auto p = promise<ReadResponse>{};
    auto f = p.get_future();
    wait_.emplace(std::move(p));
    return f;
  }
  if (payload_) {
    auto p = std::move(*payload_);
    payload_.reset();
    return make_ready_future(ReadResponse(std::move(p)));
  }
  return make_ready_future(ReadResponse(*status_));
}

void ReadRange::OnFinish(Status status) { OnFinish(std::move(status), {}); }

void ReadRange::OnFinish(Status status,
                         std::function<void()> const& before_notify) {
  UniqueLock lk(mu_);
  if (status_) return;
  status_ = std::move(status);
  std::optional<std::int64_t> const overrun = ClaimOverrunLocked();
  Status const final_status = *status_;
  std::optional<promise<ReadResponse>> p;
  if (wait_) {
    p.emplace(std::move(*wait_));
    wait_.reset();
  }
  lk.unlock();
  LogOverrun(overrun);
  if (before_notify) before_notify();
  if (p) p->set_value(final_status);
}

bool ReadRange::OnRead(google::storage::v2::ObjectRangeData data,
                       bool is_transcoded,
                       std::optional<std::int64_t> object_size) {
  return OnRead(std::move(data), is_transcoded, object_size, {});
}

bool ReadRange::OnRead(google::storage::v2::ObjectRangeData data,
                       bool is_transcoded,
                       std::optional<std::int64_t> object_size,
                       std::function<void()> const& before_error_notify) {
  UniqueLock lk(mu_);
  is_transcoded_ = is_transcoded_ || is_transcoded;
  if (object_size.has_value()) object_size_ = object_size;
  if (status_) return false;
  auto* check_summed_data = data.mutable_checksummed_data();
  auto content = StealMutableContent(*data.mutable_checksummed_data());
  auto status =
      hash_function_->Update(offset_, content, check_summed_data->crc32c());
  if (!status.ok()) {
    // Drop the chunk that failed validation. A pending `Read()` completes with
    // the error. Otherwise, pre-warmed ranges can receive chunks before
    // `Read()` is called, and `Read()` drains any previously buffered valid
    // payload and then returns `*status_`.
    status_ = std::move(status);
    std::optional<promise<ReadResponse>> p;
    if (wait_) {
      p.emplace(std::move(*wait_));
      wait_.reset();
    }
    Status error = *status_;
    lk.unlock();
    if (before_error_notify) before_error_notify();
    if (p) p->set_value(std::move(error));
    return false;
  }

  offset_ += content.size();
  received_bytes_ += content.size();
  if (length_ != 0) length_ -= std::min<std::int64_t>(content.size(), length_);
  auto p = ReadPayloadImpl::Make(std::move(content));

  bool satisfied = requested_length_.has_value() && *requested_length_ >= 0 &&
                   received_bytes_ >= *requested_length_;

  std::optional<std::int64_t> overrun;
  if (data.range_end() || satisfied) {
    status_ = Status{};
    overrun = ClaimOverrunLocked();
    auto result = std::move(*hash_validator_).Finish(hash_function_->Finish());
    // GCS decompresses gzipped files on-the-fly (server-side transcoding)
    // if decompression is not explicitly disabled by the user. In this case,
    // the received bytes do not match the server-provided checksums (which
    // are for the compressed object). We only bypass checksum validation if
    // transcoding actually occurred (i.e. the received bytes do not match the
    // compressed object size, or if the size is unknown). If they match, the
    // file was downloaded as compressed, and we must validate the checksums
    // to detect transit corruption.
    bool transcoded_download =
        is_transcoded_ &&
        (!object_size_.has_value() || (received_bytes_ != *object_size_));
    if (result.is_mismatch && !transcoded_download) {
      status_ = google::cloud::internal::DataLossError(
          absl::StrCat("mismatched checksums detected at the end of the "
                       "download, received={",
                       FormatReceivedHashes(result), "}, computed={",
                       FormatComputedHashes(result), "}"),
          GCP_ERROR_INFO());
    }
  }
  if (wait_) {
    if (!payload_) {
      promise<ReadResponse> wait = std::move(*wait_);
      wait_.reset();
      lk.unlock();
      LogOverrun(overrun);
      wait.set_value(std::move(p));
      return true;
    }
    GCP_LOG(FATAL) << "broken class invariant, `payload_` set when there is an"
                   << " active `wait_`.";
  }
  if (payload_) {
    ReadPayloadImpl::Append(*payload_, std::move(p));
  } else {
    payload_ = std::move(p);
  }
  lk.unlock();
  LogOverrun(overrun);
  return true;
}

void ReadRange::EnableFullObjectValidation(
    std::shared_ptr<storage::internal::HashFunction> hash_function,
    std::unique_ptr<storage::internal::HashValidator> hash_validator,
    bool is_transcoded, std::optional<std::int64_t> object_size) {
  MutexLock lk(mu_);
  // Do not replace checksum state once data has arrived or the range has
  // already finished: a fresh hash function would be missing earlier bytes.
  if (received_bytes_ != 0 || status_.has_value()) return;
  is_transcoded_ = is_transcoded_ || is_transcoded;
  if (object_size.has_value()) object_size_ = object_size;
  hash_function_ = std::move(hash_function);
  hash_validator_ = std::move(hash_validator);
}

std::optional<std::int64_t> ReadRange::ClaimOverrunLocked() {
  if (requested_length_.has_value() && *requested_length_ >= 0 &&
      received_bytes_ > *requested_length_ && !is_transcoded_ &&
      !logged_warning_) {
    logged_warning_ = true;
    return received_bytes_ - *requested_length_;
  }
  return std::nullopt;
}

void ReadRange::LogOverrun(std::optional<std::int64_t> overrun) const {
  if (!overrun.has_value()) return;
  GCP_LOG(WARNING) << "storage: received " << *overrun
                   << " more bytes than requested from GCS for bucket \""
                   << bucket_name_ << "\", object \"" << object_name_ << "\"";
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

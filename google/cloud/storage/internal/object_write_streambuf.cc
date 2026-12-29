// Copyright 2021 Google LLC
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

#include "google/cloud/storage/internal/object_write_streambuf.h"
#include "google/cloud/storage/internal/metrics_error_type.h"
#include "google/cloud/storage/internal/object_requests.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/status.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

using ::google::cloud::internal::CurrentOptions;
using ::google::cloud::internal::OptionsSpan;

struct ObjectWriteStreambuf::MetricsState {
  UploadMetricsConfig config;
  std::chrono::steady_clock::time_point start_time;
  opentelemetry::context::Context ctx;
  std::uint64_t bytes_uploaded = 0;
  bool recorded = false;
};

ObjectWriteStreambuf::ObjectWriteStreambuf() = default;

ObjectWriteStreambuf::ObjectWriteStreambuf(Status status)
    : last_status_(std::move(status)),
      max_buffer_size_(UploadChunkRequest::kChunkSizeQuantum),
      span_options_(CurrentOptions()) {
  current_ios_buffer_.reserve(UploadChunkRequest::kChunkSizeQuantum);
  UpdatePutArea();
}

ObjectWriteStreambuf::ObjectWriteStreambuf(
    std::shared_ptr<StorageConnection> connection,
    ResumableUploadRequest request, std::string upload_id,
    std::uint64_t committed_size, std::optional<ObjectMetadata> metadata,
    std::size_t max_buffer_size, std::unique_ptr<HashFunction> hash_function,
    HashValues known_hashes, std::unique_ptr<HashValidator> hash_validator,
    AutoFinalizeConfig auto_finalize)
    : ObjectWriteStreambuf(
          std::move(connection), std::move(request), std::move(upload_id),
          committed_size, std::move(metadata), max_buffer_size,
          std::move(hash_function), std::move(known_hashes),
          std::move(hash_validator), auto_finalize, UploadMetricsConfig{}) {}

ObjectWriteStreambuf::ObjectWriteStreambuf(
    std::shared_ptr<StorageConnection> connection,
    ResumableUploadRequest request, std::string upload_id,
    std::uint64_t committed_size, std::optional<ObjectMetadata> metadata,
    std::size_t max_buffer_size, std::unique_ptr<HashFunction> hash_function,
    HashValues known_hashes, std::unique_ptr<HashValidator> hash_validator,
    AutoFinalizeConfig auto_finalize, UploadMetricsConfig metrics)
    : connection_(std::move(connection)),
      request_(std::move(request)),
      upload_id_(std::move(upload_id)),
      committed_size_(committed_size),
      metadata_(std::move(metadata)),
      max_buffer_size_(UploadChunkRequest::RoundUpToQuantum(max_buffer_size)),
      hash_function_(std::move(hash_function)),
      known_hashes_(std::move(known_hashes)),
      hash_validator_(std::move(hash_validator)),
      auto_finalize_(auto_finalize),
      span_options_(CurrentOptions()) {
  if (metrics.operation_metrics || metrics.payload_metrics) {
    auto const start_time =
        metrics.start_time.value_or(std::chrono::steady_clock::now());
    metrics_state_ = std::make_unique<MetricsState>(MetricsState{
        std::move(metrics),
        start_time,
        opentelemetry::context::RuntimeContext::GetCurrent(),
        /*bytes_uploaded=*/0,
        /*recorded=*/false,
    });
  }
  current_ios_buffer_.reserve(UploadChunkRequest::kChunkSizeQuantum);
  UpdatePutArea();
}

ObjectWriteStreambuf::~ObjectWriteStreambuf() {
  if (metrics_state_ && !metrics_state_->recorded) {
    RecordMetricsOnce(ObjectWriteStreambuf::IsOpen()
                          ? Status(StatusCode::kCancelled, "upload abandoned")
                          : last_status_);
  }
}

void ObjectWriteStreambuf::AutoFlushFinal() {
  if (auto_finalize_ != AutoFinalizeConfig::kEnabled) return;
  Close();
}

StatusOr<QueryResumableUploadResponse> ObjectWriteStreambuf::Close() {
  FlushFinal();
  RecordMetricsOnce(last_status_);
  if (!last_status_.ok()) return last_status_;
  return QueryResumableUploadResponse{committed_size_, metadata_, headers_};
}

bool ObjectWriteStreambuf::IsOpen() const {
  return last_status_.ok() && !metadata_.has_value();
}

bool ObjectWriteStreambuf::ValidateHash(ObjectMetadata const& meta) {
  // This function is called once the stream is "closed", via an explicit
  // `Close()` call, or a permanent error, or (more rarely) implicitly because
  // the application is using the X-Upload-Content-Length header. In any case,
  // once closed the stream will never use `hash_validator_` or `hash_function_`
  // again, as the pre-conditions for `Flush*()` prevent this.
  //
  // If the application has set X-Upload-Content-Length then the stream may be
  // implicitly closed. In that case we need to compute the hashes.
  if (hash_function_) {
    auto function = std::move(hash_function_);
    hash_values_ = std::move(*function).Finish();
  }
  if (!hash_validator_) return !hash_validator_result_.is_mismatch;
  auto validator = std::move(hash_validator_);
  validator->ProcessMetadata(meta);
  hash_validator_result_ = std::move(*validator).Finish(hash_values_);
  computed_hash_ = FormatComputedHashes(hash_validator_result_);
  received_hash_ = FormatReceivedHashes(hash_validator_result_);
  return !hash_validator_result_.is_mismatch;
}

int ObjectWriteStreambuf::sync() {
  Flush();
  return !last_status_.ok() ? traits_type::eof() : 0;
}

std::streamsize ObjectWriteStreambuf::xsputn(char const* s,
                                             std::streamsize count) {
  if (!IsOpen()) return traits_type::eof();

  auto const actual_size = put_area_size();
  // One of the invariants in this class is that actual_size is always less than
  // max_buffer_size_. Using max_buffer_size_ - actual size avoids overflow.
  if (static_cast<std::size_t>(count) < max_buffer_size_ - actual_size) {
    current_ios_buffer_.insert(current_ios_buffer_.end(), s, s + count);
    UpdatePutArea();
    return count;
  }
  if (actual_size == 0) {
    FlushRoundChunk({ConstBuffer(s, static_cast<std::size_t>(count))});
  } else {
    FlushRoundChunk({
        ConstBuffer(pbase(), actual_size),
        ConstBuffer(s, static_cast<std::size_t>(count)),
    });
  }
  if (!last_status_.ok()) return traits_type::eof();
  return count;
}

ObjectWriteStreambuf::int_type ObjectWriteStreambuf::overflow(int_type ch) {
  // For ch == EOF this function must do nothing and return any value != EOF.
  if (traits_type::eq_int_type(ch, traits_type::eof())) return 0;
  if (!IsOpen()) return traits_type::eof();

  auto actual_size = put_area_size();
  if (actual_size >= max_buffer_size_) Flush();
  current_ios_buffer_.push_back(traits_type::to_char_type(ch));
  UpdatePutArea();
  return last_status_.ok() ? ch : traits_type::eof();
}

void ObjectWriteStreambuf::FlushFinal() {
  if (!IsOpen()) return;

  // Calculate the portion of the buffer that needs to be uploaded, if any.
  auto const actual_size = put_area_size();
  HashValues final_hashes = known_hashes_;
  if (hash_function_) {
    hash_function_->Update(committed_size_, {pbase(), actual_size});
    final_hashes = hash_function_->Finish();
    hash_function_.reset();
  }

  // After this point the session will be closed, and no more calls to the hash
  // function are possible.
  auto upload_request = UploadChunkRequest(upload_id_, committed_size_,
                                           {ConstBuffer(pbase(), actual_size)},
                                           hash_function_, final_hashes);
  request_.ForEachOption(internal::CopyCommonOptions(upload_request));
  OptionsSpan const span(span_options_);
  auto response = connection_->UploadChunk(upload_request);
  if (!response) {
    last_status_ = std::move(response).status();
    return;
  }
  hash_values_ = final_hashes;

  if (metrics_state_) metrics_state_->bytes_uploaded += actual_size;
  committed_size_ = response->committed_size.value_or(0);
  metadata_ = std::move(response->payload);
  headers_ = std::move(response->request_metadata);

  // Reset the iostream put area with valid pointers, but empty.
  current_ios_buffer_.clear();
  auto* pbeg = current_ios_buffer_.data();
  setp(pbeg, pbeg);
}

void ObjectWriteStreambuf::Flush() {
  if (!IsOpen()) return;

  auto actual_size = put_area_size();
  if (actual_size < UploadChunkRequest::kChunkSizeQuantum) return;

  ConstBufferSequence payload{ConstBuffer(pbase(), actual_size)};
  FlushRoundChunk(payload);
}

void ObjectWriteStreambuf::FlushRoundChunk(ConstBufferSequence buffers) {
  auto actual_size = TotalBytes(buffers);
  auto chunk_count = actual_size / UploadChunkRequest::kChunkSizeQuantum;
  auto rounded_size = chunk_count * UploadChunkRequest::kChunkSizeQuantum;

  // Trim the buffers to the rounded chunk we will actually upload.
  auto payload = buffers;
  while (actual_size > rounded_size && !payload.empty()) {
    auto const n =
        (std::min)(actual_size - rounded_size, payload.back().size());
    payload.back().remove_suffix(n);
    actual_size -= n;
    if (payload.back().empty()) payload.pop_back();
  }

  // GCS upload returns an updated range header that sets the next expected
  // byte. Check to make sure it remains consistent with the bytes stored in the
  // buffer.
  std::uint64_t const prev_committed_size = committed_size_;
  auto const expected_committed_size = committed_size_ + actual_size;
  auto upload_request =
      UploadChunkRequest(upload_id_, committed_size_, payload, hash_function_);
  request_.ForEachOption(internal::CopyCommonOptions(upload_request));
  OptionsSpan const span(span_options_);
  auto response = connection_->UploadChunk(upload_request);
  if (!response) {
    // Upload failures are irrecoverable because the internal buffer is opaque
    // to the caller, so there is no way to know what byte range to specify
    // next.  Replace it with a SessionError so next_expected_byte and
    // resumable_session_id can still be retrieved.
    last_status_ = std::move(response).status();
    RecordMetricsOnce(last_status_);
    return;
  }

  // Reset the internal buffer and copy any trailing bytes from `buffers` to
  // it.
  current_ios_buffer_.clear();
  PopFrontBytes(buffers, rounded_size);
  for (auto const& b : buffers) {
    current_ios_buffer_.insert(current_ios_buffer_.end(), b.begin(), b.end());
  }
  UpdatePutArea();

  metadata_ = std::move(response->payload);
  committed_size_ = response->committed_size.value_or(0);

  // If the upload completed, the stream was implicitly "closed". There is
  // no need to verify anything else.
  if (metadata_.has_value()) {
    committed_size_ = expected_committed_size;
    if (metrics_state_) metrics_state_->bytes_uploaded += actual_size;
    RecordMetricsOnce(Status{});
    return;
  }

  if (committed_size_ != expected_committed_size) {
    if (metrics_state_ && committed_size_ > prev_committed_size) {
      metrics_state_->bytes_uploaded +=
          (std::min)(committed_size_ - prev_committed_size,
                     static_cast<std::uint64_t>(actual_size));
    }
    std::ostringstream os;
    os << "Could not continue upload stream. GCS reports " << committed_size_
       << " as committed, but we expected " << expected_committed_size;
    last_status_ = google::cloud::internal::AbortedError(std::move(os).str(),
                                                         GCP_ERROR_INFO());
    RecordMetricsOnce(last_status_);
    return;
  }
  if (metrics_state_) metrics_state_->bytes_uploaded += actual_size;
}

void ObjectWriteStreambuf::UpdatePutArea() {
  auto* pbeg = current_ios_buffer_.data();
  auto const n = current_ios_buffer_.size();
  setp(pbeg, pbeg + n);
  if (!current_ios_buffer_.empty()) pbump(static_cast<int>(n));
}

void ObjectWriteStreambuf::RecordMetricsOnce(Status const& status) {
  if (!metrics_state_ || metrics_state_->recorded) return;
  metrics_state_->recorded = true;
  if (metrics_state_->config.operation_metrics) {
    std::chrono::steady_clock::duration const elapsed =
        std::chrono::steady_clock::now() - metrics_state_->start_time;
    std::string const error_type = storage_internal::ComputeErrorType(status);
    metrics_state_->config.operation_metrics->RecordOperation(
        {"WriteObject", metrics_state_->config.client_method,
         "google.storage.v2.Storage/WriteObject", error_type},
        elapsed, metrics_state_->ctx);
  }
  // Record `0`-byte successful uploads, but omit `0`-byte failed or abandoned
  // uploads so they do not skew the payload size distribution.
  if (metrics_state_->config.payload_metrics &&
      (metrics_state_->bytes_uploaded > 0 || status.ok())) {
    metrics_state_->config.payload_metrics->RecordRequestBodySize(
        {"WriteObject", metrics_state_->config.client_method},
        metrics_state_->bytes_uploaded, metrics_state_->ctx);
  }
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

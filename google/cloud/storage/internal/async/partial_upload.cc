// Copyright 2023 Google LLC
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

#include "google/cloud/storage/internal/async/partial_upload.h"
#include "google/cloud/storage/internal/crc32c.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/grpc/object_request_parser.h"
#include "google/cloud/storage/internal/hash_function.h"
#include <type_traits>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

PartialUpload::PartialUpload(
    std::shared_ptr<StreamingWriteRpc> rpc,
    std::shared_ptr<storage::internal::HashFunction> hash_function,
    google::storage::v2::BidiWriteObjectRequest request, absl::Cord data,
    LastMessageAction action,
    std::optional<google::storage::v2::ObjectChecksums> object_checksums)
    : rpc_(std::move(rpc)),
      hash_function_(std::move(hash_function)),
      request_(std::move(request)),
      data_(std::move(data)),
      action_(action),
      object_checksums_(std::move(object_checksums)) {
  // Finalize/flush flags and whole-object checksums apply only to the final
  // chunk of an upload. Preserve pre-populated checksums for `kFinalize` so
  // they are attached only on the last message.
  if (!object_checksums_.has_value() && request_.has_object_checksums() &&
      action_ == LastMessageAction::kFinalize) {
    object_checksums_ = std::move(*request_.mutable_object_checksums());
  }
  request_.clear_finish_write();
  request_.clear_object_checksums();
  request_.clear_flush();
  request_.clear_state_lookup();
}

future<StatusOr<bool>> PartialUpload::Start() {
  auto future = result_.get_future();
  Write();
  return future;
}

void PartialUpload::Write() {
  auto constexpr kMax = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);

  request_.clear_checksummed_data();

  // Setting the contents of the message is more difficult than it should be.
  // Depending on the version of Protobuf the contents may be represented as
  // an absl::Cord or as a std::string.
  auto const n = std::min(data_.size(), kMax);
  auto next = data_.Subcord(0, n);
  data_.RemovePrefix(n);
  auto const crc32c = Crc32c(next);
  hash_function_->Update(request_.write_offset(), next, crc32c);
  auto& data = *request_.mutable_checksummed_data();
  SetContent(data, std::move(next));
  data.set_crc32c(crc32c);

  auto wopt = grpc::WriteOptions{};
  auto const last_message = data_.empty();
  if (last_message) {
    if (action_ == LastMessageAction::kFinalizeWithChecksum) {
      Status status = Finalize(request_, wopt, *hash_function_);
      if (!status.ok()) return WriteError(std::move(status));
    } else if (action_ == LastMessageAction::kFinalize) {
      request_.set_finish_write(true);
      if (object_checksums_.has_value()) {
        *request_.mutable_object_checksums() = std::move(*object_checksums_);
        object_checksums_.reset();
      }
      wopt.set_last_message();
    } else if (action_ == LastMessageAction::kFlush) {
      request_.set_flush(true);
      request_.set_state_lookup(true);
    } else if (action_ == LastMessageAction::kFlushAndClose) {
      request_.set_flush(true);
      request_.set_state_lookup(true);
      wopt.set_last_message();
    }
  }
  (void)rpc_->Write(request_, std::move(wopt))
      .then([n, w = WeakFromThis()](future<bool> f) {
        if (std::shared_ptr<PartialUpload> self = w.lock()) {
          self->OnWrite(n, f.get());
        }
      });
}

void PartialUpload::OnWrite(std::size_t n, bool ok) {
  if (!ok) return WriteError(false);
  // Prepare for the next Write() request.
  request_.clear_first_message();
  request_.clear_flush();
  request_.clear_state_lookup();
  request_.clear_finish_write();
  request_.clear_object_checksums();
  // The `write_object_spec`, `append_object_spec` and `upload_id` fields must
  // only be set on the first message of a Write() request. They are cleared by
  // `PartialUpload` after the first message is sent.
  request_.clear_write_object_spec();
  request_.clear_append_object_spec();
  request_.clear_upload_id();
  request_.set_write_offset(request_.write_offset() + n);
  if (!data_.empty()) return Write();
  result_.set_value(true);
}

void PartialUpload::WriteError(StatusOr<bool> result) {
  if (!result.ok()) rpc_->Cancel();
  result_.set_value(std::move(result));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

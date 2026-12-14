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

#include "google/cloud/storage/internal/async/reader_connection_impl.h"
#include "google/cloud/storage/internal/async/read_payload_impl.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/grpc/object_metadata_parser.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class AsyncReaderConnectionImpl::State
    : public std::enable_shared_from_this<State> {
 public:
  State(std::unique_ptr<StreamingRpc> impl,
        std::shared_ptr<storage::internal::HashFunction> hash_function)
      : impl_(std::move(impl)), hash_function_(std::move(hash_function)) {}

  void Cancel() { impl_->Cancel(); }

  future<ReadResponse> Read() {
    std::shared_ptr<State> self = shared_from_this();
    return impl_->Read().then(
        [self = std::move(self)](future<std::optional<ProtoPayload>> f) {
          return self->OnRead(f.get());
        });
  }

  RpcMetadata GetRequestMetadata() { return impl_->GetRequestMetadata(); }

 private:
  future<ReadResponse> OnRead(std::optional<ProtoPayload> r);
  future<ReadResponse> HandleHashError(Status status);
  future<ReadResponse> DoFinish();

  std::unique_ptr<StreamingRpc> impl_;
  std::shared_ptr<storage::internal::HashFunction> hash_function_;
  std::optional<std::int64_t> offset_;
};

AsyncReaderConnectionImpl::AsyncReaderConnectionImpl(
    google::cloud::internal::ImmutableOptions options,
    std::unique_ptr<StreamingRpc> impl,
    std::shared_ptr<storage::internal::HashFunction> hash_function)
    : options_(std::move(options)),
      state_(
          std::make_shared<State>(std::move(impl), std::move(hash_function))) {}

AsyncReaderConnectionImpl::~AsyncReaderConnectionImpl() = default;

void AsyncReaderConnectionImpl::Cancel() { state_->Cancel(); }

future<AsyncReaderConnectionImpl::ReadResponse>
AsyncReaderConnectionImpl::Read() {
  return state_->Read();
}

RpcMetadata AsyncReaderConnectionImpl::GetRequestMetadata() {
  return state_->GetRequestMetadata();
}

future<AsyncReaderConnectionImpl::ReadResponse>
AsyncReaderConnectionImpl::State::OnRead(std::optional<ProtoPayload> r) {
  if (!r) return DoFinish();
  auto response = *std::move(r);
  if (!offset_ && response.has_content_range()) {
    offset_ = response.content_range().start();
  }
  auto hash = hash_function_->Update(offset_.value_or(0),
                                     GetContent(response.checksummed_data()),
                                     response.checksummed_data().crc32c());
  if (!hash.ok()) return HandleHashError(std::move(hash));
  auto result = ReadPayloadImpl::Make(
      StealMutableContent(*response.mutable_checksummed_data()));
  if (response.has_object_checksums()) {
    storage::internal::HashValues hashes;
    auto const& checksums = response.object_checksums();
    if (checksums.has_crc32c()) {
      hashes =
          Merge(std::move(hashes),
                storage::internal::HashValues{
                    storage_internal::Crc32cFromProto(checksums.crc32c()), {}});
    }
    if (!checksums.md5_hash().empty()) {
      hashes =
          Merge(std::move(hashes),
                storage::internal::HashValues{
                    {}, storage_internal::MD5FromProto(checksums.md5_hash())});
    }
    ReadPayloadImpl::SetObjectHashes(result, std::move(hashes));
  }
  if (response.has_metadata()) {
    result.set_metadata(std::move(*response.mutable_metadata()));
  }
  result.set_offset(offset_.value_or(0));
  offset_ = offset_.value_or(0) + result.size();
  return make_ready_future(ReadResponse(std::move(result)));
}

future<AsyncReaderConnectionImpl::ReadResponse>
AsyncReaderConnectionImpl::State::HandleHashError(Status status) {
  impl_->Cancel();
  // Keep the stream alive until `Finish()` completes.
  std::shared_ptr<State> self = shared_from_this();
  return impl_->Finish().then(
      [self = std::move(self), s = std::move(status)](future<Status>) mutable {
        return ReadResponse(std::move(s));
      });
}

future<AsyncReaderConnectionImpl::ReadResponse>
AsyncReaderConnectionImpl::State::DoFinish() {
  std::shared_ptr<State> self = shared_from_this();
  return impl_->Finish().then([self = std::move(self)](future<Status> f) {
    return ReadResponse(f.get());
  });
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

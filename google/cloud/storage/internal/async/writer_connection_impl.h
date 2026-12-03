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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_WRITER_CONNECTION_IMPL_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_WRITER_CONNECTION_IMPL_H

#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/async_streaming_read_write_rpc.h"
#include "google/cloud/options.h"
#include "google/cloud/version.h"
#include "google/storage/v2/storage.pb.h"
#include <cstdint>
#include <memory>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class AsyncWriterConnectionImpl : public storage::AsyncWriterConnection {
 public:
  using StreamingRpc = google::cloud::AsyncStreamingReadWriteRpc<
      google::storage::v2::BidiWriteObjectRequest,
      google::storage::v2::BidiWriteObjectResponse>;

  explicit AsyncWriterConnectionImpl(
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::BidiWriteObjectRequest request,
      std::unique_ptr<StreamingRpc> impl,
      std::shared_ptr<storage::internal::HashFunction> hash_function,
      std::int64_t persisted_size, bool first_request = true);
  explicit AsyncWriterConnectionImpl(
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::BidiWriteObjectRequest request,
      std::unique_ptr<StreamingRpc> impl,
      std::shared_ptr<storage::internal::HashFunction> hash_function,
      google::storage::v2::Object metadata, bool first_request = true);
  ~AsyncWriterConnectionImpl() override;

  // Copies would share `state_`, and destroying one copy would cancel the
  // stream used by the others.
  AsyncWriterConnectionImpl(AsyncWriterConnectionImpl const&) = delete;
  AsyncWriterConnectionImpl& operator=(AsyncWriterConnectionImpl const&) =
      delete;

  void Cancel() override;

  std::string UploadId() const override;
  std::optional<google::storage::v2::BidiWriteHandle> WriteHandle()
      const override;
  std::variant<std::int64_t, google::storage::v2::Object> PersistedState()
      const override;

  future<Status> Write(storage::WritePayload payload) override;
  future<StatusOr<google::storage::v2::Object>> Finalize(
      storage::WritePayload) override;
  future<Status> Flush(storage::WritePayload payload) override;
  future<Status> Close(storage::WritePayload payload) override;
  future<StatusOr<std::int64_t>> Query() override;
  RpcMetadata GetRequestMetadata() override;

 private:
  using PersistedStateType =
      std::variant<std::int64_t, google::storage::v2::Object>;
  class State;

  AsyncWriterConnectionImpl(
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::BidiWriteObjectRequest request,
      std::unique_ptr<StreamingRpc> impl,
      std::shared_ptr<storage::internal::HashFunction> hash_function,
      PersistedStateType persisted_state, std::int64_t offset,
      bool first_request = true);

  std::shared_ptr<State> state_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_WRITER_CONNECTION_IMPL_H

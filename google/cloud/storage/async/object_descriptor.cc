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

#include "google/cloud/storage/async/object_descriptor.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/internal/async/object_descriptor_reader.h"
#include "google/cloud/storage/internal/async/read_range.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/hash_validator.h"
#include "google/cloud/storage/internal/object_requests.h"
#include "google/cloud/internal/make_status.h"
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

std::optional<google::storage::v2::Object> ObjectDescriptor::metadata() const {
  return impl_->metadata();
}

std::pair<AsyncReader, AsyncToken> ObjectDescriptor::Read(std::int64_t offset,
                                                          std::int64_t limit) {
  std::int64_t max_range =
      impl_->options().get<storage::MaximumRangeSizeOption>();
  if (limit > max_range) {
    impl_->MakeSubsequentStream();
  }

  auto reader = impl_->Read({offset, limit});
  auto token = storage_internal::MakeAsyncToken(reader.get());
  return {AsyncReader(std::move(reader)), std::move(token)};
}

std::pair<AsyncReader, AsyncToken> ObjectDescriptor::ReadFromOffset(
    std::int64_t offset) {
  auto reader = impl_->Read({offset, 0});
  auto token = storage_internal::MakeAsyncToken(reader.get());
  return {AsyncReader(std::move(reader)), std::move(token)};
}

std::pair<AsyncReader, AsyncToken> ObjectDescriptor::ReadLast(
    std::int64_t limit) {
  if (limit <= 0) {
    // Reject non-positive values before negating `limit` to avoid a full-object
    // read for 0, a forward read for negatives, and signed overflow for
    // INT64_MIN.
    Status status = internal::ValidateReadLast(limit);
    auto range = std::make_shared<storage_internal::ReadRange>(
        0, std::nullopt, internal::CreateNullHashFunction(),
        internal::CreateNullHashValidator(), std::string{}, std::string{});
    range->OnFinish(std::move(status));
    std::unique_ptr<AsyncReaderConnection> reader =
        std::make_unique<storage_internal::ObjectDescriptorReader>(
            std::move(range));
    AsyncToken token = storage_internal::MakeAsyncToken(reader.get());
    return {AsyncReader(std::move(reader)), std::move(token)};
  }
  auto reader = impl_->Read({-limit, 0});
  auto token = storage_internal::MakeAsyncToken(reader.get());
  return {AsyncReader(std::move(reader)), std::move(token)};
}

bool ObjectDescriptor::IsOpen() const { return impl_->IsOpen(); }

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

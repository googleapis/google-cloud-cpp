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

#include "google/cloud/storage/internal/async/object_descriptor_reader.h"
#include "google/cloud/internal/make_status.h"
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

ObjectDescriptorReader::ObjectDescriptorReader(std::shared_ptr<ReadRange> impl)
    : ObjectDescriptorReader(std::move(impl), {}) {}

ObjectDescriptorReader::ObjectDescriptorReader(std::shared_ptr<ReadRange> impl,
                                               std::function<void()> on_cancel)
    : impl_(std::move(impl)), on_cancel_(std::move(on_cancel)) {}

void ObjectDescriptorReader::Cancel() {
  // Extract `on_cancel_` before `OnFinish()`: `OnFinish()` can complete a
  // pending `Read()` inline whose continuation destroys `this`.
  std::function<void()> on_cancel = std::exchange(on_cancel_, nullptr);
  // BidiReadObject has no per-range wire cancel; terminate locally so pending
  // reads complete, subsequent chunks are dropped, and resumes skip this range.
  // Notify the descriptor after recording cancellation (with `ReadRange::mu_`
  // released) and before fulfilling a pending `Read()`, so an inline
  // continuation cannot start a new range on the abandoned stream first.
  impl_->OnFinish(google::cloud::internal::CancelledError(
                      "range read cancelled", GCP_ERROR_INFO()),
                  std::move(on_cancel));
}

future<ObjectDescriptorReader::ReadResponse> ObjectDescriptorReader::Read() {
  return impl_->Read();
}

RpcMetadata ObjectDescriptorReader::GetRequestMetadata() { return {}; }

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

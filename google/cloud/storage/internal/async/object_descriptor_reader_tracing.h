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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OBJECT_DESCRIPTOR_READER_TRACING_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OBJECT_DESCRIPTOR_READER_TRACING_H

#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/internal/async/read_range.h"
#include "google/cloud/internal/opentelemetry.h"
#include <functional>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

std::unique_ptr<storage::AsyncReaderConnection>
MakeTracingObjectDescriptorReader(
    std::shared_ptr<ReadRange> impl, std::string_view cache_status,
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> parent_span =
        opentelemetry::trace::Tracer::GetCurrentSpan());

std::unique_ptr<storage::AsyncReaderConnection>
MakeTracingObjectDescriptorReader(
    std::shared_ptr<ReadRange> impl, std::string_view cache_status,
    std::function<void()> on_cancel,
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> parent_span);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OBJECT_DESCRIPTOR_READER_TRACING_H

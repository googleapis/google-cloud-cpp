// Copyright 2026 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_PAYLOAD_OBJECT_READ_SOURCE_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_PAYLOAD_OBJECT_READ_SOURCE_H

#include "google/cloud/storage/internal/http_response.h"
#include "google/cloud/storage/internal/object_read_source.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/status_or.h"
#include <opentelemetry/context/context.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Wraps an `ObjectReadSource` to record
/// `gcp.storage.client.response.body.size` once per logical download lifecycle
/// using the exact payload bytes delivered to the application via `Read()`
/// (rather than `Content-Length` or wire bytes).
///
/// Records on EOF (`!child_->IsOpen()`), read error (including HTTP error
/// status codes), `Close()`, or destruction (whichever comes first), using the
/// `opentelemetry::context::Context` active at construction time. Records `0`
/// for valid empty objects and clean early closes; omits the metric when an
/// error occurs with `0` bytes delivered, while still recording delivered bytes
/// on failed partial transfers.
class PayloadObjectReadSource : public storage::internal::ObjectReadSource {
 public:
  /// Both @p child and @p metrics must be non-null. Callers with nullable
  /// pointers should use `MakePayloadObjectReadSource()`.
  PayloadObjectReadSource(
      std::unique_ptr<storage::internal::ObjectReadSource> child,
      std::shared_ptr<PayloadMetrics> metrics, std::string client_method);
  ~PayloadObjectReadSource() override;

  bool IsOpen() const override;
  StatusOr<storage::internal::HttpResponse> Close() override;
  StatusOr<storage::internal::ReadSourceResult> Read(char* buf,
                                                     std::size_t n) override;

 private:
  void RecordOnce();

  std::unique_ptr<storage::internal::ObjectReadSource> child_;
  std::shared_ptr<PayloadMetrics> metrics_;
  std::string client_method_;
  opentelemetry::context::Context ctx_;
  std::uint64_t bytes_read_ = 0;
  bool recorded_ = false;
  bool failed_ = false;
};

/// Returns a `PayloadObjectReadSource` wrapping @p child, or returns @p child
/// unchanged if @p metrics or @p child is null.
std::unique_ptr<storage::internal::ObjectReadSource>
MakePayloadObjectReadSource(
    std::unique_ptr<storage::internal::ObjectReadSource> child,
    std::shared_ptr<PayloadMetrics> metrics, std::string client_method);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_PAYLOAD_OBJECT_READ_SOURCE_H

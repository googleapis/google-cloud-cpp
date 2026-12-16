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

#include "google/cloud/storage/internal/payload_object_read_source.h"
#include "google/cloud/storage/internal/http_response.h"
#include "google/cloud/storage/internal/object_read_source.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/status_or.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

class PayloadObjectReadSource : public storage::internal::ObjectReadSource {
 public:
  PayloadObjectReadSource(
      std::unique_ptr<storage::internal::ObjectReadSource> child,
      std::shared_ptr<PayloadMetrics> metrics, std::string client_method)
      : child_(std::move(child)),
        metrics_(std::move(metrics)),
        client_method_(std::move(client_method)),
        ctx_(opentelemetry::context::RuntimeContext::GetCurrent()) {}

  ~PayloadObjectReadSource() override { RecordOnce(); }

  bool IsOpen() const override { return child_->IsOpen(); }

  StatusOr<storage::internal::HttpResponse> Close() override {
    StatusOr<storage::internal::HttpResponse> result = child_->Close();
    if (!result || result->status_code >=
                       storage::internal::HttpStatusCode::kMinNotSuccess) {
      failed_ = true;
    }
    RecordOnce();
    return result;
  }

  StatusOr<storage::internal::ReadSourceResult> Read(char* buf,
                                                     std::size_t n) override {
    StatusOr<storage::internal::ReadSourceResult> result = child_->Read(buf, n);
    if (!result) {
      failed_ = true;
      RecordOnce();
      return result;
    }
    bytes_read_ += static_cast<std::uint64_t>(result->bytes_received);
    if (result->response.status_code >=
        storage::internal::HttpStatusCode::kMinNotSuccess) {
      failed_ = true;
      RecordOnce();
      return result;
    }
    if (!child_->IsOpen()) RecordOnce();
    return result;
  }

 private:
  void RecordOnce() {
    if (recorded_) return;
    if (bytes_read_ == 0 && failed_) return;
    recorded_ = true;
    metrics_->RecordResponseBodySize({"ReadObject", client_method_},
                                     bytes_read_, ctx_);
  }

  std::unique_ptr<storage::internal::ObjectReadSource> child_;
  std::shared_ptr<PayloadMetrics> metrics_;
  std::string client_method_;
  opentelemetry::context::Context ctx_;
  std::uint64_t bytes_read_ = 0;
  bool recorded_ = false;
  bool failed_ = false;
};

}  // namespace

std::unique_ptr<storage::internal::ObjectReadSource>
MakePayloadObjectReadSource(
    std::unique_ptr<storage::internal::ObjectReadSource> child,
    std::shared_ptr<PayloadMetrics> metrics, std::string client_method) {
  if (!child || !metrics) return child;
  return std::make_unique<PayloadObjectReadSource>(
      std::move(child), std::move(metrics), std::move(client_method));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

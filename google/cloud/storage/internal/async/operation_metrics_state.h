// Copyright 2026 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPERATION_METRICS_STATE_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPERATION_METRICS_STATE_H

#include "google/cloud/storage/internal/metrics_error_type.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/status.h"
#include "google/cloud/version.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Thread-safe, once-only recorder shared between an async handle and its
/// completion callbacks so operation metrics are recorded at most once even if
/// callbacks complete after handle destruction.
///
/// Defaults its teardown status to `CANCELLED` so abandoned unary/open futures
/// are not reported as `OK`; once a streaming handle is opened, callers switch
/// the teardown status to `OK` via `SetTeardownOk()`.
class AsyncOperationState {
 public:
  AsyncOperationState(std::shared_ptr<OperationMetrics> metrics,
                      std::string_view operation,
                      std::string_view client_method,
                      std::string_view rpc_method)
      : metrics_(std::move(metrics)),
        operation_(operation),
        client_method_(client_method),
        rpc_method_(rpc_method),
        start_(std::chrono::steady_clock::now()),
        ctx_(opentelemetry::context::RuntimeContext::GetCurrent()),
        teardown_status_(StatusCode::kCancelled, "operation abandoned") {}

  ~AsyncOperationState() {
    Status status;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (recorded_) return;
      recorded_ = true;
      status = teardown_status_;
    }
    Emit(status);
  }

  void SetTeardownOk() {
    std::lock_guard<std::mutex> lk(mu_);
    teardown_status_ = Status{};
  }

  /// Records the first non-OK status observed on a multi-read handle (such as
  /// `ObjectDescriptorConnection`) so teardown reports that error instead of
  /// `OK` without prematurely terminating the parent operation.
  void ObserveError(Status const& status) {
    if (status.ok()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (teardown_status_.ok()) teardown_status_ = status;
  }

  void RecordOnce(Status const& status) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (recorded_) return;
      recorded_ = true;
    }
    Emit(status);
  }

 private:
  void Emit(Status const& status) const {
    std::chrono::steady_clock::duration const elapsed =
        std::chrono::steady_clock::now() - start_;
    std::string const error_type = ComputeErrorType(status);
    metrics_->RecordOperation(
        {operation_, client_method_, rpc_method_, error_type}, elapsed, ctx_);
  }

  std::shared_ptr<OperationMetrics> metrics_;
  std::string_view operation_;
  std::string_view client_method_;
  std::string_view rpc_method_;
  std::chrono::steady_clock::time_point start_;
  opentelemetry::context::Context ctx_;
  std::mutex mu_;
  bool recorded_ = false;
  Status teardown_status_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPERATION_METRICS_STATE_H

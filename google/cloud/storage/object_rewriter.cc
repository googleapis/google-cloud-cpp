// Copyright 2018 Google LLC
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

#include "google/cloud/storage/object_rewriter.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/metrics_connection.h"
#include "google/cloud/storage/internal/metrics_error_type.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/storage_connection.h"
#include "google/cloud/internal/throw_delegate.h"
#include "google/cloud/status.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

namespace {

class RewriteOperationMetricsState {
 public:
  RewriteOperationMetricsState(
      std::shared_ptr<storage_internal::OperationMetrics> metrics,
      std::string client_method)
      : metrics_(std::move(metrics)),
        client_method_(std::move(client_method)) {}

  ~RewriteOperationMetricsState() {
    if (started_) {
      RecordOnce(Status(StatusCode::kCancelled, "rewrite abandoned"));
    }
  }

  void MarkStarted() {
    if (started_) return;
    started_ = true;
    start_ = std::chrono::steady_clock::now();
    ctx_ = opentelemetry::context::RuntimeContext::GetCurrent();
  }

  void RecordOnce(Status const& status) {
    if (recorded_ || !started_ || !metrics_) return;
    recorded_ = true;
    std::chrono::steady_clock::duration const elapsed =
        std::chrono::steady_clock::now() - start_;
    std::string const error_type = storage_internal::ComputeErrorType(status);
    metrics_->RecordOperation(
        {"RewriteObject", client_method_,
         "google.storage.v2.Storage/RewriteObject", error_type},
        elapsed, ctx_);
  }

 private:
  std::shared_ptr<storage_internal::OperationMetrics> metrics_;
  std::string client_method_;
  std::chrono::steady_clock::time_point start_;
  opentelemetry::context::Context ctx_;
  bool started_ = false;
  bool recorded_ = false;
};

struct RewriteOperationMetricsOption {
  using Type = std::shared_ptr<RewriteOperationMetricsState>;
};

}  // namespace

ObjectRewriter::ObjectRewriter(
    std::shared_ptr<internal::StorageConnection> connection,
    internal::RewriteObjectRequest request)
    : connection_(std::move(connection)),
      request_(std::move(request)),
      progress_{0, 0, false},
      options_(google::cloud::internal::CurrentOptions()) {
  if (!options_.get<storage_internal::SuppressOperationMetricsOption>() &&
      options_.has<storage_internal::StandardOperationMetricsOption>()) {
    std::shared_ptr<storage_internal::OperationMetrics> op_metrics =
        options_.get<storage_internal::StandardOperationMetricsOption>()
            .operation_metrics;
    if (op_metrics) {
      std::string client_method = "Client::RewriteObject";
      if (options_.has<storage_internal::ClientMethodOverrideOption>()) {
        std::string const& override_method =
            options_.get<storage_internal::ClientMethodOverrideOption>();
        if (!override_method.empty()) client_method = override_method;
      }
      options_.set<RewriteOperationMetricsOption>(
          std::make_shared<RewriteOperationMetricsState>(
              std::move(op_metrics), std::move(client_method)));
      // Suppress per-iteration operation recording in `MetricsConnection` so
      // multi-step rewrites emit a single logical operation and duration.
      options_.set<storage_internal::SuppressOperationMetricsOption>(true);
    }
  }
}

StatusOr<RewriteProgress> ObjectRewriter::Iterate() {
  std::shared_ptr<RewriteOperationMetricsState> metrics_state;
  std::optional<google::cloud::internal::OptionsSpan> span;
  if (options_.has<RewriteOperationMetricsOption>()) {
    metrics_state = options_.get<RewriteOperationMetricsOption>();
    if (metrics_state) metrics_state->MarkStarted();
    // Drop `RewriteOperationMetricsOption` from `CurrentOptions()` during the
    // connection call so background option snapshots cannot retain this state.
    Options call_options = options_;
    call_options.unset<RewriteOperationMetricsOption>();
    span.emplace(std::move(call_options));
  } else {
    span.emplace(options_);
  }
  StatusOr<internal::RewriteObjectResponse> response =
      connection_->RewriteObject(request_);
  if (!response.ok()) {
    progress_.done = true;
    last_error_ = std::move(response).status();
    if (metrics_state) metrics_state->RecordOnce(last_error_);
    return last_error_;
  }
  progress_ = RewriteProgress{response->total_bytes_rewritten,
                              response->object_size, response->done};
  if (response->done) {
    result_ = std::move(response->resource);
    if (metrics_state) metrics_state->RecordOnce(Status{});
  }
  request_.set_rewrite_token(std::move(response->rewrite_token));
  return progress_;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

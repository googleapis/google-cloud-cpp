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
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/spanner/internal/operation_context.h"
#include "google/cloud/spanner/internal/spanner_request_id.h"
#include "google/cloud/spanner/options.h"
#include <opentelemetry/context/runtime_context.h>
#include <mutex>
#include <utility>

namespace google {
namespace cloud {
namespace spanner_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

OperationContext::OperationContext(
    std::shared_ptr<std::string const> static_prefix,
    std::uint64_t request_index, std::string_view rpc_name)
    : static_prefix_(std::move(static_prefix)),
      request_index_(request_index),
      rpc_name_(rpc_name),
      afe_server_timing_(spanner::experimental::AfeServerTiming::kDisabled) {}

OperationContext::OperationContext(
    std::shared_ptr<std::string const> static_prefix,
    std::uint64_t request_index, std::string_view rpc_name,
    std::vector<std::shared_ptr<google::cloud::internal::Metric>> metrics,
    std::shared_ptr<Clock> clock,
    spanner::experimental::AfeServerTiming afe_server_timing)
    : static_prefix_(std::move(static_prefix)),
      request_index_(request_index),
      rpc_name_(rpc_name),
      afe_server_timing_(afe_server_timing),
      cloned_metrics_(std::move(metrics)),
      clock_(clock ? std::move(clock) : std::make_shared<Clock>()) {}

void OperationContext::BindChannel(std::uint32_t channel_id) {
  std::scoped_lock lock(mu_);
  channel_id_ = channel_id;
}

void OperationContext::PreCall(grpc::ClientContext& client_context) {
  std::scoped_lock lock(mu_);
  bool const first_attempt = (attempt_index_ == 0);
  ++attempt_index_;
  if (static_prefix_ != nullptr) {
    current_request_id_ = FormatSpannerRequestId(
        *static_prefix_, channel_id_, request_index_, attempt_index_);
    client_context.AddMetadata("x-goog-spanner-request-id",
                               current_request_id_);
  }
  if (afe_server_timing_ == spanner::experimental::AfeServerTiming::kEnabled) {
    client_context.AddMetadata("x-goog-spanner-enable-afe-server-timing",
                               "true");
  }
  if (!cloned_metrics_.empty()) {
    opentelemetry::context::Context const otel_context =
        opentelemetry::context::RuntimeContext::GetCurrent();
    google::cloud::internal::PreCallParams const params{clock_->Now(),
                                                        first_attempt};
    for (auto& m : cloned_metrics_) {
      m->PreCall(otel_context, params);
    }
  }
}

void OperationContext::PostCall(grpc::ClientContext const& client_context,
                                Status const& status) {
  std::scoped_lock lock(mu_);
  if (attempt_index_ == 0 || cloned_metrics_.empty()) return;
  opentelemetry::context::Context const otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  google::cloud::internal::PostCallParams const params{clock_->Now(), status};
  for (auto& m : cloned_metrics_) {
    m->PostCall(otel_context, client_context, params);
  }
}

void OperationContext::OnDone(Status const& status) {
  std::scoped_lock lock(mu_);
  if (done_) return;
  done_ = true;
  if (attempt_index_ == 0 || cloned_metrics_.empty()) return;
  opentelemetry::context::Context const otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  google::cloud::internal::OnDoneParams const params{clock_->Now(), status};
  for (auto& m : cloned_metrics_) {
    m->OnDone(otel_context, params);
  }
}

std::optional<std::string> OperationContext::RequestId() const {
  std::scoped_lock lock(mu_);
  if (current_request_id_.empty()) return std::nullopt;
  return current_request_id_;
}

std::uint64_t OperationContext::request_index() const { return request_index_; }

std::uint32_t OperationContext::attempt_index() const {
  std::scoped_lock lock(mu_);
  return attempt_index_;
}

std::uint32_t OperationContext::channel_id() const {
  std::scoped_lock lock(mu_);
  return channel_id_;
}

std::string_view OperationContext::rpc_name() const { return rpc_name_; }

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner_internal
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

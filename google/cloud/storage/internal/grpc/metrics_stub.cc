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

#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/internal/attempt_metrics.h"
#include "google/cloud/storage/internal/attempt_timing_metrics.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_error_type.h"
#include "google/cloud/storage/internal/server_unreached_metrics.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/async_streaming_read_write_rpc.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/async_streaming_read_rpc.h"
#include "google/cloud/internal/async_streaming_write_rpc.h"
#include "google/cloud/internal/clock.h"
#include "google/cloud/internal/status_utils.h"
#include "google/cloud/internal/streaming_read_rpc.h"
#include "google/cloud/internal/streaming_write_rpc.h"
#include "google/cloud/options.h"
#include "google/cloud/rpc_metadata.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "absl/strings/match.h"
#include <grpcpp/grpcpp.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

// Must be included last.
#include "google/cloud/ports_def.inc"

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

constexpr std::size_t kMaxTrackedRetryTokens = 1024;

std::string_view ToStringView(grpc::string_ref const& ref) {
  return std::string_view(ref.data(), ref.size());
}

bool HasKnownServerMetadata(
    std::multimap<grpc::string_ref, grpc::string_ref> const& metadata) {
  return std::any_of(metadata.begin(), metadata.end(), [](auto const& entry) {
    std::string_view const k = ToStringView(entry.first);
    return absl::EqualsIgnoreCase(k, "grpc-server-stats-bin") ||
           absl::EqualsIgnoreCase(k, "x-guploader-uploadid");
  });
}

bool HasServerResponseMetadata(grpc::ClientContext const& context,
                               std::string_view network_path) {
  return HasStorageGrpcResponseMetadata(context.GetServerInitialMetadata(),
                                        context.GetServerTrailingMetadata(),
                                        network_path);
}

bool IsProvenPreResponseFailure(std::string_view error_type,
                                bool peer_selected) {
  if (peer_selected) return false;
  return error_type != "CANCELLED" && error_type != "DEADLINE_EXCEEDED" &&
         error_type != "TIMEOUT";
}

bool IsRetryableFailure(Status const& status, bool is_async) {
  if (status.ok()) return false;
  if (is_async) {
    return !storage::internal::AsyncStatusTraits::IsPermanentFailure(status);
  }
  return !storage::internal::StatusTraits::IsPermanentFailure(status);
}

std::string ExtractIdempotencyToken(Options const& options) {
  if (!options.has<GrpcAttemptIdempotencyTokenOption>()) return {};
  return options.get<GrpcAttemptIdempotencyTokenOption>();
}

/// Bounded O(1) thread-safe FIFO map tracking the prior failed attempt's
/// `error.type` keyed by idempotency token so retries emit the triggering
/// failure reason.
class GrpcRetryTracker {
 public:
  std::optional<std::string> TakePriorFailure(std::string const& token) {
    if (token.empty()) return std::nullopt;
    std::lock_guard<std::mutex> const lk(mu_);
    auto it = index_.find(token);
    if (it == index_.end()) return std::nullopt;
    std::string reason = std::move(it->second->second);
    entries_.erase(it->second);
    index_.erase(it);
    return reason;
  }

  void RecordOutcome(std::string const& token, std::string_view error_type,
                     bool is_retryable_failure) {
    if (token.empty()) return;
    std::lock_guard<std::mutex> const lk(mu_);
    auto it = index_.find(token);
    if (it != index_.end()) {
      entries_.erase(it->second);
      index_.erase(it);
    }
    if (!is_retryable_failure || error_type == "OK") return;
    entries_.emplace_back(token, std::string(error_type));
    auto list_it = std::prev(entries_.end());
    index_.emplace(list_it->first, list_it);
    while (entries_.size() > kMaxTrackedRetryTokens) {
      index_.erase(entries_.front().first);
      entries_.pop_front();
    }
  }

 private:
  using EntryList = std::list<std::pair<std::string, std::string>>;
  std::mutex mu_;
  EntryList entries_;
  std::unordered_map<std::string, EntryList::iterator> index_;
};

enum class TtfbOnCompletion { kNone, kFromStart, kFromFlushOnly };

Status const& ExtractStatus(Status const& status) { return status; }

template <typename T>
Status const& ExtractStatus(StatusOr<T> const& result) {
  return result.status();
}

/// Shared per-attempt state for recording gRPC attempt metrics once.
/// Thread-safe for bidirectional streaming RPCs where `Read()` and `Write()`
/// may execute concurrently on different threads.
struct GrpcAttemptState {
  GrpcAttemptMetricsConfig config;
  std::shared_ptr<GrpcRetryTracker> retry_tracker;
  std::string_view operation;
  std::string_view rpc_method;
  std::string idempotency_token;
  std::optional<std::string> prior_failure;
  bool is_async = false;
  std::chrono::steady_clock::time_point start;
  opentelemetry::context::Context ctx;

  std::mutex mu;
  std::optional<std::chrono::steady_clock::time_point> flush_start;
  bool ttfb_recorded = false;
  bool received_server_message = false;
  bool received_post_flush_message = false;
  bool recorded = false;
  bool active_request = false;

  ~GrpcAttemptState() { DecrementActiveOnce(); }

  void DecrementActiveOnce() {
    if (!config.debug_request_metrics) return;
    bool should_decrement = false;
    {
      std::lock_guard<std::mutex> const lk(mu);
      should_decrement = active_request;
      active_request = false;
    }
    if (should_decrement) {
      config.debug_request_metrics->DecrementGrpcActiveRequests(operation, ctx);
    }
  }

  void MarkFlushStart() {
    std::lock_guard<std::mutex> const lk(mu);
    if (!flush_start.has_value()) {
      flush_start = config.clock->Now();
    }
  }

  void OnFirstServerMessage(grpc::ClientContext const* context,
                            bool require_flush) {
    std::chrono::steady_clock::duration elapsed{};
    bool should_record = false;
    {
      std::lock_guard<std::mutex> const lk(mu);
      received_server_message = true;
      bool const eligible_for_ttfb = !require_flush || flush_start.has_value();
      if (eligible_for_ttfb) received_post_flush_message = true;
      if (!recorded && !ttfb_recorded && config.attempt_timing_metrics &&
          eligible_for_ttfb) {
        ttfb_recorded = true;
        should_record = true;
        std::chrono::steady_clock::time_point const origin =
            flush_start.value_or(start);
        elapsed = config.clock->Now() - origin;
      }
    }
    if (!should_record) return;
    std::string const peer =
        context != nullptr ? context->peer() : std::string{};
    std::string_view const network_path = NetworkPathOfPeer(peer);
    config.attempt_timing_metrics->RecordGrpcTtfb({operation, network_path},
                                                  elapsed, ctx);
  }

  void RecordAbandoned(grpc::ClientContext const* context) {
    RecordCompletion(
        context,
        Status(StatusCode::kCancelled, "stream destroyed before completion"),
        TtfbOnCompletion::kNone, /*abandoned=*/true);
  }

  void RecordCompletion(grpc::ClientContext const* context,
                        Status const& status, TtfbOnCompletion ttfb_mode,
                        bool abandoned) {
    std::chrono::steady_clock::time_point const now = config.clock->Now();
    bool received_msg = false;
    bool received_post_flush_msg = false;
    bool record_ttfb = false;
    std::chrono::steady_clock::duration ttfb_elapsed{};
    {
      std::lock_guard<std::mutex> const lk(mu);
      if (recorded) return;
      recorded = true;
      received_msg = received_server_message;
      received_post_flush_msg = received_post_flush_message;
      if (ttfb_mode != TtfbOnCompletion::kNone && !ttfb_recorded &&
          config.attempt_timing_metrics) {
        if (ttfb_mode == TtfbOnCompletion::kFromStart ||
            flush_start.has_value()) {
          record_ttfb = true;
          ttfb_recorded = true;
          ttfb_elapsed = now - flush_start.value_or(start);
        }
      }
    }

    std::chrono::steady_clock::duration const duration = now - start;
    std::string const peer =
        context != nullptr ? context->peer() : std::string{};
    bool const peer_selected = !peer.empty();
    std::string_view const network_path = NetworkPathOfPeer(peer);
    std::string const error_type = ComputeErrorType(status);
    std::string const rpc_status_code = StatusCodeToString(status.code());
    // `grpc::ClientContext::GetServerInitialMetadata()` asserts that initial
    // metadata was received; only inspect server metadata once a peer was
    // selected on a completed, non-client-originated RPC.
    bool const can_read_server_md =
        context != nullptr && peer_selected && !abandoned &&
        !google::cloud::internal::IsClientOrigin(status);
    bool const server_reached =
        status.ok() || received_msg ||
        (can_read_server_md &&
         HasServerResponseMetadata(*context, network_path));

    bool const has_ttfb_response =
        ttfb_mode == TtfbOnCompletion::kFromFlushOnly
            ? (status.ok() || received_post_flush_msg)
            : server_reached;
    if (record_ttfb && has_ttfb_response) {
      config.attempt_timing_metrics->RecordGrpcTtfb({operation, network_path},
                                                    ttfb_elapsed, ctx);
    }

    if (config.attempt_timing_metrics) {
      config.attempt_timing_metrics->RecordRpcCallDuration(
          {rpc_method, rpc_status_code, error_type, network_path}, duration,
          ctx);
    }

    if (config.attempt_metrics) {
      if (prior_failure.has_value()) {
        config.attempt_metrics->RecordGrpcRetry(
            {operation, *prior_failure, network_path}, ctx);
      }
      config.attempt_metrics->RecordGrpcAttempt(
          {operation, error_type, rpc_status_code, network_path}, ctx);
      retry_tracker->RecordOutcome(
          idempotency_token, error_type,
          !abandoned && IsRetryableFailure(status, is_async));
    }

    if (config.server_unreached_metrics && !status.ok() && !abandoned &&
        !server_reached &&
        IsProvenPreResponseFailure(error_type, peer_selected)) {
      config.server_unreached_metrics->RecordGrpcServerUnreached(
          {operation, error_type, network_path}, ctx);
    }

    DecrementActiveOnce();
  }
};

struct ActiveRequestGuard {
  std::shared_ptr<GrpcAttemptState> state;
  ~ActiveRequestGuard() { state->DecrementActiveOnce(); }
};

std::shared_ptr<GrpcAttemptState> MakeAttemptState(
    GrpcAttemptMetricsConfig const& config,
    std::shared_ptr<GrpcRetryTracker> const& retry_tracker,
    std::string_view operation, std::string_view rpc_method,
    Options const& options, bool is_async) {
  auto state = std::make_shared<GrpcAttemptState>();
  state->config = config;
  state->retry_tracker = retry_tracker;
  state->operation = operation;
  state->rpc_method = rpc_method;
  state->idempotency_token = ExtractIdempotencyToken(options);
  state->is_async = is_async;
  if (config.attempt_metrics) {
    state->prior_failure =
        retry_tracker->TakePriorFailure(state->idempotency_token);
  }
  state->start = config.clock->Now();
  state->ctx = opentelemetry::context::RuntimeContext::GetCurrent();
  if (config.debug_request_metrics) {
    config.debug_request_metrics->IncrementGrpcActiveRequests(operation,
                                                              state->ctx);
    state->active_request = true;
  }
  return state;
}

class MetricsStreamingReadRpc
    : public google::cloud::internal::StreamingReadRpc<
          google::storage::v2::ReadObjectResponse> {
 public:
  MetricsStreamingReadRpc(
      std::shared_ptr<grpc::ClientContext> context,
      std::unique_ptr<google::cloud::internal::StreamingReadRpc<
          google::storage::v2::ReadObjectResponse>>
          impl,
      std::shared_ptr<GrpcAttemptState> state)
      : context_(std::move(context)),
        impl_(std::move(impl)),
        state_(std::move(state)) {}

  ~MetricsStreamingReadRpc() override {
    state_->RecordAbandoned(context_.get());
  }

  void Cancel() override { impl_->Cancel(); }

  std::optional<Status> Read(
      google::storage::v2::ReadObjectResponse* response) override {
    std::optional<Status> result = impl_->Read(response);
    if (result.has_value()) {
      state_->RecordCompletion(context_.get(), *result, TtfbOnCompletion::kNone,
                               /*abandoned=*/false);
      return result;
    }
    state_->OnFirstServerMessage(context_.get(), /*require_flush=*/false);
    return result;
  }

  RpcMetadata GetRequestMetadata() const override {
    return impl_->GetRequestMetadata();
  }

 private:
  std::shared_ptr<grpc::ClientContext> context_;
  std::unique_ptr<google::cloud::internal::StreamingReadRpc<
      google::storage::v2::ReadObjectResponse>>
      impl_;
  std::shared_ptr<GrpcAttemptState> state_;
};

/// Wraps sync `WriteObject` streaming RPCs.
/// Write TTFB is measured from the first `Write()` carrying `finish_write` or
/// `is_last_message` (or from `Close()` if writes have not failed or been
/// cancelled) until `Close()` returns a server response.
class MetricsStreamingWriteRpc
    : public google::cloud::internal::StreamingWriteRpc<
          google::storage::v2::WriteObjectRequest,
          google::storage::v2::WriteObjectResponse> {
 public:
  MetricsStreamingWriteRpc(
      std::shared_ptr<grpc::ClientContext> context,
      std::unique_ptr<google::cloud::internal::StreamingWriteRpc<
          google::storage::v2::WriteObjectRequest,
          google::storage::v2::WriteObjectResponse>>
          impl,
      std::shared_ptr<GrpcAttemptState> state)
      : context_(std::move(context)),
        impl_(std::move(impl)),
        state_(std::move(state)) {}

  ~MetricsStreamingWriteRpc() override {
    state_->RecordAbandoned(context_.get());
  }

  void Cancel() override {
    cancelled_.store(true, std::memory_order_relaxed);
    impl_->Cancel();
  }

  bool Write(google::storage::v2::WriteObjectRequest const& request,
             grpc::WriteOptions options) override {
    if (request.finish_write() || options.is_last_message()) {
      state_->MarkFlushStart();
    }
    bool const ok = impl_->Write(request, std::move(options));
    if (!ok) write_failed_ = true;
    return ok;
  }

  StatusOr<google::storage::v2::WriteObjectResponse> Close() override {
    if (!write_failed_ && !cancelled_.load(std::memory_order_relaxed)) {
      state_->MarkFlushStart();
    }
    StatusOr<google::storage::v2::WriteObjectResponse> result = impl_->Close();
    state_->RecordCompletion(context_.get(), result.status(),
                             TtfbOnCompletion::kFromFlushOnly,
                             /*abandoned=*/false);
    return result;
  }

  RpcMetadata GetRequestMetadata() const override {
    return impl_->GetRequestMetadata();
  }

 private:
  std::shared_ptr<grpc::ClientContext> context_;
  std::unique_ptr<google::cloud::internal::StreamingWriteRpc<
      google::storage::v2::WriteObjectRequest,
      google::storage::v2::WriteObjectResponse>>
      impl_;
  std::shared_ptr<GrpcAttemptState> state_;
  bool write_failed_ = false;
  std::atomic<bool> cancelled_{false};
};

class MetricsAsyncStreamingReadRpc
    : public google::cloud::internal::AsyncStreamingReadRpc<
          google::storage::v2::ReadObjectResponse> {
 public:
  MetricsAsyncStreamingReadRpc(
      std::shared_ptr<grpc::ClientContext> context,
      std::unique_ptr<google::cloud::internal::AsyncStreamingReadRpc<
          google::storage::v2::ReadObjectResponse>>
          impl,
      std::shared_ptr<GrpcAttemptState> state)
      : context_(std::move(context)),
        impl_(std::move(impl)),
        state_(std::move(state)) {}

  ~MetricsAsyncStreamingReadRpc() override {
    if (!finish_called_) state_->RecordAbandoned(context_.get());
  }

  void Cancel() override { impl_->Cancel(); }

  future<bool> Start() override { return impl_->Start(); }

  future<std::optional<google::storage::v2::ReadObjectResponse>> Read()
      override {
    return impl_->Read().then(
        [context = context_, state = state_](
            future<std::optional<google::storage::v2::ReadObjectResponse>> f) {
          std::optional<google::storage::v2::ReadObjectResponse> r = f.get();
          if (r.has_value()) {
            state->OnFirstServerMessage(context.get(),
                                        /*require_flush=*/false);
          }
          return r;
        });
  }

  future<Status> Finish() override {
    future<Status> result = impl_->Finish().then(
        [context = context_, state = state_](future<Status> f) mutable {
          ActiveRequestGuard const guard{std::move(state)};
          Status status = f.get();
          guard.state->RecordCompletion(context.get(), status,
                                        TtfbOnCompletion::kNone,
                                        /*abandoned=*/false);
          return status;
        });
    finish_called_ = true;
    return result;
  }

  RpcMetadata GetRequestMetadata() const override {
    return impl_->GetRequestMetadata();
  }

 private:
  std::shared_ptr<grpc::ClientContext> context_;
  std::unique_ptr<google::cloud::internal::AsyncStreamingReadRpc<
      google::storage::v2::ReadObjectResponse>>
      impl_;
  std::shared_ptr<GrpcAttemptState> state_;
  bool finish_called_ = false;
};

/// Wraps async `WriteObject` streaming RPCs.
/// Write TTFB is measured from the first `Write()` carrying `finish_write` or
/// `is_last_message` (or from `WritesDone()`) until `Finish()` completes with
/// a server response.
class MetricsAsyncStreamingWriteRpc
    : public google::cloud::internal::AsyncStreamingWriteRpc<
          google::storage::v2::WriteObjectRequest,
          google::storage::v2::WriteObjectResponse> {
 public:
  MetricsAsyncStreamingWriteRpc(
      std::shared_ptr<grpc::ClientContext> context,
      std::unique_ptr<google::cloud::internal::AsyncStreamingWriteRpc<
          google::storage::v2::WriteObjectRequest,
          google::storage::v2::WriteObjectResponse>>
          impl,
      std::shared_ptr<GrpcAttemptState> state)
      : context_(std::move(context)),
        impl_(std::move(impl)),
        state_(std::move(state)) {}

  ~MetricsAsyncStreamingWriteRpc() override {
    if (!finish_called_) state_->RecordAbandoned(context_.get());
  }

  void Cancel() override { impl_->Cancel(); }

  future<bool> Start() override { return impl_->Start(); }

  future<bool> Write(google::storage::v2::WriteObjectRequest const& request,
                     grpc::WriteOptions write_options) override {
    if (request.finish_write() || write_options.is_last_message()) {
      state_->MarkFlushStart();
    }
    return impl_->Write(request, std::move(write_options));
  }

  future<bool> WritesDone() override {
    state_->MarkFlushStart();
    return impl_->WritesDone();
  }

  future<StatusOr<google::storage::v2::WriteObjectResponse>> Finish() override {
    future<StatusOr<google::storage::v2::WriteObjectResponse>> result =
        impl_->Finish().then(
            [context = context_, state = state_](
                future<StatusOr<google::storage::v2::WriteObjectResponse>>
                    f) mutable {
              ActiveRequestGuard const guard{std::move(state)};
              StatusOr<google::storage::v2::WriteObjectResponse> r = f.get();
              guard.state->RecordCompletion(context.get(), r.status(),
                                            TtfbOnCompletion::kFromFlushOnly,
                                            /*abandoned=*/false);
              return r;
            });
    finish_called_ = true;
    return result;
  }

  RpcMetadata GetRequestMetadata() const override {
    return impl_->GetRequestMetadata();
  }

 private:
  std::shared_ptr<grpc::ClientContext> context_;
  std::unique_ptr<google::cloud::internal::AsyncStreamingWriteRpc<
      google::storage::v2::WriteObjectRequest,
      google::storage::v2::WriteObjectResponse>>
      impl_;
  std::shared_ptr<GrpcAttemptState> state_;
  bool finish_called_ = false;
};

class MetricsAsyncBidiReadObjectRpc
    : public AsyncStreamingReadWriteRpc<
          google::storage::v2::BidiReadObjectRequest,
          google::storage::v2::BidiReadObjectResponse> {
 public:
  MetricsAsyncBidiReadObjectRpc(
      std::shared_ptr<grpc::ClientContext> context,
      std::unique_ptr<AsyncStreamingReadWriteRpc<
          google::storage::v2::BidiReadObjectRequest,
          google::storage::v2::BidiReadObjectResponse>>
          impl,
      std::shared_ptr<GrpcAttemptState> state)
      : context_(std::move(context)),
        impl_(std::move(impl)),
        state_(std::move(state)) {}

  ~MetricsAsyncBidiReadObjectRpc() override {
    if (!finish_called_) state_->RecordAbandoned(context_.get());
  }

  void Cancel() override { impl_->Cancel(); }

  future<bool> Start() override { return impl_->Start(); }

  future<bool> StartWithCorkedInitialMetadata() override {
    return impl_->StartWithCorkedInitialMetadata();
  }

  future<std::optional<google::storage::v2::BidiReadObjectResponse>> Read()
      override {
    return impl_->Read().then(
        [context = context_, state = state_](
            future<std::optional<google::storage::v2::BidiReadObjectResponse>>
                f) {
          std::optional<google::storage::v2::BidiReadObjectResponse> r =
              f.get();
          if (r.has_value()) {
            state->OnFirstServerMessage(context.get(),
                                        /*require_flush=*/false);
          }
          return r;
        });
  }

  future<bool> Write(google::storage::v2::BidiReadObjectRequest const& request,
                     grpc::WriteOptions options) override {
    return impl_->Write(request, std::move(options));
  }

  future<bool> WritesDone() override { return impl_->WritesDone(); }

  future<Status> Finish() override {
    future<Status> result = impl_->Finish().then(
        [context = context_, state = state_](future<Status> f) mutable {
          ActiveRequestGuard const guard{std::move(state)};
          Status status = f.get();
          guard.state->RecordCompletion(context.get(), status,
                                        TtfbOnCompletion::kNone,
                                        /*abandoned=*/false);
          return status;
        });
    finish_called_ = true;
    return result;
  }

  RpcMetadata GetRequestMetadata() const override {
    return impl_->GetRequestMetadata();
  }

 private:
  std::shared_ptr<grpc::ClientContext> context_;
  std::unique_ptr<
      AsyncStreamingReadWriteRpc<google::storage::v2::BidiReadObjectRequest,
                                 google::storage::v2::BidiReadObjectResponse>>
      impl_;
  std::shared_ptr<GrpcAttemptState> state_;
  bool finish_called_ = false;
};

/// Wraps async `BidiWriteObject` streaming RPCs.
/// Write TTFB is measured from the first `Write()` carrying `flush`,
/// `finish_write`, or `is_last_message` (or `WritesDone()`) until the first
/// `Read()` response message arrives (or `Finish()` if the server responded
/// without a `Read()` message).
class MetricsAsyncBidiWriteObjectRpc
    : public AsyncStreamingReadWriteRpc<
          google::storage::v2::BidiWriteObjectRequest,
          google::storage::v2::BidiWriteObjectResponse> {
 public:
  MetricsAsyncBidiWriteObjectRpc(
      std::shared_ptr<grpc::ClientContext> context,
      std::unique_ptr<AsyncStreamingReadWriteRpc<
          google::storage::v2::BidiWriteObjectRequest,
          google::storage::v2::BidiWriteObjectResponse>>
          impl,
      std::shared_ptr<GrpcAttemptState> state)
      : context_(std::move(context)),
        impl_(std::move(impl)),
        state_(std::move(state)) {}

  ~MetricsAsyncBidiWriteObjectRpc() override {
    if (!finish_called_) state_->RecordAbandoned(context_.get());
  }

  void Cancel() override { impl_->Cancel(); }

  future<bool> Start() override { return impl_->Start(); }

  future<bool> StartWithCorkedInitialMetadata() override {
    return impl_->StartWithCorkedInitialMetadata();
  }

  future<std::optional<google::storage::v2::BidiWriteObjectResponse>> Read()
      override {
    return impl_->Read().then(
        [context = context_, state = state_](
            future<std::optional<google::storage::v2::BidiWriteObjectResponse>>
                f) {
          std::optional<google::storage::v2::BidiWriteObjectResponse> r =
              f.get();
          if (r.has_value()) {
            state->OnFirstServerMessage(context.get(), /*require_flush=*/true);
          }
          return r;
        });
  }

  future<bool> Write(google::storage::v2::BidiWriteObjectRequest const& request,
                     grpc::WriteOptions options) override {
    if (request.flush() || request.finish_write() ||
        options.is_last_message()) {
      state_->MarkFlushStart();
    }
    return impl_->Write(request, std::move(options));
  }

  future<bool> WritesDone() override {
    state_->MarkFlushStart();
    return impl_->WritesDone();
  }

  future<Status> Finish() override {
    future<Status> result = impl_->Finish().then(
        [context = context_, state = state_](future<Status> f) mutable {
          ActiveRequestGuard const guard{std::move(state)};
          Status status = f.get();
          guard.state->RecordCompletion(context.get(), status,
                                        TtfbOnCompletion::kFromFlushOnly,
                                        /*abandoned=*/false);
          return status;
        });
    finish_called_ = true;
    return result;
  }

  RpcMetadata GetRequestMetadata() const override {
    return impl_->GetRequestMetadata();
  }

 private:
  std::shared_ptr<grpc::ClientContext> context_;
  std::unique_ptr<
      AsyncStreamingReadWriteRpc<google::storage::v2::BidiWriteObjectRequest,
                                 google::storage::v2::BidiWriteObjectResponse>>
      impl_;
  std::shared_ptr<GrpcAttemptState> state_;
  bool finish_called_ = false;
};

class StorageMetricsStub : public StorageStub {
 public:
  StorageMetricsStub(std::shared_ptr<StorageStub> child,
                     GrpcAttemptMetricsConfig config)
      : child_(std::move(child)),
        config_(std::move(config)),
        retry_tracker_(std::make_shared<GrpcRetryTracker>()) {}

  Status DeleteBucket(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::DeleteBucketRequest const& request) override {
    return RecordUnary("DeleteBucket", "google.storage.v2.Storage/DeleteBucket",
                       context, options, [&] {
                         return child_->DeleteBucket(context, options, request);
                       });
  }

  StatusOr<google::storage::v2::Bucket> GetBucket(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::GetBucketRequest const& request) override {
    return RecordUnary(
        "GetBucket", "google.storage.v2.Storage/GetBucket", context, options,
        [&] { return child_->GetBucket(context, options, request); });
  }

  StatusOr<google::storage::v2::Bucket> CreateBucket(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::CreateBucketRequest const& request) override {
    return RecordUnary("CreateBucket", "google.storage.v2.Storage/CreateBucket",
                       context, options, [&] {
                         return child_->CreateBucket(context, options, request);
                       });
  }

  StatusOr<google::storage::v2::ListBucketsResponse> ListBuckets(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::ListBucketsRequest const& request) override {
    return RecordUnary("ListBuckets", "google.storage.v2.Storage/ListBuckets",
                       context, options, [&] {
                         return child_->ListBuckets(context, options, request);
                       });
  }

  StatusOr<google::storage::v2::Bucket> LockBucketRetentionPolicy(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::LockBucketRetentionPolicyRequest const& request)
      override {
    return RecordUnary("LockBucketRetentionPolicy",
                       "google.storage.v2.Storage/LockBucketRetentionPolicy",
                       context, options, [&] {
                         return child_->LockBucketRetentionPolicy(
                             context, options, request);
                       });
  }

  StatusOr<google::iam::v1::Policy> GetIamPolicy(
      grpc::ClientContext& context, Options const& options,
      google::iam::v1::GetIamPolicyRequest const& request) override {
    return RecordUnary("GetIamPolicy", "google.storage.v2.Storage/GetIamPolicy",
                       context, options, [&] {
                         return child_->GetIamPolicy(context, options, request);
                       });
  }

  StatusOr<google::iam::v1::Policy> SetIamPolicy(
      grpc::ClientContext& context, Options const& options,
      google::iam::v1::SetIamPolicyRequest const& request) override {
    return RecordUnary("SetIamPolicy", "google.storage.v2.Storage/SetIamPolicy",
                       context, options, [&] {
                         return child_->SetIamPolicy(context, options, request);
                       });
  }

  StatusOr<google::iam::v1::TestIamPermissionsResponse> TestIamPermissions(
      grpc::ClientContext& context, Options const& options,
      google::iam::v1::TestIamPermissionsRequest const& request) override {
    return RecordUnary(
        "TestIamPermissions", "google.storage.v2.Storage/TestIamPermissions",
        context, options,
        [&] { return child_->TestIamPermissions(context, options, request); });
  }

  StatusOr<google::storage::v2::Bucket> UpdateBucket(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::UpdateBucketRequest const& request) override {
    return RecordUnary("UpdateBucket", "google.storage.v2.Storage/UpdateBucket",
                       context, options, [&] {
                         return child_->UpdateBucket(context, options, request);
                       });
  }

  StatusOr<google::storage::v2::Object> ComposeObject(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::ComposeObjectRequest const& request) override {
    return RecordUnary(
        "ComposeObject", "google.storage.v2.Storage/ComposeObject", context,
        options,
        [&] { return child_->ComposeObject(context, options, request); });
  }

  Status DeleteObject(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::DeleteObjectRequest const& request) override {
    return RecordUnary("DeleteObject", "google.storage.v2.Storage/DeleteObject",
                       context, options, [&] {
                         return child_->DeleteObject(context, options, request);
                       });
  }

  StatusOr<google::storage::v2::Object> RestoreObject(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::RestoreObjectRequest const& request) override {
    return RecordUnary(
        "RestoreObject", "google.storage.v2.Storage/RestoreObject", context,
        options,
        [&] { return child_->RestoreObject(context, options, request); });
  }

  StatusOr<google::storage::v2::CancelResumableWriteResponse>
  CancelResumableWrite(grpc::ClientContext& context, Options const& options,
                       google::storage::v2::CancelResumableWriteRequest const&
                           request) override {
    return RecordUnary("CancelResumableWrite",
                       "google.storage.v2.Storage/CancelResumableWrite",
                       context, options, [&] {
                         return child_->CancelResumableWrite(context, options,
                                                             request);
                       });
  }

  StatusOr<google::storage::v2::Object> GetObject(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::GetObjectRequest const& request) override {
    return RecordUnary(
        "GetObject", "google.storage.v2.Storage/GetObject", context, options,
        [&] { return child_->GetObject(context, options, request); });
  }

  std::unique_ptr<google::cloud::internal::StreamingReadRpc<
      google::storage::v2::ReadObjectResponse>>
  ReadObject(std::shared_ptr<grpc::ClientContext> context,
             Options const& options,
             google::storage::v2::ReadObjectRequest const& request) override {
    std::shared_ptr<GrpcAttemptState> state = MakeAttemptState(
        config_, retry_tracker_, "ReadObject",
        "google.storage.v2.Storage/ReadObject", options, /*is_async=*/false);
    auto stream = child_->ReadObject(context, options, request);
    if (!stream) return nullptr;
    return std::make_unique<MetricsStreamingReadRpc>(
        std::move(context), std::move(stream), std::move(state));
  }

  std::unique_ptr<
      AsyncStreamingReadWriteRpc<google::storage::v2::BidiReadObjectRequest,
                                 google::storage::v2::BidiReadObjectResponse>>
  AsyncBidiReadObject(
      google::cloud::CompletionQueue const& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options) override {
    std::shared_ptr<GrpcAttemptState> state =
        MakeAttemptState(config_, retry_tracker_, "ReadObject",
                         "google.storage.v2.Storage/BidiReadObject", *options,
                         /*is_async=*/true);
    auto stream = child_->AsyncBidiReadObject(cq, context, std::move(options));
    if (!stream) return nullptr;
    return std::make_unique<MetricsAsyncBidiReadObjectRpc>(
        std::move(context), std::move(stream), std::move(state));
  }

  StatusOr<google::storage::v2::Object> UpdateObject(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::UpdateObjectRequest const& request) override {
    return RecordUnary("UpdateObject", "google.storage.v2.Storage/UpdateObject",
                       context, options, [&] {
                         return child_->UpdateObject(context, options, request);
                       });
  }

  std::unique_ptr<google::cloud::internal::StreamingWriteRpc<
      google::storage::v2::WriteObjectRequest,
      google::storage::v2::WriteObjectResponse>>
  WriteObject(std::shared_ptr<grpc::ClientContext> context,
              Options const& options) override {
    std::shared_ptr<GrpcAttemptState> state = MakeAttemptState(
        config_, retry_tracker_, "WriteObject",
        "google.storage.v2.Storage/WriteObject", options, /*is_async=*/false);
    auto stream = child_->WriteObject(context, options);
    if (!stream) return nullptr;
    return std::make_unique<MetricsStreamingWriteRpc>(
        std::move(context), std::move(stream), std::move(state));
  }

  std::unique_ptr<
      AsyncStreamingReadWriteRpc<google::storage::v2::BidiWriteObjectRequest,
                                 google::storage::v2::BidiWriteObjectResponse>>
  AsyncBidiWriteObject(
      google::cloud::CompletionQueue const& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options) override {
    std::shared_ptr<GrpcAttemptState> state =
        MakeAttemptState(config_, retry_tracker_, "WriteObject",
                         "google.storage.v2.Storage/BidiWriteObject", *options,
                         /*is_async=*/true);
    auto stream = child_->AsyncBidiWriteObject(cq, context, std::move(options));
    if (!stream) return nullptr;
    return std::make_unique<MetricsAsyncBidiWriteObjectRpc>(
        std::move(context), std::move(stream), std::move(state));
  }

  StatusOr<google::storage::v2::ListObjectsResponse> ListObjects(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::ListObjectsRequest const& request) override {
    return RecordUnary("ListObjects", "google.storage.v2.Storage/ListObjects",
                       context, options, [&] {
                         return child_->ListObjects(context, options, request);
                       });
  }

  StatusOr<google::storage::v2::RewriteResponse> RewriteObject(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::RewriteObjectRequest const& request) override {
    return RecordUnary(
        "RewriteObject", "google.storage.v2.Storage/RewriteObject", context,
        options,
        [&] { return child_->RewriteObject(context, options, request); });
  }

  StatusOr<google::storage::v2::StartResumableWriteResponse>
  StartResumableWrite(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::StartResumableWriteRequest const& request) override {
    return RecordUnary(
        "StartResumableWrite", "google.storage.v2.Storage/StartResumableWrite",
        context, options,
        [&] { return child_->StartResumableWrite(context, options, request); });
  }

  StatusOr<google::storage::v2::QueryWriteStatusResponse> QueryWriteStatus(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::QueryWriteStatusRequest const& request) override {
    return RecordUnary(
        "QueryWriteStatus", "google.storage.v2.Storage/QueryWriteStatus",
        context, options,
        [&] { return child_->QueryWriteStatus(context, options, request); });
  }

  StatusOr<google::storage::v2::Object> MoveObject(
      grpc::ClientContext& context, Options const& options,
      google::storage::v2::MoveObjectRequest const& request) override {
    return RecordUnary(
        "MoveObject", "google.storage.v2.Storage/MoveObject", context, options,
        [&] { return child_->MoveObject(context, options, request); });
  }

  future<StatusOr<google::storage::v2::Bucket>> AsyncGetBucket(
      google::cloud::CompletionQueue& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::GetBucketRequest const& request) override {
    return RecordAsyncUnary("GetBucket", "google.storage.v2.Storage/GetBucket",
                            context, *options, [&] {
                              return child_->AsyncGetBucket(
                                  cq, context, std::move(options), request);
                            });
  }

  future<StatusOr<google::storage::v2::Object>> AsyncComposeObject(
      google::cloud::CompletionQueue& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::ComposeObjectRequest const& request) override {
    return RecordAsyncUnary("ComposeObject",
                            "google.storage.v2.Storage/ComposeObject", context,
                            *options, [&] {
                              return child_->AsyncComposeObject(
                                  cq, context, std::move(options), request);
                            });
  }

  future<Status> AsyncDeleteObject(
      google::cloud::CompletionQueue& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::DeleteObjectRequest const& request) override {
    return RecordAsyncUnary("DeleteObject",
                            "google.storage.v2.Storage/DeleteObject", context,
                            *options, [&] {
                              return child_->AsyncDeleteObject(
                                  cq, context, std::move(options), request);
                            });
  }

  std::unique_ptr<google::cloud::internal::AsyncStreamingReadRpc<
      google::storage::v2::ReadObjectResponse>>
  AsyncReadObject(
      google::cloud::CompletionQueue const& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::ReadObjectRequest const& request) override {
    std::shared_ptr<GrpcAttemptState> state = MakeAttemptState(
        config_, retry_tracker_, "ReadObject",
        "google.storage.v2.Storage/ReadObject", *options, /*is_async=*/true);
    auto stream =
        child_->AsyncReadObject(cq, context, std::move(options), request);
    if (!stream) return nullptr;
    return std::make_unique<MetricsAsyncStreamingReadRpc>(
        std::move(context), std::move(stream), std::move(state));
  }

  std::unique_ptr<google::cloud::internal::AsyncStreamingWriteRpc<
      google::storage::v2::WriteObjectRequest,
      google::storage::v2::WriteObjectResponse>>
  AsyncWriteObject(google::cloud::CompletionQueue const& cq,
                   std::shared_ptr<grpc::ClientContext> context,
                   google::cloud::internal::ImmutableOptions options) override {
    std::shared_ptr<GrpcAttemptState> state = MakeAttemptState(
        config_, retry_tracker_, "WriteObject",
        "google.storage.v2.Storage/WriteObject", *options, /*is_async=*/true);
    auto stream = child_->AsyncWriteObject(cq, context, std::move(options));
    if (!stream) return nullptr;
    return std::make_unique<MetricsAsyncStreamingWriteRpc>(
        std::move(context), std::move(stream), std::move(state));
  }

  future<StatusOr<google::storage::v2::RewriteResponse>> AsyncRewriteObject(
      google::cloud::CompletionQueue& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::RewriteObjectRequest const& request) override {
    return RecordAsyncUnary("RewriteObject",
                            "google.storage.v2.Storage/RewriteObject", context,
                            *options, [&] {
                              return child_->AsyncRewriteObject(
                                  cq, context, std::move(options), request);
                            });
  }

  future<StatusOr<google::storage::v2::StartResumableWriteResponse>>
  AsyncStartResumableWrite(
      google::cloud::CompletionQueue& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::StartResumableWriteRequest const& request) override {
    return RecordAsyncUnary("StartResumableWrite",
                            "google.storage.v2.Storage/StartResumableWrite",
                            context, *options, [&] {
                              return child_->AsyncStartResumableWrite(
                                  cq, context, std::move(options), request);
                            });
  }

  future<StatusOr<google::storage::v2::QueryWriteStatusResponse>>
  AsyncQueryWriteStatus(
      google::cloud::CompletionQueue& cq,
      std::shared_ptr<grpc::ClientContext> context,
      google::cloud::internal::ImmutableOptions options,
      google::storage::v2::QueryWriteStatusRequest const& request) override {
    return RecordAsyncUnary("QueryWriteStatus",
                            "google.storage.v2.Storage/QueryWriteStatus",
                            context, *options, [&] {
                              return child_->AsyncQueryWriteStatus(
                                  cq, context, std::move(options), request);
                            });
  }

 private:
  template <typename Fn>
  auto RecordUnary(std::string_view operation, std::string_view rpc_method,
                   grpc::ClientContext const& context, Options const& options,
                   Fn&& fn) -> decltype(std::forward<Fn>(fn)()) {
    std::shared_ptr<GrpcAttemptState> state = MakeAttemptState(
        config_, retry_tracker_, operation, rpc_method, options,
        /*is_async=*/false);
    auto result = std::forward<Fn>(fn)();
    state->RecordCompletion(&context, ExtractStatus(result),
                            TtfbOnCompletion::kFromStart, /*abandoned=*/false);
    return result;
  }

  template <typename Fn>
  auto RecordAsyncUnary(std::string_view operation, std::string_view rpc_method,
                        std::shared_ptr<grpc::ClientContext> context,
                        Options const& options,
                        Fn&& fn) -> decltype(std::forward<Fn>(fn)()) {
    std::shared_ptr<GrpcAttemptState> state = MakeAttemptState(
        config_, retry_tracker_, operation, rpc_method, options,
        /*is_async=*/true);
    return std::forward<Fn>(fn)().then(
        [context = std::move(context),
         state = std::move(state)](auto completed) mutable {
          ActiveRequestGuard const guard{std::move(state)};
          auto result = completed.get();
          guard.state->RecordCompletion(context.get(), ExtractStatus(result),
                                        TtfbOnCompletion::kFromStart,
                                        /*abandoned=*/false);
          return result;
        });
  }

  std::shared_ptr<StorageStub> child_;
  GrpcAttemptMetricsConfig config_;
  std::shared_ptr<GrpcRetryTracker> retry_tracker_;
};

}  // namespace

std::shared_ptr<StorageStub> MakeStorageMetricsStub(
    std::shared_ptr<StorageStub> child, GrpcAttemptMetricsConfig config) {
  if (!child) return nullptr;
  if (!config.attempt_metrics && !config.attempt_timing_metrics &&
      !config.server_unreached_metrics && !config.debug_request_metrics) {
    return child;
  }
  if (!config.clock) {
    config.clock = std::make_shared<google::cloud::internal::SteadyClock>();
  }
  return std::make_shared<StorageMetricsStub>(std::move(child),
                                              std::move(config));
}

bool HasStorageGrpcResponseMetadata(
    std::multimap<grpc::string_ref, grpc::string_ref> const& initial,
    std::multimap<grpc::string_ref, grpc::string_ref> const& trailing,
    std::string_view network_path) {
  if (HasKnownServerMetadata(initial) || HasKnownServerMetadata(trailing)) {
    return true;
  }
  // DirectPath connects directly to Storage backends without an intermediate
  // proxy, so any server metadata proves reachability; CloudPath requires a
  // Storage-specific key to distinguish backend responses from proxy errors.
  return network_path == "directpath" &&
         (!initial.empty() || !trailing.empty());
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#include "google/cloud/ports_undef.inc"

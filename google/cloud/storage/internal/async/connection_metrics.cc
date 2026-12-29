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

#include "google/cloud/storage/internal/async/connection_metrics.h"
#include "google/cloud/storage/async/object_descriptor_connection.h"
#include "google/cloud/storage/async/object_responses.h"
#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/async/rewriter_connection.h"
#include "google/cloud/storage/async/write_payload.h"
#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/internal/async/operation_metrics_state.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/metrics_connection.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/rpc_metadata.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/storage/v2/storage.pb.h"
#include <opentelemetry/context/context.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

Status const& ExtractStatus(Status const& status) { return status; }

template <typename T>
Status const& ExtractStatus(StatusOr<T> const& result) {
  return result.status();
}

template <typename Result, typename Fn>
future<Result> WrapUnary(std::shared_ptr<OperationMetrics> const& metrics,
                         std::string operation, std::string client_method,
                         std::string rpc_method, Fn&& start_fn) {
  if (!metrics) return std::forward<Fn>(start_fn)();
  std::shared_ptr<AsyncOperationState> state =
      std::make_shared<AsyncOperationState>(metrics, std::move(operation),
                                            std::move(client_method),
                                            std::move(rpc_method));
  return std::forward<Fn>(start_fn)().then(
      [state = std::move(state)](future<Result> f) mutable -> Result {
        std::shared_ptr<AsyncOperationState> local_state = std::move(state);
        Result result = f.get();
        local_state->RecordOnce(ExtractStatus(result));
        return result;
      });
}

/// Shared, thread-safe metrics state for an `AsyncWriterConnection` upload
/// lifecycle. Tracks delta bytes written across successful `Write()`,
/// `Flush()`, `Close()`, and `Finalize()` calls, and emits operation metrics
/// and `gcp.storage.client.request.body.size` at most once (recording `0` on
/// empty successful completions and omitting `0`-byte failed/abandoned
/// uploads).
class AsyncWriterMetricsState {
 public:
  AsyncWriterMetricsState(std::shared_ptr<OperationMetrics> metrics,
                          std::shared_ptr<PayloadMetrics> payload_metrics,
                          std::string operation, std::string client_method,
                          std::string rpc_method)
      : op_state_(std::move(metrics), std::move(operation),
                  std::move(client_method), std::move(rpc_method)),
        payload_metrics_(std::move(payload_metrics)) {}

  ~AsyncWriterMetricsState() {
    FinishImpl(Status(StatusCode::kCancelled, "operation abandoned"), 0,
               /*is_terminal=*/true, /*force_flush_payload=*/true);
  }

  /// Claims ownership of terminal completion for `Finalize()` or `Close()`.
  /// Returns `false` if completion was already recorded or another terminal
  /// operation is already in flight so concurrent rejected calls cannot latch
  /// `FAILED_PRECONDITION` over the in-flight operation.
  bool TryBeginTerminalOp() {
    std::lock_guard<std::mutex> const lk(mu_);
    if (finished_ || terminal_in_flight_) return false;
    terminal_in_flight_ = true;
    return true;
  }

  void AddBytes(std::uint64_t bytes) {
    std::lock_guard<std::mutex> const lk(mu_);
    if (payload_recorded_) return;
    bytes_written_ += bytes;
  }

  bool BeginInFlightWrite() {
    std::lock_guard<std::mutex> const lk(mu_);
    if (finished_ || terminal_in_flight_) return false;
    ++pending_writes_;
    return true;
  }

  void EndInFlightWrite(Status const& status, std::uint64_t bytes_on_ok) {
    bool record_op = false;
    PayloadFlush payload;
    {
      std::lock_guard<std::mutex> const lk(mu_);
      if (pending_writes_ > 0) --pending_writes_;
      if (status.ok()) {
        if (!payload_recorded_) bytes_written_ += bytes_on_ok;
      } else if (!finished_ && !terminal_in_flight_) {
        finished_ = true;
        finished_ok_ = false;
        record_op = true;
      }
      payload = TryClaimPayloadLocked(/*force_flush_payload=*/false);
    }
    if (record_op) op_state_.RecordOnce(status);
    MaybeRecordPayload(payload);
  }

  void CancelInFlightWrite() { EndInFlightWrite(Status{}, 0); }

  void Finish(Status const& status) {
    FinishImpl(status, 0, /*is_terminal=*/false, /*force_flush_payload=*/false);
  }

  void FinishTerminal(Status const& status, std::uint64_t bytes_on_ok) {
    FinishImpl(status, bytes_on_ok, /*is_terminal=*/true,
               /*force_flush_payload=*/false);
  }

 private:
  struct PayloadFlush {
    bool record = false;
    std::uint64_t total_bytes = 0;
    bool ok = false;
  };

  PayloadFlush TryClaimPayloadLocked(bool force_flush_payload) {
    if (!finished_ || payload_recorded_ ||
        (finished_ok_ && pending_writes_ != 0 && !force_flush_payload)) {
      return {};
    }
    payload_recorded_ = true;
    return {true, bytes_written_, finished_ok_};
  }

  void MaybeRecordPayload(PayloadFlush const& payload) {
    if (payload.record && payload_metrics_ &&
        (payload.ok || payload.total_bytes > 0)) {
      payload_metrics_->RecordRequestBodySize(
          {op_state_.operation(), op_state_.client_method()},
          payload.total_bytes, op_state_.context());
    }
  }

  void FinishImpl(Status const& status, std::uint64_t bytes_on_ok,
                  bool is_terminal, bool force_flush_payload) {
    bool record_op = false;
    PayloadFlush payload;
    {
      std::lock_guard<std::mutex> const lk(mu_);
      if (!finished_ && (is_terminal || !terminal_in_flight_)) {
        finished_ = true;
        finished_ok_ = status.ok();
        record_op = true;
        if (status.ok() && !payload_recorded_) bytes_written_ += bytes_on_ok;
      }
      payload = TryClaimPayloadLocked(force_flush_payload);
    }
    if (record_op) op_state_.RecordOnce(status);
    MaybeRecordPayload(payload);
  }

  AsyncOperationState op_state_;
  std::shared_ptr<PayloadMetrics> payload_metrics_;
  std::mutex mu_;
  std::uint64_t bytes_written_ = 0;
  std::size_t pending_writes_ = 0;
  bool terminal_in_flight_ = false;
  bool finished_ = false;
  bool finished_ok_ = false;
  bool payload_recorded_ = false;
};

/// RAII token tracking a single in-flight `Write()` or `Flush()` call so
/// `CancelInFlightWrite()` runs even if `impl_->Write()`/`impl_->Flush()`
/// throws before `.then()` attaches or if the future is dropped without
/// resolving.
class InFlightWriteToken {
 public:
  explicit InFlightWriteToken(std::shared_ptr<AsyncWriterMetricsState> state) {
    if (state && state->BeginInFlightWrite()) state_ = std::move(state);
  }
  InFlightWriteToken(InFlightWriteToken&&) noexcept = default;
  InFlightWriteToken& operator=(InFlightWriteToken&&) = delete;
  InFlightWriteToken(InFlightWriteToken const&) = delete;
  InFlightWriteToken& operator=(InFlightWriteToken const&) = delete;

  ~InFlightWriteToken() {
    if (state_) state_->CancelInFlightWrite();
  }

  void Complete(Status const& status, std::uint64_t bytes_on_ok) {
    if (!state_) return;
    std::shared_ptr<AsyncWriterMetricsState> local = std::move(state_);
    local->EndInFlightWrite(status, bytes_on_ok);
  }

 private:
  std::shared_ptr<AsyncWriterMetricsState> state_;
};

class ReaderMetricsState {
 public:
  ReaderMetricsState(std::shared_ptr<AsyncOperationState> op_state,
                     std::shared_ptr<PayloadMetrics> payload_metrics)
      : op_state_(std::move(op_state)),
        payload_metrics_(std::move(payload_metrics)) {}

  void AddBytes(std::uint64_t n) {
    if (!payload_metrics_) return;
    bytes_.fetch_add(n, std::memory_order_relaxed);
  }

  void OnStatus(Status const& status) {
    bool const first =
        !payload_recorded_.exchange(true, std::memory_order_acq_rel);
    std::uint64_t const total_bytes = bytes_.load(std::memory_order_acquire);
    op_state_->RecordOnce(status);
    if (first && payload_metrics_ && (status.ok() || total_bytes > 0)) {
      payload_metrics_->RecordResponseBodySize(
          {op_state_->operation(), op_state_->client_method()}, total_bytes,
          op_state_->context());
    }
  }

 private:
  std::shared_ptr<AsyncOperationState> op_state_;
  std::shared_ptr<PayloadMetrics> payload_metrics_;
  std::atomic<std::uint64_t> bytes_{0};
  std::atomic<bool> payload_recorded_{false};
};

class ObjectDescriptorMetricsState {
 public:
  ObjectDescriptorMetricsState(std::shared_ptr<AsyncOperationState> op_state,
                               std::shared_ptr<PayloadMetrics> payload_metrics)
      : op_state_(std::move(op_state)),
        payload_metrics_(std::move(payload_metrics)) {}

  ~ObjectDescriptorMetricsState() {
    std::string const operation = op_state_->operation();
    std::string const client_method = op_state_->client_method();
    opentelemetry::context::Context const ctx = op_state_->context();
    op_state_.reset();
    std::uint64_t const total_bytes = bytes_.load(std::memory_order_acquire);
    bool const failed = has_error_.load(std::memory_order_acquire);
    if ((!failed || total_bytes > 0) && payload_metrics_) {
      payload_metrics_->RecordResponseBodySize({operation, client_method},
                                               total_bytes, ctx);
    }
  }

  void AddBytes(std::uint64_t n) {
    if (!payload_metrics_) return;
    bytes_.fetch_add(n, std::memory_order_relaxed);
  }

  void OnStatus(Status const& status) {
    if (status.ok()) return;
    has_error_.store(true, std::memory_order_release);
    op_state_->ObserveError(status);
  }

 private:
  std::shared_ptr<AsyncOperationState> op_state_;
  std::shared_ptr<PayloadMetrics> payload_metrics_;
  std::atomic<std::uint64_t> bytes_{0};
  std::atomic<bool> has_error_{false};
};

template <typename State>
class MetricsReaderConnection : public storage::AsyncReaderConnection {
 public:
  MetricsReaderConnection(std::unique_ptr<storage::AsyncReaderConnection> impl,
                          std::shared_ptr<State> state)
      : control_(std::make_shared<ReaderControl>(std::move(state))),
        impl_(std::move(impl)) {}

  void Cancel() override {
    control_->cancelled.store(true, std::memory_order_release);
    impl_->Cancel();
  }

  future<ReadResponse> Read() override {
    std::shared_ptr<ReaderControl> ctrl = control_;
    // Sample `cancelled` before starting `impl_->Read()` so chunks delivered by
    // a `Read()` that was already in flight when `Cancel()` ran are still
    // counted, while chunks drained by subsequent `Read()` calls are excluded.
    bool const cancelled_before_read =
        ctrl->cancelled.load(std::memory_order_acquire);
    return impl_->Read().then([ctrl = std::move(ctrl), cancelled_before_read](
                                  future<ReadResponse> f) mutable {
      struct BrokenReadGuard {
        std::shared_ptr<ReaderControl> ctrl;
        bool completed = false;
        ~BrokenReadGuard() {
          if (!completed) {
            ctrl->broken_promise.store(true, std::memory_order_release);
          }
        }
      };
      BrokenReadGuard guard{std::move(ctrl)};
      ReadResponse result = f.get();
      guard.completed = true;
      if (auto const* payload = std::get_if<storage::ReadPayload>(&result)) {
        if (!cancelled_before_read) {
          guard.ctrl->state->AddBytes(
              static_cast<std::uint64_t>(payload->size()));
        }
      } else if (auto const* status = std::get_if<Status>(&result)) {
        guard.ctrl->terminal_seen.store(true, std::memory_order_release);
        // `AsyncReader` has no `Close()`; `~AsyncReader()` closes early via
        // `Cancel()`. Record `OK` for a `kCancelled` resulting from `Cancel()`
        // to match sync `MetricsObjectReadSource` and Go/Java readers, while
        // preserving real errors and uncancelled `kCancelled` statuses.
        Status const effective =
            guard.ctrl->cancelled.load(std::memory_order_acquire) &&
                    status->code() == StatusCode::kCancelled
                ? Status{}
                : *status;
        guard.ctrl->state->OnStatus(effective);
      }
      return result;
    });
  }

  RpcMetadata GetRequestMetadata() override {
    return impl_->GetRequestMetadata();
  }

 private:
  struct ReaderControl {
    explicit ReaderControl(std::shared_ptr<State> s) : state(std::move(s)) {}
    ~ReaderControl() {
      if (!terminal_seen.load(std::memory_order_acquire)) {
        Status const status =
            broken_promise.load(std::memory_order_acquire)
                ? Status(StatusCode::kCancelled, "read promise broken")
                : Status{};
        state->OnStatus(status);
      }
    }
    std::shared_ptr<State> state;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> broken_promise{false};
    std::atomic<bool> terminal_seen{false};
  };

  // Declare `control_` before `impl_` so `impl_` is destroyed before teardown
  // metrics are recorded.
  std::shared_ptr<ReaderControl> control_;
  std::unique_ptr<storage::AsyncReaderConnection> impl_;
};

class MetricsObjectDescriptorConnection
    : public storage::ObjectDescriptorConnection {
 public:
  MetricsObjectDescriptorConnection(
      std::shared_ptr<storage::ObjectDescriptorConnection> impl,
      std::shared_ptr<ObjectDescriptorMetricsState> state)
      : state_(std::move(state)), impl_(std::move(impl)) {}

  Options options() const override { return impl_->options(); }

  std::optional<google::storage::v2::Object> metadata() const override {
    return impl_->metadata();
  }

  std::unique_ptr<storage::AsyncReaderConnection> Read(ReadParams p) override {
    std::unique_ptr<storage::AsyncReaderConnection> reader = impl_->Read(p);
    if (!reader) return nullptr;
    return std::make_unique<
        MetricsReaderConnection<ObjectDescriptorMetricsState>>(
        std::move(reader), state_);
  }

  void MakeSubsequentStream() override { impl_->MakeSubsequentStream(); }

  bool IsOpen() const override { return impl_->IsOpen(); }

 private:
  // Declare `state_` before `impl_` so `impl_` is destroyed before teardown
  // metrics are recorded.
  std::shared_ptr<ObjectDescriptorMetricsState> state_;
  std::shared_ptr<storage::ObjectDescriptorConnection> impl_;
};

class AsyncMetricsWriterConnection : public storage::AsyncWriterConnection {
 public:
  AsyncMetricsWriterConnection(
      std::unique_ptr<storage::AsyncWriterConnection> impl,
      std::shared_ptr<AsyncWriterMetricsState> state)
      : state_(std::move(state)), impl_(std::move(impl)) {}

  ~AsyncMetricsWriterConnection() override = default;

  void Cancel() override { impl_->Cancel(); }

  std::string UploadId() const override { return impl_->UploadId(); }

  std::variant<std::int64_t, google::storage::v2::Object> PersistedState()
      const override {
    return impl_->PersistedState();
  }

  future<Status> Write(storage::WritePayload payload) override {
    InFlightWriteToken token(state_);
    std::uint64_t const size = payload.size();
    return impl_->Write(std::move(payload))
        .then([token = std::move(token), size](future<Status> f) mutable {
          InFlightWriteToken local_token = std::move(token);
          Status status = f.get();
          local_token.Complete(status, size);
          return status;
        });
  }

  future<StatusOr<google::storage::v2::Object>> Finalize(
      storage::WritePayload payload) override {
    std::shared_ptr<AsyncWriterMetricsState> state = state_;
    std::uint64_t const size = payload.size();
    bool const owns_terminal = state->TryBeginTerminalOp();
    future<StatusOr<google::storage::v2::Object>> pending =
        impl_->Finalize(std::move(payload));
    if (!owns_terminal) return pending;
    return pending.then(
        [state = std::move(state),
         size](future<StatusOr<google::storage::v2::Object>> f) mutable {
          std::shared_ptr<AsyncWriterMetricsState> local_state =
              std::move(state);
          StatusOr<google::storage::v2::Object> result = f.get();
          local_state->FinishTerminal(result.status(), size);
          return result;
        });
  }

  future<Status> Flush(storage::WritePayload payload) override {
    InFlightWriteToken token(state_);
    std::uint64_t const size = payload.size();
    return impl_->Flush(std::move(payload))
        .then([token = std::move(token), size](future<Status> f) mutable {
          InFlightWriteToken local_token = std::move(token);
          Status status = f.get();
          local_token.Complete(status, size);
          return status;
        });
  }

  future<Status> Close(storage::WritePayload payload) override {
    std::shared_ptr<AsyncWriterMetricsState> state = state_;
    std::uint64_t const size = payload.size();
    bool const owns_terminal = state->TryBeginTerminalOp();
    future<Status> pending = impl_->Close(std::move(payload));
    if (!owns_terminal) return pending;
    return pending.then([state = std::move(state),
                         size](future<Status> f) mutable {
      std::shared_ptr<AsyncWriterMetricsState> local_state = std::move(state);
      Status status = f.get();
      local_state->FinishTerminal(status, size);
      return status;
    });
  }

  future<StatusOr<std::int64_t>> Query() override {
    std::shared_ptr<AsyncWriterMetricsState> state = state_;
    return impl_->Query().then([state = std::move(state)](
                                   future<StatusOr<std::int64_t>> f) mutable {
      std::shared_ptr<AsyncWriterMetricsState> local_state = std::move(state);
      StatusOr<std::int64_t> result = f.get();
      if (!result.ok()) local_state->Finish(result.status());
      return result;
    });
  }

  RpcMetadata GetRequestMetadata() override {
    return impl_->GetRequestMetadata();
  }

  std::optional<google::storage::v2::BidiWriteHandle> WriteHandle()
      const override {
    return impl_->WriteHandle();
  }

  std::optional<google::storage::v2::ObjectChecksums> PersistedChecksums()
      const override {
    return impl_->PersistedChecksums();
  }

 private:
  // Destroy `impl_` before `state_` so any synchronous cleanup in `~impl_()`
  // completes before teardown metrics are emitted.
  std::shared_ptr<AsyncWriterMetricsState> state_;
  std::unique_ptr<storage::AsyncWriterConnection> impl_;
};

class MetricsRewriterConnection : public storage::AsyncRewriterConnection {
 public:
  MetricsRewriterConnection(
      std::shared_ptr<storage::AsyncRewriterConnection> impl,
      std::shared_ptr<OperationMetrics> metrics, std::string client_method)
      : metrics_(std::move(metrics)),
        client_method_(std::move(client_method)),
        impl_(std::move(impl)) {}

  ~MetricsRewriterConnection() override = default;

  future<StatusOr<google::storage::v2::RewriteResponse>> Iterate() override {
    std::shared_ptr<AsyncOperationState> state;
    {
      std::lock_guard<std::mutex> const lk(mu_);
      if (!state_) {
        state_ = std::make_shared<AsyncOperationState>(
            metrics_, "RewriteObject", client_method_,
            "google.storage.v2.Storage/RewriteObject");
      }
      state = state_;
    }
    return impl_->Iterate().then(
        [state = std::move(state)](
            future<StatusOr<google::storage::v2::RewriteResponse>> f) mutable {
          // Record `CANCELLED` before propagating if `f.get()` throws (broken
          // promise), even while the rewriter handle is still alive.
          struct BrokenPromiseGuard {
            std::shared_ptr<AsyncOperationState> state;
            ~BrokenPromiseGuard() {
              if (state) {
                state->RecordOnce(
                    Status(StatusCode::kCancelled, "operation abandoned"));
              }
            }
          } guard{std::move(state)};
          StatusOr<google::storage::v2::RewriteResponse> result = f.get();
          std::shared_ptr<AsyncOperationState> settled = std::move(guard.state);
          if (!result.ok()) {
            settled->RecordOnce(result.status());
          } else if (result->has_resource()) {
            settled->RecordOnce(Status{});
          }
          return result;
        });
  }

 private:
  // Destroy `impl_` before `state_` so any synchronous cleanup in `~impl_()`
  // completes before teardown metrics are emitted.
  std::shared_ptr<OperationMetrics> metrics_;
  std::string client_method_;
  std::mutex mu_;
  std::shared_ptr<AsyncOperationState> state_;
  std::shared_ptr<storage::AsyncRewriterConnection> impl_;
};

class AsyncMetricsConnection : public storage::AsyncConnection {
 public:
  AsyncMetricsConnection(std::shared_ptr<storage::AsyncConnection> impl,
                         std::shared_ptr<OperationMetrics> metrics,
                         std::shared_ptr<PayloadMetrics> payload_metrics)
      : impl_(std::move(impl)),
        metrics_(std::move(metrics)),
        payload_metrics_(std::move(payload_metrics)) {}

  ~AsyncMetricsConnection() override = default;

  Options options() const override { return impl_->options(); }

  future<StatusOr<google::storage::v2::Bucket>> GetBucket(
      GetBucketParams p) override {
    if (p.options.get<SuppressOperationMetricsOption>()) {
      return impl_->GetBucket(std::move(p));
    }
    return WrapUnary<StatusOr<google::storage::v2::Bucket>>(
        metrics_, "GetBucket", "AsyncClient::GetBucket",
        "google.storage.v2.Storage/GetBucket",
        [&] { return impl_->GetBucket(std::move(p)); });
  }

  future<StatusOr<google::storage::v2::Object>> InsertObject(
      InsertObjectParams p) override {
    std::uint64_t const payload_size = p.payload.size();
    std::shared_ptr<PayloadMetrics> payload_metrics = payload_metrics_;
    std::shared_ptr<AsyncOperationState> state =
        std::make_shared<AsyncOperationState>(
            metrics_, "WriteObject", "AsyncClient::InsertObject",
            "google.storage.v2.Storage/WriteObject");
    return impl_->InsertObject(std::move(p))
        .then([state = std::move(state),
               payload_metrics = std::move(payload_metrics), payload_size](
                  future<StatusOr<google::storage::v2::Object>> f) mutable {
          std::shared_ptr<AsyncOperationState> local_state = std::move(state);
          StatusOr<google::storage::v2::Object> result = f.get();
          local_state->RecordOnce(result.status());
          if (payload_metrics && result.ok()) {
            payload_metrics->RecordRequestBodySize(
                {local_state->operation(), local_state->client_method()},
                payload_size, local_state->context());
          }
          return result;
        });
  }

  future<StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>> Open(
      OpenParams p) override {
    std::shared_ptr<PayloadMetrics> payload_metrics = payload_metrics_;
    auto state = std::make_shared<AsyncOperationState>(
        metrics_, "ReadObject", "AsyncClient::Open",
        "google.storage.v2.Storage/BidiReadObject");
    return impl_->Open(std::move(p))
        .then([state = std::move(state),
               payload_metrics = std::move(payload_metrics)](
                  future<StatusOr<
                      std::shared_ptr<storage::ObjectDescriptorConnection>>>
                      f) mutable {
          std::shared_ptr<AsyncOperationState> local_state = std::move(state);
          StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>
              result = f.get();
          if (!result) {
            local_state->RecordOnce(result.status());
            return result;
          }
          if (!*result) {
            local_state->RecordOnce(Status{});
            if (payload_metrics) {
              payload_metrics->RecordResponseBodySize(
                  {local_state->operation(), local_state->client_method()}, 0,
                  local_state->context());
            }
            return result;
          }
          local_state->SetTeardownOk();
          auto descriptor_state =
              std::make_shared<ObjectDescriptorMetricsState>(
                  std::move(local_state), std::move(payload_metrics));
          return make_status_or(
              std::shared_ptr<storage::ObjectDescriptorConnection>(
                  std::make_shared<MetricsObjectDescriptorConnection>(
                      *std::move(result), std::move(descriptor_state))));
        });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>> ReadObject(
      ReadObjectParams p) override {
    std::shared_ptr<PayloadMetrics> payload_metrics = payload_metrics_;
    auto state = std::make_shared<AsyncOperationState>(
        metrics_, "ReadObject", "AsyncClient::ReadObject",
        "google.storage.v2.Storage/ReadObject");
    return impl_->ReadObject(std::move(p))
        .then([state = std::move(state),
               payload_metrics = std::move(payload_metrics)](
                  future<
                      StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>>
                      f) mutable {
          std::shared_ptr<AsyncOperationState> local_state = std::move(state);
          StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> result =
              f.get();
          if (!result) {
            local_state->RecordOnce(result.status());
            return result;
          }
          if (!*result) {
            local_state->RecordOnce(Status{});
            if (payload_metrics) {
              payload_metrics->RecordResponseBodySize(
                  {local_state->operation(), local_state->client_method()}, 0,
                  local_state->context());
            }
            return result;
          }
          auto reader_state = std::make_shared<ReaderMetricsState>(
              std::move(local_state), std::move(payload_metrics));
          return make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
              std::make_unique<MetricsReaderConnection<ReaderMetricsState>>(
                  *std::move(result), std::move(reader_state))));
        });
  }

  future<StatusOr<storage::ReadPayload>> ReadObjectRange(
      ReadObjectParams p) override {
    std::shared_ptr<PayloadMetrics> payload_metrics = payload_metrics_;
    auto state = std::make_shared<AsyncOperationState>(
        metrics_, "ReadObject", "AsyncClient::ReadObjectRange",
        "google.storage.v2.Storage/ReadObject");
    return impl_->ReadObjectRange(std::move(p))
        .then([state = std::move(state),
               payload_metrics = std::move(payload_metrics)](
                  future<StatusOr<storage::ReadPayload>> f) mutable {
          std::shared_ptr<AsyncOperationState> local_state = std::move(state);
          StatusOr<storage::ReadPayload> result = f.get();
          local_state->RecordOnce(result.status());
          if (result.ok() && payload_metrics) {
            payload_metrics->RecordResponseBodySize(
                {local_state->operation(), local_state->client_method()},
                static_cast<std::uint64_t>(result->size()),
                local_state->context());
          }
          return result;
        });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartAppendableObjectUpload(AppendableUploadParams p) override {
    std::uint64_t const initial_bytes =
        p.request.has_checksummed_data()
            ? static_cast<std::uint64_t>(
                  GetContent(p.request.checksummed_data()).size())
            : std::uint64_t{0};
    bool const finish_on_open = p.request.finish_write();
    return WrapWriter(
        "WriteObject", "AsyncClient::StartAppendableObjectUpload",
        "google.storage.v2.Storage/BidiWriteObject",
        FinalizedCheck::kOnFinalizeTime, initial_bytes, finish_on_open,
        [&] { return impl_->StartAppendableObjectUpload(std::move(p)); });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeAppendableObjectUpload(AppendableUploadParams p) override {
    std::uint64_t const initial_bytes =
        p.request.has_checksummed_data()
            ? static_cast<std::uint64_t>(
                  GetContent(p.request.checksummed_data()).size())
            : std::uint64_t{0};
    bool const finish_on_open = p.request.finish_write();
    // Open appendable objects populate `PersistedState()` with an `Object`
    // without `finalize_time`; only short-circuit when finalized.
    return WrapWriter(
        "WriteObject", "AsyncClient::ResumeAppendableObjectUpload",
        "google.storage.v2.Storage/BidiWriteObject",
        FinalizedCheck::kOnFinalizeTime, initial_bytes, finish_on_open,
        [&] { return impl_->ResumeAppendableObjectUpload(std::move(p)); });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartUnbufferedUpload(UploadParams p) override {
    return WrapWriter("WriteObject", "AsyncClient::StartUnbufferedUpload",
                      "google.storage.v2.Storage/BidiWriteObject",
                      FinalizedCheck::kNever, /*initial_bytes=*/0,
                      /*finish_on_open=*/false, [&] {
                        return impl_->StartUnbufferedUpload(std::move(p));
                      });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartBufferedUpload(UploadParams p) override {
    return WrapWriter("WriteObject", "AsyncClient::StartBufferedUpload",
                      "google.storage.v2.Storage/BidiWriteObject",
                      FinalizedCheck::kNever, /*initial_bytes=*/0,
                      /*finish_on_open=*/false,
                      [&] { return impl_->StartBufferedUpload(std::move(p)); });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeUnbufferedUpload(ResumeUploadParams p) override {
    return WrapWriter("WriteObject", "AsyncClient::ResumeUnbufferedUpload",
                      "google.storage.v2.Storage/BidiWriteObject",
                      FinalizedCheck::kOnObject, /*initial_bytes=*/0,
                      /*finish_on_open=*/false, [&] {
                        return impl_->ResumeUnbufferedUpload(std::move(p));
                      });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeBufferedUpload(ResumeUploadParams p) override {
    return WrapWriter("WriteObject", "AsyncClient::ResumeBufferedUpload",
                      "google.storage.v2.Storage/BidiWriteObject",
                      FinalizedCheck::kOnObject, /*initial_bytes=*/0,
                      /*finish_on_open=*/false, [&] {
                        return impl_->ResumeBufferedUpload(std::move(p));
                      });
  }

  future<StatusOr<google::storage::v2::Object>> ComposeObject(
      ComposeObjectParams p) override {
    return WrapUnary<StatusOr<google::storage::v2::Object>>(
        metrics_, "ComposeObject", "AsyncClient::ComposeObject",
        "google.storage.v2.Storage/ComposeObject",
        [&] { return impl_->ComposeObject(std::move(p)); });
  }

  future<Status> DeleteObject(DeleteObjectParams p) override {
    return WrapUnary<Status>(metrics_, "DeleteObject",
                             "AsyncClient::DeleteObject",
                             "google.storage.v2.Storage/DeleteObject",
                             [&] { return impl_->DeleteObject(std::move(p)); });
  }

  std::shared_ptr<storage::AsyncRewriterConnection> RewriteObject(
      RewriteObjectParams p) override {
    if (!metrics_) return impl_->RewriteObject(std::move(p));
    std::string client_method = p.request.rewrite_token().empty()
                                    ? "AsyncClient::StartRewrite"
                                    : "AsyncClient::ResumeRewrite";
    std::shared_ptr<OperationMetrics> metrics = metrics_;
    std::shared_ptr<storage::AsyncRewriterConnection> rewriter =
        impl_->RewriteObject(std::move(p));
    if (!rewriter) return rewriter;
    return std::make_shared<MetricsRewriterConnection>(
        std::move(rewriter), std::move(metrics), std::move(client_method));
  }

 private:
  enum class FinalizedCheck { kNever, kOnObject, kOnFinalizeTime };

  static bool IsAlreadyFinalized(storage::AsyncWriterConnection const& writer,
                                 FinalizedCheck check, bool finish_on_open) {
    if (finish_on_open) return true;
    if (check == FinalizedCheck::kNever) return false;
    std::variant<std::int64_t, google::storage::v2::Object> const persisted =
        writer.PersistedState();
    auto const* object = std::get_if<google::storage::v2::Object>(&persisted);
    if (object == nullptr) return false;
    return check == FinalizedCheck::kOnObject || object->has_finalize_time();
  }

  template <typename Fn>
  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> WrapWriter(
      std::string operation, std::string client_method, std::string rpc_method,
      FinalizedCheck finalized_check, std::uint64_t initial_bytes,
      bool finish_on_open, Fn&& start_fn) const {
    auto state = std::make_shared<AsyncWriterMetricsState>(
        metrics_, payload_metrics_, std::move(operation),
        std::move(client_method), std::move(rpc_method));
    return std::forward<Fn>(start_fn)().then(
        [state = std::move(state), finalized_check, initial_bytes,
         finish_on_open](
            future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
                f) mutable {
          std::shared_ptr<AsyncWriterMetricsState> local_state =
              std::move(state);
          StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> result =
              f.get();
          if (!result) {
            local_state->Finish(result.status());
            return result;
          }
          if (!*result) {
            local_state->FinishTerminal(Status{}, initial_bytes);
            return result;
          }
          if (IsAlreadyFinalized(**result, finalized_check, finish_on_open)) {
            local_state->FinishTerminal(Status{}, initial_bytes);
            return result;
          }
          if (initial_bytes > 0) local_state->AddBytes(initial_bytes);
          return make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
              std::make_unique<AsyncMetricsWriterConnection>(
                  *std::move(result), std::move(local_state))));
        });
  }

  std::shared_ptr<storage::AsyncConnection> impl_;
  std::shared_ptr<OperationMetrics> metrics_;
  std::shared_ptr<PayloadMetrics> payload_metrics_;
};

}  // namespace

std::shared_ptr<storage::AsyncConnection> MakeMetricsAsyncConnection(
    std::shared_ptr<storage::AsyncConnection> impl,
    std::shared_ptr<OperationMetrics> metrics) {
  return MakeMetricsAsyncConnection(std::move(impl), std::move(metrics),
                                    nullptr);
}

std::shared_ptr<storage::AsyncConnection> MakeMetricsAsyncConnection(
    std::shared_ptr<storage::AsyncConnection> impl,
    std::shared_ptr<OperationMetrics> metrics,
    std::shared_ptr<PayloadMetrics> payload_metrics) {
  if (!impl) return nullptr;
  if (!metrics && !payload_metrics) return impl;
  return std::make_shared<AsyncMetricsConnection>(
      std::move(impl), std::move(metrics), std::move(payload_metrics));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

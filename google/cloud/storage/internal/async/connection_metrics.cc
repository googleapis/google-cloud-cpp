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
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/rpc_metadata.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/storage/v2/storage.pb.h"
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
    FinishTerminal(Status(StatusCode::kCancelled, "operation abandoned"), 0);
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
    if (finished_) return;
    bytes_written_ += bytes;
  }

  void Finish(Status const& status) {
    FinishImpl(status, 0, /*is_terminal=*/false);
  }

  void FinishTerminal(Status const& status, std::uint64_t bytes_on_ok) {
    FinishImpl(status, bytes_on_ok, /*is_terminal=*/true);
  }

 private:
  void FinishImpl(Status const& status, std::uint64_t bytes_on_ok,
                  bool is_terminal) {
    std::uint64_t bytes = 0;
    {
      std::lock_guard<std::mutex> const lk(mu_);
      if (finished_ || (!is_terminal && terminal_in_flight_)) return;
      finished_ = true;
      if (status.ok()) bytes_written_ += bytes_on_ok;
      bytes = bytes_written_;
    }
    op_state_.RecordOnce(status);
    if (payload_metrics_ && (status.ok() || bytes > 0)) {
      payload_metrics_->RecordRequestBodySize(
          {op_state_.operation(), op_state_.client_method()}, bytes,
          op_state_.context());
    }
  }

  AsyncOperationState op_state_;
  std::shared_ptr<PayloadMetrics> payload_metrics_;
  std::mutex mu_;
  std::uint64_t bytes_written_ = 0;
  bool terminal_in_flight_ = false;
  bool finished_ = false;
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
    std::shared_ptr<AsyncWriterMetricsState> state = state_;
    std::uint64_t const size = payload.size();
    return impl_->Write(std::move(payload))
        .then([state = std::move(state), size](future<Status> f) mutable {
          std::shared_ptr<AsyncWriterMetricsState> local_state =
              std::move(state);
          Status status = f.get();
          if (status.ok()) {
            local_state->AddBytes(size);
          } else {
            local_state->Finish(status);
          }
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
    std::shared_ptr<AsyncWriterMetricsState> state = state_;
    std::uint64_t const size = payload.size();
    return impl_->Flush(std::move(payload))
        .then([state = std::move(state), size](future<Status> f) mutable {
          std::shared_ptr<AsyncWriterMetricsState> local_state =
              std::move(state);
          Status status = f.get();
          if (status.ok()) {
            local_state->AddBytes(size);
          } else {
            local_state->Finish(status);
          }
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
    return WrapUnary<StatusOr<google::storage::v2::Bucket>>(
        "GetBucket", "AsyncClient::GetBucket",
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

  // Remaining streaming handle wrappers (`Open`, `ReadObject`, appendable
  // uploads, and `RewriteObject`) are forwarded unchanged here.
  future<StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>> Open(
      OpenParams p) override {
    return impl_->Open(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>> ReadObject(
      ReadObjectParams p) override {
    return impl_->ReadObject(std::move(p));
  }

  future<StatusOr<storage::ReadPayload>> ReadObjectRange(
      ReadObjectParams p) override {
    return WrapUnary<StatusOr<storage::ReadPayload>>(
        "ReadObject", "AsyncClient::ReadObjectRange",
        "google.storage.v2.Storage/ReadObject",
        [&] { return impl_->ReadObjectRange(std::move(p)); });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartAppendableObjectUpload(AppendableUploadParams p) override {
    return impl_->StartAppendableObjectUpload(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeAppendableObjectUpload(AppendableUploadParams p) override {
    return impl_->ResumeAppendableObjectUpload(std::move(p));
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartUnbufferedUpload(UploadParams p) override {
    return WrapWriter("WriteObject", "AsyncClient::StartUnbufferedUpload",
                      "google.storage.v2.Storage/BidiWriteObject",
                      /*check_already_finalized=*/false, [&] {
                        return impl_->StartUnbufferedUpload(std::move(p));
                      });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  StartBufferedUpload(UploadParams p) override {
    return WrapWriter("WriteObject", "AsyncClient::StartBufferedUpload",
                      "google.storage.v2.Storage/BidiWriteObject",
                      /*check_already_finalized=*/false,
                      [&] { return impl_->StartBufferedUpload(std::move(p)); });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeUnbufferedUpload(ResumeUploadParams p) override {
    return WrapWriter("WriteObject", "AsyncClient::ResumeUnbufferedUpload",
                      "google.storage.v2.Storage/BidiWriteObject",
                      /*check_already_finalized=*/true, [&] {
                        return impl_->ResumeUnbufferedUpload(std::move(p));
                      });
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
  ResumeBufferedUpload(ResumeUploadParams p) override {
    return WrapWriter("WriteObject", "AsyncClient::ResumeBufferedUpload",
                      "google.storage.v2.Storage/BidiWriteObject",
                      /*check_already_finalized=*/true, [&] {
                        return impl_->ResumeBufferedUpload(std::move(p));
                      });
  }

  future<StatusOr<google::storage::v2::Object>> ComposeObject(
      ComposeObjectParams p) override {
    return WrapUnary<StatusOr<google::storage::v2::Object>>(
        "ComposeObject", "AsyncClient::ComposeObject",
        "google.storage.v2.Storage/ComposeObject",
        [&] { return impl_->ComposeObject(std::move(p)); });
  }

  future<Status> DeleteObject(DeleteObjectParams p) override {
    return WrapUnary<Status>("DeleteObject", "AsyncClient::DeleteObject",
                             "google.storage.v2.Storage/DeleteObject",
                             [&] { return impl_->DeleteObject(std::move(p)); });
  }

  std::shared_ptr<storage::AsyncRewriterConnection> RewriteObject(
      RewriteObjectParams p) override {
    return impl_->RewriteObject(std::move(p));
  }

 private:
  template <typename Result, typename Fn>
  future<Result> WrapUnary(std::string operation, std::string client_method,
                           std::string rpc_method, Fn&& start_fn) const {
    if (!metrics_) return std::forward<Fn>(start_fn)();
    std::shared_ptr<AsyncOperationState> state =
        std::make_shared<AsyncOperationState>(metrics_, std::move(operation),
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

  template <typename Fn>
  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> WrapWriter(
      std::string operation, std::string client_method, std::string rpc_method,
      bool check_already_finalized, Fn&& start_fn) const {
    auto state = std::make_shared<AsyncWriterMetricsState>(
        metrics_, payload_metrics_, std::move(operation),
        std::move(client_method), std::move(rpc_method));
    return std::forward<Fn>(start_fn)().then(
        [state = std::move(state), check_already_finalized](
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
            local_state->Finish(Status{});
            return result;
          }
          if (check_already_finalized &&
              std::holds_alternative<google::storage::v2::Object>(
                  (*result)->PersistedState())) {
            local_state->Finish(Status{});
            return result;
          }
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
  if (!metrics && !payload_metrics) return impl;
  return std::make_shared<AsyncMetricsConnection>(
      std::move(impl), std::move(metrics), std::move(payload_metrics));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

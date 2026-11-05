// Copyright 2023 Google LLC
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

#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/storage/internal/async/writer_connection_impl.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/hashing_options.h"
#include "google/cloud/storage/internal/async/handle_redirect_error.h"
#include "google/cloud/storage/internal/async/mutex.h"
#include "google/cloud/storage/internal/async/partial_upload.h"
#include "google/cloud/storage/internal/async/write_payload_impl.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/grpc/object_metadata_parser.h"
#include "google/cloud/storage/internal/grpc/object_request_parser.h"
#include "google/cloud/internal/make_status.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/cord.h"
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

auto HandleFinishAfterError(std::string msg) {
  return [m = std::move(msg)](future<Status> f) {
    auto status = f.get();
    if (!status.ok()) return status;
    // A `Write()` or `Read()` operation unexpectedly returned `ok == false`.
    // The `Finish()` call should return the detailed error, but returned
    // "success". This is some kind of internal error in the client library,
    // gRPC, or the service.
    return internal::InternalError(std::move(m), GCP_ERROR_INFO());
  };
}

auto HandleFinishAfterError(Status s) {
  return [s = std::move(s)](future<Status>) mutable { return std::move(s); };
}

google::storage::v2::BidiWriteObjectRequest PrepareRequest(
    google::storage::v2::BidiWriteObjectRequest request) {
  request.clear_object_checksums();
  request.set_state_lookup(false);
  request.set_flush(false);
  request.set_finish_write(false);
  return request;
}

}  // namespace

class AsyncWriterConnectionImpl::State
    : public std::enable_shared_from_this<AsyncWriterConnectionImpl::State> {
 public:
  State(google::cloud::internal::ImmutableOptions options,
        google::storage::v2::BidiWriteObjectRequest request,
        std::unique_ptr<StreamingRpc> impl,
        std::shared_ptr<storage::internal::HashFunction> hash_function,
        PersistedStateType persisted_state, std::int64_t offset,
        bool first_request)
      : options_(std::move(options)),
        impl_(std::move(impl)),
        request_(PrepareRequest(std::move(request))),
        hash_function_(std::move(hash_function)),
        persisted_state_(std::move(persisted_state)),
        offset_(offset),
        first_request_(first_request) {}

  void Shutdown() {
    // Cancel the streaming RPC before setting `shutdown_` so `Cancel()` always
    // happens-before `Finish()` (even if an in-flight callback sees
    // `shutdown_` immediately after we release `mu_`).
    impl_->Cancel();

    UniqueLock lk(mu_);
    shutdown_ = true;
    // It is safe to call Finish() only when no `Write()`, `Finalize()`,
    // `Flush()`, or `Close()` operation is currently in flight. If an
    // operation is still in flight, its completion handler will call
    // `Finish()` once `in_flight_` reaches 0.
    bool const call_finish = in_flight_ == 0 && ClaimFinishLocked();
    lk.unlock();
    if (call_finish) (void)Finish();
  }

  void Cancel() { impl_->Cancel(); }

  std::string UploadId() const { return request_.upload_id(); }

  std::optional<google::storage::v2::BidiWriteHandle> WriteHandle() const {
    MutexLock lk(mu_);
    return latest_write_handle_;
  }

  PersistedStateType PersistedState() const {
    MutexLock lk(mu_);
    return persisted_state_;
  }

  future<Status> Write(storage::WritePayload const& payload) {
    StatusOr<google::storage::v2::BidiWriteObjectRequest> request =
        TryStartOperation("Write");
    if (!request) return make_ready_future(std::move(request).status());

    absl::Cord p = WritePayloadImpl::GetImpl(payload);
    std::size_t const size = p.size();
    std::shared_ptr<PartialUpload> coro =
        PartialUpload::Call(impl_, hash_function_, *std::move(request),
                            std::move(p), PartialUpload::kNone);

    return coro->Start().then([coro, size, self = shared_from_this()](
                                  future<StatusOr<bool>> f) mutable {
      coro.reset();  // breaks the cycle between the completion queue and coro
      return self->OnPartialUpload(size, f.get());
    });
  }

  future<StatusOr<google::storage::v2::Object>> Finalize(
      storage::WritePayload const& payload) {
    StatusOr<google::storage::v2::BidiWriteObjectRequest> request =
        TryStartOperation("Finalize");
    if (!request) {
      return make_ready_future(
          StatusOr<google::storage::v2::Object>(std::move(request).status()));
    }

    absl::Cord p = WritePayloadImpl::GetImpl(payload);
    std::size_t const size = p.size();
    bool const is_append = request_.has_append_object_spec() ||
                           request_.write_object_spec().appendable();
    Options const& current_options = google::cloud::internal::CurrentOptions();

    // Default to letting the internal hash function compute and send the
    // checksum on the final chunk.
    PartialUpload::LastMessageAction action =
        PartialUpload::kFinalizeWithChecksum;
    std::optional<google::storage::v2::ObjectChecksums> object_checksums;

    if (is_append) {
      // For appendable uploads, the internal hash function only sees the chunks
      // uploaded in this stream, not the full object. We use `kFinalize` to
      // avoid sending this partial hash, which would otherwise fail validation.
      Options merged = google::cloud::internal::MergeOptions(
          current_options, options_ ? *options_ : google::cloud::Options{});
      if (merged.has<google::cloud::storage::UseCrc32cValueOption>()) {
        object_checksums.emplace().set_crc32c(
            merged.get<google::cloud::storage::UseCrc32cValueOption>());
      }
      action = PartialUpload::kFinalize;
    } else {
      bool const has_crc32c =
          current_options.has<google::cloud::storage::UseCrc32cValueOption>();
      bool const has_md5 =
          current_options.has<google::cloud::storage::UseMD5ValueOption>();
      if (has_crc32c || has_md5) {
        // If the user specified a manual expected checksum dynamically at
        // Finalize() via current_options, pass it to `PartialUpload` and use
        // `kFinalize` so the internal hash function doesn't overwrite it with
        // its own computed hash, and so it is sent only on the final chunk.
        google::storage::v2::ObjectChecksums& checksums =
            object_checksums.emplace();
        if (has_crc32c) {
          checksums.set_crc32c(
              current_options
                  .get<google::cloud::storage::UseCrc32cValueOption>());
        }
        if (has_md5) {
          checksums.set_md5_hash(
              current_options.get<google::cloud::storage::UseMD5ValueOption>());
        }
        action = PartialUpload::kFinalize;
      }
    }

    std::shared_ptr<PartialUpload> coro =
        PartialUpload::Call(impl_, hash_function_, *std::move(request),
                            std::move(p), action, std::move(object_checksums));
    return coro->Start().then([coro, size, self = shared_from_this()](
                                  future<StatusOr<bool>> f) mutable {
      coro.reset();  // breaks the cycle between the completion queue and coro
      return self->OnFinalUpload(size, f.get());
    });
  }

  future<Status> Flush(storage::WritePayload const& payload) {
    StatusOr<google::storage::v2::BidiWriteObjectRequest> request =
        TryStartOperation("Flush");
    if (!request) return make_ready_future(std::move(request).status());

    absl::Cord p = WritePayloadImpl::GetImpl(payload);
    std::size_t const size = p.size();
    std::shared_ptr<PartialUpload> coro =
        PartialUpload::Call(impl_, hash_function_, *std::move(request),
                            std::move(p), PartialUpload::kFlush);

    return coro->Start().then([coro, size, self = shared_from_this()](
                                  future<StatusOr<bool>> f) mutable {
      coro.reset();  // breaks the cycle between the completion queue and coro
      return self->OnFlush(size, f.get());
    });
  }

  future<Status> Close(storage::WritePayload const& payload) {
    StatusOr<google::storage::v2::BidiWriteObjectRequest> request =
        TryStartOperation("Close");
    if (!request) return make_ready_future(std::move(request).status());

    absl::Cord p = WritePayloadImpl::GetImpl(payload);
    std::size_t const size = p.size();
    std::shared_ptr<PartialUpload> coro =
        PartialUpload::Call(impl_, hash_function_, *std::move(request),
                            std::move(p), PartialUpload::kFlushAndClose);

    return coro->Start().then([coro, size, self = shared_from_this()](
                                  future<StatusOr<bool>> f) mutable {
      coro.reset();  // breaks the cycle between the completion queue and coro
      return self->OnClose(size, f.get());
    });
  }

  future<StatusOr<std::int64_t>> Query() {
    MutexLock lk(mu_);
    if (auto* size = std::get_if<std::int64_t>(&persisted_state_)) {
      return make_ready_future(make_status_or(*size));
    }
    if (auto* meta =
            std::get_if<google::storage::v2::Object>(&persisted_state_)) {
      return make_ready_future(
          make_status_or(static_cast<std::int64_t>(meta->size())));
    }
    return make_ready_future(make_status_or(static_cast<std::int64_t>(0)));
  }

  RpcMetadata GetRequestMetadata() { return impl_->GetRequestMetadata(); }

 private:
  // Every completion path of `Finalize()`, `Close()`, or a failing operation
  // decrements `in_flight_` from 1 to 0 and sets `finish_called_ = true` under
  // the same `mu_` lock acquisition (`FinishAndCompleteOp()` /
  // `CompleteOpLocked()`). Checking `finish_called_` and `in_flight_ > 0`
  // before `MakeRequestLocked()` mutates `first_request_` enforces both
  // single-in-flight and post-terminal preconditions with no gap between them.
  StatusOr<google::storage::v2::BidiWriteObjectRequest> TryStartOperation(
      std::string_view op) {
    std::string_view reason;
    {
      MutexLock lk(mu_);
      if (finish_called_) {
        reason = "cannot be called on a finished stream";
      } else if (in_flight_ > 0) {
        reason = "cannot be called while another operation is in flight";
      } else {
        google::storage::v2::BidiWriteObjectRequest request =
            MakeRequestLocked();
        ++in_flight_;
        return request;
      }
    }
    return internal::FailedPreconditionError(
        std::string(op) + "() " + std::string(reason), GCP_ERROR_INFO());
  }

  bool UpdateFromResponseLocked(
      google::storage::v2::BidiWriteObjectResponse response)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    if (response.has_write_handle()) {
      latest_write_handle_ = std::move(*response.mutable_write_handle());
    }
    bool has_state = false;
    if (response.has_persisted_size()) {
      persisted_state_ = response.persisted_size();
      has_state = true;
    }
    if (response.has_resource()) {
      persisted_state_ = std::move(*response.mutable_resource());
      has_state = true;
    }
    return has_state;
  }

  google::storage::v2::BidiWriteObjectRequest MakeRequestLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    google::storage::v2::BidiWriteObjectRequest request = request_;
    if (first_request_) {
      first_request_ = false;
      if (latest_write_handle_.has_value() &&
          request.has_append_object_spec()) {
        *request.mutable_append_object_spec()->mutable_write_handle() =
            *latest_write_handle_;
      }
    } else {
      request.clear_upload_id();
      request.clear_write_object_spec();
      request.clear_append_object_spec();
    }
    request.set_write_offset(offset_);
    return request;
  }

  future<Status> OnPartialUpload(std::size_t upload_size,
                                 StatusOr<bool> success) {
    if (!success) {
      return FinishAndCompleteOp().then(
          HandleFinishAfterError(std::move(success).status()));
    }
    if (!*success) {
      return FinishAndCompleteOp().then(HandleFinishAfterError(
          "Expected Finish() error after non-ok Write()"));
    }
    UniqueLock lk(mu_);
    offset_ += upload_size;
    bool const call_finish = CompleteOpLocked();
    lk.unlock();
    if (call_finish) (void)Finish();
    return make_ready_future(Status{});
  }

  future<Status> OnFlush(std::size_t upload_size, StatusOr<bool> success) {
    if (!success) {
      return FinishAndCompleteOp().then(
          HandleFinishAfterError(std::move(success).status()));
    }
    if (!*success) {
      return FinishAndCompleteOp().then(HandleFinishAfterError(
          "Expected Finish() error after non-ok Write()"));
    }
    if (std::optional<future<Status>> f =
            AdvanceOffsetOrFinishOnShutdown(upload_size)) {
      return std::move(*f);
    }

    // The service answers a `state_lookup` with one response carrying the
    // persisted size (or the object resource), possibly preceded by responses
    // that only refresh the write handle. The persisted size "might lag behind
    // the number of bytes written by the client" (`BidiWriteObjectRequest` in
    // `google/storage/v2/storage.proto`), e.g., regular buckets only persist
    // 256 KiB multiples until the upload is finalized. The service sends no
    // further response, so waiting for a size that covers `offset_` would block
    // until the stream is cancelled.
    struct ConsumeLoop {
      std::shared_ptr<State> self;

      future<Status> operator()(
          future<std::optional<google::storage::v2::BidiWriteObjectResponse>>
              f) {
        std::optional<google::storage::v2::BidiWriteObjectResponse> response =
            std::move(f).get();
        if (!response.has_value()) {
          return self->FinishAndCompleteOp().then(HandleFinishAfterError(
              "Expected error in Finish() after non-ok Read()"));
        }
        UniqueLock lk(self->mu_);
        if (self->UpdateFromResponseLocked(std::move(*response))) {
          bool const call_finish = self->CompleteOpLocked();
          lk.unlock();
          if (call_finish) (void)self->Finish();
          return make_ready_future(Status{});
        }
        if (self->shutdown_) {
          bool const call_finish = self->CompleteOpLocked();
          lk.unlock();
          return self->FinishOnShutdown(call_finish);
        }
        lk.unlock();
        std::shared_ptr<StreamingRpc> impl = self->impl_;
        return impl->Read().then(std::move(*this));
      }
    };
    return impl_->Read().then(ConsumeLoop{shared_from_this()});
  }

  future<Status> OnClose(std::size_t upload_size, StatusOr<bool> success) {
    if (!success) {
      return FinishAndCompleteOp().then(
          HandleFinishAfterError(std::move(success).status()));
    }
    if (!*success) {
      return FinishAndCompleteOp().then(HandleFinishAfterError(
          "Expected Finish() error after non-ok Write()"));
    }
    if (std::optional<future<Status>> f =
            AdvanceOffsetOrFinishOnShutdown(upload_size)) {
      return std::move(*f);
    }

    struct ConsumeLoop {
      std::shared_ptr<State> self;

      future<void> operator()(
          future<std::optional<google::storage::v2::BidiWriteObjectResponse>>
              f) {
        std::optional<google::storage::v2::BidiWriteObjectResponse> response =
            std::move(f).get();
        if (!response.has_value()) return make_ready_future();
        {
          MutexLock lk(self->mu_);
          (void)self->UpdateFromResponseLocked(std::move(*response));
        }
        std::shared_ptr<StreamingRpc> impl = self->impl_;
        return impl->Read().then(std::move(*this));
      }
    };

    return impl_->Read()
        .then(ConsumeLoop{shared_from_this()})
        .then([self = shared_from_this()](future<void> f) {
          f.get();
          return self->FinishAndCompleteOp();
        });
  }

  future<StatusOr<google::storage::v2::Object>> OnFinalUpload(
      std::size_t upload_size, StatusOr<bool> success) {
    auto transform = [](future<Status> f) {
      return StatusOr<google::storage::v2::Object>(f.get());
    };
    if (!success) {
      return FinishAndCompleteOp()
          .then(HandleFinishAfterError(std::move(success).status()))
          .then(transform);
    }
    if (!*success) {
      return FinishAndCompleteOp()
          .then(HandleFinishAfterError(
              "Expected error in Finish() after non-ok Write()"))
          .then(transform);
    }
    if (std::optional<future<Status>> f =
            AdvanceOffsetOrFinishOnShutdown(upload_size)) {
      return std::move(*f).then(transform);
    }

    struct ConsumeLoop {
      std::shared_ptr<State> self;

      future<void> operator()(
          future<std::optional<google::storage::v2::BidiWriteObjectResponse>>
              f) {
        std::optional<google::storage::v2::BidiWriteObjectResponse> response =
            std::move(f).get();
        if (!response.has_value()) return make_ready_future();
        {
          MutexLock lk(self->mu_);
          (void)self->UpdateFromResponseLocked(std::move(*response));
        }
        std::shared_ptr<StreamingRpc> impl = self->impl_;
        return impl->Read().then(std::move(*this));
      }
    };

    return impl_->Read()
        .then(ConsumeLoop{shared_from_this()})
        .then([self = shared_from_this()](future<void> f) {
          std::move(f).get();
          return self->FinishAndCompleteOp().then(
              [self](
                  future<Status> f2) -> StatusOr<google::storage::v2::Object> {
                Status status = f2.get();
                if (!status.ok()) return status;
                MutexLock lk(self->mu_);
                if (!std::holds_alternative<google::storage::v2::Object>(
                        self->persisted_state_)) {
                  return internal::InternalError(
                      "no object metadata returned after finalizing upload",
                      GCP_ERROR_INFO());
                }
                return std::get<google::storage::v2::Object>(
                    self->persisted_state_);
              });
        });
  }

  std::optional<future<Status>> AdvanceOffsetOrFinishOnShutdown(
      std::size_t upload_size) {
    UniqueLock lk(mu_);
    offset_ += upload_size;
    if (!shutdown_) return std::nullopt;
    bool const call_finish = CompleteOpLocked();
    lk.unlock();
    return FinishOnShutdown(call_finish);
  }

  bool ClaimFinishLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return !std::exchange(finish_called_, true);
  }

  bool CompleteOpLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    --in_flight_;
    return shutdown_ && in_flight_ == 0 && ClaimFinishLocked();
  }

  future<Status> FinishOnShutdown(bool call_finish) ABSL_LOCKS_EXCLUDED(mu_) {
    if (!call_finish) {
      return make_ready_future(
          internal::CancelledError("already finished", GCP_ERROR_INFO()));
    }
    return Finish().then([](future<Status> f) {
      Status status = f.get();
      if (!status.ok()) return status;
      // The writer was destroyed before the operation could read its
      // response, so never report OK (and avoid constructing
      // StatusOr<Object>(Status{}) on the Finalize() path).
      return internal::CancelledError("writer destroyed", GCP_ERROR_INFO());
    });
  }

  future<Status> FinishAndCompleteOp() {
    UniqueLock lk(mu_);
    --in_flight_;
    bool const call_finish = ClaimFinishLocked();
    lk.unlock();
    if (!call_finish) {
      return make_ready_future(
          internal::CancelledError("already finished", GCP_ERROR_INFO()));
    }
    return Finish();
  }

  future<Status> Finish() ABSL_LOCKS_EXCLUDED(mu_) {
    // Extend the lifetime of `*this` (and therefore `impl_`) until
    // `impl_->Finish()` completes.
    return impl_->Finish().then(
        [self = shared_from_this()](future<Status> f) mutable {
          // Break any ownership cycle between the completion queue and this
          // callback.
          self.reset();
          return f.get();
        });
  }

  google::cloud::internal::ImmutableOptions const options_;
  std::shared_ptr<StreamingRpc> const impl_;
  google::storage::v2::BidiWriteObjectRequest const request_;
  std::shared_ptr<storage::internal::HashFunction> const hash_function_;
  PersistedStateType persisted_state_ ABSL_GUARDED_BY(mu_);
  std::int64_t offset_ ABSL_GUARDED_BY(mu_) = 0;
  bool first_request_ ABSL_GUARDED_BY(mu_);

  // `Finish()` must be called exactly once. If it has not been called by the
  // time the destructor is reached, then `Shutdown()` (or the last in-flight
  // operation to complete after `Shutdown()`) will arrange for a call.
  bool finish_called_ ABSL_GUARDED_BY(mu_) = false;
  bool shutdown_ ABSL_GUARDED_BY(mu_) = false;
  // The number of `Write()`, `Finalize()`, `Flush()`, or `Close()` operations
  // in flight. The `AsyncWriterConnection` contract allows at most one such
  // operation at a time, so this is always 0 or 1.
  std::size_t in_flight_ ABSL_GUARDED_BY(mu_) = 0;

  // Track the latest write handle seen in responses.
  std::optional<google::storage::v2::BidiWriteHandle> latest_write_handle_
      ABSL_GUARDED_BY(mu_);

  mutable Mutex mu_;
};

AsyncWriterConnectionImpl::AsyncWriterConnectionImpl(
    google::cloud::internal::ImmutableOptions options,
    google::storage::v2::BidiWriteObjectRequest request,
    std::unique_ptr<StreamingRpc> impl,
    std::shared_ptr<storage::internal::HashFunction> hash_function,
    std::int64_t persisted_size, bool first_request)
    : AsyncWriterConnectionImpl(std::move(options), std::move(request),
                                std::move(impl), std::move(hash_function),
                                PersistedStateType(persisted_size),
                                /*offset=*/persisted_size, first_request) {}

AsyncWriterConnectionImpl::AsyncWriterConnectionImpl(
    google::cloud::internal::ImmutableOptions options,
    google::storage::v2::BidiWriteObjectRequest request,
    std::unique_ptr<StreamingRpc> impl,
    std::shared_ptr<storage::internal::HashFunction> hash_function,
    google::storage::v2::Object metadata, bool first_request)
    : AsyncWriterConnectionImpl(std::move(options), std::move(request),
                                std::move(impl), std::move(hash_function),
                                PersistedStateType(metadata),
                                /*offset=*/metadata.size(), first_request) {}

AsyncWriterConnectionImpl::AsyncWriterConnectionImpl(
    google::cloud::internal::ImmutableOptions options,
    google::storage::v2::BidiWriteObjectRequest request,
    std::unique_ptr<StreamingRpc> impl,
    std::shared_ptr<storage::internal::HashFunction> hash_function,
    PersistedStateType persisted_state, std::int64_t offset, bool first_request)
    : state_(std::make_shared<State>(std::move(options), std::move(request),
                                     std::move(impl), std::move(hash_function),
                                     std::move(persisted_state), offset,
                                     first_request)) {}

AsyncWriterConnectionImpl::~AsyncWriterConnectionImpl() { state_->Shutdown(); }

void AsyncWriterConnectionImpl::Cancel() { state_->Cancel(); }

std::string AsyncWriterConnectionImpl::UploadId() const {
  return state_->UploadId();
}

std::optional<google::storage::v2::BidiWriteHandle>
AsyncWriterConnectionImpl::WriteHandle() const {
  return state_->WriteHandle();
}

std::variant<std::int64_t, google::storage::v2::Object>
AsyncWriterConnectionImpl::PersistedState() const {
  return state_->PersistedState();
}

future<Status> AsyncWriterConnectionImpl::Write(storage::WritePayload payload) {
  return state_->Write(payload);
}

future<StatusOr<google::storage::v2::Object>>
AsyncWriterConnectionImpl::Finalize(storage::WritePayload payload) {
  return state_->Finalize(payload);
}

future<Status> AsyncWriterConnectionImpl::Flush(storage::WritePayload payload) {
  return state_->Flush(payload);
}

future<Status> AsyncWriterConnectionImpl::Close(storage::WritePayload payload) {
  return state_->Close(payload);
}

future<StatusOr<std::int64_t>> AsyncWriterConnectionImpl::Query() {
  return state_->Query();
}

RpcMetadata AsyncWriterConnectionImpl::GetRequestMetadata() {
  return state_->GetRequestMetadata();
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

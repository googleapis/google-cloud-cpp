// Copyright 2024 Google LLC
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

#include "google/cloud/storage/internal/async/reader_connection_resume.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/internal/async/mutex.h"
#include "google/cloud/storage/internal/async/read_payload_impl.h"
#include "google/cloud/storage/internal/retry_logging.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/log.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/str_cat.h"
#include <memory>
#include <string>
#include <utility>
#include <variant>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

using ::google::cloud::storage::AsyncReaderConnection;
using ::google::cloud::storage::ResumePolicy;
using ReadResponse =
    google::cloud::storage::AsyncReaderConnection::ReadResponse;

class AsyncReaderConnectionResume::State
    : public std::enable_shared_from_this<State> {
 public:
  State(std::unique_ptr<ResumePolicy> resume_policy,
        std::shared_ptr<storage::internal::HashFunction> hash,
        std::unique_ptr<storage::internal::HashValidator> validator,
        AsyncReaderConnectionFactory reader_factory,
        std::optional<std::int64_t> requested_length, std::string bucket_name,
        std::string object_name)
      : resume_policy_(std::move(resume_policy)),
        hash_function_(std::move(hash)),
        hash_validator_(std::move(validator)),
        reader_factory_(std::move(reader_factory)),
        requested_length_(requested_length),
        bucket_name_(std::move(bucket_name)),
        object_name_(std::move(object_name)) {}

  void Cancel();
  future<ReadResponse> Read();
  RpcMetadata GetRequestMetadata();

 private:
  future<ReadResponse> ReadFromImpl(
      std::shared_ptr<AsyncReaderConnection> const& impl);
  future<ReadResponse> OnRead(ReadResponse r);
  future<ReadResponse> Reconnect();
  future<ReadResponse> OnResume(
      StatusOr<std::unique_ptr<AsyncReaderConnection>> connection);
  void TrackPendingOpen(std::int64_t id, future<void> open);
  void CancelPendingOpen();
  std::shared_ptr<AsyncReaderConnection> CurrentImpl();
  std::optional<std::int64_t> ClaimOverrunLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void LogOverrun(std::optional<std::int64_t> overrun) const;

  // Accessed only on the serialized `Read()`/`OnRead()` chain (never from
  // `Cancel()` or `GetRequestMetadata()`), with `mu_` released so a custom
  // policy can call back without deadlocking.
  std::unique_ptr<ResumePolicy> resume_policy_;
  std::shared_ptr<storage::internal::HashFunction> hash_function_
      ABSL_GUARDED_BY(mu_);
  std::unique_ptr<storage::internal::HashValidator> hash_validator_
      ABSL_GUARDED_BY(mu_);
  AsyncReaderConnectionFactory reader_factory_;
  std::optional<std::int64_t> requested_length_;
  std::string bucket_name_;
  std::string object_name_;
  bool is_transcoded_ ABSL_GUARDED_BY(mu_) = false;
  bool logged_warning_ ABSL_GUARDED_BY(mu_) = false;
  // Consecutive resumes without any data in between, used only for
  // diagnostics. Reset when a payload arrives.
  int resume_count_ ABSL_GUARDED_BY(mu_) = 0;
  std::optional<std::int64_t> object_size_ ABSL_GUARDED_BY(mu_);
  storage::Generation generation_ ABSL_GUARDED_BY(mu_);
  std::int64_t received_bytes_ ABSL_GUARDED_BY(mu_) = 0;
  std::int64_t total_received_bytes_ ABSL_GUARDED_BY(mu_) = 0;
  Mutex mu_;
  // Set by `Cancel()`, after that the download is never resumed.
  bool cancelled_ ABSL_GUARDED_BY(mu_) = false;
  std::shared_ptr<AsyncReaderConnection> impl_ ABSL_GUARDED_BY(mu_);
  // The newest call to `reader_factory_`, so `Cancel()` can stop its retry
  // loop. `open_id_` identifies it.
  std::int64_t open_id_ ABSL_GUARDED_BY(mu_) = 0;
  future<void> pending_open_ ABSL_GUARDED_BY(mu_);
};

AsyncReaderConnectionResume::AsyncReaderConnectionResume(
    std::unique_ptr<ResumePolicy> resume_policy,
    std::shared_ptr<storage::internal::HashFunction> hash,
    std::unique_ptr<storage::internal::HashValidator> validator,
    AsyncReaderConnectionFactory reader_factory,
    std::optional<std::int64_t> requested_length, std::string bucket_name,
    std::string object_name)
    : state_(std::make_shared<State>(
          std::move(resume_policy), std::move(hash), std::move(validator),
          std::move(reader_factory), requested_length, std::move(bucket_name),
          std::move(object_name))) {}

AsyncReaderConnectionResume::~AsyncReaderConnectionResume() = default;

void AsyncReaderConnectionResume::Cancel() { state_->Cancel(); }

future<ReadResponse> AsyncReaderConnectionResume::Read() {
  return state_->Read();
}

RpcMetadata AsyncReaderConnectionResume::GetRequestMetadata() {
  return state_->GetRequestMetadata();
}

void AsyncReaderConnectionResume::State::Cancel() {
  UniqueLock lk(mu_);
  cancelled_ = true;
  std::shared_ptr<AsyncReaderConnection> impl = impl_;
  future<void> open = std::move(pending_open_);
  lk.unlock();
  if (impl) impl->Cancel();
  // Stops the retry loop in `reader_factory_` if a connection is opening.
  if (open.valid()) open.cancel();
}

RpcMetadata AsyncReaderConnectionResume::State::GetRequestMetadata() {
  if (auto impl = CurrentImpl()) return impl->GetRequestMetadata();
  return {};
}

future<ReadResponse> AsyncReaderConnectionResume::State::Read() {
  std::shared_ptr<AsyncReaderConnection> impl = CurrentImpl();
  if (!impl) return Reconnect();
  return ReadFromImpl(impl);
}

future<ReadResponse> AsyncReaderConnectionResume::State::ReadFromImpl(
    std::shared_ptr<AsyncReaderConnection> const& impl) {
  std::shared_ptr<State> self = shared_from_this();
  return impl->Read().then([self = std::move(self)](future<ReadResponse> f) {
    return self->OnRead(f.get());
  });
}

future<ReadResponse> AsyncReaderConnectionResume::State::OnRead(
    ReadResponse r) {
  if (std::holds_alternative<storage::ReadPayload>(r)) {
    resume_policy_->OnStartSuccess();
    MutexLock lk(mu_);
    // Data arrived, so whatever we were recovering from is over. The next
    // failure starts a new count, which is what makes the attempt number in
    // the log describe the current stall rather than the lifetime of the
    // download. `RetryObjectReadSource::Read()` counts the same way.
    resume_count_ = 0;
    auto response = std::get<storage::ReadPayload>(std::move(r));
    hash_validator_->ProcessHashValues(
        ReadPayloadImpl::GetObjectHashes(response).value_or(
            storage::internal::HashValues{}));
    received_bytes_ += response.size();
    total_received_bytes_ += response.size();
    if (response.metadata().has_value()) {
      if (!generation_.has_value()) {
        generation_ = storage::Generation(response.metadata()->generation());
      }
      object_size_ = response.metadata()->size();
      if (response.metadata()->content_encoding() == "gzip") {
        is_transcoded_ = true;
      }
    }
    return make_ready_future(ReadResponse(std::move(response)));
  }
  auto const& status = std::get<Status>(r);
  if (status.ok()) {
    std::optional<std::int64_t> overrun;
    storage::internal::HashValidator::Result result;
    bool transcoded_download = false;
    {
      MutexLock lk(mu_);
      overrun = ClaimOverrunLocked();
      // The download finished. Validate the hash results, if any.
      result = std::move(*hash_validator_).Finish(hash_function_->Finish());
      // GCS decompresses gzipped files on-the-fly (server-side transcoding)
      // if decompression is not explicitly disabled by the user. In this case,
      // the received bytes do not match the server-provided checksums (which
      // are for the compressed object). We only bypass checksum validation if
      // transcoding actually occurred (i.e. the received bytes do not match the
      // compressed object size, or if the size is unknown). If they match, the
      // file was downloaded as compressed, and we must validate the checksums
      // to detect transit corruption.
      transcoded_download = is_transcoded_ &&
                            (!object_size_.has_value() ||
                             (total_received_bytes_ != *object_size_));
    }
    LogOverrun(overrun);
    if (!result.is_mismatch || transcoded_download)
      return make_ready_future(std::move(r));
    return make_ready_future(ReadResponse(internal::InvalidArgumentError(
        absl::StrCat("mismatched checksums detected at the end of the "
                     "download, received={",
                     FormatReceivedHashes(result), "}, computed={",
                     FormatComputedHashes(result), "}"),
        GCP_ERROR_INFO())));
  }
  UniqueLock lk(mu_);
  if (requested_length_.has_value() && *requested_length_ >= 0 &&
      total_received_bytes_ >= *requested_length_) {
    std::optional<std::int64_t> const overrun = ClaimOverrunLocked();
    lk.unlock();
    LogOverrun(overrun);
    return make_ready_future(ReadResponse(Status()));
  }
  // After `Cancel()` an error is expected, and the download is over.
  if (cancelled_) return make_ready_future(std::move(r));
  lk.unlock();
  if (resume_policy_->OnFinish(status) == ResumePolicy::kStop) {
    std::optional<std::int64_t> overrun;
    {
      MutexLock overrun_lk(mu_);
      overrun = ClaimOverrunLocked();
    }
    LogOverrun(overrun);
    return make_ready_future(std::move(r));
  }
  // The resume policy has decided to continue, so this download is being
  // resumed. Without this the caller only observes extra latency.
  //
  // The built-in resume policies only count failures, they return `kContinue`
  // for a permanent error such as `PERMISSION_DENIED` too, and leave it to the
  // retry loop inside `reader_factory_` to give up on it. Describing that as a
  // transient error retried would be wrong, so only transient errors are
  // reported, and only they advance the attempt count.
  if (!storage::internal::AsyncStatusTraits::IsPermanentFailure(status)) {
    int attempt = 0;
    {
      MutexLock count_lk(mu_);
      if (cancelled_) {
        return make_ready_future(ReadResponse(
            internal::CancelledError("download cancelled", GCP_ERROR_INFO())));
      }
      attempt = ++resume_count_;
    }
    LogTransientRetry("ReadObject/resume",
                      RetryLogResource(bucket_name_, object_name_), status,
                      attempt);
  }
  return Reconnect();
}

future<ReadResponse> AsyncReaderConnectionResume::State::Reconnect() {
  UniqueLock lk(mu_);
  if (cancelled_) {
    return make_ready_future(ReadResponse(
        internal::CancelledError("download cancelled", GCP_ERROR_INFO())));
  }
  if (impl_ != nullptr && requested_length_.has_value() &&
      *requested_length_ >= 0 && total_received_bytes_ >= *requested_length_) {
    return make_ready_future(ReadResponse(Status()));
  }
  std::int64_t const id = ++open_id_;
  storage::Generation const generation = generation_;
  std::int64_t const received_bytes = received_bytes_;
  lk.unlock();
  // Cancelling the returned future stops the retry loop in `reader_factory_`.
  // Only one `Read()` is pending at a time, so the pending open belongs to it.
  std::weak_ptr<State> w = shared_from_this();
  promise<ReadResponse> p([w = std::move(w)] {
    if (std::shared_ptr<State> self = w.lock()) self->CancelPendingOpen();
  });
  future<ReadResponse> result = p.get_future();
  std::shared_ptr<State> self = shared_from_this();
  // Keep a handle on the open, separate from `result`, so `Cancel()` can stop
  // it. Cancelling `open` cancels the future returned by `reader_factory_`.
  future<void> open =
      reader_factory_(generation, received_bytes)
          .then([self = std::move(self), p = std::move(p)](
                    future<StatusOr<std::unique_ptr<AsyncReaderConnection>>>
                        f) mutable {
            self->OnResume(f.get()).then(
                [p = std::move(p)](future<ReadResponse> r) mutable {
                  p.set_value(r.get());
                });
          });
  TrackPendingOpen(id, std::move(open));
  return result;
}

void AsyncReaderConnectionResume::State::TrackPendingOpen(std::int64_t id,
                                                          future<void> open) {
  UniqueLock lk(mu_);
  if (cancelled_) {
    // `Cancel()` ran before `open` was stored, so it could not stop it.
    lk.unlock();
    open.cancel();
    return;
  }
  // The open completed inline and a newer one already started.
  if (id != open_id_) return;
  pending_open_ = std::move(open);
}

void AsyncReaderConnectionResume::State::CancelPendingOpen() {
  UniqueLock lk(mu_);
  future<void> open = std::move(pending_open_);
  lk.unlock();
  if (open.valid()) open.cancel();
}

future<ReadResponse> AsyncReaderConnectionResume::State::OnResume(
    StatusOr<std::unique_ptr<AsyncReaderConnection>> connection) {
  if (!connection) {
    return make_ready_future(ReadResponse(std::move(connection).status()));
  }
  std::shared_ptr<AsyncReaderConnection> impl = *std::move(connection);
  UniqueLock lk(mu_);
  received_bytes_ = 0;
  impl_ = impl;
  bool const cancelled = cancelled_;
  lk.unlock();
  if (cancelled && impl) impl->Cancel();
  if (!impl) return Reconnect();
  return ReadFromImpl(impl);
}

std::shared_ptr<storage::AsyncReaderConnection>
AsyncReaderConnectionResume::State::CurrentImpl() {
  MutexLock lk(mu_);
  return impl_;
}

std::optional<std::int64_t>
AsyncReaderConnectionResume::State::ClaimOverrunLocked() {
  if (requested_length_.has_value() && *requested_length_ >= 0 &&
      total_received_bytes_ > *requested_length_ && !is_transcoded_ &&
      !logged_warning_) {
    logged_warning_ = true;
    return total_received_bytes_ - *requested_length_;
  }
  return std::nullopt;
}

void AsyncReaderConnectionResume::State::LogOverrun(
    std::optional<std::int64_t> overrun) const {
  if (!overrun.has_value()) return;
  GCP_LOG(WARNING) << "storage: received " << *overrun
                   << " more bytes than requested from GCS for bucket \""
                   << bucket_name_ << "\", object \"" << object_name_ << "\"";
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

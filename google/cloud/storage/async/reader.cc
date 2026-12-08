// Copyright 2023 Google LLC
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

#include "google/cloud/storage/async/reader.h"
#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/internal/make_status.h"
#include <memory>
#include <mutex>
#include <utility>
#include <variant>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

StatusOr<std::pair<ReadPayload, AsyncToken>> InvalidTokenError(
    google::cloud::internal::ErrorInfoBuilder eib) {
  return google::cloud::internal::InvalidArgumentError("invalid token",
                                                       std::move(eib));
}

StatusOr<std::pair<ReadPayload, AsyncToken>> ClosedStreamError(
    google::cloud::internal::ErrorInfoBuilder eib) {
  return google::cloud::internal::CancelledError("closed stream",
                                                 std::move(eib));
}

}  // namespace

/**
 * Owns the connection until no `Read()` is pending.
 *
 * The connection allows at most one pending `Read()`, and must not be deleted
 * until a `Read()` returns a `Status`. The `AsyncReader` can be destroyed or
 * moved while a `Read()` is pending, so the continuations hold this object
 * instead of the `AsyncReader`.
 */
class AsyncReader::State : public std::enable_shared_from_this<State> {
 public:
  explicit State(std::unique_ptr<AsyncReaderConnection> impl)
      : impl_(std::move(impl)) {}

  AsyncReaderConnection* impl() const { return impl_.get(); }

  bool finished() {
    std::lock_guard<std::mutex> lk(mu_);
    return finished_;
  }

  void OnReadStart() {
    std::lock_guard<std::mutex> lk(mu_);
    read_pending_ = true;
  }

  void OnRead(bool finished) {
    std::unique_lock<std::mutex> lk(mu_);
    read_pending_ = false;
    finished_ = finished;
    if (finished || !cancelled_) return;
    lk.unlock();
    Discard();
  }

  // Called when the `AsyncReader` is destroyed or assigned to.
  void Cancel() {
    std::unique_lock<std::mutex> lk(mu_);
    if (finished_) return;
    lk.unlock();
    // `Cancel()` may complete a pending `Read()`, so call it without the lock.
    impl_->Cancel();
    lk.lock();
    // Set only after `Cancel()` returns: a `Read()` completed inline by
    // `Cancel()` must not start the loop, as this function starts it below.
    cancelled_ = true;
    // If a `Read()` is pending, `OnRead()` starts the loop when it completes.
    if (finished_ || read_pending_) return;
    lk.unlock();
    Discard();
  }

 private:
  // Reads and discards data until the connection returns a `Status`.
  void Discard() {
    std::shared_ptr<State> self = shared_from_this();
    impl_->Read().then([self = std::move(self)](
                           future<AsyncReaderConnection::ReadResponse> f) {
      if (std::holds_alternative<Status>(f.get())) return;
      self->Discard();
    });
  }

  std::unique_ptr<AsyncReaderConnection> const impl_;
  std::mutex mu_;
  bool read_pending_ = false;
  bool cancelled_ = false;
  bool finished_ = false;
};

AsyncReader::AsyncReader(std::unique_ptr<AsyncReaderConnection> impl)
    : state_(std::make_shared<State>(std::move(impl))) {}

// NOLINTNEXTLINE(bugprone-exception-escape)
AsyncReader::~AsyncReader() {
  if (state_ && state_->impl()) state_->Cancel();
}

AsyncReader& AsyncReader::operator=(AsyncReader&& rhs) noexcept {
  // Destroying `tmp` cancels the download previously owned by `*this`.
  AsyncReader tmp(std::move(rhs));
  std::swap(state_, tmp.state_);
  return *this;
}

future<StatusOr<std::pair<ReadPayload, AsyncToken>>> AsyncReader::Read(
    AsyncToken token) {
  if (!state_ || !state_->impl()) {
    return make_ready_future(ClosedStreamError(GCP_ERROR_INFO()));
  }
  auto t = storage_internal::MakeAsyncToken(state_->impl());
  if (token != t) return make_ready_future(InvalidTokenError(GCP_ERROR_INFO()));

  struct Visitor {
    AsyncToken token;
    StatusOr<std::pair<ReadPayload, AsyncToken>> operator()(Status s) {
      if (s.ok()) return std::make_pair(ReadPayload{}, AsyncToken{});
      return s;
    }

    StatusOr<std::pair<ReadPayload, AsyncToken>> operator()(ReadPayload p) {
      return std::make_pair(std::move(p), std::move(token));
    }
  };
  // `impl()->Read()` may complete inline and destroy `*this`, so keep the
  // state in a local.
  std::shared_ptr<State> state = state_;
  state->OnReadStart();
  return state->impl()->Read().then(
      [state, v = Visitor{std::move(t)}](
          future<AsyncReaderConnection::ReadResponse> f) mutable {
        AsyncReaderConnection::ReadResponse response = f.get();
        state->OnRead(std::holds_alternative<Status>(response));
        return std::visit(std::move(v), std::move(response));
      });
}

RpcMetadata AsyncReader::GetRequestMetadata() {
  if (!state_ || !state_->impl() || !state_->finished()) return {};
  return state_->impl()->GetRequestMetadata();
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

// Copyright 2024 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPEN_STREAM_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPEN_STREAM_H

#include "google/cloud/async_streaming_read_write_rpc.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include "google/storage/v2/storage.pb.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * An open bidi streaming read RPC.
 *
 * gRPC imposes a number of restrictions on how to close bidi streaming RPCs.
 * This class automates most of these restrictions. In particular, it waits
 * (using background threads) until all pending `Start()`, `Read()`, and
 * `Write()` calls complete before trying to `Finish()` and then delete the
 * stream.
 *
 * gRPC will assert if one deletes a streaming read-write RPC before waiting for
 * the result of `Finish()` calls. It will also assert if one calls `Finish()`
 * while there are pending `Start()`, `Read()`, or `Write()` calls.
 *
 * This class tracks what operations, if any, are pending. On cancel, it waits
 * until all pending operations complete, then calls `Finish()` and then deletes
 * the streaming RPC (and itself).
 *
 * One may wonder if this class should be a reusable feature in the common
 * libraries. That may be, but there are not enough use-cases to determine how
 * a generalized version would look like. And in other cases (e.g.
 * `AsyncWriterConnectionImpl`) the usage was restricted in ways that did not
 * require this helper class.
 */
class OpenStream : public std::enable_shared_from_this<OpenStream> {
 public:
  using StreamingRpc = google::cloud::AsyncStreamingReadWriteRpc<
      google::storage::v2::BidiReadObjectRequest,
      google::storage::v2::BidiReadObjectResponse>;
  using ReadType = std::optional<google::storage::v2::BidiReadObjectResponse>;

  explicit OpenStream(std::unique_ptr<StreamingRpc> rpc);
  /// Cancels the stream when an active `Read()` (see `SetReadActive()`) takes
  /// longer than @p read_timeout. A zero or negative @p read_timeout disables
  /// the timeout.
  OpenStream(std::unique_ptr<StreamingRpc> rpc, CompletionQueue cq,
             std::chrono::milliseconds read_timeout);

  /// Cancels the stream and calls `Finish()` once pending operations drain.
  void Cancel();
  future<bool> Start();
  future<bool> Write(google::storage::v2::BidiReadObjectRequest const& request);
  future<ReadType> Read();
  /// Returns the stream's `Finish()` future (deferring `rpc_->Finish()` until
  /// pending operations drain); subsequent calls return `{}`.
  future<Status> Finish();

  /**
   * Sets whether `Read()` is waiting for data the stream has requested,
   * preserving the stream's existing `read_timeout`.
   */
  void SetReadActive(bool active, std::uint64_t sequence);

  /**
   * Sets whether `Read()` is waiting for data the stream has requested, and
   * optionally updates the active read timeout.
   *
   * A `Read()` on a stream without requested data waits for server-initiated
   * messages, which may take arbitrarily long, so the read timeout only applies
   * to active reads. The stream starts active, which guards the `Read()` that
   * opens it. @p sequence must be positive, and calls whose @p sequence is not
   * greater than the last applied call are ignored, so callers can make these
   * calls without holding a lock.
   *
   * When @p read_timeout is provided, updates the stream's active read timeout
   * (clamped to `>= 0ms`, where `0ms` disables the timeout). While the stream
   * is already active, transitioning `0ms -> >0ms` arms a timer and
   * `>0ms -> 0ms` disarms any armed timer, whereas changing from one positive
   * timeout to another preserves the currently running timer and applies the
   * new timeout on the next `Read()`. Because out-of-order lower sequences are
   * dropped, concurrent callers that dynamically update timeouts must pass
   * @p read_timeout on every `active=true` call rather than mixing explicit
   * values with `std::nullopt`.
   */
  void SetReadActive(bool active, std::uint64_t sequence,
                     std::optional<std::chrono::milliseconds> read_timeout);

  /// Returns the timeout duration that cancelled the stream if
  /// `OnReadTimeout()` triggered cancellation, or `std::nullopt` otherwise.
  std::optional<std::chrono::milliseconds> ReadTimedOutDelay() const;

 private:
  /// Cancels the stream. Releases @p lk.
  void Cancel(std::unique_lock<std::mutex> lk);
  bool BeginOp();
  bool BeginOp(std::unique_lock<std::mutex> const&);
  /// Decrements `pending_ops_`, starts any deferred `Finish()` at 0,
  /// and returns whether `Cancel()` has been called.
  bool EndOp();
  /// Arms the read timer if an active `Read()` is pending. Releases @p lk.
  void ArmReadTimer(std::unique_lock<std::mutex> lk);
  /// Disarms the read timer. Releases @p lk.
  void DisarmReadTimer(std::unique_lock<std::mutex> lk);
  void OnReadTimeout(std::uint64_t timer_id, std::chrono::milliseconds timeout);

  mutable std::mutex mu_;
  /// Active `Start()`, `Write()`, `Read()`, and `Cancel()` calls blocking
  /// deferred `rpc_->Finish()`.
  int pending_ops_ = 0;
  bool cancel_ = false;
  bool finish_issued_ = false;
  bool finish_deferred_ = false;
  bool read_pending_ = false;
  bool read_active_ = true;
  std::uint64_t read_active_sequence_ = 0;
  /// Identifies the current read timer. Changes whenever the timer is armed or
  /// disarmed, so stale timers do nothing when they expire.
  std::uint64_t read_timer_id_ = 0;
  future<void> read_timer_;
  promise<Status> finish_promise_{null_promise_t{}};
  future<Status> finish_;
  std::optional<CompletionQueue> cq_;
  std::chrono::milliseconds read_timeout_{0};
  std::optional<std::chrono::milliseconds> read_timed_out_delay_;
  std::unique_ptr<StreamingRpc> rpc_;
};

struct OpenStreamResult {
  OpenStreamResult() = default;
  OpenStreamResult(std::shared_ptr<OpenStream> stream,
                   google::storage::v2::BidiReadObjectResponse first_response)
      : stream(std::move(stream)), first_response(std::move(first_response)) {}
  OpenStreamResult(std::shared_ptr<OpenStream> stream,
                   google::storage::v2::BidiReadObjectResponse first_response,
                   std::string retry_token)
      : stream(std::move(stream)),
        first_response(std::move(first_response)),
        retry_token(std::move(retry_token)) {}

  std::shared_ptr<OpenStream> stream;
  google::storage::v2::BidiReadObjectResponse first_response;
  std::string retry_token;
};

using OpenStreamFactory = std::function<future<StatusOr<OpenStreamResult>>(
    google::storage::v2::BidiReadObjectRequest)>;

using ResumeStreamFactory = std::function<future<StatusOr<OpenStreamResult>>(
    google::storage::v2::BidiReadObjectRequest, std::string, bool)>;

using RetryTokenGenerator = std::function<std::string()>;

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OPEN_STREAM_H

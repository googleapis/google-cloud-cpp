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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_SESSION_SESSION_IMPL_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_SESSION_SESSION_IMPL_H

#include "google/cloud/bigtable/internal/sessions/session/session_state.h"
#include "google/cloud/bigtable/internal/sessions/transport/session_stream.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/status.h"
#include "google/cloud/version.h"
#include "google/bigtable/v2/bigtable.grpc.pb.h"
#include "google/bigtable/v2/feature_flags.pb.h"
#include "google/bigtable/v2/session.pb.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {

class SessionImpl;

using ScheduleFn =
    std::function<void(std::chrono::nanoseconds, std::function<void()>)>;

/// Consumes decoded virtual RPC events and session lifecycle state changes.
class SessionListener {
 public:
  virtual ~SessionListener() = default;

  /// Invoked when the underlying stream completes the `OpenSession` handshake.
  virtual void OnSessionReady(
      std::shared_ptr<SessionImpl> session,
      google::bigtable::v2::OpenSessionResponse const& response) = 0;

  /// Invoked when the session closes or experiences a transport drop.
  virtual void OnSessionClosed(std::shared_ptr<SessionImpl> session,
                               google::cloud::Status status) = 0;

  /// Returns the number of active calls on the channel (`StubInterface`)
  /// sharing this session.
  virtual int GetActiveCallsForStub(
      google::bigtable::v2::Bigtable::StubInterface const* stub) const = 0;
};

/// Manages the per-session lifecycle state machine, handshake metadata,
/// and graceful shutdown over a `SessionStream`.
class SessionImpl : public SessionStreamListener,
                    public std::enable_shared_from_this<SessionImpl> {
 public:
  static constexpr std::chrono::milliseconds kGracefulCloseTimeout{200};
  static constexpr std::int64_t kUnsetTimeNs =
      (std::numeric_limits<std::int64_t>::min)();

  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;
  using State = session::SessionLifecycleState;

  static std::int64_t ToNanos(TimePoint tp) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               tp.time_since_epoch())
        .count();
  }

  static TimePoint FromNanos(std::int64_t ns) {
    return TimePoint(std::chrono::duration_cast<Clock::duration>(
        std::chrono::nanoseconds(ns)));
  }

  /// Creates a session controller using an undecorated `StreamFactory` (such as
  /// `DefaultBigtableStub::AsyncOpenTable`). When @p start_open is false, the
  /// caller must invoke `StartOpen()` after registering the session.
  static std::shared_ptr<SessionImpl> Create(
      SessionStream::StreamFactory stream_factory,
      std::weak_ptr<SessionListener> listener, std::string_view table_name,
      std::string_view app_profile_id,
      google::bigtable::v2::OpenTableRequest::Permission permission,
      google::cloud::CompletionQueue event_cq, ScheduleFn scheduler,
      std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
      SessionStream::MetadataHook metadata_hook,
      SessionStream::OpenConfig open_config, bool start_open,
      google::bigtable::v2::Bigtable::StubInterface* stub_tag);

  /// Injects a custom `SessionStream` (exclusively owned by this session) in
  /// `State::kReady` for unit testing.
  static std::shared_ptr<SessionImpl> CreateForTesting(
      std::shared_ptr<SessionStream> stream,
      std::weak_ptr<SessionListener> listener,
      google::cloud::CompletionQueue event_cq, ScheduleFn scheduler);

  ~SessionImpl() override;

  /// Starts the underlying session stream when `Create()` was called with
  /// `start_open = false`.
  void StartOpen();

  /// Transitions the session to `kClosing` (unless already `kClosed`) and
  /// immediately cancels the underlying transport stream.
  void Cancel();

  /// Supplies a pre-serialized `OpenTableRequest` payload to reuse across
  /// session handshakes. Must be called before `StartOpen()`.
  void set_pre_serialized_open_payload(std::string payload) {
    if (stream_ != nullptr) {
      stream_->set_pre_serialized_open_payload(std::move(payload));
    }
  }

  /// Overrides the `FeatureFlags` advertised on the underlying `OpenSession`
  /// stream. Must be called before `StartOpen()`.
  void set_feature_flags(google::bigtable::v2::FeatureFlags flags) {
    if (stream_ != nullptr) {
      stream_->set_feature_flags(std::move(flags));
    }
  }

  /// Initiates graceful termination of the streaming session.
  virtual void Close();

  /// Returns the current operational state of the session.
  virtual State state() const;
  virtual std::string state_str() const;

  /// Returns the timestamp of the most recent RPC or frame activity.
  virtual TimePoint GetLastActiveTime() const;

  /// Returns the timestamp when this `SessionImpl` was constructed.
  TimePoint created_at() const { return created_at_; }

  /// Returns the timestamp when `OnSessionReady` transitioned this session to
  /// `kReady` (or `std::nullopt` if the session never became ready).
  std::optional<TimePoint> ready_at() const {
    std::int64_t const ns = ready_at_ns_.load(std::memory_order_acquire);
    if (ns == kUnsetTimeNs) return std::nullopt;
    return FromNanos(ns);
  }

  /// Returns the close reason string for `session/durations` telemetry
  /// (`"GOAWAY"`, `"MISSED_HEARTBEAT"`, `"USER"`, `"ERROR"`).
  std::string close_reason_str() const;

  /// Atomically marks this session's `session/durations` telemetry as recorded
  /// so pool shutdown and async stream teardown never double-record it.
  bool TryMarkDurationRecorded() {
    return !duration_recorded_.exchange(true, std::memory_order_acq_rel);
  }

  /// Returns the non-owning stub tag associated with this session, if any.
  virtual google::bigtable::v2::Bigtable::StubInterface* stub() const;

  /// Returns the number of active calls on the channel sharing this session.
  virtual int GetStubActiveCalls() const;

  /// Tracks whether the session is currently queued inside the idle pool stack.
  virtual bool in_idle_queue() const;
  virtual void set_in_idle_queue(bool v);

  /// O(1) index into the owning pool's stub list (`-1` if unset/mock).
  int stub_index() const { return stub_index_.load(std::memory_order_relaxed); }
  void set_stub_index(int idx) {
    stub_index_.store(idx, std::memory_order_relaxed);
  }

  /// Type-erased handle owned by the pool layer to avoid shard-mutex lookups on
  /// the per-RPC fast path without introducing an upward dependency on pool
  /// headers. Must be set before concurrent `pool_handle()` reads.
  std::shared_ptr<void> const& pool_handle() const { return pool_handle_; }
  void set_pool_handle(std::shared_ptr<void> handle) {
    pool_handle_ = std::move(handle);
  }

  // SessionStreamListener overrides:
  void OnInitialMetadata(
      std::multimap<std::string, std::string> const& metadata) override;
  void OnSessionReady(
      google::bigtable::v2::OpenSessionResponse const& response) override;
  void OnMessage(google::bigtable::v2::SessionResponse message) override;
  void OnHeartbeat() override;
  void OnWriteDone(bool ok) override;
  void OnClosed(google::cloud::Status status) override;

 protected:
  SessionImpl() = default;  // For unit testing mocks
  void SetListener(std::weak_ptr<SessionListener> listener) {
    listener_ = std::move(listener);
  }
  std::weak_ptr<SessionListener> listener() const { return listener_; }

 private:
  friend class SessionImplTestPeer;

  SessionImpl(std::weak_ptr<SessionListener> listener,
              google::cloud::CompletionQueue event_cq, ScheduleFn scheduler);

  void CloseSerialized();
  void InitiateStreamClose();
  void OnSessionReadySerialized(
      google::bigtable::v2::OpenSessionResponse const& response);
  void OnClosedSerialized(google::cloud::Status status);

  std::weak_ptr<SessionListener> listener_;
  std::shared_ptr<SessionStream> stream_;
  std::optional<google::cloud::CompletionQueue> event_cq_;
  ScheduleFn scheduler_;

  mutable std::mutex state_mutex_;
  std::atomic<State> state_{State::kConnecting};
  google::cloud::Status disconnect_status_;
  google::bigtable::v2::CloseSessionRequest::CloseSessionReason close_reason_ =
      google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_USER;
  bool stream_close_initiated_ = false;

  std::atomic<std::int64_t> last_active_ns_{0};
  TimePoint created_at_{Clock::now()};
  std::atomic<std::int64_t> ready_at_ns_{kUnsetTimeNs};
  std::atomic<bool> in_idle_queue_{false};
  std::atomic<bool> duration_recorded_{false};
  std::atomic<int> stub_index_{-1};
  std::shared_ptr<void> pool_handle_;
  std::string open_table_name_;
  std::string open_app_profile_id_;
  google::bigtable::v2::OpenTableRequest::Permission open_permission_ =
      google::bigtable::v2::OpenTableRequest::PERMISSION_UNSET;
};

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_SESSION_SESSION_IMPL_H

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

#include "google/cloud/bigtable/internal/sessions/session/session_impl.h"
#include "google/cloud/bigtable/internal/sessions/logging_helper.h"
#include "google/cloud/bigtable/internal/sessions/transport/session_stream.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/status.h"
#include "absl/strings/str_cat.h"
#include "google/bigtable/v2/bigtable.grpc.pb.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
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
std::shared_ptr<SessionImpl> SessionImpl::Create(
    SessionStream::StreamFactory stream_factory,
    std::weak_ptr<SessionListener> listener, std::string_view table_name,
    std::string_view app_profile_id,
    google::bigtable::v2::OpenTableRequest::Permission permission,
    google::cloud::CompletionQueue event_cq, ScheduleFn scheduler,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
    SessionStream::MetadataHook metadata_hook,
    SessionStream::OpenConfig open_config, bool start_open,
    google::bigtable::v2::Bigtable::StubInterface* stub_tag) {
  auto session = std::shared_ptr<SessionImpl>(new SessionImpl(
      std::move(listener), std::move(event_cq), std::move(scheduler)));
  session->open_table_name_ = std::string(table_name);
  session->open_app_profile_id_ = std::string(app_profile_id);
  session->open_permission_ = permission;
  session->stream_ = SessionStream::Create(
      std::move(stream_factory), session, *session->event_cq_,
      std::move(refresh_config), std::move(metadata_hook),
      std::move(open_config), stub_tag);
  if (start_open) session->StartOpen();
  return session;
}

std::shared_ptr<SessionImpl> SessionImpl::CreateForTesting(
    std::shared_ptr<SessionStream> stream,
    std::weak_ptr<SessionListener> listener,
    google::cloud::CompletionQueue event_cq, ScheduleFn scheduler) {
  auto session = std::shared_ptr<SessionImpl>(new SessionImpl(
      std::move(listener), std::move(event_cq), std::move(scheduler)));
  session->stream_ = std::move(stream);
  session->state_.store(State::kReady, std::memory_order_release);
  return session;
}

SessionImpl::SessionImpl(std::weak_ptr<SessionListener> listener,
                         google::cloud::CompletionQueue event_cq,
                         ScheduleFn scheduler)
    : listener_(std::move(listener)),
      event_cq_(std::move(event_cq)),
      scheduler_(std::move(scheduler)),
      last_active_ns_(ToNanos(Clock::now())) {
  ::google::cloud::bigtable_internal::sessions::internal::LogVerbose(
      3, "SessionImpl",
      absl::StrCat("SessionImpl created: 0x",
                   absl::Hex(reinterpret_cast<std::uintptr_t>(this))));
}

SessionImpl::~SessionImpl() {
  bool need_stream_cancel = false;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    need_stream_cancel =
        (state_.load(std::memory_order_relaxed) != State::kClosed);
  }
  if (stream_ != nullptr && need_stream_cancel) stream_->Cancel();
}

void SessionImpl::StartOpen() {
  if (stream_ != nullptr) {
    stream_->StartOpen(open_table_name_, open_app_profile_id_,
                       open_permission_);
  }
}

void SessionImpl::Cancel() {
  {
    std::lock_guard<std::mutex> l(state_mutex_);
    if (state_.load(std::memory_order_relaxed) == State::kClosed) return;
    state_.store(State::kClosing, std::memory_order_release);
  }
  if (stream_ != nullptr) stream_->Cancel();
}

void SessionImpl::InitiateStreamClose() {
  if (stream_ == nullptr) return;
  google::bigtable::v2::CloseSessionRequest::CloseSessionReason reason =
      google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_USER;
  ScheduleFn scheduler;
  std::optional<google::cloud::CompletionQueue> cq;
  {
    std::lock_guard<std::mutex> l(state_mutex_);
    if (stream_close_initiated_ ||
        state_.load(std::memory_order_relaxed) == State::kClosed) {
      return;
    }
    stream_close_initiated_ = true;
    reason = close_reason_;
    scheduler = scheduler_;
    cq = event_cq_;
  }
  stream_->Close(reason);
  auto cancel_watchdog = [self = shared_from_this()]() {
    if (self->state_.load(std::memory_order_acquire) != State::kClosed &&
        self->stream_ != nullptr) {
      self->stream_->Cancel();
    }
  };
  if (scheduler != nullptr) {
    scheduler(kGracefulCloseTimeout, std::move(cancel_watchdog));
  } else if (cq.has_value()) {
    cq->MakeRelativeTimer(kGracefulCloseTimeout)
        .then([w = std::move(cancel_watchdog)](
                  google::cloud::future<google::cloud::StatusOr<
                      std::chrono::system_clock::time_point>>
                      f) mutable {
          if (f.get().ok()) w();
        });
  }
}

void SessionImpl::Close() {
  {
    std::unique_lock<std::mutex> l(state_mutex_);
    if (state_.load(std::memory_order_relaxed) == State::kConnecting) {
      state_.store(State::kClosing, std::memory_order_release);
      l.unlock();
      if (stream_ != nullptr) stream_->Cancel();
      return;
    }
  }
  CloseSerialized();
}

void SessionImpl::CloseSerialized() {
  {
    std::lock_guard<std::mutex> l(state_mutex_);
    if (state_.load(std::memory_order_relaxed) == State::kClosed) return;
    state_.store(State::kClosing, std::memory_order_release);
  }
  InitiateStreamClose();
}

SessionImpl::State SessionImpl::state() const {
  return state_.load(std::memory_order_acquire);
}

std::string SessionImpl::state_str() const {
  switch (state()) {
    case State::kConnecting:
      return "CONNECTING";
    case State::kReady:
      return "READY";
    case State::kDraining:
      return "DRAINING";
    case State::kClosing:
      return "CLOSING";
    case State::kClosed:
      return "CLOSED";
  }
  return "UNKNOWN";
}

SessionImpl::TimePoint SessionImpl::GetLastActiveTime() const {
  return FromNanos(last_active_ns_.load(std::memory_order_acquire));
}

std::string SessionImpl::close_reason_str() const {
  std::lock_guard<std::mutex> l(state_mutex_);
  switch (close_reason_) {
    case google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_GOAWAY:
      return "GOAWAY";
    case google::bigtable::v2::CloseSessionRequest::
        CLOSE_SESSION_REASON_MISSED_HEARTBEAT:
      return "MISSED_HEARTBEAT";
    case google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_ERROR:
      return "ERROR";
    case google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_USER:
    default:
      return disconnect_status_.ok() ? "USER" : "ERROR";
  }
}

google::bigtable::v2::Bigtable::StubInterface* SessionImpl::stub() const {
  return stream_ != nullptr ? stream_->stub() : nullptr;
}

int SessionImpl::GetStubActiveCalls() const {
  if (std::shared_ptr<SessionListener> listener = listener_.lock()) {
    return listener->GetActiveCallsForStub(stub());
  }
  return 0;
}

bool SessionImpl::in_idle_queue() const {
  return in_idle_queue_.load(std::memory_order_acquire);
}

void SessionImpl::set_in_idle_queue(bool v) {
  in_idle_queue_.store(v, std::memory_order_release);
}

void SessionImpl::OnInitialMetadata(
    std::multimap<std::string, std::string> const& /*metadata*/) {}

void SessionImpl::OnSessionReady(
    google::bigtable::v2::OpenSessionResponse const& response) {
  OnSessionReadySerialized(response);
}

void SessionImpl::OnSessionReadySerialized(
    google::bigtable::v2::OpenSessionResponse const& response) {
  std::shared_ptr<SessionListener> listener;
  {
    std::lock_guard<std::mutex> l(state_mutex_);
    State const current_state = state_.load(std::memory_order_relaxed);
    if (current_state != State::kConnecting && current_state != State::kReady) {
      return;
    }
    if (current_state == State::kConnecting) {
      state_.store(State::kReady, std::memory_order_release);
    }
    if (ready_at_ns_.load(std::memory_order_relaxed) == kUnsetTimeNs) {
      ready_at_ns_.store(ToNanos(Clock::now()), std::memory_order_release);
    }
    listener = listener_.lock();
  }

  if (listener != nullptr) {
    listener->OnSessionReady(shared_from_this(), response);
  }
}

void SessionImpl::OnHeartbeat() {
  last_active_ns_.store(ToNanos(Clock::now()), std::memory_order_release);
}

void SessionImpl::OnMessage(google::bigtable::v2::SessionResponse message) {
  ::google::cloud::bigtable_internal::sessions::internal::LogVerbose(
      4, "SessionImpl",
      absl::StrCat(
          "[Session: 0x", absl::Hex(reinterpret_cast<std::uintptr_t>(this)),
          "] Received SessionResponse case: ", message.payload_case()));
  if (message.payload_case() ==
      google::bigtable::v2::SessionResponse::kHeartbeat) {
    OnHeartbeat();
  }
}

void SessionImpl::OnWriteDone(bool /*ok*/) {}

void SessionImpl::OnClosed(google::cloud::Status status) {
  OnClosedSerialized(std::move(status));
}

void SessionImpl::OnClosedSerialized(google::cloud::Status status) {
  State prev_state = State::kClosed;
  bool has_explicit_disconnect_status = false;
  ScheduleFn scheduler_to_drop;
  std::shared_ptr<SessionListener> listener;
  {
    std::lock_guard<std::mutex> l(state_mutex_);
    prev_state = state_.load(std::memory_order_relaxed);
    if (prev_state == State::kClosed) return;
    has_explicit_disconnect_status = !disconnect_status_.ok();
    if (has_explicit_disconnect_status) {
      status = disconnect_status_;
    } else if (prev_state != State::kClosing && !status.ok()) {
      disconnect_status_ = status;
    }
    ::google::cloud::bigtable_internal::sessions::internal::LogVerbose(
        3, "SessionImpl",
        absl::StrCat("OnClosedSerialized - Session stream terminated, status: ",
                     status.message()));

    state_.store(State::kClosed, std::memory_order_release);
    last_active_ns_.store(ToNanos(Clock::now()), std::memory_order_release);
    // Drop `scheduler_` outside `state_mutex_` to avoid lock-order issues in
    // any captured destructor.
    scheduler_to_drop = std::move(scheduler_);
    listener = listener_.lock();
  }

  google::cloud::Status base_fail_status = status;
  if (prev_state != State::kConnecting && !has_explicit_disconnect_status &&
      status.code() != google::cloud::StatusCode::kUnimplemented) {
    base_fail_status = google::cloud::internal::UnavailableError(
        status.ok()
            ? "Session transport terminated"
            : absl::StrCat("Session transport terminated: ", status.message()),
        GCP_ERROR_INFO());
  } else if (base_fail_status.ok()) {
    base_fail_status = google::cloud::internal::UnavailableError(
        "Session transport terminated", GCP_ERROR_INFO());
  }

  // Cleanly closed Ready/Draining/Closing sessions (e.g., GoAway drain, idle
  // eviction, or user/pool Close) report OK to the pool listener so
  // `session/durations` records `status="OK"`, while any in-flight vRPC still
  // receives `base_fail_status` (`UNAVAILABLE`).
  google::cloud::Status close_status_for_listener =
      (prev_state != State::kConnecting && !has_explicit_disconnect_status &&
       status.ok())
          ? status
          : base_fail_status;

  if (listener != nullptr) {
    listener->OnSessionClosed(shared_from_this(),
                              std::move(close_status_for_listener));
  }
}

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

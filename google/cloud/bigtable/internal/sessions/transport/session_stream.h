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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TRANSPORT_SESSION_STREAM_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TRANSPORT_SESSION_STREAM_H

#include "google/cloud/async_streaming_read_write_rpc.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/status.h"
#include "google/cloud/version.h"
#include "google/bigtable/v2/bigtable.grpc.pb.h"
#include "google/bigtable/v2/bigtable.pb.h"
#include "google/bigtable/v2/feature_flags.pb.h"
#include "google/bigtable/v2/session.pb.h"
#include <grpcpp/grpcpp.h>
#include <atomic>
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

/// Consumes lifecycle and message events from `SessionStream`.
class SessionStreamListener {
 public:
  virtual ~SessionStreamListener() = default;

  /// Called when the server delivers initial metadata headers.
  virtual void OnInitialMetadata(
      std::multimap<std::string, std::string> const& metadata) = 0;

  /// Called when the session finishes handshaking and transitions to READY.
  virtual void OnSessionReady(
      google::bigtable::v2::OpenSessionResponse const& response) = 0;

  /// Called when an interleaved envelope message arrives from the server.
  virtual void OnMessage(google::bigtable::v2::SessionResponse message) = 0;

  /// Called when any known frame is received from the server, indicating
  /// activity.
  virtual void OnHeartbeat() = 0;

  /// Called when the in-flight write operation completes.
  virtual void OnWriteDone(bool ok) = 0;

  /// Called when the underlying transport stream terminates.
  virtual void OnClosed(google::cloud::Status status) = 0;
};

/// Manages a single full-duplex `AsyncStreamingReadWriteRpc` session stream
/// (`OpenTable` / `OpenAuthorizedView` / `OpenMaterializedView`) over a shared
/// `google::cloud::CompletionQueue`, enforcing single-write-in-flight
/// serialization and gRPC's drain-before-Finish invariants.
class SessionStream : public std::enable_shared_from_this<SessionStream> {
 public:
  using AsyncBidiStream = google::cloud::AsyncStreamingReadWriteRpc<
      google::bigtable::v2::SessionRequest,
      google::bigtable::v2::SessionResponse>;
  using StreamFactory = std::function<std::unique_ptr<AsyncBidiStream>(
      google::cloud::CompletionQueue const&,
      std::shared_ptr<grpc::ClientContext>)>;
  using MetadataHook = std::function<void(::grpc::ClientContext&)>;

  struct OpenConfig {
    std::optional<google::bigtable::v2::FeatureFlags> feature_flags;
    std::optional<google::bigtable::v2::OpenAuthorizedViewRequest::Permission>
        authorized_view_permission;
    std::optional<google::bigtable::v2::OpenMaterializedViewRequest::Permission>
        materialized_view_permission;
  };

  /// Creates a session stream using a custom undecorated `StreamFactory` (such
  /// as `DefaultBigtableStub::AsyncOpenTable`). `StartOpen()` attaches
  /// `bigtable-features` and `x-goog-request-params` itself, so avoid wrapping
  /// a `BigtableMetadata`-decorated stub (which also appends
  /// `bigtable-features`).
  static std::shared_ptr<SessionStream> Create(
      StreamFactory stream_factory,
      std::weak_ptr<SessionStreamListener> listener,
      google::cloud::CompletionQueue cq);

  /// Creates a session stream using a custom undecorated `StreamFactory`.
  /// `stub_tag` is an opaque non-owning pointer returned verbatim by `stub()`
  /// for per-channel pool accounting and is never dereferenced.
  static std::shared_ptr<SessionStream> Create(
      StreamFactory stream_factory,
      std::weak_ptr<SessionStreamListener> listener,
      google::cloud::CompletionQueue cq,
      std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
      MetadataHook metadata_hook, OpenConfig open_config,
      google::bigtable::v2::Bigtable::StubInterface* stub_tag);

  /// Creates a session stream targeting a non-owning gRPC
  /// `Bigtable::StubInterface*`. `stub` must outlive `StartOpen()` (and remain
  /// valid as an identifier for any subsequent `stub()` comparisons).
  static std::shared_ptr<SessionStream> Create(
      google::bigtable::v2::Bigtable::StubInterface* stub,
      std::weak_ptr<SessionStreamListener> listener,
      google::cloud::CompletionQueue cq);

  static std::shared_ptr<SessionStream> Create(
      google::bigtable::v2::Bigtable::StubInterface* stub,
      std::weak_ptr<SessionStreamListener> listener,
      google::cloud::CompletionQueue cq,
      std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config);

  static std::shared_ptr<SessionStream> Create(
      google::bigtable::v2::Bigtable::StubInterface* stub,
      std::weak_ptr<SessionStreamListener> listener,
      google::cloud::CompletionQueue cq,
      std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
      MetadataHook metadata_hook);

  static std::shared_ptr<SessionStream> Create(
      google::bigtable::v2::Bigtable::StubInterface* stub,
      std::weak_ptr<SessionStreamListener> listener,
      google::cloud::CompletionQueue cq,
      std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
      MetadataHook metadata_hook, OpenConfig open_config);

  virtual ~SessionStream() = default;

  /// Opens the bidirectional session stream, attaching required session
  /// metadata and sending the initial `OpenSessionRequest`.
  void StartOpen(std::string_view table_name, std::string_view app_profile_id,
                 google::bigtable::v2::OpenTableRequest::Permission permission);

  /// Emits a raw envelope request onto the stream.
  ///
  /// Returns `UNAVAILABLE` if the stream is closed, not started, or already has
  /// a write in flight.
  virtual google::cloud::Status Write(
      google::bigtable::v2::SessionRequest const& request);

  /// Initiates graceful stream shutdown (`CloseSessionRequest` + half-close).
  virtual void Close(
      google::bigtable::v2::CloseSessionRequest::CloseSessionReason reason);

  /// Cancels the underlying gRPC stream immediately.
  virtual void Cancel();

  /// Returns the non-owning stub tag associated with this stream (for
  /// per-channel pool accounting), if any.
  google::bigtable::v2::Bigtable::StubInterface* stub() const { return stub_; }

  /// Returns true if a gRPC `Write` is currently in flight on this stream.
  bool write_in_flight() const {
    return write_in_flight_.load(std::memory_order_acquire);
  }

  /// Sets pre-serialized `OpenTableRequest` payload bytes to avoid repeated
  /// serialization across sessions opened against the same table. Must be
  /// called before `StartOpen()`.
  void set_pre_serialized_open_payload(std::string payload) {
    pre_serialized_open_payload_ = std::move(payload);
  }

  /// Overrides the `FeatureFlags` sent in `bigtable-features` and
  /// `OpenSessionRequest.flags`. Must be called before `StartOpen()`.
  void set_feature_flags(google::bigtable::v2::FeatureFlags flags) {
    open_config_.feature_flags = std::move(flags);
  }

  /// Sets or updates the `OpenConfig` for this stream before `StartOpen()`.
  void set_open_config(OpenConfig open_config) {
    open_config_ = std::move(open_config);
  }
  OpenConfig const& open_config() const { return open_config_; }

 protected:
  SessionStream();  // For test mocks

 private:
  friend class SessionStreamTestPeer;

  struct WriteDoneActions {
    std::optional<google::bigtable::v2::OpenSessionResponse>
        ready_open_response;
    bool resume_deferred_read = false;
    std::shared_ptr<SessionStream> close_self;
    google::bigtable::v2::SessionRequest close_request;
  };

  SessionStream(StreamFactory stream_factory,
                google::bigtable::v2::Bigtable::StubInterface* stub_tag,
                std::weak_ptr<SessionStreamListener> listener,
                google::cloud::CompletionQueue cq);

  bool IsClosingOrClosedLocked() const;
  void OnStartDone(bool ok);
  void OnReadDone(std::optional<google::bigtable::v2::SessionResponse> resp);
  void OnWriteDone(bool ok);
  void OnFinishDone(google::cloud::Status status);

  WriteDoneActions HandleWriteFailureLocked();
  WriteDoneActions HandleWriteSuccessLocked();
  void StartNextRead();
  void MaybeFinish();

  std::mutex grpc_mutex_;
  std::shared_ptr<grpc::ClientContext> context_;
  StreamFactory stream_factory_;
  std::unique_ptr<AsyncBidiStream> rpc_;
  google::bigtable::v2::Bigtable::StubInterface* stub_ = nullptr;
  std::weak_ptr<SessionStreamListener> listener_;
  std::shared_ptr<SessionStream> self_;

  bool is_closed_ = false;
  std::atomic<bool> write_in_flight_{false};
  bool initial_metadata_delivered_ = false;
  bool started_ = false;
  bool start_pending_ = false;
  bool read_pending_ = false;
  bool write_pending_ = false;
  bool cancel_requested_ = false;
  bool stream_eof_ = false;
  bool finish_issued_ = false;
  bool terminated_ = false;
  bool open_write_in_flight_ = false;
  std::optional<google::bigtable::v2::CloseSessionRequest::CloseSessionReason>
      pending_close_reason_;
  std::optional<google::bigtable::v2::OpenSessionResponse>
      pending_open_response_;

  google::bigtable::v2::SessionRequest pending_open_request_;
  std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config_;
  std::string pre_serialized_open_payload_;
  MetadataHook metadata_hook_;
  OpenConfig open_config_;
  std::optional<google::cloud::CompletionQueue> cq_;
};

namespace transport {
using SessionStream =
    ::google::cloud::bigtable_internal::sessions::SessionStream;
}  // namespace transport

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TRANSPORT_SESSION_STREAM_H

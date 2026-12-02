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

#include "google/cloud/bigtable/internal/sessions/transport/session_stream.h"
#include "google/cloud/bigtable/internal/sessions/logging_helper.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/internal/async_read_write_stream_impl.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/url_encode.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "google/bigtable/v2/bigtable.grpc.pb.h"
#include <google/protobuf/unknown_field_set.h>
#include <atomic>
#include <cstdint>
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
namespace {

void PopulateCloseSessionRequest(
    google::bigtable::v2::CloseSessionRequest* close_session,
    google::bigtable::v2::CloseSessionRequest::CloseSessionReason reason) {
  close_session->set_reason(reason);
  switch (reason) {
    case google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_GOAWAY:
      close_session->set_description("Server sent GO_AWAY");
      break;
    case google::bigtable::v2::CloseSessionRequest::
        CLOSE_SESSION_REASON_DOWNSIZE:
      close_session->set_description("Session pool downsize");
      break;
    case google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_ERROR:
      close_session->set_description("Client session error");
      break;
    case google::bigtable::v2::CloseSessionRequest::
        CLOSE_SESSION_REASON_MISSED_HEARTBEAT:
      close_session->set_description("Missed server keepalive heartbeat");
      break;
    case google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_USER:
      close_session->set_description("Client closed session");
      break;
    case google::bigtable::v2::CloseSessionRequest::CLOSE_SESSION_REASON_UNSET:
    default:
      break;
  }
}

bool IsKnownSessionResponseFrame(
    google::bigtable::v2::SessionResponse const& response) {
  if (response.payload_case() !=
      google::bigtable::v2::SessionResponse::PAYLOAD_NOT_SET) {
    return true;
  }
  google::protobuf::Reflection const* reflection =
      google::bigtable::v2::SessionResponse::GetReflection();
  if (reflection == nullptr) return false;
  google::protobuf::UnknownFieldSet const& unknown_fields =
      reflection->GetUnknownFields(response);
  for (int i = 0; i < unknown_fields.field_count(); ++i) {
    if (unknown_fields.field(i).number() == 8) return true;
  }
  return false;
}

google::bigtable::v2::FeatureFlags ResolveFeatureFlags(
    SessionStream::OpenConfig const& open_config,
    std::optional<google::bigtable::v2::FeatureFlags> const& fallback_flags) {
  if (open_config.feature_flags.has_value()) {
    return *open_config.feature_flags;
  }
  if (fallback_flags.has_value()) {
    return *fallback_flags;
  }
  google::bigtable::v2::FeatureFlags flags;
  flags.set_sessions_compatible(true);
  flags.set_sessions_required(true);
  flags.set_routing_cookie(true);
  flags.set_retry_info(true);
  flags.set_peer_info(true);
  flags.set_client_side_metrics_enabled(true);
  flags.set_reverse_scans(true);
  flags.set_last_scanned_row_responses(true);
  flags.set_traffic_director_enabled(false);
  flags.set_direct_access_requested(false);
  return flags;
}

std::string BuildRequestParamsHeader(
    SessionStream::OpenConfig const& open_config, std::string_view table_name,
    std::string_view app_profile_id,
    google::bigtable::v2::OpenTableRequest::Permission permission) {
  if (open_config.authorized_view_permission.has_value()) {
    return absl::StrCat(
        "open_session.payload.authorized_view_name=",
        google::cloud::internal::UrlEncode(table_name),
        "&open_session.payload.app_profile_id=",
        google::cloud::internal::UrlEncode(app_profile_id),
        "&open_session.payload.permission=",
        google::cloud::internal::UrlEncode(
            google::bigtable::v2::OpenAuthorizedViewRequest::Permission_Name(
                *open_config.authorized_view_permission)));
  }
  if (open_config.materialized_view_permission.has_value()) {
    return absl::StrCat(
        "open_session.payload.materialized_view_name=",
        google::cloud::internal::UrlEncode(table_name),
        "&open_session.payload.app_profile_id=",
        google::cloud::internal::UrlEncode(app_profile_id),
        "&open_session.payload.permission=",
        google::cloud::internal::UrlEncode(
            google::bigtable::v2::OpenMaterializedViewRequest::Permission_Name(
                *open_config.materialized_view_permission)));
  }
  return absl::StrCat(
      "open_session.payload.table_name=",
      google::cloud::internal::UrlEncode(table_name),
      "&open_session.payload.app_profile_id=",
      google::cloud::internal::UrlEncode(app_profile_id),
      "&open_session.payload.permission=",
      google::cloud::internal::UrlEncode(
          google::bigtable::v2::OpenTableRequest::Permission_Name(permission)));
}

void AttachOpenMetadata(
    grpc::ClientContext& context, SessionStream::OpenConfig const& open_config,
    std::optional<google::bigtable::v2::SessionRefreshConfig> const&
        refresh_config,
    google::bigtable::v2::FeatureFlags const& feature_flags,
    std::string_view table_name, std::string_view app_profile_id,
    google::bigtable::v2::OpenTableRequest::Permission permission,
    SessionStream::MetadataHook const& metadata_hook) {
  context.AddMetadata(
      "bigtable-features",
      absl::WebSafeBase64Escape(feature_flags.SerializeAsString()));

  bool has_request_params_override = false;
  if (refresh_config.has_value()) {
    for (google::bigtable::v2::SessionRefreshConfig::Metadata const& meta :
         refresh_config->metadata()) {
      if (absl::EqualsIgnoreCase(meta.key(), "x-goog-request-params")) {
        has_request_params_override = true;
      }
      context.AddMetadata(meta.key(), meta.value());
    }
  }

  if (!has_request_params_override) {
    context.AddMetadata("x-goog-request-params",
                        BuildRequestParamsHeader(open_config, table_name,
                                                 app_profile_id, permission));
  }

  if (metadata_hook != nullptr) {
    metadata_hook(context);
  }
}

char const* NonNullData(std::string_view sv) {
  return sv.data() != nullptr ? sv.data() : "";
}

google::bigtable::v2::OpenSessionRequest BuildOpenSessionRequest(
    SessionStream::OpenConfig const& open_config,
    std::optional<google::bigtable::v2::SessionRefreshConfig> const&
        refresh_config,
    google::bigtable::v2::FeatureFlags const& feature_flags,
    std::string_view pre_serialized_open_payload, std::string_view table_name,
    std::string_view app_profile_id,
    google::bigtable::v2::OpenTableRequest::Permission permission) {
  google::bigtable::v2::OpenSessionRequest open_request;
  if (refresh_config.has_value() &&
      refresh_config->has_optimized_open_request()) {
    open_request = refresh_config->optimized_open_request();
    if (open_request.protocol_version() == 0) {
      open_request.set_protocol_version(1);
    }
    *open_request.mutable_flags() = feature_flags;
    return open_request;
  }

  open_request.set_protocol_version(1);
  *open_request.mutable_flags() = feature_flags;

  if (open_config.authorized_view_permission.has_value()) {
    google::bigtable::v2::OpenAuthorizedViewRequest open_payload;
    open_payload.set_authorized_view_name(NonNullData(table_name),
                                          table_name.size());
    open_payload.set_app_profile_id(NonNullData(app_profile_id),
                                    app_profile_id.size());
    open_payload.set_permission(*open_config.authorized_view_permission);
    (void)open_payload.SerializeToString(open_request.mutable_payload());
    return open_request;
  }
  if (open_config.materialized_view_permission.has_value()) {
    google::bigtable::v2::OpenMaterializedViewRequest open_payload;
    open_payload.set_materialized_view_name(NonNullData(table_name),
                                            table_name.size());
    open_payload.set_app_profile_id(NonNullData(app_profile_id),
                                    app_profile_id.size());
    open_payload.set_permission(*open_config.materialized_view_permission);
    (void)open_payload.SerializeToString(open_request.mutable_payload());
    return open_request;
  }
  if (!pre_serialized_open_payload.empty()) {
    open_request.set_payload(pre_serialized_open_payload.data(),
                             pre_serialized_open_payload.size());
    return open_request;
  }
  google::bigtable::v2::OpenTableRequest open_payload;
  open_payload.set_table_name(NonNullData(table_name), table_name.size());
  open_payload.set_app_profile_id(NonNullData(app_profile_id),
                                  app_profile_id.size());
  open_payload.set_permission(permission);
  if (!open_payload.SerializeToString(open_request.mutable_payload())) {
    ::google::cloud::bigtable_internal::sessions::internal::LogVerboseWarning(
        1, "SessionStream", "Failed to serialize OpenTableRequest payload");
  }
  return open_request;
}

SessionStream::StreamFactory MakeRawStubStreamFactory(
    google::bigtable::v2::Bigtable::Stub* stub,
    SessionStream::OpenConfig const& open_config) {
  if (stub == nullptr) return nullptr;
  bool const is_av = open_config.authorized_view_permission.has_value();
  bool const is_mv = open_config.materialized_view_permission.has_value();
  return [stub, is_av, is_mv](google::cloud::CompletionQueue const& cq,
                              std::shared_ptr<grpc::ClientContext> context) {
    google::cloud::internal::ImmutableOptions opts =
        google::cloud::internal::MakeImmutableOptions(Options{});
    return google::cloud::internal::MakeStreamingReadWriteRpc<
        google::bigtable::v2::SessionRequest,
        google::bigtable::v2::SessionResponse>(
        cq, std::move(context), std::move(opts),
        [stub, is_av, is_mv](grpc::ClientContext* ctx,
                             grpc::CompletionQueue* grpc_cq) {
          if (is_av) {
            return stub->PrepareAsyncOpenAuthorizedView(ctx, grpc_cq);
          }
          if (is_mv) {
            return stub->PrepareAsyncOpenMaterializedView(ctx, grpc_cq);
          }
          return stub->PrepareAsyncOpenTable(ctx, grpc_cq);
        });
  };
}

}  // namespace

SessionStream::SessionStream()
    : context_(std::make_shared<grpc::ClientContext>()) {}

SessionStream::SessionStream(StreamFactory stream_factory,
                             google::bigtable::v2::Bigtable::Stub* stub_tag,
                             std::weak_ptr<SessionStreamListener> listener,
                             google::cloud::CompletionQueue cq)
    : context_(std::make_shared<grpc::ClientContext>()),
      stream_factory_(std::move(stream_factory)),
      stub_(stub_tag),
      listener_(std::move(listener)),
      cq_(std::move(cq)) {}

std::shared_ptr<SessionStream> SessionStream::Create(
    StreamFactory stream_factory, std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq) {
  return Create(std::move(stream_factory), std::move(listener), std::move(cq),
                std::nullopt, nullptr, OpenConfig{}, nullptr);
}

std::shared_ptr<SessionStream> SessionStream::Create(
    StreamFactory stream_factory, std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
    MetadataHook metadata_hook, OpenConfig open_config,
    google::bigtable::v2::Bigtable::Stub* stub_tag) {
  std::shared_ptr<SessionStream> stream(new SessionStream(
      std::move(stream_factory), stub_tag, std::move(listener), std::move(cq)));
  stream->refresh_config_ = std::move(refresh_config);
  stream->metadata_hook_ = std::move(metadata_hook);
  stream->open_config_ = std::move(open_config);
  return stream;
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::Stub* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq) {
  return Create(stub, std::move(listener), std::move(cq), std::nullopt, nullptr,
                OpenConfig{});
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::Stub* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config) {
  return Create(stub, std::move(listener), std::move(cq),
                std::move(refresh_config), nullptr, OpenConfig{});
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::Stub* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
    MetadataHook metadata_hook) {
  return Create(stub, std::move(listener), std::move(cq),
                std::move(refresh_config), std::move(metadata_hook),
                OpenConfig{});
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::Stub* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
    MetadataHook metadata_hook, OpenConfig open_config) {
  StreamFactory factory = MakeRawStubStreamFactory(stub, open_config);
  return Create(std::move(factory), std::move(listener), std::move(cq),
                std::move(refresh_config), std::move(metadata_hook),
                std::move(open_config), stub);
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::Stub* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
    MetadataHook metadata_hook,
    std::optional<google::bigtable::v2::FeatureFlags> feature_flags) {
  OpenConfig cfg;
  cfg.feature_flags = std::move(feature_flags);
  return Create(stub, std::move(listener), std::move(cq),
                std::move(refresh_config), std::move(metadata_hook),
                std::move(cfg));
}

void SessionStream::StartOpen(
    std::string_view table_name, std::string_view app_profile_id,
    google::bigtable::v2::OpenTableRequest::Permission permission) {
  std::unique_lock<std::mutex> l(grpc_mutex_);
  if (is_closed_.load(std::memory_order_acquire) || cancel_requested_ ||
      terminated_ || started_) {
    bool const notify_closed = !started_;
    if (notify_closed) {
      terminated_ = true;
      cq_.reset();
    }
    l.unlock();
    if (notify_closed) {
      if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
        listener->OnClosed(google::cloud::internal::CancelledError(
            "SessionStream closed before open"));
      }
    }
    return;
  }
  started_ = true;

  google::bigtable::v2::FeatureFlags const feature_flags =
      ResolveFeatureFlags(open_config_, feature_flags_);
  AttachOpenMetadata(*context_, open_config_, refresh_config_, feature_flags,
                     table_name, app_profile_id, permission, metadata_hook_);

  google::bigtable::v2::OpenSessionRequest open_request =
      BuildOpenSessionRequest(open_config_, refresh_config_, feature_flags,
                              pre_serialized_open_payload_, table_name,
                              app_profile_id, permission);

  current_write_request_.Clear();
  *current_write_request_.mutable_open_session() = std::move(open_request);
  open_write_in_flight_ = true;
  write_in_flight_.store(true, std::memory_order_release);

  if (stream_factory_ == nullptr && stub_ != nullptr) {
    stream_factory_ = MakeRawStubStreamFactory(stub_, open_config_);
  }
  if (stream_factory_ == nullptr || !cq_.has_value()) {
    terminated_ = true;
    open_write_in_flight_ = false;
    write_in_flight_.store(false, std::memory_order_release);
    cq_.reset();
    l.unlock();
    if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
      listener->OnClosed(google::cloud::internal::UnavailableError(
          "SessionStream has no stream factory"));
    }
    return;
  }

  rpc_ = stream_factory_(*cq_, context_);
  if (rpc_ == nullptr) {
    terminated_ = true;
    open_write_in_flight_ = false;
    write_in_flight_.store(false, std::memory_order_release);
    cq_.reset();
    l.unlock();
    if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
      listener->OnClosed(google::cloud::internal::UnavailableError(
          "Failed to create session stream"));
    }
    return;
  }

  self_ = shared_from_this();
  start_pending_ = true;
  std::shared_ptr<SessionStream> self = self_;
  l.unlock();

  rpc_->Start().then(
      [self = std::move(self)](future<bool> f) { self->OnStartDone(f.get()); });
}

void SessionStream::OnStartDone(bool ok) {
  std::shared_ptr<SessionStream> self;
  google::bigtable::v2::SessionRequest open_req;
  bool should_cancel = false;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    start_pending_ = false;
    bool const closed = is_closed_.load(std::memory_order_acquire);
    if (!ok || cancel_requested_ || closed || stream_eof_) {
      stream_eof_ = true;
      open_write_in_flight_ = false;
      write_in_flight_.store(false, std::memory_order_release);
      pending_open_response_.reset();
      pending_close_reason_.reset();
      should_cancel = cancel_requested_ || closed;
    } else {
      open_req = current_write_request_;
      write_pending_ = true;
      read_pending_ = true;
      self = shared_from_this();
    }
  }

  if (self == nullptr) {
    if (should_cancel && rpc_ != nullptr) {
      context_->TryCancel();
      rpc_->Cancel();
    }
    MaybeFinish();
    return;
  }

  rpc_->Write(open_req, grpc::WriteOptions{}).then([self](future<bool> f) {
    self->OnWriteDone(f.get());
  });
  rpc_->Read().then(
      [self](future<std::optional<google::bigtable::v2::SessionResponse>> f) {
        self->OnReadDone(f.get());
      });
}

google::cloud::Status SessionStream::Write(
    google::bigtable::v2::SessionRequest request) {
  std::shared_ptr<SessionStream> self;
  google::bigtable::v2::SessionRequest write_req;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    if (is_closed_.load(std::memory_order_acquire) || stream_eof_ ||
        terminated_) {
      return google::cloud::internal::UnavailableError(
          "SessionStream is closed");
    }
    if (write_in_flight_.exchange(true, std::memory_order_acq_rel)) {
      return google::cloud::internal::UnavailableError(
          "A write is already in flight on this stream");
    }
    if (rpc_ == nullptr || start_pending_) {
      write_in_flight_.store(false, std::memory_order_release);
      return google::cloud::internal::UnavailableError(
          "SessionStream is not started");
    }
    current_write_request_ = std::move(request);
    write_req = current_write_request_;
    write_pending_ = true;
    self = shared_from_this();
  }

  rpc_->Write(write_req, grpc::WriteOptions{})
      .then([self = std::move(self)](future<bool> f) {
        self->OnWriteDone(f.get());
      });
  return google::cloud::Status();
}

void SessionStream::Close(
    google::bigtable::v2::CloseSessionRequest::CloseSessionReason reason) {
  std::shared_ptr<SessionStream> self;
  google::bigtable::v2::SessionRequest close_req;
  bool cancel_unstarted = false;
  {
    std::unique_lock<std::mutex> l(grpc_mutex_);
    if (is_closed_.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    if (terminated_ || stream_eof_) return;
    if (rpc_ == nullptr) {
      l.unlock();
      context_->TryCancel();
      return;
    }
    if (start_pending_) {
      cancel_requested_ = true;
      stream_eof_ = true;
      pending_close_reason_.reset();
      pending_open_response_.reset();
      cancel_unstarted = true;
    } else if (!write_in_flight_.exchange(true, std::memory_order_acq_rel)) {
      closing_write_sent_ = true;
      write_pending_ = true;
      current_write_request_.Clear();
      PopulateCloseSessionRequest(
          current_write_request_.mutable_close_session(), reason);
      close_req = current_write_request_;
      self = shared_from_this();
    } else {
      pending_close_reason_ = reason;
      return;
    }
  }

  if (cancel_unstarted) {
    context_->TryCancel();
    rpc_->Cancel();
    MaybeFinish();
    return;
  }

  rpc_->Write(close_req, grpc::WriteOptions{}.set_last_message())
      .then([self = std::move(self)](future<bool> f) {
        self->OnWriteDone(f.get());
      });
}

void SessionStream::Cancel() {
  bool should_cancel_rpc = false;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    is_closed_.store(true, std::memory_order_release);
    cancel_requested_ = true;
    stream_eof_ = true;
    pending_close_reason_.reset();
    pending_open_response_.reset();
    should_cancel_rpc = (rpc_ != nullptr && !terminated_);
  }
  context_->TryCancel();
  if (should_cancel_rpc) {
    rpc_->Cancel();
    MaybeFinish();
  }
}

void SessionStream::StartNextRead() {
  std::shared_ptr<SessionStream> self;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    if (rpc_ == nullptr || read_pending_ || stream_eof_ || cancel_requested_ ||
        terminated_) {
      return;
    }
    read_pending_ = true;
    self = shared_from_this();
  }
  rpc_->Read().then(
      [self = std::move(self)](
          future<std::optional<google::bigtable::v2::SessionResponse>> f) {
        self->OnReadDone(f.get());
      });
}

void SessionStream::OnReadDone(
    std::optional<google::bigtable::v2::SessionResponse> resp) {
  if (!resp.has_value()) {
    bool need_cancel_write = false;
    {
      std::lock_guard<std::mutex> l(grpc_mutex_);
      read_pending_ = false;
      stream_eof_ = true;
      pending_open_response_.reset();
      need_cancel_write = (write_pending_ && rpc_ != nullptr);
    }
    if (need_cancel_write) {
      rpc_->Cancel();
    }
    MaybeFinish();
    return;
  }

  std::optional<google::cloud::RpcMetadata> req_metadata;
  bool defer_open_session = false;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    read_pending_ = false;
    if (!initial_metadata_delivered_.exchange(true,
                                              std::memory_order_acq_rel) &&
        rpc_ != nullptr) {
      req_metadata = rpc_->GetRequestMetadata();
    }
    if (resp->has_open_session() && open_write_in_flight_) {
      pending_open_response_ = resp->open_session();
      defer_open_session = true;
    }
  }

  if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
    if (req_metadata.has_value()) {
      listener->OnInitialMetadata(req_metadata->headers);
    }
    if (IsKnownSessionResponseFrame(*resp)) {
      listener->OnHeartbeat();
    }
    if (!defer_open_session) {
      if (resp->has_open_session()) {
        listener->OnSessionReady(resp->open_session());
      } else {
        listener->OnMessage(std::move(*resp));
      }
    }
  }

  if (!defer_open_session) {
    StartNextRead();
  }
  MaybeFinish();
}

SessionStream::WriteDoneActions SessionStream::HandleWriteFailureLocked() {
  WriteDoneActions actions;
  stream_eof_ = true;
  open_write_in_flight_ = false;
  current_write_request_.Clear();
  write_in_flight_.store(false, std::memory_order_release);
  pending_open_response_.reset();
  pending_close_reason_.reset();
  actions.need_cancel_on_fail = (read_pending_ && rpc_ != nullptr);
  return actions;
}

SessionStream::WriteDoneActions SessionStream::HandleWriteSuccessLocked() {
  WriteDoneActions actions;
  if (pending_close_reason_.has_value() && !stream_eof_ && !terminated_ &&
      rpc_ != nullptr) {
    google::bigtable::v2::CloseSessionRequest::CloseSessionReason const reason =
        *pending_close_reason_;
    pending_close_reason_.reset();
    closing_write_sent_ = true;
    write_pending_ = true;
    current_write_request_.Clear();
    PopulateCloseSessionRequest(current_write_request_.mutable_close_session(),
                                reason);
    actions.close_request = current_write_request_;
    actions.close_self = shared_from_this();
  } else {
    current_write_request_.Clear();
    write_in_flight_.store(false, std::memory_order_release);
  }

  if (open_write_in_flight_) {
    open_write_in_flight_ = false;
    actions.resume_deferred_read = pending_open_response_.has_value();
    if (stream_eof_ || terminated_ ||
        is_closed_.load(std::memory_order_acquire)) {
      pending_open_response_.reset();
    } else if (pending_open_response_.has_value()) {
      actions.ready_open_response = std::move(*pending_open_response_);
      pending_open_response_.reset();
    }
  }
  actions.should_try_cancel = is_closed_.load(std::memory_order_acquire) &&
                              !closing_write_sent_ && rpc_ != nullptr;
  return actions;
}

void SessionStream::OnWriteDone(bool ok) {
  WriteDoneActions actions;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    write_pending_ = false;
    actions = ok ? HandleWriteSuccessLocked() : HandleWriteFailureLocked();
  }

  if (actions.need_cancel_on_fail && rpc_ != nullptr) {
    rpc_->Cancel();
  }
  if (actions.close_self != nullptr) {
    rpc_->Write(actions.close_request, grpc::WriteOptions{}.set_last_message())
        .then([self = std::move(actions.close_self)](future<bool> f) {
          self->OnWriteDone(f.get());
        });
  }
  if (actions.should_try_cancel) {
    context_->TryCancel();
    if (rpc_ != nullptr) rpc_->Cancel();
  }

  if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
    listener->OnWriteDone(ok);
    if (actions.ready_open_response.has_value() &&
        !is_closed_.load(std::memory_order_acquire)) {
      listener->OnSessionReady(*actions.ready_open_response);
    }
  }

  if (actions.resume_deferred_read) {
    StartNextRead();
  }
  MaybeFinish();
}

void SessionStream::MaybeFinish() {
  std::shared_ptr<SessionStream> self;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    if (!stream_eof_ || start_pending_ || read_pending_ || write_pending_ ||
        finish_issued_ || rpc_ == nullptr) {
      return;
    }
    finish_issued_ = true;
    self = shared_from_this();
  }
  rpc_->Finish().then([self = std::move(self)](future<Status> f) {
    self->OnFinishDone(f.get());
  });
}

void SessionStream::OnFinishDone(google::cloud::Status status) {
  std::shared_ptr<SessionStream> self_keep_alive;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    terminated_ = true;
    is_closed_.store(true, std::memory_order_release);
    pending_open_response_.reset();
    pending_close_reason_.reset();
    cq_.reset();
    self_keep_alive = std::move(self_);
    self_.reset();
  }

  if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
    listener->OnClosed(std::move(status));
  }
}

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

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
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/url_encode.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "google/bigtable/v2/bigtable.grpc.pb.h"
#include <google/protobuf/unknown_field_set.h>
#include <atomic>
#include <iterator>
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
  // Forward-compatibility tag for `SessionResponse.peer_load_info`
  // (`PeerLoadInfo`), treated as stream activity before field 8 is present in
  // the generated proto definition.
  constexpr int kPeerLoadInfoFieldNumber = 8;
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
    if (unknown_fields.field(i).number() == kPeerLoadInfoFieldNumber) {
      return true;
    }
  }
  return false;
}

std::multimap<std::string, std::string> ExtractServerInitialMetadata(
    grpc::ClientContext const& context) {
  std::multimap<std::string, std::string> metadata;
  std::multimap<std::string, std::string>::iterator hint = metadata.end();
  for (auto const& kv : context.GetServerInitialMetadata()) {
    std::string key(kv.first.data(), kv.first.size());
    std::string value(kv.second.data(), kv.second.size());
    hint = std::next(
        metadata.emplace_hint(hint, std::move(key), std::move(value)));
  }
  return metadata;
}

google::bigtable::v2::FeatureFlags ResolveFeatureFlags(
    SessionStream::OpenConfig const& open_config) {
  if (open_config.feature_flags.has_value()) {
    return *open_config.feature_flags;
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
    google::bigtable::v2::OpenTableRequest::Permission permission) {
  context.AddMetadata("bigtable-features",
                      google::cloud::internal::UrlsafeBase64EncodeWithPadding(
                          feature_flags.SerializeAsString()));

  bool has_request_params_override = false;
  if (refresh_config.has_value()) {
    for (google::bigtable::v2::SessionRefreshConfig::Metadata const& meta :
         refresh_config->metadata()) {
      if (meta.key().empty()) continue;
      std::string key = absl::AsciiStrToLower(meta.key());
      if (key == "x-goog-request-params") {
        has_request_params_override = true;
      }
      context.AddMetadata(key, meta.value());
    }
  }

  if (!has_request_params_override) {
    context.AddMetadata("x-goog-request-params",
                        BuildRequestParamsHeader(open_config, table_name,
                                                 app_profile_id, permission));
  }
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
    open_payload.set_authorized_view_name(table_name);
    open_payload.set_app_profile_id(app_profile_id);
    open_payload.set_permission(*open_config.authorized_view_permission);
    if (!open_payload.SerializeToString(open_request.mutable_payload())) {
      ::google::cloud::bigtable_internal::sessions::internal::LogVerboseWarning(
          1, "SessionStream",
          "Failed to serialize OpenAuthorizedViewRequest payload");
    }
    return open_request;
  }
  if (open_config.materialized_view_permission.has_value()) {
    google::bigtable::v2::OpenMaterializedViewRequest open_payload;
    open_payload.set_materialized_view_name(table_name);
    open_payload.set_app_profile_id(app_profile_id);
    open_payload.set_permission(*open_config.materialized_view_permission);
    if (!open_payload.SerializeToString(open_request.mutable_payload())) {
      ::google::cloud::bigtable_internal::sessions::internal::LogVerboseWarning(
          1, "SessionStream",
          "Failed to serialize OpenMaterializedViewRequest payload");
    }
    return open_request;
  }
  if (!pre_serialized_open_payload.empty()) {
    open_request.set_payload(pre_serialized_open_payload);
    return open_request;
  }
  google::bigtable::v2::OpenTableRequest open_payload;
  open_payload.set_table_name(table_name);
  open_payload.set_app_profile_id(app_profile_id);
  open_payload.set_permission(permission);
  if (!open_payload.SerializeToString(open_request.mutable_payload())) {
    ::google::cloud::bigtable_internal::sessions::internal::LogVerboseWarning(
        1, "SessionStream", "Failed to serialize OpenTableRequest payload");
  }
  return open_request;
}

SessionStream::StreamFactory MakeRawStubStreamFactory(
    google::bigtable::v2::Bigtable::StubInterface* stub,
    SessionStream::OpenConfig const& open_config) {
  if (stub == nullptr) return nullptr;
  bool const is_av = open_config.authorized_view_permission.has_value();
  bool const is_mv = open_config.materialized_view_permission.has_value();
  return [stub, is_av, is_mv](google::cloud::CompletionQueue const& cq,
                              std::shared_ptr<grpc::ClientContext> context) {
    google::cloud::internal::ImmutableOptions opts =
        google::cloud::internal::SaveCurrentOptions();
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

SessionStream::SessionStream(
    StreamFactory stream_factory,
    google::bigtable::v2::Bigtable::StubInterface* stub_tag,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq)
    : context_(std::make_shared<grpc::ClientContext>()),
      stream_factory_(std::move(stream_factory)),
      stub_(stub_tag),
      listener_(std::move(listener)),
      cq_(std::move(cq)) {}

bool SessionStream::IsClosingOrClosedLocked() const {
  return is_closed_ || cancel_requested_ || stream_eof_ || terminated_;
}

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
    google::bigtable::v2::Bigtable::StubInterface* stub_tag) {
  std::shared_ptr<SessionStream> stream(new SessionStream(
      std::move(stream_factory), stub_tag, std::move(listener), std::move(cq)));
  stream->refresh_config_ = std::move(refresh_config);
  stream->metadata_hook_ = std::move(metadata_hook);
  stream->open_config_ = std::move(open_config);
  return stream;
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::StubInterface* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq) {
  return Create(stub, std::move(listener), std::move(cq), std::nullopt, nullptr,
                OpenConfig{});
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::StubInterface* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config) {
  return Create(stub, std::move(listener), std::move(cq),
                std::move(refresh_config), nullptr, OpenConfig{});
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::StubInterface* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
    MetadataHook metadata_hook) {
  return Create(stub, std::move(listener), std::move(cq),
                std::move(refresh_config), std::move(metadata_hook),
                OpenConfig{});
}

std::shared_ptr<SessionStream> SessionStream::Create(
    google::bigtable::v2::Bigtable::StubInterface* stub,
    std::weak_ptr<SessionStreamListener> listener,
    google::cloud::CompletionQueue cq,
    std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config,
    MetadataHook metadata_hook, OpenConfig open_config) {
  // Defer building the raw-stub StreamFactory until StartOpen() so updates via
  // set_open_config() or set_feature_flags() determine the RPC method and
  // headers consistently.
  return Create(nullptr, std::move(listener), std::move(cq),
                std::move(refresh_config), std::move(metadata_hook),
                std::move(open_config), stub);
}

void SessionStream::StartOpen(
    std::string_view table_name, std::string_view app_profile_id,
    google::bigtable::v2::OpenTableRequest::Permission permission) {
  std::shared_ptr<grpc::ClientContext> context;
  OpenConfig open_config;
  std::optional<google::bigtable::v2::SessionRefreshConfig> refresh_config;
  std::string pre_serialized_open_payload;
  MetadataHook metadata_hook;
  StreamFactory factory;
  google::bigtable::v2::Bigtable::StubInterface* stub = nullptr;
  std::optional<google::cloud::CompletionQueue> cq;
  google::bigtable::v2::FeatureFlags feature_flags;
  {
    std::unique_lock<std::mutex> l(grpc_mutex_);
    if (is_closed_ || cancel_requested_ || terminated_ || started_) {
      bool const notify_closed = !started_ && !terminated_;
      std::optional<google::cloud::CompletionQueue> cq_to_release;
      if (notify_closed) {
        terminated_ = true;
        cq_to_release = std::move(cq_);
        cq_.reset();
      }
      l.unlock();
      cq_to_release.reset();
      if (notify_closed) {
        if (std::shared_ptr<SessionStreamListener> listener =
                listener_.lock()) {
          listener->OnClosed(google::cloud::internal::CancelledError(
              "SessionStream closed before open", GCP_ERROR_INFO()));
        }
      }
      return;
    }
    started_ = true;
    context = context_;
    open_config = open_config_;
    refresh_config = refresh_config_;
    pre_serialized_open_payload = pre_serialized_open_payload_;
    metadata_hook = metadata_hook_;
    factory = stream_factory_;
    stub = stub_;
    cq = cq_;
    feature_flags = ResolveFeatureFlags(open_config);
    AttachOpenMetadata(*context, open_config, refresh_config, feature_flags,
                       table_name, app_profile_id, permission);
  }

  if (metadata_hook != nullptr) {
    metadata_hook(*context);
  }

  google::bigtable::v2::OpenSessionRequest open_request =
      BuildOpenSessionRequest(open_config, refresh_config, feature_flags,
                              pre_serialized_open_payload, table_name,
                              app_profile_id, permission);

  auto fail_before_start = [&](google::cloud::Status status) {
    std::optional<google::cloud::CompletionQueue> cq_to_release;
    {
      std::lock_guard<std::mutex> l(grpc_mutex_);
      terminated_ = true;
      pending_open_request_.Clear();
      cq_to_release = std::move(cq_);
      cq_.reset();
    }
    cq.reset();
    cq_to_release.reset();
    if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
      listener->OnClosed(std::move(status));
    }
  };

  bool closed_before_factory = false;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    closed_before_factory = is_closed_ || cancel_requested_ || terminated_;
  }
  if (closed_before_factory) {
    fail_before_start(google::cloud::internal::CancelledError(
        "SessionStream closed before open", GCP_ERROR_INFO()));
    return;
  }

  if (factory == nullptr && stub != nullptr) {
    factory = MakeRawStubStreamFactory(stub, open_config);
  }
  if (factory == nullptr || !cq.has_value()) {
    fail_before_start(google::cloud::internal::UnavailableError(
        "SessionStream has no stream factory", GCP_ERROR_INFO()));
    return;
  }

  std::unique_ptr<AsyncBidiStream> rpc = factory(*cq, context);
  if (rpc == nullptr) {
    fail_before_start(google::cloud::internal::UnavailableError(
        "Failed to create session stream", GCP_ERROR_INFO()));
    return;
  }

  std::shared_ptr<SessionStream> self;
  bool closed_during_factory = false;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    if (is_closed_ || cancel_requested_ || terminated_) {
      closed_during_factory = true;
    } else {
      rpc_ = std::move(rpc);
      pending_open_request_.Clear();
      *pending_open_request_.mutable_open_session() = std::move(open_request);
      open_write_in_flight_ = true;
      write_in_flight_.store(true, std::memory_order_release);
      self_ = shared_from_this();
      start_pending_ = true;
      self = self_;
    }
  }
  if (closed_during_factory) {
    context->TryCancel();
    rpc->Cancel();
    fail_before_start(google::cloud::internal::CancelledError(
        "SessionStream closed before open", GCP_ERROR_INFO()));
    return;
  }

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
    if (!ok || cancel_requested_ || is_closed_ || stream_eof_) {
      stream_eof_ = true;
      open_write_in_flight_ = false;
      pending_open_request_.Clear();
      write_in_flight_.store(false, std::memory_order_release);
      pending_open_response_.reset();
      pending_close_reason_.reset();
      should_cancel = ok && (cancel_requested_ || is_closed_);
    } else {
      open_req = std::move(pending_open_request_);
      pending_open_request_.Clear();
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
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    if (is_closed_ || stream_eof_ || terminated_) {
      return google::cloud::internal::UnavailableError(
          "SessionStream is closed", GCP_ERROR_INFO());
    }
    if (write_in_flight_.exchange(true, std::memory_order_acq_rel)) {
      return google::cloud::internal::UnavailableError(
          "A write is already in flight on this stream", GCP_ERROR_INFO());
    }
    if (rpc_ == nullptr || start_pending_) {
      write_in_flight_.store(false, std::memory_order_release);
      return google::cloud::internal::UnavailableError(
          "SessionStream is not started", GCP_ERROR_INFO());
    }
    write_pending_ = true;
    self = shared_from_this();
  }

  rpc_->Write(request, grpc::WriteOptions{})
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
    if (is_closed_) {
      return;
    }
    is_closed_ = true;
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
      write_pending_ = true;
      PopulateCloseSessionRequest(close_req.mutable_close_session(), reason);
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
    is_closed_ = true;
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
    {
      std::lock_guard<std::mutex> l(grpc_mutex_);
      read_pending_ = false;
      stream_eof_ = true;
      pending_open_response_.reset();
      pending_close_reason_.reset();
    }
    // Drain any in-flight write without cancelling so Finish() preserves the
    // server status.
    MaybeFinish();
    return;
  }

  std::optional<std::multimap<std::string, std::string>> initial_metadata;
  bool defer_open_session = false;
  bool deliver_open_session = false;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    read_pending_ = false;
    if (!initial_metadata_delivered_ && rpc_ != nullptr) {
      initial_metadata_delivered_ = true;
      initial_metadata = ExtractServerInitialMetadata(*context_);
    }
    if (resp->has_open_session() && !IsClosingOrClosedLocked()) {
      if (open_write_in_flight_) {
        pending_open_response_ = resp->open_session();
        defer_open_session = true;
      } else {
        deliver_open_session = true;
      }
    }
  }

  if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
    if (initial_metadata.has_value()) {
      listener->OnInitialMetadata(*initial_metadata);
    }
    if (IsKnownSessionResponseFrame(*resp)) {
      listener->OnHeartbeat();
    }
    if (resp->has_open_session()) {
      if (deliver_open_session) {
        bool can_deliver = false;
        {
          std::lock_guard<std::mutex> l(grpc_mutex_);
          can_deliver = !IsClosingOrClosedLocked();
        }
        if (can_deliver) {
          listener->OnSessionReady(resp->open_session());
        }
      }
    } else {
      listener->OnMessage(std::move(*resp));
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
  write_in_flight_.store(false, std::memory_order_release);
  pending_open_response_.reset();
  pending_close_reason_.reset();
  // Drain any in-flight read without cancelling so Finish() preserves the
  // server status.
  return actions;
}

SessionStream::WriteDoneActions SessionStream::HandleWriteSuccessLocked() {
  WriteDoneActions actions;
  if (pending_close_reason_.has_value() && !stream_eof_ && !cancel_requested_ &&
      !terminated_ && rpc_ != nullptr) {
    google::bigtable::v2::CloseSessionRequest::CloseSessionReason const reason =
        *pending_close_reason_;
    pending_close_reason_.reset();
    write_pending_ = true;
    PopulateCloseSessionRequest(actions.close_request.mutable_close_session(),
                                reason);
    actions.close_self = shared_from_this();
  } else {
    write_in_flight_.store(false, std::memory_order_release);
  }

  if (open_write_in_flight_) {
    open_write_in_flight_ = false;
    actions.resume_deferred_read = pending_open_response_.has_value();
    if (IsClosingOrClosedLocked()) {
      pending_open_response_.reset();
    } else if (pending_open_response_.has_value()) {
      actions.ready_open_response = std::move(*pending_open_response_);
      pending_open_response_.reset();
    }
  }
  return actions;
}

void SessionStream::OnWriteDone(bool ok) {
  WriteDoneActions actions;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    write_pending_ = false;
    actions = ok ? HandleWriteSuccessLocked() : HandleWriteFailureLocked();
  }

  if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
    listener->OnWriteDone(ok);
    if (actions.ready_open_response.has_value()) {
      bool can_deliver = false;
      {
        std::lock_guard<std::mutex> l(grpc_mutex_);
        can_deliver = !IsClosingOrClosedLocked();
      }
      if (can_deliver) {
        listener->OnSessionReady(*actions.ready_open_response);
      }
    }
  }

  if (actions.resume_deferred_read) {
    StartNextRead();
  }
  if (actions.close_self != nullptr) {
    bool cancelled = false;
    {
      std::lock_guard<std::mutex> l(grpc_mutex_);
      if (cancel_requested_) {
        cancelled = true;
        write_pending_ = false;
        write_in_flight_.store(false, std::memory_order_release);
      }
    }
    if (!cancelled) {
      rpc_->Write(actions.close_request,
                  grpc::WriteOptions{}.set_last_message())
          .then([self = std::move(actions.close_self)](future<bool> f) {
            self->OnWriteDone(f.get());
          });
    }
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
  std::optional<google::cloud::CompletionQueue> cq_to_release;
  {
    std::lock_guard<std::mutex> l(grpc_mutex_);
    terminated_ = true;
    is_closed_ = true;
    pending_open_response_.reset();
    pending_close_reason_.reset();
    pending_open_request_.Clear();
    cq_to_release = std::move(cq_);
    cq_.reset();
    self_keep_alive = std::move(self_);
    self_.reset();
  }
  cq_to_release.reset();

  if (std::shared_ptr<SessionStreamListener> listener = listener_.lock()) {
    listener->OnClosed(std::move(status));
  }
}

}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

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
#include "google/cloud/bigtable/internal/sessions/transport/peer_info.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "absl/strings/escaping.h"
#include "google/bigtable/v2/peer_info.pb.h"
#include "google/bigtable/v2/session.pb.h"
#include <google/protobuf/unknown_field_set.h>
#include <gmock/gmock.h>
#include <condition_variable>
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

using ::google::bigtable::v2::CloseSessionRequest;
using ::google::bigtable::v2::OpenAuthorizedViewRequest;
using ::google::bigtable::v2::OpenMaterializedViewRequest;
using ::google::bigtable::v2::OpenSessionResponse;
using ::google::bigtable::v2::OpenTableRequest;
using ::google::bigtable::v2::SessionRefreshConfig;
using ::google::bigtable::v2::SessionRequest;
using ::google::bigtable::v2::SessionResponse;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::testing::Contains;
using ::testing::Pair;
using ::testing::Return;

class MockStreamListenerForTest : public SessionStreamListener {
 public:
  void OnInitialMetadata(
      std::multimap<std::string, std::string> const& metadata) override {
    std::lock_guard<std::mutex> l(mu_);
    initial_metadata_calls_++;
    last_initial_metadata_ = metadata;
    cv_.notify_all();
  }

  void OnSessionReady(OpenSessionResponse const&) override {
    std::lock_guard<std::mutex> l(mu_);
    session_ready_calls_++;
    cv_.notify_all();
  }

  void OnMessage(SessionResponse) override {
    std::lock_guard<std::mutex> l(mu_);
    message_calls_++;
    cv_.notify_all();
  }

  void OnHeartbeat() override {
    std::lock_guard<std::mutex> l(mu_);
    heartbeat_calls_++;
    cv_.notify_all();
  }

  void OnWriteDone(bool ok) override {
    std::lock_guard<std::mutex> l(mu_);
    write_done_calls_++;
    last_write_ok_ = ok;
    cv_.notify_all();
  }

  void OnClosed(google::cloud::Status status) override {
    std::lock_guard<std::mutex> l(mu_);
    closed_calls_++;
    last_status_ = std::move(status);
    cv_.notify_all();
  }

  void WaitForInitialMetadata(int expected) {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l,
             [this, expected] { return initial_metadata_calls_ >= expected; });
  }

  void WaitForSessionReady(int expected) {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l, [this, expected] { return session_ready_calls_ >= expected; });
  }

  void WaitForMessage(int expected) {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l, [this, expected] { return message_calls_ >= expected; });
  }

  void WaitForWriteDone(int expected) {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l, [this, expected] { return write_done_calls_ >= expected; });
  }

  void WaitForClosed(int expected) {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l, [this, expected] { return closed_calls_ >= expected; });
  }

  std::mutex mu_;
  std::condition_variable cv_;
  int initial_metadata_calls_ = 0;
  int session_ready_calls_ = 0;
  int message_calls_ = 0;
  int heartbeat_calls_ = 0;
  int write_done_calls_ = 0;
  int closed_calls_ = 0;
  bool last_write_ok_ = false;
  std::multimap<std::string, std::string> last_initial_metadata_;
  google::cloud::Status last_status_;
};

class MockAsyncBidiStream
    : public google::cloud::AsyncStreamingReadWriteRpc<SessionRequest,
                                                       SessionResponse> {
 public:
  MOCK_METHOD(void, Cancel, (), (override));
  MOCK_METHOD(future<bool>, Start, (), (override));
  MOCK_METHOD(future<bool>, StartWithCorkedInitialMetadata, (), (override));
  MOCK_METHOD(future<std::optional<SessionResponse>>, Read, (), (override));
  MOCK_METHOD(future<bool>, Write, (SessionRequest const&, grpc::WriteOptions),
              (override));
  MOCK_METHOD(future<bool>, WritesDone, (), (override));
  MOCK_METHOD(future<Status>, Finish, (), (override));
  MOCK_METHOD(RpcMetadata, GetRequestMetadata, (), (const, override));
};

class TestableSessionStream : public SessionStream {
 public:
  explicit TestableSessionStream(std::weak_ptr<SessionStreamListener> listener)
      : SessionStream(nullptr, nullptr, std::move(listener),
                      google::cloud::CompletionQueue{}) {}

  grpc::ClientContext& client_context() { return *context_; }

  void ExecuteOnReadDone(std::optional<SessionResponse> resp) {
    bool const old_closed = is_closed_.load();
    is_closed_.store(true);
    OnReadDone(std::move(resp));
    is_closed_.store(old_closed);
  }

  void ExecuteOnWriteDone(bool ok) { OnWriteDone(ok); }

  void ExecuteOnFinishDone(Status status) { OnFinishDone(std::move(status)); }

  void SetClosed(bool closed) { is_closed_.store(closed); }
  void SetWriteInFlight(bool in_flight) { write_in_flight_.store(in_flight); }
  void SetOpenWriteInFlight(bool in_flight) {
    open_write_in_flight_ = in_flight;
  }
  SessionRequest const& current_write_request() const {
    return current_write_request_;
  }
  void SetRefreshConfig(SessionRefreshConfig cfg) {
    refresh_config_ = std::move(cfg);
  }
  void SetMetadataHook(MetadataHook hook) { metadata_hook_ = std::move(hook); }
  void ExecuteStartOpen() {
    StartOpen("projects/p/instances/i/tables/t", "default",
              OpenTableRequest::PERMISSION_READ);
  }
  void ExecuteStartOpenWithName(std::string_view resource_name,
                                std::string_view app_profile_id) {
    StartOpen(resource_name, app_profile_id, OpenTableRequest::PERMISSION_READ);
  }
  void OpenWithFactory(StreamFactory factory) {
    stream_factory_ = std::move(factory);
    StartOpen("projects/p/instances/i/tables/t", "default",
              OpenTableRequest::PERMISSION_READ);
  }
};

class SessionStreamTest : public ::testing::Test {
 protected:
  void SetUp() override {
    listener_ = std::make_shared<MockStreamListenerForTest>();
    stream_ = std::make_shared<TestableSessionStream>(listener_);
  }

  std::shared_ptr<MockStreamListenerForTest> listener_;
  std::shared_ptr<TestableSessionStream> stream_;
};

TEST_F(SessionStreamTest, WriteRejectsWhenStreamClosedNotStartedOrBusy) {
  EXPECT_THAT(stream_->Write(SessionRequest()),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_FALSE(stream_->write_in_flight());

  stream_->SetClosed(true);
  EXPECT_THAT(stream_->Write(SessionRequest()),
              StatusIs(StatusCode::kUnavailable));

  stream_->SetClosed(false);
  stream_->SetWriteInFlight(true);
  EXPECT_THAT(stream_->Write(SessionRequest()),
              StatusIs(StatusCode::kUnavailable));
}

TEST_F(SessionStreamTest, CloseGracefullySkipsWhenAlreadyClosed) {
  stream_->SetClosed(true);
  stream_->Close(CloseSessionRequest::CLOSE_SESSION_REASON_UNSET);
  EXPECT_EQ(listener_->closed_calls_, 0);
}

TEST_F(SessionStreamTest, RoutesReadDoneSessionReadyEnvelope) {
  SessionResponse resp;
  resp.mutable_open_session();

  stream_->ExecuteOnReadDone(std::nullopt);
  EXPECT_EQ(listener_->session_ready_calls_, 0);
  EXPECT_EQ(listener_->heartbeat_calls_, 0);

  stream_->ExecuteOnReadDone(resp);
  listener_->WaitForSessionReady(1);
  EXPECT_EQ(listener_->session_ready_calls_, 1);
  EXPECT_EQ(listener_->message_calls_, 0);
  EXPECT_EQ(listener_->heartbeat_calls_, 1);
}

TEST_F(SessionStreamTest, RoutesReadDoneStandardMessageEnvelope) {
  SessionResponse resp;
  resp.mutable_heartbeat();

  stream_->ExecuteOnReadDone(resp);
  listener_->WaitForMessage(1);
  EXPECT_EQ(listener_->session_ready_calls_, 0);
  EXPECT_EQ(listener_->message_calls_, 1);
  EXPECT_EQ(listener_->heartbeat_calls_, 1);
}

TEST_F(SessionStreamTest, RoutesWriteDoneStateReclamation) {
  stream_->SetWriteInFlight(true);
  stream_->ExecuteOnWriteDone(true);
  listener_->WaitForWriteDone(1);
  EXPECT_EQ(listener_->write_done_calls_, 1);
  EXPECT_TRUE(listener_->last_write_ok_);
  EXPECT_FALSE(stream_->write_in_flight());
}

TEST_F(SessionStreamTest, RoutesOnFinishTerminalStatusMappings) {
  stream_->ExecuteOnFinishDone(Status{});
  listener_->WaitForClosed(1);
  EXPECT_EQ(listener_->closed_calls_, 1);
  EXPECT_TRUE(listener_->last_status_.ok());

  stream_->ExecuteOnFinishDone(
      google::cloud::internal::PermissionDeniedError("Access rejected"));
  listener_->WaitForClosed(2);
  EXPECT_EQ(listener_->closed_calls_, 2);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(SessionStreamTest, CancelBeforeStartOpenNotifiesOnClosedWithoutLeak) {
  stream_->Cancel();
  stream_->ExecuteStartOpen();
  listener_->WaitForClosed(1);
  EXPECT_EQ(listener_->closed_calls_, 1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kCancelled));
}

TEST_F(SessionStreamTest, DefersOpenSessionReadyUntilOpenWriteCompletes) {
  stream_->SetOpenWriteInFlight(true);
  stream_->SetWriteInFlight(true);

  SessionResponse resp;
  resp.mutable_open_session();
  stream_->ExecuteOnReadDone(resp);
  EXPECT_EQ(listener_->session_ready_calls_, 0);
  EXPECT_EQ(listener_->heartbeat_calls_, 1);

  stream_->ExecuteOnWriteDone(true);
  listener_->WaitForSessionReady(1);
  EXPECT_EQ(listener_->session_ready_calls_, 1);
}

TEST_F(SessionStreamTest, FullAsyncBidiStreamLifecycleDrainsBeforeFinish) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  google::bigtable::v2::PeerInfo proto_peer;
  proto_peer.set_application_frontend_id(4242);
  proto_peer.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_DIRECT_ACCESS);
  RpcMetadata server_metadata;
  server_metadata.headers.emplace(
      "bigtable-peer-info",
      absl::WebSafeBase64Escape(proto_peer.SerializeAsString()));

  promise<std::optional<SessionResponse>> read1;
  promise<std::optional<SessionResponse>> read2;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, GetRequestMetadata).WillOnce(Return(server_metadata));
  EXPECT_CALL(*raw, Write)
      .WillOnce([](SessionRequest const& req, grpc::WriteOptions opts) {
        EXPECT_TRUE(req.has_open_session());
        EXPECT_FALSE(opts.is_last_message());
        return make_ready_future(true);
      })
      .WillOnce([](SessionRequest const& req, grpc::WriteOptions opts) {
        EXPECT_TRUE(req.has_virtual_rpc());
        EXPECT_FALSE(opts.is_last_message());
        return make_ready_future(true);
      })
      .WillOnce([](SessionRequest const& req, grpc::WriteOptions opts) {
        EXPECT_TRUE(req.has_close_session());
        EXPECT_EQ(req.close_session().reason(),
                  CloseSessionRequest::CLOSE_SESSION_REASON_USER);
        EXPECT_TRUE(opts.is_last_message());
        return make_ready_future(true);
      });
  EXPECT_CALL(*raw, Read)
      .WillOnce(Return(read1.get_future()))
      .WillOnce(Return(read2.get_future()));
  EXPECT_CALL(*raw, Finish).WillOnce(Return(make_ready_future(Status{})));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  stream_->OpenWithFactory(
      [rpc_holder](google::cloud::CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&) {
        return std::move(*rpc_holder);
      });

  SessionResponse open_resp;
  open_resp.mutable_open_session();
  read1.set_value(open_resp);
  listener_->WaitForInitialMetadata(1);
  listener_->WaitForSessionReady(1);

  transport::PeerInfo const parsed =
      transport::PeerInfo::FromHeaders(listener_->last_initial_metadata_);
  EXPECT_TRUE(parsed.present_in_headers);
  EXPECT_EQ(parsed.application_frontend_id, 4242);
  EXPECT_TRUE(parsed.IsDirectAccess());

  SessionRequest vrpc_req;
  vrpc_req.mutable_virtual_rpc()->set_rpc_id(7);
  EXPECT_STATUS_OK(stream_->Write(std::move(vrpc_req)));

  stream_->Close(CloseSessionRequest::CLOSE_SESSION_REASON_USER);
  read2.set_value(std::nullopt);
  listener_->WaitForClosed(1);
  EXPECT_STATUS_OK(listener_->last_status_);
}

TEST_F(SessionStreamTest, CloseDuringInFlightWriteQueuesCloseSessionRequest) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  promise<bool> open_write;
  promise<std::optional<SessionResponse>> read1;
  promise<std::optional<SessionResponse>> read2;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, GetRequestMetadata).WillOnce(Return(RpcMetadata{}));
  EXPECT_CALL(*raw, Write)
      .WillOnce([&](SessionRequest const& req, grpc::WriteOptions) {
        EXPECT_TRUE(req.has_open_session());
        return open_write.get_future();
      })
      .WillOnce([](SessionRequest const& req, grpc::WriteOptions opts) {
        EXPECT_TRUE(req.has_close_session());
        EXPECT_EQ(req.close_session().reason(),
                  CloseSessionRequest::CLOSE_SESSION_REASON_GOAWAY);
        EXPECT_TRUE(opts.is_last_message());
        return make_ready_future(true);
      });
  EXPECT_CALL(*raw, Read)
      .WillOnce(Return(read1.get_future()))
      .WillOnce(Return(read2.get_future()));
  EXPECT_CALL(*raw, Finish).WillOnce(Return(make_ready_future(Status{})));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  stream_->OpenWithFactory(
      [rpc_holder](google::cloud::CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&) {
        return std::move(*rpc_holder);
      });

  // OpenSessionResponse arrives before OpenSessionRequest write finishes, and
  // Close() is called while open write is still in flight.
  SessionResponse open_resp;
  open_resp.mutable_open_session();
  read1.set_value(open_resp);
  stream_->Close(CloseSessionRequest::CLOSE_SESSION_REASON_GOAWAY);

  // Completing the open write sends the queued CloseSessionRequest, skips
  // OnSessionReady (stream already closing), and resumes Read() to drain EOF.
  open_write.set_value(true);
  EXPECT_EQ(listener_->session_ready_calls_, 0);

  read2.set_value(std::nullopt);
  listener_->WaitForClosed(1);
  EXPECT_STATUS_OK(listener_->last_status_);
}

TEST_F(SessionStreamTest, StartFailureTransitionsDirectlyToFinish) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(false)));
  EXPECT_CALL(*raw, Write).Times(0);
  EXPECT_CALL(*raw, Read).Times(0);
  EXPECT_CALL(*raw, Finish)
      .WillOnce(Return(make_ready_future(
          google::cloud::internal::UnavailableError("connection refused"))));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  stream_->OpenWithFactory(
      [rpc_holder](google::cloud::CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&) {
        return std::move(*rpc_holder);
      });

  listener_->WaitForClosed(1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kUnavailable));
}

TEST_F(SessionStreamTest, WriteFailureCancelsPendingReadBeforeFinish) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  promise<bool> open_write;
  promise<std::optional<SessionResponse>> read1;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, Write).WillOnce(Return(open_write.get_future()));
  EXPECT_CALL(*raw, Read).WillOnce(Return(read1.get_future()));
  EXPECT_CALL(*raw, Cancel).Times(1);
  EXPECT_CALL(*raw, Finish)
      .WillOnce(Return(make_ready_future(
          google::cloud::internal::InternalError("write failed"))));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  stream_->OpenWithFactory(
      [rpc_holder](google::cloud::CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&) {
        return std::move(*rpc_holder);
      });

  open_write.set_value(false);
  EXPECT_EQ(listener_->closed_calls_, 0);

  read1.set_value(std::nullopt);
  listener_->WaitForClosed(1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kInternal));
}

TEST_F(SessionStreamTest, ReadEofCancelsPendingWriteBeforeFinish) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  promise<bool> open_write;
  promise<std::optional<SessionResponse>> read1;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, Write).WillOnce(Return(open_write.get_future()));
  EXPECT_CALL(*raw, Read).WillOnce(Return(read1.get_future()));
  EXPECT_CALL(*raw, Cancel).Times(1);
  EXPECT_CALL(*raw, Finish)
      .WillOnce(Return(make_ready_future(
          google::cloud::internal::UnavailableError("server closed"))));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  stream_->OpenWithFactory(
      [rpc_holder](google::cloud::CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&) {
        return std::move(*rpc_holder);
      });

  read1.set_value(std::nullopt);
  EXPECT_EQ(listener_->closed_calls_, 0);

  open_write.set_value(false);
  listener_->WaitForClosed(1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kUnavailable));
}

TEST_F(SessionStreamTest, NullStreamFactoryReturnNotifiesUnavailable) {
  stream_->OpenWithFactory(
      [](google::cloud::CompletionQueue const&,
         std::shared_ptr<grpc::ClientContext> const&) { return nullptr; });
  listener_->WaitForClosed(1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kUnavailable));
}

TEST_F(SessionStreamTest,
       StartOpenSetsProtocolVersionOneAndFeatureFlagsAndDedupesRequestParams) {
  ValidateMetadataFixture metadata_fixture;
  SessionRefreshConfig cfg;
  SessionRefreshConfig::Metadata* md = cfg.add_metadata();
  md->set_key("x-goog-request-params");
  md->set_value("custom_refresh_params=1");
  bool hook_called = false;
  stream_->SetRefreshConfig(cfg);
  stream_->SetMetadataHook([&](grpc::ClientContext& ctx) {
    hook_called = true;
    ctx.AddMetadata("x-custom-hook", "enabled");
  });
  stream_->ExecuteStartOpen();

  EXPECT_TRUE(hook_called);
  std::multimap<std::string, std::string> const headers =
      metadata_fixture.GetMetadata(stream_->client_context());
  EXPECT_THAT(headers, Contains(Pair("x-goog-request-params",
                                     "custom_refresh_params=1")));
  EXPECT_THAT(headers, Contains(Pair("x-custom-hook", "enabled")));
  EXPECT_EQ(headers.count("x-goog-request-params"), 1U);
  EXPECT_EQ(headers.count("bigtable-features"), 1U);

  SessionRequest const& req = stream_->current_write_request();
  ASSERT_TRUE(req.has_open_session());
  EXPECT_EQ(req.open_session().protocol_version(), 1);
  EXPECT_TRUE(req.open_session().flags().sessions_compatible());
  EXPECT_TRUE(req.open_session().flags().sessions_required());
  EXPECT_TRUE(req.open_session().flags().client_side_metrics_enabled());
  EXPECT_TRUE(req.open_session().flags().reverse_scans());
  EXPECT_TRUE(req.open_session().flags().last_scanned_row_responses());
}

TEST_F(SessionStreamTest, StartOpenUsesPreSerializedPayloadAndOptimizedOpen) {
  OpenTableRequest prebuilt;
  prebuilt.set_table_name("projects/p/instances/i/tables/pre");
  prebuilt.set_app_profile_id("pre-app");
  prebuilt.set_permission(OpenTableRequest::PERMISSION_READ_WRITE);
  std::string const bytes = prebuilt.SerializeAsString();

  stream_->set_pre_serialized_open_payload(bytes);
  stream_->ExecuteStartOpen();
  EXPECT_EQ(stream_->current_write_request().open_session().payload(), bytes);

  auto refreshed_stream = std::make_shared<TestableSessionStream>(listener_);
  SessionRefreshConfig refresh_cfg;
  refresh_cfg.mutable_optimized_open_request()->set_payload("optimized-bytes");
  refreshed_stream->SetRefreshConfig(std::move(refresh_cfg));
  refreshed_stream->ExecuteStartOpen();
  SessionRequest const& opt_req = refreshed_stream->current_write_request();
  EXPECT_EQ(opt_req.open_session().protocol_version(), 1);
  EXPECT_EQ(opt_req.open_session().payload(), "optimized-bytes");
}

TEST_F(SessionStreamTest,
       UnknownFrameDoesNotTriggerOnHeartbeatWhileField8PeerLoadInfoDoes) {
  SessionResponse unknown_resp;
  stream_->ExecuteOnReadDone(unknown_resp);
  listener_->WaitForMessage(1);
  EXPECT_EQ(listener_->message_calls_, 1);
  EXPECT_EQ(listener_->heartbeat_calls_, 0);

  SessionResponse peer_load_resp;
  google::protobuf::UnknownFieldSet* mutable_unknown =
      SessionResponse::GetReflection()->MutableUnknownFields(&peer_load_resp);
  mutable_unknown->AddLengthDelimited(8, "");
  stream_->ExecuteOnReadDone(peer_load_resp);
  listener_->WaitForMessage(2);
  EXPECT_EQ(listener_->message_calls_, 2);
  EXPECT_EQ(listener_->heartbeat_calls_, 1);
}

TEST_F(SessionStreamTest, StartOpenEncodesAuthorizedViewOpenPayload) {
  ValidateMetadataFixture metadata_fixture;
  SessionStream::OpenConfig open_cfg;
  open_cfg.authorized_view_permission =
      OpenAuthorizedViewRequest::PERMISSION_READ_WRITE;
  stream_->set_open_config(open_cfg);
  stream_->ExecuteStartOpenWithName(
      "projects/p/instances/i/tables/t/authorizedViews/av1", "app1");

  std::multimap<std::string, std::string> const headers =
      metadata_fixture.GetMetadata(stream_->client_context());
  EXPECT_THAT(
      headers,
      Contains(Pair("x-goog-request-params",
                    "open_session.payload.authorized_view_name=projects%2Fp"
                    "%2Finstances%2Fi%2Ftables%2Ft%2FauthorizedViews%2Fav1"
                    "&open_session.payload.app_profile_id=app1"
                    "&open_session.payload.permission=PERMISSION_READ_WRITE")));

  SessionRequest const& req = stream_->current_write_request();
  ASSERT_TRUE(req.has_open_session());
  EXPECT_EQ(req.open_session().protocol_version(), 1);
  OpenAuthorizedViewRequest payload;
  ASSERT_TRUE(payload.ParseFromString(req.open_session().payload()));
  EXPECT_EQ(payload.authorized_view_name(),
            "projects/p/instances/i/tables/t/authorizedViews/av1");
  EXPECT_EQ(payload.app_profile_id(), "app1");
  EXPECT_EQ(payload.permission(),
            OpenAuthorizedViewRequest::PERMISSION_READ_WRITE);
}

TEST_F(SessionStreamTest, StartOpenEncodesMaterializedViewOpenPayload) {
  ValidateMetadataFixture metadata_fixture;
  SessionStream::OpenConfig open_cfg;
  open_cfg.materialized_view_permission =
      OpenMaterializedViewRequest::PERMISSION_READ;
  stream_->set_open_config(open_cfg);
  stream_->ExecuteStartOpenWithName(
      "projects/p/instances/i/materializedViews/mv1", "app2");

  std::multimap<std::string, std::string> const headers =
      metadata_fixture.GetMetadata(stream_->client_context());
  EXPECT_THAT(
      headers,
      Contains(Pair("x-goog-request-params",
                    "open_session.payload.materialized_view_name=projects%2Fp"
                    "%2Finstances%2Fi%2FmaterializedViews%2Fmv1"
                    "&open_session.payload.app_profile_id=app2"
                    "&open_session.payload.permission=PERMISSION_READ")));

  SessionRequest const& req = stream_->current_write_request();
  ASSERT_TRUE(req.has_open_session());
  EXPECT_EQ(req.open_session().protocol_version(), 1);
  OpenMaterializedViewRequest payload;
  ASSERT_TRUE(payload.ParseFromString(req.open_session().payload()));
  EXPECT_EQ(payload.materialized_view_name(),
            "projects/p/instances/i/materializedViews/mv1");
  EXPECT_EQ(payload.app_profile_id(), "app2");
  EXPECT_EQ(payload.permission(), OpenMaterializedViewRequest::PERMISSION_READ);
}

TEST_F(SessionStreamTest, FactoryCreateOverloadsConstructStreams) {
  std::shared_ptr<SessionStream> s1 = SessionStream::Create(
      static_cast<google::bigtable::v2::Bigtable::Stub*>(nullptr), listener_,
      CompletionQueue{});
  ASSERT_NE(s1, nullptr);
  EXPECT_EQ(s1->stub(), nullptr);

  google::bigtable::v2::FeatureFlags custom_flags;
  custom_flags.set_direct_access_requested(true);
  std::shared_ptr<SessionStream> s2 = SessionStream::Create(
      static_cast<google::bigtable::v2::Bigtable::Stub*>(nullptr), listener_,
      CompletionQueue{}, std::nullopt, nullptr, custom_flags);
  ASSERT_NE(s2, nullptr);
  ASSERT_TRUE(s2->open_config().feature_flags.has_value());
  EXPECT_TRUE(s2->open_config().feature_flags->direct_access_requested());
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

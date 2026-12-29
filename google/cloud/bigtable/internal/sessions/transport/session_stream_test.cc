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
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "google/bigtable/v2/bigtable.grpc.pb.h"
#include "google/bigtable/v2/session.pb.h"
#include <google/protobuf/unknown_field_set.h>
#include <gmock/gmock.h>
#include <grpcpp/generic/async_generic_service.h>
#include <grpcpp/grpcpp.h>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {

class SessionStreamTestPeer {
 public:
  explicit SessionStreamTestPeer(std::shared_ptr<SessionStream> stream)
      : stream_(std::move(stream)) {}

  static SessionStreamTestPeer Create(
      std::weak_ptr<SessionStreamListener> listener) {
    return SessionStreamTestPeer(SessionStream::Create(
        SessionStream::StreamFactory{}, std::move(listener),
        google::cloud::CompletionQueue{}));
  }

  std::shared_ptr<SessionStream> const& stream() const { return stream_; }

  grpc::ClientContext& client_context() { return *stream_->context_; }

  void ExecuteOnReadDone(
      std::optional<google::bigtable::v2::SessionResponse> resp) {
    stream_->OnReadDone(std::move(resp));
  }

  void ExecuteOnWriteDone(bool ok) { stream_->OnWriteDone(ok); }

  void ExecuteOnFinishDone(Status status) {
    stream_->OnFinishDone(std::move(status));
  }

  void SetClosed(bool closed) {
    std::lock_guard<std::mutex> l(stream_->grpc_mutex_);
    stream_->is_closed_ = closed;
  }

  void SetWriteInFlight(bool in_flight) {
    stream_->write_in_flight_.store(in_flight);
  }

  void SetOpenWriteInFlight(bool in_flight) {
    std::lock_guard<std::mutex> l(stream_->grpc_mutex_);
    stream_->open_write_in_flight_ = in_flight;
  }

  void SetRefreshConfig(google::bigtable::v2::SessionRefreshConfig cfg) {
    std::lock_guard<std::mutex> l(stream_->grpc_mutex_);
    stream_->refresh_config_ = std::move(cfg);
  }

  void SetMetadataHook(SessionStream::MetadataHook hook) {
    std::lock_guard<std::mutex> l(stream_->grpc_mutex_);
    stream_->metadata_hook_ = std::move(hook);
  }

  void SetStreamFactory(SessionStream::StreamFactory factory) {
    std::lock_guard<std::mutex> l(stream_->grpc_mutex_);
    stream_->stream_factory_ = std::move(factory);
  }

  void ExecuteStartOpen() {
    stream_->StartOpen("projects/p/instances/i/tables/t", "default",
                       google::bigtable::v2::OpenTableRequest::PERMISSION_READ);
  }

  void ExecuteStartOpenWithName(std::string_view resource_name,
                                std::string_view app_profile_id) {
    stream_->StartOpen(resource_name, app_profile_id,
                       google::bigtable::v2::OpenTableRequest::PERMISSION_READ);
  }

  void OpenWithFactory(SessionStream::StreamFactory factory) {
    SetStreamFactory(std::move(factory));
    ExecuteStartOpen();
  }

 private:
  std::shared_ptr<SessionStream> stream_;
};

namespace {

using ::google::bigtable::v2::CloseSessionRequest;
using ::google::bigtable::v2::FeatureFlags;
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
using ::testing::ElementsAre;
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
    std::function<void(bool)> hook;
    {
      std::lock_guard<std::mutex> l(mu_);
      write_done_calls_++;
      last_write_ok_ = ok;
      hook = on_write_done_;
      cv_.notify_all();
    }
    if (hook != nullptr) hook(ok);
  }

  void OnClosed(google::cloud::Status status) override {
    std::function<void(google::cloud::Status const&)> hook;
    {
      std::lock_guard<std::mutex> l(mu_);
      closed_calls_++;
      last_status_ = status;
      hook = on_closed_;
      cv_.notify_all();
    }
    if (hook != nullptr) hook(status);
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
  std::function<void(bool)> on_write_done_;
  std::function<void(google::cloud::Status const&)> on_closed_;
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

SessionStream::StreamFactory MakeCapturingFactory(SessionRequest* captured) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, Write)
      .WillOnce([captured](SessionRequest const& req, grpc::WriteOptions) {
        *captured = req;
        return make_ready_future(false);
      });
  EXPECT_CALL(*raw, Read)
      .WillOnce(Return(make_ready_future(std::optional<SessionResponse>{})));
  EXPECT_CALL(*raw, Finish).WillOnce(Return(make_ready_future(Status{})));
  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  return [rpc_holder](google::cloud::CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&) {
    return std::move(*rpc_holder);
  };
}

class SessionStreamTest : public ::testing::Test {
 protected:
  void SetUp() override {
    listener_ = std::make_shared<MockStreamListenerForTest>();
    peer_ = std::make_unique<SessionStreamTestPeer>(
        SessionStreamTestPeer::Create(listener_));
  }

  std::shared_ptr<SessionStream> const& stream() const {
    return peer_->stream();
  }

  ValidateMetadataFixture metadata_fixture_;
  std::shared_ptr<MockStreamListenerForTest> listener_;
  std::unique_ptr<SessionStreamTestPeer> peer_;
};

TEST_F(SessionStreamTest, WriteRejectsWhenStreamClosedNotStartedOrBusy) {
  EXPECT_THAT(stream()->Write(SessionRequest()),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_FALSE(stream()->write_in_flight());

  peer_->SetClosed(true);
  EXPECT_THAT(stream()->Write(SessionRequest()),
              StatusIs(StatusCode::kUnavailable));

  peer_->SetClosed(false);
  peer_->SetWriteInFlight(true);
  EXPECT_THAT(stream()->Write(SessionRequest()),
              StatusIs(StatusCode::kUnavailable));
}

TEST_F(SessionStreamTest, CloseGracefullySkipsWhenAlreadyClosed) {
  peer_->SetClosed(true);
  stream()->Close(CloseSessionRequest::CLOSE_SESSION_REASON_UNSET);
  EXPECT_EQ(listener_->closed_calls_, 0);
}

TEST_F(SessionStreamTest, RoutesReadDoneSessionReadyEnvelope) {
  SessionResponse resp;
  resp.mutable_open_session();

  peer_->ExecuteOnReadDone(resp);
  listener_->WaitForSessionReady(1);
  EXPECT_EQ(listener_->session_ready_calls_, 1);
  EXPECT_EQ(listener_->message_calls_, 0);
  EXPECT_EQ(listener_->heartbeat_calls_, 1);

  SessionStreamTestPeer eof_peer = SessionStreamTestPeer::Create(listener_);
  eof_peer.ExecuteOnReadDone(std::nullopt);
  eof_peer.ExecuteOnReadDone(resp);
  EXPECT_EQ(listener_->session_ready_calls_, 1);
  EXPECT_EQ(listener_->heartbeat_calls_, 2);
}

TEST_F(SessionStreamTest, RoutesReadDoneStandardMessageEnvelope) {
  SessionResponse resp;
  resp.mutable_heartbeat();

  peer_->ExecuteOnReadDone(resp);
  listener_->WaitForMessage(1);
  EXPECT_EQ(listener_->session_ready_calls_, 0);
  EXPECT_EQ(listener_->message_calls_, 1);
  EXPECT_EQ(listener_->heartbeat_calls_, 1);
}

TEST_F(SessionStreamTest, RoutesWriteDoneStateReclamation) {
  peer_->SetWriteInFlight(true);
  peer_->ExecuteOnWriteDone(true);
  listener_->WaitForWriteDone(1);
  EXPECT_EQ(listener_->write_done_calls_, 1);
  EXPECT_TRUE(listener_->last_write_ok_);
  EXPECT_FALSE(stream()->write_in_flight());
}

TEST_F(SessionStreamTest, RoutesOnFinishTerminalStatusMappings) {
  peer_->ExecuteOnFinishDone(Status{});
  listener_->WaitForClosed(1);
  EXPECT_EQ(listener_->closed_calls_, 1);
  EXPECT_TRUE(listener_->last_status_.ok());

  peer_->ExecuteOnFinishDone(
      google::cloud::internal::PermissionDeniedError("Access rejected"));
  listener_->WaitForClosed(2);
  EXPECT_EQ(listener_->closed_calls_, 2);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(SessionStreamTest,
       CancelBeforeStartOpenNotifiesOnClosedOnceWithoutLeak) {
  stream()->Cancel();
  peer_->ExecuteStartOpen();
  peer_->ExecuteStartOpen();
  listener_->WaitForClosed(1);
  EXPECT_EQ(listener_->closed_calls_, 1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kCancelled));
}

TEST_F(SessionStreamTest, StartOpenReleasesLockForMetadataHookAndFactory) {
  bool factory_called = false;
  peer_->SetMetadataHook([this](grpc::ClientContext&) { stream()->Cancel(); });
  peer_->OpenWithFactory([&](google::cloud::CompletionQueue const&,
                             std::shared_ptr<grpc::ClientContext> const&) {
    factory_called = true;
    return nullptr;
  });
  listener_->WaitForClosed(1);
  EXPECT_FALSE(factory_called);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kCancelled));

  auto factory_listener = std::make_shared<MockStreamListenerForTest>();
  SessionStreamTestPeer factory_peer =
      SessionStreamTestPeer::Create(factory_listener);
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();
  EXPECT_CALL(*raw, Start).Times(0);
  EXPECT_CALL(*raw, Cancel).Times(1);
  EXPECT_CALL(*raw, Finish).Times(0);
  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  factory_peer.OpenWithFactory(
      [&factory_peer, rpc_holder](google::cloud::CompletionQueue const&,
                                  std::shared_ptr<grpc::ClientContext> const&) {
        factory_peer.stream()->Cancel();
        return std::move(*rpc_holder);
      });
  factory_listener->WaitForClosed(1);
  EXPECT_THAT(factory_listener->last_status_, StatusIs(StatusCode::kCancelled));
}

TEST_F(SessionStreamTest, DefersOpenSessionReadyUntilOpenWriteCompletes) {
  peer_->SetOpenWriteInFlight(true);
  peer_->SetWriteInFlight(true);

  SessionResponse resp;
  resp.mutable_open_session();
  peer_->ExecuteOnReadDone(resp);
  EXPECT_EQ(listener_->session_ready_calls_, 0);
  EXPECT_EQ(listener_->heartbeat_calls_, 1);

  peer_->ExecuteOnWriteDone(true);
  listener_->WaitForSessionReady(1);
  EXPECT_EQ(listener_->session_ready_calls_, 1);
}

TEST_F(SessionStreamTest,
       SuppressesOnSessionReadyWhenClosedAfterOpenWriteCompletes) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  promise<std::optional<SessionResponse>> read1;
  promise<std::optional<SessionResponse>> read2;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, GetRequestMetadata).Times(0);
  EXPECT_CALL(*raw, Write)
      .WillOnce(Return(make_ready_future(true)))
      .WillOnce([](SessionRequest const& req, grpc::WriteOptions opts) {
        EXPECT_TRUE(req.has_close_session());
        EXPECT_TRUE(opts.is_last_message());
        return make_ready_future(true);
      });
  EXPECT_CALL(*raw, Read)
      .WillOnce(Return(read1.get_future()))
      .WillOnce(Return(read2.get_future()));
  EXPECT_CALL(*raw, Finish).WillOnce(Return(make_ready_future(Status{})));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  peer_->OpenWithFactory(
      [this, rpc_holder](google::cloud::CompletionQueue const&,
                         std::shared_ptr<grpc::ClientContext> const& ctx) {
        metadata_fixture_.SetServerMetadata(*ctx, RpcMetadata{});
        return std::move(*rpc_holder);
      });

  // Open write has already completed synchronously; close before the server's
  // OpenSessionResponse arrives.
  stream()->Close(CloseSessionRequest::CLOSE_SESSION_REASON_USER);
  SessionResponse open_resp;
  open_resp.mutable_open_session();
  read1.set_value(open_resp);
  EXPECT_EQ(listener_->session_ready_calls_, 0);
  EXPECT_EQ(listener_->message_calls_, 0);

  read2.set_value(std::nullopt);
  listener_->WaitForClosed(1);
  EXPECT_STATUS_OK(listener_->last_status_);

  auto cancel_listener = std::make_shared<MockStreamListenerForTest>();
  SessionStreamTestPeer cancel_peer =
      SessionStreamTestPeer::Create(cancel_listener);
  cancel_peer.stream()->Cancel();
  cancel_peer.ExecuteOnReadDone(open_resp);
  EXPECT_EQ(cancel_listener->session_ready_calls_, 0);
  EXPECT_EQ(cancel_listener->message_calls_, 0);
}

TEST_F(SessionStreamTest, FullAsyncBidiStreamLifecycleDrainsBeforeFinish) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  RpcMetadata server_metadata;
  server_metadata.headers.emplace("bigtable-peer-info", "encoded-peer-info");

  promise<std::optional<SessionResponse>> read1;
  promise<std::optional<SessionResponse>> read2;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, GetRequestMetadata).Times(0);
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
  peer_->OpenWithFactory([this, rpc_holder, server_metadata](
                             google::cloud::CompletionQueue const&,
                             std::shared_ptr<grpc::ClientContext> const& ctx) {
    metadata_fixture_.SetServerMetadata(*ctx, server_metadata);
    return std::move(*rpc_holder);
  });

  SessionResponse open_resp;
  open_resp.mutable_open_session();
  read1.set_value(open_resp);
  listener_->WaitForInitialMetadata(1);
  listener_->WaitForSessionReady(1);

  EXPECT_THAT(listener_->last_initial_metadata_,
              Contains(Pair("bigtable-peer-info", "encoded-peer-info")));

  SessionRequest vrpc_req;
  vrpc_req.mutable_virtual_rpc()->set_rpc_id(7);
  EXPECT_STATUS_OK(stream()->Write(vrpc_req));

  stream()->Close(CloseSessionRequest::CLOSE_SESSION_REASON_USER);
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
  EXPECT_CALL(*raw, GetRequestMetadata).Times(0);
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
  peer_->OpenWithFactory(
      [this, rpc_holder](google::cloud::CompletionQueue const&,
                         std::shared_ptr<grpc::ClientContext> const& ctx) {
        metadata_fixture_.SetServerMetadata(*ctx, RpcMetadata{});
        return std::move(*rpc_holder);
      });

  // OpenSessionResponse arrives before OpenSessionRequest write finishes, and
  // Close() is called while open write is still in flight.
  SessionResponse open_resp;
  open_resp.mutable_open_session();
  read1.set_value(open_resp);
  stream()->Close(CloseSessionRequest::CLOSE_SESSION_REASON_GOAWAY);

  // Completing the open write sends the queued CloseSessionRequest, skips
  // OnSessionReady (stream already closing), and resumes Read() to drain EOF.
  open_write.set_value(true);
  EXPECT_EQ(listener_->session_ready_calls_, 0);

  read2.set_value(std::nullopt);
  listener_->WaitForClosed(1);
  EXPECT_STATUS_OK(listener_->last_status_);
}

TEST_F(SessionStreamTest,
       OnWriteDoneNotifiesListenerAndResumesReadBeforeQueuedCloseWrite) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  std::vector<std::string> events;
  listener_->on_write_done_ = [&events](bool ok) {
    events.emplace_back(ok ? "write_done:true" : "write_done:false");
  };
  listener_->on_closed_ = [&events](Status const&) {
    events.emplace_back("closed");
  };

  promise<bool> open_write;
  promise<std::optional<SessionResponse>> read1;
  promise<std::optional<SessionResponse>> read2;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, GetRequestMetadata).Times(0);
  EXPECT_CALL(*raw, Write)
      .WillOnce([&](SessionRequest const&, grpc::WriteOptions) {
        return open_write.get_future();
      })
      .WillOnce([&](SessionRequest const& req, grpc::WriteOptions opts) {
        EXPECT_TRUE(req.has_close_session());
        EXPECT_TRUE(opts.is_last_message());
        events.emplace_back("close_write");
        return make_ready_future(false);
      });
  EXPECT_CALL(*raw, Read).WillOnce(Return(read1.get_future())).WillOnce([&]() {
    events.emplace_back("read2");
    return read2.get_future();
  });
  EXPECT_CALL(*raw, Finish).WillOnce(Return(make_ready_future(Status{})));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  peer_->OpenWithFactory(
      [this, rpc_holder](google::cloud::CompletionQueue const&,
                         std::shared_ptr<grpc::ClientContext> const& ctx) {
        metadata_fixture_.SetServerMetadata(*ctx, RpcMetadata{});
        return std::move(*rpc_holder);
      });

  SessionResponse open_resp;
  open_resp.mutable_open_session();
  read1.set_value(open_resp);
  stream()->Close(CloseSessionRequest::CLOSE_SESSION_REASON_USER);

  open_write.set_value(true);
  EXPECT_THAT(events, ElementsAre("write_done:true", "read2", "close_write",
                                  "write_done:false"));
  read2.set_value(std::nullopt);
  listener_->WaitForClosed(1);
  EXPECT_THAT(events, ElementsAre("write_done:true", "read2", "close_write",
                                  "write_done:false", "closed"));
}

TEST_F(SessionStreamTest,
       OnWriteDoneSkipsQueuedCloseWriteWhenResumedReadHitsEof) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  std::vector<std::string> events;
  listener_->on_write_done_ = [&events](bool ok) {
    events.emplace_back(ok ? "write_done:true" : "write_done:false");
  };
  listener_->on_closed_ = [&events](Status const&) {
    events.emplace_back("closed");
  };

  promise<bool> open_write;
  promise<std::optional<SessionResponse>> read1;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, GetRequestMetadata).Times(0);
  EXPECT_CALL(*raw, Write).WillOnce(Return(open_write.get_future()));
  EXPECT_CALL(*raw, Read).WillOnce(Return(read1.get_future())).WillOnce([&]() {
    events.emplace_back("read2");
    return make_ready_future(std::optional<SessionResponse>{});
  });
  EXPECT_CALL(*raw, Cancel).Times(0);
  EXPECT_CALL(*raw, Finish)
      .WillOnce(Return(make_ready_future(
          google::cloud::internal::UnavailableError("server closed"))));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  peer_->OpenWithFactory(
      [this, rpc_holder](google::cloud::CompletionQueue const&,
                         std::shared_ptr<grpc::ClientContext> const& ctx) {
        metadata_fixture_.SetServerMetadata(*ctx, RpcMetadata{});
        return std::move(*rpc_holder);
      });

  SessionResponse open_resp;
  open_resp.mutable_open_session();
  read1.set_value(open_resp);
  stream()->Close(CloseSessionRequest::CLOSE_SESSION_REASON_USER);

  open_write.set_value(true);
  listener_->WaitForClosed(1);
  EXPECT_THAT(events, ElementsAre("write_done:true", "read2", "closed"));
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kUnavailable));
}

TEST_F(SessionStreamTest, StartFailureTransitionsDirectlyToFinish) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(false)));
  EXPECT_CALL(*raw, Write).Times(0);
  EXPECT_CALL(*raw, Read).Times(0);
  EXPECT_CALL(*raw, Cancel).Times(0);
  EXPECT_CALL(*raw, Finish)
      .WillOnce(Return(make_ready_future(
          google::cloud::internal::UnavailableError("connection refused"))));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  peer_->OpenWithFactory(
      [rpc_holder](google::cloud::CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&) {
        return std::move(*rpc_holder);
      });

  listener_->WaitForClosed(1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kUnavailable));
}

TEST_F(SessionStreamTest, WriteFailureDrainsPendingReadWithoutCancel) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  promise<bool> open_write;
  promise<std::optional<SessionResponse>> read1;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, Write).WillOnce(Return(open_write.get_future()));
  EXPECT_CALL(*raw, Read).WillOnce(Return(read1.get_future()));
  EXPECT_CALL(*raw, Cancel).Times(0);
  EXPECT_CALL(*raw, Finish)
      .WillOnce(Return(make_ready_future(
          google::cloud::internal::InternalError("write failed"))));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  peer_->OpenWithFactory(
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

TEST_F(SessionStreamTest, ReadEofDrainsPendingWriteWithoutCancel) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  promise<bool> open_write;
  promise<std::optional<SessionResponse>> read1;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, Write).WillOnce(Return(open_write.get_future()));
  EXPECT_CALL(*raw, Read).WillOnce(Return(read1.get_future()));
  EXPECT_CALL(*raw, Cancel).Times(0);
  EXPECT_CALL(*raw, Finish)
      .WillOnce(Return(make_ready_future(
          google::cloud::internal::UnavailableError("server closed"))));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  peer_->OpenWithFactory(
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

TEST_F(SessionStreamTest, CloseRacingWithReadEofDoesNotCancel) {
  auto mock_rpc = std::make_unique<MockAsyncBidiStream>();
  MockAsyncBidiStream* raw = mock_rpc.get();

  promise<bool> open_write;
  promise<std::optional<SessionResponse>> read1;
  EXPECT_CALL(*raw, Start).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*raw, Write).WillOnce(Return(open_write.get_future()));
  EXPECT_CALL(*raw, Read).WillOnce(Return(read1.get_future()));
  EXPECT_CALL(*raw, Cancel).Times(0);
  EXPECT_CALL(*raw, Finish)
      .WillOnce(Return(make_ready_future(
          google::cloud::internal::PermissionDeniedError("denied"))));

  auto rpc_holder = std::make_shared<std::unique_ptr<MockAsyncBidiStream>>(
      std::move(mock_rpc));
  peer_->OpenWithFactory(
      [rpc_holder](google::cloud::CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&) {
        return std::move(*rpc_holder);
      });

  stream()->Close(CloseSessionRequest::CLOSE_SESSION_REASON_USER);
  read1.set_value(std::nullopt);
  open_write.set_value(true);
  listener_->WaitForClosed(1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(SessionStreamTest, NullStreamFactoryReturnNotifiesUnavailable) {
  peer_->OpenWithFactory(
      [](google::cloud::CompletionQueue const&,
         std::shared_ptr<grpc::ClientContext> const&) { return nullptr; });
  listener_->WaitForClosed(1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kUnavailable));
}

TEST_F(SessionStreamTest,
       StartOpenSetsProtocolVersionOneAndNormalizesMetadata) {
  SessionRefreshConfig cfg;
  SessionRefreshConfig::Metadata* empty_md = cfg.add_metadata();
  empty_md->set_key("");
  empty_md->set_value("ignored");
  SessionRefreshConfig::Metadata* req_params_md = cfg.add_metadata();
  req_params_md->set_key("X-Goog-Request-Params");
  req_params_md->set_value("custom_refresh_params=1");
  SessionRefreshConfig::Metadata* features_md = cfg.add_metadata();
  features_md->set_key("Bigtable-Features");
  features_md->set_value("ignored-override");
  SessionRefreshConfig::Metadata* mixed_md = cfg.add_metadata();
  mixed_md->set_key("X-Custom-Refresh");
  mixed_md->set_value("value1");
  bool hook_called = false;
  peer_->SetRefreshConfig(cfg);
  peer_->SetMetadataHook([&](grpc::ClientContext& ctx) {
    hook_called = true;
    ctx.AddMetadata("x-custom-hook", "enabled");
  });

  SessionRequest req;
  peer_->OpenWithFactory(MakeCapturingFactory(&req));

  EXPECT_TRUE(hook_called);
  std::multimap<std::string, std::string> const headers =
      metadata_fixture_.GetMetadata(peer_->client_context());
  EXPECT_EQ(headers.count(""), 0U);
  EXPECT_THAT(headers, Contains(Pair("x-goog-request-params",
                                     "custom_refresh_params=1")));
  EXPECT_THAT(headers, Contains(Pair("x-custom-refresh", "value1")));
  EXPECT_THAT(headers, Contains(Pair("x-custom-hook", "enabled")));
  EXPECT_EQ(headers.count("x-goog-request-params"), 1U);
  ASSERT_TRUE(req.has_open_session());
  EXPECT_EQ(headers.count("bigtable-features"), 1U);
  EXPECT_THAT(
      headers,
      Contains(Pair("bigtable-features",
                    google::cloud::internal::UrlsafeBase64EncodeWithPadding(
                        req.open_session().flags().SerializeAsString()))));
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

  stream()->set_pre_serialized_open_payload(bytes);
  SessionRequest req;
  peer_->OpenWithFactory(MakeCapturingFactory(&req));
  EXPECT_EQ(req.open_session().payload(), bytes);

  SessionStreamTestPeer refreshed_peer =
      SessionStreamTestPeer::Create(listener_);
  SessionRefreshConfig refresh_cfg;
  refresh_cfg.mutable_optimized_open_request()->set_payload("optimized-bytes");
  refreshed_peer.SetRefreshConfig(std::move(refresh_cfg));
  SessionRequest opt_req;
  refreshed_peer.OpenWithFactory(MakeCapturingFactory(&opt_req));
  EXPECT_EQ(opt_req.open_session().protocol_version(), 1);
  EXPECT_EQ(opt_req.open_session().payload(), "optimized-bytes");
}

TEST_F(SessionStreamTest,
       UnknownFrameDoesNotTriggerOnHeartbeatWhileField8PeerLoadInfoDoes) {
  SessionResponse unknown_resp;
  peer_->ExecuteOnReadDone(unknown_resp);
  listener_->WaitForMessage(1);
  EXPECT_EQ(listener_->message_calls_, 1);
  EXPECT_EQ(listener_->heartbeat_calls_, 0);

  SessionResponse peer_load_resp;
  google::protobuf::UnknownFieldSet* mutable_unknown =
      SessionResponse::GetReflection()->MutableUnknownFields(&peer_load_resp);
  mutable_unknown->AddLengthDelimited(8, "");
  peer_->ExecuteOnReadDone(peer_load_resp);
  listener_->WaitForMessage(2);
  EXPECT_EQ(listener_->message_calls_, 2);
  EXPECT_EQ(listener_->heartbeat_calls_, 1);
}

TEST_F(SessionStreamTest, StartOpenEncodesAuthorizedViewOpenPayload) {
  SessionStream::OpenConfig open_cfg;
  open_cfg.authorized_view_permission =
      OpenAuthorizedViewRequest::PERMISSION_READ_WRITE;
  stream()->set_open_config(open_cfg);
  SessionRequest req;
  peer_->SetStreamFactory(MakeCapturingFactory(&req));
  peer_->ExecuteStartOpenWithName(
      "projects/p/instances/i/tables/t/authorizedViews/av1", "app1");

  std::multimap<std::string, std::string> const headers =
      metadata_fixture_.GetMetadata(peer_->client_context());
  EXPECT_THAT(
      headers,
      Contains(Pair("x-goog-request-params",
                    "open_session.payload.authorized_view_name=projects%2Fp"
                    "%2Finstances%2Fi%2Ftables%2Ft%2FauthorizedViews%2Fav1"
                    "&open_session.payload.app_profile_id=app1"
                    "&open_session.payload.permission=PERMISSION_READ_WRITE")));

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
  SessionStream::OpenConfig open_cfg;
  open_cfg.materialized_view_permission =
      OpenMaterializedViewRequest::PERMISSION_READ;
  stream()->set_open_config(open_cfg);
  SessionRequest req;
  peer_->SetStreamFactory(MakeCapturingFactory(&req));
  peer_->ExecuteStartOpenWithName(
      "projects/p/instances/i/materializedViews/mv1", "app2");

  std::multimap<std::string, std::string> const headers =
      metadata_fixture_.GetMetadata(peer_->client_context());
  EXPECT_THAT(
      headers,
      Contains(Pair("x-goog-request-params",
                    "open_session.payload.materialized_view_name=projects%2Fp"
                    "%2Finstances%2Fi%2FmaterializedViews%2Fmv1"
                    "&open_session.payload.app_profile_id=app2"
                    "&open_session.payload.permission=PERMISSION_READ")));

  ASSERT_TRUE(req.has_open_session());
  EXPECT_EQ(req.open_session().protocol_version(), 1);
  OpenMaterializedViewRequest payload;
  ASSERT_TRUE(payload.ParseFromString(req.open_session().payload()));
  EXPECT_EQ(payload.materialized_view_name(),
            "projects/p/instances/i/materializedViews/mv1");
  EXPECT_EQ(payload.app_profile_id(), "app2");
  EXPECT_EQ(payload.permission(), OpenMaterializedViewRequest::PERMISSION_READ);
}

TEST_F(SessionStreamTest, SetOpenConfigAndSetFeatureFlagsApplyAtStartOpen) {
  grpc::AsyncGenericService service;
  grpc::ServerBuilder builder;
  builder.RegisterAsyncGenericService(&service);
  std::unique_ptr<grpc::ServerCompletionQueue> server_cq =
      builder.AddCompletionQueue();
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  std::shared_ptr<grpc::Channel> channel =
      server->InProcessChannel(grpc::ChannelArguments{});
  std::unique_ptr<google::bigtable::v2::Bigtable::Stub> raw_stub =
      google::bigtable::v2::Bigtable::NewStub(channel);

  CompletionQueue cq;

  SessionStream::OpenConfig initial_cfg;
  FeatureFlags initial_flags;
  initial_flags.set_direct_access_requested(true);
  initial_cfg.feature_flags = initial_flags;

  std::shared_ptr<SessionStream> raw_stream = SessionStream::Create(
      raw_stub.get(), listener_, cq, std::nullopt, nullptr, initial_cfg);

  SessionStream::OpenConfig updated_cfg;
  updated_cfg.feature_flags = initial_flags;
  updated_cfg.authorized_view_permission =
      OpenAuthorizedViewRequest::PERMISSION_READ;
  raw_stream->set_open_config(updated_cfg);

  FeatureFlags updated_flags;
  updated_flags.set_direct_access_requested(false);
  updated_flags.set_sessions_compatible(true);
  raw_stream->set_feature_flags(updated_flags);

  grpc::GenericServerContext server_ctx;
  grpc::GenericServerAsyncReaderWriter server_stream(&server_ctx);
  std::thread cq_thread([cq]() mutable { cq.Run(); });
  class ScopedCleanup {
   public:
    explicit ScopedCleanup(std::function<void()> fn) : fn_(std::move(fn)) {}
    ~ScopedCleanup() { fn_(); }
    ScopedCleanup(ScopedCleanup const&) = delete;
    ScopedCleanup& operator=(ScopedCleanup const&) = delete;

   private:
    std::function<void()> fn_;
  } cleanup([&] {
    raw_stream->Cancel();
    cq.Shutdown();
    server->Shutdown(std::chrono::system_clock::now());
    if (cq_thread.joinable()) cq_thread.join();
    server_cq->Shutdown();
    void* drain_tag = nullptr;
    bool drain_ok = false;
    while (server_cq->Next(&drain_tag, &drain_ok)) {
    }
  });
  void* const request_tag = reinterpret_cast<void*>(1);
  void* const finish_tag = reinterpret_cast<void*>(2);
  service.RequestCall(&server_ctx, &server_stream, server_cq.get(),
                      server_cq.get(), request_tag);

  raw_stream->StartOpen("projects/p/instances/i/tables/t/authorizedViews/av1",
                        "app1", OpenTableRequest::PERMISSION_READ);

  void* tag = nullptr;
  bool ok = false;
  ASSERT_TRUE(server_cq->Next(&tag, &ok));
  ASSERT_EQ(tag, request_tag);
  ASSERT_TRUE(ok);
  EXPECT_EQ(server_ctx.method(),
            "/google.bigtable.v2.Bigtable/OpenAuthorizedView");
  std::multimap<grpc::string_ref, grpc::string_ref> const& client_md =
      server_ctx.client_metadata();
  auto range = client_md.equal_range("bigtable-features");
  ASSERT_NE(range.first, range.second);
  EXPECT_EQ(std::string(range.first->second.data(), range.first->second.size()),
            google::cloud::internal::UrlsafeBase64EncodeWithPadding(
                updated_flags.SerializeAsString()));

  server_stream.Finish(
      grpc::Status(grpc::StatusCode::PERMISSION_DENIED, "stop"), finish_tag);
  ASSERT_TRUE(server_cq->Next(&tag, &ok));
  ASSERT_EQ(tag, finish_tag);

  listener_->WaitForClosed(1);
  EXPECT_THAT(listener_->last_status_, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(SessionStreamTest, FactoryCreateOverloadsConstructStreams) {
  std::shared_ptr<SessionStream> s1 = SessionStream::Create(
      static_cast<google::bigtable::v2::Bigtable::StubInterface*>(nullptr),
      listener_, CompletionQueue{});
  ASSERT_NE(s1, nullptr);
  EXPECT_EQ(s1->stub(), nullptr);

  SessionStream::OpenConfig open_cfg;
  FeatureFlags custom_flags;
  custom_flags.set_direct_access_requested(true);
  open_cfg.feature_flags = custom_flags;
  std::shared_ptr<SessionStream> s2 = SessionStream::Create(
      static_cast<google::bigtable::v2::Bigtable::StubInterface*>(nullptr),
      listener_, CompletionQueue{}, std::nullopt, nullptr, open_cfg);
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

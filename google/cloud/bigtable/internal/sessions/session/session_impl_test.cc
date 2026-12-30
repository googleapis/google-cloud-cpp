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
#include "google/cloud/bigtable/internal/sessions/transport/session_stream.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/bigtable/v2/bigtable.grpc.pb.h"
#include "google/bigtable/v2/session.pb.h"
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {

class SessionImplTestPeer {
 public:
  static void SetState(SessionImpl& session, SessionImpl::State state) {
    std::lock_guard<std::mutex> l(session.state_mutex_);
    session.state_.store(state, std::memory_order_release);
  }
  static void SetLastActiveTime(SessionImpl& session,
                                SessionImpl::TimePoint tp) {
    session.last_active_ns_.store(SessionImpl::ToNanos(tp),
                                  std::memory_order_release);
  }
};

namespace {

using ::google::bigtable::v2::CloseSessionRequest;
using ::google::bigtable::v2::OpenSessionResponse;
using ::google::bigtable::v2::OpenTableRequest;
using ::google::cloud::testing_util::IsOk;

void NoOpScheduler(std::chrono::nanoseconds /*delay*/,
                   std::function<void()> const& /*task*/) {}

class MockSessionStream : public SessionStream {
 public:
  void set_listener(std::weak_ptr<SessionStreamListener> listener) {
    std::lock_guard<std::mutex> l(mu_);
    listener_ = std::move(listener);
  }

  void Close(CloseSessionRequest::CloseSessionReason reason) override {
    std::lock_guard<std::mutex> l(mu_);
    is_closed_ = true;
    ++close_count_;
    close_reason_ = reason;
    cv_.notify_all();
  }

  void Cancel() override {
    std::lock_guard<std::mutex> l(mu_);
    is_cancelled_ = true;
    ++cancel_count_;
    cv_.notify_all();
  }

  void WaitForClose() {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l, [this] { return is_closed_; });
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::weak_ptr<SessionStreamListener> listener_;
  int close_count_ = 0;
  int cancel_count_ = 0;
  bool is_closed_ = false;
  bool is_cancelled_ = false;
  CloseSessionRequest::CloseSessionReason close_reason_ =
      CloseSessionRequest::CLOSE_SESSION_REASON_USER;
};

class MockSessionListener : public SessionListener {
 public:
  void OnSessionReady(std::shared_ptr<SessionImpl> session,
                      OpenSessionResponse const& /*response*/) override {
    std::lock_guard<std::mutex> l(mu_);
    is_ready_ = true;
    last_session_ = std::move(session);
    cv_.notify_all();
  }

  void OnSessionClosed(std::shared_ptr<SessionImpl> session,
                       google::cloud::Status status) override {
    std::lock_guard<std::mutex> l(mu_);
    last_session_ = std::move(session);
    is_closed_ = true;
    close_status_ = std::move(status);
    cv_.notify_all();
  }

  int GetActiveCallsForStub(
      google::bigtable::v2::Bigtable::StubInterface const* /*stub*/)
      const override {
    return stub_active_calls_.load(std::memory_order_relaxed);
  }

  bool WaitForReady() {
    std::unique_lock<std::mutex> l(mu_);
    return cv_.wait_for(l, std::chrono::seconds(10),
                        [this] { return is_ready_; });
  }

  bool WaitForClosed() {
    std::unique_lock<std::mutex> l(mu_);
    return cv_.wait_for(l, std::chrono::seconds(10),
                        [this] { return is_closed_; });
  }

  void ResetLastSession() {
    std::shared_ptr<SessionImpl> dropped;
    std::lock_guard<std::mutex> l(mu_);
    dropped = std::move(last_session_);
  }

  bool is_ready() const {
    std::lock_guard<std::mutex> l(mu_);
    return is_ready_;
  }

  bool is_closed() const {
    std::lock_guard<std::mutex> l(mu_);
    return is_closed_;
  }

  google::cloud::Status close_status() const {
    std::lock_guard<std::mutex> l(mu_);
    return close_status_;
  }

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::shared_ptr<SessionImpl> last_session_;
  bool is_ready_ = false;
  bool is_closed_ = false;
  std::atomic<int> stub_active_calls_{0};
  google::cloud::Status close_status_;
};

std::shared_ptr<SessionImpl> MakeTestSession(
    std::shared_ptr<MockSessionStream> const& stream,
    std::weak_ptr<SessionListener> listener, google::cloud::CompletionQueue cq,
    ScheduleFn scheduler) {
  std::shared_ptr<SessionImpl> session = SessionImpl::CreateForTesting(
      stream, std::move(listener), std::move(cq), std::move(scheduler));
  stream->set_listener(session);
  return session;
}

class SessionImplTest : public ::testing::Test {
 protected:
  void SetUp() override {
    listener_ = std::make_shared<MockSessionListener>();
    cq_thread_ = std::thread([this]() { cq_.Run(); });
    ResetSession(NoOpScheduler);
  }

  void TearDown() override {
    listener_->ResetLastSession();
    session_.reset();
    cq_.Shutdown();
    if (cq_thread_.joinable()) cq_thread_.join();
  }

  void ResetSession(ScheduleFn scheduler) {
    listener_->ResetLastSession();
    session_.reset();
    stream_ = std::make_shared<MockSessionStream>();
    session_ = MakeTestSession(stream_, listener_, cq_, std::move(scheduler));
  }

  google::cloud::CompletionQueue cq_;
  std::thread cq_thread_;
  std::shared_ptr<MockSessionStream> stream_;
  std::shared_ptr<MockSessionListener> listener_;
  std::shared_ptr<SessionImpl> session_;
};

TEST_F(SessionImplTest, HandlesCloseGracefullyAndOnlyOnce) {
  session_->Close();
  session_->Close();
  stream_->WaitForClose();
  EXPECT_TRUE(stream_->is_closed_);
  EXPECT_EQ(stream_->close_count_, 1);
  EXPECT_EQ(session_->close_reason_str(), "USER");

  session_->OnClosed(google::cloud::Status());
  EXPECT_THAT(listener_->close_status(), IsOk());
  EXPECT_EQ(session_->close_reason_str(), "USER");
}

TEST_F(SessionImplTest, HandlesOnSessionReadyAndStateStrings) {
  SessionImplTestPeer::SetState(*session_, SessionImpl::State::kConnecting);
  EXPECT_EQ(session_->state_str(), "CONNECTING");

  OpenSessionResponse resp;
  session_->OnSessionReady(resp);
  ASSERT_TRUE(listener_->WaitForReady());
  EXPECT_EQ(session_->state(), SessionImpl::State::kReady);
  EXPECT_EQ(session_->state_str(), "READY");

  SessionImplTestPeer::SetState(*session_, SessionImpl::State::kDraining);
  EXPECT_EQ(session_->state_str(), "DRAINING");
  SessionImplTestPeer::SetState(*session_, SessionImpl::State::kClosing);
  EXPECT_EQ(session_->state_str(), "CLOSING");
  SessionImplTestPeer::SetState(*session_, SessionImpl::State::kClosed);
  EXPECT_EQ(session_->state_str(), "CLOSED");
}

TEST_F(SessionImplTest, OnHeartbeatUpdatesActiveTime) {
  SessionImpl::TimePoint const past =
      SessionImpl::Clock::now() - std::chrono::seconds(5);
  SessionImplTestPeer::SetLastActiveTime(*session_, past);
  session_->OnHeartbeat();
  EXPECT_GT(session_->GetLastActiveTime(), past);
}

TEST_F(SessionImplTest, CloseWhileConnectingCancelsStream) {
  SessionImplTestPeer::SetState(*session_, SessionImpl::State::kConnecting);
  session_->Close();
  EXPECT_TRUE(stream_->is_cancelled_);
  EXPECT_EQ(session_->state(), SessionImpl::State::kClosing);

  OpenSessionResponse open_resp;
  session_->OnSessionReady(open_resp);
  EXPECT_EQ(session_->state(), SessionImpl::State::kClosing);
  EXPECT_FALSE(listener_->is_ready());
}

TEST_F(SessionImplTest, RecordsCreatedAtAndReadyAtAndDurationFlag) {
  EXPECT_GT(session_->created_at(), SessionImpl::TimePoint{});
  EXPECT_FALSE(session_->ready_at().has_value());

  session_->OnSessionReady(OpenSessionResponse{});
  ASSERT_TRUE(listener_->WaitForReady());
  ASSERT_TRUE(session_->ready_at().has_value());
  EXPECT_GE(*session_->ready_at(), session_->created_at());

  EXPECT_TRUE(session_->TryMarkDurationRecorded());
  EXPECT_FALSE(session_->TryMarkDurationRecorded());

  // Pool bookkeeping helpers.
  EXPECT_FALSE(session_->in_idle_queue());
  session_->set_in_idle_queue(true);
  EXPECT_TRUE(session_->in_idle_queue());
  EXPECT_EQ(session_->stub_index(), -1);
  session_->set_stub_index(3);
  EXPECT_EQ(session_->stub_index(), 3);
  listener_->stub_active_calls_.store(7);
  EXPECT_EQ(session_->GetStubActiveCalls(), 7);
}

TEST_F(SessionImplTest, CreateWithStreamFactoryDefersStartOpenWhenFalse) {
  bool factory_called = false;
  auto listener = std::make_shared<MockSessionListener>();
  std::shared_ptr<SessionImpl> session = SessionImpl::Create(
      [&](google::cloud::CompletionQueue const&,
          std::shared_ptr<grpc::ClientContext> const&)
          -> std::unique_ptr<SessionStream::AsyncBidiStream> {
        factory_called = true;
        return nullptr;
      },
      listener, "projects/p/instances/i/tables/t", "default",
      OpenTableRequest::PERMISSION_READ, cq_, NoOpScheduler, std::nullopt,
      nullptr, SessionStream::OpenConfig{}, /*start_open=*/false,
      /*stub_tag=*/nullptr);
  EXPECT_FALSE(factory_called);
  EXPECT_EQ(session->state(), SessionImpl::State::kConnecting);
  EXPECT_EQ(session->stub(), nullptr);

  session->StartOpen();
  EXPECT_TRUE(factory_called);
  ASSERT_TRUE(listener->WaitForClosed());
  EXPECT_EQ(session->state(), SessionImpl::State::kClosed);
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

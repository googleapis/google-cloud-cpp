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

#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/internal/async/connection_impl.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/async/dynamic_delay.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::FakeSteadyClock;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::testing::AtMost;
using ::testing::Gt;
using ::testing::Lt;
using ::testing::NiceMock;
using ::testing::NotNull;
using ::testing::VariantWith;
using ms = std::chrono::milliseconds;

using BidiReadStream = google::cloud::AsyncStreamingReadWriteRpc<
    google::storage::v2::BidiReadObjectRequest,
    google::storage::v2::BidiReadObjectResponse>;
using MockStream = google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
    google::storage::v2::BidiReadObjectRequest,
    google::storage::v2::BidiReadObjectResponse>;
using ReadPromise =
    promise<std::optional<google::storage::v2::BidiReadObjectResponse>>;

Options TestOptions(Options options) {
  options = internal::MergeOptions(
      std::move(options),
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<storage::EnableMultiStreamOptimizationOption>(true)
          .set<storage::DownloadChecksumValidationOption>(
              storage::ChecksumAlgorithm::kNone)
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(0))
          .set<storage::ResumePolicyOption>(
              storage::LimitedErrorCountResumePolicy(0))
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(2).clone())
          .set<storage::BackoffPolicyOption>(
              storage::ExponentialBackoffPolicy(ms(1), ms(2), 2.0).clone()));
  return DefaultOptionsAsync(std::move(options));
}

google::storage::v2::BidiReadObjectSpec MakeSpec(std::string bucket,
                                                 std::string object) {
  google::storage::v2::BidiReadObjectSpec spec;
  spec.set_bucket(std::move(bucket));
  spec.set_object(std::move(object));
  return spec;
}

google::storage::v2::BidiReadObjectResponse MakeInitialResponse(
    std::string const& bucket, std::string const& object) {
  google::storage::v2::BidiReadObjectResponse r;
  r.mutable_metadata()->set_bucket(bucket);
  r.mutable_metadata()->set_name(object);
  r.mutable_metadata()->set_generation(1);
  r.mutable_read_handle()->set_handle("handle-1");
  return r;
}

google::storage::v2::BidiReadObjectResponse MakeChunkResponse(
    std::int64_t read_id, std::int64_t offset, std::string data,
    bool range_end) {
  google::storage::v2::BidiReadObjectResponse r;
  auto* dr = r.add_object_data_ranges();
  dr->mutable_read_range()->set_read_id(read_id);
  dr->mutable_read_range()->set_read_offset(offset);
  dr->mutable_read_range()->set_read_length(
      static_cast<std::int64_t>(data.size()));
  dr->mutable_checksummed_data()->set_content(std::move(data));
  dr->set_range_end(range_end);
  return r;
}

/// Queue of parked mock stream `Read()` promises, completed or cancelled in
/// FIFO order.
struct StreamReadQueue {
  future<std::optional<google::storage::v2::BidiReadObjectResponse>> Park() {
    std::lock_guard<std::mutex> lk(mu);
    parked.emplace_back();
    return parked.back().get_future();
  }

  void Complete(google::storage::v2::BidiReadObjectResponse response) {
    ReadPromise p(null_promise_t{});
    {
      std::lock_guard<std::mutex> lk(mu);
      if (parked.empty()) return;
      p = std::move(parked.front());
      parked.pop_front();
    }
    p.set_value(std::move(response));
  }

  void Cancel() {
    std::deque<ReadPromise> to_cancel;
    {
      std::lock_guard<std::mutex> lk(mu);
      to_cancel.swap(parked);
    }
    for (auto& p : to_cancel) p.set_value(std::nullopt);
  }

  std::mutex mu;
  std::deque<ReadPromise> parked;
};

class ConnectionStallRecoveryWiringTest : public ::testing::Test {
 protected:
  void ExpectNoTimers() { EXPECT_CALL(*mock_cq_, MakeRelativeTimer).Times(0); }

  void RecordTimers() {
    EXPECT_CALL(*mock_cq_, MakeRelativeTimer)
        .WillRepeatedly([this](std::chrono::nanoseconds d) {
          std::lock_guard<std::mutex> lk(timer_mu_);
          recorded_delays_.push_back(std::chrono::duration_cast<ms>(d));
          auto state = std::make_shared<TimerState>();
          std::weak_ptr<TimerState> weak_state = state;
          state->p = promise<StatusOr<std::chrono::system_clock::time_point>>(
              [weak_state] {
                if (std::shared_ptr<TimerState> s = weak_state.lock()) {
                  bool expected = false;
                  if (s->resolved.compare_exchange_strong(expected, true)) {
                    s->p.set_value(internal::CancelledError("timer cancelled",
                                                            GCP_ERROR_INFO()));
                  }
                }
              });
          timer_states_.push_back(std::move(state));
          return timer_states_.back()->p.get_future();
        });
  }

  std::size_t TimerCount() {
    std::lock_guard<std::mutex> lk(timer_mu_);
    return recorded_delays_.size();
  }

  ms RecordedDelay(std::size_t idx) {
    std::lock_guard<std::mutex> lk(timer_mu_);
    return recorded_delays_.at(idx);
  }

  ms LastDelay() {
    std::lock_guard<std::mutex> lk(timer_mu_);
    return recorded_delays_.back();
  }

  void FireTimer(std::size_t idx) {
    std::shared_ptr<TimerState> state;
    {
      std::lock_guard<std::mutex> lk(timer_mu_);
      state = timer_states_.at(idx);
    }
    bool expected = false;
    if (state->resolved.compare_exchange_strong(expected, true)) {
      state->p.set_value(std::chrono::system_clock::now());
    }
  }

  void FireLastTimer() {
    std::shared_ptr<TimerState> state;
    {
      std::lock_guard<std::mutex> lk(timer_mu_);
      state = timer_states_.back();
    }
    bool expected = false;
    if (state->resolved.compare_exchange_strong(expected, true)) {
      state->p.set_value(std::chrono::system_clock::now());
    }
  }

  std::unique_ptr<BidiReadStream> MakeQueuedStream(
      std::string bucket, std::shared_ptr<StreamReadQueue> queue,
      Status finish_status) {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Start).WillOnce([] {
      return make_ready_future(true);
    });
    EXPECT_CALL(*stream, Write)
        .WillRepeatedly(
            [](google::storage::v2::BidiReadObjectRequest const&,
               grpc::WriteOptions) { return make_ready_future(true); });
    EXPECT_CALL(*stream, Read)
        .WillOnce([bucket = std::move(bucket)] {
          return make_ready_future(
              std::make_optional(MakeInitialResponse(bucket, "obj")));
        })
        .WillRepeatedly([queue] { return queue->Park(); });
    EXPECT_CALL(*stream, Cancel).Times(AtMost(1)).WillRepeatedly([queue] {
      queue->Cancel();
    });
    EXPECT_CALL(*stream, Finish)
        .WillRepeatedly([finish_status = std::move(finish_status)] {
          return make_ready_future(finish_status);
        });
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  }

  std::unique_ptr<BidiReadStream> MakeParkedStream(std::string bucket) {
    auto queue = std::make_shared<StreamReadQueue>();
    queues_.push_back(queue);
    return MakeQueuedStream(
        std::move(bucket), std::move(queue),
        internal::CancelledError("stall-cancel", GCP_ERROR_INFO()));
  }

  std::shared_ptr<AsyncConnectionImpl> MakeConnection(Options opts) {
    return std::make_shared<AsyncConnectionImpl>(
        CompletionQueue(mock_cq_), std::shared_ptr<GrpcChannelRefresh>(), stub_,
        TestOptions(std::move(opts)), clock_);
  }

  static StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> Open(
      std::shared_ptr<AsyncConnectionImpl> const& conn, std::string bucket,
      std::string object, Options opts) {
    return conn
        ->Open(
            {MakeSpec(std::move(bucket), std::move(object)), std::move(opts)})
        .get();
  }

  static StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> Open(
      std::shared_ptr<AsyncConnectionImpl> const& conn, std::string bucket,
      std::string object) {
    return Open(conn, std::move(bucket), std::move(object), conn->options());
  }

  struct TimerState {
    std::atomic<bool> resolved{false};
    promise<StatusOr<std::chrono::system_clock::time_point>> p;
  };

  std::shared_ptr<FakeSteadyClock> clock_ = std::make_shared<FakeSteadyClock>();
  std::shared_ptr<storage::testing::MockStorageStub> stub_ =
      std::make_shared<storage::testing::MockStorageStub>();
  std::shared_ptr<NiceMock<MockCompletionQueueImpl>> mock_cq_ =
      std::make_shared<NiceMock<MockCompletionQueueImpl>>();
  std::vector<std::shared_ptr<StreamReadQueue>> queues_;
  std::mutex timer_mu_;
  std::vector<ms> recorded_delays_;
  std::vector<std::shared_ptr<TimerState>> timer_states_;
};

TEST_F(ConnectionStallRecoveryWiringTest,
       DefaultDisabledAndPerCallOverridesGating) {
  ExpectNoTimers();
  EXPECT_CALL(*stub_, AsyncBidiReadObject)
      .Times(3)
      .WillRepeatedly([this](CompletionQueue const&,
                             std::shared_ptr<grpc::ClientContext> const&,
                             google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/b1");
      });

  // 1. Default (0ms, disabled on client) -> per-call opt-in is a no-op.
  {
    auto conn = MakeConnection(Options{});
    auto opts = conn->options();
    opts.set<storage_experimental::ActiveReadStallTimeoutOption>(ms(1000));
    auto desc = Open(conn, "projects/_/buckets/b1", "obj", std::move(opts));
    ASSERT_STATUS_OK(desc);
    auto reader = (*desc)->Read({0, 100});
    ASSERT_THAT(reader, NotNull());
    desc->reset();
  }

  // 2. Client enabled + per-call 0ms opts out.
  {
    auto conn = MakeConnection(
        Options{}.set<storage_experimental::ActiveReadStallTimeoutOption>(
            ms(1000)));
    auto opts = conn->options();
    opts.set<storage_experimental::ActiveReadStallTimeoutOption>(ms(0));
    auto desc = Open(conn, "projects/_/buckets/b1", "obj", std::move(opts));
    ASSERT_STATUS_OK(desc);
    auto reader = (*desc)->Read({0, 100});
    ASSERT_THAT(reader, NotNull());
    desc->reset();
  }

  // 3. Client enabled + idle descriptor (no Read()) -> 0 timers.
  {
    auto conn = MakeConnection(
        Options{}.set<storage_experimental::ActiveReadStallTimeoutOption>(
            ms(1000)));
    auto desc = Open(conn, "projects/_/buckets/b1", "obj");
    ASSERT_STATUS_OK(desc);
    desc->reset();
  }
}

TEST_F(ConnectionStallRecoveryWiringTest,
       OptInWithMultiStreamRecoversMidStreamStallAndDeliversUnreadSuffix) {
  RecordTimers();

  google::storage::v2::BidiReadObjectRequest reopen_request;
  auto queue1 = std::make_shared<StreamReadQueue>();
  auto queue2 = std::make_shared<StreamReadQueue>();
  queues_.push_back(queue1);
  queues_.push_back(queue2);

  EXPECT_CALL(*stub_, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return MakeQueuedStream(
            "projects/_/buckets/b1", queue1,
            internal::CancelledError("stall-timeout", GCP_ERROR_INFO()));
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&reopen_request](
                          google::storage::v2::BidiReadObjectRequest const& req,
                          grpc::WriteOptions) {
              reopen_request = req;
              return make_ready_future(true);
            });
        EXPECT_CALL(*stream, Read)
            .WillOnce([] {
              auto r = MakeInitialResponse("projects/_/buckets/b1", "obj");
              auto* dr = r.add_object_data_ranges();
              dr->mutable_read_range()->set_read_id(1);
              dr->mutable_read_range()->set_read_offset(5);
              dr->mutable_read_range()->set_read_length(6);
              dr->mutable_checksummed_data()->set_content(" world");
              dr->set_range_end(true);
              return make_ready_future(std::make_optional(std::move(r)));
            })
            .WillRepeatedly([queue2] { return queue2->Park(); });
        EXPECT_CALL(*stream, Cancel).Times(AtMost(1)).WillRepeatedly([queue2] {
          queue2->Cancel();
        });
        EXPECT_CALL(*stream, Finish).WillRepeatedly([] {
          return make_ready_future(Status{});
        });
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      });

  // Explicitly opt in with 250ms while DownloadStallTimeoutOption is 0s and
  // EnableMultiStreamOptimizationOption is true (production default).
  auto conn = MakeConnection(
      Options{}.set<storage_experimental::ActiveReadStallTimeoutOption>(
          ms(250)));
  auto desc = Open(conn, "projects/_/buckets/b1", "obj");
  ASSERT_STATUS_OK(desc);

  auto reader = (*desc)->Read({0, 11});
  ASSERT_THAT(reader, NotNull());

  // Deliver first chunk ("hello"), then let the second Read() stall.
  queue1->Complete(MakeChunkResponse(1, 0, "hello", false));
  auto chunk1 = reader->Read().get();
  ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk1));
  EXPECT_EQ(std::get<storage::ReadPayload>(chunk1).contents()[0], "hello");

  // Second Read() armed the 250ms timer; fire it to trigger stall recovery
  // even though ResumePolicy has 0 error budget.
  ASSERT_GT(TimerCount(), std::size_t{0});
  EXPECT_EQ(LastDelay(), ms(250));
  FireLastTimer();

  // Reopen must request only the unread suffix (offset=5, length=6).
  ASSERT_EQ(reopen_request.read_ranges_size(), 1);
  EXPECT_EQ(reopen_request.read_ranges(0).read_offset(), 5);
  EXPECT_EQ(reopen_request.read_ranges(0).read_length(), 6);

  auto chunk2 = reader->Read().get();
  ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk2));
  EXPECT_EQ(std::get<storage::ReadPayload>(chunk2).contents()[0], " world");
  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  desc->reset();
}

TEST_F(ConnectionStallRecoveryWiringTest,
       PerBucketIsolationAndPerCallFloorOverridesAndClamping) {
  constexpr ms kBaseTimeout(1000);
  RecordTimers();

  // 8 opens: a1 + a1-reopen, b1, a2, b2, b3, b4 + b4-reopen.
  EXPECT_CALL(*stub_, AsyncBidiReadObject)
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const&,
                       google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/bucket-a");
      })
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const&,
                       google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/bucket-a");
      })
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const&,
                       google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/bucket-b");
      })
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const&,
                       google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/bucket-a");
      })
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const&,
                       google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/bucket-b");
      })
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const&,
                       google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/bucket-b");
      })
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const&,
                       google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/bucket-b");
      })
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const&,
                       google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/bucket-b");
      });

  auto conn = MakeConnection(
      Options{}
          .set<storage_experimental::ActiveReadStallTimeoutOption>(kBaseTimeout)
          .set<storage_experimental::ActiveReadStallTargetPercentileOption>(
              0.95));

  // 1. Trigger a stall on bucket-a -> raises bucket-a's delay and reopens with
  //    backed-off timeout (2x new bucket-a delay).
  auto desc_a1 = Open(conn, "projects/_/buckets/bucket-a", "obj1");
  ASSERT_STATUS_OK(desc_a1);
  auto rd_a1 = (*desc_a1)->Read({0, 100});
  ASSERT_EQ(TimerCount(), std::size_t{1});
  EXPECT_EQ(RecordedDelay(0), kBaseTimeout);

  clock_->AdvanceTime(kBaseTimeout);
  FireTimer(0);
  ASSERT_EQ(TimerCount(), std::size_t{2});
  EXPECT_THAT(RecordedDelay(1), Gt(kBaseTimeout * 2));

  // 2. bucket-b remains isolated at kBaseTimeout.
  auto desc_b1 = Open(conn, "projects/_/buckets/bucket-b", "obj1");
  ASSERT_STATUS_OK(desc_b1);
  auto rd_b1 = (*desc_b1)->Read({0, 100});
  ASSERT_EQ(TimerCount(), std::size_t{3});
  EXPECT_EQ(RecordedDelay(2), kBaseTimeout);

  // 3. Second descriptor on bucket-a shares bucket-a's elevated delay.
  auto desc_a2 = Open(conn, "projects/_/buckets/bucket-a", "obj2");
  ASSERT_STATUS_OK(desc_a2);
  auto rd_a2 = (*desc_a2)->Read({0, 100});
  ASSERT_EQ(TimerCount(), std::size_t{4});
  EXPECT_THAT(RecordedDelay(3), Gt(kBaseTimeout));

  // 4. Per-call timeout higher than client floor raises the floor.
  auto higher_opts = conn->options();
  higher_opts.set<storage_experimental::ActiveReadStallTimeoutOption>(ms(2500));
  auto desc_b2 =
      Open(conn, "projects/_/buckets/bucket-b", "obj2", std::move(higher_opts));
  ASSERT_STATUS_OK(desc_b2);
  auto rd_b2 = (*desc_b2)->Read({0, 100});
  ASSERT_EQ(TimerCount(), std::size_t{5});
  EXPECT_EQ(RecordedDelay(4), ms(2500));

  // 5. Per-call positive timeout below client floor stays at client floor.
  auto lower_opts = conn->options();
  lower_opts.set<storage_experimental::ActiveReadStallTimeoutOption>(ms(200));
  auto desc_b3 =
      Open(conn, "projects/_/buckets/bucket-b", "obj3", std::move(lower_opts));
  ASSERT_STATUS_OK(desc_b3);
  auto rd_b3 = (*desc_b3)->Read({0, 100});
  ASSERT_EQ(TimerCount(), std::size_t{6});
  EXPECT_EQ(RecordedDelay(5), kBaseTimeout);

  // 6. Extreme per-call timeout (`milliseconds::max()`) is clamped to
  //    `kHardMaxDelay` at level 0 AND stays clamped at level 1 (2x) without
  //    signed overflow.
  auto max_opts = conn->options();
  max_opts.set<storage_experimental::ActiveReadStallTimeoutOption>(ms::max());
  auto desc_b4 =
      Open(conn, "projects/_/buckets/bucket-b", "obj4", std::move(max_opts));
  ASSERT_STATUS_OK(desc_b4);
  auto rd_b4 = (*desc_b4)->Read({0, 100});
  ASSERT_EQ(TimerCount(), std::size_t{7});
  EXPECT_EQ(RecordedDelay(6), DynamicDelay::kHardMaxDelay);

  FireTimer(6);
  ASSERT_EQ(TimerCount(), std::size_t{8});
  EXPECT_EQ(RecordedDelay(7), DynamicDelay::kHardMaxDelay);

  desc_a1->reset();
  desc_b1->reset();
  desc_a2->reset();
  desc_b2->reset();
  desc_b3->reset();
  desc_b4->reset();
}

TEST_F(ConnectionStallRecoveryWiringTest, DownloadStallTimeoutCapsMinDelay) {
  RecordTimers();
  EXPECT_CALL(*stub_, AsyncBidiReadObject)
      .Times(3)
      .WillRepeatedly([this](CompletionQueue const&,
                             std::shared_ptr<grpc::ClientContext> const&,
                             google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/b1");
      });

  // `DownloadStallTimeoutOption` = 2s caps `ActiveReadStallTimeoutOption` = 5s
  // both at the client level and for higher per-call overrides.
  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(2))
          .set<storage_experimental::ActiveReadStallTimeoutOption>(ms(5000)));

  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc1 =
      Open(conn, "projects/_/buckets/b1", "obj1");
  ASSERT_STATUS_OK(desc1);
  std::size_t const before_rd1 = TimerCount();
  auto rd1 = (*desc1)->Read({0, 100});
  ASSERT_GT(TimerCount(), before_rd1);
  EXPECT_EQ(LastDelay(), ms(2000));

  Options per_call = conn->options();
  per_call.set<storage_experimental::ActiveReadStallTimeoutOption>(ms(10000));
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc2 =
      Open(conn, "projects/_/buckets/b1", "obj2", std::move(per_call));
  ASSERT_STATUS_OK(desc2);
  std::size_t const before_rd2 = TimerCount();
  auto rd2 = (*desc2)->Read({0, 100});
  ASSERT_GT(TimerCount(), before_rd2);
  EXPECT_EQ(LastDelay(), ms(2000));

  // Verify the shared `BucketDelayManager` floor itself was capped at 2000ms
  // (not 5000ms) by disabling `DownloadStallTimeoutOption` per-call and using
  // a lower per-call floor (500ms).
  Options uncap_call = conn->options();
  uncap_call.set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(0));
  uncap_call.set<storage_experimental::ActiveReadStallTimeoutOption>(ms(500));
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc3 =
      Open(conn, "projects/_/buckets/b1", "obj3", std::move(uncap_call));
  ASSERT_STATUS_OK(desc3);
  std::size_t const before_rd3 = TimerCount();
  auto rd3 = (*desc3)->Read({0, 100});
  ASSERT_GT(TimerCount(), before_rd3);
  EXPECT_EQ(LastDelay(), ms(2000));

  desc1->reset();
  desc2->reset();
  desc3->reset();
}

TEST_F(ConnectionStallRecoveryWiringTest,
       FloorAboveDefaultMaxDelayAdaptsUpToHardCap) {
  RecordTimers();
  EXPECT_CALL(*stub_, AsyncBidiReadObject)
      .Times(2)
      .WillRepeatedly([this](CompletionQueue const&,
                             std::shared_ptr<grpc::ClientContext> const&,
                             google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream("projects/_/buckets/b1");
      });

  // Explicit 180s floor with DownloadStallTimeoutOption = 0s must NOT be
  // frozen at kDefaultMaxDelay (120s); after a stall, level 1 (2x elevated)
  // rises strictly above 360s.
  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}.set<storage_experimental::ActiveReadStallTimeoutOption>(
          std::chrono::seconds(180)));

  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc =
      Open(conn, "projects/_/buckets/b1", "obj1");
  ASSERT_STATUS_OK(desc);
  auto rd = (*desc)->Read({0, 100});
  ASSERT_EQ(TimerCount(), std::size_t{1});
  EXPECT_EQ(RecordedDelay(0), std::chrono::seconds(180));

  FireTimer(0);
  ASSERT_EQ(TimerCount(), std::size_t{2});
  EXPECT_THAT(RecordedDelay(1), Gt(std::chrono::seconds(360)));
  desc->reset();
}

TEST_F(ConnectionStallRecoveryWiringTest,
       TargetPercentileAppliedAtClientLevelAndPerCallOverrideIgnored) {
  constexpr ms kBaseTimeout(1000);

  auto run_decay_scenario =
      [&](double client_percentile,
          std::optional<double> per_call_percentile) -> ms {
    auto clock = std::make_shared<FakeSteadyClock>();
    auto stub = std::make_shared<storage::testing::MockStorageStub>();
    auto mock_cq = std::make_shared<NiceMock<MockCompletionQueueImpl>>();
    std::mutex mu;
    std::vector<ms> delays;
    std::vector<promise<StatusOr<std::chrono::system_clock::time_point>>>
        timers;
    EXPECT_CALL(*mock_cq, MakeRelativeTimer)
        .WillRepeatedly([&](std::chrono::nanoseconds d) {
          std::lock_guard<std::mutex> lk(mu);
          delays.push_back(std::chrono::duration_cast<ms>(d));
          timers.emplace_back();
          return timers.back().get_future();
        });

    auto q1 = std::make_shared<StreamReadQueue>();
    auto q2 = std::make_shared<StreamReadQueue>();
    auto q3 = std::make_shared<StreamReadQueue>();
    auto q4 = std::make_shared<StreamReadQueue>();
    EXPECT_CALL(*stub, AsyncBidiReadObject)
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeQueuedStream(
              "projects/_/buckets/b1", q1,
              internal::CancelledError("stall-cancel", GCP_ERROR_INFO()));
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeQueuedStream("projects/_/buckets/b1", q2, Status{});
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeQueuedStream("projects/_/buckets/b1", q3, Status{});
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeQueuedStream("projects/_/buckets/b1", q4, Status{});
        });

    auto conn = std::make_shared<AsyncConnectionImpl>(
        CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), stub,
        TestOptions(
            Options{}
                .set<storage_experimental::ActiveReadStallTimeoutOption>(
                    kBaseTimeout)
                .set<storage_experimental::
                         ActiveReadStallTargetPercentileOption>(
                    client_percentile)),
        clock);

    // 1. Trigger a stall on desc1 to elevate bucket b1's delay above 1000ms.
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc1 =
        Open(conn, "projects/_/buckets/b1", "obj1");
    EXPECT_STATUS_OK(desc1);
    if (!desc1) return ms(0);
    auto r1 = (*desc1)->Read({0, 10});
    {
      std::unique_lock<std::mutex> lk(mu);
      EXPECT_FALSE(timers.empty());
      if (timers.empty()) return ms(0);
      auto p = std::move(timers.back());
      lk.unlock();
      p.set_value(std::chrono::system_clock::now());
    }
    desc1->reset();

    // 2. On desc2 (optionally carrying a per-call percentile override),
    //    complete 5 fast ranges (10ms each) sent via `Flush()` so
    //    `DynamicDelay::Update(10ms)` decays bucket b1's delay.
    Options open_opts = conn->options();
    if (per_call_percentile.has_value()) {
      open_opts
          .set<storage_experimental::ActiveReadStallTargetPercentileOption>(
              *per_call_percentile);
    }
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc2 =
        Open(conn, "projects/_/buckets/b1", "obj2", std::move(open_opts));
    EXPECT_STATUS_OK(desc2);
    if (!desc2) return ms(0);
    for (int i = 1; i <= 5; ++i) {
      auto r = (*desc2)->Read({0, 4});
      clock->AdvanceTime(ms(10));
      q3->Complete(MakeChunkResponse(i, 0, "data", true));
      (void)r->Read().get();
      (void)r->Read().get();
    }
    desc2->reset();

    // 3. Observe the resulting level-0 bucket delay on a fresh descriptor.
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc3 =
        Open(conn, "projects/_/buckets/b1", "obj3");
    EXPECT_STATUS_OK(desc3);
    if (!desc3) return ms(0);
    auto r3 = (*desc3)->Read({0, 4});
    ms observed(0);
    {
      std::lock_guard<std::mutex> lk(mu);
      EXPECT_FALSE(delays.empty());
      if (!delays.empty()) observed = delays.back();
    }
    desc3->reset();
    return observed;
  };

  ms const delay_p95 = run_decay_scenario(0.95, std::nullopt);
  ms const delay_p99 = run_decay_scenario(0.99, std::nullopt);
  ms const delay_p99_with_per_call_override = run_decay_scenario(0.99, 0.50);

  // p95 decays faster than p99 after fast chunks; per-call override is ignored.
  EXPECT_THAT(delay_p95, Lt(delay_p99));
  EXPECT_EQ(delay_p99_with_per_call_override, delay_p99);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

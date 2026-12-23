// Copyright 2024 Google LLC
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

#include "google/cloud/storage/async/idempotency_policy.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/internal/async/connection_impl.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/crc32c.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <optional>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::MockAsyncInsertStream;
using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::google::protobuf::TextFormat;
using ::testing::_;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

using AsyncWriteObjectStream =
    ::google::cloud::internal::AsyncStreamingWriteRpc<
        google::storage::v2::WriteObjectRequest,
        google::storage::v2::WriteObjectResponse>;

class AsyncConnectionImplTest : public ::testing::Test {
 protected:
  std::multimap<std::string, std::string> GetMetadata(
      grpc::ClientContext& context) {
    return validate_metadata_fixture_.GetMetadata(context);
  }

 private:
  ValidateMetadataFixture validate_metadata_fixture_;
};

auto constexpr kAuthority = "storage.googleapis.com";

auto TestOptions(Options options = {}) {
  using ms = std::chrono::milliseconds;
  options = internal::MergeOptions(
      std::move(options),
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(2).clone())
          .set<storage::BackoffPolicyOption>(
              storage::ExponentialBackoffPolicy(ms(1), ms(2), 2.0).clone()));
  return DefaultOptionsAsync(std::move(options));
}

std::shared_ptr<storage::AsyncConnection> MakeTestConnection(
    CompletionQueue cq, std::shared_ptr<storage::testing::MockStorageStub> mock,
    Options options = {}) {
  return MakeAsyncConnection(std::move(cq), std::move(mock),
                             TestOptions(std::move(options)));
}

std::unique_ptr<AsyncWriteObjectStream> MakeErrorInsertStream(
    AsyncSequencer<bool>& sequencer, Status const& status) {
  auto stream = std::make_unique<MockAsyncInsertStream>();
  EXPECT_CALL(*stream, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&, status] {
    return sequencer.PushBack("Finish").then([status](auto) {
      return StatusOr<google::storage::v2::WriteObjectResponse>(status);
    });
  });
  return std::unique_ptr<AsyncWriteObjectStream>(std::move(stream));
}

auto MakeTestObject() {
  auto constexpr kExpectedResponse = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    name: "test-object"
    size: 123456
  )pb";
  auto object = google::storage::v2::Object{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedResponse, &object));
  return object;
}

TEST_F(AsyncConnectionImplTest, AsyncInsertObject) {
  auto constexpr kExpectedRequest = R"pb(
    write_object_spec {
      resource { bucket: "projects/_/buckets/test-bucket" name: "test-object" }
      if_generation_match: 0
    }
  )pb";
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncWriteObject)
      .WillOnce([&] {
        // Force at least one retry before verifying it works with successful
        // requests.
        return MakeErrorInsertStream(sequencer, TransientError());
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    internal::ImmutableOptions const& options) {
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        auto metadata = GetMetadata(*context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-request-params",
                             "bucket=projects%2F_%2Fbuckets%2Ftest-bucket"),
                        Pair("x-goog-gcs-idempotency-token", _)));
        auto stream = std::make_unique<MockAsyncInsertStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Write).WillOnce([&](auto const& request, auto) {
          auto expected = google::storage::v2::WriteObjectRequest{};
          EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
          EXPECT_THAT(request.write_object_spec(),
                      IsProtoEqual(expected.write_object_spec()));
          return sequencer.PushBack("Write");
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then([](auto) {
            google::storage::v2::WriteObjectResponse response;
            *response.mutable_resource() = MakeTestObject();
            return make_status_or(response);
          });
        });
        return std::unique_ptr<AsyncWriteObjectStream>(std::move(stream));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillRepeatedly([&sequencer](auto d) {
    auto deadline =
        std::chrono::system_clock::now() +
        std::chrono::duration_cast<std::chrono::system_clock::duration>(d);
    return sequencer.PushBack("MakeRelativeTimer").then([deadline](auto f) {
      if (f.get()) return make_status_or(deadline);
      return StatusOr<std::chrono::system_clock::time_point>(
          Status(StatusCode::kCancelled, "cancelled"));
    });
  });

  auto connection =
      MakeTestConnection(CompletionQueue(mock_cq), mock,
                         // Disable transfer timeouts in this test.
                         Options{}.set<storage::TransferStallTimeoutOption>(
                             std::chrono::seconds(0)));
  auto request = google::storage::v2::WriteObjectRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending =
      connection->InsertObject({std::move(request), storage::WritePayload(),
                                /*.options=*/connection->options()});

  // Simulate a transient failure.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(false);

  // The retry loop should create a timer.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "MakeRelativeTimer");
  next.first.set_value(true);

  // Simulate a successful request.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(pending.get(), IsOkAndHolds(IsProtoEqual(MakeTestObject())));
}

TEST_F(AsyncConnectionImplTest, AsyncInsertObjectWithTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncWriteObject).WillOnce([&] {
    auto stream = std::make_unique<MockAsyncInsertStream>();
    EXPECT_CALL(*stream, Start).WillOnce([&] {
      return sequencer.PushBack("Start");
    });
    EXPECT_CALL(*stream, Write).WillOnce([&](auto const&, auto) {
      return sequencer.PushBack("Write");
    });
    EXPECT_CALL(*stream, Finish).WillOnce([&] {
      return sequencer.PushBack("Finish").then([](auto) {
        google::storage::v2::WriteObjectResponse response;
        *response.mutable_resource() = MakeTestObject();
        return make_status_or(response);
      });
    });
    return std::unique_ptr<AsyncWriteObjectStream>(std::move(stream));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  // We will configure the connection to use 1 second timeouts.
  EXPECT_CALL(*mock_cq, MakeRelativeTimer(
                            std::chrono::nanoseconds(std::chrono::seconds(1))))
      .WillRepeatedly([&sequencer](auto d) {
        auto deadline =
            std::chrono::system_clock::now() +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(d);
        return sequencer.PushBack("MakeRelativeTimer").then([deadline](auto f) {
          if (f.get()) return make_status_or(deadline);
          return StatusOr<std::chrono::system_clock::time_point>(
              Status(StatusCode::kCancelled, "cancelled"));
        });
      });

  auto connection = MakeTestConnection(
      CompletionQueue(mock_cq), mock,
      // Disable transfer timeouts in this test.
      Options{}
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(1))
          .set<storage::TransferStallMinimumRateOption>(2 * 1024 * 1024L));
  auto pending = connection->InsertObject(
      {google::storage::v2::WriteObjectRequest{}, storage::WritePayload(),
       /*.options=*/connection->options()});

  // Because the timeout parameters are configured, the first thing to happen is
  // that a timer is set.
  auto timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "MakeRelativeTimer");
  // Then the `Start()` operation is scheduled.  Either that complete first (and
  // then cancels the timer) or the timer completes first (and cancels the
  // streaming RPC).
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  timer.first.set_value(false);  // simulate a cancelled timer.
  next.first.set_value(true);

  timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "MakeRelativeTimer");
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  timer.first.set_value(false);  // simulate a cancelled timer.
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(pending.get(), IsOkAndHolds(IsProtoEqual(MakeTestObject())));
}

TEST_F(AsyncConnectionImplTest, AsyncInsertObjectPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncWriteObject).WillOnce([&] {
    return MakeErrorInsertStream(sequencer, PermanentError());
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->InsertObject(
      {google::storage::v2::WriteObjectRequest{}, storage::WritePayload(),
       /*.options=*/connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(false);

  auto response = pending.get();
  ASSERT_THAT(response, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, AsyncInsertObjectTooManyTransients) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncWriteObject).Times(3).WillRepeatedly([&] {
    return MakeErrorInsertStream(sequencer, TransientError());
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection =
      MakeTestConnection(pool.cq(), mock,
                         Options{}.set<storage::AsyncIdempotencyPolicyOption>(
                             storage::MakeAlwaysRetryAsyncIdempotencyPolicy));
  auto pending = connection->InsertObject(
      {google::storage::v2::WriteObjectRequest{}, storage::WritePayload(),
       /*.options=*/connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Start");
    next.first.set_value(false);

    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Finish");
    next.first.set_value(false);
  }

  auto response = pending.get();
  ASSERT_THAT(response, StatusIs(TransientError().code()));
}

std::unique_ptr<AsyncWriteObjectStream> MakeChecksumCheckingInsertStream(
    AsyncSequencer<bool>& sequencer, std::size_t expected_chunks,
    std::size_t chunk_size, std::uint32_t expected_crc32c,
    std::string expected_md5,
    StatusOr<google::storage::v2::WriteObjectResponse> finish_result,
    std::size_t& writes_seen) {
  auto stream = std::make_unique<MockAsyncInsertStream>();
  EXPECT_CALL(*stream, Start).WillOnce([&sequencer] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*stream, Write)
      .Times(static_cast<int>(expected_chunks))
      .WillRepeatedly([&sequencer, &writes_seen, expected_chunks, chunk_size,
                       expected_crc32c, expected_md5 = std::move(expected_md5)](
                          google::storage::v2::WriteObjectRequest const& req,
                          grpc::WriteOptions wopt) {
        std::size_t const chunk_index = writes_seen % expected_chunks;
        SCOPED_TRACE("chunk_index=" + std::to_string(chunk_index));
        EXPECT_EQ(req.write_offset(),
                  static_cast<std::int64_t>(chunk_index * chunk_size));
        bool const is_last = (chunk_index + 1 == expected_chunks);
        EXPECT_EQ(req.finish_write(), is_last);
        EXPECT_EQ(wopt.is_last_message(), is_last);
        if (!is_last) {
          EXPECT_FALSE(req.has_object_checksums());
        } else {
          EXPECT_TRUE(req.has_object_checksums());
          EXPECT_TRUE(req.object_checksums().has_crc32c());
          EXPECT_EQ(req.object_checksums().crc32c(), expected_crc32c);
          EXPECT_EQ(req.object_checksums().md5_hash(), expected_md5);
        }
        ++writes_seen;
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*stream, Finish)
      .WillOnce(
          [&sequencer, finish_result = std::move(finish_result)]() mutable {
            return sequencer.PushBack("Finish").then(
                [r = std::move(finish_result)](future<bool>) mutable {
                  return std::move(r);
                });
          });
  return std::unique_ptr<AsyncWriteObjectStream>(std::move(stream));
}

TEST_F(AsyncConnectionImplTest, AsyncInsertObjectCallerChecksumsOnRetry) {
  static constexpr std::size_t kChunkSize = 2 * 1024 * 1024L;
  static constexpr std::size_t kChunks = 3;
  std::string const data(2 * kChunkSize + 1024, 'a');
  std::uint32_t const caller_crc32c = Crc32c(data) ^ 1U;
  std::string const caller_md5(16, 'm');

  google::storage::v2::WriteObjectResponse ok_response;
  *ok_response.mutable_resource() = MakeTestObject();

  AsyncSequencer<bool> sequencer;
  std::size_t writes_seen = 0;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncWriteObject)
      .WillOnce([&] {
        return MakeChecksumCheckingInsertStream(sequencer, kChunks, kChunkSize,
                                                caller_crc32c, caller_md5,
                                                TransientError(), writes_seen);
      })
      .WillOnce([&] {
        return MakeChecksumCheckingInsertStream(sequencer, kChunks, kChunkSize,
                                                caller_crc32c, caller_md5,
                                                ok_response, writes_seen);
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([&sequencer](std::chrono::nanoseconds d) {
        std::chrono::system_clock::time_point deadline =
            std::chrono::system_clock::now() +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(d);
        return sequencer.PushBack("MakeRelativeTimer")
            .then(
                [deadline](future<bool>) { return make_status_or(deadline); });
      });

  std::shared_ptr<storage::AsyncConnection> connection =
      MakeTestConnection(CompletionQueue(mock_cq), mock,
                         Options{}.set<storage::TransferStallTimeoutOption>(
                             std::chrono::seconds(0)));
  google::storage::v2::WriteObjectRequest request;
  request.mutable_write_object_spec()->mutable_resource()->set_bucket(
      "projects/_/buckets/test-bucket");
  request.mutable_write_object_spec()->mutable_resource()->set_name(
      "test-object");
  request.mutable_write_object_spec()->set_if_generation_match(0);
  request.mutable_object_checksums()->set_crc32c(caller_crc32c);
  request.mutable_object_checksums()->set_md5_hash(caller_md5);

  future<StatusOr<google::storage::v2::Object>> pending =
      connection->InsertObject({std::move(request), storage::WritePayload(data),
                                connection->options()});

  for (int attempt = 0; attempt < 2; ++attempt) {
    if (attempt > 0) {
      std::pair<promise<bool>, std::string> timer =
          sequencer.PopFrontWithName();
      ASSERT_EQ(timer.second, "MakeRelativeTimer");
      timer.first.set_value(true);
    }
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Start");
    next.first.set_value(true);

    for (std::size_t i = 0; i < kChunks; ++i) {
      next = sequencer.PopFrontWithName();
      ASSERT_EQ(next.second, "Write");
      next.first.set_value(true);
    }

    next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Finish");
    next.first.set_value(true);
  }

  EXPECT_EQ(writes_seen, 2 * kChunks);
  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(), IsOkAndHolds(IsProtoEqual(MakeTestObject())));
}

#include "google/cloud/internal/disable_deprecation_warnings.inc"
TEST_F(AsyncConnectionImplTest, AsyncInsertObjectCallerChecksumsWithOptions) {
  static constexpr std::size_t kChunkSize = 2 * 1024 * 1024L;
  static constexpr std::size_t kChunks = 2;
  std::string const data(2 * kChunkSize, 'a');
  std::uint32_t const option_crc32c = Crc32c(data) ^ 1U;
  ASSERT_NE(option_crc32c, 0U);
  std::string const option_md5(16, 'o');
  std::string const caller_md5(16, 'm');

  struct Case {
    std::string label;
    std::optional<std::uint32_t> request_crc32c;
    std::optional<std::string> request_md5;
    std::uint32_t expected_crc32c;
    std::string expected_md5;
  };
  std::vector<Case> const cases = {
      {"CallerMd5OverridesOptionMd5", std::nullopt, caller_md5, option_crc32c,
       caller_md5},
      {"CallerZeroCrc32cOverridesOptionCrc32c", 0U, std::nullopt, 0U,
       option_md5},
  };

  google::storage::v2::WriteObjectResponse ok_response;
  *ok_response.mutable_resource() = MakeTestObject();

  AsyncSequencer<bool> sequencer;
  std::size_t writes_seen = 0;
  auto mock = std::make_shared<MockStorageStub>();
  {
    ::testing::InSequence seq;
    for (Case const& tc : cases) {
      EXPECT_CALL(*mock, AsyncWriteObject).WillOnce([&, tc] {
        return MakeChecksumCheckingInsertStream(
            sequencer, kChunks, kChunkSize, tc.expected_crc32c, tc.expected_md5,
            ok_response, writes_seen);
      });
    }
  }

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  std::shared_ptr<storage::AsyncConnection> connection = MakeTestConnection(
      CompletionQueue(mock_cq), mock,
      Options{}
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(0))
          .set<storage::UseCrc32cValueOption>(option_crc32c)
          .set<storage::UseMD5ValueOption>(option_md5));

  for (Case const& tc : cases) {
    SCOPED_TRACE(tc.label);
    google::storage::v2::WriteObjectRequest request;
    request.mutable_write_object_spec()->mutable_resource()->set_bucket(
        "projects/_/buckets/test-bucket");
    request.mutable_write_object_spec()->mutable_resource()->set_name(
        "test-object");
    request.mutable_write_object_spec()->set_if_generation_match(0);
    if (tc.request_crc32c.has_value()) {
      request.mutable_object_checksums()->set_crc32c(*tc.request_crc32c);
    }
    if (tc.request_md5.has_value()) {
      request.mutable_object_checksums()->set_md5_hash(*tc.request_md5);
    }

    future<StatusOr<google::storage::v2::Object>> pending =
        connection->InsertObject({std::move(request),
                                  storage::WritePayload(data),
                                  connection->options()});

    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Start");
    next.first.set_value(true);

    for (std::size_t i = 0; i < kChunks; ++i) {
      next = sequencer.PopFrontWithName();
      ASSERT_EQ(next.second, "Write");
      next.first.set_value(true);
    }

    next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Finish");
    next.first.set_value(true);

    ASSERT_TRUE(pending.is_ready());
    EXPECT_THAT(pending.get(), IsOkAndHolds(IsProtoEqual(MakeTestObject())));
  }
  EXPECT_EQ(writes_seen, cases.size() * kChunks);
}
#include "google/cloud/internal/diagnostics_pop.inc"

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

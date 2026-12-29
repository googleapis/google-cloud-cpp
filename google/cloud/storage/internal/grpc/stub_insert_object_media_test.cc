// Copyright 2020 Google LLC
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

#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/grpc/stub.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <cstdint>
#include <map>
#include <string>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::TransferStallTimeoutOption;
using ::google::cloud::storage::internal::InsertObjectMediaRequest;
using ::google::cloud::storage::testing::ExtractContextMarker;
using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
using ::google::cloud::storage::testing::MockInsertStream;
using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::StatusIs;
using ::google::protobuf::TextFormat;
using ::testing::_;
using ::testing::ByMove;
using ::testing::DoubleNear;
using ::testing::HasSubstr;
using ::testing::Pair;
using ::testing::Return;
using ::testing::StrictMock;
using ::testing::UnorderedElementsAre;

/// @verify that small objects are inserted with a single Write() call.
TEST(GrpcClientInsertObjectMediaTest, Small) {
  auto constexpr kResponseText =
      R"pb(resource {
             bucket: "test-bucket"
             name: "test-object"
             generation: 12345
           })pb";
  google::storage::v2::WriteObjectResponse response;
  ASSERT_TRUE(TextFormat::ParseFromString(kResponseText, &response));

  auto constexpr kWriteRequestText = R"pb(
    write_object_spec {
      resource: { bucket: "projects/_/buckets/test-bucket" name: "test-object" }
    }
    checksummed_data {
      content: "The quick brown fox jumps over the lazy dog"
      # grpc_client_object_request_test.cc documents this magic value
      crc32c: 0x22620404
      # MD5 is disabled by default
    }
    object_checksums {
      crc32c: 0x22620404
      # MD5 is disabled by default
    }
    finish_write: true
  )pb";
  google::storage::v2::WriteObjectRequest write_request;
  ASSERT_TRUE(TextFormat::ParseFromString(kWriteRequestText, &write_request));

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject).WillOnce([&] {
    ::testing::InSequence sequence;
    auto stream = std::make_unique<MockInsertStream>();
    EXPECT_CALL(*stream, Write(IsProtoEqual(write_request), _))
        .WillOnce(Return(true));
    EXPECT_CALL(*stream, Close).WillOnce(Return(response));
    return stream;
  });

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> unused;
  auto client = std::make_unique<GrpcStub>(mock, unused, Options{});
  auto context = rest_internal::RestContext{};
  auto metadata = client->InsertObjectMedia(
      context, client->options(),
      InsertObjectMediaRequest("test-bucket", "test-object",
                               "The quick brown fox jumps over the lazy dog"));
  ASSERT_STATUS_OK(metadata);
  EXPECT_EQ(metadata->bucket(), "test-bucket");
  EXPECT_EQ(metadata->name(), "test-object");
  EXPECT_EQ(metadata->generation(), 12345);
}

/// @verify that stall timeouts are reported correctly.
TEST(GrpcClientInsertObjectMediaTest, StallTimeoutWrite) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject).WillOnce([&] {
    ::testing::InSequence sequence;
    auto stream = std::make_unique<MockInsertStream>();
    EXPECT_CALL(*stream, Cancel).Times(1);
    EXPECT_CALL(*stream, Write).WillOnce(Return(false));
    EXPECT_CALL(*stream, Close)
        .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
    return stream;
  });

  auto const expected = std::chrono::seconds(42);
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer(std::chrono::nanoseconds(expected)))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::chrono::system_clock::now())))));
  auto cq = CompletionQueue(mock_cq);

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> unused;
  auto client =
      std::make_unique<GrpcStub>(mock, unused,
                                 Options{}
                                     .set<TransferStallTimeoutOption>(expected)
                                     .set<GrpcCompletionQueueOption>(cq));
  auto context = rest_internal::RestContext{};
  auto metadata = client->InsertObjectMedia(
      context, client->options(),
      InsertObjectMediaRequest("test-bucket", "test-object",
                               "The quick brown fox jumps over the lazy dog"));
  EXPECT_THAT(metadata,
              StatusIs(StatusCode::kDeadlineExceeded, HasSubstr("Write()")));
}

/// @verify that stall timeouts are reported correctly.
TEST(GrpcClientInsertObjectMediaTest, StallTimeoutClose) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject).WillOnce([&] {
    ::testing::InSequence sequence;
    auto stream = std::make_unique<MockInsertStream>();
    EXPECT_CALL(*stream, Write).WillOnce(Return(false));
    EXPECT_CALL(*stream, Cancel).Times(1);
    EXPECT_CALL(*stream, Close)
        .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
    return stream;
  });

  auto const expected = std::chrono::seconds(42);
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer(std::chrono::nanoseconds(expected)))
      .WillOnce(Return(ByMove(
          make_ready_future(StatusOr<std::chrono::system_clock::time_point>(
              Status{StatusCode::kCancelled, "test-only"})))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::chrono::system_clock::now())))));
  auto cq = CompletionQueue(mock_cq);

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> unused;
  auto client =
      std::make_unique<GrpcStub>(mock, unused,
                                 Options{}
                                     .set<TransferStallTimeoutOption>(expected)
                                     .set<GrpcCompletionQueueOption>(cq));
  auto context = rest_internal::RestContext{};
  auto metadata = client->InsertObjectMedia(
      context, client->options(),
      InsertObjectMediaRequest("test-bucket", "test-object",
                               "The quick brown fox jumps over the lazy dog"));
  EXPECT_THAT(metadata,
              StatusIs(StatusCode::kDeadlineExceeded, HasSubstr("Close()")));
}

TEST(GrpcClientInsertObjectMediaTest,
     RecordsStallDurationOnWriteAndCloseWatchdogAborts) {
  std::chrono::seconds constexpr kTimeout(42);
  std::size_t constexpr kStallMinimumRate =
      2 * google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject)
      .WillOnce([&] {
        ::testing::InSequence sequence;
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Write).WillOnce(Return(false));
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
        return stream;
      })
      .WillOnce([&] {
        ::testing::InSequence sequence;
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(true));
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
        return stream;
      })
      .WillOnce([&] {
        // Write() fails without timing out, then Close() in
        // HandleWriteObjectError stalls.
        ::testing::InSequence sequence;
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(false));
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
        return stream;
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kTimeout) / 2))
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(std::chrono::system_clock::now())))))
      .WillOnce(Return(ByMove(
          make_ready_future(StatusOr<std::chrono::system_clock::time_point>(
              Status(StatusCode::kCancelled, "cancelled"))))))
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(std::chrono::system_clock::now())))))
      .WillOnce(Return(ByMove(
          make_ready_future(StatusOr<std::chrono::system_clock::time_point>(
              Status(StatusCode::kCancelled, "cancelled"))))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::chrono::system_clock::now())))));
  CompletionQueue cq(mock_cq);

  std::map<std::string, std::string> write_attrs;
  std::map<std::string, std::string> close_attrs;
  std::map<std::string, std::string> error_close_attrs;
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(21.0, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{51});
        write_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{52});
        close_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{53});
        error_close_attrs = ExtractStringMetricAttrs(kv);
      });
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "storage.googleapis.com");

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> unused;
  auto client = std::make_unique<GrpcStub>(
      mock, unused,
      Options{}
          .set<TransferStallTimeoutOption>(kTimeout)
          .set<storage::TransferStallMinimumRateOption>(kStallMinimumRate)
          .set<GrpcCompletionQueueOption>(cq),
      debug_metrics);
  rest_internal::RestContext context;

  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{51});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    StatusOr<storage::ObjectMetadata> write_res = client->InsertObjectMedia(
        context, client->options(),
        InsertObjectMediaRequest("test-bucket", "test-object", "payload"));
    EXPECT_THAT(write_res,
                StatusIs(StatusCode::kDeadlineExceeded, HasSubstr("Write()")));
  }
  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{52});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    StatusOr<storage::ObjectMetadata> close_res = client->InsertObjectMedia(
        context, client->options(),
        InsertObjectMediaRequest("test-bucket", "test-object", "payload"));
    EXPECT_THAT(close_res,
                StatusIs(StatusCode::kDeadlineExceeded, HasSubstr("Close()")));
  }
  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{53});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    StatusOr<storage::ObjectMetadata> err_close_res = client->InsertObjectMedia(
        context, client->options(),
        InsertObjectMediaRequest("test-bucket", "test-object", "payload"));
    EXPECT_THAT(err_close_res,
                StatusIs(StatusCode::kDeadlineExceeded, HasSubstr("Close()")));
  }

  auto expected_attrs = UnorderedElementsAre(
      Pair("gcp.client.version", SemanticVersionString()),
      Pair("gcp.client.artifact", "google-cloud-cpp"),
      Pair("gcp.client.service", "storage"),
      Pair("server.address", "storage.googleapis.com"),
      Pair("rpc.system.name", "grpc"),
      Pair("gcp.storage.operation", "WriteObject"),
      Pair("rpc.method", "google.storage.v2.Storage/WriteObject"),
      Pair("network.path", "unknown"));
  EXPECT_THAT(write_attrs, expected_attrs);
  EXPECT_THAT(close_attrs, expected_attrs);
  EXPECT_THAT(error_close_attrs, expected_attrs);
}

TEST(GrpcClientInsertObjectMediaTest,
     DoesNotRecordStallDurationOnSuccessOrNonStallError) {
  std::chrono::seconds constexpr kTimeout(15);
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject)
      .WillOnce([&] {
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(true));
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
        EXPECT_CALL(*stream, GetRequestMetadata).Times(1);
        return stream;
      })
      .WillOnce([&] {
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(false));
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(Status(StatusCode::kUnavailable, "try-again")));
        return stream;
      })
      .WillOnce([&] {
        // Non-watchdog kDeadlineExceeded during Write() error path.
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(false));
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "server")));
        return stream;
      })
      .WillOnce([&] {
        // Non-watchdog kDeadlineExceeded during CloseWriteObjectStream().
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(true));
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "server")));
        return stream;
      })
      .WillOnce([&] {
        // 0s timeout: no timer created.
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(true));
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
        EXPECT_CALL(*stream, GetRequestMetadata).Times(1);
        return stream;
      })
      .WillOnce([&] {
        // -1s timeout: even when timer fires, negative timeout is not recorded.
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Write).WillOnce(Return(false));
        EXPECT_CALL(*stream, Close)
            .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
        return stream;
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer(std::chrono::nanoseconds(kTimeout)))
      .Times(8)
      .WillRepeatedly([] {
        return make_ready_future(
            StatusOr<std::chrono::system_clock::time_point>(
                Status(StatusCode::kCancelled, "cancelled")));
      });
  EXPECT_CALL(*mock_cq, MakeRelativeTimer(
                            std::chrono::nanoseconds(std::chrono::seconds(-1))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::chrono::system_clock::now())))));
  CompletionQueue cq(mock_cq);

  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(_, _, _)).Times(0);
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "storage.googleapis.com");

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> unused;
  auto client =
      std::make_unique<GrpcStub>(mock, unused,
                                 Options{}
                                     .set<TransferStallTimeoutOption>(kTimeout)
                                     .set<GrpcCompletionQueueOption>(cq),
                                 debug_metrics);
  rest_internal::RestContext context;

  EXPECT_STATUS_OK(client->InsertObjectMedia(
      context, client->options(),
      InsertObjectMediaRequest("test-bucket", "test-object", "payload")));
  EXPECT_THAT(
      client->InsertObjectMedia(
          context, client->options(),
          InsertObjectMediaRequest("test-bucket", "test-object", "payload")),
      StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(
      client->InsertObjectMedia(
          context, client->options(),
          InsertObjectMediaRequest("test-bucket", "test-object", "payload")),
      StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(
      client->InsertObjectMedia(
          context, client->options(),
          InsertObjectMediaRequest("test-bucket", "test-object", "payload")),
      StatusIs(StatusCode::kDeadlineExceeded));
  Options const zero_opts =
      Options(client->options())
          .set<TransferStallTimeoutOption>(std::chrono::seconds(0));
  EXPECT_STATUS_OK(client->InsertObjectMedia(
      context, zero_opts,
      InsertObjectMediaRequest("test-bucket", "test-object", "payload")));
  Options const neg_opts =
      Options(client->options())
          .set<TransferStallTimeoutOption>(std::chrono::seconds(-1));
  EXPECT_THAT(
      client->InsertObjectMedia(
          context, neg_opts,
          InsertObjectMediaRequest("test-bucket", "test-object", "payload")),
      StatusIs(StatusCode::kDeadlineExceeded, HasSubstr("Write()")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

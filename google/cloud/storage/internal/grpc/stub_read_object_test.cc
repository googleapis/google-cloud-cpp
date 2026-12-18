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
#include "google/cloud/storage/internal/grpc/object_read_source.h"
#include "google/cloud/storage/internal/grpc/stub.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/options.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/storage/v2/storage.pb.h"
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

using ::google::cloud::storage::DownloadStallTimeoutOption;
using ::google::cloud::storage::testing::ExtractContextMarker;
using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
using ::google::cloud::storage::testing::MockObjectMediaStream;
using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::StatusIs;
using ::google::protobuf::TextFormat;
using ::google::storage::v2::ReadObjectRequest;
using ::testing::_;
using ::testing::ByMove;
using ::testing::DoubleNear;
using ::testing::NotNull;
using ::testing::Pair;
using ::testing::Return;
using ::testing::StrictMock;
using ::testing::UnorderedElementsAre;

/// @test Verify downloads can be configured to have no timeouts.
TEST(GrpcClientReadObjectTest, WithNoTimeout) {
  auto constexpr kExpectedRequestText =
      R"pb(bucket: "projects/_/buckets/test-bucket" object: "test-object")pb";
  ReadObjectRequest expected_request;
  ASSERT_TRUE(
      TextFormat::ParseFromString(kExpectedRequestText, &expected_request));

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([&](auto, auto const&, ReadObjectRequest const& request) {
        EXPECT_THAT(request, IsProtoEqual(expected_request));
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read).WillOnce(Return(Status{}));
        EXPECT_CALL(*stream, GetRequestMetadata).Times(1);
        return stream;
      });
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(0);
  auto cq = CompletionQueue(mock_cq);

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> iam;
  auto client = std::make_unique<GrpcStub>(
      mock, iam,
      Options{}
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(0))
          .set<GrpcCompletionQueueOption>(cq));
  auto context = rest_internal::RestContext{};
  auto stream = client->ReadObject(
      context, client->options(),
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object"));
  ASSERT_STATUS_OK(stream);
  ASSERT_THAT(stream->get(), NotNull());
  std::vector<char> unused(1024);
  auto response = (*stream)->Read(unused.data(), unused.size());
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bytes_received, 0);
}

/// @test Verify options can configured to have timeouts.
TEST(GrpcClientReadObjectTest, WithDefaultTimeout) {
  auto constexpr kExpectedRequestText =
      R"pb(bucket: "projects/_/buckets/test-bucket" object: "test-object")pb";
  ReadObjectRequest expected_request;
  ASSERT_TRUE(
      TextFormat::ParseFromString(kExpectedRequestText, &expected_request));

  auto constexpr kStallTimeout = std::chrono::seconds(3);
  auto constexpr kStallMinimumRate =
      2 * google::storage::v2::ServiceConstants::MAX_READ_CHUNK_BYTES;

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([&](auto, auto const&, ReadObjectRequest const& request) {
        EXPECT_THAT(request, IsProtoEqual(expected_request));
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read).WillOnce(Return(Status{}));
        EXPECT_CALL(*stream, Cancel).Times(1);
        return stream;
      });
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStallTimeout) / 2))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::chrono::system_clock::now())))));
  auto cq = CompletionQueue(mock_cq);

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> iam;
  auto client = std::make_unique<GrpcStub>(
      mock, iam,
      Options{}
          .set<storage::DownloadStallTimeoutOption>(kStallTimeout)
          .set<storage::DownloadStallMinimumRateOption>(kStallMinimumRate)
          .set<GrpcCompletionQueueOption>(cq));
  auto context = rest_internal::RestContext{};
  auto stream = client->ReadObject(
      context, client->options(),
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object"));
  ASSERT_STATUS_OK(stream);
  ASSERT_THAT(stream->get(), NotNull());
  std::vector<char> unused(1024);
  auto response = (*stream)->Read(unused.data(), unused.size());
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
}

TEST(GrpcClientReadObjectTest, RecordsStallDurationOnWatchdogAbort) {
  std::chrono::seconds constexpr kStallTimeout(3);
  std::size_t constexpr kStallMinimumRate =
      2 * google::storage::v2::ServiceConstants::MAX_READ_CHUNK_BYTES;

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject).WillOnce([&] {
    auto stream = std::make_unique<MockObjectMediaStream>();
    EXPECT_CALL(*stream, Read).WillOnce(Return(Status{}));
    EXPECT_CALL(*stream, Cancel).Times(1);
    return stream;
  });
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStallTimeout) / 2))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::chrono::system_clock::now())))));
  CompletionQueue cq(mock_cq);

  std::map<std::string, std::string> recorded_attrs;
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(1.5, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{41});
        recorded_attrs = ExtractStringMetricAttrs(kv);
      });
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "storage.googleapis.com");

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> iam;
  auto client = std::make_unique<GrpcStub>(
      mock, iam,
      Options{}
          .set<storage::DownloadStallTimeoutOption>(kStallTimeout)
          .set<storage::DownloadStallMinimumRateOption>(kStallMinimumRate)
          .set<GrpcCompletionQueueOption>(cq),
      debug_metrics);
  rest_internal::RestContext context;

  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> stream;
  {
    opentelemetry::context::Context open_ctx("trace_marker", std::int64_t{41});
    auto token = opentelemetry::context::RuntimeContext::Attach(open_ctx);
    stream = client->ReadObject(context, client->options(),
                                storage::internal::ReadObjectRangeRequest(
                                    "test-bucket", "test-object"));
  }
  ASSERT_STATUS_OK(stream);
  ASSERT_THAT(stream->get(), NotNull());

  // Use a different active context during Read() to prove the open-time context
  // was captured.
  opentelemetry::context::Context read_ctx("trace_marker", std::int64_t{99});
  auto read_token = opentelemetry::context::RuntimeContext::Attach(read_ctx);
  std::vector<char> unused(1024);
  StatusOr<storage::internal::ReadSourceResult> response =
      (*stream)->Read(unused.data(), unused.size());
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_FALSE((*stream)->IsOpen());

  EXPECT_THAT(recorded_attrs,
              UnorderedElementsAre(
                  Pair("gcp.client.version", SemanticVersionString()),
                  Pair("gcp.client.artifact", "google-cloud-cpp"),
                  Pair("gcp.client.service", "storage"),
                  Pair("server.address", "storage.googleapis.com"),
                  Pair("rpc.system.name", "grpc"),
                  Pair("gcp.storage.operation", "ReadObject"),
                  Pair("rpc.method", "google.storage.v2.Storage/ReadObject"),
                  Pair("network.path", "unknown")));
}

TEST(GrpcClientReadObjectTest,
     DoesNotRecordStallDurationOnNormalReadOrNonStallError) {
  std::chrono::seconds constexpr kStallTimeout(5);
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([&] {
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read).WillOnce(Return(Status{}));
        EXPECT_CALL(*stream, GetRequestMetadata).Times(1);
        return stream;
      })
      .WillOnce([&] {
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(Status(StatusCode::kUnavailable, "try-again")));
        EXPECT_CALL(*stream, GetRequestMetadata).Times(1);
        return stream;
      })
      .WillOnce([&] {
        // Non-watchdog kDeadlineExceeded (timer was cancelled).
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "server")));
        EXPECT_CALL(*stream, GetRequestMetadata).Times(1);
        return stream;
      })
      .WillOnce([&] {
        // 0s timeout: no timer created.
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read).WillOnce(Return(Status{}));
        EXPECT_CALL(*stream, GetRequestMetadata).Times(1);
        return stream;
      })
      .WillOnce([&] {
        // -1s timeout: even if timer fires, negative timeout must not record.
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read).WillOnce(Return(Status{}));
        EXPECT_CALL(*stream, Cancel).Times(1);
        return stream;
      });
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq,
              MakeRelativeTimer(std::chrono::nanoseconds(kStallTimeout)))
      .Times(3)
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

  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> iam;
  auto client = std::make_unique<GrpcStub>(
      mock, iam,
      Options{}
          .set<storage::DownloadStallTimeoutOption>(kStallTimeout)
          .set<GrpcCompletionQueueOption>(cq),
      debug_metrics);
  rest_internal::RestContext context;
  std::vector<char> unused(1024);

  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> ok_stream =
      client->ReadObject(context, client->options(),
                         storage::internal::ReadObjectRangeRequest(
                             "test-bucket", "test-object"));
  ASSERT_STATUS_OK(ok_stream);
  EXPECT_STATUS_OK((*ok_stream)->Read(unused.data(), unused.size()));

  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> err_stream =
      client->ReadObject(context, client->options(),
                         storage::internal::ReadObjectRangeRequest(
                             "test-bucket", "test-object"));
  ASSERT_STATUS_OK(err_stream);
  EXPECT_THAT((*err_stream)->Read(unused.data(), unused.size()),
              StatusIs(StatusCode::kUnavailable));

  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>>
      non_watchdog_stream =
          client->ReadObject(context, client->options(),
                             storage::internal::ReadObjectRangeRequest(
                                 "test-bucket", "test-object"));
  ASSERT_STATUS_OK(non_watchdog_stream);
  EXPECT_THAT((*non_watchdog_stream)->Read(unused.data(), unused.size()),
              StatusIs(StatusCode::kDeadlineExceeded));

  Options const zero_opts =
      Options(client->options())
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(0));
  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> zero_stream =
      client->ReadObject(context, zero_opts,
                         storage::internal::ReadObjectRangeRequest(
                             "test-bucket", "test-object"));
  ASSERT_STATUS_OK(zero_stream);
  EXPECT_STATUS_OK((*zero_stream)->Read(unused.data(), unused.size()));

  Options const neg_opts =
      Options(client->options())
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(-1));
  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> neg_stream =
      client->ReadObject(context, neg_opts,
                         storage::internal::ReadObjectRangeRequest(
                             "test-bucket", "test-object"));
  ASSERT_STATUS_OK(neg_stream);
  EXPECT_THAT((*neg_stream)->Read(unused.data(), unused.size()),
              StatusIs(StatusCode::kDeadlineExceeded));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

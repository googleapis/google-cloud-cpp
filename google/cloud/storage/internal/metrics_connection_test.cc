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

#include "google/cloud/storage/internal/metrics_connection.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/object_read_stream.h"
#include "google/cloud/storage/testing/mock_client.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/attribute_value.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <cstdint>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::MockClient;
using ::google::cloud::storage::testing::MockObjectReadSource;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::ByMove;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::Return;

using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;
using HistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

std::map<std::string, std::string> ExtractStringAttrs(
    opentelemetry::common::KeyValueIterable const& iterable) {
  std::map<std::string, std::string> result;
  iterable.ForEachKeyValue(
      [&](opentelemetry::nostd::string_view key,
          opentelemetry::common::AttributeValue value) noexcept {
        if (auto const* sv =
                opentelemetry::nostd::get_if<opentelemetry::nostd::string_view>(
                    &value)) {
          result.emplace(std::string(key.data(), key.size()),
                         std::string(sv->data(), sv->size()));
        }
        return true;
      });
  return result;
}

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

struct RecordedOp {
  std::map<std::string, std::string> op_attrs;
  std::map<std::string, std::string> dur_attrs;
  double duration = -1.0;
  std::int64_t op_ctx_marker = 0;
  std::int64_t dur_ctx_marker = 0;
};

struct MetricsHarness {
  std::shared_ptr<OperationMetrics> metrics;
  std::vector<RecordedOp> ops;
};

std::unique_ptr<MetricsHarness> MakeHarness(
    std::string server_address = "storage.googleapis.com",
    std::string rpc_system = "grpc") {
  auto harness = std::make_unique<MetricsHarness>();
  MetricsHarness* h = harness.get();

  auto ops_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([h](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        h->ops.push_back(
            {ExtractStringAttrs(kv), {}, -1.0, ExtractMarker(ctx), 0});
      });

  auto dur_hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*dur_hist, Record(Ge(0.0), _, _))
      .WillRepeatedly([h](double value,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        ASSERT_FALSE(h->ops.empty());
        h->ops.back().dur_attrs = ExtractStringAttrs(kv);
        h->ops.back().duration = value;
        h->ops.back().dur_ctx_marker = ExtractMarker(ctx);
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter(Eq("gcp.storage.client.operations"),
                                          _, Eq("{operation}")))
      .WillOnce(Return(ByMove(CounterPtr(ops_counter.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram(Eq("gcp.client.request.duration"),
                                            _, Eq("s")))
      .WillOnce(Return(ByMove(HistPtr(dur_hist.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));

  harness->metrics = std::make_shared<OperationMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      std::move(server_address), std::move(rpc_system));
  return harness;
}

TEST(MetricsConnectionTest, RecordsUnarySuccessErrorAndContext) {
  struct TestOption {
    using Type = int;
  };
  std::unique_ptr<MetricsHarness> harness =
      MakeHarness("storage.googleapis.com", "http");
  auto mock = std::make_shared<MockClient>();
  EXPECT_CALL(*mock, options).WillOnce(Return(Options{}.set<TestOption>(7)));
  EXPECT_CALL(*mock, GetObjectMetadata)
      .WillOnce(Return(storage::ObjectMetadata{}))
      .WillOnce(Return(Status(StatusCode::kNotFound, "no such object")));
  EXPECT_CALL(*mock, InsertObjectMedia)
      .WillOnce(Return(storage::ObjectMetadata{}));
  EXPECT_CALL(*mock, PatchBucket).WillOnce(Return(storage::BucketMetadata{}));
  EXPECT_CALL(*mock, PatchBucketAcl)
      .WillOnce(Return(storage::BucketAccessControl{}));
  EXPECT_CALL(*mock, DeleteResumableUpload)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  EXPECT_CALL(*mock, InspectStackStructure)
      .WillOnce(Return(std::vector<std::string>{"MockClient"}));

  std::shared_ptr<storage::internal::StorageConnection> conn =
      MakeMetricsConnection(mock, harness->metrics);
  EXPECT_EQ(conn->options().get<TestOption>(), 7);
  EXPECT_THAT(conn->InspectStackStructure(),
              ElementsAre("MockClient", "MetricsConnection"));

  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{42}));
    ASSERT_STATUS_OK(conn->GetObjectMetadata(
        storage::internal::GetObjectMetadataRequest("bucket", "obj")));
  }
  EXPECT_THAT(conn->GetObjectMetadata(
                  storage::internal::GetObjectMetadataRequest("bucket", "obj")),
              StatusIs(StatusCode::kNotFound));
  ASSERT_STATUS_OK(conn->InsertObjectMedia(
      storage::internal::InsertObjectMediaRequest("bucket", "obj", "data")));
  ASSERT_STATUS_OK(conn->PatchBucket(storage::internal::PatchBucketRequest(
      "bucket", storage::BucketMetadataPatchBuilder{})));
  ASSERT_STATUS_OK(
      conn->PatchBucketAcl(storage::internal::PatchBucketAclRequest(
          "bucket", "allUsers", storage::BucketAccessControlPatchBuilder{})));
  ASSERT_STATUS_OK(conn->DeleteResumableUpload(
      storage::internal::DeleteResumableUploadRequest("upload-id")));

  ASSERT_EQ(harness->ops.size(), 6U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "GetObject");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "Client::GetObjectMetadata");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/GetObject");
  EXPECT_GE(harness->ops[0].duration, 0.0);
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 42);
  EXPECT_EQ(harness->ops[0].dur_ctx_marker, 42);

  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "NOT_FOUND");
  EXPECT_EQ(harness->ops[1].op_ctx_marker, 0);

  EXPECT_EQ(harness->ops[2].op_attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(harness->ops[2].op_attrs["gcp.client.method"],
            "Client::InsertObject");
  EXPECT_EQ(harness->ops[2].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/WriteObject");

  EXPECT_EQ(harness->ops[3].op_attrs["gcp.storage.operation"], "UpdateBucket");
  EXPECT_EQ(harness->ops[3].op_attrs["gcp.client.method"],
            "Client::PatchBucket");
  EXPECT_EQ(harness->ops[4].op_attrs["gcp.storage.operation"],
            "UpdateBucketAcl");
  EXPECT_EQ(harness->ops[4].op_attrs["gcp.client.method"],
            "Client::PatchBucketAcl");
  EXPECT_EQ(harness->ops[5].op_attrs["gcp.storage.operation"],
            "CancelResumableWrite");
  EXPECT_EQ(harness->ops[5].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/CancelResumableWrite");
}

TEST(MetricsConnectionTest, ReadObjectLifecycleAndContextPropagation) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockClient>();

  // 1. Open failure records immediately with active Context.
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(
          ByMove(StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>>(
              Status(StatusCode::kPermissionDenied, "denied")))))
      // 2. Multi-chunk Read: first chunk leaves IsOpen()==true (no record),
      //    second chunk reaches EOF (IsOpen()==false -> records once),
      //    subsequent Close() and dtor do not re-record.
      .WillOnce([&](storage::internal::ReadObjectRangeRequest const&) {
        auto src = std::make_unique<MockObjectReadSource>();
        EXPECT_CALL(*src, Read)
            .WillOnce(Return(storage::internal::ReadSourceResult{4, {}}))
            .WillOnce(Return(storage::internal::ReadSourceResult{2, {}}));
        EXPECT_CALL(*src, IsOpen)
            .WillOnce(Return(true))    // after 1st Read
            .WillOnce(Return(true))    // explicit (*r)->IsOpen() check
            .WillOnce(Return(false));  // after 2nd Read (EOF)
        EXPECT_CALL(*src, Close)
            .WillOnce(Return(storage::internal::HttpResponse{200, {}, {}}));
        return std::unique_ptr<storage::internal::ObjectReadSource>(
            std::move(src));
      })
      // 3. Mid-stream Read error -> records error once.
      .WillOnce([&](storage::internal::ReadObjectRangeRequest const&) {
        auto src = std::make_unique<MockObjectReadSource>();
        EXPECT_CALL(*src, Read)
            .WillOnce(Return(Status(StatusCode::kUnavailable, "reset")));
        return std::unique_ptr<storage::internal::ObjectReadSource>(
            std::move(src));
      })
      // 4. Early Close() before EOF returning OK -> records OK once on Close().
      .WillOnce([&](storage::internal::ReadObjectRangeRequest const&) {
        auto src = std::make_unique<MockObjectReadSource>();
        EXPECT_CALL(*src, Close)
            .WillOnce(Return(storage::internal::HttpResponse{200, {}, {}}));
        return std::unique_ptr<storage::internal::ObjectReadSource>(
            std::move(src));
      })
      // 5. Early Close() before EOF returning error -> records error once.
      .WillOnce([&](storage::internal::ReadObjectRangeRequest const&) {
        auto src = std::make_unique<MockObjectReadSource>();
        EXPECT_CALL(*src, Close)
            .WillOnce(Return(Status(StatusCode::kInternal, "close failed")));
        return std::unique_ptr<storage::internal::ObjectReadSource>(
            std::move(src));
      })
      // 6. Abandoned reader -> destructor records OK once with saved Context.
      .WillOnce([&](storage::internal::ReadObjectRangeRequest const&) {
        return std::unique_ptr<storage::internal::ObjectReadSource>(
            std::make_unique<MockObjectReadSource>());
      });

  std::shared_ptr<storage::internal::StorageConnection> conn =
      MakeMetricsConnection(mock, harness->metrics);
  storage::internal::ReadObjectRangeRequest const req("bucket", "obj");

  // 1. Open failure
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{11}));
    EXPECT_THAT(conn->ReadObject(req), StatusIs(StatusCode::kPermissionDenied));
  }
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "Client::ReadObject");
  EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/ReadObject");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "PERMISSION_DENIED");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 11);
  EXPECT_GE(harness->ops[0].duration, 0.0);

  // 2. Multi-chunk Read -> EOF (context detached before Read!)
  {
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker",
                                              std::int64_t{22}));
      r = conn->ReadObject(req);
    }
    ASSERT_STATUS_OK(r);
    char buf[8];
    ASSERT_STATUS_OK((*r)->Read(buf, sizeof(buf)));
    EXPECT_TRUE((*r)->IsOpen());
    EXPECT_EQ(harness->ops.size(), 1U);  // Not yet recorded while open.
    ASSERT_STATUS_OK((*r)->Read(buf, sizeof(buf)));
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
    EXPECT_EQ(harness->ops[1].op_ctx_marker, 22);
    EXPECT_EQ(harness->ops[1].dur_ctx_marker, 22);
    ASSERT_STATUS_OK((*r)->Close());
    EXPECT_EQ(harness->ops.size(), 2U);
  }
  EXPECT_EQ(harness->ops.size(), 2U);

  // 3. Mid-stream Read error
  {
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        conn->ReadObject(req);
    ASSERT_STATUS_OK(r);
    char buf[8];
    EXPECT_THAT((*r)->Read(buf, sizeof(buf)),
                StatusIs(StatusCode::kUnavailable));
    ASSERT_EQ(harness->ops.size(), 3U);
    EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "UNAVAILABLE");
  }
  EXPECT_EQ(harness->ops.size(), 3U);

  // 4. Early Close() returning OK
  {
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        conn->ReadObject(req);
    ASSERT_STATUS_OK(r);
    ASSERT_STATUS_OK((*r)->Close());
    ASSERT_EQ(harness->ops.size(), 4U);
    EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "OK");
  }
  EXPECT_EQ(harness->ops.size(), 4U);

  // 5. Early Close() returning error
  {
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        conn->ReadObject(req);
    ASSERT_STATUS_OK(r);
    EXPECT_THAT((*r)->Close(), StatusIs(StatusCode::kInternal));
    ASSERT_EQ(harness->ops.size(), 5U);
    EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "INTERNAL");
  }
  EXPECT_EQ(harness->ops.size(), 5U);

  // 6. Abandoned reader -> destructor records OK with saved Context
  {
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker",
                                              std::int64_t{66}));
      r = conn->ReadObject(req);
    }
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(harness->ops.size(), 5U);
  }
  ASSERT_EQ(harness->ops.size(), 6U);
  EXPECT_EQ(harness->ops[5].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[5].op_ctx_marker, 66);
  EXPECT_GE(harness->ops[5].duration, 0.0);
}

TEST(MetricsConnectionTest, ForwardsChunkAndHelperCallsWithoutRecording) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockClient>();
  EXPECT_CALL(*mock, CreateResumableUpload)
      .WillOnce(Return(storage::internal::CreateResumableUploadResponse{"id"}));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(storage::internal::QueryResumableUploadResponse{}));
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(storage::internal::QueryResumableUploadResponse{}));
  EXPECT_CALL(*mock, UploadFileSimple)
      .WillOnce(Return(ByMove(std::make_unique<std::string>("data"))));
  EXPECT_CALL(*mock, UploadFileResumable)
      .WillOnce(Return(ByMove(std::unique_ptr<std::istream>(
          std::make_unique<std::istringstream>("data")))));
  EXPECT_CALL(*mock, DownloadStreamToFile).WillOnce(Return(Status{}));
  EXPECT_CALL(*mock, ExecuteParallelUploadFile)
      .WillOnce(Return(storage::ObjectMetadata{}));
  EXPECT_CALL(*mock, SignBlob)
      .WillOnce(Return(storage::internal::SignBlobResponse{}));

  std::shared_ptr<storage::internal::StorageConnection> conn =
      MakeMetricsConnection(mock, harness->metrics);
  ASSERT_STATUS_OK(conn->CreateResumableUpload(
      storage::internal::ResumableUploadRequest("bucket", "obj")));
  ASSERT_STATUS_OK(conn->QueryResumableUpload(
      storage::internal::QueryResumableUploadRequest("id")));
  ASSERT_STATUS_OK(conn->UploadChunk(storage::internal::UploadChunkRequest{}));
  storage::internal::InsertObjectMediaRequest insert_req("bucket", "obj", "");
  ASSERT_STATUS_OK(conn->UploadFileSimple("file.txt", 4, insert_req));
  storage::internal::ResumableUploadRequest resumable_req("bucket", "obj");
  ASSERT_STATUS_OK(conn->UploadFileResumable("file.txt", resumable_req));
  ASSERT_STATUS_OK(conn->DownloadStreamToFile(
      storage::ObjectReadStream{}, "file.txt",
      storage::internal::ReadObjectRangeRequest("bucket", "obj")));
  ASSERT_STATUS_OK(conn->ExecuteParallelUploadFile(
      std::vector<std::thread>{},
      std::vector<storage::internal::ParallelUploadFileShard>{}, false));
  ASSERT_STATUS_OK(conn->SignBlob(
      storage::internal::SignBlobRequest("sa@example.com", "payload", {})));
  EXPECT_TRUE(harness->ops.empty());
}

TEST(MetricsConnectionTest, NullMetricsIsSafeAndFactoryUnwraps) {
  auto mock = std::make_shared<MockClient>();
  EXPECT_EQ(MakeMetricsConnection(mock, nullptr), mock);

  EXPECT_CALL(*mock, GetObjectMetadata)
      .WillOnce(Return(storage::ObjectMetadata{}));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(
          Return(ByMove(std::unique_ptr<storage::internal::ObjectReadSource>(
              std::make_unique<MockObjectReadSource>()))));

  MetricsConnection direct(mock, nullptr);
  ASSERT_STATUS_OK(direct.GetObjectMetadata(
      storage::internal::GetObjectMetadataRequest("bucket", "obj")));
  ASSERT_STATUS_OK(direct.ReadObject(
      storage::internal::ReadObjectRangeRequest("bucket", "obj")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

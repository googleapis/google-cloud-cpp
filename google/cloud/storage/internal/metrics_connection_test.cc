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
#include "google/cloud/storage/internal/http_response.h"
#include "google/cloud/storage/internal/object_read_source.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/object_read_stream.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_client.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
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
#include <cstddef>
#include <cstdint>
#include <functional>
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

using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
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
using UInt64HistPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Histogram<std::uint64_t>>;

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
            {ExtractStringMetricAttrs(kv), {}, -1.0, ExtractMarker(ctx), 0});
      });

  auto dur_hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*dur_hist, Record(Ge(0.0), _, _))
      .WillRepeatedly([h](double value,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        ASSERT_FALSE(h->ops.empty());
        h->ops.back().dur_attrs = ExtractStringMetricAttrs(kv);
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
  EXPECT_EQ(harness->ops[3].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/UpdateBucket");
  EXPECT_EQ(harness->ops[4].op_attrs["gcp.storage.operation"],
            "UpdateBucketAcl");
  EXPECT_EQ(harness->ops[4].op_attrs["gcp.client.method"],
            "Client::PatchBucketAcl");
  EXPECT_EQ(harness->ops[4].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/UpdateBucketAcl");
  EXPECT_EQ(harness->ops[5].op_attrs["gcp.storage.operation"],
            "CancelResumableWrite");
  EXPECT_EQ(harness->ops[5].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/CancelResumableWrite");
}

TEST(MetricsConnectionTest, RecordsAllUnaryMethodsWithExpectedLabels) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockClient>();
  std::shared_ptr<storage::internal::StorageConnection> conn =
      MakeMetricsConnection(mock, harness->metrics);

  auto verify = [&](char const* op, char const* client_method,
                    char const* rpc_method, std::function<void()> const& call) {
    SCOPED_TRACE(client_method);
    std::size_t const before = harness->ops.size();
    call();
    ASSERT_EQ(harness->ops.size(), before + 1U);
    RecordedOp const& rec = harness->ops.back();
    EXPECT_EQ(rec.op_attrs.at("gcp.storage.operation"), op);
    EXPECT_EQ(rec.op_attrs.at("gcp.client.method"), client_method);
    EXPECT_EQ(rec.op_attrs.at("error.type"), "OK");
    EXPECT_EQ(rec.dur_attrs.at("rpc.method"), rpc_method);
    EXPECT_GE(rec.duration, 0.0);
  };

  EXPECT_CALL(*mock, ListBuckets)
      .WillOnce(Return(storage::internal::ListBucketsResponse{}));
  verify("ListBuckets", "Client::ListBuckets",
         "google.storage.v2.Storage/ListBuckets", [&] {
           ASSERT_STATUS_OK(
               conn->ListBuckets(storage::internal::ListBucketsRequest()));
         });

  EXPECT_CALL(*mock, CreateBucket).WillOnce(Return(storage::BucketMetadata{}));
  verify("CreateBucket", "Client::CreateBucket",
         "google.storage.v2.Storage/CreateBucket", [&] {
           ASSERT_STATUS_OK(
               conn->CreateBucket(storage::internal::CreateBucketRequest()));
         });

  EXPECT_CALL(*mock, GetBucketMetadata)
      .WillOnce(Return(storage::BucketMetadata{}));
  verify("GetBucket", "Client::GetBucketMetadata",
         "google.storage.v2.Storage/GetBucket", [&] {
           ASSERT_STATUS_OK(conn->GetBucketMetadata(
               storage::internal::GetBucketMetadataRequest()));
         });

  EXPECT_CALL(*mock, DeleteBucket)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  verify("DeleteBucket", "Client::DeleteBucket",
         "google.storage.v2.Storage/DeleteBucket", [&] {
           ASSERT_STATUS_OK(
               conn->DeleteBucket(storage::internal::DeleteBucketRequest()));
         });

  EXPECT_CALL(*mock, UpdateBucket).WillOnce(Return(storage::BucketMetadata{}));
  verify("UpdateBucket", "Client::UpdateBucket",
         "google.storage.v2.Storage/UpdateBucket", [&] {
           ASSERT_STATUS_OK(
               conn->UpdateBucket(storage::internal::UpdateBucketRequest()));
         });

  EXPECT_CALL(*mock, PatchBucket).WillOnce(Return(storage::BucketMetadata{}));
  verify("UpdateBucket", "Client::PatchBucket",
         "google.storage.v2.Storage/UpdateBucket", [&] {
           ASSERT_STATUS_OK(
               conn->PatchBucket(storage::internal::PatchBucketRequest()));
         });

  EXPECT_CALL(*mock, GetNativeBucketIamPolicy)
      .WillOnce(Return(
          storage::NativeIamPolicy(std::vector<storage::NativeIamBinding>{})));
  verify("GetIamPolicy", "Client::GetNativeBucketIamPolicy",
         "google.storage.v2.Storage/GetIamPolicy", [&] {
           ASSERT_STATUS_OK(conn->GetNativeBucketIamPolicy(
               storage::internal::GetBucketIamPolicyRequest()));
         });

  EXPECT_CALL(*mock, SetNativeBucketIamPolicy)
      .WillOnce(Return(
          storage::NativeIamPolicy(std::vector<storage::NativeIamBinding>{})));
  verify("SetIamPolicy", "Client::SetNativeBucketIamPolicy",
         "google.storage.v2.Storage/SetIamPolicy", [&] {
           ASSERT_STATUS_OK(conn->SetNativeBucketIamPolicy(
               storage::internal::SetNativeBucketIamPolicyRequest(
                   "bucket", storage::NativeIamPolicy(
                                 std::vector<storage::NativeIamBinding>{}))));
         });

  EXPECT_CALL(*mock, TestBucketIamPermissions)
      .WillOnce(Return(storage::internal::TestBucketIamPermissionsResponse{}));
  verify("TestIamPermissions", "Client::TestBucketIamPermissions",
         "google.storage.v2.Storage/TestIamPermissions", [&] {
           ASSERT_STATUS_OK(conn->TestBucketIamPermissions(
               storage::internal::TestBucketIamPermissionsRequest()));
         });

  EXPECT_CALL(*mock, LockBucketRetentionPolicy)
      .WillOnce(Return(storage::BucketMetadata{}));
  verify("LockBucketRetentionPolicy", "Client::LockBucketRetentionPolicy",
         "google.storage.v2.Storage/LockBucketRetentionPolicy", [&] {
           ASSERT_STATUS_OK(conn->LockBucketRetentionPolicy(
               storage::internal::LockBucketRetentionPolicyRequest()));
         });

  EXPECT_CALL(*mock, InsertObjectMedia)
      .WillOnce(Return(storage::ObjectMetadata{}));
  verify("WriteObject", "Client::InsertObject",
         "google.storage.v2.Storage/WriteObject", [&] {
           ASSERT_STATUS_OK(conn->InsertObjectMedia(
               storage::internal::InsertObjectMediaRequest()));
         });

  EXPECT_CALL(*mock, CopyObject).WillOnce(Return(storage::ObjectMetadata{}));
  verify("RewriteObject", "Client::CopyObject",
         "google.storage.v2.Storage/RewriteObject", [&] {
           ASSERT_STATUS_OK(
               conn->CopyObject(storage::internal::CopyObjectRequest()));
         });

  EXPECT_CALL(*mock, GetObjectMetadata)
      .WillOnce(Return(storage::ObjectMetadata{}));
  verify("GetObject", "Client::GetObjectMetadata",
         "google.storage.v2.Storage/GetObject", [&] {
           ASSERT_STATUS_OK(conn->GetObjectMetadata(
               storage::internal::GetObjectMetadataRequest()));
         });

  EXPECT_CALL(*mock, ListObjects)
      .WillOnce(Return(storage::internal::ListObjectsResponse{}));
  verify("ListObjects", "Client::ListObjects",
         "google.storage.v2.Storage/ListObjects", [&] {
           ASSERT_STATUS_OK(
               conn->ListObjects(storage::internal::ListObjectsRequest()));
         });

  EXPECT_CALL(*mock, DeleteObject)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  verify("DeleteObject", "Client::DeleteObject",
         "google.storage.v2.Storage/DeleteObject", [&] {
           ASSERT_STATUS_OK(
               conn->DeleteObject(storage::internal::DeleteObjectRequest()));
         });

  EXPECT_CALL(*mock, UpdateObject).WillOnce(Return(storage::ObjectMetadata{}));
  verify("UpdateObject", "Client::UpdateObject",
         "google.storage.v2.Storage/UpdateObject", [&] {
           ASSERT_STATUS_OK(
               conn->UpdateObject(storage::internal::UpdateObjectRequest()));
         });

  EXPECT_CALL(*mock, MoveObject).WillOnce(Return(storage::ObjectMetadata{}));
  verify("MoveObject", "Client::MoveObject",
         "google.storage.v2.Storage/MoveObject", [&] {
           ASSERT_STATUS_OK(
               conn->MoveObject(storage::internal::MoveObjectRequest()));
         });

  EXPECT_CALL(*mock, PatchObject).WillOnce(Return(storage::ObjectMetadata{}));
  verify("UpdateObject", "Client::PatchObject",
         "google.storage.v2.Storage/UpdateObject", [&] {
           ASSERT_STATUS_OK(
               conn->PatchObject(storage::internal::PatchObjectRequest()));
         });

  EXPECT_CALL(*mock, ComposeObject).WillOnce(Return(storage::ObjectMetadata{}));
  verify("ComposeObject", "Client::ComposeObject",
         "google.storage.v2.Storage/ComposeObject", [&] {
           ASSERT_STATUS_OK(
               conn->ComposeObject(storage::internal::ComposeObjectRequest()));
         });

  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce(Return(storage::internal::RewriteObjectResponse{}));
  verify("RewriteObject", "Client::RewriteObject",
         "google.storage.v2.Storage/RewriteObject", [&] {
           ASSERT_STATUS_OK(
               conn->RewriteObject(storage::internal::RewriteObjectRequest()));
         });

  EXPECT_CALL(*mock, RestoreObject).WillOnce(Return(storage::ObjectMetadata{}));
  verify("RestoreObject", "Client::RestoreObject",
         "google.storage.v2.Storage/RestoreObject", [&] {
           ASSERT_STATUS_OK(
               conn->RestoreObject(storage::internal::RestoreObjectRequest()));
         });

  EXPECT_CALL(*mock, DeleteResumableUpload)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  verify("CancelResumableWrite", "Client::DeleteResumableUpload",
         "google.storage.v2.Storage/CancelResumableWrite", [&] {
           ASSERT_STATUS_OK(conn->DeleteResumableUpload(
               storage::internal::DeleteResumableUploadRequest()));
         });

  EXPECT_CALL(*mock, ListBucketAcl)
      .WillOnce(Return(storage::internal::ListBucketAclResponse{}));
  verify("ListBucketAcl", "Client::ListBucketAcl",
         "google.storage.v2.Storage/ListBucketAcl", [&] {
           ASSERT_STATUS_OK(
               conn->ListBucketAcl(storage::internal::ListBucketAclRequest()));
         });

  EXPECT_CALL(*mock, CreateBucketAcl)
      .WillOnce(Return(storage::BucketAccessControl{}));
  verify("CreateBucketAcl", "Client::CreateBucketAcl",
         "google.storage.v2.Storage/CreateBucketAcl", [&] {
           ASSERT_STATUS_OK(conn->CreateBucketAcl(
               storage::internal::CreateBucketAclRequest()));
         });

  EXPECT_CALL(*mock, DeleteBucketAcl)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  verify("DeleteBucketAcl", "Client::DeleteBucketAcl",
         "google.storage.v2.Storage/DeleteBucketAcl", [&] {
           ASSERT_STATUS_OK(conn->DeleteBucketAcl(
               storage::internal::DeleteBucketAclRequest()));
         });

  EXPECT_CALL(*mock, GetBucketAcl)
      .WillOnce(Return(storage::BucketAccessControl{}));
  verify("GetBucketAcl", "Client::GetBucketAcl",
         "google.storage.v2.Storage/GetBucketAcl", [&] {
           ASSERT_STATUS_OK(
               conn->GetBucketAcl(storage::internal::GetBucketAclRequest()));
         });

  EXPECT_CALL(*mock, UpdateBucketAcl)
      .WillOnce(Return(storage::BucketAccessControl{}));
  verify("UpdateBucketAcl", "Client::UpdateBucketAcl",
         "google.storage.v2.Storage/UpdateBucketAcl", [&] {
           ASSERT_STATUS_OK(conn->UpdateBucketAcl(
               storage::internal::UpdateBucketAclRequest()));
         });

  EXPECT_CALL(*mock, PatchBucketAcl)
      .WillOnce(Return(storage::BucketAccessControl{}));
  verify("UpdateBucketAcl", "Client::PatchBucketAcl",
         "google.storage.v2.Storage/UpdateBucketAcl", [&] {
           ASSERT_STATUS_OK(
               conn->PatchBucketAcl(storage::internal::PatchBucketAclRequest(
                   "bucket", "allUsers",
                   storage::BucketAccessControlPatchBuilder{})));
         });

  EXPECT_CALL(*mock, ListObjectAcl)
      .WillOnce(Return(storage::internal::ListObjectAclResponse{}));
  verify("ListObjectAcl", "Client::ListObjectAcl",
         "google.storage.v2.Storage/ListObjectAcl", [&] {
           ASSERT_STATUS_OK(
               conn->ListObjectAcl(storage::internal::ListObjectAclRequest()));
         });

  EXPECT_CALL(*mock, CreateObjectAcl)
      .WillOnce(Return(storage::ObjectAccessControl{}));
  verify("CreateObjectAcl", "Client::CreateObjectAcl",
         "google.storage.v2.Storage/CreateObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->CreateObjectAcl(
               storage::internal::CreateObjectAclRequest()));
         });

  EXPECT_CALL(*mock, DeleteObjectAcl)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  verify("DeleteObjectAcl", "Client::DeleteObjectAcl",
         "google.storage.v2.Storage/DeleteObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->DeleteObjectAcl(
               storage::internal::DeleteObjectAclRequest()));
         });

  EXPECT_CALL(*mock, GetObjectAcl)
      .WillOnce(Return(storage::ObjectAccessControl{}));
  verify("GetObjectAcl", "Client::GetObjectAcl",
         "google.storage.v2.Storage/GetObjectAcl", [&] {
           ASSERT_STATUS_OK(
               conn->GetObjectAcl(storage::internal::GetObjectAclRequest()));
         });

  EXPECT_CALL(*mock, UpdateObjectAcl)
      .WillOnce(Return(storage::ObjectAccessControl{}));
  verify("UpdateObjectAcl", "Client::UpdateObjectAcl",
         "google.storage.v2.Storage/UpdateObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->UpdateObjectAcl(
               storage::internal::UpdateObjectAclRequest()));
         });

  EXPECT_CALL(*mock, PatchObjectAcl)
      .WillOnce(Return(storage::ObjectAccessControl{}));
  verify("UpdateObjectAcl", "Client::PatchObjectAcl",
         "google.storage.v2.Storage/UpdateObjectAcl", [&] {
           ASSERT_STATUS_OK(
               conn->PatchObjectAcl(storage::internal::PatchObjectAclRequest(
                   "bucket", "obj", "allUsers",
                   storage::ObjectAccessControlPatchBuilder{})));
         });

  EXPECT_CALL(*mock, ListDefaultObjectAcl)
      .WillOnce(Return(storage::internal::ListDefaultObjectAclResponse{}));
  verify("ListDefaultObjectAcl", "Client::ListDefaultObjectAcl",
         "google.storage.v2.Storage/ListDefaultObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->ListDefaultObjectAcl(
               storage::internal::ListDefaultObjectAclRequest()));
         });

  EXPECT_CALL(*mock, CreateDefaultObjectAcl)
      .WillOnce(Return(storage::ObjectAccessControl{}));
  verify("CreateDefaultObjectAcl", "Client::CreateDefaultObjectAcl",
         "google.storage.v2.Storage/CreateDefaultObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->CreateDefaultObjectAcl(
               storage::internal::CreateDefaultObjectAclRequest()));
         });

  EXPECT_CALL(*mock, DeleteDefaultObjectAcl)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  verify("DeleteDefaultObjectAcl", "Client::DeleteDefaultObjectAcl",
         "google.storage.v2.Storage/DeleteDefaultObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->DeleteDefaultObjectAcl(
               storage::internal::DeleteDefaultObjectAclRequest()));
         });

  EXPECT_CALL(*mock, GetDefaultObjectAcl)
      .WillOnce(Return(storage::ObjectAccessControl{}));
  verify("GetDefaultObjectAcl", "Client::GetDefaultObjectAcl",
         "google.storage.v2.Storage/GetDefaultObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->GetDefaultObjectAcl(
               storage::internal::GetDefaultObjectAclRequest()));
         });

  EXPECT_CALL(*mock, UpdateDefaultObjectAcl)
      .WillOnce(Return(storage::ObjectAccessControl{}));
  verify("UpdateDefaultObjectAcl", "Client::UpdateDefaultObjectAcl",
         "google.storage.v2.Storage/UpdateDefaultObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->UpdateDefaultObjectAcl(
               storage::internal::UpdateDefaultObjectAclRequest()));
         });

  EXPECT_CALL(*mock, PatchDefaultObjectAcl)
      .WillOnce(Return(storage::ObjectAccessControl{}));
  verify("UpdateDefaultObjectAcl", "Client::PatchDefaultObjectAcl",
         "google.storage.v2.Storage/UpdateDefaultObjectAcl", [&] {
           ASSERT_STATUS_OK(conn->PatchDefaultObjectAcl(
               storage::internal::PatchDefaultObjectAclRequest(
                   "bucket", "allUsers",
                   storage::ObjectAccessControlPatchBuilder{})));
         });

  EXPECT_CALL(*mock, GetServiceAccount)
      .WillOnce(Return(storage::ServiceAccount{}));
  verify("GetServiceAccount", "Client::GetServiceAccount",
         "google.storage.v2.Storage/GetServiceAccount", [&] {
           ASSERT_STATUS_OK(conn->GetServiceAccount(
               storage::internal::GetProjectServiceAccountRequest()));
         });

  EXPECT_CALL(*mock, ListHmacKeys)
      .WillOnce(Return(storage::internal::ListHmacKeysResponse{}));
  verify("ListHmacKeys", "Client::ListHmacKeys",
         "google.storage.v2.Storage/ListHmacKeys", [&] {
           ASSERT_STATUS_OK(conn->ListHmacKeys(
               storage::internal::ListHmacKeysRequest("project")));
         });

  EXPECT_CALL(*mock, CreateHmacKey)
      .WillOnce(Return(storage::internal::CreateHmacKeyResponse{}));
  verify("CreateHmacKey", "Client::CreateHmacKey",
         "google.storage.v2.Storage/CreateHmacKey", [&] {
           ASSERT_STATUS_OK(
               conn->CreateHmacKey(storage::internal::CreateHmacKeyRequest()));
         });

  EXPECT_CALL(*mock, DeleteHmacKey)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  verify("DeleteHmacKey", "Client::DeleteHmacKey",
         "google.storage.v2.Storage/DeleteHmacKey", [&] {
           ASSERT_STATUS_OK(conn->DeleteHmacKey(
               storage::internal::DeleteHmacKeyRequest("project", "access")));
         });

  EXPECT_CALL(*mock, GetHmacKey).WillOnce(Return(storage::HmacKeyMetadata{}));
  verify("GetHmacKey", "Client::GetHmacKey",
         "google.storage.v2.Storage/GetHmacKey", [&] {
           ASSERT_STATUS_OK(conn->GetHmacKey(
               storage::internal::GetHmacKeyRequest("project", "access")));
         });

  EXPECT_CALL(*mock, UpdateHmacKey)
      .WillOnce(Return(storage::HmacKeyMetadata{}));
  verify("UpdateHmacKey", "Client::UpdateHmacKey",
         "google.storage.v2.Storage/UpdateHmacKey", [&] {
           ASSERT_STATUS_OK(
               conn->UpdateHmacKey(storage::internal::UpdateHmacKeyRequest(
                   "project", "access", storage::HmacKeyMetadata{})));
         });

  EXPECT_CALL(*mock, ListNotifications)
      .WillOnce(Return(storage::internal::ListNotificationsResponse{}));
  verify("ListNotifications", "Client::ListNotifications",
         "google.storage.v2.Storage/ListNotifications", [&] {
           ASSERT_STATUS_OK(conn->ListNotifications(
               storage::internal::ListNotificationsRequest()));
         });

  EXPECT_CALL(*mock, CreateNotification)
      .WillOnce(Return(storage::NotificationMetadata{}));
  verify("CreateNotification", "Client::CreateNotification",
         "google.storage.v2.Storage/CreateNotification", [&] {
           ASSERT_STATUS_OK(conn->CreateNotification(
               storage::internal::CreateNotificationRequest()));
         });

  EXPECT_CALL(*mock, GetNotification)
      .WillOnce(Return(storage::NotificationMetadata{}));
  verify("GetNotification", "Client::GetNotification",
         "google.storage.v2.Storage/GetNotification", [&] {
           ASSERT_STATUS_OK(conn->GetNotification(
               storage::internal::GetNotificationRequest()));
         });

  EXPECT_CALL(*mock, DeleteNotification)
      .WillOnce(Return(storage::internal::EmptyResponse{}));
  verify("DeleteNotification", "Client::DeleteNotification",
         "google.storage.v2.Storage/DeleteNotification", [&] {
           ASSERT_STATUS_OK(conn->DeleteNotification(
               storage::internal::DeleteNotificationRequest()));
         });

  EXPECT_EQ(harness->ops.size(), 50U);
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
    SCOPED_TRACE("1. Open failure");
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
    SCOPED_TRACE("2. Multi-chunk Read to EOF");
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
    SCOPED_TRACE("3. Mid-stream Read error");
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
    SCOPED_TRACE("4. Early Close returning OK");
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
    SCOPED_TRACE("5. Early Close returning error");
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        conn->ReadObject(req);
    ASSERT_STATUS_OK(r);
    EXPECT_THAT((*r)->Close(), StatusIs(StatusCode::kInternal));
    ASSERT_EQ(harness->ops.size(), 5U);
    EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "INTERNAL");
  }
  EXPECT_EQ(harness->ops.size(), 5U);

  // 6. Abandoned reader outliving MetricsConnection -> destructor records OK
  //    with saved Context.
  {
    SCOPED_TRACE("6. Abandoned reader outliving MetricsConnection");
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker",
                                              std::int64_t{66}));
      r = conn->ReadObject(req);
    }
    ASSERT_STATUS_OK(r);
    conn.reset();  // Verify reader safely outlives MetricsConnection.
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

TEST(MetricsConnectionTest, RecordsPayloadMetricsAndHandlesNullSource) {
  auto mock = std::make_shared<MockClient>();
  std::unique_ptr<MetricsHarness> harness =
      MakeHarness("storage.googleapis.com", "http");
  EXPECT_EQ(MakeMetricsConnection(nullptr, nullptr, nullptr), nullptr);
  EXPECT_EQ(MakeMetricsConnection(nullptr, harness->metrics), nullptr);
  EXPECT_EQ(MakeMetricsConnection(nullptr, harness->metrics, nullptr), nullptr);
  EXPECT_EQ(MakeMetricsConnection(mock, nullptr, nullptr), mock);

  struct RecordedPayload {
    std::uint64_t bytes;
    std::map<std::string, std::string> attrs;
    std::int64_t marker;
  };
  std::vector<RecordedPayload> req_payloads;
  std::vector<RecordedPayload> resp_payloads;
  auto req_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*req_hist, Record(_, _, _))
      .WillRepeatedly([&](std::uint64_t v,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        req_payloads.push_back(
            {v, ExtractStringMetricAttrs(kv), ExtractMarker(ctx)});
      });
  auto resp_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*resp_hist, Record(_, _, _))
      .WillRepeatedly([&](std::uint64_t v,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        resp_payloads.push_back(
            {v, ExtractStringMetricAttrs(kv), ExtractMarker(ctx)});
      });
  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.request.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(UInt64HistPtr(req_hist.release()))));
  EXPECT_CALL(*meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.response.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(UInt64HistPtr(resp_hist.release()))));
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  auto payload_metrics = std::make_shared<PayloadMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "storage.googleapis.com", "http");
  EXPECT_EQ(MakeMetricsConnection(nullptr, nullptr, payload_metrics), nullptr);

  auto make_read_src = []() {
    auto s = std::make_unique<MockObjectReadSource>();
    EXPECT_CALL(*s, IsOpen).WillRepeatedly(Return(false));
    EXPECT_CALL(*s, Read).WillOnce(
        Return(storage::internal::ReadSourceResult{5, {}}));
    return std::unique_ptr<storage::internal::ObjectReadSource>(std::move(s));
  };
  EXPECT_CALL(*mock, InsertObjectMedia)
      .WillOnce(Return(storage::ObjectMetadata{}))
      .WillOnce(Return(storage::ObjectMetadata{}))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "retry")))
      .WillOnce(Return(storage::ObjectMetadata{}));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(make_read_src())))
      .WillOnce(Return(ByMove(
          std::unique_ptr<storage::internal::ObjectReadSource>(nullptr))))
      .WillOnce(Return(Status(StatusCode::kNotFound, "missing")))
      .WillOnce(Return(ByMove(make_read_src())))
      .WillOnce(Return(ByMove(
          std::unique_ptr<storage::internal::ObjectReadSource>(nullptr))))
      .WillOnce(Return(Status(StatusCode::kNotFound, "missing")))
      .WillOnce(Return(ByMove(
          std::unique_ptr<storage::internal::ObjectReadSource>(nullptr))));

  std::shared_ptr<storage::internal::StorageConnection> conn =
      MakeMetricsConnection(mock, harness->metrics, payload_metrics);
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{77}));
    ASSERT_STATUS_OK(conn->InsertObjectMedia(
        storage::internal::InsertObjectMediaRequest("b", "o", "hello")));
    ASSERT_STATUS_OK(conn->InsertObjectMedia(
        storage::internal::InsertObjectMediaRequest("b", "o", "")));
  }
  EXPECT_THAT(conn->InsertObjectMedia(
                  storage::internal::InsertObjectMediaRequest("b", "o", "x")),
              StatusIs(StatusCode::kUnavailable));
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{88}));
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        conn->ReadObject(storage::internal::ReadObjectRangeRequest("b", "o"));
    ASSERT_STATUS_OK(r);
    char buf[8];
    ASSERT_STATUS_OK((*r)->Read(buf, sizeof(buf)));
  }
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{89}));
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        conn->ReadObject(storage::internal::ReadObjectRangeRequest("b", "o"));
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(*r, nullptr);
  }
  EXPECT_THAT(
      conn->ReadObject(storage::internal::ReadObjectRangeRequest("b", "o")),
      StatusIs(StatusCode::kNotFound));

  // Payload-only connection (metrics == nullptr) exercises all null guards.
  std::shared_ptr<storage::internal::StorageConnection> payload_only =
      MakeMetricsConnection(mock, nullptr, payload_metrics);
  ASSERT_NE(payload_only, mock);
  ASSERT_STATUS_OK(payload_only->InsertObjectMedia(
      storage::internal::InsertObjectMediaRequest("b", "o", "abc")));
  {
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        payload_only->ReadObject(
            storage::internal::ReadObjectRangeRequest("b", "o"));
    ASSERT_STATUS_OK(r);
    char buf[8];
    ASSERT_STATUS_OK((*r)->Read(buf, sizeof(buf)));
  }
  {
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        payload_only->ReadObject(
            storage::internal::ReadObjectRangeRequest("b", "o"));
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(*r, nullptr);
  }
  EXPECT_THAT(payload_only->ReadObject(
                  storage::internal::ReadObjectRangeRequest("b", "o")),
              StatusIs(StatusCode::kNotFound));

  // Operation-only connection (payload_metrics == nullptr) with OK nullptr.
  std::shared_ptr<storage::internal::StorageConnection> op_only =
      MakeMetricsConnection(mock, harness->metrics, nullptr);
  {
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
        op_only->ReadObject(
            storage::internal::ReadObjectRangeRequest("b", "o"));
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(*r, nullptr);
  }

  ASSERT_EQ(harness->ops.size(), 7U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[4].op_ctx_marker, 89);
  EXPECT_EQ(harness->ops[5].op_attrs["error.type"], "NOT_FOUND");
  EXPECT_EQ(harness->ops[6].op_attrs["error.type"], "OK");

  ASSERT_EQ(req_payloads.size(), 3U);
  EXPECT_EQ(req_payloads[0].bytes, 5U);
  EXPECT_EQ(req_payloads[0].attrs["gcp.client.method"], "Client::InsertObject");
  EXPECT_EQ(req_payloads[0].marker, 77);
  EXPECT_EQ(req_payloads[1].bytes, 0U);
  EXPECT_EQ(req_payloads[2].bytes, 3U);

  ASSERT_EQ(resp_payloads.size(), 4U);
  EXPECT_EQ(resp_payloads[0].bytes, 5U);
  EXPECT_EQ(resp_payloads[0].attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(resp_payloads[0].attrs["gcp.client.method"], "Client::ReadObject");
  EXPECT_EQ(resp_payloads[0].marker, 88);
  EXPECT_EQ(resp_payloads[1].bytes, 0U);
  EXPECT_EQ(resp_payloads[1].attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(resp_payloads[1].attrs["gcp.client.method"], "Client::ReadObject");
  EXPECT_EQ(resp_payloads[1].marker, 89);
  EXPECT_EQ(resp_payloads[2].bytes, 5U);
  EXPECT_EQ(resp_payloads[3].bytes, 0U);
}

TEST(MetricsConnectionTest, SuppressOperationMetricsOptionSkipsRecording) {
  auto mock = std::make_shared<MockClient>();
  std::unique_ptr<MetricsHarness> harness =
      MakeHarness("storage.googleapis.com", "http");
  auto req_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*req_hist, Record(_, _, _)).Times(0);
  auto resp_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*resp_hist, Record(_, _, _)).Times(0);
  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.request.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(UInt64HistPtr(req_hist.release()))));
  EXPECT_CALL(*meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.response.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(UInt64HistPtr(resp_hist.release()))));
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  auto payload_metrics = std::make_shared<PayloadMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "storage.googleapis.com", "http");

  EXPECT_CALL(*mock, GetBucketMetadata)
      .WillOnce(Return(Status(StatusCode::kPermissionDenied, "denied")));
  EXPECT_CALL(*mock, InsertObjectMedia)
      .WillOnce(Return(storage::ObjectMetadata{}));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(
          std::unique_ptr<storage::internal::ObjectReadSource>(nullptr))));

  std::shared_ptr<storage::internal::StorageConnection> conn =
      MakeMetricsConnection(mock, harness->metrics, payload_metrics);
  google::cloud::internal::OptionsSpan span(
      Options{}.set<SuppressOperationMetricsOption>(true));
  EXPECT_THAT(
      conn->GetBucketMetadata(storage::internal::GetBucketMetadataRequest("b")),
      StatusIs(StatusCode::kPermissionDenied));
  ASSERT_STATUS_OK(conn->InsertObjectMedia(
      storage::internal::InsertObjectMediaRequest("b", "o", "abc")));
  ASSERT_STATUS_OK(
      conn->ReadObject(storage::internal::ReadObjectRangeRequest("b", "o")));
  EXPECT_TRUE(harness->ops.empty());
}

TEST(MetricsConnectionTest, SelfDestructionDuringForwardedCallDoesNotUaf) {
  auto mock = std::make_shared<MockClient>();
  std::unique_ptr<MetricsHarness> harness =
      MakeHarness("storage.googleapis.com", "http");
  std::vector<std::uint64_t> req_bytes;
  std::vector<std::map<std::string, std::string>> req_attrs;
  std::vector<std::uint64_t> resp_bytes;
  std::vector<std::map<std::string, std::string>> resp_attrs;
  auto make_payload_metrics = [&]() {
    auto p_req = std::make_unique<MockHistogram<std::uint64_t>>();
    EXPECT_CALL(*p_req, Record(_, _, _))
        .WillRepeatedly([&](std::uint64_t v,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const&) {
          req_bytes.push_back(v);
          req_attrs.push_back(ExtractStringMetricAttrs(kv));
        });
    auto p_resp = std::make_unique<MockHistogram<std::uint64_t>>();
    EXPECT_CALL(*p_resp, Record(_, _, _))
        .WillRepeatedly([&](std::uint64_t v,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const&) {
          resp_bytes.push_back(v);
          resp_attrs.push_back(ExtractStringMetricAttrs(kv));
        });
    opentelemetry::nostd::shared_ptr<MockMeter> p_meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*p_meter,
                CreateUInt64Histogram(
                    Eq("gcp.storage.client.request.body.size"), _, Eq("By")))
        .WillOnce(Return(ByMove(UInt64HistPtr(p_req.release()))));
    EXPECT_CALL(*p_meter,
                CreateUInt64Histogram(
                    Eq("gcp.storage.client.response.body.size"), _, Eq("By")))
        .WillOnce(Return(ByMove(UInt64HistPtr(p_resp.release()))));
    auto p_provider = std::make_shared<MockMeterProvider>();
    EXPECT_CALL(*p_provider, GetMeter)
        .WillOnce(Return(
            opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
                p_meter)));
    return std::make_shared<PayloadMetrics>(
        opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
            p_provider),
        "storage.googleapis.com", "http");
  };

  {
    std::unique_ptr<MetricsHarness> insert_harness =
        MakeHarness("storage.googleapis.com", "http");
    std::shared_ptr<PayloadMetrics> insert_payload = make_payload_metrics();
    std::weak_ptr<OperationMetrics> const weak_op = insert_harness->metrics;
    std::weak_ptr<PayloadMetrics> const weak_payload = insert_payload;
    std::shared_ptr<storage::internal::StorageConnection> ephemeral_insert =
        MakeMetricsConnection(mock, std::move(insert_harness->metrics),
                              std::move(insert_payload));
    EXPECT_CALL(*mock, InsertObjectMedia).WillOnce([&] {
      ephemeral_insert.reset();
      EXPECT_FALSE(weak_op.expired());
      EXPECT_FALSE(weak_payload.expired());
      return storage::ObjectMetadata{};
    });
    ASSERT_STATUS_OK(ephemeral_insert->InsertObjectMedia(
        storage::internal::InsertObjectMediaRequest("b", "o", "z")));
    EXPECT_TRUE(weak_op.expired());
    EXPECT_TRUE(weak_payload.expired());
    EXPECT_EQ(insert_harness->ops.size(), 1U);
    EXPECT_THAT(req_bytes, ElementsAre(1U));
  }

  {
    std::unique_ptr<MetricsHarness> read_null_harness =
        MakeHarness("storage.googleapis.com", "http");
    std::shared_ptr<PayloadMetrics> read_null_payload = make_payload_metrics();
    std::weak_ptr<OperationMetrics> const weak_op = read_null_harness->metrics;
    std::weak_ptr<PayloadMetrics> const weak_payload = read_null_payload;
    std::shared_ptr<storage::internal::StorageConnection> ephemeral_read_null =
        MakeMetricsConnection(mock, std::move(read_null_harness->metrics),
                              std::move(read_null_payload));
    EXPECT_CALL(*mock, ReadObject).WillOnce([&] {
      ephemeral_read_null.reset();
      EXPECT_FALSE(weak_op.expired());
      EXPECT_FALSE(weak_payload.expired());
      return std::unique_ptr<storage::internal::ObjectReadSource>(nullptr);
    });
    ASSERT_STATUS_OK(ephemeral_read_null->ReadObject(
        storage::internal::ReadObjectRangeRequest("b", "o")));
    EXPECT_TRUE(weak_op.expired());
    EXPECT_TRUE(weak_payload.expired());
    EXPECT_EQ(read_null_harness->ops.size(), 1U);
    EXPECT_THAT(resp_bytes, ElementsAre(0U));
  }

  {
    std::unique_ptr<MetricsHarness> read_src_harness =
        MakeHarness("storage.googleapis.com", "http");
    std::shared_ptr<PayloadMetrics> read_src_payload = make_payload_metrics();
    std::weak_ptr<OperationMetrics> const weak_op = read_src_harness->metrics;
    std::weak_ptr<PayloadMetrics> const weak_payload = read_src_payload;
    std::shared_ptr<storage::internal::StorageConnection> ephemeral_read_src =
        MakeMetricsConnection(mock, std::move(read_src_harness->metrics),
                              std::move(read_src_payload));
    auto src = std::make_unique<MockObjectReadSource>();
    EXPECT_CALL(*src, IsOpen).WillRepeatedly(Return(false));
    EXPECT_CALL(*src, Read)
        .WillOnce(Return(storage::internal::ReadSourceResult{4, {}}));
    EXPECT_CALL(*mock, ReadObject).WillOnce([&] {
      ephemeral_read_src.reset();
      EXPECT_FALSE(weak_op.expired());
      EXPECT_FALSE(weak_payload.expired());
      return std::unique_ptr<storage::internal::ObjectReadSource>(
          std::move(src));
    });
    {
      StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> r =
          ephemeral_read_src->ReadObject(
              storage::internal::ReadObjectRangeRequest("b", "o"));
      ASSERT_STATUS_OK(r);
      EXPECT_FALSE(weak_op.expired());
      EXPECT_FALSE(weak_payload.expired());
      char buf[8];
      ASSERT_STATUS_OK((*r)->Read(buf, sizeof(buf)));
    }
    EXPECT_TRUE(weak_op.expired());
    EXPECT_TRUE(weak_payload.expired());
    EXPECT_EQ(read_src_harness->ops.size(), 1U);
    EXPECT_THAT(resp_bytes, ElementsAre(0U, 4U));
  }

  {
    std::unique_ptr<MetricsHarness> read_err_harness =
        MakeHarness("storage.googleapis.com", "http");
    std::shared_ptr<PayloadMetrics> read_err_payload = make_payload_metrics();
    std::weak_ptr<OperationMetrics> const weak_op = read_err_harness->metrics;
    std::weak_ptr<PayloadMetrics> const weak_payload = read_err_payload;
    std::shared_ptr<storage::internal::StorageConnection> ephemeral_read_err =
        MakeMetricsConnection(mock, std::move(read_err_harness->metrics),
                              std::move(read_err_payload));
    EXPECT_CALL(*mock, ReadObject).WillOnce([&] {
      ephemeral_read_err.reset();
      EXPECT_FALSE(weak_op.expired());
      EXPECT_FALSE(weak_payload.expired());
      return StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>>(
          Status(StatusCode::kNotFound, "missing"));
    });
    EXPECT_THAT(ephemeral_read_err->ReadObject(
                    storage::internal::ReadObjectRangeRequest("b", "o")),
                StatusIs(StatusCode::kNotFound));
    EXPECT_TRUE(weak_op.expired());
    EXPECT_TRUE(weak_payload.expired());
    EXPECT_EQ(read_err_harness->ops.size(), 1U);
    EXPECT_THAT(resp_bytes, ElementsAre(0U, 4U));
  }

  std::shared_ptr<PayloadMetrics> payload_metrics = make_payload_metrics();

  // `OK` result carrying an HTTP error status records the mapped error.
  std::shared_ptr<storage::internal::StorageConnection> http_err_conn =
      MakeMetricsConnection(mock, harness->metrics, payload_metrics);
  auto err_src = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*err_src, IsOpen).WillRepeatedly(Return(false));
  EXPECT_CALL(*err_src, Read)
      .WillOnce(Return(storage::internal::ReadSourceResult{
          0, storage::internal::HttpResponse{429, "", {}}}));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(
          Return(ByMove(std::unique_ptr<storage::internal::ObjectReadSource>(
              std::move(err_src)))));
  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> http_err_r =
      http_err_conn->ReadObject(
          storage::internal::ReadObjectRangeRequest("b", "o"));
  ASSERT_STATUS_OK(http_err_r);
  char err_buf[8];
  ASSERT_STATUS_OK((*http_err_r)->Read(err_buf, sizeof(err_buf)));
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "RESOURCE_EXHAUSTED");
  EXPECT_THAT(resp_bytes, ElementsAre(0U, 4U));

  // `Close()` before EOF carrying an empty-body 429 HTTP error status records
  // `RESOURCE_EXHAUSTED` and no empty payload sample.
  bool close_open = true;
  auto close_err_src = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*close_err_src, IsOpen).WillRepeatedly([&] {
    return close_open;
  });
  EXPECT_CALL(*close_err_src, Close).WillOnce([&] {
    close_open = false;
    return storage::internal::HttpResponse{429, "", {}};
  });
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(
          Return(ByMove(std::unique_ptr<storage::internal::ObjectReadSource>(
              std::move(close_err_src)))));
  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> close_err_r =
      http_err_conn->ReadObject(
          storage::internal::ReadObjectRangeRequest("b", "o"));
  ASSERT_STATUS_OK(close_err_r);
  ASSERT_STATUS_OK((*close_err_r)->Close());
  ASSERT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "RESOURCE_EXHAUSTED");
  EXPECT_THAT(resp_bytes, ElementsAre(0U, 4U));

  // `ClientMethodOverrideOption` tags `InsertObjectMedia` and `ReadObject`.
  {
    google::cloud::internal::OptionsSpan const span(
        Options{}.set<ClientMethodOverrideOption>("Client::UploadFile"));
    EXPECT_CALL(*mock, InsertObjectMedia)
        .WillOnce(Return(storage::ObjectMetadata{}));
    ASSERT_STATUS_OK(http_err_conn->InsertObjectMedia(
        storage::internal::InsertObjectMediaRequest("b", "o", "abc")));
    ASSERT_EQ(harness->ops.size(), 3U);
    EXPECT_EQ(harness->ops[2].op_attrs["gcp.client.method"],
              "Client::UploadFile");
    ASSERT_THAT(req_bytes, ElementsAre(1U, 3U));
    EXPECT_EQ(req_attrs[1]["gcp.client.method"], "Client::UploadFile");
  }
  {
    google::cloud::internal::OptionsSpan const span(
        Options{}.set<ClientMethodOverrideOption>(""));
    EXPECT_CALL(*mock, InsertObjectMedia)
        .WillOnce(Return(storage::ObjectMetadata{}));
    ASSERT_STATUS_OK(http_err_conn->InsertObjectMedia(
        storage::internal::InsertObjectMediaRequest("b", "o", "d")));
    ASSERT_EQ(harness->ops.size(), 4U);
    EXPECT_EQ(harness->ops[3].op_attrs["gcp.client.method"],
              "Client::InsertObject");
    ASSERT_THAT(req_bytes, ElementsAre(1U, 3U, 1U));
    EXPECT_EQ(req_attrs[2]["gcp.client.method"], "Client::InsertObject");
  }
  {
    auto dl_src = std::make_unique<MockObjectReadSource>();
    EXPECT_CALL(*dl_src, IsOpen).WillRepeatedly(Return(false));
    EXPECT_CALL(*dl_src, Read)
        .WillOnce(Return(storage::internal::ReadSourceResult{2, {}}));
    auto dl_mock = std::make_shared<MockClient>();
    EXPECT_CALL(*dl_mock, ReadObject)
        .WillOnce(
            Return(ByMove(std::unique_ptr<storage::internal::ObjectReadSource>(
                std::move(dl_src)))))
        .WillOnce(Return(Status(StatusCode::kNotFound, "missing")))
        .WillOnce(Return(
            ByMove(std::unique_ptr<storage::internal::ObjectReadSource>{})));
    std::shared_ptr<storage::internal::StorageConnection> dl_conn =
        MakeMetricsConnection(dl_mock, harness->metrics, payload_metrics);
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> dl_r;
    {
      google::cloud::internal::OptionsSpan const span(
          Options{}.set<ClientMethodOverrideOption>("Client::DownloadToFile"));
      dl_r = dl_conn->ReadObject(
          storage::internal::ReadObjectRangeRequest("b", "o"));
    }
    ASSERT_STATUS_OK(dl_r);
    char dl_buf[4];
    ASSERT_STATUS_OK((*dl_r)->Read(dl_buf, sizeof(dl_buf)));
    ASSERT_EQ(harness->ops.size(), 5U);
    EXPECT_EQ(harness->ops[4].op_attrs["gcp.client.method"],
              "Client::DownloadToFile");
    ASSERT_THAT(resp_bytes, ElementsAre(0U, 4U, 2U));
    EXPECT_EQ(resp_attrs[2]["gcp.client.method"], "Client::DownloadToFile");

    {
      google::cloud::internal::OptionsSpan const span(
          Options{}.set<ClientMethodOverrideOption>("Client::DownloadToFile"));
      EXPECT_THAT(
          dl_conn
              ->ReadObject(storage::internal::ReadObjectRangeRequest("b", "o"))
              .status(),
          StatusIs(StatusCode::kNotFound));
      StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> null_r =
          dl_conn->ReadObject(
              storage::internal::ReadObjectRangeRequest("b", "o"));
      ASSERT_STATUS_OK(null_r);
      EXPECT_EQ(*null_r, nullptr);
    }
    ASSERT_EQ(harness->ops.size(), 7U);
    EXPECT_EQ(harness->ops[5].op_attrs["gcp.client.method"],
              "Client::DownloadToFile");
    EXPECT_EQ(harness->ops[5].op_attrs["error.type"], "NOT_FOUND");
    EXPECT_EQ(harness->ops[6].op_attrs["gcp.client.method"],
              "Client::DownloadToFile");
    EXPECT_EQ(harness->ops[6].op_attrs["error.type"], "OK");
    ASSERT_THAT(resp_bytes, ElementsAre(0U, 4U, 2U, 0U));
    EXPECT_EQ(resp_attrs[3]["gcp.client.method"], "Client::DownloadToFile");
  }
  {
    google::cloud::internal::OptionsSpan const span(
        Options{}.set<ClientMethodOverrideOption>(
            "Client::ListBucketsExtended"));
    EXPECT_CALL(*mock, ListBuckets)
        .WillOnce(Return(storage::internal::ListBucketsResponse{}));
    ASSERT_STATUS_OK(
        http_err_conn->ListBuckets(storage::internal::ListBucketsRequest("p")));
    ASSERT_EQ(harness->ops.size(), 8U);
    EXPECT_EQ(harness->ops[7].op_attrs["gcp.client.method"],
              "Client::ListBucketsExtended");
  }
  {
    google::cloud::internal::OptionsSpan const span(
        Options{}.set<ClientMethodOverrideOption>(
            "Client::ListObjectsAndPrefixes"));
    EXPECT_CALL(*mock, ListObjects)
        .WillOnce(Return(storage::internal::ListObjectsResponse{}));
    ASSERT_STATUS_OK(
        http_err_conn->ListObjects(storage::internal::ListObjectsRequest("b")));
    ASSERT_EQ(harness->ops.size(), 9U);
    EXPECT_EQ(harness->ops[8].op_attrs["gcp.client.method"],
              "Client::ListObjectsAndPrefixes");
  }
}

TEST(MetricsConnectionTest, RecordCallSurvivesSelfDestruction) {
  std::unique_ptr<MetricsHarness> harness =
      MakeHarness("storage.googleapis.com", "http");
  auto mock = std::make_shared<MockClient>();
  std::shared_ptr<storage::internal::StorageConnection> ephemeral =
      MakeMetricsConnection(mock, std::move(harness->metrics), nullptr);
  EXPECT_EQ(harness->metrics, nullptr);
  EXPECT_CALL(*mock, GetBucketMetadata).WillOnce([&] {
    ephemeral.reset();
    return StatusOr<storage::BucketMetadata>(storage::BucketMetadata{});
  });
  EXPECT_STATUS_OK(ephemeral->GetBucketMetadata(
      storage::internal::GetBucketMetadataRequest("b")));
  EXPECT_EQ(ephemeral, nullptr);
  EXPECT_EQ(harness->ops.size(), 1U);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

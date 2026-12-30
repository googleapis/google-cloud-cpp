// Copyright 2022 Google LLC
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

#include "google/cloud/storage/internal/grpc/stub.h"
#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/grpc/default_options.h"
#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/storage_metadata_decorator.h"
#include "google/cloud/storage/internal/tracked_features.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/options.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_minimal_iam_credentials_stub.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <grpcpp/generic/async_generic_service.h>
#include <grpcpp/generic/generic_stub.h>
#include <grpcpp/grpcpp.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// Must be included last.
#include "google/cloud/ports_def.inc"

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

namespace v2 = ::google::storage::v2;
using ::google::cloud::storage::BucketMetadata;
using ::google::cloud::storage::DestinationKmsKeyName;
using ::google::cloud::storage::Fields;
using ::google::cloud::storage::ObjectMetadata;
using ::google::cloud::storage::Projection;
using ::google::cloud::storage::QuotaUser;
using ::google::cloud::storage::UserProject;
using ::google::cloud::storage::internal::CreateNullHashFunction;
using ::google::cloud::storage::testing::MockInsertStream;
using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Pair;
using ::testing::Return;
using ::testing::UnorderedElementsAre;

class GrpcClientTest : public ::testing::Test {
 protected:
  std::multimap<std::string, std::string> GetMetadata(
      grpc::ClientContext& context) {
    return validate_metadata_fixture_.GetMetadata(context);
  }

 private:
  ValidateMetadataFixture validate_metadata_fixture_;
};

auto constexpr kIdempotencyTokenHeader = "x-goog-gcs-idempotency-token";

Status PermanentError() {
  return Status(StatusCode::kPermissionDenied, "uh-oh");
}

google::cloud::Options TestOptions() {
  return Options{}.set<UnifiedCredentialsOption>(MakeInsecureCredentials());
}

rest_internal::RestContext TestContext() {
  return rest_internal::RestContext(TestOptions())
      .AddHeader(kIdempotencyTokenHeader, "test-token-1234");
}

std::unique_ptr<GrpcStub> CreateTestClient(
    std::shared_ptr<storage_internal::StorageStub> stub) {
  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> unused;
  return std::make_unique<GrpcStub>(std::move(stub), /*iam=*/unused,
                                    TestOptions());
}

std::unique_ptr<GrpcStub> CreateMetadataTestClient(
    std::shared_ptr<storage_internal::StorageStub> mock) {
  auto stub = std::make_shared<StorageMetadata>(
      std::move(mock), std::multimap<std::string, std::string>{},
      "test-api-client");
  return CreateTestClient(std::move(stub));
}

std::vector<std::string> UserProjectHeaders(
    std::multimap<std::string, std::string> const& metadata) {
  std::vector<std::string> values;
  for (auto const& [key, value] : metadata) {
    if (key == "x-goog-user-project") values.push_back(value);
  }
  return values;
}

TEST_F(GrpcClientTest, QueryResumableUpload) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, QueryWriteStatus)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::QueryWriteStatusRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata, UnorderedElementsAre(
                                  Pair("x-goog-quota-user", "test-quota-user"),
                                  Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_EQ(request.upload_id(), "test-only-upload-id");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = rest_internal::RestContext(TestOptions());
  auto response = client->QueryResumableUpload(
      context, TestOptions(),
      storage::internal::QueryResumableUploadRequest("test-only-upload-id")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, DeleteResumableUpload) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, CancelResumableWrite)
      .WillOnce(
          [this](
              grpc::ClientContext& context, Options const&,
              google::storage::v2::CancelResumableWriteRequest const& request) {
            auto metadata = GetMetadata(context);
            EXPECT_THAT(metadata,
                        UnorderedElementsAre(
                            Pair(kIdempotencyTokenHeader, "test-token-1234"),
                            Pair("x-goog-quota-user", "test-quota-user"),
                            Pair("x-goog-fieldmask", "field1,field2")));
            EXPECT_THAT(request.upload_id(), "test-only-upload-id");
            return PermanentError();
          });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->DeleteResumableUpload(
      context, TestOptions(),
      storage::internal::DeleteResumableUploadRequest("test-only-upload-id")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, UploadChunk) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject)
      .WillOnce([this](auto context, Options const&) {
        auto metadata = GetMetadata(*context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2"),
                        Pair("x-goog-request-params",
                             "bucket=projects%2F_%2Fbuckets%2Ftest-bucket")));
        ::testing::InSequence sequence;
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(false));
        EXPECT_CALL(*stream, Close).WillOnce(Return(PermanentError()));
        return stream;
      });
  auto client = CreateTestClient(mock);
  auto context = rest_internal::RestContext(TestOptions());
  auto response = client->UploadChunk(
      context, TestOptions(),
      storage::internal::UploadChunkRequest(
          "projects/_/buckets/test-bucket/test-upload-id", 0, {},
          CreateNullHashFunction())
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, CreateBucket) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, CreateBucket)
      .WillOnce(
          [this](grpc::ClientContext& context, Options const&,
                 google::storage::v2::CreateBucketRequest const& request) {
            auto metadata = GetMetadata(context);
            EXPECT_THAT(metadata,
                        UnorderedElementsAre(
                            Pair(kIdempotencyTokenHeader, "test-token-1234"),
                            Pair("x-goog-quota-user", "test-quota-user"),
                            Pair("x-goog-fieldmask", "field1,field2")));
            EXPECT_THAT(request.parent(), "projects/_");
            EXPECT_THAT(request.bucket_id(), "test-bucket");
            EXPECT_THAT(request.bucket().project(), "projects/test-project");
            return PermanentError();
          });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->CreateBucket(
      context, TestOptions(),
      storage::internal::CreateBucketRequest(
          "test-project", BucketMetadata().set_name("test-bucket"))
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, CreateBucketAlreadyExists) {
  for (auto const code : {
           StatusCode::kAlreadyExists,
           StatusCode::kFailedPrecondition,
           StatusCode::kAborted,
       }) {
    SCOPED_TRACE("Testing with code " + StatusCodeToString(code));
    auto mock = std::make_shared<MockStorageStub>();
    EXPECT_CALL(*mock, CreateBucket)
        .WillOnce(Return(Status(code, "bucket already exists")));
    auto client = CreateTestClient(mock);
    auto context = TestContext();
    auto response = client->CreateBucket(
        context, TestOptions(),
        storage::internal::CreateBucketRequest(
            "test-project", BucketMetadata().set_name("test-bucket"))
            .set_multiple_options(Fields("field1,field2"),
                                  QuotaUser("test-quota-user")));
    EXPECT_THAT(response,
                StatusIs(StatusCode::kAlreadyExists, "bucket already exists"));
  }
}

TEST_F(GrpcClientTest, GetBucket) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       google::storage::v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->GetBucketMetadata(
      context, TestOptions(),
      storage::internal::GetBucketMetadataRequest("test-bucket")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, DeleteBucket) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, DeleteBucket)
      .WillOnce(
          [this](grpc::ClientContext& context, Options const&,
                 google::storage::v2::DeleteBucketRequest const& request) {
            auto metadata = GetMetadata(context);
            EXPECT_THAT(metadata,
                        UnorderedElementsAre(
                            Pair(kIdempotencyTokenHeader, "test-token-1234"),
                            Pair("x-goog-quota-user", "test-quota-user"),
                            Pair("x-goog-fieldmask", "field1,field2")));
            EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket");
            return PermanentError();
          });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->DeleteBucket(
      context, TestOptions(),
      storage::internal::DeleteBucketRequest("test-bucket")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, ListBuckets) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ListBuckets)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       google::storage::v2::ListBucketsRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.parent(), "projects/test-project");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->ListBuckets(
      context, TestOptions(),
      storage::internal::ListBucketsRequest("test-project")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, ListBucketsWithPartialSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ListBuckets)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       google::storage::v2::ListBucketsRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.parent(), "projects/test-project");
        EXPECT_TRUE(request.return_partial_success());
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->ListBuckets(
      context, TestOptions(),
      storage::internal::ListBucketsRequest("test-project")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                storage::ReturnPartialSuccess(true)));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, LockBucketRetentionPolicy) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, LockBucketRetentionPolicy)
      .WillOnce(
          [this](grpc::ClientContext& context, Options const&,
                 google::storage::v2::LockBucketRetentionPolicyRequest const&) {
            auto metadata = GetMetadata(context);
            EXPECT_THAT(metadata,
                        UnorderedElementsAre(
                            Pair(kIdempotencyTokenHeader, "test-token-1234"),
                            Pair("x-goog-quota-user", "test-quota-user"),
                            Pair("x-goog-fieldmask", "field1,field2")));
            return PermanentError();
          });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->LockBucketRetentionPolicy(
      context, TestOptions(),
      storage::internal::LockBucketRetentionPolicyRequest("test-bucket",
                                                          /*metageneration=*/7)
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, UpdateBucket) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([this](
                    grpc::ClientContext& context, Options const&,
                    google::storage::v2::UpdateBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.bucket().name(), "projects/_/buckets/test-bucket");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->UpdateBucket(
      context, TestOptions(),
      storage::internal::UpdateBucketRequest(
          BucketMetadata{}.set_name("test-bucket"))
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, PatchBucket) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([this](
                    grpc::ClientContext& context, Options const&,
                    google::storage::v2::UpdateBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.bucket().name(), "projects/_/buckets/test-bucket");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->PatchBucket(
      context, TestOptions(),
      storage::internal::PatchBucketRequest(
          "test-bucket",
          storage::BucketMetadataPatchBuilder{}.SetLabel("l0", "v0"))
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, GetNativeBucketIamPolicy) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetIamPolicy)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       google::iam::v1::GetIamPolicyRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.resource(), "projects/_/buckets/test-bucket");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->GetNativeBucketIamPolicy(
      context, TestOptions(),
      storage::internal::GetBucketIamPolicyRequest("test-bucket")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, SetNativeBucketIamPolicy) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, SetIamPolicy)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       google::iam::v1::SetIamPolicyRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.resource(), "projects/_/buckets/test-bucket");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->SetNativeBucketIamPolicy(
      context, TestOptions(),
      storage::internal::SetNativeBucketIamPolicyRequest(
          "test-bucket", storage::NativeIamPolicy(/*bindings=*/{}, /*etag=*/{}))
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, TestBucketIamPermissions) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, TestIamPermissions)
      .WillOnce(
          [this](grpc::ClientContext& context, Options const&,
                 google::iam::v1::TestIamPermissionsRequest const& request) {
            auto metadata = GetMetadata(context);
            EXPECT_THAT(metadata,
                        UnorderedElementsAre(
                            Pair(kIdempotencyTokenHeader, "test-token-1234"),
                            Pair("x-goog-quota-user", "test-quota-user"),
                            Pair("x-goog-fieldmask", "field1,field2")));
            EXPECT_THAT(request.resource(), "projects/_/buckets/test-bucket");
            return PermanentError();
          });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->TestBucketIamPermissions(
      context, TestOptions(),
      storage::internal::TestBucketIamPermissionsRequest(
          "test-bucket", {"test.permission.1", "test.permission.2"})
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, InsertObjectMedia) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject)
      .WillOnce([this](auto context, Options const&) {
        auto metadata = GetMetadata(*context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2"),
                        Pair("x-goog-request-params",
                             "bucket=projects%2F_%2Fbuckets%2Ftest-bucket")));
        ::testing::InSequence sequence;
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(false));
        EXPECT_CALL(*stream, Close).WillOnce(Return(PermanentError()));
        return stream;
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->InsertObjectMedia(
      context, TestOptions(),
      storage::internal::InsertObjectMediaRequest(
          "test-bucket", "test-object", "How vexingly quick daft zebras jump!")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, CopyObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::RewriteObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.source_bucket(),
                    "projects/_/buckets/test-source-bucket");
        EXPECT_THAT(request.source_object(), "test-source-object");
        EXPECT_THAT(request.destination_bucket(),
                    "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.destination_name(), "test-object");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->CopyObject(
      context, TestOptions(),
      storage::internal::CopyObjectRequest("test-source-bucket",
                                           "test-source-object", "test-bucket",
                                           "test-object")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, CopyObjectDestinationKmsKeyName) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::RewriteObjectRequest const& request) {
        EXPECT_THAT(request.source_bucket(),
                    "projects/_/buckets/test-source-bucket");
        EXPECT_THAT(request.source_object(), "test-source-object");
        EXPECT_THAT(request.destination_bucket(),
                    "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.destination_name(), "test-object");
        EXPECT_THAT(request.destination_kms_key(), "test-kms-key");
        EXPECT_FALSE(request.has_destination());
        return PermanentError();
      });
  std::unique_ptr<GrpcStub> client = CreateTestClient(mock);
  rest_internal::RestContext context = TestContext();
  StatusOr<ObjectMetadata> const response = client->CopyObject(
      context, TestOptions(),
      storage::internal::CopyObjectRequest("test-source-bucket",
                                           "test-source-object", "test-bucket",
                                           "test-object")
          .set_multiple_options(DestinationKmsKeyName("test-kms-key")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, CopyObjectTooLarge) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::RewriteObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.source_bucket(),
                    "projects/_/buckets/test-source-bucket");
        EXPECT_THAT(request.source_object(), "test-source-object");
        EXPECT_THAT(request.destination_bucket(),
                    "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.destination_name(), "test-object");
        v2::RewriteResponse response;
        response.set_done(false);
        response.set_rewrite_token("test-only-token");
        return response;
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->CopyObject(
      context, TestOptions(),
      storage::internal::CopyObjectRequest("test-source-bucket",
                                           "test-source-object", "test-bucket",
                                           "test-object")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_THAT(response.status(), StatusIs(StatusCode::kOutOfRange));
}

TEST_F(GrpcClientTest, CopyObjectInvalidRetentionMode) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, RewriteObject).Times(0);
  std::unique_ptr<GrpcStub> client = CreateTestClient(mock);
  rest_internal::RestContext context = TestContext();
  storage::ObjectMetadata const invalid_metadata =
      storage::ObjectMetadata{}.set_retention(storage::ObjectRetention{
          "test-only-invalid", std::chrono::system_clock::time_point{} +
                                   std::chrono::seconds(1643126687)});
  StatusOr<ObjectMetadata> response = client->CopyObject(
      context, TestOptions(),
      storage::internal::CopyObjectRequest("test-source-bucket",
                                           "test-source-object", "test-bucket",
                                           "test-object")
          .set_multiple_options(storage::WithObjectMetadata(invalid_metadata)));
  EXPECT_THAT(response.status(), StatusIs(StatusCode::kInvalidArgument));
}

TEST_F(GrpcClientTest, GetObjectMetadata) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.object(), "test-object");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->GetObjectMetadata(
      context, TestOptions(),
      storage::internal::GetObjectMetadataRequest("test-bucket", "test-object")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, ReadObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([this](auto context, Options const& options,
                       v2::ReadObjectRequest const& request) {
        auto metadata = GetMetadata(*context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(options.get<UserAgentProductsOption>(),
                    Contains("test-only/1.2.3"));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.object(), "test-object");
        return std::make_unique<storage::testing::MockObjectMediaStream>();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto stream = client->ReadObject(
      context, TestOptions().set<UserAgentProductsOption>({"test-only/1.2.3"}),
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
}

// The connection layer records the client features in effect for a read on
// the `RestContext`. The gRPC stub must forward them as metadata, the same
// way it forwards the idempotency token.
TEST_F(GrpcClientTest, ReadObjectForwardsFeaturesHeader) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([this](auto context, Options const&,
                       v2::ReadObjectRequest const&) {
        EXPECT_THAT(GetMetadata(*context),
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair(storage_internal::kFeaturesHeader, "AAAAAg==")));
        return std::make_unique<storage::testing::MockObjectMediaStream>();
      });
  auto client = CreateTestClient(mock);
  auto context =
      TestContext().AddHeader(storage_internal::kFeaturesHeader, "AAAAAg==");
  auto stream = client->ReadObject(
      context, TestOptions(),
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object"));
}

// Without the header on the `RestContext` there must be no metadata entry at
// all, not an empty one.
TEST_F(GrpcClientTest, ReadObjectWithoutFeaturesHeader) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(
          [this](auto context, Options const&, v2::ReadObjectRequest const&) {
            EXPECT_THAT(GetMetadata(*context),
                        UnorderedElementsAre(
                            Pair(kIdempotencyTokenHeader, "test-token-1234")));
            return std::make_unique<storage::testing::MockObjectMediaStream>();
          });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto stream = client->ReadObject(
      context, TestOptions(),
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object"));
}

TEST_F(GrpcClientTest, ListObjects) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ListObjects)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::ListObjectsRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.parent(), "projects/_/buckets/test-bucket");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->ListObjects(
      context, TestOptions(),
      storage::internal::ListObjectsRequest("test-bucket")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, ListObjectsProjectionFull) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ListObjects)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::ListObjectsRequest const& request) {
        std::multimap<std::string, std::string> metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.parent(), "projects/_/buckets/test-bucket");
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        return PermanentError();
      });
  std::unique_ptr<GrpcStub> client = CreateTestClient(mock);
  rest_internal::RestContext context = TestContext();
  StatusOr<storage::internal::ListObjectsResponse> response =
      client->ListObjects(
          context, TestOptions(),
          storage::internal::ListObjectsRequest("test-bucket")
              .set_multiple_options(Fields("field1,field2"),
                                    QuotaUser("test-quota-user"),
                                    Projection::Full()));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, DeleteObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, DeleteObject)
      .WillOnce(
          [this](grpc::ClientContext& context, Options const&,
                 google::storage::v2::DeleteObjectRequest const& request) {
            auto metadata = GetMetadata(context);
            EXPECT_THAT(metadata,
                        UnorderedElementsAre(
                            Pair(kIdempotencyTokenHeader, "test-token-1234"),
                            Pair("x-goog-quota-user", "test-quota-user"),
                            Pair("x-goog-fieldmask", "field1,field2")));
            EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket");
            EXPECT_THAT(request.object(), "test-object");
            return PermanentError();
          });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->DeleteObject(
      context, TestOptions(),
      storage::internal::DeleteObjectRequest("test-bucket", "test-object")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, UpdateObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce(
          [this](grpc::ClientContext& context, Options const&,
                 google::storage::v2::UpdateObjectRequest const& request) {
            auto metadata = GetMetadata(context);
            EXPECT_THAT(metadata,
                        UnorderedElementsAre(
                            Pair(kIdempotencyTokenHeader, "test-token-1234"),
                            Pair("x-goog-quota-user", "test-quota-user"),
                            Pair("x-goog-fieldmask", "field1,field2")));
            EXPECT_THAT(request.object().bucket(),
                        "projects/_/buckets/test-bucket");
            EXPECT_THAT(request.object().name(), "test-object");
            return PermanentError();
          });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->UpdateObject(
      context, TestOptions(),
      storage::internal::UpdateObjectRequest(
          "test-bucket", "test-object",
          // Typically, the metadata is first read from the
          // service as part of an OCC loop. For this test, just
          // use the default values for all fields
          ObjectMetadata{})
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, MoveObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, MoveObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::MoveObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata, UnorderedElementsAre(Pair(kIdempotencyTokenHeader,
                                                        "test-token-1234")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.source_object(), "test-source-object");
        EXPECT_THAT(request.destination_object(), "test-destination-object");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->MoveObject(
      context, TestOptions(),
      storage::internal::MoveObjectRequest("test-bucket", "test-source-object",
                                           "test-destination-object"));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, PatchObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::UpdateObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.object().bucket(),
                    "projects/_/buckets/test-source-bucket");
        EXPECT_THAT(request.object().name(), "test-source-object");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->PatchObject(
      context, TestOptions(),
      storage::internal::PatchObjectRequest(
          "test-source-bucket", "test-source-object",
          storage::ObjectMetadataPatchBuilder{}.SetCacheControl("no-cache"))
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, ComposeObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ComposeObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::ComposeObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.destination().bucket(),
                    "projects/_/buckets/test-source-bucket");
        EXPECT_THAT(request.destination().name(), "test-source-object");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->ComposeObject(
      context, TestOptions(),
      storage::internal::ComposeObjectRequest("test-source-bucket", {},
                                              "test-source-object")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, RewriteObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::RewriteObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.source_bucket(),
                    "projects/_/buckets/test-source-bucket");
        EXPECT_THAT(request.source_object(), "test-source-object");
        EXPECT_THAT(request.destination_bucket(),
                    "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.destination_name(), "test-object");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->RewriteObject(
      context, TestOptions(),
      storage::internal::RewriteObjectRequest(
          "test-source-bucket", "test-source-object", "test-bucket",
          "test-object", "test-token")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, RewriteObjectDestinationKmsKeyName) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::RewriteObjectRequest const& request) {
        EXPECT_THAT(request.source_bucket(),
                    "projects/_/buckets/test-source-bucket");
        EXPECT_THAT(request.source_object(), "test-source-object");
        EXPECT_THAT(request.destination_bucket(),
                    "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.destination_name(), "test-object");
        EXPECT_THAT(request.destination_kms_key(), "test-kms-key");
        EXPECT_FALSE(request.has_destination());
        return PermanentError();
      });
  std::unique_ptr<GrpcStub> client = CreateTestClient(mock);
  rest_internal::RestContext context = TestContext();
  StatusOr<storage::internal::RewriteObjectResponse> const response =
      client->RewriteObject(
          context, TestOptions(),
          storage::internal::RewriteObjectRequest(
              "test-source-bucket", "test-source-object", "test-bucket",
              "test-object", "test-token")
              .set_multiple_options(DestinationKmsKeyName("test-kms-key")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, RestoreObject) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, RestoreObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::RestoreObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.object(), "test-object");
        EXPECT_THAT(request.generation(), 1234);
        EXPECT_THAT(request.copy_source_acl(), false);
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->RestoreObject(
      context, TestOptions(),
      storage::internal::RestoreObjectRequest("test-bucket", "test-object",
                                              1234)
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, CreateResumableUpload) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, StartResumableWrite)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::StartResumableWriteRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2")));
        EXPECT_THAT(request.write_object_spec().resource().bucket(),
                    "projects/_/buckets/test-bucket");
        EXPECT_THAT(request.write_object_spec().resource().name(),
                    "test-object");
        return PermanentError();
      });
  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto response = client->CreateResumableUpload(
      context, TestOptions(),
      storage::internal::ResumableUploadRequest("test-bucket", "test-object")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientTest, UnaryRpcAppliesTransferStallTimeoutAndGrpcSetupOption) {
  std::chrono::seconds const stall_timeout(30);
  std::chrono::system_clock::time_point const custom_deadline =
      std::chrono::system_clock::now() + std::chrono::seconds(5);

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([stall_timeout](grpc::ClientContext& context, Options const&,
                                google::storage::v2::GetBucketRequest const&) {
        std::chrono::system_clock::time_point const now =
            std::chrono::system_clock::now();
        EXPECT_GT(context.deadline(), now);
        EXPECT_LE(context.deadline(),
                  now + stall_timeout + std::chrono::seconds(2));
        return PermanentError();
      })
      .WillOnce(
          [custom_deadline](grpc::ClientContext& context, Options const&,
                            google::storage::v2::GetBucketRequest const&) {
            EXPECT_LE(std::chrono::abs(context.deadline() - custom_deadline),
                      std::chrono::milliseconds(5));
            return PermanentError();
          });

  EXPECT_CALL(*mock, StartResumableWrite)
      .WillOnce([custom_deadline](grpc::ClientContext& context, Options const&,
                                  v2::StartResumableWriteRequest const&) {
        EXPECT_LE(std::chrono::abs(context.deadline() - custom_deadline),
                  std::chrono::milliseconds(5));
        return PermanentError();
      });

  EXPECT_CALL(*mock, QueryWriteStatus)
      .WillOnce([custom_deadline](grpc::ClientContext& context, Options const&,
                                  v2::QueryWriteStatusRequest const&) {
        EXPECT_LE(std::chrono::abs(context.deadline() - custom_deadline),
                  std::chrono::milliseconds(5));
        return PermanentError();
      });

  EXPECT_CALL(*mock, CancelResumableWrite)
      .WillOnce([custom_deadline](grpc::ClientContext& context, Options const&,
                                  v2::CancelResumableWriteRequest const&) {
        EXPECT_LE(std::chrono::abs(context.deadline() - custom_deadline),
                  std::chrono::milliseconds(5));
        return PermanentError();
      });

  auto mock_iam = std::make_shared<
      google::cloud::testing_util::MockMinimalIamCredentialsStub>();
  EXPECT_CALL(*mock_iam, SignBlob)
      .WillOnce([custom_deadline](
                    grpc::ClientContext& context,
                    google::iam::credentials::v1::SignBlobRequest const&) {
        EXPECT_LE(std::chrono::abs(context.deadline() - custom_deadline),
                  std::chrono::milliseconds(5));
        return PermanentError();
      });

  auto client = std::make_unique<GrpcStub>(mock, mock_iam, TestOptions());
  rest_internal::RestContext context = TestContext();
  Options options_with_stall =
      TestOptions().set<storage::TransferStallTimeoutOption>(stall_timeout);
  (void)client->GetBucketMetadata(
      context, options_with_stall,
      storage::internal::GetBucketMetadataRequest("test-bucket"));

  Options const options_with_setup =
      options_with_stall.set<google::cloud::internal::GrpcSetupOption>(
          [custom_deadline](grpc::ClientContext& c) {
            c.set_deadline(custom_deadline);
          });
  (void)client->GetBucketMetadata(
      context, options_with_setup,
      storage::internal::GetBucketMetadataRequest("test-bucket"));
  (void)client->CreateResumableUpload(
      context, options_with_setup,
      storage::internal::ResumableUploadRequest("test-bucket", "test-object"));
  (void)client->QueryResumableUpload(
      context, options_with_setup,
      storage::internal::QueryResumableUploadRequest("test-upload-id"));
  (void)client->DeleteResumableUpload(
      context, options_with_setup,
      storage::internal::DeleteResumableUploadRequest("test-upload-id"));
  (void)client->SignBlob(
      context, options_with_setup,
      storage::internal::SignBlobRequest("sa@example.com", "blob", {}));
}

TEST(GrpcStubTest, ResumableUploadUnaryRpcsRecordStallDurationOnDeadlineOnly) {
  using ::google::cloud::storage::testing::ExtractContextMarker;
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::testing_util::MockHistogram;
  using ::testing::_;
  using ::testing::DoubleNear;
  using ::testing::StrictMock;
  using ::testing::UnorderedElementsAre;

  std::map<std::string, std::string> start_attrs;
  std::map<std::string, std::string> query_attrs;
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(30.0, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{71});
        start_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{72});
        query_attrs = ExtractStringMetricAttrs(kv);
      });
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "storage.googleapis.com");

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, StartResumableWrite)
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "timed out")))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "try-again")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "zero-timeout")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "overridden")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "cleared")));
  EXPECT_CALL(*mock, QueryWriteStatus)
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "timed out")))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "try-again")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "zero-timeout")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "overridden")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "cleared")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "null-metrics")));

  auto mock_iam = std::make_shared<
      google::cloud::testing_util::MockMinimalIamCredentialsStub>();
  auto client =
      std::make_unique<GrpcStub>(mock, mock_iam, TestOptions(), debug_metrics);
  rest_internal::RestContext context = TestContext();
  Options const opts_30s =
      TestOptions().set<storage::TransferStallTimeoutOption>(
          std::chrono::seconds(30));
  Options const opts_0s =
      TestOptions().set<storage::TransferStallTimeoutOption>(
          std::chrono::seconds(0));
  Options const opts_overridden =
      Options(opts_30s).set<google::cloud::internal::GrpcSetupOption>(
          [](grpc::ClientContext& c) {
            c.set_deadline(std::chrono::system_clock::now() +
                           std::chrono::seconds(5));
          });
  Options const opts_cleared =
      Options(opts_30s).set<google::cloud::internal::GrpcSetupOption>(
          [](grpc::ClientContext& c) {
            c.set_deadline(std::chrono::system_clock::time_point::max());
          });

  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{71});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    EXPECT_THAT(
        client->CreateResumableUpload(
            context, opts_30s,
            storage::internal::ResumableUploadRequest("test-bucket", "obj")),
        StatusIs(StatusCode::kDeadlineExceeded));
  }
  EXPECT_THAT(
      client->CreateResumableUpload(
          context, opts_30s,
          storage::internal::ResumableUploadRequest("test-bucket", "obj")),
      StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(
      client->CreateResumableUpload(
          context, opts_0s,
          storage::internal::ResumableUploadRequest("test-bucket", "obj")),
      StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(
      client->CreateResumableUpload(
          context, opts_overridden,
          storage::internal::ResumableUploadRequest("test-bucket", "obj")),
      StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(
      client->CreateResumableUpload(
          context, opts_cleared,
          storage::internal::ResumableUploadRequest("test-bucket", "obj")),
      StatusIs(StatusCode::kDeadlineExceeded));

  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{72});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    EXPECT_THAT(
        client->QueryResumableUpload(
            context, opts_30s,
            storage::internal::QueryResumableUploadRequest("upload-id")),
        StatusIs(StatusCode::kDeadlineExceeded));
  }
  EXPECT_THAT(client->QueryResumableUpload(
                  context, opts_30s,
                  storage::internal::QueryResumableUploadRequest("upload-id")),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(client->QueryResumableUpload(
                  context, opts_0s,
                  storage::internal::QueryResumableUploadRequest("upload-id")),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(client->QueryResumableUpload(
                  context, opts_overridden,
                  storage::internal::QueryResumableUploadRequest("upload-id")),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(client->QueryResumableUpload(
                  context, opts_cleared,
                  storage::internal::QueryResumableUploadRequest("upload-id")),
              StatusIs(StatusCode::kDeadlineExceeded));

  // Null debug_metrics must safely ignore kDeadlineExceeded.
  auto null_client = std::make_unique<GrpcStub>(mock, mock_iam, TestOptions());
  EXPECT_THAT(null_client->QueryResumableUpload(
                  context, opts_30s,
                  storage::internal::QueryResumableUploadRequest("upload-id")),
              StatusIs(StatusCode::kDeadlineExceeded));

  EXPECT_THAT(
      start_attrs,
      UnorderedElementsAre(
          Pair("gcp.client.version", SemanticVersionString()),
          Pair("gcp.client.artifact", "google-cloud-cpp"),
          Pair("gcp.client.service", "storage"),
          Pair("server.address", "storage.googleapis.com"),
          Pair("rpc.system.name", "grpc"),
          Pair("gcp.storage.operation", "WriteObject"),
          Pair("rpc.method", "google.storage.v2.Storage/StartResumableWrite"),
          Pair("network.path", "unknown")));
  EXPECT_THAT(
      query_attrs,
      UnorderedElementsAre(
          Pair("gcp.client.version", SemanticVersionString()),
          Pair("gcp.client.artifact", "google-cloud-cpp"),
          Pair("gcp.client.service", "storage"),
          Pair("server.address", "storage.googleapis.com"),
          Pair("rpc.system.name", "grpc"),
          Pair("gcp.storage.operation", "WriteObject"),
          Pair("rpc.method", "google.storage.v2.Storage/QueryWriteStatus"),
          Pair("network.path", "unknown")));
}

TEST(GrpcStubTest, LoopbackPeerRecordsCloudpathNetworkPath) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::storage::testing::MockObjectMediaStream;
  using ::google::cloud::testing_util::MockCompletionQueueImpl;
  using ::google::cloud::testing_util::MockHistogram;
  using ::testing::_;
  using ::testing::DoubleNear;
  using ::testing::StrictMock;

  grpc::ServerBuilder builder;
  grpc::AsyncGenericService generic_service;
  builder.RegisterAsyncGenericService(&generic_service);
  int selected_port = 0;
  builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(),
                           &selected_port);
  std::unique_ptr<grpc::ServerCompletionQueue> srv_cq =
      builder.AddCompletionQueue();
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);

  struct ServerCall {
    grpc::GenericServerContext ctx;
    grpc::GenericServerAsyncReaderWriter stream{&ctx};
    int finish_tag = 0;
  };
  std::array<ServerCall, 3> calls;
  for (auto& call : calls) {
    generic_service.RequestCall(&call.ctx, &call.stream, srv_cq.get(),
                                srv_cq.get(), &call);
  }
  std::thread srv_thread([&] {
    void* tag = nullptr;
    bool ok = false;
    while (srv_cq->Next(&tag, &ok)) {
      if (!ok) continue;
      for (auto& call : calls) {
        if (tag == &call) {
          call.stream.Finish(grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                                          "server deadline"),
                             &call.finish_tag);
          break;
        }
      }
    }
  });
  struct ServerGuard {
    grpc::Server* server;
    grpc::ServerCompletionQueue* cq;
    std::thread* thread;
    ~ServerGuard() {
      server->Shutdown();
      cq->Shutdown();
      if (thread->joinable()) thread->join();
    }
  } const server_guard{server.get(), srv_cq.get(), &srv_thread};

  std::string const endpoint = "localhost:" + std::to_string(selected_port);
  std::shared_ptr<grpc::Channel> channel =
      grpc::CreateChannel(endpoint, grpc::InsecureChannelCredentials());
  if (!channel->WaitForConnected(std::chrono::system_clock::now() +
                                 std::chrono::seconds(10))) {
    GTEST_SKIP();
  }

  std::vector<std::string> recorded_paths;
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(30.0, 1e-9), _, _))
      .Times(3)
      .WillRepeatedly([&](double,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        recorded_paths.push_back(ExtractStringMetricAttrs(kv)["network.path"]);
      });
  auto debug_metrics = MakeStallDebugRequestMetrics(std::move(stall_hist),
                                                    "storage.googleapis.com");
  auto populate_peer = [&channel](grpc::ClientContext& ctx) {
    grpc::GenericStub generic(channel);
    grpc::ByteBuffer req;
    grpc::ByteBuffer resp;
    grpc::CompletionQueue cli_cq;
    auto call = generic.PrepareUnaryCall(&ctx, "/test/Call", req, &cli_cq);
    call->StartCall();
    grpc::Status status;
    int finish_tag = 0;
    call->Finish(&resp, &status, &finish_tag);
    void* tag = nullptr;
    bool ok = false;
    cli_cq.Next(&tag, &ok);
    call.reset();
    cli_cq.Shutdown();
    while (cli_cq.Next(&tag, &ok)) {
    }
  };

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, QueryWriteStatus)
      .WillOnce([&](grpc::ClientContext& ctx, Options const&,
                    google::storage::v2::QueryWriteStatusRequest const&) {
        populate_peer(ctx);
        return Status(StatusCode::kDeadlineExceeded, "timed out");
      });
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([&](std::shared_ptr<grpc::ClientContext> const& ctx,
                    Options const&,
                    google::storage::v2::ReadObjectRequest const&) {
        populate_peer(*ctx);
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Read).WillOnce(Return(Status{}));
        return stream;
      });
  EXPECT_CALL(*mock, WriteObject)
      .WillOnce(
          [&](std::shared_ptr<grpc::ClientContext> const& ctx, Options const&) {
            populate_peer(*ctx);
            auto stream = std::make_unique<MockInsertStream>();
            EXPECT_CALL(*stream, Cancel).Times(1);
            EXPECT_CALL(*stream, Write).WillOnce(Return(false));
            EXPECT_CALL(*stream, Close)
                .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
            return stream;
          });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).Times(2).WillRepeatedly([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  CompletionQueue cq(mock_cq);
  auto mock_iam = std::make_shared<
      google::cloud::testing_util::MockMinimalIamCredentialsStub>();
  Options const opts =
      TestOptions()
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(30))
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(30))
          .set<storage::DownloadStallMinimumRateOption>(0)
          .set<GrpcCompletionQueueOption>(cq);
  GrpcStub client(mock, mock_iam, opts, debug_metrics);
  rest_internal::RestContext context = TestContext();
  EXPECT_THAT(client.QueryResumableUpload(
                  context, opts,
                  storage::internal::QueryResumableUploadRequest("upload-id")),
              StatusIs(StatusCode::kDeadlineExceeded));
  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> read_src =
      client.ReadObject(context, opts,
                        storage::internal::ReadObjectRangeRequest(
                            "test-bucket", "test-object"));
  ASSERT_STATUS_OK(read_src);
  std::vector<char> buf(64);
  EXPECT_THAT((*read_src)->Read(buf.data(), buf.size()),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(
      client.InsertObjectMedia(context, opts,
                               storage::internal::InsertObjectMediaRequest(
                                   "test-bucket", "test-object", "payload")),
      StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(recorded_paths,
              testing::ElementsAre("cloudpath", "cloudpath", "cloudpath"));
}

TEST_F(GrpcClientTest, UserProjectHeaderPrecedenceAndDeduplication) {
  struct TestCase {
    std::optional<std::string> option_value;
    std::optional<std::string> request_value;
    std::string expected;
  };
  std::array<TestCase, 4> const cases{{
      {std::nullopt, "req-proj", "req-proj"},
      {"opt-proj", std::nullopt, "opt-proj"},
      {"opt-proj", "req-proj", "req-proj"},
      {"opt-proj", "", ""},
  }};

  for (TestCase const& tc : cases) {
    SCOPED_TRACE("opt=" + tc.option_value.value_or("<unset>") +
                 ", req=" + tc.request_value.value_or("<unset>"));
    Options options = TestOptions();
    if (tc.option_value) options.set<UserProjectOption>(*tc.option_value);
    auto mock = std::make_shared<MockStorageStub>();
    auto make_write_stream =
        [this, expected = tc.expected](
            std::shared_ptr<grpc::ClientContext> const& ctx, Options const&) {
          EXPECT_THAT(UserProjectHeaders(GetMetadata(*ctx)),
                      ElementsAre(expected));
          ::testing::InSequence sequence;
          auto stream = std::make_unique<MockInsertStream>();
          EXPECT_CALL(*stream, Write).WillOnce(Return(false));
          EXPECT_CALL(*stream, Close).WillOnce(Return(PermanentError()));
          return stream;
        };
    EXPECT_CALL(*mock, GetBucket)
        .WillOnce([this, expected = tc.expected](grpc::ClientContext& ctx,
                                                 Options const&,
                                                 v2::GetBucketRequest const&) {
          EXPECT_THAT(UserProjectHeaders(GetMetadata(ctx)),
                      ElementsAre(expected));
          return PermanentError();
        });
    EXPECT_CALL(*mock, ReadObject)
        .WillOnce([this, expected = tc.expected](
                      std::shared_ptr<grpc::ClientContext> const& ctx,
                      Options const&, v2::ReadObjectRequest const&) {
          EXPECT_THAT(UserProjectHeaders(GetMetadata(*ctx)),
                      ElementsAre(expected));
          return std::make_unique<storage::testing::MockObjectMediaStream>();
        });
    EXPECT_CALL(*mock, WriteObject)
        .WillOnce(make_write_stream)
        .WillOnce(make_write_stream);
    EXPECT_CALL(*mock, StartResumableWrite)
        .WillOnce([this, expected = tc.expected](
                      grpc::ClientContext& ctx, Options const&,
                      v2::StartResumableWriteRequest const&) {
          EXPECT_THAT(UserProjectHeaders(GetMetadata(ctx)),
                      ElementsAre(expected));
          return PermanentError();
        });
    EXPECT_CALL(*mock, QueryWriteStatus)
        .WillOnce([this, expected = tc.expected](
                      grpc::ClientContext& ctx, Options const&,
                      v2::QueryWriteStatusRequest const&) {
          EXPECT_THAT(UserProjectHeaders(GetMetadata(ctx)),
                      ElementsAre(expected));
          return PermanentError();
        });
    EXPECT_CALL(*mock, CancelResumableWrite)
        .WillOnce([this, expected = tc.expected](
                      grpc::ClientContext& ctx, Options const&,
                      v2::CancelResumableWriteRequest const&) {
          EXPECT_THAT(UserProjectHeaders(GetMetadata(ctx)),
                      ElementsAre(expected));
          return PermanentError();
        });

    std::unique_ptr<GrpcStub> client = CreateMetadataTestClient(mock);
    rest_internal::RestContext context = TestContext();

    storage::internal::GetBucketMetadataRequest get_bucket("test-bucket");
    storage::internal::ReadObjectRangeRequest read_object("test-bucket",
                                                          "test-object");
    storage::internal::InsertObjectMediaRequest insert_object(
        "test-bucket", "test-object", "payload");
    storage::internal::ResumableUploadRequest create_upload("test-bucket",
                                                            "test-object");
    storage::internal::QueryResumableUploadRequest query_upload(
        "test-upload-id");
    storage::internal::UploadChunkRequest upload_chunk(
        "projects/_/buckets/test-bucket/test-upload-id", 0, {},
        CreateNullHashFunction());
    storage::internal::DeleteResumableUploadRequest delete_upload(
        "test-upload-id");
    if (tc.request_value) {
      get_bucket.set_option(UserProject(*tc.request_value));
      read_object.set_option(UserProject(*tc.request_value));
      insert_object.set_option(UserProject(*tc.request_value));
      create_upload.set_option(UserProject(*tc.request_value));
      query_upload.set_option(UserProject(*tc.request_value));
      upload_chunk.set_option(UserProject(*tc.request_value));
      delete_upload.set_option(UserProject(*tc.request_value));
    }

    EXPECT_EQ(client->GetBucketMetadata(context, options, get_bucket).status(),
              PermanentError());
    StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> read_src =
        client->ReadObject(context, options, read_object);
    EXPECT_STATUS_OK(read_src);
    EXPECT_EQ(
        client->InsertObjectMedia(context, options, insert_object).status(),
        PermanentError());
    EXPECT_EQ(
        client->CreateResumableUpload(context, options, create_upload).status(),
        PermanentError());
    EXPECT_EQ(
        client->QueryResumableUpload(context, options, query_upload).status(),
        PermanentError());
    EXPECT_EQ(client->UploadChunk(context, options, upload_chunk).status(),
              PermanentError());
    EXPECT_EQ(
        client->DeleteResumableUpload(context, options, delete_upload).status(),
        PermanentError());
  }
}

TEST_F(GrpcClientTest, UserProjectHeaderOverrideAllUnaryMethods) {
  auto mock = std::make_shared<MockStorageStub>();
  auto expect_override = [this](grpc::ClientContext& ctx, Options const&,
                                auto const&) {
    EXPECT_THAT(UserProjectHeaders(GetMetadata(ctx)), ElementsAre("req-proj"));
    return PermanentError();
  };
  EXPECT_CALL(*mock, ListBuckets).WillOnce(expect_override);
  EXPECT_CALL(*mock, CreateBucket).WillOnce(expect_override);
  EXPECT_CALL(*mock, DeleteBucket).WillOnce(expect_override);
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce(expect_override)
      .WillOnce(expect_override);
  EXPECT_CALL(*mock, GetIamPolicy).WillOnce(expect_override);
  EXPECT_CALL(*mock, SetIamPolicy).WillOnce(expect_override);
  EXPECT_CALL(*mock, TestIamPermissions).WillOnce(expect_override);
  EXPECT_CALL(*mock, LockBucketRetentionPolicy).WillOnce(expect_override);
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce(expect_override)
      .WillOnce(expect_override);
  EXPECT_CALL(*mock, GetObject).WillOnce(expect_override);
  EXPECT_CALL(*mock, ListObjects).WillOnce(expect_override);
  EXPECT_CALL(*mock, DeleteObject).WillOnce(expect_override);
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce(expect_override)
      .WillOnce(expect_override);
  EXPECT_CALL(*mock, ComposeObject).WillOnce(expect_override);
  EXPECT_CALL(*mock, RestoreObject).WillOnce(expect_override);

  std::unique_ptr<GrpcStub> client = CreateMetadataTestClient(mock);
  rest_internal::RestContext context = TestContext();
  Options const options = TestOptions().set<UserProjectOption>("opt-proj");
  auto call = [&](auto method, auto request) {
    request.set_option(UserProject("req-proj"));
    EXPECT_EQ((client.get()->*method)(context, options, request).status(),
              PermanentError());
  };

  call(&GrpcStub::ListBuckets,
       storage::internal::ListBucketsRequest("test-project"));
  call(&GrpcStub::CreateBucket,
       storage::internal::CreateBucketRequest(
           "test-project", BucketMetadata().set_name("test-bucket")));
  call(&GrpcStub::DeleteBucket,
       storage::internal::DeleteBucketRequest("test-bucket"));
  call(&GrpcStub::UpdateBucket, storage::internal::UpdateBucketRequest(
                                    BucketMetadata{}.set_name("test-bucket")));
  call(&GrpcStub::PatchBucket,
       storage::internal::PatchBucketRequest(
           "test-bucket",
           storage::BucketMetadataPatchBuilder{}.SetLabel("l0", "v0")));
  call(&GrpcStub::GetNativeBucketIamPolicy,
       storage::internal::GetBucketIamPolicyRequest("test-bucket"));
  call(&GrpcStub::SetNativeBucketIamPolicy,
       storage::internal::SetNativeBucketIamPolicyRequest(
           "test-bucket",
           storage::NativeIamPolicy(/*bindings=*/{}, /*etag=*/{})));
  call(&GrpcStub::TestBucketIamPermissions,
       storage::internal::TestBucketIamPermissionsRequest(
           "test-bucket", {"test.permission.1"}));
  call(&GrpcStub::LockBucketRetentionPolicy,
       storage::internal::LockBucketRetentionPolicyRequest(
           "test-bucket", /*metageneration=*/7));
  call(&GrpcStub::CopyObject,
       storage::internal::CopyObjectRequest("src-bucket", "src-object",
                                            "dst-bucket", "dst-object"));
  call(&GrpcStub::GetObjectMetadata,
       storage::internal::GetObjectMetadataRequest("test-bucket",
                                                   "test-object"));
  call(&GrpcStub::ListObjects,
       storage::internal::ListObjectsRequest("test-bucket"));
  call(&GrpcStub::DeleteObject,
       storage::internal::DeleteObjectRequest("test-bucket", "test-object"));
  call(&GrpcStub::UpdateObject,
       storage::internal::UpdateObjectRequest("test-bucket", "test-object",
                                              ObjectMetadata{}));
  call(&GrpcStub::PatchObject,
       storage::internal::PatchObjectRequest(
           "test-bucket", "test-object",
           storage::ObjectMetadataPatchBuilder{}.SetCacheControl("no-cache")));
  call(&GrpcStub::ComposeObject, storage::internal::ComposeObjectRequest(
                                     "test-bucket", {}, "dst-object"));
  call(&GrpcStub::RewriteObject, storage::internal::RewriteObjectRequest(
                                     "src-bucket", "src-object", "dst-bucket",
                                     "dst-object", "test-token"));
  call(&GrpcStub::RestoreObject,
       storage::internal::RestoreObjectRequest("test-bucket", "test-object",
                                               /*generation=*/1234));
}

TEST_F(GrpcClientTest, UserProjectOptionForwardedForUnsupportedRequests) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, MoveObject)
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       v2::MoveObjectRequest const&) {
        EXPECT_THAT(UserProjectHeaders(GetMetadata(ctx)),
                    ElementsAre("opt-proj"));
        return PermanentError();
      });

  std::unique_ptr<GrpcStub> client = CreateMetadataTestClient(mock);
  rest_internal::RestContext context = TestContext();
  Options const options = TestOptions().set<UserProjectOption>("opt-proj");
  EXPECT_EQ(client
                ->MoveObject(context, options,
                             storage::internal::MoveObjectRequest("test-bucket",
                                                                  "src", "dst"))
                .status(),
            PermanentError());
}

TEST_F(GrpcClientTest, ConstructorUnsetsInternalMetricsOptions) {
  auto base_opts = [] {
    return DefaultOptionsGrpc(Options{}
                                  .set<GrpcCredentialOption>(
                                      grpc::InsecureChannelCredentials())
                                  .set<EndpointOption>("localhost:1")
                                  .set<GrpcNumChannelsOption>(1)
                                  .set<GrpcBackgroundThreadPoolSizeOption>(1))
        .set<storage_experimental::EnableGrpcMetricsOption>(false);
  };

  auto unused_provider = std::make_shared<testing_util::MockMeterProvider>();
  EXPECT_CALL(*unused_provider, GetMeter).Times(0);
  GrpcStub const disabled(
      base_opts()
          .set<storage_experimental::EnableOTelMetricsOption>(false)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(unused_provider))
          .set<StandardOperationMetricsOption>(StandardOperationMetrics{}));
  EXPECT_FALSE(disabled.options().has<OTelMeterProviderOption>());
  EXPECT_FALSE(disabled.options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(disabled.otel_metrics_enabled());

  GrpcStub const null_provider(
      base_opts()
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>{}));
  EXPECT_FALSE(null_provider.otel_metrics_enabled());

  GrpcStub const unset_provider(
      base_opts().set<storage_experimental::EnableOTelMetricsOption>(true));
  EXPECT_FALSE(unset_provider.otel_metrics_enabled());

  auto provider = std::make_shared<testing_util::MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .Times(2)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  GrpcStub const enabled(
      base_opts()
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(provider)));
  EXPECT_FALSE(enabled.options().has<OTelMeterProviderOption>());
  EXPECT_TRUE(enabled.otel_metrics_enabled());
}

TEST_F(GrpcClientTest, PropagatesAttemptIdempotencyTokenWhenMetricsEnabled) {
  auto disabled_mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*disabled_mock, ListBuckets)
      .WillOnce([](grpc::ClientContext&, Options const& options,
                   v2::ListBucketsRequest const&) {
        EXPECT_FALSE(options.has<GrpcAttemptIdempotencyTokenOption>());
        return v2::ListBucketsResponse{};
      });
  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> unused;
  auto disabled_client = std::make_unique<GrpcStub>(
      disabled_mock, unused,
      TestOptions().set<storage_experimental::EnableOTelMetricsOption>(false));

  auto enabled_mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*enabled_mock, ListBuckets)
      .WillOnce([](grpc::ClientContext&, Options const& options,
                   v2::ListBucketsRequest const&) {
        EXPECT_TRUE(options.has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options.get<GrpcAttemptIdempotencyTokenOption>(),
                  "test-token-1234");
        return v2::ListBucketsResponse{};
      })
      .WillOnce([](grpc::ClientContext&, Options const& options,
                   v2::ListBucketsRequest const&) {
        EXPECT_FALSE(options.has<UserProjectOption>());
        EXPECT_TRUE(options.has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options.get<GrpcAttemptIdempotencyTokenOption>(),
                  "test-token-1234");
        return v2::ListBucketsResponse{};
      });
  EXPECT_CALL(*enabled_mock, MoveObject)
      .WillOnce([](grpc::ClientContext&, Options const& options,
                   v2::MoveObjectRequest const&) {
        EXPECT_TRUE(options.has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options.get<GrpcAttemptIdempotencyTokenOption>(),
                  "test-token-1234");
        return v2::Object{};
      });
  EXPECT_CALL(*enabled_mock, ReadObject)
      .WillOnce([](std::shared_ptr<grpc::ClientContext> const&,
                   Options const& options, v2::ReadObjectRequest const&) {
        EXPECT_FALSE(options.has<GrpcAttemptIdempotencyTokenOption>());
        return std::make_unique<
            google::cloud::storage::testing::MockObjectMediaStream>();
      })
      .WillOnce([](std::shared_ptr<grpc::ClientContext> const&,
                   Options const& options, v2::ReadObjectRequest const&) {
        EXPECT_TRUE(options.has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options.get<GrpcAttemptIdempotencyTokenOption>(),
                  "caller-token");
        return std::make_unique<
            google::cloud::storage::testing::MockObjectMediaStream>();
      });
  auto enabled_client = std::make_unique<GrpcStub>(
      enabled_mock, unused,
      TestOptions().set<storage_experimental::EnableOTelMetricsOption>(true));

  rest_internal::RestContext context = TestContext();
  storage::internal::ListBucketsRequest const request("test-project");
  Options const call_enabled =
      TestOptions().set<storage_experimental::EnableOTelMetricsOption>(true);
  Options const call_disabled =
      TestOptions().set<storage_experimental::EnableOTelMetricsOption>(false);

  // Per-call enablement does not override a metrics-disabled client.
  EXPECT_STATUS_OK(
      disabled_client->ListBuckets(context, call_enabled, request));
  // Per-call opt-out does not drop retry correlation on a metrics-enabled
  // client.
  EXPECT_STATUS_OK(
      enabled_client->ListBuckets(context, call_disabled, request));
  storage::internal::ListBucketsRequest override_request("test-project");
  override_request.set_option(storage::UserProject("req-proj"));
  EXPECT_STATUS_OK(enabled_client->ListBuckets(
      context, Options(call_disabled).set<UserProjectOption>("opt-proj"),
      override_request));
  EXPECT_STATUS_OK(enabled_client->MoveObject(
      context, call_disabled,
      storage::internal::MoveObjectRequest("test-bucket", "src", "dst")));
  EXPECT_STATUS_OK(enabled_client->ReadObject(
      context, call_enabled,
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object")));
  EXPECT_STATUS_OK(enabled_client->ReadObject(
      context,
      Options(call_enabled)
          .set<GrpcAttemptIdempotencyTokenOption>("caller-token"),
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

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

#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/grpc/stub.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/options.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <cstdint>
#include <initializer_list>
#include <type_traits>
#include <utility>

// Must be included last.
#include "google/cloud/ports_def.inc"

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

namespace v2 = ::google::storage::v2;
using ::google::cloud::storage::BucketAccessControl;
using ::google::cloud::storage::BucketAccessControlPatchBuilder;
using ::google::cloud::storage::Fields;
using ::google::cloud::storage::Generation;
using ::google::cloud::storage::ObjectAccessControl;
using ::google::cloud::storage::ObjectAccessControlPatchBuilder;
using ::google::cloud::storage::QuotaUser;
using ::google::cloud::storage::UserProject;
using ::google::cloud::storage::internal::PatchBucketAclRequest;
using ::google::cloud::storage::internal::PatchDefaultObjectAclRequest;
using ::google::cloud::storage::internal::PatchObjectAclRequest;
using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::google::protobuf::TextFormat;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::UnorderedElementsAre;

auto constexpr kBucketProtoText = R"pb(
  name: "projects/_/buckets/test-bucket-id"
  bucket_id: "test-bucket-id"
  project: "projects/123456"
  metageneration: 1234567
  location: "test-location"
  location_type: "REGIONAL"
  storage_class: "test-storage-class"
  rpo: "test-rpo"
  acl: { role: "test-role1" entity: "test-entity1" entity_alt: "test-alt1" }
  acl: { role: "test-role2" entity: "test-entity2" entity_alt: "test-alt2" }
  default_object_acl: {
    role: "test-role3"
    entity: "test-entity3"
    entity_alt: "test-alt3"
  }
  default_object_acl: {
    role: "test-role4"
    entity: "test-entity4"
    entity_alt: "test-alt4"
  }
  lifecycle {
    rule {
      action { type: "Delete" }
      condition {
        age_days: 90
        is_live: false
        matches_storage_class: "NEARLINE"
      }
    }
    rule {
      action { type: "SetStorageClass" storage_class: "NEARLINE" }
      condition { age_days: 7 is_live: true matches_storage_class: "STANDARD" }
    }
  }
  create_time: { seconds: 1565194924 nanos: 123456000 }
  cors: {
    origin: "test-origin-0"
    origin: "test-origin-1"
    method: "GET"
    method: "PUT"
    response_header: "test-header-0"
    response_header: "test-header-1"
    max_age_seconds: 1800
  }
  cors: {
    origin: "test-origin-2"
    origin: "test-origin-3"
    method: "POST"
    response_header: "test-header-3"
    max_age_seconds: 3600
  }
  update_time: { seconds: 1565194925 nanos: 123456000 }
  default_event_based_hold: true
  labels: { key: "test-key-1" value: "test-value-1" }
  labels: { key: "test-key-2" value: "test-value-2" }
  website { main_page_suffix: "index.html" not_found_page: "404.html" }
  versioning { enabled: true }
  logging {
    log_bucket: "test-log-bucket"
    log_object_prefix: "test-log-object-prefix"
  }
  owner { entity: "test-entity" entity_id: "test-entity-id" }
  encryption { default_kms_key: "test-default-kms-key-name" }
  billing { requester_pays: true }
  retention_policy {
    effective_time { seconds: 1565194926 nanos: 123456000 }
    is_locked: true
    retention_duration { seconds: 86400 }
  }
  iam_config {
    uniform_bucket_level_access {
      enabled: true
      lock_time { seconds: 1565194927 nanos: 123456000 }
    }
    public_access_prevention: "inherited"
  }
)pb";

auto constexpr kObjectProtoText = R"pb(
  name: "test-object-id"
  bucket: "test-bucket-id"
  acl: { role: "test-role1" entity: "test-entity1" entity_alt: "test-alt1" }
  acl: { role: "test-role2" entity: "test-entity2" entity_alt: "test-alt2" }
  content_encoding: "test-content-encoding"
  content_disposition: "test-content-disposition"
  cache_control: "test-cache-control"
  content_language: "test-content-language"
  metageneration: 42
  delete_time: { seconds: 1565194924 nanos: 123456789 }
  content_type: "test-content-type"
  size: 123456
  create_time: { seconds: 1565194924 nanos: 234567890 }
  # These magic numbers can be obtained using `gcloud storage hash` and then
  # transforming the output from base64 to binary using tools like xxd(1).
  checksums {
    crc32c: 576848900
    md5_hash: "\x9e\x10\x7d\x9d\x37\x2b\xb6\x82\x6b\xd8\x1d\x35\x42\xa4\x19\xd6"
  }
  component_count: 7
  update_time: { seconds: 1565194924 nanos: 345678901 }
  storage_class: "test-storage-class"
  kms_key: "test-kms-key-name"
  update_storage_class_time: { seconds: 1565194924 nanos: 456789012 }
  temporary_hold: true
  retention_expire_time: { seconds: 1565194924 nanos: 567890123 }
  metadata: { key: "test-key-1" value: "test-value-1" }
  metadata: { key: "test-key-2" value: "test-value-2" }
  event_based_hold: true
  generation: 2345
  owner: { entity: "test-entity" entity_id: "test-entity-id" }
  customer_encryption: {
    encryption_algorithm: "test-encryption-algorithm"
    key_sha256_bytes: "01234567"
  }
)pb";

auto constexpr kIdempotencyTokenHeader = "x-goog-gcs-idempotency-token";

google::cloud::Options TestOptions();
rest_internal::RestContext TestContext();
std::shared_ptr<GrpcStub> CreateTestClient(
    std::shared_ptr<storage_internal::StorageStub> stub);

template <typename Request>
using PatchAclResponse =
    std::conditional_t<std::is_same_v<Request, PatchBucketAclRequest>,
                       StatusOr<BucketAccessControl>,
                       StatusOr<ObjectAccessControl>>;

template <typename Request>
PatchAclResponse<Request> RunPatchAcl(std::shared_ptr<MockStorageStub> mock,
                                      Options const& options,
                                      Request const& req) {
  std::shared_ptr<GrpcStub> client = CreateTestClient(std::move(mock));
  rest_internal::RestContext context = TestContext();
  if constexpr (std::is_same_v<Request, PatchBucketAclRequest>) {
    return client->PatchBucketAcl(context, options, req);
  } else if constexpr (std::is_same_v<Request, PatchObjectAclRequest>) {
    return client->PatchObjectAcl(context, options, req);
  } else {
    return client->PatchDefaultObjectAcl(context, options, req);
  }
}

template <typename Request, typename... Args>
Request MakePatchAclRequest(char const* entity, Args&&... args) {
  if constexpr (std::is_same_v<Request, PatchObjectAclRequest>) {
    return Request("test-bucket-id", "test-object-id", entity,
                   std::forward<Args>(args)...);
  } else {
    return Request("test-bucket-id", entity, std::forward<Args>(args)...);
  }
}

template <typename AccessControl>
AccessControl MakeAclEntry(std::string const& entity, std::string const& role) {
  AccessControl entry;
  entry.set_entity(entity);
  entry.set_role(role);
  return entry;
}

template <typename AccessControl>
void CheckEmptyRoleAclUpdate(
    google::protobuf::RepeatedPtrField<AccessControl> const& actual,
    char const* entity1, char const* entity2, char const* role2,
    google::protobuf::RepeatedPtrField<AccessControl>* response_acl) {
  EXPECT_THAT(actual,
              UnorderedElementsAre(
                  IsProtoEqual(MakeAclEntry<AccessControl>(entity1, "")),
                  IsProtoEqual(MakeAclEntry<AccessControl>(entity2, role2))));
  for (AccessControl& a : *response_acl) {
    if (a.entity() == entity1) a.set_role("");
  }
}

class GrpcClientAclTest : public ::testing::Test {
 protected:
  std::multimap<std::string, std::string> GetMetadata(
      grpc::ClientContext& context) {
    return validate_metadata_fixture_.GetMetadata(context);
  }

  void ExpectStrippedFieldMasks(grpc::ClientContext& context,
                                Options const& options) {
    EXPECT_FALSE(options.has<FieldMaskOption>());
    EXPECT_EQ(options.get<UserProjectOption>(), "test-user-project");
    EXPECT_THAT(
        GetMetadata(context),
        UnorderedElementsAre(Pair(kIdempotencyTokenHeader, "test-token-1234"),
                             Pair("x-goog-quota-user", "test-quota-user")));
  }

  void ExpectGetBucket(MockStorageStub& mock, bool check_stripped_fields) {
    EXPECT_CALL(mock, GetBucket)
        .WillOnce([this, check_stripped_fields](
                      grpc::ClientContext& ctx, Options const& opts,
                      v2::GetBucketRequest const& request) {
          if (check_stripped_fields) ExpectStrippedFieldMasks(ctx, opts);
          EXPECT_TRUE(request.has_read_mask());
          EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
          v2::Bucket response;
          EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
          return response;
        });
  }

  void ExpectGetObject(MockStorageStub& mock, bool check_stripped_fields,
                       std::int64_t expected_generation) {
    EXPECT_CALL(mock, GetObject)
        .WillOnce([this, check_stripped_fields, expected_generation](
                      grpc::ClientContext& ctx, Options const& opts,
                      v2::GetObjectRequest const& request) {
          if (check_stripped_fields) ExpectStrippedFieldMasks(ctx, opts);
          EXPECT_EQ(request.generation(), expected_generation);
          EXPECT_TRUE(request.has_read_mask());
          EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
          v2::Object response;
          EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
          return response;
        });
  }

  template <typename Request>
  void ExpectDeleteRoleFails(Request const& req) {
    auto mock = std::make_shared<MockStorageStub>();
    if constexpr (std::is_same_v<Request, PatchObjectAclRequest>) {
      EXPECT_CALL(*mock, GetObject).Times(0);
      EXPECT_CALL(*mock, UpdateObject).Times(0);
    } else {
      EXPECT_CALL(*mock, GetBucket).Times(0);
      EXPECT_CALL(*mock, UpdateBucket).Times(0);
    }
    EXPECT_THAT(RunPatchAcl(std::move(mock), TestOptions(), req),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("cannot remove 'role'")));
  }

  template <typename Request>
  void ExpectPatchAclReadOnly(Options const& options,
                              bool check_stripped_fields,
                              char const* expected_entity,
                              char const* expected_role,
                              std::initializer_list<Request> requests) {
    for (Request const& req : requests) {
      auto mock = std::make_shared<MockStorageStub>();
      if constexpr (std::is_same_v<Request, PatchObjectAclRequest>) {
        ExpectGetObject(*mock, check_stripped_fields,
                        req.template GetOption<Generation>().value_or(0));
        EXPECT_CALL(*mock, UpdateObject).Times(0);
      } else {
        ExpectGetBucket(*mock, check_stripped_fields);
        EXPECT_CALL(*mock, UpdateBucket).Times(0);
      }
      PatchAclResponse<Request> response =
          RunPatchAcl(std::move(mock), options, req);
      if (expected_role == nullptr) {
        EXPECT_THAT(response, StatusIs(StatusCode::kNotFound,
                                       HasSubstr(expected_entity)));
        continue;
      }
      ASSERT_STATUS_OK(response);
      EXPECT_EQ(response->entity(), expected_entity);
      EXPECT_EQ(response->role(), expected_role);
    }
  }

  template <typename Request, typename Patch, typename Acl>
  void ExpectWithoutRoleCases(char const* entity, char const* alt,
                              char const* role) {
    ExpectPatchAclReadOnly<Request>(
        TestOptions(), false, entity, role,
        {MakePatchAclRequest<Request>(entity, Patch{}),
         MakePatchAclRequest<Request>(alt, Patch{}),
         MakePatchAclRequest<Request>(entity, Patch().set_entity(entity)),
         MakePatchAclRequest<Request>(
             entity, MakeAclEntry<Acl>(entity, role),
             MakeAclEntry<Acl>("other-entity", role))});
  }

  template <typename Request, typename Patch>
  void ExpectMissingEntityWithoutRoleFails() {
    ExpectPatchAclReadOnly<Request>(
        TestOptions(), false, "missing-entity", nullptr,
        {MakePatchAclRequest<Request>("missing-entity",
                                      Patch().set_entity("missing-entity")),
         MakePatchAclRequest<Request>("missing-entity", Patch{})});
  }

  template <typename Request>
  void ExpectEmptyRoleUpdate(char const* entity, Request const& req) {
    auto mock = std::make_shared<MockStorageStub>();
    if constexpr (std::is_same_v<Request, PatchObjectAclRequest>) {
      ExpectGetObject(*mock, false, 0);
      EXPECT_CALL(*mock, UpdateObject)
          .WillOnce([](grpc::ClientContext&, Options const&,
                       v2::UpdateObjectRequest const& ureq) {
            v2::Object resp;
            EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &resp));
            EXPECT_EQ(ureq.object().bucket(),
                      "projects/_/buckets/test-bucket-id");
            EXPECT_EQ(ureq.object().name(), "test-object-id");
            EXPECT_THAT(ureq.update_mask().paths(), ElementsAre("acl"));
            CheckEmptyRoleAclUpdate(ureq.object().acl(), "test-entity1",
                                    "test-entity2", "test-role2",
                                    resp.mutable_acl());
            return resp;
          });
    } else {
      ExpectGetBucket(*mock, false);
      EXPECT_CALL(*mock, UpdateBucket)
          .WillOnce([](grpc::ClientContext&, Options const&,
                       v2::UpdateBucketRequest const& ureq) {
            bool constexpr kIsDefault =
                std::is_same_v<Request, PatchDefaultObjectAclRequest>;
            v2::Bucket resp;
            EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &resp));
            EXPECT_EQ(ureq.bucket().name(),
                      "projects/_/buckets/test-bucket-id");
            EXPECT_EQ(ureq.if_metageneration_match(), resp.metageneration());
            if constexpr (kIsDefault) {
              EXPECT_THAT(ureq.update_mask().paths(),
                          ElementsAre("default_object_acl"));
              CheckEmptyRoleAclUpdate(ureq.bucket().default_object_acl(),
                                      "test-entity3", "test-entity4",
                                      "test-role4",
                                      resp.mutable_default_object_acl());
            } else {
              EXPECT_THAT(ureq.update_mask().paths(), ElementsAre("acl"));
              CheckEmptyRoleAclUpdate(ureq.bucket().acl(), "test-entity1",
                                      "test-entity2", "test-role2",
                                      resp.mutable_acl());
            }
            resp.set_metageneration(resp.metageneration() + 1);
            return resp;
          });
    }
    PatchAclResponse<Request> response =
        RunPatchAcl(std::move(mock), TestOptions(), req);
    ASSERT_STATUS_OK(response);
    EXPECT_EQ(response->entity(), entity);
    EXPECT_EQ(response->role(), "");
  }

 private:
  ValidateMetadataFixture validate_metadata_fixture_;
};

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

std::shared_ptr<GrpcStub> CreateTestClient(
    std::shared_ptr<storage_internal::StorageStub> stub) {
  std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub> unused;
  return std::make_unique<GrpcStub>(std::move(stub), /*iam=*/unused,
                                    TestOptions());
}

TEST_F(GrpcClientAclTest, ListBucketAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->ListBucketAcl(
      context, options,
      storage::internal::ListBucketAclRequest("test-bucket-name")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, ListBucketAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->ListBucketAcl(
      context, options,
      storage::internal::ListBucketAclRequest("test-bucket-id"));
  ASSERT_STATUS_OK(response);
  auto make_matcher = [](std::string const& role, std::string const& entity) {
    auto get_role = [](BucketAccessControl const& acl) { return acl.role(); };
    auto get_entity = [](BucketAccessControl const& acl) {
      return acl.entity();
    };
    auto get_bucket = [](BucketAccessControl const& acl) {
      return acl.bucket();
    };
    return AllOf(ResultOf(get_role, role), ResultOf(get_entity, entity),
                 ResultOf(get_bucket, "test-bucket-id"));
  };
  EXPECT_THAT(response->items,
              UnorderedElementsAre(make_matcher("test-role1", "test-entity1"),
                                   make_matcher("test-role2", "test-entity2")));
}

TEST_F(GrpcClientAclTest, GetBucketAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->GetBucketAcl(
      context, options,
      storage::internal::GetBucketAclRequest("test-bucket-id", "test-entity1"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "test-role1");
  EXPECT_EQ(response->bucket(), "test-bucket-id");

  response = client->GetBucketAcl(
      context, options,
      storage::internal::GetBucketAclRequest("test-bucket-id", "test-alt1"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "test-role1");
  EXPECT_EQ(response->bucket(), "test-bucket-id");
}

TEST_F(GrpcClientAclTest, GetBucketAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->GetBucketAcl(
      context, options,
      storage::internal::GetBucketAclRequest("test-bucket-name", "test-entity1")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, GetBucketAclNotFound) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->GetBucketAcl(context, options,
                                       storage::internal::GetBucketAclRequest(
                                           "test-bucket-id", "test-not-found"));
  EXPECT_THAT(response, StatusIs(StatusCode::kNotFound));
}

TEST_F(GrpcClientAclTest, CreateBucketAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));

        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        auto expected = v2::BucketAccessControl();
        expected.set_entity("test-new-entity");
        expected.set_role("test-new-role");
        EXPECT_THAT(request.bucket().acl(), Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));

        *response.mutable_acl() = request.bucket().acl();
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->CreateBucketAcl(
      context, options,
      storage::internal::CreateBucketAclRequest(
          "test-bucket-id", "test-new-entity", "test-new-role"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-new-entity");
}

TEST_F(GrpcClientAclTest, CreateBucketAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Field()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->CreateBucketAcl(
      context, options,
      storage::internal::CreateBucketAclRequest("test-bucket-name",
                                                "test-entity1", "test-role1")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, CreateBucketAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        auto expected = v2::BucketAccessControl();
        expected.set_entity("test-new-entity");
        expected.set_role("test-new-role");
        EXPECT_THAT(request.bucket().acl(), Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->CreateBucketAcl(
      context, options,
      storage::internal::CreateBucketAclRequest(
          "test-bucket-id", "test-new-entity", "test-new-role"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, DeleteBucketAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         v2::UpdateBucketRequest const& request) {
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));

        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        *response.mutable_acl() = request.bucket().acl();
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response =
      client->DeleteBucketAcl(context, options,
                              storage::internal::DeleteBucketAclRequest(
                                  "test-bucket-id", "test-entity1"));
  EXPECT_STATUS_OK(response);

  response = client->DeleteBucketAcl(
      context, options,
      storage::internal::DeleteBucketAclRequest("test-bucket-id", "test-alt1"));
  EXPECT_STATUS_OK(response);
}

TEST_F(GrpcClientAclTest, DeleteBucketAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Field()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteBucketAcl(
      context, options,
      storage::internal::DeleteBucketAclRequest("test-bucket-name",
                                                "test-entity1")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, DeleteBucketAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        auto expected = v2::BucketAccessControl();
        expected.set_entity("test-entity2");
        expected.set_role("test-role2");
        EXPECT_THAT(request.bucket().acl(),
                    ElementsAre(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response =
      client->DeleteBucketAcl(context, options,
                              storage::internal::DeleteBucketAclRequest(
                                  "test-bucket-id", "test-entity1"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, DeleteBucketAclNotFound) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket).Times(0);

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response =
      client->DeleteBucketAcl(context, options,
                              storage::internal::DeleteBucketAclRequest(
                                  "test-bucket-id", "test-not-found"));
  EXPECT_THAT(response, StatusIs(StatusCode::kNotFound));
}

TEST_F(GrpcClientAclTest, UpdateBucketSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         v2::UpdateBucketRequest const& request) {
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        for (auto& a : *response.mutable_acl()) {
          if (a.entity() == "test-entity1") a.set_role("updated-role");
        }
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateBucketAcl(
      context, options,
      storage::internal::UpdateBucketAclRequest(
          "test-bucket-id", "test-entity1", "updated-role"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");

  response = client->UpdateBucketAcl(
      context, options,
      storage::internal::UpdateBucketAclRequest("test-bucket-id", "test-alt1",
                                                "updated-role"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");
}

TEST_F(GrpcClientAclTest, UpdateBucketAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Field()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateBucketAcl(
      context, options,
      storage::internal::UpdateBucketAclRequest("test-bucket-name",
                                                "test-entity1", "updated-role")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, UpdateBucketAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        auto expected = v2::BucketAccessControl();
        expected.set_entity("test-entity1");
        expected.set_role("updated-role");
        EXPECT_THAT(request.bucket().acl(), Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateBucketAcl(
      context, options,
      storage::internal::UpdateBucketAclRequest(
          "test-bucket-id", "test-entity1", "updated-role"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, PatchBucketAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         v2::UpdateBucketRequest const& request) {
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        for (auto& a : *response.mutable_acl()) {
          if (a.entity() == "test-entity1") a.set_role("updated-role");
        }
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchBucketAcl(
      context, options,
      storage::internal::PatchBucketAclRequest(
          "test-bucket-id", "test-entity1",
          BucketAccessControlPatchBuilder().set_role("updated-role")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");

  response = client->PatchBucketAcl(
      context, options,
      storage::internal::PatchBucketAclRequest(
          "test-bucket-id", "test-alt1",
          BucketAccessControlPatchBuilder().set_role("updated-role")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");
}

TEST_F(GrpcClientAclTest, PatchBucketAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchBucketAcl(
      context, options,
      storage::internal::PatchBucketAclRequest(
          "test-bucket-name", "test-entity1",
          BucketAccessControlPatchBuilder().set_role("updated-role"))
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, PatchBucketAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        auto expected = v2::BucketAccessControl();
        expected.set_entity("test-entity1");
        expected.set_role("updated-role");
        EXPECT_THAT(request.bucket().acl(), Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchBucketAcl(
      context, options,
      storage::internal::PatchBucketAclRequest(
          "test-bucket-id", "test-entity1",
          BucketAccessControlPatchBuilder().set_role("updated-role")));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, PatchBucketAclIgnoresFieldsOnUpdate) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const& options,
                       v2::GetBucketRequest const& request) {
        EXPECT_FALSE(options.has<FieldMaskOption>());
        EXPECT_EQ(options.get<UserProjectOption>(), "test-user-project");
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(context);
        EXPECT_THAT(metadata, UnorderedElementsAre(Pair("x-goog-quota-user",
                                                        "test-quota-user")));
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const& options,
                       v2::UpdateBucketRequest const& request) {
        EXPECT_FALSE(options.has<FieldMaskOption>());
        EXPECT_EQ(options.get<UserProjectOption>(), "test-user-project");
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(context);
        EXPECT_THAT(metadata, UnorderedElementsAre(Pair("x-goog-quota-user",
                                                        "test-quota-user")));
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), 1234567);
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        v2::BucketAccessControl expected1;
        expected1.set_entity("test-entity1");
        expected1.set_role("updated-role");
        v2::BucketAccessControl expected2;
        expected2.set_entity("test-entity2");
        expected2.set_role("test-role2");
        EXPECT_THAT(request.bucket().acl(),
                    UnorderedElementsAre(IsProtoEqual(expected1),
                                         IsProtoEqual(expected2)));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        *response.mutable_acl() = request.bucket().acl();
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  rest_internal::RestContext context = TestContext();
  Options const options = TestOptions()
                              .set<FieldMaskOption>("metageneration")
                              .set<UserProjectOption>("test-user-project");
  StatusOr<BucketAccessControl> response = client->PatchBucketAcl(
      context, options,
      storage::internal::PatchBucketAclRequest(
          "test-bucket-id", "test-entity1",
          BucketAccessControlPatchBuilder().set_role("updated-role"))
          .set_multiple_options(Fields("metageneration"),
                                QuotaUser("test-quota-user")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "test-bucket-id");
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");
}

TEST_F(GrpcClientAclTest, PatchBucketAclWithoutRolePreservesExistingRole) {
  ExpectWithoutRoleCases<PatchBucketAclRequest, BucketAccessControlPatchBuilder,
                         BucketAccessControl>("test-entity1", "test-alt1",
                                              "test-role1");
}

TEST_F(GrpcClientAclTest, PatchBucketAclEmptyRoleUpdatesAcl) {
  ExpectEmptyRoleUpdate(
      "test-entity1",
      PatchBucketAclRequest("test-bucket-id", "test-entity1",
                            BucketAccessControlPatchBuilder().set_role("")));
}

TEST_F(GrpcClientAclTest, PatchBucketAclMissingEntityWithoutRoleFails) {
  ExpectMissingEntityWithoutRoleFails<PatchBucketAclRequest,
                                      BucketAccessControlPatchBuilder>();
}

TEST_F(GrpcClientAclTest, PatchBucketAclDeleteRoleFails) {
  ExpectDeleteRoleFails(
      PatchBucketAclRequest("test-bucket-id", "test-entity1",
                            BucketAccessControlPatchBuilder().delete_role()));
}

TEST_F(GrpcClientAclTest, ListObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket-name");
        EXPECT_THAT(request.object(), "test-object-id");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->ListObjectAcl(
      context, options,
      storage::internal::ListObjectAclRequest("test-bucket-name",
                                              "test-object-id")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, ListObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response =
      client->ListObjectAcl(context, options,
                            storage::internal::ListObjectAclRequest(
                                "test-bucket-id", "test-object-id"));
  ASSERT_STATUS_OK(response);
  auto make_matcher = [](std::string const& role, std::string const& entity) {
    auto get_role = [](ObjectAccessControl const& acl) { return acl.role(); };
    auto get_entity = [](ObjectAccessControl const& acl) {
      return acl.entity();
    };
    auto get_bucket = [](ObjectAccessControl const& acl) {
      return acl.bucket();
    };
    auto get_object = [](ObjectAccessControl const& acl) {
      return acl.object();
    };
    return AllOf(ResultOf(get_role, role), ResultOf(get_entity, entity),
                 ResultOf(get_bucket, "test-bucket-id"),
                 ResultOf(get_object, "test-object-id"));
  };
  EXPECT_THAT(response->items,
              UnorderedElementsAre(make_matcher("test-role1", "test-entity1"),
                                   make_matcher("test-role2", "test-entity2")));
}

TEST_F(GrpcClientAclTest, GetObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->GetObjectAcl(
      context, options,
      storage::internal::GetObjectAclRequest("test-bucket-id", "test-object-id",
                                             "test-entity1"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "test-role1");
  EXPECT_EQ(response->object(), "test-object-id");

  response = client->GetObjectAcl(
      context, options,
      storage::internal::GetObjectAclRequest("test-bucket-id", "test-object-id",
                                             "test-alt1"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "test-role1");
  EXPECT_EQ(response->object(), "test-object-id");
}

TEST_F(GrpcClientAclTest, GetObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket-id");
        EXPECT_THAT(request.object(), "test-object-id");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->GetObjectAcl(
      context, options,
      storage::internal::GetObjectAclRequest("test-bucket-id", "test-object-id",
                                             "test-entity1")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, GetObjectAclNotFound) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->GetObjectAcl(
      context, options,
      storage::internal::GetObjectAclRequest("test-bucket-id", "test-object-id",
                                             "test-not-found"));
  EXPECT_THAT(response, StatusIs(StatusCode::kNotFound));
}

TEST_F(GrpcClientAclTest, CreateObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateObjectRequest const& request) {
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));

        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-new-entity");
        expected.set_role("test-new-role");
        EXPECT_THAT(request.object().acl(), Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));

        *response.mutable_acl() = request.object().acl();
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response =
      client->CreateObjectAcl(context, options,
                              storage::internal::CreateObjectAclRequest(
                                  "test-bucket-id", "test-object-id",
                                  "test-new-entity", "test-new-role"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-new-entity");
}

TEST_F(GrpcClientAclTest, CreateObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket-name");
        EXPECT_THAT(request.object(), "test-object-id");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->CreateObjectAcl(
      context, options,
      storage::internal::CreateObjectAclRequest(
          "test-bucket-name", "test-object-id", "test-entity1", "test-role1")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, CreateObjectAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateObjectRequest const& request) {
        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-new-entity");
        expected.set_role("test-new-role");
        EXPECT_THAT(request.object().acl(), Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response =
      client->CreateObjectAcl(context, options,
                              storage::internal::CreateObjectAclRequest(
                                  "test-bucket-id", "test-object-id",
                                  "test-new-entity", "test-new-role"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, CreateObjectAclIgnoresFieldsOnUpdate) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& context, Options const& options,
                       v2::GetObjectRequest const& request) {
        EXPECT_FALSE(options.has<FieldMaskOption>());
        EXPECT_EQ(options.get<UserProjectOption>(), "test-user-project");
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(context);
        EXPECT_THAT(metadata, UnorderedElementsAre(Pair("x-goog-quota-user",
                                                        "test-quota-user")));
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        EXPECT_EQ(request.generation(), 2345);
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce([this](grpc::ClientContext& context, Options const& options,
                       v2::UpdateObjectRequest const& request) {
        EXPECT_FALSE(options.has<FieldMaskOption>());
        EXPECT_EQ(options.get<UserProjectOption>(), "test-user-project");
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(context);
        EXPECT_THAT(metadata, UnorderedElementsAre(Pair("x-goog-quota-user",
                                                        "test-quota-user")));
        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        EXPECT_EQ(request.object().generation(), 2345);
        EXPECT_EQ(request.if_metageneration_match(), 42);
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        v2::ObjectAccessControl expected1;
        expected1.set_entity("test-entity1");
        expected1.set_role("test-role1");
        v2::ObjectAccessControl expected2;
        expected2.set_entity("test-entity2");
        expected2.set_role("test-role2");
        v2::ObjectAccessControl expected_new;
        expected_new.set_entity("test-new-entity");
        expected_new.set_role("test-new-role");
        EXPECT_THAT(request.object().acl(),
                    UnorderedElementsAre(IsProtoEqual(expected1),
                                         IsProtoEqual(expected2),
                                         IsProtoEqual(expected_new)));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        *response.mutable_acl() = request.object().acl();
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  rest_internal::RestContext context = TestContext();
  Options const options = TestOptions()
                              .set<FieldMaskOption>("metageneration")
                              .set<UserProjectOption>("test-user-project");
  StatusOr<ObjectAccessControl> response = client->CreateObjectAcl(
      context, options,
      storage::internal::CreateObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-new-entity",
          "test-new-role")
          .set_multiple_options(storage::Generation(2345),
                                Fields("metageneration"),
                                QuotaUser("test-quota-user")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "test-bucket-id");
  EXPECT_EQ(response->object(), "test-object-id");
  EXPECT_EQ(response->entity(), "test-new-entity");
  EXPECT_EQ(response->role(), "test-new-role");
}

TEST_F(GrpcClientAclTest, DeleteObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::UpdateObjectRequest const& request) {
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        *response.mutable_acl() = request.object().acl();
        response.set_metageneration(response.metageneration());
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteObjectAcl(
      context, options,
      storage::internal::DeleteObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1"));
  EXPECT_STATUS_OK(response);

  response = client->DeleteObjectAcl(
      context, options,
      storage::internal::DeleteObjectAclRequest("test-bucket-id",
                                                "test-object-id", "test-alt2"));
  EXPECT_STATUS_OK(response);
}

TEST_F(GrpcClientAclTest, DeleteObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket-id");
        EXPECT_THAT(request.object(), "test-object-id");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteObjectAcl(
      context, options,
      storage::internal::DeleteObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, DeleteObjectAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateObjectRequest const& request) {
        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-entity2");
        expected.set_role("test-role2");
        EXPECT_THAT(request.object().acl(),
                    ElementsAre(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteObjectAcl(
      context, options,
      storage::internal::DeleteObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, DeleteObjectAclNotFound) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject).Times(0);

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteObjectAcl(
      context, options,
      storage::internal::DeleteObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-not-found"));
  EXPECT_THAT(response, StatusIs(StatusCode::kNotFound));
}

TEST_F(GrpcClientAclTest, UpdateObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::UpdateObjectRequest const& request) {
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        for (auto& a : *response.mutable_acl()) {
          if (a.entity() == "test-entity1") a.set_role("updated-role");
        }
        response.set_metageneration(response.metageneration());
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateObjectAcl(
      context, options,
      storage::internal::UpdateObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1", "updated-role"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");

  response = client->UpdateObjectAcl(
      context, options,
      storage::internal::UpdateObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-alt1", "updated-role"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");
}

TEST_F(GrpcClientAclTest, UpdateObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket-id");
        EXPECT_THAT(request.object(), "test-object-id");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateObjectAcl(
      context, options,
      storage::internal::UpdateObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1", "updated-role")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, UpdateObjectAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateObjectRequest const& request) {
        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-entity1");
        expected.set_role("updated-role");
        EXPECT_THAT(request.object().acl(), Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateObjectAcl(
      context, options,
      storage::internal::UpdateObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1", "updated-role"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, PatchObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::UpdateObjectRequest const& request) {
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        for (auto& a : *response.mutable_acl()) {
          if (a.entity() == "test-entity1") a.set_role("updated-role");
        }
        response.set_metageneration(response.metageneration());
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchObjectAcl(
      context, options,
      storage::internal::PatchObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1",
          ObjectAccessControlPatchBuilder().set_role("updated-role")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");

  response = client->PatchObjectAcl(
      context, options,
      storage::internal::PatchObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-alt1",
          ObjectAccessControlPatchBuilder().set_role("updated-role")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity1");
  EXPECT_EQ(response->role(), "updated-role");
}

TEST_F(GrpcClientAclTest, PatchObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetObjectRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.bucket(), "projects/_/buckets/test-bucket-id");
        EXPECT_THAT(request.object(), "test-object-id");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchObjectAcl(
      context, options,
      storage::internal::PatchObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1",
          ObjectAccessControlPatchBuilder().set_role("updated-role"))
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, PatchObjectAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetObjectRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Object response;
        EXPECT_TRUE(TextFormat::ParseFromString(kObjectProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateObjectRequest const& request) {
        EXPECT_EQ(request.object().bucket(),
                  "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.object().name(), "test-object-id");
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-entity1");
        expected.set_role("updated-role");
        EXPECT_THAT(request.object().acl(), Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(), ElementsAre("acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchObjectAcl(
      context, options,
      storage::internal::PatchObjectAclRequest(
          "test-bucket-id", "test-object-id", "test-entity1",
          ObjectAccessControlPatchBuilder().set_role("updated-role")));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, PatchObjectAclWithoutRolePreservesExistingRole) {
  ExpectWithoutRoleCases<PatchObjectAclRequest, ObjectAccessControlPatchBuilder,
                         ObjectAccessControl>("test-entity1", "test-alt1",
                                              "test-role1");
}

TEST_F(GrpcClientAclTest, PatchObjectAclEmptyRoleUpdatesAcl) {
  ExpectEmptyRoleUpdate(
      "test-entity1",
      PatchObjectAclRequest("test-bucket-id", "test-object-id", "test-entity1",
                            ObjectAccessControlPatchBuilder().set_role("")));
}

TEST_F(GrpcClientAclTest, PatchObjectAclMissingEntityWithoutRoleFails) {
  ExpectMissingEntityWithoutRoleFails<PatchObjectAclRequest,
                                      ObjectAccessControlPatchBuilder>();
}

TEST_F(GrpcClientAclTest, PatchObjectAclDeleteRoleFails) {
  ExpectDeleteRoleFails(
      PatchObjectAclRequest("test-bucket-id", "test-object-id", "test-entity1",
                            ObjectAccessControlPatchBuilder().delete_role()));
}

TEST_F(GrpcClientAclTest, ListDefaultObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->ListDefaultObjectAcl(
      context, options,
      storage::internal::ListDefaultObjectAclRequest("test-bucket-name")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, ListDefaultObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->ListDefaultObjectAcl(
      context, options,
      storage::internal::ListDefaultObjectAclRequest("test-bucket-id"));
  ASSERT_STATUS_OK(response);
  auto make_matcher = [](std::string const& role, std::string const& entity) {
    auto get_role = [](ObjectAccessControl const& acl) { return acl.role(); };
    auto get_entity = [](ObjectAccessControl const& acl) {
      return acl.entity();
    };
    auto get_bucket = [](ObjectAccessControl const& acl) {
      return acl.bucket();
    };
    return AllOf(ResultOf(get_role, role), ResultOf(get_entity, entity),
                 ResultOf(get_bucket, "test-bucket-id"));
  };
  EXPECT_THAT(response->items,
              UnorderedElementsAre(make_matcher("test-role3", "test-entity3"),
                                   make_matcher("test-role4", "test-entity4")));
}

TEST_F(GrpcClientAclTest, GetDefaultObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response =
      client->GetDefaultObjectAcl(context, options,
                                  storage::internal::GetDefaultObjectAclRequest(
                                      "test-bucket-id", "test-entity3"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity3");
  EXPECT_EQ(response->role(), "test-role3");
  EXPECT_EQ(response->bucket(), "test-bucket-id");

  response =
      client->GetDefaultObjectAcl(context, options,
                                  storage::internal::GetDefaultObjectAclRequest(
                                      "test-bucket-id", "test-alt3"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity3");
  EXPECT_EQ(response->role(), "test-role3");
  EXPECT_EQ(response->bucket(), "test-bucket-id");
}

TEST_F(GrpcClientAclTest, GetDefaultObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair(kIdempotencyTokenHeader, "test-token-1234"),
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-fieldmask", "field1,field2"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->GetDefaultObjectAcl(
      context, options,
      storage::internal::GetDefaultObjectAclRequest("test-bucket-name",
                                                    "test-entity1")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, GetDefaultObjectAclNotFound) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response =
      client->GetDefaultObjectAcl(context, options,
                                  storage::internal::GetDefaultObjectAclRequest(
                                      "test-bucket-id", "test-not-found"));
  EXPECT_THAT(response, StatusIs(StatusCode::kNotFound));
}

TEST_F(GrpcClientAclTest, CreateDefaultObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        *response.mutable_default_object_acl() =
            request.bucket().default_object_acl();
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->CreateDefaultObjectAcl(
      context, options,
      storage::internal::CreateDefaultObjectAclRequest(
          "test-bucket-id", "test-new-entity", "test-new-role"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-new-entity");
  EXPECT_EQ(response->role(), "test-new-role");
}

TEST_F(GrpcClientAclTest, CreateDefaultObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->CreateDefaultObjectAcl(
      context, options,
      storage::internal::CreateDefaultObjectAclRequest(
          "test-bucket-name", "test-entity3", "test-role3")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, CreateDefaultObjectAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-new-entity");
        expected.set_role("test-new-role");
        EXPECT_THAT(request.bucket().default_object_acl(),
                    Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->CreateDefaultObjectAcl(
      context, options,
      storage::internal::CreateDefaultObjectAclRequest(
          "test-bucket-id", "test-new-entity", "test-new-role"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, CreateDefaultObjectAclIgnoresFieldsOnUpdate) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const& options,
                       v2::GetBucketRequest const& request) {
        EXPECT_FALSE(options.has<FieldMaskOption>());
        EXPECT_EQ(options.get<UserProjectOption>(), "test-user-project");
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(context);
        EXPECT_THAT(metadata, UnorderedElementsAre(Pair("x-goog-quota-user",
                                                        "test-quota-user")));
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const& options,
                       v2::UpdateBucketRequest const& request) {
        EXPECT_FALSE(options.has<FieldMaskOption>());
        EXPECT_EQ(options.get<UserProjectOption>(), "test-user-project");
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(context);
        EXPECT_THAT(metadata, UnorderedElementsAre(Pair("x-goog-quota-user",
                                                        "test-quota-user")));
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), 1234567);
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        v2::ObjectAccessControl expected3;
        expected3.set_entity("test-entity3");
        expected3.set_role("test-role3");
        v2::ObjectAccessControl expected4;
        expected4.set_entity("test-entity4");
        expected4.set_role("test-role4");
        v2::ObjectAccessControl expected_new;
        expected_new.set_entity("test-new-entity");
        expected_new.set_role("test-new-role");
        EXPECT_THAT(request.bucket().default_object_acl(),
                    UnorderedElementsAre(IsProtoEqual(expected3),
                                         IsProtoEqual(expected4),
                                         IsProtoEqual(expected_new)));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        *response.mutable_default_object_acl() =
            request.bucket().default_object_acl();
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  rest_internal::RestContext context = TestContext();
  Options const options = TestOptions()
                              .set<FieldMaskOption>("acl,metageneration")
                              .set<UserProjectOption>("test-user-project");
  StatusOr<ObjectAccessControl> response = client->CreateDefaultObjectAcl(
      context, options,
      storage::internal::CreateDefaultObjectAclRequest(
          "test-bucket-id", "test-new-entity", "test-new-role")
          .set_multiple_options(Fields("acl,metageneration"),
                                QuotaUser("test-quota-user")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "test-bucket-id");
  EXPECT_EQ(response->entity(), "test-new-entity");
  EXPECT_EQ(response->role(), "test-new-role");
}

TEST_F(GrpcClientAclTest, DeleteDefaultObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         v2::UpdateBucketRequest const& request) {
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        *response.mutable_default_object_acl() =
            request.bucket().default_object_acl();
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteDefaultObjectAcl(
      context, options,
      storage::internal::DeleteDefaultObjectAclRequest("test-bucket-id",
                                                       "test-entity3"));
  EXPECT_STATUS_OK(response);
  response = client->DeleteDefaultObjectAcl(
      context, options,
      storage::internal::DeleteDefaultObjectAclRequest("test-bucket-id",
                                                       "test-alt3"));
  EXPECT_STATUS_OK(response);
}

TEST_F(GrpcClientAclTest, DeleteDefaultObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteDefaultObjectAcl(
      context, options,
      storage::internal::DeleteDefaultObjectAclRequest("test-bucket-name",
                                                       "test-entity1")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, DeleteDefaultObjectAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-entity4");
        expected.set_role("test-role4");
        EXPECT_THAT(request.bucket().default_object_acl(),
                    ElementsAre(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteDefaultObjectAcl(
      context, options,
      storage::internal::DeleteDefaultObjectAclRequest("test-bucket-id",
                                                       "test-entity3"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, DeleteDefaultObjectAclNotFound) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket).Times(0);

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->DeleteDefaultObjectAcl(
      context, options,
      storage::internal::DeleteDefaultObjectAclRequest("test-bucket-id",
                                                       "test-not-found"));
  EXPECT_THAT(response, StatusIs(StatusCode::kNotFound));
}

TEST_F(GrpcClientAclTest, UpdateDefaultObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         v2::UpdateBucketRequest const& request) {
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        for (auto& a : *response.mutable_default_object_acl()) {
          if (a.entity() == "test-entity3") a.set_role("updated-role");
        }
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateDefaultObjectAcl(
      context, options,
      storage::internal::UpdateDefaultObjectAclRequest(
          "test-bucket-id", "test-entity3", "updated-role"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity3");
  EXPECT_EQ(response->role(), "updated-role");

  response = client->UpdateDefaultObjectAcl(
      context, options,
      storage::internal::UpdateDefaultObjectAclRequest(
          "test-bucket-id", "test-alt3", "updated-role"));
  ASSERT_STATUS_OK(response);
}

TEST_F(GrpcClientAclTest, UpdateDefaultObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateDefaultObjectAcl(
      context, options,
      storage::internal::UpdateDefaultObjectAclRequest(
          "test-bucket-name", "test-entity3", "updated-role")
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, UpdateDefaultObjectAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-entity3");
        expected.set_role("updated-role");
        EXPECT_THAT(request.bucket().default_object_acl(),
                    Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->UpdateDefaultObjectAcl(
      context, options,
      storage::internal::UpdateDefaultObjectAclRequest(
          "test-bucket-id", "test-entity3", "updated-role"));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest, PatchDefaultObjectAclSuccess) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .Times(2)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         v2::UpdateBucketRequest const& request) {
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        EXPECT_EQ(request.if_metageneration_match(), response.metageneration());
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        for (auto& a : *response.mutable_default_object_acl()) {
          if (a.entity() == "test-entity3") a.set_role("updated-role");
        }
        response.set_metageneration(response.metageneration() + 1);
        return response;
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchDefaultObjectAcl(
      context, options,
      storage::internal::PatchDefaultObjectAclRequest(
          "test-bucket-id", "test-entity3",
          ObjectAccessControlPatchBuilder().set_role("updated-role")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity3");
  EXPECT_EQ(response->role(), "updated-role");

  response = client->PatchDefaultObjectAcl(
      context, options,
      storage::internal::PatchDefaultObjectAclRequest(
          "test-bucket-id", "test-alt3",
          ObjectAccessControlPatchBuilder().set_role("updated-role")));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->entity(), "test-entity3");
  EXPECT_EQ(response->role(), "updated-role");
}

TEST_F(GrpcClientAclTest, PatchDefaultObjectAclFailure) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::GetBucketRequest const& request) {
        auto metadata = GetMetadata(context);
        // The `Fields()` option is ignored, as the implementation only works
        // correctly if key fields are present.
        EXPECT_THAT(metadata,
                    UnorderedElementsAre(
                        Pair("x-goog-quota-user", "test-quota-user"),
                        Pair("x-goog-user-project", "test-user-project")));
        EXPECT_THAT(request.name(), "projects/_/buckets/test-bucket-name");
        return PermanentError();
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchDefaultObjectAcl(
      context, options,
      storage::internal::PatchDefaultObjectAclRequest(
          "test-bucket-name", "test-entity3",
          ObjectAccessControlPatchBuilder().set_role("updated-role"))
          .set_multiple_options(Fields("field1,field2"),
                                QuotaUser("test-quota-user"),
                                UserProject("test-user-project")));
  EXPECT_EQ(response.status(), PermanentError());
}

TEST_F(GrpcClientAclTest, PatchDefaultObjectAclPatchFails) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::GetBucketRequest const& request) {
        EXPECT_TRUE(request.has_read_mask());
        EXPECT_THAT(request.read_mask().paths(), ElementsAre("*"));
        v2::Bucket response;
        EXPECT_TRUE(TextFormat::ParseFromString(kBucketProtoText, &response));
        return response;
      });
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::UpdateBucketRequest const& request) {
        EXPECT_EQ(request.bucket().name(), "projects/_/buckets/test-bucket-id");
        auto expected = v2::ObjectAccessControl();
        expected.set_entity("test-entity3");
        expected.set_role("updated-role");
        EXPECT_THAT(request.bucket().default_object_acl(),
                    Contains(IsProtoEqual(expected)));
        EXPECT_THAT(request.update_mask().paths(),
                    ElementsAre("default_object_acl"));
        return Status(StatusCode::kFailedPrecondition, "conflict");
      });

  auto client = CreateTestClient(mock);
  auto context = TestContext();
  auto const options = TestOptions();
  auto response = client->PatchDefaultObjectAcl(
      context, options,
      storage::internal::PatchDefaultObjectAclRequest(
          "test-bucket-id", "test-entity3",
          ObjectAccessControlPatchBuilder().set_role("updated-role")));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST_F(GrpcClientAclTest,
       PatchDefaultObjectAclWithoutRolePreservesExistingRole) {
  ExpectWithoutRoleCases<PatchDefaultObjectAclRequest,
                         ObjectAccessControlPatchBuilder, ObjectAccessControl>(
      "test-entity3", "test-alt3", "test-role3");
}

TEST_F(GrpcClientAclTest, PatchDefaultObjectAclEmptyRoleUpdatesAcl) {
  ExpectEmptyRoleUpdate("test-entity3",
                        PatchDefaultObjectAclRequest(
                            "test-bucket-id", "test-entity3",
                            ObjectAccessControlPatchBuilder().set_role("")));
}

TEST_F(GrpcClientAclTest, PatchDefaultObjectAclMissingEntityWithoutRoleFails) {
  ExpectMissingEntityWithoutRoleFails<PatchDefaultObjectAclRequest,
                                      ObjectAccessControlPatchBuilder>();
}

TEST_F(GrpcClientAclTest, PatchDefaultObjectAclDeleteRoleFails) {
  ExpectDeleteRoleFails(PatchDefaultObjectAclRequest(
      "test-bucket-id", "test-entity3",
      ObjectAccessControlPatchBuilder().delete_role()));
}

TEST_F(GrpcClientAclTest, PatchAclWithoutRoleIgnoresFieldMasks) {
  Options const options = TestOptions()
                              .set<FieldMaskOption>("metageneration")
                              .set<UserProjectOption>("test-user-project");
  for (Options const& o :
       {options, TestOptions().set<UserProjectOption>("test-user-project")}) {
    ExpectPatchAclReadOnly<PatchBucketAclRequest>(
        o, true, "test-entity1", "test-role1",
        {PatchBucketAclRequest("test-bucket-id", "test-entity1",
                               BucketAccessControlPatchBuilder{})
             .set_multiple_options(Fields("role"),
                                   QuotaUser("test-quota-user"))});
  }
  ExpectPatchAclReadOnly<PatchObjectAclRequest>(
      options, true, "test-entity1", "test-role1",
      {PatchObjectAclRequest("test-bucket-id", "test-object-id", "test-entity1",
                             ObjectAccessControlPatchBuilder{})
           .set_multiple_options(Fields("role"), Generation(2345),
                                 QuotaUser("test-quota-user"))});
  ExpectPatchAclReadOnly<PatchDefaultObjectAclRequest>(
      options, true, "test-entity3", "test-role3",
      {PatchDefaultObjectAclRequest("test-bucket-id", "test-entity3",
                                    ObjectAccessControlPatchBuilder{})
           .set_multiple_options(Fields("metageneration"),
                                 QuotaUser("test-quota-user"))});
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

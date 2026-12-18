// Copyright 2021 Google LLC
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

#include "google/cloud/storage/internal/grpc/configure_client_context.h"
#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/object_requests.h"
#include "google/cloud/storage/internal/sign_blob_requests.h"
#include "google/cloud/storage/internal/tracked_features.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <gmock/gmock.h>
#include <optional>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::internal::CreateNullHashFunction;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::testing::_;
using ::testing::Contains;
using ::testing::IsEmpty;
using ::testing::MockFunction;
using ::testing::Not;
using ::testing::Pair;

class GrpcConfigureClientContext : public ::testing::Test {
 protected:
  std::multimap<std::string, std::string> GetMetadata(
      grpc::ClientContext& context) {
    return validate_metadata_fixture_.GetMetadata(context);
  }

 private:
  ValidateMetadataFixture validate_metadata_fixture_;
};

TEST_F(GrpcConfigureClientContext, ApplyRestContextHeadersIdempotencyToken) {
  grpc::ClientContext ctx;
  auto const context = rest_internal::RestContext{}.AddHeader(
      "x-goog-gcs-idempotency-token", "token-123");
  ApplyRestContextHeaders(ctx, context);
  EXPECT_THAT(GetMetadata(ctx),
              Contains(Pair("x-goog-gcs-idempotency-token", "token-123")));
}

TEST_F(GrpcConfigureClientContext, ApplyRestContextHeadersFeatures) {
  grpc::ClientContext ctx;
  auto const context =
      rest_internal::RestContext{}
          .AddHeader("x-goog-gcs-idempotency-token", "token-123")
          .AddHeader(kFeaturesHeader, "AAAAAg==");
  ApplyRestContextHeaders(ctx, context);
  auto metadata = GetMetadata(ctx);
  EXPECT_THAT(metadata,
              Contains(Pair("x-goog-gcs-idempotency-token", "token-123")));
  EXPECT_THAT(metadata, Contains(Pair(kFeaturesHeader, "AAAAAg==")));
}

TEST_F(GrpcConfigureClientContext, ApplyRestContextHeadersNoFeatures) {
  grpc::ClientContext ctx;
  auto const context = rest_internal::RestContext{}.AddHeader(
      "x-goog-gcs-idempotency-token", "token-123");
  ApplyRestContextHeaders(ctx, context);
  EXPECT_THAT(GetMetadata(ctx), Not(Contains(Pair(kFeaturesHeader, _))));
}

// Only the allowlisted headers cross over; anything else on the `RestContext`
// is specific to the REST transport.
TEST_F(GrpcConfigureClientContext, ApplyRestContextHeadersIgnoresOthers) {
  grpc::ClientContext ctx;
  auto const context = rest_internal::RestContext{}
                           .AddHeader("x-goog-gcs-idempotency-token", "t")
                           .AddHeader("x-test-only-rest-header", "v");
  ApplyRestContextHeaders(ctx, context);
  EXPECT_THAT(GetMetadata(ctx),
              Not(Contains(Pair("x-test-only-rest-header", _))));
}

TEST_F(GrpcConfigureClientContext, AddIdempotencyTokenString) {
  grpc::ClientContext ctx;
  AddIdempotencyToken(ctx, "token-123");
  EXPECT_THAT(GetMetadata(ctx),
              Contains(Pair("x-goog-gcs-idempotency-token", "token-123")));
}

TEST_F(GrpcConfigureClientContext, AddFeaturesHeader) {
  grpc::ClientContext ctx;
  AddFeaturesHeader(ctx, FeatureBit(TrackedFeature::kMultistreamInMrd));
  EXPECT_THAT(GetMetadata(ctx), Contains(Pair(kFeaturesHeader, "AAAAAQ==")));
}

// A zero mask means the header is omitted, not sent empty.
TEST_F(GrpcConfigureClientContext, AddFeaturesHeaderZeroMask) {
  grpc::ClientContext ctx;
  AddFeaturesHeader(ctx, 0);
  EXPECT_THAT(GetMetadata(ctx), Not(Contains(Pair(kFeaturesHeader, _))));
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersEmpty) {
  grpc::ClientContext ctx;
  ApplyQueryParameters(
      ctx, Options{},
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object"));
  auto metadata = GetMetadata(ctx);
  EXPECT_THAT(metadata, IsEmpty());
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersWithFields) {
  grpc::ClientContext ctx;
  ApplyQueryParameters(
      ctx, Options{},
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object")
          .set_option(storage::Fields("bucket,name,generation,contentType")));
  auto metadata = GetMetadata(ctx);
  EXPECT_THAT(metadata, Contains(Pair("x-goog-fieldmask",
                                      "bucket,name,generation,contentType")));
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersWithFieldsAndPrefix) {
  grpc::ClientContext ctx;
  ApplyQueryParameters(ctx, Options{},
                       storage::internal::InsertObjectMediaRequest(
                           "test-bucket", "test-object", "content")
                           .set_option(storage::Fields(
                               "resource.bucket,resource.content_type")));
  auto metadata = GetMetadata(ctx);
  EXPECT_THAT(metadata,
              Contains(Pair("x-goog-fieldmask",
                            "resource.bucket,resource.content_type")));
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersQuotaUserAndUserIp) {
  struct {
    storage::internal::ReadObjectRangeRequest request;
    std::string expected;
  } cases[] = {
      {storage::internal::ReadObjectRangeRequest("b", "o").set_option(
           storage::UserIp("1.2.3.4")),
       "1.2.3.4"},
      {storage::internal::ReadObjectRangeRequest("b", "o")
           .set_option(storage::QuotaUser("test-only-quota-user"))
           .set_option(storage::UserIp("1.2.3.4")),
       "test-only-quota-user"},
      {storage::internal::ReadObjectRangeRequest("b", "o").set_option(
           storage::QuotaUser("test-only-quota-user")),
       "test-only-quota-user"},
  };

  for (auto const& test : cases) {
    auto description = [&test] {
      std::ostringstream os;
      os << "Testing with request=" << test.request;
      return std::move(os).str();
    };
    SCOPED_TRACE(description());
    grpc::ClientContext ctx;
    ApplyQueryParameters(ctx, Options{}, test.request);
    auto metadata = GetMetadata(ctx);
    EXPECT_THAT(metadata, Contains(Pair("x-goog-quota-user", test.expected)));
  }
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersGrpcOptions) {
  MockFunction<void(grpc::ClientContext&)> mock;
  EXPECT_CALL(mock, Call);

  auto const options = Options{}.set<google::cloud::internal::GrpcSetupOption>(
      mock.AsStdFunction());

  grpc::ClientContext ctx;
  ApplyQueryParameters(
      ctx, options,
      storage::internal::ReadObjectRangeRequest("test-bucket", "test-object"));
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersUnaryDeadline) {
  std::chrono::seconds const timeout(42);
  Options const options =
      Options{}.set<storage::TransferStallTimeoutOption>(timeout);

  std::chrono::system_clock::time_point const before =
      std::chrono::system_clock::now();
  grpc::ClientContext ctx;
  ApplyQueryParameters(ctx, options,
                       storage::internal::GetObjectMetadataRequest(
                           "test-bucket", "test-object"));
  std::chrono::system_clock::time_point const after =
      std::chrono::system_clock::now();

  EXPECT_GE(ctx.deadline(), before + timeout);
  EXPECT_LE(ctx.deadline(), after + timeout);
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersSignBlobUnaryDeadline) {
  std::chrono::seconds const timeout(15);
  Options const options =
      Options{}.set<storage::TransferStallTimeoutOption>(timeout);

  std::chrono::system_clock::time_point const before =
      std::chrono::system_clock::now();
  grpc::ClientContext ctx;
  ApplyQueryParameters(
      ctx, options,
      storage::internal::SignBlobRequest("test-sa", "dGVzdA==", {}));
  std::chrono::system_clock::time_point const after =
      std::chrono::system_clock::now();

  EXPECT_GE(ctx.deadline(), before + timeout);
  EXPECT_LE(ctx.deadline(), after + timeout);
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersUnaryDeadlineZero) {
  Options const options = Options{}.set<storage::TransferStallTimeoutOption>(
      std::chrono::seconds(0));

  grpc::ClientContext ctx;
  ApplyQueryParameters(ctx, options,
                       storage::internal::GetObjectMetadataRequest(
                           "test-bucket", "test-object"));
  EXPECT_EQ(ctx.deadline(), std::chrono::system_clock::time_point::max());
}

TEST_F(GrpcConfigureClientContext, ApplyQueryParametersUnaryDeadlineNegative) {
  Options const options = Options{}.set<storage::TransferStallTimeoutOption>(
      std::chrono::seconds(-1));

  grpc::ClientContext ctx;
  ApplyQueryParameters(ctx, options,
                       storage::internal::GetObjectMetadataRequest(
                           "test-bucket", "test-object"));
  EXPECT_EQ(ctx.deadline(), std::chrono::system_clock::time_point::max());
}

TEST_F(GrpcConfigureClientContext,
       ApplyQueryParametersUnaryDeadlineRespectsExistingDeadline) {
  std::chrono::system_clock::time_point const existing_deadline =
      std::chrono::system_clock::now() + std::chrono::seconds(5);
  Options const options = Options{}.set<storage::TransferStallTimeoutOption>(
      std::chrono::seconds(120));

  grpc::ClientContext ctx;
  ctx.set_deadline(existing_deadline);
  ApplyQueryParameters(ctx, options,
                       storage::internal::GetObjectMetadataRequest(
                           "test-bucket", "test-object"));
  // gRPC converts system_clock::time_point to gpr_timespec (nanosecond
  // resolution), allow 1ms tolerance for clock conversion.
  EXPECT_LE(std::chrono::abs(ctx.deadline() - existing_deadline),
            std::chrono::milliseconds(1));
}

TEST_F(GrpcConfigureClientContext,
       ApplyQueryParametersUnaryDeadlineOverriddenByGrpcSetupOption) {
  std::chrono::system_clock::time_point const custom_deadline =
      std::chrono::system_clock::now() + std::chrono::seconds(7);
  Options const options =
      Options{}
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(120))
          .set<google::cloud::internal::GrpcSetupOption>(
              [custom_deadline](grpc::ClientContext& c) {
                c.set_deadline(custom_deadline);
              });

  grpc::ClientContext ctx;
  ApplyQueryParameters(ctx, options,
                       storage::internal::GetObjectMetadataRequest(
                           "test-bucket", "test-object"));
  EXPECT_LE(std::chrono::abs(ctx.deadline() - custom_deadline),
            std::chrono::milliseconds(1));
}

TEST_F(GrpcConfigureClientContext,
       ApplyQueryParametersStreamingRequestsExcludeWholeRpcDeadline) {
  Options const options = Options{}.set<storage::TransferStallTimeoutOption>(
      std::chrono::seconds(42));

  {
    grpc::ClientContext ctx;
    ApplyQueryParameters(ctx, options,
                         storage::internal::ReadObjectRangeRequest(
                             "test-bucket", "test-object"));
    EXPECT_EQ(ctx.deadline(), std::chrono::system_clock::time_point::max());
  }
  {
    grpc::ClientContext ctx;
    ApplyQueryParameters(ctx, options,
                         storage::internal::InsertObjectMediaRequest(
                             "test-bucket", "test-object", "content"));
    EXPECT_EQ(ctx.deadline(), std::chrono::system_clock::time_point::max());
  }
  {
    grpc::ClientContext ctx;
    ApplyQueryParameters(ctx, options,
                         storage::internal::UploadChunkRequest(
                             "projects/_/buckets/test-bucket/upload-id", 0, {},
                             CreateNullHashFunction()));
    EXPECT_EQ(ctx.deadline(), std::chrono::system_clock::time_point::max());
  }
}

TEST_F(GrpcConfigureClientContext, ApplyRoutingHeadersInsertObjectMedia) {
  storage::internal::InsertObjectMediaRequest req("test-bucket", "test-object",
                                                  "content");

  grpc::ClientContext context;
  ApplyRoutingHeaders(context, req);
  auto metadata = GetMetadata(context);
  EXPECT_THAT(metadata,
              Contains(Pair("x-goog-request-params",
                            "bucket=projects%2F_%2Fbuckets%2Ftest-bucket")));
}

TEST_F(GrpcConfigureClientContext, ApplyRoutingHeadersInsertObject) {
  auto spec = google::storage::v2::WriteObjectSpec{};
  spec.mutable_resource()->set_bucket("projects/_/buckets/test-bucket");

  grpc::ClientContext context;
  ApplyRoutingHeaders(context, spec);
  auto metadata = GetMetadata(context);
  EXPECT_THAT(metadata,
              Contains(Pair("x-goog-request-params",
                            "bucket=projects%2F_%2Fbuckets%2Ftest-bucket")));
}

TEST_F(GrpcConfigureClientContext,
       ApplyRoutingHeadersInsertObjectWithRoutingToken) {
  auto spec = google::storage::v2::WriteObjectSpec{};
  spec.mutable_resource()->set_bucket("projects/_/buckets/test-bucket");

  grpc::ClientContext context;
  ApplyRoutingHeaders(context, spec, {"test-token"});
  auto metadata = GetMetadata(context);
  EXPECT_THAT(metadata,
              Contains(Pair("x-goog-request-params",
                            "bucket=projects%2F_%2Fbuckets%2Ftest-bucket&"
                            "routing_token=test-token")));
}

TEST_F(GrpcConfigureClientContext, ApplyRoutingHeadersUploadChunkMatchSlash) {
  storage::internal::UploadChunkRequest req(
      "projects/_/buckets/test-bucket/blah/blah", 0, {},
      CreateNullHashFunction());

  grpc::ClientContext context;
  ApplyRoutingHeaders(context, req);
  auto metadata = GetMetadata(context);
  EXPECT_THAT(metadata,
              Contains(Pair("x-goog-request-params",
                            "bucket=projects%2F_%2Fbuckets%2Ftest-bucket")));
}

TEST_F(GrpcConfigureClientContext, ApplyRoutingHeadersUploadChunkNoMatch) {
  storage::internal::UploadChunkRequest req("does-not-match", 0, {},
                                            CreateNullHashFunction());

  grpc::ClientContext context;
  ApplyRoutingHeaders(context, req);
  auto metadata = GetMetadata(context);
  EXPECT_THAT(metadata, Not(Contains(Pair("x-goog-request-params", _))));
}

TEST_F(GrpcConfigureClientContext, ApplyRoutingHeadersUploadId) {
  struct TestCase {
    std::string upload_id;
    std::string expected;
  } const cases[] = {
      {"projects/_/buckets/test-bucket/test-upload-id",
       "bucket=projects%2F_%2Fbuckets%2Ftest-bucket"},
      {"projects/_/buckets/test-bucket/test/upload/id",
       "bucket=projects%2F_%2Fbuckets%2Ftest-bucket"},
  };

  for (auto const& test : cases) {
    SCOPED_TRACE("Testing with " + test.upload_id);
    grpc::ClientContext context;
    ApplyResumableUploadRoutingHeader(context, test.upload_id);
    auto metadata = GetMetadata(context);
    EXPECT_THAT(metadata,
                Contains(Pair("x-goog-request-params", test.expected)));
  }
}

TEST_F(GrpcConfigureClientContext, ApplyRoutingHeadersUploadIdNoMatch) {
  using ::testing::Eq;
  using ::testing::Matcher;

  grpc::ClientContext context;
  ApplyResumableUploadRoutingHeader(context, "not-a-match");
  auto metadata = GetMetadata(context);
  EXPECT_THAT(metadata, Not(Contains(Pair("x-goog-request-params", _))));
}

TEST_F(GrpcConfigureClientContext, ApplyRoutingHeadersAppendObject) {
  auto spec = google::storage::v2::AppendObjectSpec{};
  spec.set_bucket("projects/_/buckets/test-bucket");

  grpc::ClientContext context;
  ApplyRoutingHeaders(context, spec);
  auto metadata = GetMetadata(context);
  EXPECT_THAT(metadata,
              Contains(Pair("x-goog-request-params",
                            "bucket=projects%2F_%2Fbuckets%2Ftest-bucket")));
}

TEST_F(GrpcConfigureClientContext,
       ApplyRoutingHeadersAppendObjectWithRoutingToken) {
  auto spec = google::storage::v2::AppendObjectSpec{};
  spec.set_bucket("projects/_/buckets/test-bucket");

  grpc::ClientContext context;
  ApplyRoutingHeaders(context, spec, {"test-token"});
  auto metadata = GetMetadata(context);
  EXPECT_THAT(metadata,
              Contains(Pair("x-goog-request-params",
                            "bucket=projects%2F_%2Fbuckets%2Ftest-bucket&"
                            "routing_token=test-token")));
}

TEST_F(GrpcConfigureClientContext, WithAttemptIdempotencyTokenFromRestContext) {
  rest_internal::RestContext const with_token =
      rest_internal::RestContext{}.AddHeader("x-goog-gcs-idempotency-token",
                                             "tok-abc");
  rest_internal::RestContext const empty_header;
  rest_internal::RestContext const valueless_header =
      rest_internal::RestContext{}.AddHeader(
          rest_internal::HttpHeader("x-goog-gcs-idempotency-token"));
  rest_internal::RestContext const empty_value =
      rest_internal::RestContext{}.AddHeader("x-goog-gcs-idempotency-token",
                                             "");

  Options const disabled =
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(false);
  std::optional<Options> storage;
  Options const& disabled_ref =
      WithAttemptIdempotencyToken(disabled, with_token, storage);
  EXPECT_EQ(&disabled_ref, &disabled);
  EXPECT_FALSE(storage.has_value());

  Options const enabled =
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(true);
  Options const& missing_ref =
      WithAttemptIdempotencyToken(enabled, empty_header, storage);
  EXPECT_EQ(&missing_ref, &enabled);
  EXPECT_FALSE(storage.has_value());

  Options const& valueless_ref =
      WithAttemptIdempotencyToken(enabled, valueless_header, storage);
  EXPECT_EQ(&valueless_ref, &enabled);
  EXPECT_FALSE(storage.has_value());

  Options const& empty_ref =
      WithAttemptIdempotencyToken(enabled, empty_value, storage);
  EXPECT_EQ(&empty_ref, &enabled);
  EXPECT_FALSE(storage.has_value());

  Options const& populated_ref =
      WithAttemptIdempotencyToken(enabled, with_token, storage);
  ASSERT_TRUE(storage.has_value());
  EXPECT_EQ(&populated_ref, &*storage);
  EXPECT_TRUE(
      populated_ref.get<storage_experimental::EnableOTelMetricsOption>());
  EXPECT_TRUE(populated_ref.has<GrpcAttemptIdempotencyTokenOption>());
  EXPECT_EQ(populated_ref.get<GrpcAttemptIdempotencyTokenOption>(), "tok-abc");
}

TEST_F(GrpcConfigureClientContext, WithAttemptIdempotencyTokenImmutable) {
  google::cloud::internal::ImmutableOptions const null_opts;
  EXPECT_EQ(WithAttemptIdempotencyToken(null_opts, "tok-1"), nullptr);

  google::cloud::internal::ImmutableOptions const disabled =
      google::cloud::internal::MakeImmutableOptions(
          Options{}.set<storage_experimental::EnableOTelMetricsOption>(false));
  EXPECT_EQ(WithAttemptIdempotencyToken(disabled, "tok-1"), disabled);

  google::cloud::internal::ImmutableOptions const enabled =
      google::cloud::internal::MakeImmutableOptions(
          Options{}.set<storage_experimental::EnableOTelMetricsOption>(true));
  EXPECT_EQ(WithAttemptIdempotencyToken(enabled, ""), enabled);

  google::cloud::internal::ImmutableOptions const updated =
      WithAttemptIdempotencyToken(enabled, "tok-1");
  ASSERT_NE(updated, nullptr);
  ASSERT_NE(updated, enabled);
  EXPECT_TRUE(updated->get<storage_experimental::EnableOTelMetricsOption>());
  EXPECT_TRUE(updated->has<GrpcAttemptIdempotencyTokenOption>());
  EXPECT_EQ(updated->get<GrpcAttemptIdempotencyTokenOption>(), "tok-1");
  EXPECT_FALSE(enabled->has<GrpcAttemptIdempotencyTokenOption>());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

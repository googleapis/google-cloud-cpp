// Copyright 2018 Google LLC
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

#include "google/cloud/storage/internal/connection_impl.h"
#include "google/cloud/storage/internal/tracing_connection.h"
#include "google/cloud/storage/internal/tracked_features.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_client.h"
#include "google/cloud/storage/testing/mock_generic_stub.h"
#include "google/cloud/testing_util/chrono_literals.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <opentelemetry/metrics/provider.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::storage::testing::MockGenericStub;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::AtLeast;
using ::testing::ByMove;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Property;
using ::testing::Return;

Options BasicTestPolicies() {
  using ms = std::chrono::milliseconds;
  return Options{}
      .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(3).clone())
      .set<BackoffPolicyOption>(
          // Make the tests faster.
          ExponentialBackoffPolicy(ms(1), ms(2), 2).clone())
      .set<IdempotencyPolicyOption>(AlwaysRetryIdempotencyPolicy{}.clone());
}

/// @test Verify that non-idempotent operations return on the first failure.
TEST(RetryClientTest, NonIdempotentErrorHandling) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, DeleteObject)
      .WillOnce(Return(StatusOr<EmptyResponse>(TransientError())));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  // Use a delete operation because this is idempotent only if it has
  // the IfGenerationMatch() and/or Generation() option set.
  StatusOr<EmptyResponse> result =
      client->DeleteObject(DeleteObjectRequest("test-bucket", "test-object"));
  EXPECT_THAT(result, StatusIs(TransientError().code()));
}

/// @test Verify that the retry loop returns on the first permanent failure.
TEST(RetryClientTest, PermanentErrorHandling) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Use a read-only operation because these are always idempotent.
  EXPECT_CALL(*mock, GetObjectMetadata)
      .WillOnce(Return(StatusOr<ObjectMetadata>(TransientError())))
      .WillOnce(Return(StatusOr<ObjectMetadata>(PermanentError())));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(BasicTestPolicies());

  StatusOr<ObjectMetadata> result = client->GetObjectMetadata(
      GetObjectMetadataRequest("test-bucket", "test-object"));
  EXPECT_THAT(result, StatusIs(PermanentError().code()));
}

/// @test Verify that the retry loop returns on the first permanent failure.
TEST(RetryClientTest, TooManyTransientsHandling) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Use a read-only operation because these are always idempotent.
  EXPECT_CALL(*mock, GetObjectMetadata)
      .WillRepeatedly(Return(StatusOr<ObjectMetadata>(TransientError())));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(BasicTestPolicies());

  StatusOr<ObjectMetadata> result = client->GetObjectMetadata(
      GetObjectMetadataRequest("test-bucket", "test-object"));
  EXPECT_THAT(result, StatusIs(TransientError().code()));
}

/// @test Verify that the retry loop works with exhausted retry policy.
TEST(RetryClientTest, ExpiredRetryPolicy) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<RetryPolicyOption>(
          LimitedTimeRetryPolicy{std::chrono::milliseconds(0)}.clone()));

  StatusOr<ObjectMetadata> result = client->GetObjectMetadata(
      GetObjectMetadataRequest("test-bucket", "test-object"));
  ASSERT_FALSE(result);
  EXPECT_THAT(result, StatusIs(StatusCode::kDeadlineExceeded,
                               HasSubstr("Retry policy exhausted before")));
}

/// @test Verify that `CreateResumableUpload()` handles transients.
TEST(RetryClientTest, CreateResumableUploadHandlesTransient) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, CreateResumableUpload)
      .WillOnce(
          Return(StatusOr<CreateResumableUploadResponse>(TransientError())))
      .WillOnce(
          Return(StatusOr<CreateResumableUploadResponse>(TransientError())))
      .WillOnce(Return(make_status_or(
          CreateResumableUploadResponse{"test-only-upload-id"})));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          AlwaysRetryIdempotencyPolicy().clone()));

  auto response = client->CreateResumableUpload(
      ResumableUploadRequest("test-bucket", "test-object"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->upload_id, "test-only-upload-id");
}

/// @test Verify that `QueryResumableUpload()` handles transients.
TEST(RetryClientTest, QueryResumableUploadHandlesTransient) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(
          Return(StatusOr<QueryResumableUploadResponse>(TransientError())))
      .WillOnce(
          Return(StatusOr<QueryResumableUploadResponse>(TransientError())))
      .WillOnce(Return(make_status_or(QueryResumableUploadResponse{
          /*.committed_size=*/1234, /*.payload=*/std::nullopt})));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->QueryResumableUpload(
      QueryResumableUploadRequest("test-only-upload-id"));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->committed_size.value_or(0), 1234);
  EXPECT_FALSE(response->payload.has_value());
}

/// @test Verify that transient failures are handled as expected.
TEST(RetryClientTest, UploadChunkHandleTransient) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;

  auto mock = std::make_unique<MockGenericStub>();
  // Verify that a transient on a UploadChunk() results in calls to
  // QueryResumableUpload() and that transients in these calls are retried too.
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(TransientError()))
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));

  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));

  // A simpler scenario where only the UploadChunk() calls fail.
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(QueryResumableUploadResponse{2 * quantum, std::nullopt}));

  // Even simpler scenario where only the UploadChunk() calls succeeds.
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(QueryResumableUploadResponse{3 * quantum, std::nullopt}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  std::string const payload(quantum, '0');

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-session-id", 0, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(quantum, response->committed_size.value_or(0));

  response = client->UploadChunk(UploadChunkRequest(
      "test-only-session-id", quantum, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(2 * quantum, response->committed_size.value_or(0));

  response = client->UploadChunk(UploadChunkRequest("test-only-session-id",
                                                    2 * quantum, {{payload}},
                                                    CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(3 * quantum, response->committed_size.value_or(0));
}

// TODO(#9293) - fix this test to use ErrorInfo
Status TransientAbortError() {
  return Status(StatusCode::kAborted, "Concurrent requests received.");
}

/// @test Verify that transient failures are handled as expected.
TEST(RetryClientTest, UploadChunkAbortedMaybeIsTransient) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Verify that the workaround for "transients" (as defined in #9563) results
  // in calls to QueryResumableUpload().
  EXPECT_CALL(*mock, UploadChunk)
      .Times(4)
      .WillRepeatedly(Return(TransientAbortError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .Times(AtLeast(2))
      .WillRepeatedly(Return(QueryResumableUploadResponse{0, std::nullopt}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-session-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kAborted,
                                 HasSubstr("Concurrent requests received.")));
}

/// @test Verify that we can restore a session and continue writing.
TEST(RetryClientTest, UploadChunkRestoreSession) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const restored_committed_size = std::uint64_t{4 * quantum};
  auto committed_size = restored_committed_size;

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const&) {
        committed_size += quantum;
        return QueryResumableUploadResponse{committed_size, std::nullopt};
      });
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const&) {
        committed_size += quantum;
        return QueryResumableUploadResponse{committed_size, std::nullopt};
      });

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  std::string const p0(quantum, '0');
  std::string const p1(quantum, '1');

  auto response = client->UploadChunk(
      UploadChunkRequest("test-only-upload-id", restored_committed_size, {{p0}},
                         CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(restored_committed_size + quantum,
            response->committed_size.value_or(0));

  response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", restored_committed_size + quantum, {{p1}},
      CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(restored_committed_size + 2 * quantum,
            response->committed_size.value_or(0));
}

/// @test Verify that transient failures with partial writes are handled
TEST(RetryClientTest, UploadChunkHandleTransientPartialFailures) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const payload = std::string(quantum, 'X') + std::string(quantum, 'Y') +
                       std::string(quantum, 'Z');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  ::testing::InSequence sequence;
  // An initial call to UploadChunk() fails with a retryable error.
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  // When calling QueryResumableUpload() we discover that they have been
  // partially successful.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  // We expect that the next call skips these initial bytes, and simulate
  // another transient failure
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        EXPECT_THAT(r.payload(), ElementsAre(payload.substr(quantum)));
        return TransientError();
      });
  // We expect another call to QueryResumableUpload(), and simulate another
  // partial failure.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(
          Return(QueryResumableUploadResponse{2 * quantum, std::nullopt}));
  // This should trigger another UploadChunk() request with the remaining data.
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), 2 * quantum);
        EXPECT_THAT(r.payload(), ElementsAre(payload.substr(2 * quantum)));
        return QueryResumableUploadResponse{3 * quantum, std::nullopt};
      });

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(3 * quantum, response->committed_size.value_or(0));
}

/// @test Verify that a permanent error on UploadChunk results in a failure.
TEST(RetryClientTest, UploadChunkPermanentError) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(PermanentError()));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(PermanentError().code(),
                                 HasSubstr(PermanentError().message())));
}

/// @test Verify that a permanent error on QueryResumableUpload results in a
/// failure.
TEST(RetryClientTest, UploadChunkPermanentErrorOnQuery) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload).WillOnce(Return(PermanentError()));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(PermanentError().code(),
                                 HasSubstr(PermanentError().message())));
}

/// @test Verify that unexpected results return an error.
TEST(RetryClientTest, UploadChunkHandleRollback) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Simulate a response where the service rolls back the previous value of
  // `committed_size`
  auto const hwm = 4 * quantum;
  auto const rollback = 3 * quantum;
  EXPECT_LT(rollback, hwm);
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{hwm, std::nullopt}))
      .WillOnce(Return(QueryResumableUploadResponse{rollback, std::nullopt}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", rollback, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->committed_size.value_or(0), hwm);

  response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", hwm, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(
      response,
      StatusIs(
          StatusCode::kInternal,
          HasSubstr("This is most likely a bug in the GCS client library")));
}

/// @test Verify that unexpected results return an error.
TEST(RetryClientTest, UploadChunkHandleOvercommit) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Simulate a response where the service rolls back the previous value of
  // `committed_size`
  auto const excess = 4 * quantum;
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{excess, std::nullopt}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(
      response,
      StatusIs(
          StatusCode::kInternal,
          HasSubstr("If you believe this is a bug in the client library")));
}

struct UploadChunkStatusFormatCase {
  std::string_view name;
  std::string_view session_id;
  std::string_view session_marker;
};

class RetryClientUploadChunkFormatTest
    : public ::testing::TestWithParam<UploadChunkStatusFormatCase> {};

/// @test Verify `UploadChunk` rollback errors format `session_id` and chunk
/// metadata fields.
TEST_P(RetryClientUploadChunkFormatTest, UploadChunkRollbackFormatsStatus) {
  UploadChunkStatusFormatCase const& param = GetParam();
  constexpr std::uint64_t kOffset = 1024;
  constexpr std::uint64_t kRollback = 512;
  std::string const payload =
      "chunk-payload-marker-one" + std::string(200, 'A');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in StorageConnectionImpl::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{kRollback, std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  UploadChunkRequest request(std::string{param.session_id}, kOffset,
                             {{payload}}, CreateNullHashFunction(),
                             HashValues{"crc32c-val", "md5-val"});
  request.set_option(CustomHeader("x-custom-header", "custom-header-value"));

  StatusOr<QueryResumableUploadResponse> const response =
      client->UploadChunk(request);
  EXPECT_THAT(
      response,
      StatusIs(
          StatusCode::kInternal,
          AllOf(HasSubstr("session_id=[censored]"),
                HasSubstr("result=UploadChunkResponse={committed_size=512, "
                          "payload={}}"),
                HasSubstr("offset=1024"),
                HasSubstr("range=<Content-Range: bytes 1024-1247/1248>"),
                HasSubstr("payload_size=224"),
                HasSubstr("known_object_hashes={crc32c=crc32c-val, "
                          "md5=md5-val}"),
                Not(HasSubstr(param.session_id)),
                Not(HasSubstr(param.session_marker)),
                Not(HasSubstr("chunk-payload-marker-one")),
                Not(HasSubstr("AAAA")), Not(HasSubstr("x-custom-header")),
                Not(HasSubstr("custom-header-value")),
                Not(HasSubstr("request=")))));
}

/// @test Verify `UploadChunk` overcommit errors format `session_id` and chunk
/// metadata fields across multi-buffer payloads.
TEST_P(RetryClientUploadChunkFormatTest, UploadChunkOvercommitFormatsStatus) {
  UploadChunkStatusFormatCase const& param = GetParam();
  constexpr std::uint64_t kExcess = 1024;
  std::string const buffer_one =
      "chunk-payload-marker-one" + std::string(200, 'A');
  std::string const buffer_two =
      "chunk-payload-marker-two" + std::string(250, 'B');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in StorageConnectionImpl::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{kExcess, std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  UploadChunkRequest request(
      std::string{param.session_id}, 0, {{buffer_one, buffer_two}},
      CreateNullHashFunction(), HashValues{"crc32c-val", "md5-val"});
  request.set_option(CustomHeader("x-custom-header", "custom-header-value"));

  StatusOr<QueryResumableUploadResponse> const response =
      client->UploadChunk(request);
  EXPECT_THAT(
      response,
      StatusIs(
          StatusCode::kInternal,
          AllOf(HasSubstr("session_id=[censored]"),
                HasSubstr("result=UploadChunkResponse={committed_size=1024, "
                          "payload={}}"),
                HasSubstr("offset=0"),
                HasSubstr("range=<Content-Range: bytes 0-497/498>"),
                HasSubstr("payload_size=498"),
                HasSubstr("known_object_hashes={crc32c=crc32c-val, "
                          "md5=md5-val}"),
                Not(HasSubstr(param.session_id)),
                Not(HasSubstr(param.session_marker)),
                Not(HasSubstr("chunk-payload-marker-one")),
                Not(HasSubstr("chunk-payload-marker-two")),
                Not(HasSubstr("AAAA")), Not(HasSubstr("BBBB")),
                Not(HasSubstr("x-custom-header")),
                Not(HasSubstr("custom-header-value")),
                Not(HasSubstr("request=")))));
}

INSTANTIATE_TEST_SUITE_P(
    SessionShapes, RetryClientUploadChunkFormatTest,
    ::testing::Values(
        UploadChunkStatusFormatCase{
            "RestUrl",
            "https://storage.googleapis.com/upload/storage/v1/b/my-bucket/"
            "o?uploadType=resumable&upload_id=xa298sd_sdlkj2",
            "xa298sd_sdlkj2"},
        UploadChunkStatusFormatCase{
            "GrpcResourceId",
            "projects/_/buckets/my-bucket/uploads/grpc-upload-token-42",
            "grpc-upload-token-42"},
        UploadChunkStatusFormatCase{"OpaqueToken", "opaque-upload-token-99",
                                    "opaque-upload-token-99"}),
    [](::testing::TestParamInfo<UploadChunkStatusFormatCase> const& info) {
      return std::string{info.param.name};
    });

/// @test Verify `UploadChunk` mismatch errors preserve an empty `session_id`.
TEST(RetryClientTest, UploadChunkFormatsEmptySessionId) {
  constexpr std::uint64_t kRollbackOffset = 1024;
  constexpr std::uint64_t kRollbackCommitted = 512;
  constexpr std::uint64_t kOvercommitCommitted = 1024;
  std::string const payload =
      "chunk-payload-marker-one" + std::string(200, 'A');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in StorageConnectionImpl::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(
          QueryResumableUploadResponse{kRollbackCommitted, std::nullopt}))
      .WillOnce(Return(
          QueryResumableUploadResponse{kOvercommitCommitted, std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  UploadChunkRequest const rollback_request(
      "", kRollbackOffset, {{payload}}, CreateNullHashFunction(),
      HashValues{"crc32c-val", "md5-val"});
  StatusOr<QueryResumableUploadResponse> const rollback_response =
      client->UploadChunk(rollback_request);
  EXPECT_THAT(
      rollback_response,
      StatusIs(
          StatusCode::kInternal,
          AllOf(HasSubstr("session_id=, "
                          "result=UploadChunkResponse={committed_size=512, "
                          "payload={}}, offset=1024, "
                          "range=<Content-Range: bytes 1024-1247/1248>, "
                          "payload_size=224, "
                          "known_object_hashes={crc32c=crc32c-val, "
                          "md5=md5-val}"),
                Not(HasSubstr("[censored]")))));

  UploadChunkRequest const overcommit_request(
      "", 0, {{payload}}, CreateNullHashFunction(),
      HashValues{"crc32c-val", "md5-val"});
  StatusOr<QueryResumableUploadResponse> const overcommit_response =
      client->UploadChunk(overcommit_request);
  EXPECT_THAT(
      overcommit_response,
      StatusIs(
          StatusCode::kInternal,
          AllOf(HasSubstr("session_id=, "
                          "result=UploadChunkResponse={committed_size=1024, "
                          "payload={}}, offset=0, "
                          "range=<Content-Range: bytes 0-223/224>, "
                          "payload_size=224, "
                          "known_object_hashes={crc32c=crc32c-val, "
                          "md5=md5-val}"),
                Not(HasSubstr("[censored]")))));
}

/// @test Verify that retry exhaustion following a short write fails.
TEST(RetryClientTest, UploadChunkExhausted) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(std::string(quantum * 2, 'X'));

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .Times(4)
      .WillRepeatedly(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .Times(AtLeast(2))
      .WillRepeatedly(Return(QueryResumableUploadResponse{0, std::nullopt}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST(RetryClientTest, UploadChunkUploadChunkPolicyExhaustedOnStart) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies()
          .set<RetryPolicyOption>(
              LimitedTimeRetryPolicy(std::chrono::seconds(0)).clone())
          .set<IdempotencyPolicyOption>(StrictIdempotencyPolicy().clone()));

  auto const payload = std::string(UploadChunkRequest::kChunkSizeQuantum, 'X');
  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded,
                                 HasSubstr("Retry policy exhausted before")));
}

/// @test Verify that responses without a range header are handled.
TEST(RetryClientTest, UploadChunkMissingRangeHeaderInUpload) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const payload = std::string(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Simulate an upload that "succeeds", but returns a missing value for the
  // committed size.
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(QueryResumableUploadResponse{/*.committed_size=*/std::nullopt,
                                              /*.payload=*/std::nullopt}));
  // This should trigger a QueryResumableUpload(), simulate a good response.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));

  // The test will create a second request that finalizes the upload. Respond
  // without a committed size also, this should be interpreted as success and
  // not require an additional query.
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{
          /*.committed_size=*/std::nullopt, /*.payload=*/ObjectMetadata()}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(quantum, response->committed_size.value_or(0));

  response = client->UploadChunk(
      UploadChunkRequest("test-only-upload-id", quantum, {{payload}},
                         CreateNullHashFunction(), HashValues{}));
  ASSERT_STATUS_OK(response);
  EXPECT_FALSE(response->committed_size.has_value());
  EXPECT_TRUE(response->payload.has_value());
}

/// @test Verify that responses without a range header are handled.
TEST(RetryClientTest, UploadChunkMissingRangeHeaderInQueryResumableUpload) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const payload = std::string(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Assume the first upload works, but it is missing any information about
  // what bytes got uploaded.
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(QueryResumableUploadResponse{/*.committed_size=*/std::nullopt,
                                              /*.payload=*/std::nullopt}));
  // This should trigger a `QueryResumableUpload()`, which should also have its
  // Range header missing indicating no bytes were uploaded.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(
          Return(QueryResumableUploadResponse{std::nullopt, std::nullopt}));

  // This should trigger a second upload, which we will let succeed.
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(QueryResumableUploadResponse{/*.committed_size=*/quantum,
                                              /*.payload=*/std::nullopt}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(quantum, response->committed_size.value_or(0));
}

/// @test Verify that full but unfinalized uploads are handled correctly.
TEST(RetryClientTest, UploadFinalChunkQueryMissingPayloadTriggersRetry) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const payload = std::string(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Simulate an upload chunk that has some kind of transient error.
  EXPECT_CALL(
      *mock, UploadChunk(_, _, Property(&UploadChunkRequest::last_chunk, true)))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "try-again")));
  // This should trigger a `QueryResumableUpload()`, simulate the case where
  // all the data is reported as "committed", but the payload is not reported
  // back.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  // This should force a new UploadChunk() to finalize the object, verify this
  // is an "empty" message, and return a successful result.
  EXPECT_CALL(*mock,
              UploadChunk(_, _, Property(&UploadChunkRequest::payload_size, 0)))
      .WillOnce(
          Return(QueryResumableUploadResponse{quantum, ObjectMetadata()}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(
      UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                         CreateNullHashFunction(), HashValues{}));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(quantum, response->committed_size.value_or(0));
  EXPECT_TRUE(response->payload.has_value());
}

/// @test Verify that not returning a final payload eventually becomes an error.
TEST(RetryClientTest, UploadFinalChunkQueryTooManyMissingPayloads) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const payload = std::string(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Simulate an upload chunk that has some kind of transient error.
  EXPECT_CALL(*mock, UploadChunk)
      .Times(AtLeast(2))
      .WillRepeatedly(Return(Status(StatusCode::kUnavailable, "try-again")));
  // This should trigger a `QueryResumableUpload()`, simulate the case where the
  // service never returns a payload.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .Times(AtLeast(2))
      .WillRepeatedly(
          Return(QueryResumableUploadResponse{quantum, std::nullopt}));

  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  auto response = client->UploadChunk(
      UploadChunkRequest("test-only-upload-id", 0, {{payload}},
                         CreateNullHashFunction(), HashValues{}));
  ASSERT_THAT(response, Not(IsOk()));
}

/// Counts the backoff requests made through any clone of the policy.
class CountingBackoffPolicy : public BackoffPolicy {
 public:
  explicit CountingBackoffPolicy(std::shared_ptr<int> count)
      : count_(std::move(count)) {}

  std::unique_ptr<BackoffPolicy> clone() const override {
    return std::make_unique<CountingBackoffPolicy>(count_);
  }
  std::chrono::milliseconds OnCompletion() override {
    ++*count_;
    return std::chrono::milliseconds(0);
  }

 private:
  std::shared_ptr<int> count_;
};

Options CountingBackoffPolicies(int maximum_failures,
                                std::shared_ptr<int> backoff_count) {
  return Options{}
      .set<RetryPolicyOption>(
          LimitedErrorCountRetryPolicy(maximum_failures).clone())
      .set<BackoffPolicyOption>(
          CountingBackoffPolicy(std::move(backoff_count)).clone())
      .set<IdempotencyPolicyOption>(StrictIdempotencyPolicy().clone());
}

/// A successful response with neither a committed size nor object metadata.
QueryResumableUploadResponse NoCommittedSize() {
  return QueryResumableUploadResponse{/*.committed_size=*/std::nullopt,
                                      /*.payload=*/std::nullopt};
}

struct UploadRetryBudgetCase {
  std::string_view name;
  int maximum_failures;
};

class RetryClientUploadRetryBudgetTest
    : public ::testing::TestWithParam<UploadRetryBudgetCase> {};

/// @test When neither the upload nor the status query reports committed bytes,
/// each round uses one retry and one backoff.
TEST_P(RetryClientUploadRetryBudgetTest, UploadWithoutProgressUsesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  // An upload that ignores the retry policy never returns. Past this many
  // calls the stub fails the upload, so the test reports the call counts.
  int const call_ceiling = 32;
  int upload_count = 0;
  int query_count = 0;
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillRepeatedly([&](auto&, auto const&, UploadChunkRequest const&)
                          -> StatusOr<QueryResumableUploadResponse> {
        if (++upload_count > call_ceiling) return PermanentError();
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillRepeatedly(
          [&](auto&, auto const&, QueryResumableUploadRequest const&)
              -> StatusOr<QueryResumableUploadResponse> {
            ++query_count;
            return NoCommittedSize();
          });

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(GetParam().maximum_failures, backoff_count));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  int const attempts = GetParam().maximum_failures + 1;
  EXPECT_EQ(upload_count, attempts);
  EXPECT_EQ(query_count, attempts);
  EXPECT_EQ(*backoff_count, GetParam().maximum_failures);
}

INSTANTIATE_TEST_SUITE_P(
    RetryBudgets, RetryClientUploadRetryBudgetTest,
    ::testing::Values(UploadRetryBudgetCase{"NoRetries", 0},
                      UploadRetryBudgetCase{"OneRetry", 1},
                      UploadRetryBudgetCase{"ThreeRetries", 3}),
    [](::testing::TestParamInfo<UploadRetryBudgetCase> const& info) {
      return std::string(info.param.name);
    });

/// @test A round without progress and a transient error draw from the same
/// retry budget.
TEST(RetryClientTest, UploadWithoutProgressSharesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // The first failure is a transient error; its status query finds nothing
  // committed.
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  // The second and third failures are rounds without progress.
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(2, backoff_count));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(TransientError().code()));
  EXPECT_EQ(*backoff_count, 2);
}

/// @test A status query that reports fewer bytes than the offset of the last
/// upload request counts as a round without progress.
TEST(RetryClientTest, UploadStatusBehindLastRequestUsesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(0, backoff_count));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded,
                                 HasSubstr("performed 1 such queries")));
  EXPECT_EQ(*backoff_count, 0);
}

/// @test A status query that reports progress does not use the retry budget.
TEST(RetryClientTest, UploadStatusWithProgressKeepsRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return QueryResumableUploadResponse{2 * quantum, std::nullopt};
      });

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  // With no retries allowed, the upload succeeds only if the first round is
  // not counted as a failure.
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(0, backoff_count));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->committed_size.value_or(0), 2 * quantum);
  EXPECT_EQ(*backoff_count, 0);
}

/// @test A status query after a size-less upload reply that returns completed
/// object metadata completes without charging the retry budget or backing off.
TEST(RetryClientTest, UploadStatusWithMetadataKeepsRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(
          Return(QueryResumableUploadResponse{std::nullopt, ObjectMetadata()}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(0, backoff_count));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_TRUE(response->payload.has_value());
  EXPECT_EQ(*backoff_count, 0);
}

struct UploadStatusBoundsCase {
  std::string_view name;
  std::optional<std::uint64_t> reported_size;
  std::string_view expected_message;
};

class RetryClientUploadStatusBoundsTest
    : public ::testing::TestWithParam<UploadStatusBoundsCase> {};

/// @test A status query that reports a size outside the request ends the
/// upload without a retry.
TEST_P(RetryClientUploadStatusBoundsTest, UploadStatusOutsideRequestFails) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{GetParam().reported_size,
                                                    std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(3, backoff_count));

  // The request covers bytes [quantum, 2 * quantum).
  StatusOr<QueryResumableUploadResponse> response = client->UploadChunk(
      UploadChunkRequest("test-only-upload-id", quantum, {{payload}},
                         CreateNullHashFunction()));
  EXPECT_THAT(response,
              StatusIs(StatusCode::kInternal,
                       HasSubstr(std::string(GetParam().expected_message))));
  EXPECT_EQ(*backoff_count, 0);
}

INSTANTIATE_TEST_SUITE_P(
    ReportedSizes, RetryClientUploadStatusBoundsTest,
    ::testing::Values(UploadStatusBoundsCase{"NotReported", std::nullopt,
                                             "server previously confirmed"},
                      UploadStatusBoundsCase{"BeforeRequest", 1,
                                             "server previously confirmed"},
                      UploadStatusBoundsCase{
                          "PastRequest",
                          4 * UploadChunkRequest::kChunkSizeQuantum,
                          "no more than"}),
    [](::testing::TestParamInfo<UploadStatusBoundsCase> const& info) {
      return std::string(info.param.name);
    });

/// @test An upload response that reports the offset of the request is followed
/// by another upload request, with no status query.
TEST(RetryClientTest, UploadChunkReportingRequestOffsetIsSentAgain) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock, QueryResumableUpload).Times(0);

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(0, backoff_count));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->committed_size.value_or(0), quantum);
  EXPECT_EQ(*backoff_count, 0);
}

/// Records the failures reported through any clone of the policy.
class RecordingRetryPolicy : public RetryPolicy {
 public:
  RecordingRetryPolicy(std::shared_ptr<std::vector<StatusCode>> failures,
                       std::size_t maximum_failures)
      : failures_(std::move(failures)), maximum_failures_(maximum_failures) {}

  std::unique_ptr<RetryPolicy> clone() const override {
    return std::make_unique<RecordingRetryPolicy>(failures_, maximum_failures_);
  }
  bool OnFailure(Status const& status) override {
    failures_->push_back(status.code());
    return !IsExhausted();
  }
  bool IsExhausted() const override {
    return failures_->size() > maximum_failures_;
  }
  bool IsPermanentFailure(Status const& status) const override {
    return StatusTraits::IsPermanentFailure(status);
  }

 private:
  std::shared_ptr<std::vector<StatusCode>> failures_;
  std::size_t maximum_failures_;
};

/// @test Each round without progress is reported to the application's retry
/// policy as one transient failure, and the upload stops when the policy does.
TEST(RetryClientTest, UploadWithoutProgressConsultsRetryPolicy) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto failures = std::make_shared<std::vector<StatusCode>>();
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(0, backoff_count)
          .set<RetryPolicyOption>(RecordingRetryPolicy(failures, 1).clone()));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(*failures, ElementsAre(StatusCode::kDeadlineExceeded,
                                     StatusCode::kDeadlineExceeded));
  EXPECT_EQ(*backoff_count, 1);
}

std::string ExtractIdempotencyToken(rest_internal::RestContext const& context) {
  rest_internal::HttpHeader const header =
      context.GetHeader("x-goog-gcs-idempotency-token");
  EXPECT_THAT(header.values(), ElementsAre(Not(IsEmpty())));
  return header.values().empty() ? std::string{} : header.values().front();
}

/// @test A failed recovery status query uses the upload retry policy once; a
/// following zero-progress status response does not charge a second time for
/// the same upload attempt. Retries of that status query reuse one idempotency
/// token.
TEST(RetryClientTest, UploadStatusTransientErrorDoesNotDoubleCharge) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  std::vector<std::string> query_tokens;
  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  // One transient error consumes the upload loop's single retry slot. The
  // retried status query succeeds with zero bytes committed.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce([&](rest_internal::RestContext& context, auto const&,
                    QueryResumableUploadRequest const&)
                    -> StatusOr<QueryResumableUploadResponse> {
        query_tokens.push_back(ExtractIdempotencyToken(context));
        return TransientError();
      })
      .WillOnce([&](rest_internal::RestContext& context, auto const&,
                    QueryResumableUploadRequest const&)
                    -> StatusOr<QueryResumableUploadResponse> {
        query_tokens.push_back(ExtractIdempotencyToken(context));
        return QueryResumableUploadResponse{0, std::nullopt};
      });
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(1, backoff_count));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->committed_size.value_or(0), quantum);
  EXPECT_EQ(*backoff_count, 1);
  ASSERT_EQ(query_tokens.size(), 2);
  EXPECT_EQ(query_tokens[0], query_tokens[1]);
}

/// @test Repeated transient failures on the status query after a size-less
/// upload reply are bounded by the upload retry policy without nested retries,
/// and reuse the same idempotency token across attempts.
TEST(RetryClientTest, UploadStatusRepeatedTransientErrorsRespectRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  std::vector<std::string> query_tokens;
  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  // With 1 retry allowed, the status query runs once initially and once after
  // backoff, then exhausts the upload retry policy.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .Times(2)
      .WillRepeatedly([&](rest_internal::RestContext& context, auto const&,
                          QueryResumableUploadRequest const&)
                          -> StatusOr<QueryResumableUploadResponse> {
        query_tokens.push_back(ExtractIdempotencyToken(context));
        return TransientError();
      });

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(1, backoff_count));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(TransientError().code()));
  EXPECT_EQ(*backoff_count, 1);
  ASSERT_EQ(query_tokens.size(), 2);
  EXPECT_EQ(query_tokens[0], query_tokens[1]);
}

/// Records the per-clone step number on each backoff call so tests can verify
/// both call counts and backoff resets.
class StepRecordingBackoffPolicy : public BackoffPolicy {
 public:
  explicit StepRecordingBackoffPolicy(std::shared_ptr<std::vector<int>> steps)
      : steps_(std::move(steps)) {}

  std::unique_ptr<BackoffPolicy> clone() const override {
    return std::make_unique<StepRecordingBackoffPolicy>(steps_);
  }
  std::chrono::milliseconds OnCompletion() override {
    steps_->push_back(++step_);
    return std::chrono::milliseconds(0);
  }

 private:
  std::shared_ptr<std::vector<int>> steps_;
  int step_ = 0;
};

/// @test A status query reporting fewer bytes than the last upload offset does
/// not reset the backoff policy before subsequent stalled rounds.
TEST(RetryClientTest, UploadStatusBehindLastRequestDoesNotResetBackoff) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  // Round 1 stalls with an in-chunk rollback from `quantum` back to `0`.
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  // Round 2 stalls at `0`; backoff must advance to step 2 instead of resetting.
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), 0);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  // Round 3 exhausts the 2-retry budget.
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto steps = std::make_shared<std::vector<int>>();
  google::cloud::internal::OptionsSpan const span(
      Options{}
          .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(2).clone())
          .set<BackoffPolicyOption>(StepRecordingBackoffPolicy(steps).clone())
          .set<IdempotencyPolicyOption>(StrictIdempotencyPolicy().clone()));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(*steps, ElementsAre(1, 2));
}

/// @test Progress after a round without progress resets the backoff policy,
/// keeps the remaining retry budget, and preserves request options on queries.
TEST(RetryClientTest, UploadProgressAfterStallResetsBackoffAndForwardsOptions) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '0');

  std::vector<std::string> query_tokens;
  auto expect_query_options = [&](rest_internal::RestContext const& context,
                                  QueryResumableUploadRequest const& r) {
    query_tokens.push_back(ExtractIdempotencyToken(context));
    EXPECT_TRUE(r.HasOption<QuotaUser>());
    EXPECT_EQ(r.GetOption<QuotaUser>().value_or(""), "test-quota-user");
    EXPECT_TRUE(r.HasOption<UserIp>());
    EXPECT_EQ(r.GetOption<UserIp>().value_or(""), "127.0.0.1");
    EXPECT_TRUE(r.HasOption<UserProject>());
    EXPECT_EQ(r.GetOption<UserProject>().value_or(""), "test-user-project");
  };

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  // Round 1: stalled at 0 (failure 1, backoff step 1).
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce([&](rest_internal::RestContext& context, auto const&,
                    QueryResumableUploadRequest const& r) {
        expect_query_options(context, r);
        return QueryResumableUploadResponse{0, std::nullopt};
      });
  // Round 2: status query confirms partial progress (resets backoff, no
  // charge).
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce([&](rest_internal::RestContext& context, auto const&,
                    QueryResumableUploadRequest const& r) {
        expect_query_options(context, r);
        return QueryResumableUploadResponse{quantum, std::nullopt};
      });
  // Round 3: stalled at `quantum` (failure 2, backoff step resets to 1).
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  // Round 4: stalled at `quantum` (failure 3 exhausts the 2-retry budget).
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), quantum);
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto steps = std::make_shared<std::vector<int>>();
  google::cloud::internal::OptionsSpan const span(
      Options{}
          .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(2).clone())
          .set<BackoffPolicyOption>(StepRecordingBackoffPolicy(steps).clone())
          .set<IdempotencyPolicyOption>(StrictIdempotencyPolicy().clone()));

  UploadChunkRequest request("test-only-upload-id", 0, {{payload}},
                             CreateNullHashFunction());
  request.set_multiple_options(QuotaUser("test-quota-user"),
                               UserIp("127.0.0.1"),
                               UserProject("test-user-project"));
  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(request);
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(*steps, ElementsAre(1, 1));
  ASSERT_EQ(query_tokens.size(), 2);
  EXPECT_NE(query_tokens[0], query_tokens[1]);
}

/// Retry policy whose exhaustion flag can be toggled externally, simulating a
/// time-based deadline expiring during backoff.
class ToggleableRetryPolicy : public RetryPolicy {
 public:
  explicit ToggleableRetryPolicy(std::shared_ptr<bool> exhausted)
      : exhausted_(std::move(exhausted)) {}

  std::unique_ptr<RetryPolicy> clone() const override {
    return std::make_unique<ToggleableRetryPolicy>(exhausted_);
  }
  bool OnFailure(Status const& status) override {
    return !IsPermanentFailure(status) && !IsExhausted();
  }
  bool IsExhausted() const override { return *exhausted_; }
  bool IsPermanentFailure(Status const& status) const override {
    return StatusTraits::IsPermanentFailure(status);
  }

 private:
  std::shared_ptr<bool> exhausted_;
};

/// Backoff policy that marks a shared exhaustion flag on its first call.
class ExhaustingBackoffPolicy : public BackoffPolicy {
 public:
  ExhaustingBackoffPolicy(std::shared_ptr<bool> exhausted,
                          std::shared_ptr<int> count)
      : exhausted_(std::move(exhausted)), count_(std::move(count)) {}

  std::unique_ptr<BackoffPolicy> clone() const override {
    return std::make_unique<ExhaustingBackoffPolicy>(exhausted_, count_);
  }
  std::chrono::milliseconds OnCompletion() override {
    ++*count_;
    *exhausted_ = true;
    return std::chrono::milliseconds(0);
  }

 private:
  std::shared_ptr<bool> exhausted_;
  std::shared_ptr<int> count_;
};

/// @test If the retry policy becomes exhausted during an upload that returns no
/// committed size, the loop stops without sending a status query.
TEST(RetryClientTest, UploadWithoutProgressStopsWhenPolicyExpiresBeforeQuery) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto exhausted = std::make_shared<bool>(false);
  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](auto&, auto const&, UploadChunkRequest const&) {
        *exhausted = true;
        return NoCommittedSize();
      });
  EXPECT_CALL(*mock, QueryResumableUpload).Times(0);

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      Options{}
          .set<RetryPolicyOption>(ToggleableRetryPolicy(exhausted).clone())
          .set<BackoffPolicyOption>(
              CountingBackoffPolicy(backoff_count).clone())
          .set<IdempotencyPolicyOption>(StrictIdempotencyPolicy().clone()));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_EQ(*backoff_count, 0);
}

/// @test If the retry policy becomes exhausted during backoff after a round
/// without progress, the loop stops without sending another upload request.
TEST(RetryClientTest,
     UploadWithoutProgressStopsWhenPolicyExpiresDuringBackoff) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
  EXPECT_CALL(*mock, QueryResumableUpload).WillOnce(Return(NoCommittedSize()));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto exhausted = std::make_shared<bool>(false);
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      Options{}
          .set<RetryPolicyOption>(ToggleableRetryPolicy(exhausted).clone())
          .set<BackoffPolicyOption>(
              ExhaustingBackoffPolicy(exhausted, backoff_count).clone())
          .set<IdempotencyPolicyOption>(StrictIdempotencyPolicy().clone()));

  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(UploadChunkRequest(
          "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_EQ(*backoff_count, 1);
}

/// @test An empty finalization upload whose reply omits committed size and
/// metadata, followed by a status query confirming the offset without metadata,
/// consumes the retry and backoff policies until exhausted.
TEST_P(RetryClientUploadRetryBudgetTest,
       UploadEmptyFinalChunkWithMissingCommittedSizeUsesRetryBudget) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  int const attempts = GetParam().maximum_failures + 1;

  auto mock = std::make_unique<MockGenericStub>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
    for (int i = 0; i < attempts; ++i) {
      EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(NoCommittedSize()));
      EXPECT_CALL(*mock, QueryResumableUpload)
          .WillOnce(
              Return(QueryResumableUploadResponse{quantum, std::nullopt}));
    }
  }

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  auto backoff_count = std::make_shared<int>(0);
  google::cloud::internal::OptionsSpan const span(
      CountingBackoffPolicies(GetParam().maximum_failures, backoff_count));

  StatusOr<QueryResumableUploadResponse> response = client->UploadChunk(
      UploadChunkRequest("test-only-upload-id", quantum, {},
                         CreateNullHashFunction(), HashValues{}));
  EXPECT_THAT(response,
              StatusIs(StatusCode::kDeadlineExceeded,
                       HasSubstr("performed " + std::to_string(attempts) +
                                 " such queries")));
  EXPECT_EQ(*backoff_count, GetParam().maximum_failures);
}

using ::google::cloud::testing_util::EnableTracing;
using ::google::cloud::testing_util::InstallSpanCatcher;
using ::google::cloud::testing_util::SpanNamed;
using ::testing::ElementsAre;
using ::testing::Return;

TEST(RetryClientTest, BackoffSpansSimple) {
  auto span_catcher = InstallSpanCatcher();
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, GetObjectMetadata)
      .WillRepeatedly(Return(TransientError()));

  auto client = storage_internal::MakeTracingClient(
      StorageConnectionImpl::Create(std::move(mock)));
  google::cloud::internal::OptionsSpan const span(
      EnableTracing(BasicTestPolicies()));
  auto response = client->GetObjectMetadata(GetObjectMetadataRequest());
  EXPECT_THAT(response, StatusIs(TransientError().code()));
  EXPECT_THAT(span_catcher->GetSpans(),
              ElementsAre(SpanNamed("Backoff"), SpanNamed("Backoff"),
                          SpanNamed("Backoff"),
                          SpanNamed("storage::Client::GetObjectMetadata")));
}

TEST(RetryClientTest, BackoffSpansUploadChunk) {
  auto span_catcher = InstallSpanCatcher();
  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);  // Required in RetryClient::Create()
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{0, std::nullopt}));
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));

  auto client = storage_internal::MakeTracingClient(
      StorageConnectionImpl::Create(std::move(mock)));
  google::cloud::internal::OptionsSpan const span(
      EnableTracing(BasicTestPolicies()));

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(std::string(quantum * 2, 'X'));
  auto response = client->UploadChunk(UploadChunkRequest(
      "test-only-upload-id", 0, {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(TransientError().code()));
  EXPECT_THAT(
      span_catcher->GetSpans(),
      ElementsAre(SpanNamed("Backoff"), SpanNamed("Backoff"),
                  SpanNamed("Backoff"),
                  SpanNamed("storage::Client::WriteObject/UploadChunk")));
}

// `ReadObject()` positions the child stream it creates, using the same request
// rewrite a resumed or hedged read applies. Verify the request that reaches
// the stub for each way a caller can express a starting position.
StatusOr<std::unique_ptr<ObjectReadSource>> ReadObjectWithRequest(
    ReadObjectRangeRequest const& request,
    std::function<void(ReadObjectRangeRequest const&)> check) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options).Times(AtLeast(0));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([check = std::move(check)](auto&, auto const&,
                                           ReadObjectRangeRequest const& req) {
        check(req);
        return std::unique_ptr<ObjectReadSource>(
            std::make_unique<testing::MockObjectReadSource>());
      });
  auto client = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(BasicTestPolicies());
  return client->ReadObject(request);
}

TEST(RetryClientTest, ReadObjectPositionsPlainRequest) {
  ReadObjectRangeRequest request("test-bucket", "test-object");
  EXPECT_THAT(
      ReadObjectWithRequest(request,
                            [](ReadObjectRangeRequest const& req) {
                              // Offset 0 with no range: the rewrite must not
                              // introduce a `ReadFromOffset(0)`, which would
                              // change the request.
                              EXPECT_FALSE(req.HasOption<ReadFromOffset>());
                              EXPECT_FALSE(req.HasOption<ReadLast>());
                              EXPECT_FALSE(req.HasOption<Generation>());
                            }),
      IsOk());
}

TEST(RetryClientTest, ReadObjectPositionsReadFromOffset) {
  ReadObjectRangeRequest request("test-bucket", "test-object");
  request.set_option(ReadFromOffset(1024));
  EXPECT_THAT(ReadObjectWithRequest(
                  request,
                  [](ReadObjectRangeRequest const& req) {
                    EXPECT_EQ(1024,
                              req.GetOption<ReadFromOffset>().value_or(0));
                  }),
              IsOk());
}

TEST(RetryClientTest, ReadObjectPositionsReadRange) {
  ReadObjectRangeRequest request("test-bucket", "test-object");
  request.set_option(ReadRange(100, 200));
  EXPECT_THAT(ReadObjectWithRequest(
                  request,
                  [](ReadObjectRangeRequest const& req) {
                    // The range is preserved, and the offset is pinned to its
                    // start so a resumed read picks up where this one left off.
                    EXPECT_EQ(100, req.GetOption<ReadFromOffset>().value_or(0));
                    ASSERT_TRUE(req.HasOption<ReadRange>());
                    EXPECT_EQ(200, req.GetOption<ReadRange>().value().end);
                  }),
              IsOk());
}

TEST(RetryClientTest, ReadObjectPositionsReadLast) {
  ReadObjectRangeRequest request("test-bucket", "test-object");
  request.set_option(ReadLast(512));
  EXPECT_THAT(ReadObjectWithRequest(
                  request,
                  [](ReadObjectRangeRequest const& req) {
                    // `ReadLast` counts from the end, so it is rewritten in
                    // place and must not become a `ReadFromOffset`.
                    EXPECT_EQ(512, req.GetOption<ReadLast>().value_or(0));
                    EXPECT_FALSE(req.HasOption<ReadFromOffset>());
                  }),
              IsOk());
}

TEST(RetryClientTest, ReadObjectAcceptsPositiveReadLastBoundaries) {
  std::array<std::int64_t, 2> constexpr kPositiveValues = {
      1, (std::numeric_limits<std::int64_t>::max)()};
  for (std::int64_t const last : kPositiveValues) {
    SCOPED_TRACE("ReadLast(" + std::to_string(last) + ")");
    ReadObjectRangeRequest request("test-bucket", "test-object");
    request.set_option(ReadLast(last));
    EXPECT_THAT(ReadObjectWithRequest(
                    request,
                    [last](ReadObjectRangeRequest const& req) {
                      EXPECT_EQ(last, req.GetOption<ReadLast>().value_or(0));
                    }),
                IsOk());
  }
}

TEST(RetryClientTest, ReadObjectRejectsNonPositiveReadLast) {
  std::array<std::int64_t, 5> constexpr kInvalidValues = {
      0, -1, -512, (std::numeric_limits<std::int64_t>::min)() + 1,
      (std::numeric_limits<std::int64_t>::min)()};
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options).Times(AtLeast(0));
  EXPECT_CALL(*mock, ReadObject).Times(0);
  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(BasicTestPolicies());
  for (std::int64_t const last : kInvalidValues) {
    SCOPED_TRACE("ReadLast(" + std::to_string(last) + ")");
    ReadObjectRangeRequest request("test-bucket", "test-object");
    request.set_option(ReadLast(last));
    StatusOr<std::unique_ptr<ObjectReadSource>> source =
        client->ReadObject(request);
    EXPECT_THAT(source,
                StatusIs(StatusCode::kOutOfRange,
                         HasSubstr("ReadLast(" + std::to_string(last) + ")")));
  }
}

TEST(RetryClientTest, ReadObjectPinsGeneration) {
  ReadObjectRangeRequest request("test-bucket", "test-object");
  request.set_option(Generation(12345));
  request.set_option(ReadFromOffset(64));
  EXPECT_THAT(ReadObjectWithRequest(
                  request,
                  [](ReadObjectRangeRequest const& req) {
                    EXPECT_EQ(12345, req.GetOption<Generation>().value_or(0));
                    EXPECT_EQ(64, req.GetOption<ReadFromOffset>().value_or(0));
                  }),
              IsOk());
}

// Installs a global meter provider for the lifetime of this object, and
// restores the previous one when it goes out of scope.
class ScopedMeterProvider {
 public:
  explicit ScopedMeterProvider(
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider)
      : previous_(opentelemetry::metrics::Provider::GetMeterProvider()) {
    opentelemetry::metrics::Provider::SetMeterProvider(provider);
  }
  ~ScopedMeterProvider() {
    opentelemetry::metrics::Provider::SetMeterProvider(previous_);
  }

 private:
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      previous_;
};

ReadSourceResult MakeReadResult(std::string const& payload, char* buf) {
  std::copy(payload.begin(), payload.end(), buf);
  return ReadSourceResult{payload.size(),
                          HttpResponse{HttpStatusCode::kOk, {}, {}}};
}

// The feature tracking header reports read hedging to the service, and only
// when hedging is in effect. The primary attempt is opened lazily by the read
// pool, so the header is observed on the first `Read()`.
//
// The connection is created with @p connection_options, which decides whether
// the hedging thread pools exist. The read runs with @p call_options layered
// on top, which decides whether hedging is requested for this call.
std::vector<std::string> FeatureHeaderForReadObject(Options connection_options,
                                                    Options call_options) {
  auto captured = std::make_shared<std::vector<std::string>>();
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options).Times(AtLeast(0));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([captured](rest_internal::RestContext& context, Options const&,
                           ReadObjectRangeRequest const&) {
        *captured =
            context.GetHeader(storage_internal::kFeaturesHeader).values();
        auto source = std::make_unique<testing::MockObjectReadSource>();
        EXPECT_CALL(*source, Read).WillOnce([](char* buf, std::size_t) {
          return MakeReadResult("payload", buf);
        });
        return StatusOr<std::unique_ptr<ObjectReadSource>>(std::move(source));
      });
  auto client = StorageConnectionImpl::Create(std::move(mock),
                                              std::move(connection_options));
  std::vector<char> buffer(100);
  google::cloud::internal::OptionsSpan const span(
      google::cloud::internal::MergeOptions(std::move(call_options),
                                            client->options()));
  StatusOr<std::unique_ptr<ObjectReadSource>> source =
      client->ReadObject(ReadObjectRangeRequest("test-bucket", "test-object"));
  EXPECT_THAT(source, IsOk());
  if (!source) return *captured;
  EXPECT_THAT((*source)->Read(buffer.data(), buffer.size()), IsOk());
  return *captured;
}

Options HedgingConnectionOptions() {
  return BasicTestPolicies()
      .set<storage_experimental::EnableReadHedgingOption>(true)
      .set<storage_experimental::MaxReadHedgesOption>(1)
      .set<storage_experimental::ReadThreadPoolSizeOption>(1);
}

// A hedge delay long enough that the primary always wins, so the mock sees
// exactly one `ReadObject()` call.
Options HedgingCallOptions() {
  return Options{}.set<storage_experimental::ReadHedgeDelayOption>(
      std::chrono::seconds(30));
}

TEST(RetryClientTest, ReadObjectFeatureHeaderWithHedging) {
  // "AAAAAg==" is `FeatureBit(TrackedFeature::kReadHedging)`; the encoding
  // itself is pinned in `tracked_features_test.cc`.
  EXPECT_THAT(FeatureHeaderForReadObject(HedgingConnectionOptions(),
                                         HedgingCallOptions()),
              ElementsAre("AAAAAg=="));
}

TEST(RetryClientTest, ReadObjectFeatureHeaderWithoutHedging) {
  EXPECT_THAT(FeatureHeaderForReadObject(BasicTestPolicies(), Options{}),
              IsEmpty());
}

// Hedging is enabled but can never dispatch a hedge: the feature is not in
// effect, so it must not be reported.
TEST(RetryClientTest, ReadObjectFeatureHeaderWithZeroMaxHedges) {
  EXPECT_THAT(
      FeatureHeaderForReadObject(
          HedgingConnectionOptions(),
          HedgingCallOptions().set<storage_experimental::MaxReadHedgesOption>(
              0)),
      IsEmpty());
}

// Hedging requested per-call, but the connection was created without it and
// so has no hedging thread pools. The read falls back to a plain read, and
// the header must say so by being absent.
TEST(RetryClientTest, ReadObjectFeatureHeaderWithoutHedgingPools) {
  EXPECT_THAT(FeatureHeaderForReadObject(
                  BasicTestPolicies(),
                  HedgingCallOptions()
                      .set<storage_experimental::EnableReadHedgingOption>(true)
                      .set<storage_experimental::MaxReadHedgesOption>(1)),
              IsEmpty());
}

// Read hedging only applies to `ReadObject()`. A connection with hedging in
// effect must not report it on any other RPC.
TEST(RetryClientTest, FeatureHeaderNotSentOnOtherRpcs) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options).Times(AtLeast(0));
  EXPECT_CALL(*mock, GetObjectMetadata)
      .WillOnce([](rest_internal::RestContext& context, Options const&,
                   GetObjectMetadataRequest const&) {
        EXPECT_THAT(context.GetHeader(storage_internal::kFeaturesHeader),
                    IsEmpty());
        return StatusOr<ObjectMetadata>(PermanentError());
      });
  EXPECT_CALL(*mock, DeleteObject)
      .WillOnce([](rest_internal::RestContext& context, Options const&,
                   DeleteObjectRequest const&) {
        EXPECT_THAT(context.GetHeader(storage_internal::kFeaturesHeader),
                    IsEmpty());
        return StatusOr<EmptyResponse>(PermanentError());
      });
  auto client = StorageConnectionImpl::Create(std::move(mock),
                                              HedgingConnectionOptions());
  google::cloud::internal::OptionsSpan const span(
      google::cloud::internal::MergeOptions(HedgingCallOptions(),
                                            client->options()));

  EXPECT_THAT(client->GetObjectMetadata(
                  GetObjectMetadataRequest("test-bucket", "test-object")),
              StatusIs(PermanentError().code()));
  EXPECT_THAT(
      client->DeleteObject(DeleteObjectRequest("test-bucket", "test-object")),
      StatusIs(PermanentError().code()));
}

TEST(RetryClientTest, HedgedReadRecordsMetricsOnGlobalMeterProvider) {
  auto dispatched = std::make_unique<MockCounter<std::uint64_t>>();
  auto won = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*dispatched, Add(std::uint64_t{1})).Times(1);
  EXPECT_CALL(*won, Add(std::uint64_t{1})).Times(1);

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter(
                          Eq("storage.read_hedging.hedges_dispatched"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          dispatched.release()))));
  EXPECT_CALL(*meter,
              CreateUInt64Counter(Eq("storage.read_hedging.hedge_won"), _, _))
      .WillOnce(Return(ByMove(
          opentelemetry::nostd::unique_ptr<
              opentelemetry::metrics::Counter<std::uint64_t>>(won.release()))));
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter).WillOnce(Return(meter));
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      global_provider{
          std::shared_ptr<opentelemetry::metrics::MeterProvider>(provider)};
  ScopedMeterProvider const scoped_provider{global_provider};

  // A single read thread, so the first read tells us which thread opens every
  // primary attempt. Any other thread is running a hedge.
  auto primary_thread = std::make_shared<std::thread::id>();
  auto primary_opens = std::make_shared<std::atomic<int>>(0);
  auto unblock_primary = std::make_shared<std::promise<void>>();
  std::shared_future<void> const primary_unblocked =
      unblock_primary->get_future().share();
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options).Times(AtLeast(0));
  EXPECT_CALL(*mock, ReadObject)
      .WillRepeatedly([primary_thread, primary_opens, primary_unblocked](
                          auto&, auto const&, ReadObjectRangeRequest const&) {
        auto source = std::make_unique<testing::MockObjectReadSource>();
        if (*primary_opens == 0) *primary_thread = std::this_thread::get_id();
        if (std::this_thread::get_id() != *primary_thread) {
          EXPECT_CALL(*source, Read).WillOnce([](char* buf, std::size_t) {
            return MakeReadResult("hedge", buf);
          });
          return StatusOr<std::unique_ptr<ObjectReadSource>>(std::move(source));
        }
        switch ((*primary_opens)++) {
          case 0:
            EXPECT_CALL(*source, Read).WillOnce([](char* buf, std::size_t) {
              return MakeReadResult("warm-up", buf);
            });
            break;
          case 1:
            EXPECT_CALL(*source, Read)
                .WillOnce([primary_unblocked](char* buf, std::size_t) {
                  primary_unblocked.wait();
                  return MakeReadResult("slow", buf);
                });
            EXPECT_CALL(*source, Close).WillOnce([] {
              return make_status_or(HttpResponse{HttpStatusCode::kOk, {}, {}});
            });
            break;
          default:
            EXPECT_CALL(*source, Read).WillOnce([](char* buf, std::size_t) {
              return MakeReadResult("drain", buf);
            });
            break;
        }
        return StatusOr<std::unique_ptr<ObjectReadSource>>(std::move(source));
      });

  auto client = StorageConnectionImpl::Create(
      std::move(mock),
      BasicTestPolicies()
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::MaxReadHedgesOption>(1)
          .set<storage_experimental::MaximumHedgeBufferOption>(1024)
          .set<storage_experimental::ReadThreadPoolSizeOption>(1));
  std::vector<char> buffer(100);

  // Primary answers at once, nothing is hedged.
  {
    google::cloud::internal::OptionsSpan const span(
        client->options().set<storage_experimental::ReadHedgeDelayOption>(
            std::chrono::seconds(30)));
    StatusOr<std::unique_ptr<ObjectReadSource>> source =
        client->ReadObject(ReadObjectRangeRequest("test-bucket", "warm-up"));
    ASSERT_THAT(source, IsOk());
    ASSERT_THAT((*source)->Read(buffer.data(), buffer.size()), IsOk());
  }

  // Primary stalls, the hedge wins.
  StatusOr<std::unique_ptr<ObjectReadSource>> source;
  {
    google::cloud::internal::OptionsSpan const span(
        client->options().set<storage_experimental::ReadHedgeDelayOption>(
            std::chrono::milliseconds(1)));
    source = client->ReadObject(
        ReadObjectRangeRequest("test-bucket", "test-object"));
    ASSERT_THAT(source, IsOk());
    StatusOr<ReadSourceResult> const result =
        (*source)->Read(buffer.data(), buffer.size());
    ASSERT_THAT(result, IsOk());
    EXPECT_THAT(std::string(buffer.data(), result->bytes_received),
                Eq("hedge"));
  }

  // The losing primary is still closing its `RetryObjectReadSource` (which
  // holds a reference to `client`) on the single read thread. A synchronous
  // read on that same thread can only run after the loser's task has finished,
  // so `client` is destroyed on this thread rather than on a detached worker.
  unblock_primary->set_value();
  {
    google::cloud::internal::OptionsSpan const span(
        client->options().set<storage_experimental::ReadHedgeDelayOption>(
            std::chrono::seconds(30)));
    StatusOr<std::unique_ptr<ObjectReadSource>> drain =
        client->ReadObject(ReadObjectRangeRequest("test-bucket", "drain"));
    ASSERT_THAT(drain, IsOk());
    StatusOr<ReadSourceResult> const result =
        (*drain)->Read(buffer.data(), buffer.size());
    ASSERT_THAT(result, IsOk());
    EXPECT_THAT(std::string(buffer.data(), result->bytes_received),
                Eq("drain"));
  }
  EXPECT_EQ(3, primary_opens->load());
}

TEST(RetryClientTest, ReadObjectRejectsNonPositiveReadLastWithHedging) {
  std::array<std::int64_t, 5> constexpr kInvalidValues = {
      0, -1, -512, (std::numeric_limits<std::int64_t>::min)() + 1,
      (std::numeric_limits<std::int64_t>::min)()};
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, options).Times(AtLeast(0));
  EXPECT_CALL(*mock, ReadObject).Times(0);
  std::shared_ptr<StorageConnectionImpl> client = StorageConnectionImpl::Create(
      std::move(mock), HedgingConnectionOptions());
  google::cloud::internal::OptionsSpan const span(
      google::cloud::internal::MergeOptions(HedgingCallOptions(),
                                            client->options()));
  for (std::int64_t const last : kInvalidValues) {
    SCOPED_TRACE("ReadLast(" + std::to_string(last) + ")");
    ReadObjectRangeRequest request("test-bucket", "test-object");
    request.set_option(ReadLast(last));
    StatusOr<std::unique_ptr<ObjectReadSource>> source =
        client->ReadObject(request);
    EXPECT_THAT(source,
                StatusIs(StatusCode::kOutOfRange,
                         HasSubstr("ReadLast(" + std::to_string(last) + ")")));
  }
}

TEST(RetryClientTest, UploadChunkRetryForwardsUserProjectToQuery) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '0');

  auto mock = std::make_unique<MockGenericStub>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, options);
  EXPECT_CALL(*mock, UploadChunk).WillOnce(Return(TransientError()));
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce([](rest_internal::RestContext&, Options const&,
                   QueryResumableUploadRequest const& query) {
        EXPECT_TRUE(query.HasOption<UserProject>());
        EXPECT_EQ(query.GetOption<UserProject>().value(), "my-billing-project");
        return QueryResumableUploadResponse{0, std::nullopt};
      });
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));

  std::shared_ptr<StorageConnectionImpl> client =
      StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      BasicTestPolicies().set<IdempotencyPolicyOption>(
          StrictIdempotencyPolicy().clone()));

  UploadChunkRequest request("test-only-session-id", 0, {{payload}},
                             CreateNullHashFunction());
  request.set_option(UserProject("my-billing-project"));
  StatusOr<QueryResumableUploadResponse> response =
      client->UploadChunk(request);
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(quantum, response->committed_size.value_or(0));
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

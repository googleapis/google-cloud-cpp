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

#include "google/cloud/storage/internal/logging_stub.h"
#include "google/cloud/storage/client.h"
#include "google/cloud/storage/internal/bucket_metadata_parser.h"
#include "google/cloud/storage/internal/generic_stub_factory.h"
#include "google/cloud/storage/internal/object_metadata_parser.h"
#include "google/cloud/storage/internal/sign_blob_requests.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_generic_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/log.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::storage::testing::MockGenericStub;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::Return;

class MockLogBackend : public google::cloud::LogBackend {
 public:
  void Process(LogRecord const& lr) override { ProcessWithOwnership(lr); }

  MOCK_METHOD(void, ProcessWithOwnership, (google::cloud::LogRecord),
              (override));
  // For the purposes of testing we just need one of the member functions.
};

class LoggingStubTest : public ::testing::Test {
 protected:
  void SetUp() override {
    log_backend_ = std::make_shared<MockLogBackend>();
    log_backend_id_ =
        google::cloud::LogSink::Instance().AddBackend(log_backend_);
  }
  void TearDown() override {
    google::cloud::LogSink::Instance().RemoveBackend(log_backend_id_);
    log_backend_id_ = 0;
    log_backend_.reset();
  }

  std::shared_ptr<MockLogBackend> log_backend_ = nullptr;
  long log_backend_id_ = 0;  // NOLINT(google-runtime-int)
};

TEST_F(LoggingStubTest, GetBucketMetadata) {
  std::string text = R"""({
      "kind": "storage#bucket",
      "id": "my-bucket",
      "location": "US",
      "name": "my-bucket"
})""";

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, GetBucketMetadata)
      .WillOnce(
          Return(internal::BucketMetadataParser::FromString(text).value()));

  // We want to test that the key elements are logged, but do not want a
  // "change detection test", so this is intentionally not exhaustive.
  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" << "));
        EXPECT_THAT(lr.message, HasSubstr("GetBucketMetadataRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("my-bucket"));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" >> "));
        EXPECT_THAT(lr.message, HasSubstr("payload={"));
        EXPECT_THAT(lr.message, HasSubstr("US"));
        EXPECT_THAT(lr.message, HasSubstr("my-bucket"));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  client.GetBucketMetadata(context, Options{},
                           GetBucketMetadataRequest("my-bucket"));
}

TEST_F(LoggingStubTest, GetBucketMetadataWithError) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, GetBucketMetadata)
      .WillOnce(Return(StatusOr<BucketMetadata>(TransientError())));

  // We want to test that the key elements are logged, but do not want a
  // "change detection test", so this is intentionally not exhaustive.
  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" << "));
        EXPECT_THAT(lr.message, HasSubstr("GetBucketMetadataRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("my-bucket"));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" >> "));
        EXPECT_THAT(lr.message, HasSubstr("status={"));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  client.GetBucketMetadata(context, Options{},
                           GetBucketMetadataRequest("my-bucket"));
}

TEST_F(LoggingStubTest, InsertObjectMedia) {
  std::string text = R"""({
      "bucket": "foo-bar",
      "metageneration": "4",
      "name": "baz"
})""";

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, InsertObjectMedia)
      .WillOnce(
          Return(internal::ObjectMetadataParser::FromString(text).value()));

  // We want to test that the key elements are logged, but do not want a
  // "change detection test", so this is intentionally not exhaustive.
  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" << "));
        EXPECT_THAT(lr.message, HasSubstr("InsertObjectMediaRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("foo-bar"));
        EXPECT_THAT(lr.message, HasSubstr("baz"));
        EXPECT_THAT(lr.message, HasSubstr("the contents"));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" >> "));
        EXPECT_THAT(lr.message, HasSubstr("payload={"));
        EXPECT_THAT(lr.message, HasSubstr("foo-bar"));
        EXPECT_THAT(lr.message, HasSubstr("baz"));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  client.InsertObjectMedia(
      context, Options{},
      InsertObjectMediaRequest("foo-bar", "baz", "the contents"));
}

TEST_F(LoggingStubTest, ListBuckets) {
  std::vector<BucketMetadata> items = {
      internal::BucketMetadataParser::FromString(
          R"""({
            "name": "response-bucket-b1",
            "id": "response-bucket-b1",
            "kind": "storage#bucket",
            "location": "US"
})""")
          .value(),
      internal::BucketMetadataParser::FromString(
          R"""({
            "name": "response-bucket-b2",
            "id": "response-bucket-b2",
            "kind": "storage#bucket",
            "location": "CN"
})""")
          .value(),
  };
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, ListBuckets)
      .WillOnce(
          Return(make_status_or(ListBucketsResponse{"a-token", items, {}})));

  // We want to test that the key elements are logged, but do not want a
  // "change detection test", so this is intentionally not exhaustive.
  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" << "));
        EXPECT_THAT(lr.message, HasSubstr("ListBucketsRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("my-bucket"));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" >> "));
        EXPECT_THAT(lr.message, HasSubstr("payload={"));
        EXPECT_THAT(lr.message, HasSubstr("ListBucketsResponse={"));
        EXPECT_THAT(lr.message, HasSubstr("a-token"));
        EXPECT_THAT(lr.message, HasSubstr("response-bucket-b1"));
        EXPECT_THAT(lr.message, HasSubstr("US"));
        EXPECT_THAT(lr.message, HasSubstr("response-bucket-b2"));
        EXPECT_THAT(lr.message, HasSubstr("storage#bucket"));
        EXPECT_THAT(lr.message, HasSubstr("CN"));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  client.ListBuckets(context, Options{}, ListBucketsRequest("my-bucket"));
}

TEST_F(LoggingStubTest, ListObjects) {
  std::vector<ObjectMetadata> items = {
      internal::ObjectMetadataParser::FromString(
          R""({"name": "response-object-o1"})"")
          .value(),
      internal::ObjectMetadataParser::FromString(
          R""({"name": "response-object-o2"})"")
          .value(),
  };
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, ListObjects)
      .WillOnce(
          Return(make_status_or(ListObjectsResponse{"a-token", items, {}})));

  // We want to test that the key elements are logged, but do not want a
  // "change detection test", so this is intentionally not exhaustive.
  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" << "));
        EXPECT_THAT(lr.message, HasSubstr("ListObjectsRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("my-bucket"));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" >> "));
        EXPECT_THAT(lr.message, HasSubstr("payload={"));
        EXPECT_THAT(lr.message, HasSubstr("ListObjectsResponse={"));
        EXPECT_THAT(lr.message, HasSubstr("a-token"));
        EXPECT_THAT(lr.message, HasSubstr("response-object-o1"));
        EXPECT_THAT(lr.message, HasSubstr("response-object-o2"));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  client.ListObjects(context, Options{}, ListObjectsRequest("my-bucket"));
}

TEST_F(LoggingStubTest, ReadObjectWithError) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(
          StatusOr<std::unique_ptr<ObjectReadSource>>(TransientError())));

  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" << "));
        EXPECT_THAT(lr.message, HasSubstr("ReadObjectRangeRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("my-bucket"));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" >> "));
        EXPECT_THAT(lr.message, HasSubstr("status={"));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  client.ReadObject(context, Options{},
                    ReadObjectRangeRequest("my-bucket", "my-object"));
}

TEST_F(LoggingStubTest, ReadObjectSuccessLogsOnlyTheRequest) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, ReadObject).WillOnce([] {
    return StatusOr<std::unique_ptr<ObjectReadSource>>(
        std::unique_ptr<ObjectReadSource>());
  });

  // The success payload is a `std::unique_ptr<>` with no `operator<<`, so
  // there is nothing to log on the way out.
  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" << "));
        EXPECT_THAT(lr.message, HasSubstr("ReadObjectRangeRequest={"));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  client.ReadObject(context, Options{},
                    ReadObjectRangeRequest("my-bucket", "my-object"));
}

TEST_F(LoggingStubTest, SignBlob) {
  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, SignBlob)
      .WillOnce(Return(
          make_status_or(SignBlobResponse{"test-key-id", "test-signed-blob"})));

  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" << "));
        EXPECT_THAT(lr.message, HasSubstr("SignBlobRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("service_account=test-sa"));
        EXPECT_THAT(lr.message, HasSubstr("base64_encoded_blob=[censored]"));
        EXPECT_THAT(lr.message, HasSubstr("delegates=delegate-1, delegate-2"));
        EXPECT_THAT(lr.message, Not(HasSubstr("blob-to-sign")));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr(" >> "));
        EXPECT_THAT(lr.message, HasSubstr("payload={"));
        EXPECT_THAT(lr.message, HasSubstr("SignBlobResponse={"));
        EXPECT_THAT(lr.message, HasSubstr("key_id=test-key-id"));
        EXPECT_THAT(lr.message, HasSubstr("signed_blob=[censored]"));
        EXPECT_THAT(lr.message, Not(HasSubstr("test-signed-blob")));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  StatusOr<SignBlobResponse> const response = client.SignBlob(
      context, Options{},
      SignBlobRequest("test-sa", "blob-to-sign", {"delegate-1", "delegate-2"}));
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(response->key_id, "test-key-id");
  EXPECT_EQ(response->signed_blob, "test-signed-blob");
}

/// @test Verify `LoggingStub::CreateResumableUpload` formats session options
/// and response identifiers while returning the response unchanged.
TEST_F(LoggingStubTest, CreateResumableUpload) {
  constexpr std::string_view kRequestSessionUrl =
      "https://storage.googleapis.com/upload/storage/v1/b/my-bucket/"
      "o?uploadType=resumable&upload_id=req-session-token-1";
  constexpr std::string_view kRequestToken = "req-session-token-1";
  constexpr std::string_view kResponseSessionUrl =
      "https://storage.googleapis.com/upload/storage/v1/b/my-bucket/"
      "o?uploadType=resumable&upload_id=resp-session-token-2";
  constexpr std::string_view kResponseToken = "resp-session-token-2";

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, CreateResumableUpload)
      .WillOnce(Return(
          CreateResumableUploadResponse{std::string{kResponseSessionUrl}}));

  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([kRequestSessionUrl, kRequestToken](LogRecord const& lr) {
        EXPECT_THAT(lr.message, AllOf(HasSubstr(" << "),
                                      HasSubstr("ResumableUploadRequest={"),
                                      HasSubstr("resumable-upload=[censored]"),
                                      Not(HasSubstr(kRequestSessionUrl)),
                                      Not(HasSubstr(kRequestToken))));
      })
      .WillOnce([kResponseSessionUrl, kResponseToken](LogRecord const& lr) {
        EXPECT_THAT(
            lr.message,
            AllOf(HasSubstr(" >> "),
                  HasSubstr(
                      "CreateResumableUploadResponse={upload_id=[censored]}"),
                  Not(HasSubstr(kResponseSessionUrl)),
                  Not(HasSubstr(kResponseToken))));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  ResumableUploadRequest request("my-bucket", "my-object");
  request.set_option(
      RestoreResumableUploadSession(std::string{kRequestSessionUrl}));
  StatusOr<CreateResumableUploadResponse> const actual =
      client.CreateResumableUpload(context, Options{}, request);
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->upload_id, kResponseSessionUrl);
}

/// @test Verify `LoggingStub::QueryResumableUpload` formats session
/// identifiers while returning the response unchanged.
TEST_F(LoggingStubTest, QueryResumableUpload) {
  constexpr std::string_view kSessionUrl =
      "https://storage.googleapis.com/upload/storage/v1/b/my-bucket/"
      "o?uploadType=resumable&upload_id=query-session-token-3";
  constexpr std::string_view kSessionToken = "query-session-token-3";

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{1024, std::nullopt}));

  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([kSessionUrl, kSessionToken](LogRecord const& lr) {
        EXPECT_THAT(
            lr.message,
            AllOf(HasSubstr(" << "),
                  HasSubstr("QueryResumableUploadRequest={upload_session_url=["
                            "censored]"),
                  Not(HasSubstr(kSessionUrl)), Not(HasSubstr(kSessionToken))));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message,
                    AllOf(HasSubstr(" >> "), HasSubstr("committed_size=1024")));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  StatusOr<QueryResumableUploadResponse> const actual =
      client.QueryResumableUpload(
          context, Options{},
          QueryResumableUploadRequest(std::string{kSessionUrl}));
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->committed_size, 1024);
}

/// @test Verify `LoggingStub::DeleteResumableUpload` formats session
/// identifiers while returning the response unchanged.
TEST_F(LoggingStubTest, DeleteResumableUpload) {
  constexpr std::string_view kSessionUrl =
      "https://storage.googleapis.com/upload/storage/v1/b/my-bucket/"
      "o?uploadType=resumable&upload_id=delete-session-token-4";
  constexpr std::string_view kSessionToken = "delete-session-token-4";

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, DeleteResumableUpload).WillOnce(Return(EmptyResponse{}));

  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([kSessionUrl, kSessionToken](LogRecord const& lr) {
        EXPECT_THAT(
            lr.message,
            AllOf(HasSubstr(" << "),
                  HasSubstr("DeleteResumableUploadRequest={"
                            "upload_session_url=[censored]"),
                  Not(HasSubstr(kSessionUrl)), Not(HasSubstr(kSessionToken))));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message,
                    AllOf(HasSubstr(" >> "), HasSubstr("payload={")));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  StatusOr<EmptyResponse> const actual = client.DeleteResumableUpload(
      context, Options{},
      DeleteResumableUploadRequest(std::string{kSessionUrl}));
  EXPECT_THAT(actual, IsOk());
}

/// @test Verify `LoggingStub::UploadChunk` formats session identifiers and
/// payload size while returning the response unchanged.
TEST_F(LoggingStubTest, UploadChunk) {
  constexpr std::string_view kSessionUrl =
      "https://storage.googleapis.com/upload/storage/v1/b/my-bucket/"
      "o?uploadType=resumable&upload_id=chunk-session-token-5";
  constexpr std::string_view kSessionToken = "chunk-session-token-5";
  std::string const payload = "chunk-payload-marker" + std::string(200, 'A');

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(QueryResumableUploadResponse{payload.size(), std::nullopt}));

  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([kSessionUrl, kSessionToken](LogRecord const& lr) {
        EXPECT_THAT(
            lr.message,
            AllOf(
                HasSubstr(" << "),
                HasSubstr("UploadChunkRequest={upload_session_url=[censored]"),
                HasSubstr("payload_size=220"), Not(HasSubstr(kSessionUrl)),
                Not(HasSubstr(kSessionToken)),
                Not(HasSubstr("chunk-payload-marker")),
                Not(HasSubstr("AAAA"))));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message,
                    AllOf(HasSubstr(" >> "), HasSubstr("committed_size=220")));
      });

  LoggingStub client(std::move(mock));
  rest_internal::RestContext context;
  UploadChunkRequest const request(std::string{kSessionUrl}, 0, {{payload}},
                                   CreateNullHashFunction());
  StatusOr<QueryResumableUploadResponse> const actual =
      client.UploadChunk(context, Options{}, request);
  ASSERT_THAT(actual, IsOk());
  EXPECT_EQ(actual->committed_size, payload.size());
}

class LoggingStubComponentTest
    : public LoggingStubTest,
      public ::testing::WithParamInterface<std::string_view> {};

/// @test Verify `EncryptionKey` and `SourceEncryptionKey` option formatting
/// across `LoggingStub` components.
TEST_P(LoggingStubComponentTest, FormatsEncryptionKeyOptions) {
  // /bin/echo -n "0123456789-ABCDEFGHIJ-0123456789" | openssl base64
  constexpr std::string_view kDestKeyBinary =
      "0123456789-ABCDEFGHIJ-0123456789";
  constexpr std::string_view kDestKeyBase64 =
      "MDEyMzQ1Njc4OS1BQkNERUZHSElKLTAxMjM0NTY3ODk=";
  // /bin/echo -n "9876543210-JIHGFEDCBA-9876543210" | openssl base64
  constexpr std::string_view kSourceKeyBinary =
      "9876543210-JIHGFEDCBA-9876543210";
  constexpr std::string_view kSourceKeyBase64 =
      "OTg3NjU0MzIxMC1KSUhHRkVEQ0JBLTk4NzY1NDMyMTA=";

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce(Return(StatusOr<RewriteObjectResponse>(TransientError())));

  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([kDestKeyBase64, kSourceKeyBase64](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr("RewriteObjectRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("x-goog-encryption-key: [censored]"));
        EXPECT_THAT(lr.message,
                    HasSubstr("x-goog-copy-source-encryption-key: [censored]"));
        EXPECT_THAT(lr.message, Not(HasSubstr(kDestKeyBase64)));
        EXPECT_THAT(lr.message, Not(HasSubstr(kSourceKeyBase64)));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr("status={"));
      });

  std::unique_ptr<storage_internal::GenericStub> client =
      storage_internal::DecorateStub(
          Options{}.set<LoggingComponentsOption>({std::string{GetParam()}}),
          std::move(mock));
  rest_internal::RestContext context;
  RewriteObjectRequest request("src-bucket", "src-object", "dst-bucket",
                               "dst-object", "");
  request.set_multiple_options(
      EncryptionKey::FromBinaryKey(std::string{kDestKeyBinary}),
      SourceEncryptionKey::FromBinaryKey(std::string{kSourceKeyBinary}));
  (void)client->RewriteObject(context, Options{}, request);
}

INSTANTIATE_TEST_SUITE_P(LoggingComponents, LoggingStubComponentTest,
                         ::testing::Values("raw-client", "rpc"));

/// @test Verify `EncryptionKey` option formatting when logging is enabled via
/// `CLOUD_STORAGE_ENABLE_TRACING`.
TEST_F(LoggingStubTest, EnvTracingFormatsEncryptionKey) {
  // /bin/echo -n "0123456789-ABCDEFGHIJ-0123456789" | openssl base64
  constexpr std::string_view kKeyBinary = "0123456789-ABCDEFGHIJ-0123456789";
  constexpr std::string_view kKeyBase64 =
      "MDEyMzQ1Njc4OS1BQkNERUZHSElKLTAxMjM0NTY3ODk=";

  ScopedEnvironment env("CLOUD_STORAGE_ENABLE_TRACING", "raw-client");
  // `DefaultOptions` logs an INFO message when applying the env var.
  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr("Enabling logging for raw-client"));
      });
  Options const opts = DefaultOptions(Options{});
  ::testing::Mock::VerifyAndClearExpectations(log_backend_.get());

  auto mock = std::make_unique<MockGenericStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(
          StatusOr<std::unique_ptr<ObjectReadSource>>(TransientError())));
  EXPECT_CALL(*log_backend_, ProcessWithOwnership)
      .WillOnce([kKeyBase64](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr("ReadObjectRangeRequest={"));
        EXPECT_THAT(lr.message, HasSubstr("x-goog-encryption-key: [censored]"));
        EXPECT_THAT(lr.message, Not(HasSubstr(kKeyBase64)));
      })
      .WillOnce([](LogRecord const& lr) {
        EXPECT_THAT(lr.message, HasSubstr("status={"));
      });

  std::unique_ptr<storage_internal::GenericStub> client =
      storage_internal::DecorateStub(opts, std::move(mock));
  rest_internal::RestContext context;
  ReadObjectRangeRequest request("my-bucket", "my-object");
  request.set_option(EncryptionKey::FromBinaryKey(std::string{kKeyBinary}));
  (void)client->ReadObject(context, opts, request);
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

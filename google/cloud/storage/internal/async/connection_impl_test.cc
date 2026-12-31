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

#include "google/cloud/storage/internal/async/connection_impl.h"
#include "google/cloud/storage/async/idempotency_policy.h"
#include "google/cloud/storage/async/object_descriptor_connection.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/async/rewriter_connection.h"
#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/async/write_payload_impl.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/grpc/enable_metrics.h"
#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
#include "google/cloud/storage/internal/grpc/metrics_exporter_impl.h"
#include <opentelemetry/sdk/metrics/meter_provider.h>
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::google::protobuf::TextFormat;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::VariantWith;

class AsyncConnectionImplTest : public ::testing::Test {
 protected:
  std::multimap<std::string, std::string> GetMetadata(
      grpc::ClientContext& context) {
    return validate_metadata_fixture_.GetMetadata(context);
  }

  std::string CheckInProcessToken(
      grpc::ClientContext& context,
      google::cloud::internal::ImmutableOptions const& options) {
    EXPECT_THAT(GetMetadata(context),
                testing::Not(testing::Contains(
                    testing::Key("x-goog-gcs-idempotency-token"))));
    EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
    if (!options->has<GrpcAttemptIdempotencyTokenOption>()) return {};
    std::string token = options->get<GrpcAttemptIdempotencyTokenOption>();
    EXPECT_FALSE(token.empty());
    return token;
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

TEST_F(AsyncConnectionImplTest, GetBucket) {
  auto constexpr kExpectedRequest = R"pb(
    name: "projects/_/buckets/test-bucket"
  )pb";
  auto constexpr kExpectedBucket = R"pb(
    name: "projects/_/buckets/test-bucket"
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncGetBucket)
      .WillOnce([&] {
        return sequencer.PushBack("GetBucket(1)").then([](auto) {
          return StatusOr<google::storage::v2::Bucket>(TransientError());
        });
      })
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::GetBucketRequest const& request) {
        EXPECT_THAT(GetMetadata(*context),
                    testing::Not(testing::Contains(
                        testing::Key("x-goog-gcs-idempotency-token"))));
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        auto expected = google::storage::v2::GetBucketRequest{};
        EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("GetBucket(2)").then([&](auto) {
          auto result = google::storage::v2::Bucket{};
          EXPECT_TRUE(TextFormat::ParseFromString(kExpectedBucket, &result));
          return make_status_or(std::move(result));
        });
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::GetBucketRequest{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending =
      connection->GetBucket({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "GetBucket(1)");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "GetBucket(2)");
  next.first.set_value(true);

  auto expected = google::storage::v2::Bucket{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedBucket, &expected));
  auto response = pending.get();
  ASSERT_STATUS_OK(response);
  EXPECT_THAT(*response, IsProtoEqual(expected));
}

TEST_F(AsyncConnectionImplTest, ComposeObject) {
  auto constexpr kExpectedRequest = R"pb(
    destination { bucket: "projects/_/buckets/test-bucket" name: "test-object" }
    source_objects { name: "input-0" }
    source_objects { name: "input-1" }
    if_generation_match: 0
  )pb";
  auto constexpr kExpectedObject = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    name: "test-object"
    size: 4096
    component_count: 2
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncComposeObject)
      .WillOnce([&] {
        return sequencer.PushBack("ComposeObject(1)").then([](auto) {
          return StatusOr<google::storage::v2::Object>(TransientError());
        });
      })
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::ComposeObjectRequest const& request) {
        EXPECT_THAT(
            GetMetadata(*context),
            testing::Contains(testing::Pair("x-goog-gcs-idempotency-token",
                                            testing::Not(testing::IsEmpty()))));
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        // Verify at least one option is initialized with the correct value.
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        auto expected = google::storage::v2::ComposeObjectRequest{};
        EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("ComposeObject(2)").then([&](auto) {
          auto result = google::storage::v2::Object{};
          EXPECT_TRUE(TextFormat::ParseFromString(kExpectedObject, &result));
          return make_status_or(std::move(result));
        });
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::ComposeObjectRequest{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending =
      connection->ComposeObject({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "ComposeObject(1)");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "ComposeObject(2)");
  next.first.set_value(true);

  auto expected = google::storage::v2::Object{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedObject, &expected));
  EXPECT_THAT(pending.get(), IsOkAndHolds(IsProtoEqual(expected)));
}

TEST_F(AsyncConnectionImplTest, ComposeObjectPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncComposeObject).WillOnce([&] {
    return sequencer.PushBack("ComposeObject").then([](auto) {
      return StatusOr<google::storage::v2::Object>(PermanentError());
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->ComposeObject(
      {google::storage::v2::ComposeObjectRequest{}, connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "ComposeObject");
  next.first.set_value(false);

  auto response = pending.get();
  EXPECT_THAT(response, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, ComposeObjectTooManyTransients) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncComposeObject).Times(3).WillRepeatedly([&] {
    return sequencer.PushBack("ComposeObject").then([](auto) {
      return StatusOr<google::storage::v2::Object>(TransientError());
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  // Use a policy that makes a default-initialized request retryable.
  auto connection =
      MakeTestConnection(pool.cq(), mock,
                         Options{}.set<storage::AsyncIdempotencyPolicyOption>(
                             storage::MakeAlwaysRetryAsyncIdempotencyPolicy));
  auto pending = connection->ComposeObject(
      {google::storage::v2::ComposeObjectRequest{}, connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "ComposeObject");
    next.first.set_value(false);
  }

  auto response = pending.get();
  EXPECT_THAT(response, StatusIs(TransientError().code()));
}

TEST_F(AsyncConnectionImplTest, DeleteObject) {
  auto constexpr kRequestText = R"pb(
    bucket: "invalid-test-only"
    object: "test-object"
    generation: 12345
    if_metageneration_match: 42
  )pb";
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncDeleteObject)
      .WillOnce([&] {
        return sequencer.PushBack("DeleteObject(1)").then([](auto) {
          return TransientError();
        });
      })
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::DeleteObjectRequest const& request) {
        EXPECT_THAT(
            GetMetadata(*context),
            testing::Contains(testing::Pair("x-goog-gcs-idempotency-token",
                                            testing::Not(testing::IsEmpty()))));
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        // Verify at least one option is initialized with the correct values.
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        google::storage::v2::DeleteObjectRequest expected;
        EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("DeleteObject(2)").then([](auto) {
          return Status{};
        });
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  google::storage::v2::DeleteObjectRequest request;
  EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending =
      connection->DeleteObject({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "DeleteObject(1)");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "DeleteObject(2)");
  next.first.set_value(true);

  auto response = pending.get();
  ASSERT_STATUS_OK(response);
}

TEST_F(AsyncConnectionImplTest, DeleteObjectPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncDeleteObject).WillOnce([&] {
    return sequencer.PushBack("DeleteObject").then([](auto) {
      return PermanentError();
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->DeleteObject(
      {google::storage::v2::DeleteObjectRequest{}, connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "DeleteObject");
  next.first.set_value(false);

  auto response = pending.get();
  EXPECT_THAT(response, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, AsyncDeleteObjectTooManyTransients) {
  auto constexpr kRequestText =
      R"pb(
    bucket: "invalid-test-only" object: "test-object" generation: 12345
      )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncDeleteObject).Times(3).WillRepeatedly([&] {
    return sequencer.PushBack("DeleteObject").then([](auto) {
      return TransientError();
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  google::storage::v2::DeleteObjectRequest request;
  EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending =
      connection->DeleteObject({std::move(request), connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "DeleteObject");
    next.first.set_value(false);
  }

  auto response = pending.get();
  EXPECT_THAT(response, StatusIs(TransientError().code()));
}

// For RewriteObject just validate the basic functionality. The tests for
// `RewriterConnectionImpl` are the important ones.
TEST_F(AsyncConnectionImplTest, RewriteObject) {
  using ::google::storage::v2::RewriteObjectRequest;
  using ::google::storage::v2::RewriteResponse;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncRewriteObject)
      .WillOnce([&] {
        return sequencer.PushBack("RewriteObject(1)").then([](auto) {
          return StatusOr<google::storage::v2::RewriteResponse>(
              TransientError());
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("RewriteObject(2)").then([](auto) {
          google::storage::v2::RewriteResponse response;
          response.set_total_bytes_rewritten(1000);
          response.set_object_size(3000);
          response.set_rewrite_token("test-rewrite-token");
          return make_status_or(response);
        });
      });

  auto match_progress = [](int rewritten, int size) {
    return AllOf(
        ResultOf(
            "total bytes",
            [](RewriteResponse const& v) { return v.total_bytes_rewritten(); },
            rewritten),
        ResultOf(
            "size", [](RewriteResponse const& v) { return v.object_size(); },
            size),
        ResultOf(
            "token", [](RewriteResponse const& v) { return v.rewrite_token(); },
            "test-rewrite-token"));
  };

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto rewriter = connection->RewriteObject(
      {RewriteObjectRequest{}, connection->options()});

  auto r1 = rewriter->Iterate();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(1)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(2)");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(), IsOkAndHolds(match_progress(1000, 3000)));
}

TEST_F(AsyncConnectionImplTest, AppendableObjectUploadToken) {
  auto constexpr kRequestText = R"pb(
    write_object_spec {
      resource {
        bucket: "projects/_/buckets/test-bucket"
        name: "test-object"
        content_type: "text/plain"
      }
    }
  )pb";
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();

  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    internal::ImmutableOptions const&) {
        EXPECT_THAT(
            GetMetadata(*context),
            testing::Contains(testing::Pair("x-goog-gcs-idempotency-token",
                                            testing::Not(testing::IsEmpty()))));

        auto stream = std::make_unique<::google::cloud::storage::testing::
                                           MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status(StatusCode::kCancelled, "cancelled"); });
        });
        using AsyncBidiWriteObjectStream =
            ::google::cloud::AsyncStreamingReadWriteRpc<
                google::storage::v2::BidiWriteObjectRequest,
                google::storage::v2::BidiWriteObjectResponse>;
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);

  auto request = google::storage::v2::BidiWriteObjectRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->StartAppendableObjectUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // Fail to start

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
}

TEST_F(AsyncConnectionImplTest, ResumeAppendableObjectUploadResource) {
  auto constexpr kRequestText = R"pb(
    append_object_spec {
      bucket: "projects/_/buckets/test-bucket"
      object: "test-object"
      generation: 42
    }
  )pb";
  auto run = [&](bool finalized, bool with_write_handle, std::int64_t size) {
    SCOPED_TRACE("finalized=" + std::to_string(finalized) +
                 ", with_write_handle=" + std::to_string(with_write_handle) +
                 ", size=" + std::to_string(size));
    google::storage::v2::Object expected;
    expected.set_bucket("projects/_/buckets/test-bucket");
    expected.set_name("test-object");
    expected.set_generation(42);
    expected.set_size(size);
    if (finalized) expected.mutable_finalize_time()->set_seconds(0);

    bool const expect_writable = !finalized && size >= 0;
    AsyncSequencer<bool> sequencer;
    auto stream_destroyed = std::make_shared<std::atomic<bool>>(false);
    auto mock = std::make_shared<storage::testing::MockStorageStub>();
    EXPECT_CALL(*mock, AsyncBidiWriteObject)
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      internal::ImmutableOptions const&) {
          struct TrackingStream : public ::google::cloud::storage::testing::
                                      MockAsyncBidiWriteObjectStream {
            explicit TrackingStream(std::shared_ptr<std::atomic<bool>> flag)
                : flag_(std::move(flag)) {}
            ~TrackingStream() override { flag_->store(true); }
            std::shared_ptr<std::atomic<bool>> flag_;
          };
          auto stream = std::make_unique<TrackingStream>(stream_destroyed);
          EXPECT_CALL(*stream, Start).WillOnce([&] {
            return sequencer.PushBack("Start");
          });
          if (!expect_writable) {
            EXPECT_CALL(*stream, Write).WillOnce([&] {
              return sequencer.PushBack("Write");
            });
          } else {
            EXPECT_CALL(*stream, Write)
                .WillOnce([&] { return sequencer.PushBack("Write"); })
                .WillOnce(
                    [&](google::storage::v2::BidiWriteObjectRequest const& r,
                        grpc::WriteOptions) {
                      EXPECT_EQ(r.write_offset(), size);
                      return sequencer.PushBack("Write(Data)");
                    });
          }
          EXPECT_CALL(*stream, Read).WillOnce([&] {
            return sequencer.PushBack("Read").then([&](future<bool>) {
              google::storage::v2::BidiWriteObjectResponse response;
              *response.mutable_resource() = expected;
              if (with_write_handle) {
                response.mutable_write_handle()->set_handle("handle-1");
              }
              return std::make_optional(std::move(response));
            });
          });
          EXPECT_CALL(*stream, Cancel).WillOnce([&] {
            (void)sequencer.PushBack("Cancel");
          });
          EXPECT_CALL(*stream, Finish).WillOnce([&] {
            return sequencer.PushBack("Finish").then([stream_destroyed](auto) {
              EXPECT_FALSE(stream_destroyed->load());
              return Status(StatusCode::kCancelled, "cancelled");
            });
          });
          using AsyncBidiWriteObjectStream =
              ::google::cloud::AsyncStreamingReadWriteRpc<
                  google::storage::v2::BidiWriteObjectRequest,
                  google::storage::v2::BidiWriteObjectResponse>;
          return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
        });

    internal::AutomaticallyCreatedBackgroundThreads pool(1);
    auto connection = MakeTestConnection(pool.cq(), mock);
    google::storage::v2::BidiWriteObjectRequest request;
    ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
    future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending =
        connection->ResumeAppendableObjectUpload(
            {std::move(request), connection->options()});

    for (char const* name : {"Start", "Write", "Read"}) {
      auto next = sequencer.PopFrontWithName();
      EXPECT_EQ(next.second, name);
      next.first.set_value(true);
    }
    if (!expect_writable) {
      for (char const* name : {"Cancel", "Finish"}) {
        auto next = sequencer.PopFrontWithName();
        EXPECT_EQ(next.second, name);
        EXPECT_FALSE(pending.is_ready());
        EXPECT_FALSE(stream_destroyed->load());
        next.first.set_value(true);
      }
      StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
          pending.get();
      EXPECT_TRUE(stream_destroyed->load());
      if (size < 0) {
        EXPECT_THAT(writer, StatusIs(StatusCode::kInternal));
        EXPECT_THAT(writer.status().error_info().metadata(),
                    Contains(Pair("gcloud-cpp.storage.persisted_size",
                                  std::to_string(size))));
        return;
      }
      ASSERT_STATUS_OK(writer);
      EXPECT_THAT(
          (*writer)->PersistedState(),
          VariantWith<google::storage::v2::Object>(IsProtoEqual(expected)));
      EXPECT_FALSE((*writer)->WriteHandle().has_value());
      EXPECT_THAT((*writer)->Flush(storage::WritePayload{}).get(),
                  StatusIs(StatusCode::kFailedPrecondition));
      EXPECT_THAT((*writer)->Close(storage::WritePayload{}).get(),
                  StatusIs(StatusCode::kFailedPrecondition));
      return;
    }

    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        pending.get();
    ASSERT_STATUS_OK(writer);
    EXPECT_THAT(
        (*writer)->PersistedState(),
        VariantWith<google::storage::v2::Object>(IsProtoEqual(expected)));
    EXPECT_EQ((*writer)->WriteHandle().has_value(), with_write_handle);
    EXPECT_STATUS_OK(
        (*writer)->Write(storage::WritePayload("more data")).get());
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Write(Data)");
    next.first.set_value(true);

    writer->reset();
    for (char const* name : {"Cancel", "Finish"}) {
      next = sequencer.PopFrontWithName();
      EXPECT_EQ(next.second, name);
      next.first.set_value(true);
    }
  };

  run(/*finalized=*/true, /*with_write_handle=*/false, /*size=*/128);
  run(/*finalized=*/true, /*with_write_handle=*/true, /*size=*/0);
  run(/*finalized=*/true, /*with_write_handle=*/false, /*size=*/-1);
  run(/*finalized=*/false, /*with_write_handle=*/false, /*size=*/-1);
  run(/*finalized=*/false, /*with_write_handle=*/true, /*size=*/128);
  run(/*finalized=*/false, /*with_write_handle=*/false, /*size=*/128);
}

/// @test Verify `MakeAsyncConnection()` accepts `GrpcCredentialOption` without
/// `UnifiedCredentialsOption`.
TEST_F(AsyncConnectionImplTest, MakeAsyncConnectionWithGrpcCredentialOption) {
  testing_util::ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           std::nullopt);
  testing_util::ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);
  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<storage::AsyncConnection> const connection =
      MakeAsyncConnection(
          pool.cq(),
          Options{}
              .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
              .set<EndpointOption>("localhost:1")
              .set<GrpcNumChannelsOption>(1)
              .set<storage_experimental::EnableGrpcMetricsOption>(false));
  ASSERT_THAT(connection, ::testing::NotNull());
  Options const options = connection->options();
  EXPECT_FALSE(options.has<UnifiedCredentialsOption>());
  EXPECT_TRUE(options.has<GrpcCredentialOption>());
}

TEST_F(AsyncConnectionImplTest, MakeAsyncConnectionStandardMetricsWiring) {
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::Return;

  testing_util::ScopedEnvironment otel_metrics(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  testing_util::ScopedEnvironment otel_debug_metrics(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS", std::nullopt);
  testing_util::ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           std::nullopt);
  testing_util::ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);

  auto base = [] {
    return Options{}
        .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
        .set<EndpointOption>("localhost:1")
        .set<GrpcNumChannelsOption>(1)
        .set<storage_experimental::EnableGrpcMetricsOption>(false)
        .set<storage_experimental::EnableOTelDebugMetricsOption>(false);
  };

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto provider = std::make_shared<MockMeterProvider>();
  // 2 meters for operation/payload + 2 meters for attempt/timing.
  EXPECT_CALL(*provider, GetMeter)
      .Times(4)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  std::shared_ptr<storage::AsyncConnection> const enabled = MakeAsyncConnection(
      pool.cq(), base()
                     .set<storage_experimental::EnableOTelMetricsOption>(true)
                     .set<OTelMeterProviderOption>(
                         opentelemetry::nostd::shared_ptr<
                             opentelemetry::metrics::MeterProvider>(provider)));
  ASSERT_THAT(enabled, ::testing::NotNull());
  EXPECT_EQ(dynamic_cast<AsyncConnectionImpl*>(enabled.get()), nullptr);
  EXPECT_FALSE(enabled->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(enabled->options().has<OTelMeterProviderOption>());

  std::shared_ptr<storage::AsyncConnection> const null_provider =
      MakeAsyncConnection(
          pool.cq(),
          base()
              .set<storage_experimental::EnableOTelMetricsOption>(true)
              .set<OTelMeterProviderOption>(
                  opentelemetry::nostd::shared_ptr<
                      opentelemetry::metrics::MeterProvider>{}));
  ASSERT_THAT(null_provider, ::testing::NotNull());
  auto* null_provider_impl =
      dynamic_cast<AsyncConnectionImpl*>(null_provider.get());
  ASSERT_THAT(null_provider_impl, ::testing::NotNull());
  EXPECT_FALSE(null_provider_impl->otel_metrics_enabled());
  EXPECT_FALSE(null_provider->options().has<StandardOperationMetricsOption>());

  auto unused_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*unused_provider, GetMeter).Times(0);
  std::shared_ptr<storage::AsyncConnection> const disabled =
      MakeAsyncConnection(
          pool.cq(),
          base()
              .set<storage_experimental::EnableOTelMetricsOption>(false)
              .set<OTelMeterProviderOption>(
                  opentelemetry::nostd::shared_ptr<
                      opentelemetry::metrics::MeterProvider>(unused_provider)));
  ASSERT_THAT(disabled, ::testing::NotNull());
  auto* disabled_impl = dynamic_cast<AsyncConnectionImpl*>(disabled.get());
  ASSERT_THAT(disabled_impl, ::testing::NotNull());
  EXPECT_FALSE(disabled_impl->otel_metrics_enabled());
  EXPECT_FALSE(disabled->options().has<StandardOperationMetricsOption>());

  // With an already-empty `StandardOperationMetricsOption` and a non-null
  // `OTelMeterProviderOption`, `MakeAsyncConnection` returns the unwrapped
  // `AsyncConnectionImpl` with token tracking enabled for `StorageMetricsStub`.
  auto attempt_only_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*attempt_only_provider, GetMeter)
      .Times(2)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  std::shared_ptr<storage::AsyncConnection> const attempt_only =
      MakeAsyncConnection(
          pool.cq(),
          base()
              .set<storage_experimental::EnableOTelMetricsOption>(true)
              .set<OTelMeterProviderOption>(
                  opentelemetry::nostd::shared_ptr<
                      opentelemetry::metrics::MeterProvider>(
                      attempt_only_provider))
              .set<StandardOperationMetricsOption>(StandardOperationMetrics{}));
  ASSERT_THAT(attempt_only, ::testing::NotNull());
  auto* attempt_only_impl =
      dynamic_cast<AsyncConnectionImpl*>(attempt_only.get());
  ASSERT_THAT(attempt_only_impl, ::testing::NotNull());
  EXPECT_TRUE(attempt_only_impl->otel_metrics_enabled());
  EXPECT_FALSE(attempt_only->options().has<OTelMeterProviderOption>());

  // AttachGrpcStandardOperationMetrics snapshots OTelMeterProviderOption even
  // when null, and preserves an already-attached
  // StandardOperationMetricsOption.
  Options snapshot_opts =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<AuthorityOption>("unregistered-authority.invalid");
  StandardOperationMetrics const empty =
      AttachGrpcStandardOperationMetrics(snapshot_opts, {});
  EXPECT_EQ(empty.operation_metrics, nullptr);
  EXPECT_EQ(empty.payload_metrics, nullptr);
  EXPECT_TRUE(snapshot_opts.has<OTelMeterProviderOption>());
  EXPECT_EQ(snapshot_opts.get<OTelMeterProviderOption>(), nullptr);

  auto preset_provider = std::make_shared<MockMeterProvider>();
  // 2 for `preset_src_opts` + 2 each for `op_only` and `payload_only` stubs.
  EXPECT_CALL(*preset_provider, GetMeter)
      .Times(6)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  Options preset_src_opts =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(preset_provider));
  StandardOperationMetrics const preset =
      AttachGrpcStandardOperationMetrics(preset_src_opts, {});
  ASSERT_THAT(preset.operation_metrics, ::testing::NotNull());
  ASSERT_THAT(preset.payload_metrics, ::testing::NotNull());
  Options preset_opts =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(preset_provider))
          .set<StandardOperationMetricsOption>(preset);
  StandardOperationMetrics const reused =
      AttachGrpcStandardOperationMetrics(preset_opts, {});
  EXPECT_EQ(reused.operation_metrics, preset.operation_metrics);
  EXPECT_EQ(reused.payload_metrics, preset.payload_metrics);

  // Forwarding only operation_metrics or only payload_metrics still wraps when
  // the provider is non-null; explicit null provider clears the preset.
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider> const
      nostd_preset(preset_provider);
  StandardOperationMetrics op_only{preset.operation_metrics, nullptr};
  StandardOperationMetrics payload_only{nullptr, preset.payload_metrics};
  EXPECT_EQ(
      dynamic_cast<AsyncConnectionImpl*>(
          MakeAsyncConnection(
              pool.cq(),
              base()
                  .set<storage_experimental::EnableOTelMetricsOption>(true)
                  .set<OTelMeterProviderOption>(nostd_preset)
                  .set<StandardOperationMetricsOption>(std::move(op_only)))
              .get()),
      nullptr);
  EXPECT_EQ(
      dynamic_cast<AsyncConnectionImpl*>(
          MakeAsyncConnection(
              pool.cq(),
              base()
                  .set<storage_experimental::EnableOTelMetricsOption>(true)
                  .set<OTelMeterProviderOption>(nostd_preset)
                  .set<StandardOperationMetricsOption>(std::move(payload_only)))
              .get()),
      nullptr);
  EXPECT_NE(
      dynamic_cast<AsyncConnectionImpl*>(
          MakeAsyncConnection(
              pool.cq(),
              base()
                  .set<storage_experimental::EnableOTelMetricsOption>(true)
                  .set<OTelMeterProviderOption>({})
                  .set<StandardOperationMetricsOption>(preset))
              .get()),
      nullptr);

  // Disabled early return neither snapshots `OTelMeterProviderOption` nor
  // returns a preset `StandardOperationMetricsOption`.
  Options disabled_attach =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(false)
          .set<StandardOperationMetricsOption>(preset);
  StandardOperationMetrics const disabled_res =
      AttachGrpcStandardOperationMetrics(disabled_attach, {});
  EXPECT_EQ(disabled_res.operation_metrics, nullptr);
  EXPECT_EQ(disabled_res.payload_metrics, nullptr);
  EXPECT_FALSE(disabled_attach.has<OTelMeterProviderOption>());

  // Verify `AttachGrpcStandardOperationMetrics` passes `"grpc"` and normalized
  // `EndpointOption` as `server.address`.
  auto ops_counter = std::make_unique<
      google::cloud::testing_util::MockCounter<std::uint64_t>>();
  std::map<std::string, std::string> recorded_attrs;
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, ::testing::_, ::testing::_))
      .WillOnce([&](std::uint64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const&) {
        recorded_attrs = storage::testing::ExtractStringMetricAttrs(kv);
      });
  opentelemetry::nostd::shared_ptr<google::cloud::testing_util::MockMeter>
      op_meter = std::make_shared<google::cloud::testing_util::MockMeter>();
  EXPECT_CALL(*op_meter, CreateUInt64Counter(
                             ::testing::Eq("gcp.storage.client.operations"),
                             ::testing::_, ::testing::_))
      .WillOnce(Return(
          ::testing::ByMove(opentelemetry::nostd::unique_ptr<
                            opentelemetry::metrics::Counter<std::uint64_t>>(
              ops_counter.release()))));
  EXPECT_CALL(*op_meter, CreateDoubleHistogram)
      .WillOnce(Return(
          ::testing::ByMove(opentelemetry::nostd::unique_ptr<
                            opentelemetry::metrics::Histogram<double>>{})));
  auto label_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*label_provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              op_meter)))
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  Options label_opts =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<EndpointOption>("https://private.googleapis.com:8443")
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(label_provider));
  StandardOperationMetrics const label_metrics =
      AttachGrpcStandardOperationMetrics(label_opts, {});
  ASSERT_THAT(label_metrics.operation_metrics, ::testing::NotNull());
  ASSERT_THAT(label_metrics.payload_metrics, ::testing::NotNull());
  label_metrics.operation_metrics->RecordOperation(
      {"GetBucket", "AsyncClient::GetBucket",
       "google.storage.v2.Storage/GetBucket", "OK"},
      std::chrono::milliseconds(1), opentelemetry::context::Context{});
  EXPECT_EQ(recorded_attrs["rpc.system.name"], "grpc");
  EXPECT_EQ(recorded_attrs["server.address"], "private.googleapis.com");
}

#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
TEST_F(AsyncConnectionImplTest,
       MakeAsyncConnectionFreshAuthorityWithoutInjectedProvider) {
  testing_util::ScopedEnvironment otel_tracing(
      "GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING", std::nullopt);
  testing_util::ScopedEnvironment otel_metrics(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  testing_util::ScopedEnvironment otel_debug_metrics(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS", std::nullopt);
  testing_util::ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           std::nullopt);
  testing_util::ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);
  testing_util::ScopedEnvironment universe("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                           std::nullopt);
  testing_util::ScopedEnvironment project("GOOGLE_CLOUD_PROJECT", std::nullopt);

  std::string const authority = storage::testing::UniqueMetricsTestAuthority(
      "test-only-async-conn-fresh-authority");
  ASSERT_THAT(FindMeterProvider(authority), ::testing::IsNull());

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<storage::AsyncConnection> const conn = MakeAsyncConnection(
      pool.cq(),
      Options{}
          .set<UnifiedCredentialsOption>(MakeAccessTokenCredentials(
              "test-only-invalid",
              std::chrono::system_clock::now() + std::chrono::minutes(15)))
          .set<storage::ProjectIdOption>("test-only-project")
          .set<AuthorityOption>(authority)
          .set<GrpcNumChannelsOption>(1)
          .set<storage_experimental::EnableGrpcMetricsOption>(false)
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableOTelDebugMetricsOption>(false)
          .set<storage_experimental::GrpcMetricsPeriodOption>(
              std::chrono::hours(24)));
  storage::testing::ScopedMeterProviderShutdown<
      opentelemetry::sdk::metrics::MeterProvider> const
      shutdown(FindMeterProvider(authority));
  ASSERT_THAT(shutdown.provider(), ::testing::NotNull());
  ASSERT_THAT(conn, ::testing::NotNull());
  EXPECT_EQ(dynamic_cast<AsyncConnectionImpl*>(conn.get()), nullptr);
  EXPECT_FALSE(conn->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(conn->options().has<OTelMeterProviderOption>());
}
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

TEST_F(AsyncConnectionImplTest, PropagatesAttemptIdempotencyTokenOnRetry) {
  testing_util::ScopedEnvironment const env(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  std::string get_bucket_token;
  EXPECT_CALL(*mock, AsyncGetBucket)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::GetBucketRequest const&) {
        get_bucket_token = CheckInProcessToken(*context, options);
        return sequencer.PushBack("GetBucket(1)").then([](auto) {
          return StatusOr<google::storage::v2::Bucket>(TransientError());
        });
      })
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::GetBucketRequest const&) {
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                  get_bucket_token);
        return sequencer.PushBack("GetBucket(2)").then([](auto) {
          return make_status_or(google::storage::v2::Bucket{});
        });
      })
      // Client enabled + per-call disabled still propagates a token.
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::GetBucketRequest const&) {
        (void)CheckInProcessToken(*context, options);
        return make_ready_future(make_status_or(google::storage::v2::Bucket{}));
      })
      // Client disabled + per-call enabled omits the token.
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::GetBucketRequest const&) {
        EXPECT_FALSE(options->has<GrpcAttemptIdempotencyTokenOption>());
        return make_ready_future(make_status_or(google::storage::v2::Bucket{}));
      });

  std::string delete_token;
  EXPECT_CALL(*mock, AsyncDeleteObject)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::DeleteObjectRequest const&) {
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(*context);
        auto const it = metadata.find("x-goog-gcs-idempotency-token");
        EXPECT_NE(it, metadata.end());
        if (it != metadata.end()) delete_token = it->second;
        EXPECT_FALSE(delete_token.empty());
        EXPECT_NE(delete_token, get_bucket_token);
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                  delete_token);
        return sequencer.PushBack("DeleteObject(1)").then([](auto) {
          return TransientError();
        });
      })
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::DeleteObjectRequest const&) {
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                  delete_token);
        return sequencer.PushBack("DeleteObject(2)").then([](auto) {
          return Status{};
        });
      });

  EXPECT_CALL(*mock, AsyncRewriteObject)
      // Client enabled + per-call disabled still propagates a token.
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::RewriteObjectRequest const&) {
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(*context);
        auto const it = metadata.find("x-goog-gcs-idempotency-token");
        EXPECT_NE(it, metadata.end());
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        if (it != metadata.end() &&
            options->has<GrpcAttemptIdempotencyTokenOption>()) {
          EXPECT_FALSE(it->second.empty());
          EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                    it->second);
        }
        return make_ready_future(
            make_status_or(google::storage::v2::RewriteResponse{}));
      })
      // Client disabled + per-call enabled omits the token.
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::RewriteObjectRequest const&) {
        EXPECT_FALSE(options->has<GrpcAttemptIdempotencyTokenOption>());
        return make_ready_future(
            make_status_or(google::storage::v2::RewriteResponse{}));
      });

  std::vector<std::string> read_tokens;
  EXPECT_CALL(*mock, AsyncReadObject)
      .Times(5)
      .WillRepeatedly([&](CompletionQueue const&,
                          std::shared_ptr<grpc::ClientContext> const& context,
                          google::cloud::internal::ImmutableOptions const&
                              options,
                          google::storage::v2::ReadObjectRequest const&) {
        std::string const token = CheckInProcessToken(*context, options);
        bool const is_first_attempt = read_tokens.empty();
        read_tokens.push_back(token);
        auto stream =
            std::make_unique<storage::testing::MockAsyncObjectMediaStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([is_first_attempt] {
          return make_ready_future(
              is_first_attempt
                  ? TransientError()
                  : Status(StatusCode::kPermissionDenied, "denied"));
        });
        return std::unique_ptr<google::cloud::internal::AsyncStreamingReadRpc<
            google::storage::v2::ReadObjectResponse>>(std::move(stream));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  Options const enabled =
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(true);
  Options const disabled =
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(false);
  std::shared_ptr<storage::AsyncConnection> connection =
      MakeTestConnection(pool.cq(), mock, enabled);
  std::shared_ptr<storage::AsyncConnection> disabled_connection =
      MakeTestConnection(pool.cq(), mock, disabled);

  google::storage::v2::GetBucketRequest get_req;
  get_req.set_name("projects/_/buckets/test-bucket");
  future<StatusOr<google::storage::v2::Bucket>> get_future =
      connection->GetBucket({get_req, TestOptions(enabled)});
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "GetBucket(1)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "GetBucket(2)");
  next.first.set_value(true);
  EXPECT_STATUS_OK(get_future.get());

  // Conflicting per-call options follow the client-level setting.
  EXPECT_STATUS_OK(
      connection->GetBucket({get_req, TestOptions(disabled)}).get());
  EXPECT_STATUS_OK(
      disabled_connection->GetBucket({get_req, TestOptions(enabled)}).get());
  EXPECT_STATUS_OK(
      connection
          ->RewriteObject({google::storage::v2::RewriteObjectRequest{},
                           TestOptions(disabled)})
          ->Iterate()
          .get());
  EXPECT_STATUS_OK(
      disabled_connection
          ->RewriteObject({google::storage::v2::RewriteObjectRequest{},
                           TestOptions(enabled)})
          ->Iterate()
          .get());

  google::storage::v2::DeleteObjectRequest del_req;
  del_req.set_bucket("projects/_/buckets/test-bucket");
  del_req.set_object("test-object");
  del_req.set_generation(1);
  future<Status> del_future =
      connection->DeleteObject({std::move(del_req), TestOptions(enabled)});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "DeleteObject(1)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "DeleteObject(2)");
  next.first.set_value(true);
  EXPECT_STATUS_OK(del_future.get());

  // `ReadObject()` sets the token before `MakeImmutableOptions()`, and a
  // single reader factory reuses one token across retries and mid-stream
  // resumes while a second factory gets a fresh token.
  google::storage::v2::ReadObjectRequest read_req;
  read_req.set_bucket("projects/_/buckets/test-bucket");
  read_req.set_object("test-object");
  StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
      connection->ReadObject({read_req, TestOptions(disabled)}).get();
  ASSERT_STATUS_OK(reader);
  EXPECT_THAT(
      (*reader)->Read().get(),
      ::testing::VariantWith<Status>(StatusIs(StatusCode::kPermissionDenied)));
  auto impl = std::make_shared<AsyncConnectionImpl>(pool.cq(), nullptr, mock,
                                                    TestOptions(enabled));
  AsyncReaderConnectionFactory factory1 = impl->MakeReaderConnectionFactory(
      internal::MakeImmutableOptions(TestOptions(enabled)), read_req,
      storage::internal::CreateNullHashFunction());
  AsyncReaderConnectionFactory factory2 = impl->MakeReaderConnectionFactory(
      internal::MakeImmutableOptions(TestOptions(enabled)), std::move(read_req),
      storage::internal::CreateNullHashFunction());
  impl.reset();
  EXPECT_THAT(factory1(storage::Generation{}, 0).get(),
              StatusIs(StatusCode::kPermissionDenied));
  EXPECT_THAT(factory1(storage::Generation{}, 1024).get(),
              StatusIs(StatusCode::kPermissionDenied));
  EXPECT_THAT(factory2(storage::Generation{}, 0).get(),
              StatusIs(StatusCode::kPermissionDenied));
  ASSERT_EQ(read_tokens.size(), 5U);
  EXPECT_EQ(read_tokens[0], read_tokens[1]);
  EXPECT_NE(read_tokens[1], read_tokens[2]);
  EXPECT_EQ(read_tokens[2], read_tokens[3]);
  EXPECT_NE(read_tokens[3], read_tokens[4]);
}

TEST_F(AsyncConnectionImplTest,
       PropagatesAttemptIdempotencyTokenAcrossRemainingRpcs) {
  testing_util::ScopedEnvironment const env(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  auto mock = std::make_shared<storage::testing::MockStorageStub>();

  auto check_wire_token =
      [&](grpc::ClientContext& context,
          google::cloud::internal::ImmutableOptions const& options) {
        std::multimap<std::string, std::string> const metadata =
            GetMetadata(context);
        auto const it = metadata.find("x-goog-gcs-idempotency-token");
        EXPECT_NE(it, metadata.end());
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        if (it != metadata.end() &&
            options->has<GrpcAttemptIdempotencyTokenOption>()) {
          EXPECT_FALSE(it->second.empty());
          EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                    it->second);
        }
      };

  EXPECT_CALL(*mock, AsyncWriteObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        check_wire_token(*context, options);
        auto stream =
            std::make_unique<storage::testing::MockAsyncInsertStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(
              StatusOr<google::storage::v2::WriteObjectResponse>(
                  PermanentError()));
        });
        return stream;
      });
  EXPECT_CALL(*mock, AsyncComposeObject)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::ComposeObjectRequest const&) {
        check_wire_token(*context, options);
        return make_ready_future(
            StatusOr<google::storage::v2::Object>(PermanentError()));
      });
  std::string start_resumable_token;
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::StartResumableWriteRequest const&) {
        start_resumable_token = CheckInProcessToken(*context, options);
        google::storage::v2::StartResumableWriteResponse resp;
        resp.set_upload_id("upload-id-1");
        return make_ready_future(make_status_or(std::move(resp)));
      });
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::QueryWriteStatusRequest const&) {
        (void)CheckInProcessToken(*context, options);
        return make_ready_future(
            StatusOr<google::storage::v2::QueryWriteStatusResponse>(
                PermanentError()));
      });
  std::string bidi_write_token;
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        bidi_write_token = CheckInProcessToken(*context, options);
        auto stream = std::make_unique<
            storage::testing::MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(PermanentError());
        });
        return stream;
      });

  std::vector<std::string> open_tokens;
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .Times(3)
      .WillRepeatedly([&](CompletionQueue const&,
                          std::shared_ptr<grpc::ClientContext> const& context,
                          google::cloud::internal::ImmutableOptions const&
                              options) {
        bool const is_first = open_tokens.empty();
        open_tokens.push_back(CheckInProcessToken(*context, options));
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([is_first] {
          return make_ready_future(is_first ? TransientError()
                                            : PermanentError());
        });
        return stream;
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  Options const enabled =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableReadHedgingOption>(false);
  Options const call_opts = TestOptions(enabled);
  std::shared_ptr<storage::AsyncConnection> connection =
      MakeTestConnection(pool.cq(), mock, enabled);

  EXPECT_THAT(connection
                  ->InsertObject({google::storage::v2::WriteObjectRequest{},
                                  storage::WritePayload("data"), call_opts})
                  .get(),
              StatusIs(PermanentError().code()));
  EXPECT_THAT(connection
                  ->ComposeObject(
                      {google::storage::v2::ComposeObjectRequest{}, call_opts})
                  .get(),
              StatusIs(PermanentError().code()));
  EXPECT_THAT(
      connection
          ->StartUnbufferedUpload(
              {google::storage::v2::StartResumableWriteRequest{}, call_opts})
          .get(),
      StatusIs(PermanentError().code()));
  EXPECT_FALSE(start_resumable_token.empty());
  EXPECT_FALSE(bidi_write_token.empty());
  EXPECT_NE(start_resumable_token, bidi_write_token);
  EXPECT_THAT(
      connection
          ->ResumeUnbufferedUpload(
              {google::storage::v2::QueryWriteStatusRequest{}, call_opts})
          .get(),
      StatusIs(PermanentError().code()));
  EXPECT_THAT(
      connection->Open({google::storage::v2::BidiReadObjectSpec{}, call_opts})
          .get(),
      StatusIs(PermanentError().code()));
  EXPECT_THAT(
      connection->Open({google::storage::v2::BidiReadObjectSpec{}, call_opts})
          .get(),
      StatusIs(PermanentError().code()));
  ASSERT_EQ(open_tokens.size(), 3U);
  EXPECT_EQ(open_tokens[0], open_tokens[1]);
  EXPECT_NE(open_tokens[1], open_tokens[2]);
}

TEST_F(AsyncConnectionImplTest,
       PropagatesDistinctAttemptTokensAcrossHedgedOpenBranches) {
  testing_util::ScopedEnvironment const env(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  auto hedge_mock = std::make_shared<storage::testing::MockStorageStub>();
  auto mock_cq = std::make_shared<testing_util::MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillRepeatedly([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  CompletionQueue hedge_cq(mock_cq);
  promise<bool> primary_start;
  std::vector<std::string> hedge_tokens;
  EXPECT_CALL(*hedge_mock, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        hedge_tokens.push_back(CheckInProcessToken(*context, options));
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return primary_start.get_future();
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(PermanentError());
        });
        return stream;
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        hedge_tokens.push_back(CheckInProcessToken(*context, options));
        primary_start.set_value(false);
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(PermanentError());
        });
        return stream;
      });
  Options const hedge_opts = TestOptions(
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::MaxReadHedgesOption>(1)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(0))
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(0))
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(0).clone()));
  std::shared_ptr<storage::AsyncConnection> hedge_conn =
      MakeAsyncConnection(hedge_cq, hedge_mock, hedge_opts);
  EXPECT_THAT(
      hedge_conn->Open({google::storage::v2::BidiReadObjectSpec{}, hedge_opts})
          .get(),
      StatusIs(PermanentError().code()));
  ASSERT_EQ(hedge_tokens.size(), 2U);
  EXPECT_NE(hedge_tokens[0], hedge_tokens[1]);
}

TEST_F(AsyncConnectionImplTest,
       PropagatesFreshAttemptTokenOnSubsequentOpenStream) {
  testing_util::ScopedEnvironment const env(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  // `MakeSubsequentStream()` outlives `AsyncConnectionImpl` safely via the
  // shared ID generator and mints a fresh tracking token per subsequent open.
  AsyncSequencer<bool> subsequent_seq;
  auto subsequent_mock = std::make_shared<storage::testing::MockStorageStub>();
  std::vector<std::string> subsequent_tokens;
  EXPECT_CALL(*subsequent_mock, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        subsequent_tokens.push_back(CheckInProcessToken(*context, options));
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Write).WillRepeatedly([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Read)
            .WillOnce([] {
              return make_ready_future(std::make_optional(
                  google::storage::v2::BidiReadObjectResponse{}));
            })
            .WillOnce([&subsequent_seq] {
              return subsequent_seq.PushBack("Read").then([](auto) {
                return std::optional<
                    google::storage::v2::BidiReadObjectResponse>();
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(0));
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(Status{});
        });
        return stream;
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        subsequent_tokens.push_back(CheckInProcessToken(*context, options));
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(PermanentError());
        });
        return stream;
      });

  auto subsequent_cq =
      std::make_shared<testing_util::MockCompletionQueueImpl>();
  EXPECT_CALL(*subsequent_cq, RunAsyncOrInline)
      .WillRepeatedly(
          [](std::unique_ptr<google::cloud::internal::RunAsyncBase> f) {
            f->exec();
          });
  Options const subsequent_opts = TestOptions(
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableReadHedgingOption>(false)
          .set<storage::EnableMultiStreamOptimizationOption>(true)
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(0)));
  std::shared_ptr<storage::AsyncConnection> subsequent_conn =
      MakeAsyncConnection(CompletionQueue(subsequent_cq), subsequent_mock,
                          subsequent_opts);
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> opened =
      subsequent_conn
          ->Open({google::storage::v2::BidiReadObjectSpec{}, subsequent_opts})
          .get();
  ASSERT_STATUS_OK(opened);
  std::shared_ptr<storage::ObjectDescriptorConnection> descriptor =
      *std::move(opened);
  std::unique_ptr<storage::AsyncReaderConnection> active_range =
      descriptor->Read({0, 100});
  subsequent_conn.reset();
  descriptor->MakeSubsequentStream();
  ASSERT_EQ(subsequent_tokens.size(), 2U);
  EXPECT_NE(subsequent_tokens[0], subsequent_tokens[1]);

  std::pair<promise<bool>, std::string> parked_read =
      subsequent_seq.PopFrontWithName();
  EXPECT_EQ(parked_read.second, "Read");
  descriptor.reset();
  parked_read.first.set_value(false);
  active_range.reset();
}

TEST_F(AsyncConnectionImplTest, PropagatesAttemptTokenAcrossOpenStreamResumes) {
  testing_util::ScopedEnvironment const env(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  // Transient stream failure preserves the failed stream's tracking token on
  // resume; a clean close reopens with a fresh token, and a resume-policy
  // retry after that clean reopen fails transiently reuses the reopen's token.
  AsyncSequencer<bool> resume_seq;
  auto resume_mock = std::make_shared<storage::testing::MockStorageStub>();
  std::vector<std::string> resume_tokens;
  EXPECT_CALL(*resume_mock, AsyncBidiReadObject)
      // Stream 1: opens, then fails transiently.
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        resume_tokens.push_back(CheckInProcessToken(*context, options));
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Write).WillRepeatedly([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Read)
            .WillOnce([] {
              return make_ready_future(std::make_optional(
                  google::storage::v2::BidiReadObjectResponse{}));
            })
            .WillOnce([&resume_seq] {
              return resume_seq.PushBack("Read(1)").then([](auto) {
                return std::optional<
                    google::storage::v2::BidiReadObjectResponse>();
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(0));
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(TransientError());
        });
        return stream;
      })
      // Stream 2 (transient failure resume): keeps Stream 1's token, then ends
      // cleanly with OK.
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        resume_tokens.push_back(CheckInProcessToken(*context, options));
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Write).WillRepeatedly([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Read)
            .WillOnce([] {
              return make_ready_future(std::make_optional(
                  google::storage::v2::BidiReadObjectResponse{}));
            })
            .WillOnce([&resume_seq] {
              return resume_seq.PushBack("Read(2)").then([](auto) {
                return std::optional<
                    google::storage::v2::BidiReadObjectResponse>();
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(0));
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(Status{});
        });
        return stream;
      })
      // Stream 3 (clean idle reopen): gets a fresh token distinct from Stream
      // 1/2, then fails transiently so the resume policy retries it.
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        resume_tokens.push_back(CheckInProcessToken(*context, options));
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(TransientError());
        });
        return stream;
      })
      // Stream 4 (retry of the failed clean reopen): reuses Stream 3's token.
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        resume_tokens.push_back(CheckInProcessToken(*context, options));
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(PermanentError());
        });
        return stream;
      });
  auto resume_cq = std::make_shared<testing_util::MockCompletionQueueImpl>();
  EXPECT_CALL(*resume_cq, RunAsyncOrInline)
      .WillRepeatedly(
          [](std::unique_ptr<google::cloud::internal::RunAsyncBase> f) {
            f->exec();
          });
  Options const resume_opts = TestOptions(
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableReadHedgingOption>(false)
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(0))
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(0).clone())
          .set<storage::ResumePolicyOption>(
              storage::LimitedErrorCountResumePolicy(2)));
  std::shared_ptr<storage::AsyncConnection> resume_conn =
      MakeAsyncConnection(CompletionQueue(resume_cq), resume_mock, resume_opts);
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> resume_opened =
      resume_conn
          ->Open({google::storage::v2::BidiReadObjectSpec{}, resume_opts})
          .get();
  ASSERT_STATUS_OK(resume_opened);
  std::shared_ptr<storage::ObjectDescriptorConnection> resume_descriptor =
      *std::move(resume_opened);
  std::pair<promise<bool>, std::string> r1 = resume_seq.PopFrontWithName();
  EXPECT_EQ(r1.second, "Read(1)");
  r1.first.set_value(false);
  std::pair<promise<bool>, std::string> r2 = resume_seq.PopFrontWithName();
  EXPECT_EQ(r2.second, "Read(2)");
  r2.first.set_value(false);
  resume_descriptor.reset();
  ASSERT_EQ(resume_tokens.size(), 4U);
  EXPECT_EQ(resume_tokens[0], resume_tokens[1]);
  EXPECT_NE(resume_tokens[1], resume_tokens[2]);
  EXPECT_EQ(resume_tokens[2], resume_tokens[3]);
}

TEST_F(AsyncConnectionImplTest, OmitsAttemptTokenOnOpenWhenMetricsDisabled) {
  testing_util::ScopedEnvironment const env(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  // Metrics-disabled client ignores per-call `EnableOTelMetricsOption(true)`
  // on `Open()`.
  auto disabled_open_mock =
      std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*disabled_open_mock, AsyncBidiReadObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const& options) {
        EXPECT_FALSE(options->has<GrpcAttemptIdempotencyTokenOption>());
        auto stream =
            std::make_unique<storage::testing::MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(false);
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(PermanentError());
        });
        return stream;
      });
  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  Options const call_opts = TestOptions(
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableReadHedgingOption>(false));
  Options const disabled_open_opts = TestOptions(
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(false)
          .set<storage_experimental::EnableReadHedgingOption>(false));
  std::shared_ptr<storage::AsyncConnection> disabled_open_conn =
      MakeTestConnection(pool.cq(), disabled_open_mock, disabled_open_opts);
  EXPECT_THAT(disabled_open_conn
                  ->Open({google::storage::v2::BidiReadObjectSpec{}, call_opts})
                  .get(),
              StatusIs(PermanentError().code()));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

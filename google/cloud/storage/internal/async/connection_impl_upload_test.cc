// Copyright 2024 Google LLC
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

#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/internal/async/connection_impl.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_resume_policy.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::MockAsyncBidiWriteObjectStream;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::google::protobuf::TextFormat;
using ::testing::VariantWith;

using AsyncBidiWriteObjectStream = ::google::cloud::AsyncStreamingReadWriteRpc<
    google::storage::v2::BidiWriteObjectRequest,
    google::storage::v2::BidiWriteObjectResponse>;

class AsyncConnectionImplTest : public ::testing::Test {
 protected:
  std::multimap<std::string, std::string> GetMetadata(
      grpc::ClientContext& context) {
    return validate_metadata_fixture_.GetMetadata(context);
  }

 private:
  ValidateMetadataFixture validate_metadata_fixture_;
};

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

std::unique_ptr<AsyncBidiWriteObjectStream> MakeErrorBidiWriteStream(
    AsyncSequencer<bool>& sequencer, Status const& status) {
  auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
  EXPECT_CALL(*stream, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&, status] {
    return sequencer.PushBack("Finish").then([status](auto) { return status; });
  });
  return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
}

auto TestProtoObject() {
  auto constexpr kText = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    name: "test-object"
    generation: 123456
    size: 4096
  )pb";
  auto object = google::storage::v2::Object{};
  EXPECT_TRUE(TextFormat::ParseFromString(kText, &object));
  return object;
}

google::storage::v2::QueryWriteStatusRequest TestResumeRequest() {
  // The placeholder values in `common_object_request_params` are just canaries
  // to verify the full request is passed along.
  auto constexpr kRequestText = R"pb(
    upload_id: "test-upload-id"
    common_object_request_params {
      encryption_algorithm: "test-ea"
      encryption_key_bytes: "test-ekb"
      encryption_key_sha256_bytes: "test-eksb"
    }
  )pb";
  google::storage::v2::QueryWriteStatusRequest request;
  EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  return request;
}

TEST_F(AsyncConnectionImplTest, StartUnbufferedUpload) {
  auto constexpr kExpectedRequest = R"pb(
    write_object_spec {
      resource {
        bucket: "test-only-invalid"
        name: "test-object"
        content_type: "text/plain"
      }
      if_generation_match: 123
    }
  )pb";
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .WillOnce([&] {
        return sequencer.PushBack("StartResumableWrite(1)").then([](auto) {
          return StatusOr<google::storage::v2::StartResumableWriteResponse>(
              TransientError());
        });
      })
      .WillOnce(
          [&](auto&, auto const& context, auto,
              google::storage::v2::StartResumableWriteRequest const& request) {
            EXPECT_EQ(context->deadline(),
                      std::chrono::system_clock::time_point::max());
            auto expected = google::storage::v2::StartResumableWriteRequest{};
            EXPECT_TRUE(
                TextFormat::ParseFromString(kExpectedRequest, &expected));
            EXPECT_THAT(request, IsProtoEqual(expected));
            return sequencer.PushBack("StartResumableWrite(2)").then([](auto) {
              auto response =
                  google::storage::v2::StartResumableWriteResponse{};
              response.set_upload_id("test-upload-id");
              return make_status_or(response);
            });
          });
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce(
          [&] { return MakeErrorBidiWriteStream(sequencer, TransientError()); })
      .WillOnce([&]() {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
                  EXPECT_TRUE(request.has_upload_id());
                  EXPECT_EQ(request.upload_id(), "test-upload-id");
                  EXPECT_FALSE(wopt.is_last_message());
                  return sequencer.PushBack("Write");
                })
            .WillOnce(
                [&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
                  EXPECT_FALSE(request.has_upload_id());
                  EXPECT_TRUE(request.finish_write());
                  EXPECT_TRUE(request.has_object_checksums());
                  EXPECT_TRUE(wopt.is_last_message());
                  return sequencer.PushBack("Write");
                });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&] {
              return sequencer.PushBack("Read1").then([](auto) {
                auto response = google::storage::v2::BidiWriteObjectResponse{};
                response.mutable_resource()->set_bucket(
                    "projects/_/buckets/test-bucket");
                response.mutable_resource()->set_name("test-object");
                response.mutable_resource()->set_generation(123456);
                return std::make_optional(std::move(response));
              });
            })
            .WillOnce([&] {
              return sequencer.PushBack("Read2").then([](auto) {
                return std::optional<
                    google::storage::v2::BidiWriteObjectResponse>();
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status{}; });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  // We will configure the connection to use disable timeouts, this is just used
  // for the retry loop backoff timers.
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillRepeatedly([&sequencer](auto d) {
    auto deadline =
        std::chrono::system_clock::now() +
        std::chrono::duration_cast<std::chrono::system_clock::duration>(d);
    return sequencer.PushBack("MakeRelativeTimer").then([deadline](auto f) {
      if (f.get()) return make_status_or(deadline);
      return StatusOr<std::chrono::system_clock::time_point>(
          Status(StatusCode::kCancelled, "cancelled"));
    });
  });
  auto connection =
      MakeTestConnection(CompletionQueue(mock_cq), mock,
                         Options{}.set<storage::TransferStallTimeoutOption>(
                             std::chrono::seconds(0)));
  auto request = google::storage::v2::StartResumableWriteRequest{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending = connection->StartUnbufferedUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StartResumableWrite(1)");
  next.first.set_value(true);

  // The retry loop should start a backoff timer.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "MakeRelativeTimer");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StartResumableWrite(2)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // The first stream fails

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(false);

  // The retry loop should start a backoff timer.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "MakeRelativeTimer");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(writer->UploadId(), "test-upload-id");
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), 0);

  auto w1 = writer->Write({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  EXPECT_STATUS_OK(w1.get());

  auto w2 = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto response = w2.get();
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "projects/_/buckets/test-bucket");
  EXPECT_EQ(response->name(), "test-object");
  EXPECT_EQ(response->generation(), 123456);

  writer.reset();
}

TEST_F(AsyncConnectionImplTest, UnbufferedUploadNewUploadWithTimeout) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .WillOnce([&sequencer](
                    CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const&,
                    google::storage::v2::StartResumableWriteRequest const&) {
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        return sequencer.PushBack("StartResumableWrite").then([](auto) {
          auto response = google::storage::v2::StartResumableWriteResponse{};
          response.set_upload_id("test-upload-id");
          return make_status_or(response);
        });
      });
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&]() {
    auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
    EXPECT_CALL(*stream, Start).WillOnce([&sequencer] {
      return sequencer.PushBack("Start");
    });
    EXPECT_CALL(*stream, Write).WillOnce([&sequencer] {
      return sequencer.PushBack("Write");
    });
    EXPECT_CALL(*stream, Read)
        .WillOnce([&sequencer] {
          return sequencer.PushBack("Read1").then([](auto) {
            auto response = google::storage::v2::BidiWriteObjectResponse{};
            response.mutable_resource()->set_bucket(
                "projects/_/buckets/test-bucket");
            response.mutable_resource()->set_name("test-object");
            response.mutable_resource()->set_generation(123456);
            return std::make_optional(std::move(response));
          });
        })
        .WillOnce([&sequencer] {
          return sequencer.PushBack("Read2").then([](auto) {
            return std::optional<
                google::storage::v2::BidiWriteObjectResponse>();
          });
        });
    EXPECT_CALL(*stream, Cancel).Times(1);
    EXPECT_CALL(*stream, Finish).WillOnce([&sequencer] {
      return sequencer.PushBack("Finish").then([](auto) { return Status{}; });
    });
    return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  // We will configure the connection to use 1 second timeouts.
  EXPECT_CALL(*mock_cq, MakeRelativeTimer(
                            std::chrono::nanoseconds(std::chrono::seconds(1))))
      .WillRepeatedly([&sequencer](auto d) {
        auto deadline =
            std::chrono::system_clock::now() +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(d);
        return sequencer.PushBack("MakeRelativeTimer").then([deadline](auto f) {
          if (f.get()) return make_status_or(deadline);
          return StatusOr<std::chrono::system_clock::time_point>(
              Status(StatusCode::kCancelled, "cancelled"));
        });
      });
  auto connection = MakeTestConnection(
      CompletionQueue(mock_cq), mock,
      Options{}
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(1))
          .set<storage::TransferStallMinimumRateOption>(2 * 1024 * 1024L));

  auto pending = connection->StartUnbufferedUpload(
      {google::storage::v2::StartResumableWriteRequest{},
       connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StartResumableWrite");
  next.first.set_value(true);

  auto timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "MakeRelativeTimer");
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  timer.first.set_value(false);  // simulate a cancelled timer.
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(writer->UploadId(), "test-upload-id");
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), 0);

  auto w2 = writer->Finalize({});
  timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "MakeRelativeTimer");
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  timer.first.set_value(false);  // simulate a cancelled timer.
  next.first.set_value(true);
  timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "MakeRelativeTimer");
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read1");
  timer.first.set_value(false);  // simulate a cancelled timer.
  next.first.set_value(true);
  timer = sequencer.PopFrontWithName();
  EXPECT_EQ(timer.second, "MakeRelativeTimer");
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read2");
  timer.first.set_value(false);  // simulate a cancelled timer.
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto response = w2.get();
  ASSERT_STATUS_OK(response);

  writer.reset();
}

class MockAsyncBidiWriteObjectStreamLifetime
    : public MockAsyncBidiWriteObjectStream {
 public:
  explicit MockAsyncBidiWriteObjectStreamLifetime(std::function<void()> dtor)
      : dtor_(std::move(dtor)) {}
  ~MockAsyncBidiWriteObjectStreamLifetime() override { dtor_(); }

 private:
  std::function<void()> dtor_ = []() {};
};

TEST_F(AsyncConnectionImplTest, BidiStreamLifetime) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncStartResumableWrite).WillOnce([&sequencer] {
    return sequencer.PushBack("StartResumableWrite").then([](auto) {
      auto response = google::storage::v2::StartResumableWriteResponse{};
      response.set_upload_id("test-upload-id");
      return make_status_or(response);
    });
  });
  ::testing::MockFunction<void()> dtor;
  EXPECT_CALL(dtor, Call).WillRepeatedly([&sequencer]() {
    sequencer.PushBack("Stream::Dtor");
  });
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&]() {
    auto stream = std::make_unique<MockAsyncBidiWriteObjectStreamLifetime>(
        dtor.AsStdFunction());
    EXPECT_CALL(*stream, Start).WillOnce([&sequencer] {
      return sequencer.PushBack("Start");
    });
    EXPECT_CALL(*stream, Finish).WillOnce([&sequencer] {
      return sequencer.PushBack("Finish").then(
          [](auto) { return PermanentError(); });
    });
    return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  // We will configure the connection to use 1 second timeouts.
  EXPECT_CALL(*mock_cq, MakeRelativeTimer(
                            std::chrono::nanoseconds(std::chrono::seconds(1))))
      .WillRepeatedly([&sequencer](auto d) {
        auto deadline =
            std::chrono::system_clock::now() +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(d);
        return sequencer.PushBack("MakeRelativeTimer").then([deadline](auto f) {
          if (f.get()) return make_status_or(deadline);
          return StatusOr<std::chrono::system_clock::time_point>(
              Status(StatusCode::kCancelled, "cancelled"));
        });
      });
  auto connection =
      MakeTestConnection(CompletionQueue(mock_cq), mock,
                         Options{}.set<storage::TransferStallTimeoutOption>(
                             std::chrono::seconds(0)));

  auto pending = connection->StartUnbufferedUpload(
      {google::storage::v2::StartResumableWriteRequest{},
       connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StartResumableWrite");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // simulate a Start() failure (e.g. timeout)

  auto finish = sequencer.PopFrontWithName();
  EXPECT_EQ(finish.second, "Finish");
  // The dtor should wait until Finish() completes
  ASSERT_TRUE(sequencer.empty());
  finish.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Stream::Dtor");
  next.first.set_value(false);

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, ResumeUnbufferedUpload) {
  // The placeholder values in the `common_object_request_params` are just
  // canaries to verify the full request is passed along.
  auto constexpr kRequestText = R"pb(
    upload_id: "test-upload-id"
    common_object_request_params {
      encryption_algorithm: "test-ea"
      encryption_key_bytes: "test-ekb"
      encryption_key_sha256_bytes: "test-eksb"
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce([&] {
        return sequencer.PushBack("QueryWriteStatus(1)").then([](auto) {
          return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
              TransientError());
        });
      })
      .WillOnce(
          [&](auto&, auto const& context, auto,
              google::storage::v2::QueryWriteStatusRequest const& request) {
            EXPECT_LT(context->deadline(),
                      std::chrono::system_clock::time_point::max());
            auto expected = google::storage::v2::QueryWriteStatusRequest{};
            EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &expected));
            EXPECT_THAT(request, IsProtoEqual(expected));

            return sequencer.PushBack("QueryWriteStatus(2)").then([](auto) {
              auto response = google::storage::v2::QueryWriteStatusResponse{};
              response.set_persisted_size(16384);
              return make_status_or(response);
            });
          });
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce(
          [&] { return MakeErrorBidiWriteStream(sequencer, TransientError()); })
      .WillOnce([&]() {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
                  EXPECT_TRUE(request.has_upload_id());
                  EXPECT_EQ(request.upload_id(), "test-upload-id");
                  EXPECT_FALSE(wopt.is_last_message());
                  return sequencer.PushBack("Write");
                })
            .WillOnce(
                [&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
                  EXPECT_FALSE(request.has_upload_id());
                  EXPECT_TRUE(request.finish_write());
                  EXPECT_TRUE(request.has_object_checksums());
                  EXPECT_TRUE(wopt.is_last_message());
                  return sequencer.PushBack("Write");
                });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&] {
              return sequencer.PushBack("Read1").then([](auto) {
                auto response = google::storage::v2::BidiWriteObjectResponse{};
                response.mutable_resource()->set_bucket(
                    "projects/_/buckets/test-bucket");
                response.mutable_resource()->set_name("test-object");
                response.mutable_resource()->set_generation(123456);
                return std::make_optional(std::move(response));
              });
            })
            .WillOnce([&] {
              return sequencer.PushBack("Read2").then([](auto) {
                return std::optional<
                    google::storage::v2::BidiWriteObjectResponse>();
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status{}; });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::QueryWriteStatusRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->ResumeUnbufferedUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(1)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(2)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // The first stream fails

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(writer->UploadId(), "test-upload-id");
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), 16384);

  auto w1 = writer->Write({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  EXPECT_STATUS_OK(w1.get());

  auto w2 = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto response = w2.get();
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "projects/_/buckets/test-bucket");
  EXPECT_EQ(response->name(), "test-object");
  EXPECT_EQ(response->generation(), 123456);

  writer.reset();
}

TEST_F(AsyncConnectionImplTest, ResumeUnbufferedUploadFinalized) {
  auto constexpr kRequestText = R"pb(
    upload_id: "test-upload-id"
    common_object_request_params {
      encryption_algorithm: "test-ea"
      encryption_key_bytes: "test-ekb"
      encryption_key_sha256_bytes: "test-eksb"
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce([&] {
        return sequencer.PushBack("QueryWriteStatus(1)").then([](auto) {
          return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
              TransientError());
        });
      })
      .WillOnce(
          [&](auto&, auto, auto,
              google::storage::v2::QueryWriteStatusRequest const& request) {
            auto expected = google::storage::v2::QueryWriteStatusRequest{};
            EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &expected));
            EXPECT_THAT(request, IsProtoEqual(expected));

            return sequencer.PushBack("QueryWriteStatus(2)").then([](auto) {
              auto response = google::storage::v2::QueryWriteStatusResponse{};
              *response.mutable_resource() = TestProtoObject();
              return make_status_or(response);
            });
          });
  EXPECT_CALL(*mock, AsyncBidiWriteObject).Times(0);

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::QueryWriteStatusRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->ResumeUnbufferedUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(1)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(2)");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(writer->UploadId(), "test-upload-id");
  EXPECT_THAT(writer->PersistedState(),
              VariantWith<google::storage::v2::Object>(
                  IsProtoEqual(TestProtoObject())));

  writer.reset();
}

TEST_F(AsyncConnectionImplTest,
       UnbufferedUploadTooManyTransientsOnStartResumableWrite) {
  testing_util::ScopedEnvironment const env(
      "GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  std::vector<std::string> tokens;
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .Times(3)
      .WillRepeatedly(
          [&](CompletionQueue&,
              std::shared_ptr<grpc::ClientContext> const& context,
              google::cloud::internal::ImmutableOptions const& options,
              google::storage::v2::StartResumableWriteRequest const&) {
            EXPECT_THAT(GetMetadata(*context),
                        testing::Not(testing::Contains(
                            testing::Key("x-goog-gcs-idempotency-token"))));
            EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
            if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
              tokens.push_back(
                  options->get<GrpcAttemptIdempotencyTokenOption>());
            }
            return sequencer.PushBack("StartResumableWrite").then([](auto) {
              return StatusOr<google::storage::v2::StartResumableWriteResponse>(
                  TransientError());
            });
          });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  Options const enabled =
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(true);
  auto connection = MakeTestConnection(pool.cq(), mock, enabled);
  auto pending = connection->StartUnbufferedUpload(
      {google::storage::v2::StartResumableWriteRequest{},
       connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "StartResumableWrite");
    next.first.set_value(false);
  }

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(TransientError().code()));
  ASSERT_EQ(tokens.size(), 3U);
  EXPECT_FALSE(tokens[0].empty());
  EXPECT_EQ(tokens[0], tokens[1]);
  EXPECT_EQ(tokens[1], tokens[2]);

  // Metrics-disabled client omits the token.
  auto disabled_mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*disabled_mock, AsyncStartResumableWrite)
      .WillOnce([](CompletionQueue&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const& options,
                   google::storage::v2::StartResumableWriteRequest const&) {
        EXPECT_FALSE(options->has<GrpcAttemptIdempotencyTokenOption>());
        return make_ready_future(
            StatusOr<google::storage::v2::StartResumableWriteResponse>(
                PermanentError()));
      });
  auto disabled_conn = MakeTestConnection(
      pool.cq(), disabled_mock,
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(false));
  EXPECT_THAT(disabled_conn
                  ->StartUnbufferedUpload(
                      {google::storage::v2::StartResumableWriteRequest{},
                       disabled_conn->options()})
                  .get(),
              StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest,
       UnbufferedUploadPermanentErrorOnStartResumableWrite) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncStartResumableWrite).WillOnce([&] {
    return sequencer.PushBack("StartResumableWrite").then([](auto) {
      return StatusOr<google::storage::v2::StartResumableWriteResponse>(
          PermanentError());
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->StartUnbufferedUpload(
      {google::storage::v2::StartResumableWriteRequest{},
       connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StartResumableWrite");
  next.first.set_value(false);

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, ResumeUnbufferedUploadTooManyTransients) {
  testing_util::ScopedEnvironment const env(
      "GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  std::vector<std::string> tokens;
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .Times(3)
      .WillRepeatedly(
          [&](CompletionQueue&,
              std::shared_ptr<grpc::ClientContext> const& context,
              google::cloud::internal::ImmutableOptions const& options,
              google::storage::v2::QueryWriteStatusRequest const&) {
            EXPECT_THAT(GetMetadata(*context),
                        testing::Not(testing::Contains(
                            testing::Key("x-goog-gcs-idempotency-token"))));
            EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
            if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
              tokens.push_back(
                  options->get<GrpcAttemptIdempotencyTokenOption>());
            }
            return sequencer.PushBack("QueryWriteStatus").then([](auto) {
              return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
                  TransientError());
            });
          });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(
      pool.cq(), mock,
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(true));
  auto request = google::storage::v2::QueryWriteStatusRequest{};
  request.set_upload_id("resume-upload-id");
  auto pending = connection->ResumeUnbufferedUpload(
      {std::move(request), connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "QueryWriteStatus");
    next.first.set_value(false);
  }

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(TransientError().code()));
  ASSERT_EQ(tokens.size(), 3U);
  EXPECT_FALSE(tokens[0].empty());
  EXPECT_EQ(tokens[0], tokens[1]);
  EXPECT_EQ(tokens[1], tokens[2]);
}

TEST_F(AsyncConnectionImplTest, ResumeUnbufferedUploadPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus).WillOnce([&] {
    return sequencer.PushBack("QueryWriteStatus").then([](auto) {
      return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
          PermanentError());
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::QueryWriteStatusRequest{};
  request.set_upload_id("resume-upload-id");
  auto pending = connection->ResumeUnbufferedUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus");
  next.first.set_value(false);

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, UnbufferedUploadTooManyTransients) {
  testing_util::ScopedEnvironment const env(
      "GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  std::string start_token;
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::StartResumableWriteRequest const&) {
        EXPECT_THAT(GetMetadata(*context),
                    testing::Not(testing::Contains(
                        testing::Key("x-goog-gcs-idempotency-token"))));
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
          start_token = options->get<GrpcAttemptIdempotencyTokenOption>();
        }
        auto response = google::storage::v2::StartResumableWriteResponse{};
        response.set_upload_id("test-upload-id");
        return make_ready_future(make_status_or(response));
      });
  std::vector<std::string> write_tokens;
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .Times(3)
      .WillRepeatedly(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const& context,
              google::cloud::internal::ImmutableOptions const& options) {
            EXPECT_THAT(GetMetadata(*context),
                        testing::Not(testing::Contains(
                            testing::Key("x-goog-gcs-idempotency-token"))));
            EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
            if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
              write_tokens.push_back(
                  options->get<GrpcAttemptIdempotencyTokenOption>());
            }
            return MakeErrorBidiWriteStream(sequencer, TransientError());
          });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(
      pool.cq(), mock,
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(true));
  auto pending = connection->StartUnbufferedUpload(
      {google::storage::v2::StartResumableWriteRequest{},
       connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Start");
    next.first.set_value(false);

    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Finish");
    next.first.set_value(true);
  }

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(TransientError().code()));
  ASSERT_EQ(write_tokens.size(), 3U);
  EXPECT_FALSE(write_tokens[0].empty());
  EXPECT_NE(write_tokens[0], start_token);
  EXPECT_EQ(write_tokens[0], write_tokens[1]);
  EXPECT_EQ(write_tokens[1], write_tokens[2]);
}

TEST_F(AsyncConnectionImplTest, UnbufferedUploadPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncStartResumableWrite).WillOnce([] {
    auto response = google::storage::v2::StartResumableWriteResponse{};
    response.set_upload_id("test-upload-id");
    return make_ready_future(make_status_or(response));
  });
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&] {
    return MakeErrorBidiWriteStream(sequencer, PermanentError());
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->StartUnbufferedUpload(
      {google::storage::v2::StartResumableWriteRequest{},
       connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, BufferedUploadNewUpload) {
  auto constexpr kExpectedRequest = R"pb(
    write_object_spec {
      resource {
        bucket: "projects/_/buckets/test-bucket"
        name: "test-object"
        content_type: "text/plain"
      }
      if_generation_match: 123
    }
  )pb";
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .WillOnce([&] {
        return sequencer.PushBack("StartResumableWrite(1)").then([](auto) {
          return StatusOr<google::storage::v2::StartResumableWriteResponse>(
              TransientError());
        });
      })
      .WillOnce(
          [&](auto&, auto, auto,
              google::storage::v2::StartResumableWriteRequest const& request) {
            auto expected = google::storage::v2::StartResumableWriteRequest{};
            EXPECT_TRUE(
                TextFormat::ParseFromString(kExpectedRequest, &expected));
            EXPECT_THAT(request, IsProtoEqual(expected));

            return sequencer.PushBack("StartResumableWrite(2)").then([](auto) {
              auto response =
                  google::storage::v2::StartResumableWriteResponse{};
              response.set_upload_id("test-upload-id");
              return make_status_or(response);
            });
          });
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce(
          [&] { return MakeErrorBidiWriteStream(sequencer, TransientError()); })
      .WillOnce([&]() {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
                  EXPECT_EQ(request.upload_id(), "test-upload-id");
                  EXPECT_TRUE(request.finish_write());
                  EXPECT_TRUE(request.has_object_checksums());
                  EXPECT_TRUE(wopt.is_last_message());
                  return sequencer.PushBack("Write");
                });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&] {
              return sequencer.PushBack("Read1").then([](auto) {
                auto response = google::storage::v2::BidiWriteObjectResponse{};
                response.mutable_resource()->set_bucket(
                    "projects/_/buckets/test-bucket");
                response.mutable_resource()->set_name("test-object");
                response.mutable_resource()->set_generation(123456);
                return std::make_optional(std::move(response));
              });
            })
            .WillOnce([&] {
              return sequencer.PushBack("Read2").then([](auto) {
                return std::optional<
                    google::storage::v2::BidiWriteObjectResponse>();
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status{}; });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::StartResumableWriteRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending = connection->StartBufferedUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StartResumableWrite(1)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StartResumableWrite(2)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // The first stream fails

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(writer->UploadId(), "test-upload-id");
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), 0);

  auto w1 = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto response = w1.get();
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "projects/_/buckets/test-bucket");
  EXPECT_EQ(response->name(), "test-object");
  EXPECT_EQ(response->generation(), 123456);

  writer.reset();
}

TEST_F(AsyncConnectionImplTest, ResumeBufferedUploadNewUploadResume) {
  testing_util::ScopedEnvironment const env(
      "GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();

  std::string start_token;
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::StartResumableWriteRequest const&) {
        EXPECT_THAT(GetMetadata(*context),
                    testing::Not(testing::Contains(
                        testing::Key("x-goog-gcs-idempotency-token"))));
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
          start_token = options->get<GrpcAttemptIdempotencyTokenOption>();
        }
        return sequencer.PushBack("StartResumableWrite").then([](auto) {
          auto response = google::storage::v2::StartResumableWriteResponse{};
          response.set_upload_id("test-upload-id");
          return make_status_or(response);
        });
      });

  // We expect two calls to AsyncBidiWriteObject.
  // 1. The first is for the initial upload, which will fail.
  // 2. The second is for the resume attempt, which will be created and then
  //    cancelled as the finalize operation fails.
  std::vector<std::string> write_tokens;
  auto record_write_token =
      [&](std::shared_ptr<grpc::ClientContext> const& context,
          google::cloud::internal::ImmutableOptions const& options) {
        EXPECT_THAT(GetMetadata(*context),
                    testing::Not(testing::Contains(
                        testing::Key("x-goog-gcs-idempotency-token"))));
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
          write_tokens.push_back(
              options->get<GrpcAttemptIdempotencyTokenOption>());
        }
      };
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        record_write_token(context, options);
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start(1)");
        });
        EXPECT_CALL(*stream, Write).WillOnce([&] {
          return sequencer.PushBack("Write");
        });
        EXPECT_CALL(*stream, Read).WillOnce([&] {
          return sequencer.PushBack("Read").then([](auto) {
            return std::optional<
                google::storage::v2::BidiWriteObjectResponse>{};
          });
        });
        // This stream finishes with an error, triggering the resume logic.
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish(1)").then([](auto) {
            return TransientError();
          });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        record_write_token(context, options);
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        // This stream is created but then immediately cancelled.
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start(2)");
        });
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish(2)").then([](auto) {
            return Status{};
          });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  // After the first stream fails, the connection queries the status to resume.
  std::string query_token;
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce(
          [&](auto&, std::shared_ptr<grpc::ClientContext> const& context,
              google::cloud::internal::ImmutableOptions const& options,
              google::storage::v2::QueryWriteStatusRequest const& request) {
            EXPECT_EQ(request.upload_id(), "test-upload-id");
            EXPECT_THAT(GetMetadata(*context),
                        testing::Not(testing::Contains(
                            testing::Key("x-goog-gcs-idempotency-token"))));
            EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
            if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
              query_token = options->get<GrpcAttemptIdempotencyTokenOption>();
            }
            return sequencer.PushBack("QueryWriteStatus").then([](auto) {
              auto response = google::storage::v2::QueryWriteStatusResponse{};
              response.set_persisted_size(0);
              return make_status_or(response);
            });
          });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(
      pool.cq(), mock,
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(true));

  // Start the upload and get the writer.
  auto pending = connection->StartBufferedUpload(
      {google::storage::v2::StartResumableWriteRequest{},
       connection->options()});
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StartResumableWrite");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start(1)");
  next.first.set_value(true);
  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);

  // Finalize the writer. This will start the failure/resume sequence.
  auto final_status = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish(1)");
  next.first.set_value(true);  // Fails with TransientError

  // The buffered writer now starts the resume.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus");
  next.first.set_value(true);
  // The connection creates the second stream.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start(2)");
  next.first.set_value(true);

  // Now the code fails with the original error.
  EXPECT_THAT(final_status.get(), StatusIs(TransientError().code()));

  ASSERT_EQ(write_tokens.size(), 2U);
  EXPECT_FALSE(write_tokens[0].empty());
  EXPECT_EQ(write_tokens[0], write_tokens[1]);
  EXPECT_FALSE(start_token.empty());
  EXPECT_FALSE(query_token.empty());
  EXPECT_NE(write_tokens[0], start_token);
  EXPECT_NE(write_tokens[0], query_token);
  EXPECT_NE(start_token, query_token);

  // Clean up the writer, which will cancel and finish the second stream.
  writer.reset();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish(2)");
  next.first.set_value(true);
}

TEST_F(AsyncConnectionImplTest, ResumeBufferedUpload) {
  google::storage::v2::QueryWriteStatusRequest const expected =
      TestResumeRequest();

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce([&] {
        return sequencer.PushBack("QueryWriteStatus(1)").then([](auto) {
          return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
              TransientError());
        });
      })
      .WillOnce(
          [&](auto&, auto, auto,
              google::storage::v2::QueryWriteStatusRequest const& request) {
            EXPECT_THAT(request, IsProtoEqual(expected));

            return sequencer.PushBack("QueryWriteStatus(2)").then([](auto) {
              auto response = google::storage::v2::QueryWriteStatusResponse{};
              response.set_persisted_size(16384);
              return make_status_or(response);
            });
          });
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce(
          [&] { return MakeErrorBidiWriteStream(sequencer, TransientError()); })
      .WillOnce([&]() {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
                  EXPECT_TRUE(request.has_upload_id());
                  EXPECT_EQ(request.upload_id(), "test-upload-id");
                  EXPECT_THAT(
                      request.common_object_request_params(),
                      IsProtoEqual(expected.common_object_request_params()));
                  EXPECT_TRUE(request.finish_write());
                  EXPECT_TRUE(request.has_object_checksums());
                  EXPECT_TRUE(wopt.is_last_message());
                  return sequencer.PushBack("Write");
                });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&] {
              return sequencer.PushBack("Read1").then([](auto) {
                auto response = google::storage::v2::BidiWriteObjectResponse{};
                *response.mutable_resource() = TestProtoObject();
                return std::make_optional(std::move(response));
              });
            })
            .WillOnce([&] {
              return sequencer.PushBack("Read2").then([](auto) {
                return std::optional<
                    google::storage::v2::BidiWriteObjectResponse>();
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status{}; });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<storage::AsyncConnection> connection =
      MakeTestConnection(pool.cq(), mock);
  google::storage::v2::QueryWriteStatusRequest request = expected;
  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending =
      connection->ResumeBufferedUpload(
          {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(1)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(2)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // The first stream fails

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);

  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> r = pending.get();
  ASSERT_STATUS_OK(r);
  std::unique_ptr<storage::AsyncWriterConnection> writer = *std::move(r);
  EXPECT_EQ(writer->UploadId(), "test-upload-id");
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), 16384);

  future<StatusOr<google::storage::v2::Object>> w1 = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(w1.get(), IsOkAndHolds(IsProtoEqual(TestProtoObject())));

  writer.reset();
}

TEST_F(AsyncConnectionImplTest, ResumeBufferedUploadMidStreamResume) {
  std::int64_t constexpr kInitialPersisted = 16384;
  std::int64_t constexpr kRetryAdvance = 4;
  std::size_t constexpr kLwm = 16 * 1024 * 1024;
  std::size_t constexpr kHwm = 32 * 1024 * 1024;
  std::string const payload = "0123456789";
  std::int64_t const final_size =
      kInitialPersisted + static_cast<std::int64_t>(payload.size());
  google::storage::v2::QueryWriteStatusRequest const expected =
      TestResumeRequest();
  google::storage::v2::Object expected_object = TestProtoObject();
  expected_object.set_size(final_size);

  testing_util::ScopedEnvironment const env(
      "GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  std::vector<std::string> query_tokens;
  auto expect_query = [&](std::string name, std::int64_t persisted_size) {
    return [&, name = std::move(name), persisted_size](
               auto&, std::shared_ptr<grpc::ClientContext> const& context,
               google::cloud::internal::ImmutableOptions const& options,
               google::storage::v2::QueryWriteStatusRequest const& request) {
      EXPECT_THAT(request, IsProtoEqual(expected));
      EXPECT_THAT(GetMetadata(*context),
                  testing::Not(testing::Contains(
                      testing::Key("x-goog-gcs-idempotency-token"))));
      EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
      if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
        query_tokens.push_back(
            options->get<GrpcAttemptIdempotencyTokenOption>());
      }
      return sequencer.PushBack(name).then([persisted_size](future<bool>) {
        google::storage::v2::QueryWriteStatusResponse response;
        response.set_persisted_size(persisted_size);
        return make_status_or(response);
      });
    };
  };
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce(expect_query("QueryWriteStatus(1)", kInitialPersisted))
      .WillOnce(expect_query("QueryWriteStatus(2)", kInitialPersisted))
      .WillOnce(expect_query("QueryWriteStatus(3)",
                             kInitialPersisted + kRetryAdvance));

  auto expect_first_flush_write =
      [&](std::string name, std::int64_t expected_offset,
          std::string const& expected_content, bool write_ok,
          google::storage::v2::BidiWriteObjectRequest const& request,
          grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_THAT(request.common_object_request_params(),
                    IsProtoEqual(expected.common_object_request_params()));
        EXPECT_EQ(request.write_offset(), expected_offset);
        EXPECT_EQ(std::string(GetContent(request.checksummed_data())),
                  expected_content);
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        EXPECT_FALSE(wopt.is_last_message());
        return sequencer.PushBack(std::move(name))
            .then([write_ok](future<bool>) { return write_ok; });
      };

  auto make_failing_stream = [&](std::string const& suffix,
                                 std::int64_t expected_offset,
                                 std::string const& expected_content) {
    auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
    EXPECT_CALL(*stream, Start).WillOnce([&, suffix] {
      return sequencer.PushBack("Start(" + suffix + ")");
    });
    EXPECT_CALL(*stream, Write)
        .WillOnce(
            [&, suffix, expected_offset, expected_content](
                google::storage::v2::BidiWriteObjectRequest const& request,
                grpc::WriteOptions wopt) {
              return expect_first_flush_write("Write(" + suffix + ")",
                                              expected_offset, expected_content,
                                              false, request, wopt);
            });
    EXPECT_CALL(*stream, Cancel).Times(1);
    EXPECT_CALL(*stream, Finish).WillOnce([&, suffix] {
      return sequencer.PushBack("Finish(" + suffix + ")")
          .then([](future<bool>) { return TransientError(); });
    });
    return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
  };

  std::vector<std::string> write_tokens;
  auto record_write_token =
      [&](std::shared_ptr<grpc::ClientContext> const& context,
          google::cloud::internal::ImmutableOptions const& options) {
        EXPECT_THAT(GetMetadata(*context),
                    testing::Not(testing::Contains(
                        testing::Key("x-goog-gcs-idempotency-token"))));
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        if (options->has<GrpcAttemptIdempotencyTokenOption>()) {
          write_tokens.push_back(
              options->get<GrpcAttemptIdempotencyTokenOption>());
        }
      };
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        record_write_token(context, options);
        return make_failing_stream("1", kInitialPersisted, payload);
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        record_write_token(context, options);
        return make_failing_stream("2", kInitialPersisted, payload);
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        record_write_token(context, options);
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start(3)");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
                  return expect_first_flush_write(
                      "Write(3)", kInitialPersisted + kRetryAdvance,
                      payload.substr(static_cast<std::size_t>(kRetryAdvance)),
                      true, request, wopt);
                })
            .WillOnce(
                [&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
                  EXPECT_FALSE(request.has_upload_id());
                  EXPECT_EQ(request.write_offset(), final_size);
                  EXPECT_TRUE(request.finish_write());
                  EXPECT_TRUE(request.has_object_checksums());
                  EXPECT_TRUE(wopt.is_last_message());
                  return sequencer.PushBack("WriteFinalize");
                });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&] {
              return sequencer.PushBack("ReadFlush")
                  .then([final_size](future<bool>) {
                    google::storage::v2::BidiWriteObjectResponse response;
                    response.set_persisted_size(final_size);
                    return std::make_optional(std::move(response));
                  });
            })
            .WillOnce([&] {
              return sequencer.PushBack("Read1").then(
                  [expected_object](future<bool>) {
                    google::storage::v2::BidiWriteObjectResponse response;
                    *response.mutable_resource() = expected_object;
                    return std::make_optional(std::move(response));
                  });
            })
            .WillOnce([&] {
              return sequencer.PushBack("Read2").then([](future<bool>) {
                return std::optional<
                    google::storage::v2::BidiWriteObjectResponse>();
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish(3)").then([](future<bool>) {
            return Status{};
          });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<storage::AsyncConnection> connection = MakeTestConnection(
      pool.cq(), mock,
      Options{}
          .set<storage::BufferedUploadLwmOption>(kLwm)
          .set<storage::BufferedUploadHwmOption>(kHwm)
          .set<storage_experimental::EnableOTelMetricsOption>(true));
  google::storage::v2::QueryWriteStatusRequest request = expected;
  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending =
      connection->ResumeBufferedUpload(
          {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(1)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start(1)");
  next.first.set_value(true);

  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> r = pending.get();
  ASSERT_STATUS_OK(r);
  std::unique_ptr<storage::AsyncWriterConnection> writer = *std::move(r);
  EXPECT_EQ(writer->UploadId(), "test-upload-id");
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()),
            kInitialPersisted);

  // Trigger two consecutive mid-stream transient failures so the factory runs
  // three times total (initial open, first resume, and second resume).
  future<Status> f1 = writer->Flush(storage::WritePayload(payload));
  for (char const* step :
       {"Write(1)", "Finish(1)", "QueryWriteStatus(2)", "Start(2)", "Write(2)",
        "Finish(2)", "QueryWriteStatus(3)", "Start(3)", "Write(3)",
        "ReadFlush"}) {
    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value(true);
  }
  EXPECT_STATUS_OK(f1.get());
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), final_size);

  future<StatusOr<google::storage::v2::Object>> f2 = writer->Finalize({});
  for (char const* step : {"WriteFinalize", "Read1", "Read2", "Finish(3)"}) {
    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value(true);
  }
  EXPECT_THAT(f2.get(), IsOkAndHolds(IsProtoEqual(expected_object)));

  writer.reset();

  // Automatic buffered resumes reuse the write token across `BidiWriteObject`
  // streams while keeping `QueryWriteStatus` tokens separate.
  ASSERT_EQ(write_tokens.size(), 3U);
  EXPECT_FALSE(write_tokens[0].empty());
  EXPECT_EQ(write_tokens[0], write_tokens[1]);
  EXPECT_EQ(write_tokens[1], write_tokens[2]);
  ASSERT_EQ(query_tokens.size(), 3U);
  for (std::string const& qt : query_tokens) {
    EXPECT_FALSE(qt.empty());
    EXPECT_NE(qt, write_tokens[0]);
  }
  EXPECT_NE(query_tokens[0], query_tokens[1]);
  EXPECT_NE(query_tokens[1], query_tokens[2]);
}

TEST_F(AsyncConnectionImplTest, ResumeBufferedUploadMidStreamPermanentError) {
  google::storage::v2::QueryWriteStatusRequest const expected =
      TestResumeRequest();

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce(
          [&](auto&, auto, auto,
              google::storage::v2::QueryWriteStatusRequest const& request) {
            EXPECT_THAT(request, IsProtoEqual(expected));
            return sequencer.PushBack("QueryWriteStatus(1)")
                .then([](future<bool>) {
                  google::storage::v2::QueryWriteStatusResponse response;
                  response.set_persisted_size(16384);
                  return make_status_or(response);
                });
          })
      .WillOnce([&](auto&, auto, auto,
                    google::storage::v2::QueryWriteStatusRequest const&
                        request) {
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("QueryWriteStatus(2)").then([](future<bool>) {
          return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
              PermanentError());
        });
      });
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&]() {
    auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
    EXPECT_CALL(*stream, Start).WillOnce([&] {
      return sequencer.PushBack("Start(1)");
    });
    EXPECT_CALL(*stream, Write).WillOnce([&] {
      return sequencer.PushBack("Write(1)").then([](future<bool>) {
        return false;
      });
    });
    EXPECT_CALL(*stream, Cancel).Times(1);
    EXPECT_CALL(*stream, Finish).WillOnce([&] {
      return sequencer.PushBack("Finish(1)").then([](future<bool>) {
        return TransientError();
      });
    });
    return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<storage::AsyncConnection> connection =
      MakeTestConnection(pool.cq(), mock);
  google::storage::v2::QueryWriteStatusRequest request = expected;
  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending =
      connection->ResumeBufferedUpload(
          {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(1)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start(1)");
  next.first.set_value(true);

  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> r = pending.get();
  ASSERT_STATUS_OK(r);
  std::unique_ptr<storage::AsyncWriterConnection> writer = *std::move(r);

  future<Status> f = writer->Flush({});
  for (char const* step : {"Write(1)", "Finish(1)", "QueryWriteStatus(2)"}) {
    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value(true);
  }
  EXPECT_THAT(f.get(), StatusIs(PermanentError().code()));

  writer.reset();
}

TEST_F(AsyncConnectionImplTest, ResumeBufferedUploadFinalized) {
  auto constexpr kRequestText = R"pb(
    upload_id: "test-upload-id"
    common_object_request_params {
      encryption_algorithm: "test-ea"
      encryption_key_bytes: "test-ekb"
      encryption_key_sha256_bytes: "test-eksb"
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce([&] {
        return sequencer.PushBack("QueryWriteStatus(1)").then([](auto) {
          return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
              TransientError());
        });
      })
      .WillOnce(
          [&](auto&, auto, auto,
              google::storage::v2::QueryWriteStatusRequest const& request) {
            auto expected = google::storage::v2::QueryWriteStatusRequest{};
            EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &expected));
            EXPECT_THAT(request, IsProtoEqual(expected));

            return sequencer.PushBack("QueryWriteStatus(2)").then([](auto) {
              auto response = google::storage::v2::QueryWriteStatusResponse{};
              *response.mutable_resource() = TestProtoObject();
              return make_status_or(response);
            });
          });
  EXPECT_CALL(*mock, AsyncBidiWriteObject).Times(0);

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::QueryWriteStatusRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->ResumeBufferedUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(1)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus(2)");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(writer->UploadId(), "test-upload-id");
  EXPECT_THAT(writer->PersistedState(),
              VariantWith<google::storage::v2::Object>(
                  IsProtoEqual(TestProtoObject())));

  writer.reset();
}

TEST_F(AsyncConnectionImplTest, ResumeBufferedUploadTooManyTransients) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus).Times(3).WillRepeatedly([&] {
    return sequencer.PushBack("QueryWriteStatus").then([](auto) {
      return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
          TransientError());
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::QueryWriteStatusRequest{};
  request.set_upload_id("resume-upload-id");
  auto pending = connection->ResumeBufferedUpload(
      {std::move(request), connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "QueryWriteStatus");
    next.first.set_value(false);
  }

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(TransientError().code()));
}

TEST_F(AsyncConnectionImplTest, ResumeBufferedUploadPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus).WillOnce([&] {
    return sequencer.PushBack("QueryWriteStatus").then([](auto) {
      return StatusOr<google::storage::v2::QueryWriteStatusResponse>(
          PermanentError());
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::QueryWriteStatusRequest{};
  request.set_upload_id("resume-upload-id");
  auto pending = connection->ResumeBufferedUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "QueryWriteStatus");
  next.first.set_value(false);

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(PermanentError().code()));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

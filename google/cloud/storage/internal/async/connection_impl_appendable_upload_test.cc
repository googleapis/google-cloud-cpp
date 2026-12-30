// Copyright 2025 Google LLC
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
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/internal/status_payload_keys.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <string_view>
#include <variant>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::MockAsyncBidiWriteObjectStream;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::StatusIs;
using ::google::protobuf::TextFormat;

using AsyncBidiWriteObjectStream = ::google::cloud::AsyncStreamingReadWriteRpc<
    google::storage::v2::BidiWriteObjectRequest,
    google::storage::v2::BidiWriteObjectResponse>;

// A test fixture for the appendable upload tests.
class AsyncConnectionImplAppendableTest : public ::testing::Test {};

// Common options for all tests.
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

// Creates a test connection with a mock stub.
std::shared_ptr<storage::AsyncConnection> MakeTestConnection(
    CompletionQueue cq, std::shared_ptr<storage::testing::MockStorageStub> mock,
    Options options = {}) {
  return MakeAsyncConnection(std::move(cq), std::move(mock),
                             TestOptions(std::move(options)));
}

// Creates a mock bidirectional stream with common expectations for append
// flows.
std::unique_ptr<MockAsyncBidiWriteObjectStream> MakeCommonAppendStream(
    AsyncSequencer<bool>& sequencer, std::int64_t persisted_size) {
  auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
  EXPECT_CALL(*stream, Start).WillOnce([&] {
    return sequencer.PushBack("Start");
  });

  // The first `Read()` call after the state lookup confirms the persisted size.
  EXPECT_CALL(*stream, Read)
      .WillOnce([&, persisted_size] {
        return sequencer.PushBack("Read(PersistedSize)")
            .then([persisted_size](auto) {
              auto response = google::storage::v2::BidiWriteObjectResponse{};
              response.set_persisted_size(persisted_size);
              return std::make_optional(std::move(response));
            });
      })
      // The second `Read()` call, after the final write, returns the full
      // object metadata.
      .WillOnce([&, persisted_size] {
        return sequencer.PushBack("Read(FinalObject)")
            .then([persisted_size](auto) {
              auto response = google::storage::v2::BidiWriteObjectResponse{};
              response.mutable_resource()->set_bucket(
                  "projects/_/buckets/test-bucket");
              response.mutable_resource()->set_name("test-object");
              // The final size should be greater than the persisted size.
              response.mutable_resource()->set_size(persisted_size + 1024);
              return std::make_optional(std::move(response));
            });
      })
      // The third `Read()` call returns EOF.
      .WillOnce([&] {
        return sequencer.PushBack("Read(EOF)").then([](auto) {
          return std::optional<google::storage::v2::BidiWriteObjectResponse>();
        });
      });

  EXPECT_CALL(*stream, Cancel).Times(1);
  EXPECT_CALL(*stream, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto) { return Status{}; });
  });
  return stream;
}

std::unique_ptr<AsyncBidiWriteObjectStream> MakeRedirectAppendStream(
    AsyncSequencer<bool>& sequencer, std::int64_t persisted_size,
    std::string_view expected_handle, std::int64_t expected_generation,
    std::string_view expected_routing_token) {
  auto stream = MakeCommonAppendStream(sequencer, persisted_size);
  // The first write is a "state lookup" write. It should not contain a payload.
  // The server responds with the current persisted size of the object.
  EXPECT_CALL(*stream, Write)
      .WillOnce([&sequencer, expected_handle, expected_generation,
                 expected_routing_token](
                    google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.state_lookup());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_TRUE(request.has_append_object_spec());
        EXPECT_EQ(request.append_object_spec().write_handle().handle(),
                  expected_handle);
        EXPECT_EQ(request.append_object_spec().generation(),
                  expected_generation);
        EXPECT_EQ(request.append_object_spec().routing_token(),
                  expected_routing_token);
        return sequencer.PushBack("Write(StateLookup)");
      })
      // Subsequent writes carry data.
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&,
                    grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        return sequencer.PushBack("Write(data)");
      })
      // The finalize write marks the end of the stream.
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        return sequencer.PushBack("Write(Finalize)");
      });
  return stream;
}

std::unique_ptr<AsyncBidiWriteObjectStream> MakeRedirectAppendStreamNoHandle(
    AsyncSequencer<bool>& sequencer, std::int64_t persisted_size,
    std::string_view expected_bucket, std::string_view expected_object_name) {
  auto stream = MakeCommonAppendStream(sequencer, persisted_size);
  // The first write is a "state lookup" write. It should not contain a payload.
  // The server responds with the current persisted size of the object.
  EXPECT_CALL(*stream, Write)
      .WillOnce([&sequencer, expected_bucket, expected_object_name](
                    google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.state_lookup());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_append_object_spec());
        EXPECT_TRUE(request.has_write_object_spec());
        EXPECT_EQ(request.write_object_spec().resource().name(),
                  expected_object_name);
        EXPECT_EQ(request.write_object_spec().resource().bucket(),
                  expected_bucket);
        return sequencer.PushBack("Write(StateLookup)");
      })
      // Subsequent writes carry data.
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&,
                    grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        return sequencer.PushBack("Write(data)");
      })
      // The finalize write marks the end of the stream.
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        return sequencer.PushBack("Write(Finalize)");
      });
  return stream;
}

// Creates a mock bidirectional stream that simulates a successful append flow.
std::unique_ptr<AsyncBidiWriteObjectStream> MakeSuccessfulAppendStream(
    AsyncSequencer<bool>& sequencer, std::int64_t persisted_size) {
  auto stream = MakeCommonAppendStream(sequencer, persisted_size);
  // The first write is a "state lookup" write. It should not contain a payload.
  // The server responds with the current persisted size of the object.
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.state_lookup());
        EXPECT_FALSE(wopt.is_last_message());
        return sequencer.PushBack("Write(StateLookup)");
      })
      // Subsequent writes carry data.
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&,
                    grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        return sequencer.PushBack("Write(data)");
      })
      // The finalize write marks the end of the stream.
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        return sequencer.PushBack("Write(Finalize)");
      });
  return stream;
}

// Creates a mock stream that returns an error.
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

TEST_F(AsyncConnectionImplAppendableTest, StartAppendableObjectUploadSuccess) {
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

  // Simulate one transient failure, followed by a success.
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce(
          [&] { return MakeErrorBidiWriteStream(sequencer, TransientError()); })
      .WillOnce([&] { return MakeSuccessfulAppendStream(sequencer, 0); });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);

  auto request = google::storage::v2::BidiWriteObjectRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->StartAppendableObjectUpload(
      {std::move(request), connection->options()});

  // First attempt fails.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // The stream fails to start.

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  // Fulfill the promise. The future will complete with the TransientError
  // provided in the mock setup, which the retry loop will handle.
  next.first.set_value(true);

  // Retry attempt succeeds.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(StateLookup)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(PersistedSize)");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), 0);

  // Write some data.
  // An empty payload might be a no-op in the implementation, which would
  // prevent the mock from being triggered and cause the sequencer to hang.
  // We provide a non-empty payload to ensure the Write RPC is sent.
  auto w1 = writer->Write(storage::WritePayload("some data"));
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(data)");
  next.first.set_value(true);
  EXPECT_STATUS_OK(w1.get());

  // Finalize the upload.
  auto w2 = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(Finalize)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(FinalObject)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(EOF)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto response = w2.get();
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "projects/_/buckets/test-bucket");
  EXPECT_EQ(response->name(), "test-object");
  EXPECT_EQ(response->size(), 1024);

  writer.reset();
}

TEST_F(AsyncConnectionImplAppendableTest, ResumeAppendableObjectUploadSuccess) {
  auto constexpr kRequestText = R"pb(
    append_object_spec { object: "test-object" }
  )pb";
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();

  // In a resume, the server should report the already persisted size.
  // We'll simulate 16384 bytes are already uploaded.
  constexpr std::int64_t kPersistedSize = 16384;
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&] {
    return MakeSuccessfulAppendStream(sequencer, kPersistedSize);
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);

  auto request = google::storage::v2::BidiWriteObjectRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->ResumeAppendableObjectUpload(
      {std::move(request), connection->options()});

  // The stream starts, performs state lookup, and reports the persisted size.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(StateLookup)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(PersistedSize)");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  // Verify the persisted state is correctly reported.
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), kPersistedSize);

  auto w1 = writer->Write(storage::WritePayload("some more data"));
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(data)");
  next.first.set_value(true);
  EXPECT_STATUS_OK(w1.get());

  // Finalize the upload.
  auto w2 = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(Finalize)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(FinalObject)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(EOF)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto response = w2.get();
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->size(), kPersistedSize + 1024);

  writer.reset();
}

TEST_F(AsyncConnectionImplAppendableTest, AppendableUploadTooManyTransients) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  // The retry policy is configured for 3 attempts total.
  EXPECT_CALL(*mock, AsyncBidiWriteObject).Times(3).WillRepeatedly([&] {
    return MakeErrorBidiWriteStream(sequencer, TransientError());
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->StartAppendableObjectUpload(
      {google::storage::v2::BidiWriteObjectRequest{}, connection->options()});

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
}

TEST_F(AsyncConnectionImplAppendableTest, AppendableUploadPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&] {
    return MakeErrorBidiWriteStream(sequencer, PermanentError());
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->StartAppendableObjectUpload(
      {google::storage::v2::BidiWriteObjectRequest{}, connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto r = pending.get();
  EXPECT_THAT(r, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplAppendableTest, AppendableUploadRedirect) {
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

  auto make_redirect = [](std::string_view handle, std::int64_t generation,
                          std::string_view routing_token) {
    google::rpc::Status rpc_status;
    rpc_status.set_code(static_cast<int>(StatusCode::kAborted));
    rpc_status.set_message("redirect");
    google::storage::v2::BidiWriteObjectRedirectedError redirect;
    redirect.mutable_write_handle()->set_handle(std::string(handle));
    redirect.set_routing_token(std::string(routing_token));
    redirect.set_generation(generation);
    (void)rpc_status.add_details()->PackFrom(redirect);
    std::string rpc_status_payload;
    EXPECT_TRUE(rpc_status.SerializeToString(&rpc_status_payload));
    Status status(StatusCode::kAborted, "redirect");
    internal::SetPayload(status, internal::StatusPayloadGrpcProto(),
                         rpc_status_payload);
    return status;
  };
  auto make_failing_data_stream =
      [&sequencer](std::string_view expected_handle,
                   std::int64_t expected_generation,
                   std::string_view expected_routing_token) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&sequencer] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&sequencer, expected_handle, expected_generation,
                       expected_routing_token](
                          google::storage::v2::BidiWriteObjectRequest const& r,
                          grpc::WriteOptions wopt) {
              EXPECT_TRUE(r.state_lookup());
              EXPECT_FALSE(wopt.is_last_message());
              EXPECT_TRUE(r.has_append_object_spec());
              EXPECT_EQ(r.append_object_spec().write_handle().handle(),
                        expected_handle);
              EXPECT_EQ(r.append_object_spec().generation(),
                        expected_generation);
              EXPECT_EQ(r.append_object_spec().routing_token(),
                        expected_routing_token);
              return sequencer.PushBack("Write(StateLookup)");
            })
            .WillOnce([&sequencer](
                          google::storage::v2::BidiWriteObjectRequest const&,
                          grpc::WriteOptions wopt) {
              EXPECT_FALSE(wopt.is_last_message());
              return sequencer.PushBack("Write(data)");
            });
        EXPECT_CALL(*stream, Read).WillOnce([&sequencer] {
          return sequencer.PushBack("Read(PersistedSize)")
              .then([](future<bool>) {
                google::storage::v2::BidiWriteObjectResponse r;
                r.set_persisted_size(1024);
                return std::make_optional(std::move(r));
              });
        });
        EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(0));
        EXPECT_CALL(*stream, Finish).WillOnce([&sequencer] {
          return sequencer.PushBack("Finish").then(
              [](future<bool>) { return TransientError(); });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      };

  Status const open_redirect =
      make_redirect("redirect-handle", 4321, "redirect-token");
  Status const reconnect_redirect =
      make_redirect("redirect-handle-2", 5678, "redirect-token-2");

  // Simulate: (1) redirect on initial open, (2) persisted_size-only open +
  // transient data-write failure, (3) reconnect hitting a second redirect,
  // (4) persisted_size-only reconnect + transient data-write failure, and
  // (5) plain reconnect verifying the second redirected handle & generation.
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&] {
        return MakeErrorBidiWriteStream(sequencer, open_redirect);
      })
      .WillOnce([&] {
        return make_failing_data_stream("redirect-handle", 4321,
                                        "redirect-token");
      })
      .WillOnce([&] {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&sequencer] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&sequencer](
                          google::storage::v2::BidiWriteObjectRequest const& r,
                          grpc::WriteOptions wopt) {
              EXPECT_TRUE(r.state_lookup());
              EXPECT_FALSE(wopt.is_last_message());
              EXPECT_TRUE(r.has_append_object_spec());
              EXPECT_EQ(r.append_object_spec().write_handle().handle(),
                        "redirect-handle");
              EXPECT_EQ(r.append_object_spec().generation(), 4321);
              EXPECT_EQ(r.append_object_spec().routing_token(), "");
              return sequencer.PushBack("Write(StateLookup)");
            });
        EXPECT_CALL(*stream, Finish).WillOnce([&sequencer, reconnect_redirect] {
          return sequencer.PushBack("Finish").then(
              [reconnect_redirect](future<bool>) {
                return reconnect_redirect;
              });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      })
      .WillOnce([&] {
        return make_failing_data_stream("redirect-handle-2", 5678,
                                        "redirect-token-2");
      })
      .WillOnce([&] {
        return MakeRedirectAppendStream(sequencer, 1024, "redirect-handle-2",
                                        5678, "");
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);

  auto request = google::storage::v2::BidiWriteObjectRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->StartAppendableObjectUpload(
      {std::move(request), connection->options()});

  // First attempt fails with redirect.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // The stream fails to start.

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  // Retry attempt succeeds.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(StateLookup)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(PersistedSize)");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), 1024);

  // Write some data; fail transiently so reconnect #1 redirects to a new
  // handle and generation (returning only persisted_size), then fail a second
  // write transiently so reconnect #2 must send the redirected handle and
  // generation without redirect details.
  auto step = [&](char const* name, bool ok) {
    std::pair<promise<bool>, std::string> item = sequencer.PopFrontWithName();
    EXPECT_EQ(item.second, name);
    item.first.set_value(ok);
  };
  future<Status> w1 = writer->Write(storage::WritePayload("some data"));
  EXPECT_STATUS_OK(w1.get());
  step("Write(data)", false);
  step("Finish", true);

  // Reconnect #1 attempt 1 sends initial redirected handle/generation and hits
  // a second redirect on Write(StateLookup).
  step("Start", true);
  step("Write(StateLookup)", false);
  step("Finish", true);

  // Reconnect #1 retry opens with redirect #2 (persisted_size only) and fails
  // its replayed data write transiently.
  step("Start", true);
  step("Write(StateLookup)", true);
  step("Read(PersistedSize)", true);
  step("Write(data)", false);
  step("Finish", true);

  // Plain reconnect #2 must send redirect #2's handle and generation.
  step("Start", true);
  step("Write(StateLookup)", true);
  step("Read(PersistedSize)", true);
  step("Write(data)", true);

  // Finalize the upload.
  auto w2 = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(Finalize)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(FinalObject)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(EOF)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto response = w2.get();
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "projects/_/buckets/test-bucket");
  EXPECT_EQ(response->name(), "test-object");
  EXPECT_EQ(response->size(), 1024 + 1024);

  writer.reset();
}

TEST_F(AsyncConnectionImplAppendableTest, AppendableUploadRedirectNoHandle) {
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

  google::rpc::Status rpc_status;
  rpc_status.set_code(static_cast<int>(StatusCode::kAborted));
  rpc_status.set_message("redirect");
  google::storage::v2::BidiWriteObjectRedirectedError redirect;
  redirect.set_routing_token("redirect-token");
  redirect.set_generation(4321);
  (void)rpc_status.add_details()->PackFrom(redirect);
  std::string rpc_status_payload;
  ASSERT_TRUE(rpc_status.SerializeToString(&rpc_status_payload));
  Status status(StatusCode::kAborted, "redirect");
  internal::SetPayload(status, internal::StatusPayloadGrpcProto(),
                       rpc_status_payload);

  // Simulate one redirect failure, followed by a success.
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&] { return MakeErrorBidiWriteStream(sequencer, status); })
      .WillOnce([&] {
        return MakeRedirectAppendStreamNoHandle(
            sequencer, 1024, "projects/_/buckets/test-bucket", "test-object");
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);

  auto request = google::storage::v2::BidiWriteObjectRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->StartAppendableObjectUpload(
      {std::move(request), connection->options()});

  // First attempt fails with redirect.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // The stream fails to start.

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  // Retry attempt succeeds.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(StateLookup)");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(PersistedSize)");
  next.first.set_value(true);

  auto r = pending.get();
  ASSERT_STATUS_OK(r);
  auto writer = *std::move(r);
  EXPECT_EQ(std::get<std::int64_t>(writer->PersistedState()), 1024);

  // Write some data.
  auto w1 = writer->Write(storage::WritePayload("some data"));
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(data)");
  next.first.set_value(true);
  EXPECT_STATUS_OK(w1.get());

  // Finalize the upload.
  auto w2 = writer->Finalize({});
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(Finalize)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(FinalObject)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read(EOF)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto response = w2.get();
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->bucket(), "projects/_/buckets/test-bucket");
  EXPECT_EQ(response->name(), "test-object");
  EXPECT_EQ(response->size(), 1024 + 1024);

  writer.reset();
}

TEST_F(AsyncConnectionImplAppendableTest,
       ResumeHandleOnlyTransientFinishRetries) {
  static std::int64_t constexpr kGeneration = 42;
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();

  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&] {
        // Initial open succeeds; the first data write fails transiently.
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start(1)");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&,
                          grpc::WriteOptions) {
              return sequencer.PushBack("Write(StateLookup1)");
            })
            .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&,
                          grpc::WriteOptions) {
              return sequencer.PushBack("Write(Data1)");
            });
        EXPECT_CALL(*stream, Read).WillOnce([&] {
          return sequencer.PushBack("Read(State1)").then([](future<bool>) {
            google::storage::v2::BidiWriteObjectResponse r;
            r.set_persisted_size(0);
            return std::make_optional(std::move(r));
          });
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish(1)").then([](future<bool>) {
            return TransientError();
          });
        });
        EXPECT_CALL(*stream, Cancel).WillRepeatedly(::testing::Return());
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      })
      .WillOnce([&] {
        // Resume attempt 1: handle-only reply, then EOF + transient Finish().
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start(2)");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& r,
                          grpc::WriteOptions) {
              EXPECT_TRUE(r.has_append_object_spec());
              EXPECT_EQ(r.append_object_spec().generation(), kGeneration);
              return sequencer.PushBack("Write(StateLookup2)");
            });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&] {
              return sequencer.PushBack("Read(HandleOnly2)")
                  .then([](future<bool>) {
                    google::storage::v2::BidiWriteObjectResponse r;
                    r.mutable_write_handle()->set_handle("handle-2");
                    return std::make_optional(std::move(r));
                  });
            })
            .WillOnce([&] {
              return sequencer.PushBack("Read(EOF2)").then([](future<bool>) {
                return std::optional<
                    google::storage::v2::BidiWriteObjectResponse>{};
              });
            });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish(2)").then([](future<bool>) {
            return TransientError();
          });
        });
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      })
      .WillOnce([&] {
        // Resume attempt 2 (shared retry loop): reports offset and closes OK.
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start(3)");
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& r,
                          grpc::WriteOptions) {
              EXPECT_TRUE(r.has_append_object_spec());
              EXPECT_EQ(r.append_object_spec().generation(), kGeneration);
              return sequencer.PushBack("Write(StateLookup3)");
            })
            .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&,
                          grpc::WriteOptions) {
              return sequencer.PushBack("Write(Close3)");
            });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&] {
              return sequencer.PushBack("Read(State3)").then([](future<bool>) {
                google::storage::v2::BidiWriteObjectResponse r;
                r.set_persisted_size(1024);
                return std::make_optional(std::move(r));
              });
            })
            .WillOnce([&] {
              return sequencer.PushBack("Read(CloseEOF3)")
                  .then([](future<bool>) {
                    return std::optional<
                        google::storage::v2::BidiWriteObjectResponse>{};
                  });
            });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish(3)").then([](future<bool>) {
            return Status{};
          });
        });
        EXPECT_CALL(*stream, Cancel).WillRepeatedly(::testing::Return());
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<storage::AsyncConnection> connection = MakeTestConnection(
      pool.cq(), mock,
      Options{}
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(1).clone())
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(0)));

  google::storage::v2::BidiWriteObjectRequest request;
  request.mutable_append_object_spec()->set_bucket(
      "projects/_/buckets/test-bucket");
  request.mutable_append_object_spec()->set_object("test-object");
  request.mutable_append_object_spec()->set_generation(kGeneration);
  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending =
      connection->ResumeAppendableObjectUpload(
          {std::move(request), connection->options()});

  for (char const* step : {"Start(1)", "Write(StateLookup1)", "Read(State1)"}) {
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value(true);
  }
  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer_or =
      pending.get();
  ASSERT_STATUS_OK(writer_or);
  std::unique_ptr<storage::AsyncWriterConnection> writer =
      *std::move(writer_or);

  future<Status> close =
      writer->Close(storage::WritePayload(std::string(1024, 'A')));
  ASSERT_FALSE(close.is_ready());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write(Data1)");
  next.first.set_value(false);
  for (char const* step :
       {"Finish(1)", "Start(2)", "Write(StateLookup2)", "Read(HandleOnly2)",
        "Read(EOF2)", "Finish(2)", "Start(3)", "Write(StateLookup3)",
        "Read(State3)", "Write(Close3)", "Read(CloseEOF3)", "Finish(3)"}) {
    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value(true);
  }

  EXPECT_STATUS_OK(close.get());
  writer.reset();
}
}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

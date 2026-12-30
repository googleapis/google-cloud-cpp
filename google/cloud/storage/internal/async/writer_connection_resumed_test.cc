// Copyright 2025 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#include "google/cloud/storage/internal/async/writer_connection_resumed.h"
#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/storage/async/connection.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/async/writer.h"
#include "google/cloud/storage/internal/async/token_impl.h"
#include "google/cloud/storage/internal/async/writer_connection_impl.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/mocks/mock_async_writer_connection.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_hash_function.h"
#include "google/cloud/internal/status_payload_keys.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/cord.h"
#include "google/rpc/status.pb.h"
#include "google/storage/v2/storage.pb.h"
#include <gmock/gmock.h>
#include <chrono>
#include <cstdint>
#include <functional>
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
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::storage_mocks::MockAsyncWriterConnection;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::An;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsSupersetOf;
using ::testing::Key;
using ::testing::Not;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::VariantWith;

using MockFactory =
    ::testing::MockFunction<future<StatusOr<WriteObject::WriteResult>>(
        google::storage::v2::BidiWriteObjectRequest)>;

using MockStreamingRpc =
    ::testing::MockFunction<std::unique_ptr<WriteObject::StreamingRpc>()>;

using MockStream = ::google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
    google::storage::v2::BidiWriteObjectRequest,
    google::storage::v2::BidiWriteObjectResponse>;

std::variant<std::int64_t, google::storage::v2::Object> MakePersistedState(
    std::int64_t persisted_size) {
  return persisted_size;
}

storage::WritePayload TestPayload(std::size_t n) {
  return storage::WritePayload(std::string(n, 'A'));
}

/// Options with non-zero watermarks, so small writes are not always flushed.
Options WatermarkOptions() {
  return Options{}
      .set<storage::BufferedUploadLwmOption>(16 * 1024)
      .set<storage::BufferedUploadHwmOption>(32 * 1024);
}

auto TestObject() {
  auto object = google::storage::v2::Object{};
  object.set_bucket("projects/_/buckets/test-bucket");
  object.set_name("test-object");
  return object;
}

/// Configures `mock` so every `Write()` and `Flush()` is recorded in
/// `sequencer` (as `"Write"` / `"Flush"`) and counted in `*calls`. A
/// successful `Flush()` advances `*persisted` by the payload size.
void RecordWritesAndFlushes(MockAsyncWriterConnection& mock,
                            AsyncSequencer<bool>& sequencer,
                            std::shared_ptr<std::int64_t> const& persisted,
                            std::shared_ptr<int> const& calls) {
  EXPECT_CALL(mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(mock, Write)
      .WillRepeatedly([&sequencer, calls](storage::WritePayload const&) {
        ++*calls;
        return sequencer.PushBack("Write").then([](auto) { return Status{}; });
      });
  EXPECT_CALL(mock, Flush)
      .WillRepeatedly(
          [&sequencer, persisted, calls](storage::WritePayload const& p) {
            ++*calls;
            auto const size = static_cast<std::int64_t>(p.size());
            return sequencer.PushBack("Flush").then([persisted, size](auto f) {
              if (!f.get()) return TransientError();
              *persisted += size;
              return Status{};
            });
          });
}

/// Configures the stream used after `Resume()`. Each stream `Write()` is
/// recorded as `"StreamFlush"` or `"StreamWrite"` and counted in `*calls`. A
/// flush persists all bytes up to the end of its payload.
void RecordStreamWrites(MockStream& stream, AsyncSequencer<bool>& sequencer,
                        std::shared_ptr<std::int64_t> const& persisted,
                        std::shared_ptr<int> const& calls) {
  EXPECT_CALL(stream, Write)
      .WillRepeatedly([&sequencer, persisted, calls](
                          google::storage::v2::BidiWriteObjectRequest const& r,
                          grpc::WriteOptions) {
        ++*calls;
        bool const flush = r.flush();
        std::int64_t const end =
            r.write_offset() +
            static_cast<std::int64_t>(GetContent(r.checksummed_data()).size());
        return sequencer.PushBack(flush ? "StreamFlush" : "StreamWrite")
            .then([persisted, flush, end](auto) {
              if (flush) *persisted = end;
              return true;
            });
      });
  EXPECT_CALL(stream, Read).WillRepeatedly([persisted] {
    google::storage::v2::BidiWriteObjectResponse response;
    response.set_persisted_size(*persisted);
    return make_ready_future(std::make_optional(response));
  });
  EXPECT_CALL(stream, Finish).WillRepeatedly([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(stream, Cancel).WillRepeatedly(Return());
}

std::shared_ptr<storage::testing::MockHashFunction> MakeMockHash() {
  auto hash = std::make_shared<storage::testing::MockHashFunction>();
  EXPECT_CALL(*hash, Update(An<std::int64_t>(), An<absl::Cord const&>(),
                            An<std::uint32_t>()))
      .WillRepeatedly(Return(Status()));
  return hash;
}

TEST(WriteConnectionResumed, FinalizeEmpty) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  EXPECT_CALL(*mock, UploadId).WillOnce(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Finalize).WillRepeatedly([&](auto) {
    return sequencer.PushBack("Finalize")
        .then([](auto f) -> StatusOr<google::storage::v2::Object> {
          if (!f.get()) return TransientError();
          return TestObject();
        });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  auto finalize = connection->Finalize({});
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionResumed, FinalizedOnConstruction) {
  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly(Return(TestObject()));
  EXPECT_CALL(*mock, Finalize(_)).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([](auto) {
      return StatusOr<google::storage::v2::Object>(TestObject());
    });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(
      connection->PersistedState(),
      VariantWith<google::storage::v2::Object>(IsProtoEqual(TestObject())));

  auto finalize = connection->Finalize({});

  EXPECT_FALSE(finalize.is_ready());
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);
  EXPECT_TRUE(finalize.is_ready());
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionResumed, Cancel) {
  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then(
        [](auto) { return Status(StatusCode::kCancelled, "cancel"); });
  });
  EXPECT_CALL(*mock, Cancel).Times(1);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto write = connection->Write(TestPayload(64 * 1024));
  ASSERT_FALSE(write.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  connection->Cancel();
  next.first.set_value(true);

  ASSERT_TRUE(write.is_ready());
  auto status = write.get();
  EXPECT_THAT(status, StatusIs(StatusCode::kCancelled));
}

TEST(WriterConnectionResumed, FlushEmpty) {
  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, Flush)
      .WillRepeatedly([&, mock_persisted_size](auto const& p) {
        EXPECT_TRUE(p.payload().empty());
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto) {
          // Persisted size remains 0 for empty payload
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  auto flush = connection->Flush({});
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  EXPECT_THAT(flush.get(), StatusIs(StatusCode::kOk));
}

TEST(WriteConnectionResumed, FlushNonEmpty) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto const payload = TestPayload(1024);

  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&, mock_persisted_size, payload](auto const& p) {
        EXPECT_EQ(p.payload(), payload.payload());
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto f) {
          if (!f.get()) return TransientError();
          *mock_persisted_size = 1024;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  auto write = connection->Write(payload);
  ASSERT_FALSE(write.is_ready());

  auto flush = connection->Flush({});
  ASSERT_FALSE(flush.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  EXPECT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), StatusIs(StatusCode::kOk));

  EXPECT_TRUE(write.is_ready());
  EXPECT_THAT(write.get(), StatusIs(StatusCode::kOk));
}

// Verifies that multiple queued Flush() operations track cumulative byte
// offsets and that each flush future is satisfied only when the server's
// persisted_size reaches or exceeds its target offset.
TEST(WriteConnectionResumed, InterleavedMultiFlush) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto const payload1 = TestPayload(1024);
  auto const payload2 = TestPayload(1024);

  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&, mock_persisted_size, payload1](auto const& p) {
        EXPECT_EQ(p.payload(), payload1.payload());
        return sequencer.PushBack("Flush1").then([mock_persisted_size](auto f) {
          if (!f.get()) return TransientError();
          *mock_persisted_size = 1024;
          return Status{};
        });
      })
      .WillOnce([&, mock_persisted_size, payload2](auto const& p) {
        EXPECT_EQ(p.payload(), payload2.payload());
        return sequencer.PushBack("Flush2").then([mock_persisted_size](auto f) {
          if (!f.get()) return TransientError();
          *mock_persisted_size = 2048;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  // Issue first Flush() of 1024 bytes.
  auto f1 = connection->Flush(payload1);
  ASSERT_FALSE(f1.is_ready());

  // Issue second Flush() of 1024 bytes while the first is still in-flight.
  auto f2 = connection->Flush(payload2);
  ASSERT_FALSE(f2.is_ready());

  // Complete first flush on mock (persisted_size reaches 1024).
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(true);

  // f1 must be ready with OK, while f2 must remain pending because its target
  // offset (2048 bytes) has not yet been reached.
  ASSERT_TRUE(f1.is_ready());
  EXPECT_THAT(f1.get(), StatusIs(StatusCode::kOk));
  ASSERT_FALSE(f2.is_ready());

  // Complete second flush on mock (persisted_size reaches 2048).
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush2");
  next.first.set_value(true);

  // Now f2 must also be ready with OK.
  ASSERT_TRUE(f2.is_ready());
  EXPECT_THAT(f2.get(), StatusIs(StatusCode::kOk));
}

TEST(WriteConnectionResumed, ResumeUsesWriteObjectSpecFromInitialRequest) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  initial_request.mutable_write_object_spec()->mutable_resource()->set_bucket(
      "projects/_/buckets/test-bucket");
  initial_request.mutable_write_object_spec()->mutable_resource()->set_name(
      "test-object");

  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_write_handle()->set_handle("test-handle");
  first_response.mutable_resource()->set_generation(12345);

  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));

  // Expect Flush to be called because flush_ is true by default.
  // Make it fail to trigger Resume().
  EXPECT_CALL(*mock, Flush(_)).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then([](auto f) {
      if (f.get()) return google::cloud::Status{};  // Should not be true
      return TransientError();
    });
  });

  MockFactory mock_factory;
  google::storage::v2::BidiWriteObjectRequest captured_request;
  EXPECT_CALL(mock_factory, Call(_))
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest request) {
        captured_request = std::move(request);
        return sequencer.PushBack("Factory").then([](auto) {
          return StatusOr<WriteObject::WriteResult>(
              internal::AbortedError("stop test", GCP_ERROR_INFO()));
        });
      });

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  // This will call FlushStep -> mock->Flush()
  auto write = connection->Write(TestPayload(1));
  ASSERT_FALSE(write.is_ready());

  // Trigger the Flush error in the mock
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(false);  // This makes the lambda return TransientError

  // The error in OnFlush triggers Resume(), which calls the mock_factory.
  // Allow the factory callback to proceed.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Factory");
  next.first.set_value(true);

  // The write future should now be ready, containing the error from the
  // factory.
  EXPECT_THAT(write.get(), StatusIs(StatusCode::kAborted));

  EXPECT_FALSE(captured_request.has_write_object_spec());
  EXPECT_TRUE(captured_request.has_append_object_spec());
  EXPECT_TRUE(captured_request.append_object_spec().has_write_handle());
  EXPECT_EQ(captured_request.append_object_spec().write_handle().handle(),
            "test-handle");
  EXPECT_EQ(captured_request.append_object_spec().generation(), 12345);
  EXPECT_EQ(captured_request.append_object_spec().object(), "test-object");
  EXPECT_EQ(captured_request.append_object_spec().bucket(),
            "projects/_/buckets/test-bucket");
}

TEST(WriteConnectionResumed, ResumeUsesAppendObjectSpecFromInitialRequest) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  initial_request.mutable_append_object_spec()->set_bucket(
      "projects/_/buckets/test-bucket");
  initial_request.mutable_append_object_spec()->set_object("test-object");

  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_resource()->set_generation(12345);

  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));

  // Expect Flush to be called because flush_ is true by default.
  // Make it fail to trigger Resume().
  EXPECT_CALL(*mock, Flush(_)).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then([](auto f) {
      if (f.get()) return google::cloud::Status{};  // Should not be true
      return TransientError();
    });
  });

  MockFactory mock_factory;
  google::storage::v2::BidiWriteObjectRequest captured_request;
  EXPECT_CALL(mock_factory, Call(_))
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest request) {
        captured_request = std::move(request);
        return sequencer.PushBack("Factory").then([](auto) {
          return StatusOr<WriteObject::WriteResult>(
              internal::AbortedError("stop test", GCP_ERROR_INFO()));
        });
      });

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  // This will call FlushStep -> mock->Flush()
  auto write = connection->Write(TestPayload(1));
  ASSERT_FALSE(write.is_ready());

  // Trigger the Flush error in the mock
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(false);  // This makes the lambda return TransientError

  // The error in OnFlush triggers Resume(), which calls the mock_factory.
  // Allow the factory callback to proceed.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Factory");
  next.first.set_value(true);

  // The write future should now be ready, containing the error from the
  // factory.
  EXPECT_THAT(write.get(), StatusIs(StatusCode::kAborted));

  EXPECT_FALSE(captured_request.has_write_object_spec());
  EXPECT_TRUE(captured_request.has_append_object_spec());
  EXPECT_FALSE(captured_request.append_object_spec().has_write_handle());
  EXPECT_EQ(captured_request.append_object_spec().generation(), 12345);
  EXPECT_EQ(captured_request.append_object_spec().object(), "test-object");
  EXPECT_EQ(captured_request.append_object_spec().bucket(),
            "projects/_/buckets/test-bucket");
}

TEST(WriteConnectionResumed, NoConcurrentWritesWhenFlushAndWriteRace) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, Flush(_)).WillRepeatedly([&](auto) {
    return sequencer.PushBack("Flush").then([](auto) { return Status{}; });
  });

  // Make Write detect concurrent invocations. If two writes run concurrently
  // the compare_exchange will fail and the test will fail.
  std::atomic<bool> in_write{false};
  EXPECT_CALL(*mock, Write(_)).WillRepeatedly([&](auto) {
    bool expected = false;
    EXPECT_TRUE(in_write.compare_exchange_strong(expected, true));
    // Simulate some work that allows a concurrent write to attempt to run.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    in_write.store(false);
    return make_ready_future(Status{});
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  // Use non-zero watermarks so the 1 KiB `Write()` below is not blocked as a
  // high-water mark waiter. With `Options{}` it would only complete once the
  // buffer drains, which this mock (persisted size fixed at 0) never reports.
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, WatermarkOptions());

  // Start a flush which will call impl->Flush() and block.
  auto flush_future = connection->Flush({});

  // Immediately perform a user Write after the flush started. This can race
  // with the OnFlush-driven write continuation.
  auto write_future = connection->Write(TestPayload(1024));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  // Wait for both futures to complete with a timeout to avoid indefinite hang.
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!write_future.is_ready() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!flush_future.is_ready() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  ASSERT_TRUE(write_future.is_ready());
  ASSERT_TRUE(flush_future.is_ready());
  EXPECT_THAT(write_future.get(), StatusIs(StatusCode::kOk));
  EXPECT_THAT(flush_future.get(), StatusIs(StatusCode::kOk));
}

TEST(WriteConnectionResumed, WriteHandleAssignmentAfterResume) {
  struct {
    bool use_write_object_spec;
    std::string bucket, object, handle;
    std::int64_t generation;
  } cases[] = {
      {false, "projects/_/buckets/test-bucket", "test-object",
       "expected-handle", 12345},
      {true, "bucket1", "object1", "handle1", 111},
      {false, "bucket2", "object2", "handle2", 222},
  };

  for (auto const& tc : cases) {
    AsyncSequencer<bool> sequencer;
    auto mock = std::make_unique<MockAsyncWriterConnection>();
    google::storage::v2::BidiWriteObjectRequest req;
    if (tc.use_write_object_spec) {
      req.mutable_write_object_spec()->mutable_resource()->set_bucket(
          tc.bucket);
      req.mutable_write_object_spec()->mutable_resource()->set_name(tc.object);
    } else {
      req.mutable_append_object_spec()->set_bucket(tc.bucket);
      req.mutable_append_object_spec()->set_object(tc.object);
    }
    google::storage::v2::BidiWriteObjectResponse resp;
    resp.mutable_write_handle()->set_handle(tc.handle);
    resp.mutable_resource()->set_generation(tc.generation);

    EXPECT_CALL(*mock, PersistedState)
        .WillRepeatedly(Return(MakePersistedState(0)));
    EXPECT_CALL(*mock, Flush(_)).WillOnce([&](auto) {
      return sequencer.PushBack("Flush").then([](auto f) {
        if (f.get()) return google::cloud::Status{};
        return TransientError();
      });
    });

    MockFactory mock_factory;
    google::storage::v2::BidiWriteObjectRequest captured;
    EXPECT_CALL(mock_factory, Call(_))
        .WillOnce([&](google::storage::v2::BidiWriteObjectRequest r) {
          captured = std::move(r);
          return sequencer.PushBack("Factory").then([](auto) {
            return StatusOr<WriteObject::WriteResult>(
                internal::AbortedError("stop test", GCP_ERROR_INFO()));
          });
        });

    auto conn = MakeWriterConnectionResumed(mock_factory.AsStdFunction(),
                                            std::move(mock), req, nullptr, resp,
                                            Options{});
    auto write = conn->Write(TestPayload(1));
    sequencer.PopFrontWithName().first.set_value(false);
    sequencer.PopFrontWithName().first.set_value(true);

    EXPECT_THAT(write.get(), StatusIs(StatusCode::kAborted));
    EXPECT_TRUE(captured.has_append_object_spec());
    EXPECT_EQ(captured.append_object_spec().bucket(), tc.bucket);
    EXPECT_EQ(captured.append_object_spec().object(), tc.object);
    EXPECT_EQ(captured.append_object_spec().generation(), tc.generation);
    EXPECT_TRUE(captured.append_object_spec().has_write_handle());
    EXPECT_EQ(captured.append_object_spec().write_handle().handle(), tc.handle);
  }
}

TEST(WriterConnectionResumed, OnQueryUpdatesWriteHandle) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto* mock_ptr = mock.get();

  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_write_handle()->set_handle("initial-handle");

  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  EXPECT_CALL(*mock_ptr, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });

  google::storage::v2::BidiWriteHandle new_handle;
  new_handle.set_handle("updated-handle");
  EXPECT_CALL(*mock_ptr, WriteHandle).WillRepeatedly(Return(new_handle));

  auto const expected_payload = std::string(1024, 'A');

  EXPECT_CALL(*mock_ptr, Flush(_))
      .WillOnce([&, mock_persisted_size](auto const& p) {
        EXPECT_EQ(p.size(), expected_payload.size());
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto f) {
          if (f.get()) {
            *mock_persisted_size = 1024;
            return Status{};
          }
          return TransientError();
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto current_handle = connection->WriteHandle();
  ASSERT_TRUE(current_handle.has_value());
  EXPECT_EQ(current_handle->handle(), "initial-handle");

  auto flush = connection->Flush(storage::WritePayload(expected_payload));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  EXPECT_THAT(flush.get(), StatusIs(StatusCode::kOk));

  current_handle = connection->WriteHandle();
  ASSERT_TRUE(current_handle.has_value());
  EXPECT_EQ(current_handle->handle(), "updated-handle");
}

TEST(WriterConnectionResumed, ResetWriteOffsetOnResume) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto* mock_ptr = mock.get();

  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_write_handle()->set_handle("initial-handle");

  auto mock_hash =
      std::make_shared<google::cloud::storage::testing::MockHashFunction>();
  EXPECT_CALL(*mock_hash, Update(::testing::An<std::int64_t>(),
                                 ::testing::An<absl::Cord const&>(),
                                 ::testing::An<std::uint32_t>()))
      .WillRepeatedly(Return(Status()));

  EXPECT_CALL(*mock_ptr, PersistedState)
      .WillOnce(Return(MakePersistedState(0)));

  auto const payload = TestPayload(2048);

  EXPECT_CALL(*mock_ptr, Flush(_)).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then([](auto f) {
      if (f.get()) return Status{};
      return TransientError();
    });
  });

  MockFactory mock_factory;
  auto mock_stream =
      std::make_unique<google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
          google::storage::v2::BidiWriteObjectRequest,
          google::storage::v2::BidiWriteObjectResponse>>();
  auto* mock_stream_ptr = mock_stream.get();

  EXPECT_CALL(mock_factory, Call(_))
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        WriteObject::WriteResult result;
        result.stream = std::move(mock_stream);
        result.first_response.mutable_write_handle()->set_handle("new-handle");
        result.first_response.set_persisted_size(1024);
        return sequencer.PushBack("Factory").then(
            [r = std::move(result)](auto) mutable {
              return StatusOr<WriteObject::WriteResult>(std::move(r));
            });
      });

  EXPECT_CALL(*mock_stream_ptr, Write(_, _))
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions) {
        EXPECT_EQ(GetContent(request.checksummed_data()).size(), 1024);
        EXPECT_EQ(GetContent(request.checksummed_data()),
                  std::string(1024, 'A'));
        return sequencer.PushBack("StreamWrite").then([](auto) {
          return true;
        });
      });

  google::storage::v2::BidiWriteObjectResponse read_response1;
  read_response1.set_persisted_size(2048);
  EXPECT_CALL(*mock_stream_ptr, Read).WillOnce([&, read_response1]() {
    return sequencer.PushBack("StreamRead1").then([read_response1](auto) {
      return std::make_optional(read_response1);
    });
  });

  EXPECT_CALL(*mock_stream_ptr, Finish)
      .WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*mock_stream_ptr, Cancel).WillRepeatedly(Return());

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, mock_hash,
      first_response,
      Options{}
          .set<storage::BufferedUploadLwmOption>(1024)
          .set<storage::BufferedUploadHwmOption>(2048));

  future<Status> write = connection->Write(payload);
  ASSERT_FALSE(write.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Factory");
  next.first.set_value(true);
  ASSERT_FALSE(write.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamWrite");
  next.first.set_value(true);
  ASSERT_FALSE(write.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamRead1");
  next.first.set_value(true);

  ASSERT_TRUE(write.is_ready());
  EXPECT_THAT(write.get(), StatusIs(StatusCode::kOk));
}

TEST(WriterConnectionResumed, ResumeUsesSizeFromFirstResponse) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto* mock_ptr = mock.get();

  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_write_handle()->set_handle("initial-handle");

  auto mock_hash =
      std::make_shared<google::cloud::storage::testing::MockHashFunction>();
  EXPECT_CALL(*mock_hash, Update(::testing::An<std::int64_t>(),
                                 ::testing::An<absl::Cord const&>(),
                                 ::testing::An<std::uint32_t>()))
      .WillRepeatedly(Return(Status()));

  EXPECT_CALL(*mock_ptr, PersistedState)
      .WillOnce(Return(MakePersistedState(0)));

  auto const payload = TestPayload(2048);

  EXPECT_CALL(*mock_ptr, Flush(_)).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then([](auto f) {
      if (f.get()) return Status{};
      return TransientError();
    });
  });

  MockFactory mock_factory;
  auto mock_stream =
      std::make_unique<google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
          google::storage::v2::BidiWriteObjectRequest,
          google::storage::v2::BidiWriteObjectResponse>>();
  auto* mock_stream_ptr = mock_stream.get();

  EXPECT_CALL(mock_factory, Call(_))
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        WriteObject::WriteResult result;
        result.stream = std::move(mock_stream);
        result.first_response.mutable_write_handle()->set_handle("new-handle");
        result.first_response.set_persisted_size(2048);
        return sequencer.PushBack("Factory").then(
            [r = std::move(result)](auto) mutable {
              return StatusOr<WriteObject::WriteResult>(std::move(r));
            });
      });

  EXPECT_CALL(*mock_stream_ptr, Write(_, _))
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions) {
        EXPECT_EQ(request.write_offset(), 2048);
        return sequencer.PushBack("StateLookupWrite").then([](auto) {
          return true;
        });
      });

  google::storage::v2::BidiWriteObjectResponse read_response;
  read_response.set_persisted_size(2048);
  EXPECT_CALL(*mock_stream_ptr, Read).WillOnce([&, read_response]() {
    return sequencer.PushBack("StreamRead1").then([read_response](auto) {
      return std::make_optional(read_response);
    });
  });

  EXPECT_CALL(*mock_stream_ptr, Finish)
      .WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*mock_stream_ptr, Cancel).WillRepeatedly(Return());

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, mock_hash,
      first_response, Options{});

  auto write = connection->Write(payload);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Factory");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StateLookupWrite");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamRead1");
  next.first.set_value(true);

  EXPECT_THAT(write.get(), StatusIs(StatusCode::kOk));
}

TEST(WriterConnectionResumed, ResumeUsesChecksumsFromFirstResponse) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto* mock_ptr = mock.get();

  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_write_handle()->set_handle("initial-handle");

  auto mock_hash =
      std::make_shared<google::cloud::storage::testing::MockHashFunction>();
  EXPECT_CALL(*mock_hash, Update(::testing::An<std::int64_t>(),
                                 ::testing::An<absl::Cord const&>(),
                                 ::testing::An<std::uint32_t>()))
      .WillRepeatedly(Return(Status()));

  EXPECT_CALL(*mock_ptr, PersistedState)
      .WillOnce(Return(MakePersistedState(0)));

  auto const payload = TestPayload(2048);

  EXPECT_CALL(*mock_ptr, Flush(_)).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then([](auto f) {
      if (f.get()) return Status{};
      return TransientError();
    });
  });

  MockFactory mock_factory;
  auto mock_stream =
      std::make_unique<google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
          google::storage::v2::BidiWriteObjectRequest,
          google::storage::v2::BidiWriteObjectResponse>>();
  auto* mock_stream_ptr = mock_stream.get();

  EXPECT_CALL(mock_factory, Call(_))
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        WriteObject::WriteResult result;
        result.stream = std::move(mock_stream);
        result.first_response.mutable_write_handle()->set_handle("new-handle");
        result.first_response.set_persisted_size(2048);
        // Set checksums in response!
        result.first_response.mutable_persisted_data_checksums()->set_crc32c(
            12345);
        return sequencer.PushBack("Factory").then(
            [r = std::move(result)](auto) mutable {
              return StatusOr<WriteObject::WriteResult>(std::move(r));
            });
      });

  EXPECT_CALL(*mock_stream_ptr, Write(_, _))
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions) {
        EXPECT_EQ(request.write_offset(), 2048);
        return sequencer.PushBack("StateLookupWrite").then([](auto) {
          return true;
        });
      });

  google::storage::v2::BidiWriteObjectResponse read_response;
  read_response.set_persisted_size(2048);
  EXPECT_CALL(*mock_stream_ptr, Read).WillOnce([&, read_response]() {
    return sequencer.PushBack("StreamRead1").then([read_response](auto) {
      return std::make_optional(read_response);
    });
  });

  EXPECT_CALL(*mock_stream_ptr, Finish)
      .WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*mock_stream_ptr, Cancel).WillRepeatedly(Return());

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, mock_hash,
      first_response, Options{});

  auto write = connection->Write(payload);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Factory");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StateLookupWrite");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamRead1");
  next.first.set_value(true);

  EXPECT_THAT(write.get(), StatusIs(StatusCode::kOk));
}

TEST(WriterConnectionResumed, CloseEmpty) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  EXPECT_CALL(*mock, UploadId).WillOnce(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Close).WillRepeatedly([&](auto) {
    return sequencer.PushBack("Close").then([](auto f) -> Status {
      if (!f.get()) return TransientError();
      return Status{};
    });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  auto close = connection->Close({});
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Close");
  next.first.set_value(true);
  EXPECT_STATUS_OK(close.get());
}

TEST(WriterConnectionResumed, DuplicateCloseFails) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Close).WillOnce([](auto) {
    return make_ready_future(Status{});
  });

  MockFactory mock_factory;
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto close1 = connection->Close({});
  auto close2 = connection->Close({});

  EXPECT_STATUS_OK(close1.get());
  EXPECT_THAT(close2.get(), StatusIs(StatusCode::kFailedPrecondition));
}

TEST(WriterConnectionResumed, CloseWithPayload) {
  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  auto expected_write_size = [](std::size_t n) {
    return ResultOf(
        "payload size", [](auto payload) { return payload.size(); }, Eq(n));
  };

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  // The payload is flushed first.
  EXPECT_CALL(*mock, Flush(expected_write_size(8 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto) {
          *mock_persisted_size = 8 * 1024;
          return Status{};
        });
      });
  // Then the stream is closed with empty payload.
  EXPECT_CALL(*mock, Close(expected_write_size(0))).WillOnce([&](auto) {
    return sequencer.PushBack("Close").then([](auto) { return Status{}; });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto close = connection->Close(TestPayload(8 * 1024));
  ASSERT_FALSE(close.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Close");
  next.first.set_value(true);

  EXPECT_STATUS_OK(close.get());
}

TEST(WriterConnectionResumed, CloseFailsAndResumeFails) {
  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto resume_error = PermanentError();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Close).WillOnce([&](auto) {
    return sequencer.PushBack("Close").then(
        [](auto) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&](auto) {
    return sequencer.PushBack("Retry").then(
        [&](auto) { return StatusOr<WriteObject::WriteResult>(resume_error); });
  });

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto close = connection->Close({});
  ASSERT_FALSE(close.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Close");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Retry");
  next.first.set_value(true);

  EXPECT_THAT(close.get(), StatusIs(resume_error.code()));
}

TEST(WriterConnectionResumed, CloseFailsAndResumeSucceedsButNotClosed) {
  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto close_error = TransientError();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Close).WillOnce([&](auto) {
    return sequencer.PushBack("Close").then(
        [close_error](auto) { return close_error; });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&](auto) {
    return sequencer.PushBack("Resume").then([](auto) {
      google::storage::v2::BidiWriteObjectResponse response;
      response.set_persisted_size(0);
      return StatusOr<WriteObject::WriteResult>(
          WriteObject::WriteResult{nullptr, response});
    });
  });

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto close = connection->Close({});
  ASSERT_FALSE(close.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Close");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  EXPECT_THAT(close.get(), StatusIs(close_error.code()));
}

TEST(WriterConnectionResumed, CloseFailsAndResumeSucceedsAndFinalized) {
  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto close_error = TransientError();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Close).WillOnce([&](auto) {
    return sequencer.PushBack("Close").then(
        [close_error](auto) { return close_error; });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&](auto) {
    return sequencer.PushBack("Resume").then([](auto) {
      google::storage::v2::BidiWriteObjectResponse response;
      *response.mutable_resource() = TestObject();
      return StatusOr<WriteObject::WriteResult>(
          WriteObject::WriteResult{nullptr, response});
    });
  });

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto close = connection->Close({});
  ASSERT_FALSE(close.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Close");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  EXPECT_STATUS_OK(close.get());
}

TEST(WriterConnectionResumed, CloseAfterFinalizeFails) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Finalize).WillOnce([](auto) {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  MockFactory mock_factory;
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto finalize = connection->Finalize({});
  auto close = connection->Close({});

  EXPECT_STATUS_OK(finalize.get());
  EXPECT_THAT(close.get(), StatusIs(StatusCode::kFailedPrecondition));
}

TEST(WriterConnectionResumed, FinalizeAfterCloseFails) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Close).WillOnce([](auto) {
    return make_ready_future(Status{});
  });

  MockFactory mock_factory;
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto close = connection->Close({});
  auto finalize = connection->Finalize({});

  EXPECT_STATUS_OK(close.get());
  EXPECT_THAT(finalize.get(), StatusIs(StatusCode::kFailedPrecondition));
}

TEST(WriterConnectionResumed, DuplicateFinalizeFails) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Finalize).WillOnce([](auto) {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  MockFactory mock_factory;
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto finalize1 = connection->Finalize({});
  auto finalize2 = connection->Finalize({});

  EXPECT_STATUS_OK(finalize1.get());
  EXPECT_THAT(finalize2.get(), StatusIs(StatusCode::kFailedPrecondition));
}

/// Fixture parameterized by whether the terminal error comes from a failed
/// reconnect (`true`) or a permanent write error (`false`).
class WriterConnectionResumedErrorTest : public ::testing::TestWithParam<bool> {
 protected:
  void SetUp() override {
    auto mock = std::make_unique<MockAsyncWriterConnection>();
    auto persisted = std::make_shared<std::int64_t>(0);
    mock_lifetime_ = persisted;
    EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
      return MakePersistedState(*persisted);
    });
    EXPECT_CALL(*mock, Write).WillOnce(Return(write_rpc_.get_future()));
    EXPECT_CALL(*mock, Flush).Times(0);
    bool const reconnect_fails = GetParam();
    if (reconnect_fails) {
      write_error_ = TransientError();
      // Use a distinct status to verify the reconnect error is returned.
      expected_error_ =
          Status(StatusCode::kDeadlineExceeded, "reconnect failed");
      EXPECT_CALL(factory_, Call)
          .WillOnce(Return(make_ready_future(
              StatusOr<WriteObject::WriteResult>(expected_error_))));
    } else {
      // Include `ErrorInfo` so tests verify the exact status is preserved.
      write_error_ =
          Status(StatusCode::kFailedPrecondition, "Object is finalized",
                 ErrorInfo("FINALIZED", "storage.googleapis.com", {}));
      expected_error_ = write_error_;
      EXPECT_CALL(factory_, Call).Times(0);
    }
    connection_ =
        MakeWriterConnectionResumed(factory_.AsStdFunction(), std::move(mock),
                                    {}, nullptr, {}, WatermarkOptions());
  }

  Status write_error_;
  Status expected_error_;
  MockFactory factory_;
  promise<Status> write_rpc_;
  // Only the underlying mock's `PersistedState` action owns the backing
  // `shared_ptr` after `SetUp()`, so expiration tracks mock destruction.
  std::weak_ptr<std::int64_t> mock_lifetime_;
  std::unique_ptr<storage::AsyncWriterConnection> connection_;
};

/// @test Verify that `Flush()` calls after a background write error complete
/// immediately with the stored error and do not retain the connection once the
/// `AsyncWriter` is destroyed.
TEST_P(WriterConnectionResumedErrorTest,
       FlushAfterBackgroundWriteErrorReturnsStoredError) {
  storage::AsyncToken token = MakeAsyncToken(connection_.get());
  auto writer = std::make_unique<storage::AsyncWriter>(std::move(connection_));
  // Below both the 16 KiB low-water mark and 32 KiB high-water mark, so the
  // call sends a plain `Write()` RPC and returns its token immediately.
  future<StatusOr<storage::AsyncToken>> write =
      writer->Write(std::move(token), TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  ASSERT_STATUS_OK(write.get());
  write_rpc_.set_value(write_error_);

  ASSERT_FALSE(mock_lifetime_.expired());
  future<Status> flush = writer->Flush();
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), Eq(expected_error_));
  future<Status> second_flush = writer->Flush();
  ASSERT_TRUE(second_flush.is_ready());
  EXPECT_THAT(second_flush.get(), Eq(expected_error_));
  writer.reset();
  EXPECT_TRUE(mock_lifetime_.expired());
}

/// @test Verify that a queued `Flush()` and a `Flush()` started from its error
/// continuation both complete with the stored error without issuing another
/// RPC.
TEST_P(WriterConnectionResumedErrorTest,
       FlushFromErrorCallbackReturnsStoredError) {
  future<Status> write = connection_->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  ASSERT_STATUS_OK(write.get());
  future<Status> queued_flush = connection_->Flush({});
  ASSERT_FALSE(queued_flush.is_ready());
  future<Status> nested_flush;
  future<void> callback_done = queued_flush.then([&](future<Status> result) {
    EXPECT_THAT(result.get(), Eq(expected_error_));
    nested_flush = connection_->Flush({});
    EXPECT_TRUE(nested_flush.is_ready());
  });
  write_rpc_.set_value(write_error_);
  ASSERT_TRUE(callback_done.is_ready());
  ASSERT_TRUE(nested_flush.is_ready());
  EXPECT_THAT(nested_flush.get(), Eq(expected_error_));
}

/// @test Verify that a `Flush()` started from a failed high-water mark waiter
/// continuation completes immediately with the stored error. `SetError()`
/// notifies waiters before pending flushes, so `resume_status_` must already
/// be published there.
TEST_P(WriterConnectionResumedErrorTest,
       FlushFromBlockedWriteCallbackReturnsStoredError) {
  future<Status> first_write = connection_->Write(TestPayload(1024));
  ASSERT_TRUE(first_write.is_ready());
  ASSERT_STATUS_OK(first_write.get());
  // Reach the 32 KiB high-water mark while the first write is in flight.
  future<Status> blocked_write = connection_->Write(TestPayload(31 * 1024));
  ASSERT_FALSE(blocked_write.is_ready());
  future<void> callback_done = blocked_write.then([&](future<Status> result) {
    EXPECT_THAT(result.get(), Eq(expected_error_));
    future<Status> flush = connection_->Flush({});
    ASSERT_TRUE(flush.is_ready());
    EXPECT_THAT(flush.get(), Eq(expected_error_));
  });
  write_rpc_.set_value(write_error_);
  ASSERT_TRUE(callback_done.is_ready());
}

INSTANTIATE_TEST_SUITE_P(WriteConnectionResumed,
                         WriterConnectionResumedErrorTest, ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "ReconnectFailed" : "Permanent";
                         });

/// @test Verify that a permanent error does not attempt a resume, and that
/// subsequent `Write()` and `Flush()` calls fail immediately with the stored
/// error and release their payloads while the connection is still alive.
TEST(WriteConnectionResumed, PermanentErrorNoResume) {
  // Declared before `connection` so the backing storage and flags outlive any
  // `Cord` retained by the connection. Use 64 KiB so appending to the resend
  // buffer shares the external reference rather than copying.
  std::string const payload_data(64 * 1024, 'x');
  bool write_payload_released = false;
  bool flush_payload_released = false;
  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto failed_precondition = Status(StatusCode::kFailedPrecondition,
                                    "another writer became exclusive");

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then(
        [failed_precondition](auto) { return failed_precondition; });
  });

  MockFactory mock_factory;
  // factory_ should NOT be called because error is permanent
  // (FAILED_PRECONDITION).
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, WatermarkOptions());

  // Fill to the 32 KiB high-water mark so the write flushes and stays pending.
  future<Status> write = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(write.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, Eq("Flush"));
  next.first.set_value(true);

  EXPECT_THAT(write.get(), StatusIs(StatusCode::kFailedPrecondition));
  future<Status> rejected_write = connection->Write(storage::WritePayload(
      absl::MakeCordFromExternal(payload_data, [&write_payload_released] {
        write_payload_released = true;
      })));
  ASSERT_TRUE(rejected_write.is_ready());
  EXPECT_THAT(rejected_write.get(), Eq(failed_precondition));
  EXPECT_TRUE(write_payload_released);

  future<Status> rejected_flush = connection->Flush(storage::WritePayload(
      absl::MakeCordFromExternal(payload_data, [&flush_payload_released] {
        flush_payload_released = true;
      })));
  ASSERT_TRUE(rejected_flush.is_ready());
  EXPECT_THAT(rejected_flush.get(), Eq(failed_precondition));
  EXPECT_TRUE(flush_payload_released);
}

/// @test Verify that when a custom retry policy treats a normally retryable
/// error as permanent, no resume is attempted and a subsequent `Flush()` fails
/// immediately with that error.
TEST(WriteConnectionResumed, CustomRetryPolicyOption) {
  struct CustomAsyncRetryPolicy : public storage::AsyncRetryPolicy {
    std::unique_ptr<storage::AsyncRetryPolicy> clone() const override {
      return std::make_unique<CustomAsyncRetryPolicy>();
    }
    bool OnFailure(Status const&) override { return false; }
    bool IsExhausted() const override { return false; }
    bool IsPermanentFailure(Status const& s) const override {
      return s.code() == StatusCode::kUnavailable;
    }
  };

  AsyncSequencer<bool> sequencer;
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then(
        [](auto) { return TransientError(); });
  });

  MockFactory mock_factory;
  // factory_ should NOT be called because error is permanent per custom policy.
  EXPECT_CALL(mock_factory, Call).Times(0);

  Options options = WatermarkOptions().set<storage::AsyncRetryPolicyOption>(
      std::make_shared<CustomAsyncRetryPolicy>());

  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, options);

  // Fill to the 32 KiB high-water mark so the write flushes and stays pending.
  future<Status> write = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(write.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, Eq("Flush"));
  next.first.set_value(true);

  ASSERT_TRUE(write.is_ready());
  EXPECT_THAT(write.get(), Eq(TransientError()));
  future<Status> flush = connection->Flush({});
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), Eq(TransientError()));
}

/// Test case for an operation issued from inside a `Flush()` continuation.
struct ChainedOpCase {
  std::string name;
  std::function<future<Status>(storage::AsyncWriterConnection&)> start_op;
  std::string expected_call;
};

class WriterConnectionResumedFlushCallbackTest
    : public ::testing::TestWithParam<ChainedOpCase> {};

/// @test Verify that an operation chained from a `Flush()` continuation is
/// dispatched to the underlying connection before the continuation returns.
TEST_P(WriterConnectionResumedFlushCallbackTest,
       ChainedOpDispatchedBeforeCallbackReturns) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);
  EXPECT_CALL(*mock, Close).WillRepeatedly([&](auto const&) {
    ++*calls;
    return sequencer.PushBack("Close").then([](auto) { return Status{}; });
  });
  EXPECT_CALL(*mock, Finalize).WillRepeatedly([&](auto const&) {
    ++*calls;
    return sequencer.PushBack("Finalize").then([](auto) {
      return make_status_or(TestObject());
    });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  // Use non-zero watermarks so a small `Write()` is dispatched as a `Write`
  // rather than a `Flush` (the default low-water mark of 0 always flushes).
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto flush = connection->Flush(TestPayload(1024));
  ASSERT_THAT(*calls, Eq(1));

  // Chain the next operation from `flush`'s continuation. Because `flush` is
  // already satisfied when this callback runs, the writer must already be idle
  // so the chained operation dispatches synchronously (`*calls == 2`) before
  // the callback returns.
  future<Status> chained_op;
  auto callback_done = flush.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    chained_op = GetParam().start_op(*connection);
    EXPECT_THAT(*calls, Eq(2));
  });

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, Eq("Flush"));
  next.first.set_value(true);
  ASSERT_TRUE(callback_done.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, Eq(GetParam().expected_call));
  next.first.set_value(true);
  EXPECT_STATUS_OK(chained_op.get());
}

INSTANTIATE_TEST_SUITE_P(
    WriteConnectionResumed, WriterConnectionResumedFlushCallbackTest,
    ::testing::Values(ChainedOpCase{"Flush",
                                    [](storage::AsyncWriterConnection& c) {
                                      return c.Flush(TestPayload(1024));
                                    },
                                    "Flush"},
                      ChainedOpCase{"EmptyFlush",
                                    [](storage::AsyncWriterConnection& c) {
                                      return c.Flush(storage::WritePayload{});
                                    },
                                    "Flush"},
                      ChainedOpCase{"Write",
                                    [](storage::AsyncWriterConnection& c) {
                                      return c.Write(TestPayload(1024));
                                    },
                                    "Write"},
                      ChainedOpCase{"Close",
                                    [](storage::AsyncWriterConnection& c) {
                                      return c.Close(storage::WritePayload{});
                                    },
                                    "Close"},
                      ChainedOpCase{"Finalize",
                                    [](storage::AsyncWriterConnection& c) {
                                      return c.Finalize(storage::WritePayload{})
                                          .then([](auto f) {
                                            return f.get().status();
                                          });
                                    },
                                    "Finalize"}),
    [](::testing::TestParamInfo<ChainedOpCase> const& info) {
      return info.param.name;
    });

/// @test Verify that a `Flush()` continuation handing the next `Flush()` to
/// another thread does not race with `OnQuery()` on `state_`.
TEST(WriteConnectionResumed, FlushCallbackCrossThreadFlush) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto mock_persisted_size = std::make_shared<std::int64_t>(0);

  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, Flush).WillRepeatedly([&](storage::WritePayload const& p) {
    auto const size = static_cast<std::int64_t>(p.size());
    return sequencer.PushBack("Flush").then(
        [mock_persisted_size, size](auto f) {
          if (!f.get()) return TransientError();
          *mock_persisted_size += size;
          return Status{};
        });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto f1 = connection->Flush(TestPayload(1024));
  auto next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");

  std::thread worker;
  future<Status> f2;
  auto callback_done = f1.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    promise<void> started;
    worker = std::thread([&] {
      started.set_value();
      f2 = connection->Flush(TestPayload(1024));
    });
    started.get_future().wait();
    // Give the worker time to enter the writer before this continuation
    // returns and `SetFlushed()` restarts the write loop. Joining here would
    // add a happens-before edge and hide any race from TSAN. The sleep only
    // makes the interleaving likely: the assertions below hold for any
    // interleaving, so a slow scheduler reduces race coverage but cannot
    // make this test fail.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  });
  next.first.set_value(true);
  // Completing the sequencer promise runs the whole chain inline, including
  // the `f1` continuation, so `worker` is assigned before `set_value()`
  // returns.
  ASSERT_TRUE(callback_done.is_ready());
  worker.join();

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  EXPECT_STATUS_OK(f2.get());
}

/// @test Verify that `Flush()` futures complete in the order they were issued,
/// even if the underlying connection completes the next flush inline.
TEST(WriteConnectionResumed, FlushFuturesCompleteInOrderWithInlineCompletion) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto mock_persisted_size = std::make_shared<std::int64_t>(0);

  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Flush1").then(
            [mock_persisted_size, size](auto) {
              *mock_persisted_size += size;
              return Status{};
            });
      })
      // Return an already-satisfied future so the second flush's continuation
      // runs inline when `FlushStep()` dispatches it.
      .WillOnce([mock_persisted_size](storage::WritePayload const& p) {
        *mock_persisted_size += static_cast<std::int64_t>(p.size());
        return make_ready_future(Status{});
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto initial_request = google::storage::v2::BidiWriteObjectRequest{};
  auto first_response = google::storage::v2::BidiWriteObjectResponse{};
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock), initial_request, nullptr,
      first_response, Options{});

  auto f1 = connection->Flush(TestPayload(1024));
  auto f2 = connection->Flush(TestPayload(1024));

  std::vector<int> completion_order;
  auto done1 = f1.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    completion_order.push_back(1);
  });
  auto done2 = f2.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    completion_order.push_back(2);
  });

  // Complete the first flush; the write loop then dispatches the second flush,
  // which completes inline. `f1` must still complete before `f2`.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(true);

  ASSERT_TRUE(done1.is_ready());
  ASSERT_TRUE(done2.is_ready());
  EXPECT_THAT(completion_order, ElementsAre(1, 2));
}

/// @test Verify that a small `Write()` issued while a second `Flush()` is
/// queued does not cancel that pending flush.
TEST(WriteConnectionResumed, SmallWriteDoesNotCancelQueuedFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto f1 = connection->Flush(TestPayload(1024));
  auto f2 = connection->Flush(TestPayload(1024));
  // Below the low-water mark: on its own this `Write()` would not need a flush.
  auto w = connection->Write(TestPayload(1024));
  ASSERT_TRUE(w.is_ready());
  EXPECT_STATUS_OK(w.get());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(f1.is_ready());
  EXPECT_STATUS_OK(f1.get());
  ASSERT_FALSE(f2.is_ready());

  // `f2` is still pending, so the remaining data must be flushed, not written.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(f2.is_ready());
  EXPECT_STATUS_OK(f2.get());
}

/// @test Verify that a small `Write()` chained from a `Flush()` continuation
/// does not cancel a second `Flush()` that is still pending.
TEST(WriteConnectionResumed, ChainedSmallWriteDoesNotCancelQueuedFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto f1 = connection->Flush(TestPayload(1024));
  auto f2 = connection->Flush(TestPayload(1024));
  future<Status> chained;
  auto callback_done = f1.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    chained = connection->Write(TestPayload(1024));
  });

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(callback_done.is_ready());
  ASSERT_FALSE(f2.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(f2.is_ready());
  EXPECT_STATUS_OK(f2.get());
  EXPECT_STATUS_OK(chained.get());
}

/// @test Verify that `Write()` calls blocked at the high-water mark stay
/// blocked, and the buffer keeps being flushed, until the buffer drops below
/// the low-water mark.
TEST(WriteConnectionResumed, HwmWaitersStayBlockedUntilBelowLwm) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto w1 = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w1.is_ready());
  auto w2 = connection->Write(TestPayload(20 * 1024));
  ASSERT_FALSE(w2.is_ready());

  // Persisting the first 32 KiB leaves 20 KiB buffered, which is still above
  // the 16 KiB low-water mark.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  EXPECT_FALSE(w1.is_ready());
  EXPECT_FALSE(w2.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(w1.is_ready());
  EXPECT_STATUS_OK(w1.get());
  ASSERT_TRUE(w2.is_ready());
  EXPECT_STATUS_OK(w2.get());
}

/// @test Verify that an operation chained from a `Write()` blocked at the
/// high-water mark is dispatched before the continuation returns.
TEST(WriteConnectionResumed, HwmWriteCallbackChainedOpDispatchedBeforeReturn) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());
  future<Status> chained;
  auto callback_done = w.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    chained = connection->Write(TestPayload(1024));
    EXPECT_EQ(*calls, 2);
  });

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(callback_done.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  EXPECT_STATUS_OK(chained.get());
}

/// @test Verify that an operation chained from a `Write()` blocked at the
/// high-water mark is dispatched before the continuation returns when the
/// buffer shrinks as part of a `Resume()`.
TEST(WriteConnectionResumed, HwmWriteCallbackChainedOpDispatchedAfterResume) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);

  // The resumed stream reports that all 32 KiB were persisted.
  auto stream_persisted = std::make_shared<std::int64_t>(32 * 1024);
  auto stream_calls = std::make_shared<int>(0);
  auto stream = std::make_unique<MockStream>();
  RecordStreamWrites(*stream, sequencer, stream_persisted, stream_calls);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&](auto const&) {
    WriteObject::WriteResult result;
    result.stream = std::move(stream);
    result.first_response.set_persisted_size(32 * 1024);
    return make_ready_future(
        StatusOr<WriteObject::WriteResult>(std::move(result)));
  });
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());
  future<Status> chained;
  auto callback_done = w.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    chained = connection->Write(TestPayload(1024));
    EXPECT_EQ(*stream_calls, 1);
  });

  // Fail the flush to trigger a `Resume()`.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(false);
  ASSERT_TRUE(callback_done.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamWrite");
  next.first.set_value(true);
  EXPECT_STATUS_OK(chained.get());
}

/// @test Verify that a small `Write()` chained from a high-water mark
/// continuation during a `Resume()` does not cancel a pending `Flush()`.
TEST(WriteConnectionResumed, ChainedSmallWriteAfterResumeKeepsPendingFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);

  auto stream_persisted = std::make_shared<std::int64_t>(32 * 1024);
  auto stream_calls = std::make_shared<int>(0);
  auto stream = std::make_unique<MockStream>();
  RecordStreamWrites(*stream, sequencer, stream_persisted, stream_calls);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&](auto const&) {
    WriteObject::WriteResult result;
    result.stream = std::move(stream);
    result.first_response.set_persisted_size(32 * 1024);
    return make_ready_future(
        StatusOr<WriteObject::WriteResult>(std::move(result)));
  });
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());
  auto flush = connection->Flush(TestPayload(1024));
  future<Status> chained;
  auto callback_done = w.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    chained = connection->Write(TestPayload(1024));
  });

  // Fail the flush. The resumed stream reports 32 KiB persisted, leaving
  // 1 KiB (below the low-water mark) buffered for the pending `Flush()`.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(false);
  ASSERT_TRUE(callback_done.is_ready());
  ASSERT_FALSE(flush.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamFlush");
  next.first.set_value(true);
  ASSERT_TRUE(flush.is_ready());
  EXPECT_STATUS_OK(flush.get());
  EXPECT_STATUS_OK(chained.get());
}

/// @test Verify that a `Resume()` does not release `Write()` calls blocked at
/// the high-water mark while the buffer is still above the low-water mark.
TEST(WriteConnectionResumed, HwmWaitersStayBlockedAfterResumeUntilBelowLwm) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);

  // The resumed stream reports that nothing was persisted.
  auto stream_persisted = std::make_shared<std::int64_t>(0);
  auto stream_calls = std::make_shared<int>(0);
  auto stream = std::make_unique<MockStream>();
  RecordStreamWrites(*stream, sequencer, stream_persisted, stream_calls);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&](auto const&) {
    WriteObject::WriteResult result;
    result.stream = std::move(stream);
    result.first_response.set_persisted_size(0);
    return make_ready_future(
        StatusOr<WriteObject::WriteResult>(std::move(result)));
  });
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());

  // Fail the flush to trigger a `Resume()`. All 32 KiB are still buffered,
  // which is above the 16 KiB low-water mark, so `w` must stay blocked.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(false);
  EXPECT_FALSE(w.is_ready());

  // Once the resumed stream persists the data, `w` is released.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamFlush");
  next.first.set_value(true);
  ASSERT_TRUE(w.is_ready());
  EXPECT_STATUS_OK(w.get());
}

/// @test Verify that, with a zero low-water mark, a `Write()` blocked at the
/// high-water mark is released once the buffer drains, and that the writer
/// does not keep issuing empty flushes afterwards.
TEST(WriteConnectionResumed, HwmWaiterReleasedWhenBufferDrainsWithZeroLwm) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{},
      Options{}
          .set<storage::BufferedUploadLwmOption>(0)
          .set<storage::BufferedUploadHwmOption>(1024));

  auto w = connection->Write(TestPayload(1024));
  ASSERT_FALSE(w.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(w.is_ready());
  EXPECT_STATUS_OK(w.get());
  // The buffer is empty and no `Flush()` is pending, so no further calls.
  EXPECT_EQ(*calls, 1);
}

/// @test Verify that flush futures complete in FIFO order even when one server
/// flush satisfies several of them and a continuation chains a `Flush()` that
/// the underlying connection completes inline.
TEST(WriteConnectionResumed, ChainedInlineFlushDoesNotOvertakeEarlierFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&sequencer, persisted](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Flush1").then([persisted, size](auto) {
          *persisted += size;
          return Status{};
        });
      })
      // The chained `Flush()` completes inline, before `Flush()` returns.
      .WillOnce([persisted](storage::WritePayload const& p) {
        *persisted += static_cast<std::int64_t>(p.size());
        return make_ready_future(Status{});
      });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  std::vector<int> order;
  auto f1 = connection->Flush(TestPayload(1024));
  // Same target offset as `f1`, so one server flush satisfies both.
  auto f2 = connection->Flush(storage::WritePayload{});
  future<void> d3;
  auto d1 = f1.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    order.push_back(1);
    d3 = connection->Flush(TestPayload(1024)).then([&](future<Status> g) {
      EXPECT_STATUS_OK(g.get());
      order.push_back(3);
    });
  });
  auto d2 = f2.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    order.push_back(2);
  });

  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, Eq("Flush1"));
  next.first.set_value(true);
  ASSERT_TRUE(d1.is_ready());
  ASSERT_TRUE(d2.is_ready());
  ASSERT_TRUE(d3.is_ready());
  EXPECT_THAT(order, ElementsAre(1, 2, 3));
}

/// @test Verify that a `Flush()` chained from a `Write()` blocked at the
/// high-water mark, and completed inline, does not overtake a `Flush()` future
/// satisfied by the same server flush.
TEST(WriteConnectionResumed,
     HwmWaiterChainedInlineFlushDoesNotOvertakePendingFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&sequencer, persisted](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Flush1").then([persisted, size](auto) {
          *persisted += size;
          return Status{};
        });
      })
      .WillOnce([persisted](storage::WritePayload const& p) {
        *persisted += static_cast<std::int64_t>(p.size());
        return make_ready_future(Status{});
      });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  std::vector<int> order;
  // Released by the same server flush that satisfies `f2`.
  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());
  // Same target offset as the data already in flight.
  auto f2 = connection->Flush(storage::WritePayload{});
  future<void> d3;
  auto d1 = w.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    order.push_back(1);
    d3 = connection->Flush(TestPayload(1024)).then([&](future<Status> g) {
      EXPECT_STATUS_OK(g.get());
      order.push_back(3);
    });
  });
  auto d2 = f2.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    order.push_back(2);
  });

  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, Eq("Flush1"));
  next.first.set_value(true);
  ASSERT_TRUE(d1.is_ready());
  ASSERT_TRUE(d2.is_ready());
  ASSERT_TRUE(d3.is_ready());
  EXPECT_THAT(order, ElementsAre(1, 2, 3));
}

/// @test Verify that a chained operation failing inline with a permanent error
/// does not cause the write loop to issue another RPC on the failed
/// connection.
TEST(WriteConnectionResumed, ChainedOpPermanentErrorDoesNotRestartWriteLoop) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto write_calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&sequencer, persisted](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Flush").then([persisted, size](auto) {
          *persisted += size;
          return Status{};
        });
      });
  EXPECT_CALL(*mock, Write)
      .WillRepeatedly([write_calls](storage::WritePayload const&) {
        ++*write_calls;
        return make_ready_future(PermanentError());
      });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto f1 = connection->Flush(TestPayload(1024));
  auto callback_done = f1.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    // Fails inline; the data stays buffered on a now-failed connection.
    (void)connection->Write(TestPayload(1024));
  });

  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, Eq("Flush"));
  next.first.set_value(true);
  ASSERT_TRUE(callback_done.is_ready());
  // The buffered data must not be sent again on the failed connection.
  EXPECT_THAT(*write_calls, Eq(1));
  EXPECT_THAT(connection->Write(TestPayload(1)).get(),
              StatusIs(PermanentError().code()));
  future<Status> flush = connection->Flush({});
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), Eq(PermanentError()));
}

/// @test Verify that a chained operation failing inline with a permanent error
/// during a `Resume()` does not cause the write loop to issue another RPC on
/// the failed stream.
TEST(WriteConnectionResumed,
     ChainedOpPermanentErrorAfterResumeDoesNotRestartWriteLoop) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls);

  // Reporting all data persisted releases `w` as part of the resume itself;
  // the chained `Write()` then fails inline.
  auto stream_write_calls = std::make_shared<int>(0);
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillRepeatedly([stream_write_calls](
                          google::storage::v2::BidiWriteObjectRequest const&,
                          grpc::WriteOptions) {
        ++*stream_write_calls;
        return make_ready_future(false);
      });
  EXPECT_CALL(*stream, Finish).WillRepeatedly([] {
    return make_ready_future(PermanentError());
  });
  EXPECT_CALL(*stream, Cancel).WillRepeatedly(Return());
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&](auto const&) {
    WriteObject::WriteResult result;
    result.stream = std::move(stream);
    result.first_response.set_persisted_size(32 * 1024);
    return make_ready_future(
        StatusOr<WriteObject::WriteResult>(std::move(result)));
  });
  auto connection = MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());
  auto callback_done = w.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    (void)connection->Write(TestPayload(1024));
  });

  // A failed flush triggers the `Resume()`.
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, Eq("Flush"));
  next.first.set_value(false);
  ASSERT_TRUE(callback_done.is_ready());
  EXPECT_THAT(*stream_write_calls, Eq(1));
  EXPECT_THAT(connection->Write(TestPayload(1)).get(),
              StatusIs(PermanentError().code()));
}

/// Operations that may start the write loop from the calling thread.
enum class WriterOp { kWrite, kFlush, kFinalize, kClose };

std::string WriterOpName(WriterOp op) {
  switch (op) {
    case WriterOp::kWrite:
      return "Write";
    case WriterOp::kFlush:
      return "Flush";
    case WriterOp::kFinalize:
      return "Finalize";
    case WriterOp::kClose:
      return "Close";
  }
  return "Unknown";
}

/// Starts @p op on @p connection and returns its completion as a `Status`.
future<Status> StartWriterOp(storage::AsyncWriterConnection& connection,
                             WriterOp op) {
  switch (op) {
    case WriterOp::kWrite:
      return connection.Write(storage::WritePayload{});
    case WriterOp::kFlush:
      return connection.Flush(storage::WritePayload{});
    case WriterOp::kFinalize:
      return connection.Finalize(storage::WritePayload{})
          .then([](future<StatusOr<google::storage::v2::Object>> result) {
            return result.get().status();
          });
    case WriterOp::kClose:
      return connection.Close(storage::WritePayload{});
  }
  return make_ready_future(
      internal::UnknownError("unknown operation", GCP_ERROR_INFO()));
}

class WriterConnectionResumedLifetimeTest
    : public ::testing::TestWithParam<WriterOp> {};

/// @test Verify that no operation accesses the writer state after a
/// synchronous callback destroys the connection.
///
/// A second thread is required because the write loop is idle with a pending
/// future only while a `Flush()` callback is running, and that callback's
/// continuation holds a reference to the writer state. Calling the operation
/// from another thread while the `Flush()` callback is in flight lets the
/// callback unwind and drop its reference before the operation returns.
TEST_P(WriterConnectionResumedLifetimeTest,
       SurvivesConnectionDestroyedByCallback) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&sequencer, persisted](storage::WritePayload const& payload) {
        auto const size = static_cast<std::int64_t>(payload.size());
        return sequencer.PushBack("Flush").then(
            [persisted, size](future<bool>) {
              *persisted += size;
              return Status{};
            });
      })
      .WillOnce([](storage::WritePayload const&) {
        return make_ready_future(PermanentError());
      });
  EXPECT_CALL(*mock, Finalize).Times(0);
  EXPECT_CALL(*mock, Close).Times(0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, nullptr,
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  // Refill the buffer to the high-water mark so `blocked_write` remains pending
  // after the first flush completes.
  future<Status> flush_future = connection->Flush(TestPayload(32 * 1024));
  future<Status> blocked_write = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(blocked_write.is_ready());

  promise<void> flush_callback_started;
  promise<void> unblock_flush_callback;
  promise<void> flush_callback_returned;
  future<void> flush_done = flush_future.then([&](future<Status> result) {
    EXPECT_STATUS_OK(result.get());
    flush_callback_started.set_value();
    unblock_flush_callback.get_future().wait();
  });

  // Destroy `connection` and wait for the main thread to unwind the first
  // flush's continuation so the terminal operation holds the last reference to
  // the writer state.
  Status write_status;
  future<void> write_done = blocked_write.then([&](future<Status> result) {
    write_status = result.get();
    connection.reset();
    unblock_flush_callback.set_value();
    flush_callback_returned.get_future().wait();
  });

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, Eq("Flush"));

  future<Status> op_future;
  std::thread op_thread([&] {
    flush_callback_started.get_future().wait();
    op_future = StartWriterOp(*connection, GetParam());
  });
  next.first.set_value(true);
  flush_callback_returned.set_value();
  op_thread.join();

  ASSERT_TRUE(flush_done.is_ready());
  ASSERT_TRUE(write_done.is_ready());
  EXPECT_THAT(write_status, StatusIs(PermanentError().code()));
  EXPECT_THAT(op_future.get(), StatusIs(PermanentError().code()));
}

INSTANTIATE_TEST_SUITE_P(WriteConnectionResumed,
                         WriterConnectionResumedLifetimeTest,
                         ::testing::Values(WriterOp::kWrite, WriterOp::kFlush,
                                           WriterOp::kFinalize,
                                           WriterOp::kClose),
                         [](::testing::TestParamInfo<WriterOp> const& info) {
                           return WriterOpName(info.param);
                         });

/// The persisted size advances in multiples of this size in the tests below.
/// The resumed writer serves appendable uploads, where the service is not
/// expected to lag like this, but `state_lookup` allows the persisted size to
/// lag the bytes written, and the writer must not depend on it keeping up.
std::int64_t constexpr kPersistQuantum = 256 * 1024;

/// The service-side state of an upload simulated by
/// `ExpectQuantizedPersistence()`.
struct QuantizedUpload {
  std::int64_t sent = 0;
  std::int64_t persisted = 0;
  int empty_flushes = 0;
};

/// Configures `mock` so `Flush()` acknowledges every byte, but
/// `PersistedState()` only advances in `kPersistQuantum` multiples. Each call
/// is recorded in `sequencer` as
/// `"Write"`, `"Flush"`, `"EmptyFlush"`, `"Finalize"` or `"Close"`. Completing
/// a call with `false` fails it with a permanent error, which ends the upload
/// without a `Resume()`.
void ExpectQuantizedPersistence(
    MockAsyncWriterConnection& mock, AsyncSequencer<bool>& sequencer,
    std::shared_ptr<QuantizedUpload> const& upload) {
  EXPECT_CALL(mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(mock, PersistedState).WillRepeatedly([upload] {
    return MakePersistedState(upload->persisted);
  });
  EXPECT_CALL(mock, Write)
      .WillRepeatedly([&sequencer, upload](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Write").then([upload, size](future<bool> f) {
          if (!f.get()) return PermanentError();
          upload->sent += size;
          return Status{};
        });
      });
  EXPECT_CALL(mock, Flush)
      .WillRepeatedly([&sequencer, upload](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        if (size == 0) ++upload->empty_flushes;
        return sequencer.PushBack(size == 0 ? "EmptyFlush" : "Flush")
            .then([upload, size](future<bool> f) {
              if (!f.get()) return PermanentError();
              upload->sent += size;
              upload->persisted =
                  upload->sent / kPersistQuantum * kPersistQuantum;
              return Status{};
            });
      });
  EXPECT_CALL(mock, Finalize)
      .WillRepeatedly([&sequencer, upload](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Finalize")
            .then([upload, size](
                      future<bool> f) -> StatusOr<google::storage::v2::Object> {
              if (!f.get()) return PermanentError();
              upload->sent += size;
              google::storage::v2::Object object = TestObject();
              object.set_size(upload->sent);
              return object;
            });
      });
  EXPECT_CALL(mock, Close)
      .WillRepeatedly([&sequencer, upload](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Close").then([upload, size](future<bool> f) {
          if (!f.get()) return PermanentError();
          upload->sent += size;
          return Status{};
        });
      });
}

/// Creates a resumed writer over `mock` with `WatermarkOptions()`. The factory
/// must not be called, as the tests using this helper never resume.
std::unique_ptr<storage::AsyncWriterConnection> MakeQuantizedConnection(
    MockFactory& mock_factory,
    std::unique_ptr<MockAsyncWriterConnection> mock) {
  EXPECT_CALL(mock_factory, Call).Times(0);
  return MakeWriterConnectionResumed(
      mock_factory.AsStdFunction(), std::move(mock),
      google::storage::v2::BidiWriteObjectRequest{}, nullptr,
      google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
}

/// Completes the calls recorded in `sequencer`, in order, until `done` is
/// satisfied, and returns their names. A writer that keeps issuing calls has
/// its `kMaxCalls`-th call failed, so the test fails instead of hanging.
template <typename T>
std::vector<std::string> RunUntilReady(AsyncSequencer<bool>& sequencer,
                                       future<T> const& done) {
  std::size_t constexpr kMaxCalls = 16;
  std::vector<std::string> calls;
  while (!done.is_ready()) {
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    calls.push_back(next.second);
    next.first.set_value(calls.size() < kMaxCalls);
  }
  return calls;
}

future<Status> FinalizeStatus(storage::AsyncWriterConnection& connection,
                              storage::WritePayload payload) {
  return connection.Finalize(std::move(payload))
      .then([](future<StatusOr<google::storage::v2::Object>> f) {
        return f.get().status();
      });
}

/// A sequence of operations ending in `Finalize()` or `Close()`, and the calls
/// the writer must make when the persisted size lags.
struct UnalignedUploadCase {
  std::string name;
  std::function<future<Status>(storage::AsyncWriterConnection&)> run;
  std::int64_t total_size;
  std::vector<std::string> expected_calls;
};

class WriterConnectionResumedUnalignedTest
    : public ::testing::TestWithParam<UnalignedUploadCase> {};

/// @test Verify that an upload whose size is not a multiple of 256 KiB reaches
/// `Finalize()` or `Close()` when the persisted size lags, and every byte is
/// sent exactly once. The terminal operation is already pending when any flush
/// completes; `LwmFlushOnRegularBucketLeavesWriterIdle` covers a flush that
/// completes while the writer is otherwise idle.
TEST_P(WriterConnectionResumedUnalignedTest, ReachesTerminalOperation) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeQuantizedConnection(mock_factory, std::move(mock));

  future<Status> done = GetParam().run(*connection);
  std::vector<std::string> calls = RunUntilReady(sequencer, done);

  EXPECT_THAT(calls, Eq(GetParam().expected_calls));
  EXPECT_STATUS_OK(done.get());
  EXPECT_EQ(upload->empty_flushes, 0);
  EXPECT_EQ(upload->sent, GetParam().total_size);
}

// Unlike the buffered writer, `Finalize()` here only flushes when the buffer
// is at or above the low-water mark, so smaller uploads use plain writes.
INSTANTIATE_TEST_SUITE_P(
    WriteConnectionResumed, WriterConnectionResumedUnalignedTest,
    ::testing::Values(
        UnalignedUploadCase{"QueuedWritesThenFinalize",
                            [](storage::AsyncWriterConnection& c) {
                              EXPECT_STATUS_OK(c.Write(TestPayload(14)).get());
                              EXPECT_STATUS_OK(
                                  c.Write(TestPayload(15876)).get());
                              return FinalizeStatus(c, {});
                            },
                            15890,
                            {"Write", "Write", "Finalize"}},
        UnalignedUploadCase{"FinalizePayloadBelowLwm",
                            [](storage::AsyncWriterConnection& c) {
                              return FinalizeStatus(c, TestPayload(1000));
                            },
                            1000,
                            {"Write", "Finalize"}},
        UnalignedUploadCase{"FinalizePayloadAboveLwm",
                            [](storage::AsyncWriterConnection& c) {
                              return FinalizeStatus(c, TestPayload(20 * 1024));
                            },
                            20 * 1024,
                            {"Flush", "Finalize"}},
        // Persists 256 KiB and leaves a 44 KiB tail above the low-water mark.
        UnalignedUploadCase{"FinalizePayloadAcrossQuantum",
                            [](storage::AsyncWriterConnection& c) {
                              return FinalizeStatus(c, TestPayload(300 * 1024));
                            },
                            300 * 1024,
                            {"Flush", "Finalize"}},
        UnalignedUploadCase{"ClosePayloadAboveLwm",
                            [](storage::AsyncWriterConnection& c) {
                              return c.Close(TestPayload(20 * 1024));
                            },
                            20 * 1024,
                            {"Flush", "Close"}},
        // A `Write()` at or above the low-water mark flushes before
        // `Finalize()` is called.
        UnalignedUploadCase{"LwmFlushThenFinalize",
                            [](storage::AsyncWriterConnection& c) {
                              EXPECT_STATUS_OK(
                                  c.Write(TestPayload(20 * 1024)).get());
                              return FinalizeStatus(c, {});
                            },
                            20 * 1024,
                            {"Flush", "Finalize"}}),
    [](::testing::TestParamInfo<UnalignedUploadCase> const& info) {
      return info.param.name;
    });

/// @test Verify that a `Flush()` completes once the service acknowledges its
/// data, even if the service persists none of it, and that the
/// unpersisted bytes are not sent again by the following `Finalize()`.
TEST(WriteConnectionResumed, ExplicitFlushUnalignedCompletes) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeQuantizedConnection(mock_factory, std::move(mock));

  future<Status> flush = connection->Flush(TestPayload(1000));
  EXPECT_THAT(RunUntilReady(sequencer, flush), ElementsAre("Flush"));
  EXPECT_STATUS_OK(flush.get());
  // `AsyncWriter::Flush()` documents that the data may not be persisted yet.
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  future<StatusOr<google::storage::v2::Object>> finalize =
      connection->Finalize(storage::WritePayload{});
  EXPECT_THAT(RunUntilReady(sequencer, finalize), ElementsAre("Finalize"));
  StatusOr<google::storage::v2::Object> object = finalize.get();
  ASSERT_STATUS_OK(object);
  EXPECT_EQ(object->size(), 1000);
  EXPECT_EQ(upload->empty_flushes, 0);
}

/// @test Verify that two `Flush()` calls complete in order when the persisted
/// size lags, each once the flush carrying its data completes: the second
/// call's data is still unsent when the first flush completes.
TEST(WriteConnectionResumed, InterleavedUnalignedFlushesCompleteInOrder) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeQuantizedConnection(mock_factory, std::move(mock));

  future<Status> f1 = connection->Flush(TestPayload(1000));
  future<Status> f2 = connection->Flush(TestPayload(1000));
  // Record how many bytes had been sent when `f1` completed.
  future<std::int64_t> sent_at_f1 = f1.then([upload](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    return upload->sent;
  });

  EXPECT_THAT(RunUntilReady(sequencer, f2), ElementsAre("Flush", "Flush"));
  EXPECT_STATUS_OK(f2.get());
  EXPECT_EQ(sent_at_f1.get(), 1000);
  EXPECT_EQ(upload->empty_flushes, 0);
}

/// @test Verify that the writer goes idle after a flush triggered by the
/// low-water mark when the persisted size lags, instead of flushing the
/// unpersisted bytes again, so the next call after `Finalize()` is the finalize
/// itself. Unlike the `ReachesTerminalOperation` cases, no terminal operation
/// is pending when the flush completes.
TEST(WriteConnectionResumed, LwmFlushOnRegularBucketLeavesWriterIdle) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeQuantizedConnection(mock_factory, std::move(mock));

  // At or above the low-water mark, below the high-water mark.
  EXPECT_STATUS_OK(connection->Write(TestPayload(20 * 1024)).get());
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");
  next.first.set_value(true);

  future<StatusOr<google::storage::v2::Object>> finalize =
      connection->Finalize(storage::WritePayload{});
  EXPECT_THAT(RunUntilReady(sequencer, finalize), ElementsAre("Finalize"));
  EXPECT_STATUS_OK(finalize.get());
  EXPECT_EQ(upload->empty_flushes, 0);
}

/// @test Verify that a `Write()` blocked at the high-water mark is released
/// once its data is flushed, even if the service persists none of it. The
/// unpersisted bytes stay above the low-water mark, but no further flush could
/// persist them.
TEST(WriteConnectionResumed, HwmWaiterReleasedByUnalignedFlush) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeQuantizedConnection(mock_factory, std::move(mock));

  future<Status> write = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(write.is_ready());
  EXPECT_THAT(RunUntilReady(sequencer, write), ElementsAre("Flush"));
  EXPECT_STATUS_OK(write.get());
  EXPECT_EQ(upload->empty_flushes, 0);
}

/// @test Verify the flush cadence when the low-water mark is below 256 KiB,
/// which applications can only configure with per-call options (client-level
/// options raise it to at least 16 MiB). While the data sent but not persisted
/// keeps the buffer at or above the high-water mark, each `Write()` waits for
/// one non-empty flush of its own data and never triggers an empty flush. Once
/// a flush crosses the next 256 KiB boundary the service persists it, the
/// buffer shrinks, and a small `Write()` completes immediately again.
TEST(WriteConnectionResumed, WritesAboveHwmWithUnpersistedTailFlushOnceEach) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeQuantizedConnection(mock_factory, std::move(mock));

  // Fill the buffer to the high-water mark; the service persists none of it.
  future<Status> w1 = connection->Write(TestPayload(32 * 1024));
  EXPECT_THAT(RunUntilReady(sequencer, w1), ElementsAre("Flush"));
  EXPECT_STATUS_OK(w1.get());

  // The unpersisted 32 KiB keep the buffer at the high-water mark, so even a
  // 1-byte `Write()` waits for a flush, which carries only that byte.
  future<Status> w2 = connection->Write(TestPayload(1));
  ASSERT_FALSE(w2.is_ready());
  EXPECT_THAT(RunUntilReady(sequencer, w2), ElementsAre("Flush"));
  EXPECT_STATUS_OK(w2.get());
  EXPECT_EQ(upload->sent, (32 * 1024) + 1);
  EXPECT_EQ(upload->persisted, 0);

  // This flush crosses 256 KiB, so the service persists 256 KiB and the buffer
  // drops to the 1-byte remainder.
  future<Status> w3 = connection->Write(TestPayload(224 * 1024));
  EXPECT_THAT(RunUntilReady(sequencer, w3), ElementsAre("Flush"));
  EXPECT_STATUS_OK(w3.get());
  EXPECT_EQ(upload->persisted, kPersistQuantum);

  // Below both watermarks again: the `Write()` completes without waiting and
  // the data is sent with a plain write.
  future<Status> w4 = connection->Write(TestPayload(1));
  ASSERT_TRUE(w4.is_ready());
  EXPECT_STATUS_OK(w4.get());
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  EXPECT_EQ(upload->empty_flushes, 0);
}

/// @test Verify that bytes the service acknowledged but did not persist
/// are sent again after a `Resume()`, because the resumed upload continues
/// from the persisted size. The resumed stream is driven by a real
/// `AsyncWriterConnectionImpl`, whose flush must also complete on a lagging
/// `persisted_size`.
TEST(WriteConnectionResumed, ResumeReplaysUnpersistedFlushedData) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), 1000);
        return sequencer.PushBack("Flush").then(
            [](future<bool>) { return Status{}; });
      })
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), 500);
        return sequencer.PushBack("FailedFlush").then([](future<bool>) {
          return TransientError();
        });
      });

  // The resumed upload reports nothing persisted, so the writer must send all
  // 1,500 buffered bytes, including the 1,000 bytes the first flush sent.
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions) {
        EXPECT_EQ(GetContent(request.checksummed_data()).size(), 1500);
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        return sequencer.PushBack("StreamFlush");
      });
  EXPECT_CALL(*stream, Read).WillOnce([&] {
    return sequencer.PushBack("StreamRead").then([](future<bool>) {
      google::storage::v2::BidiWriteObjectResponse response;
      response.set_persisted_size(0);
      return std::make_optional(std::move(response));
    });
  });
  EXPECT_CALL(*stream, Cancel).WillRepeatedly(Return());
  EXPECT_CALL(*stream, Finish).WillOnce(Return(make_ready_future(Status{})));

  auto hash = std::make_shared<storage::testing::MockHashFunction>();
  EXPECT_CALL(*hash, Update(An<std::int64_t>(), An<absl::Cord const&>(),
                            An<std::uint32_t>()))
      .WillRepeatedly(Return(Status{}));

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        WriteObject::WriteResult result;
        result.stream = std::move(stream);
        result.first_response.set_persisted_size(0);
        return make_ready_future(make_status_or(std::move(result)));
      });
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, hash,
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  future<Status> f1 = connection->Flush(TestPayload(1000));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(f1.is_ready());
  EXPECT_STATUS_OK(f1.get());

  future<Status> f2 = connection->Flush(TestPayload(500));
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "FailedFlush");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "StreamFlush");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "StreamRead");
  next.first.set_value(true);
  ASSERT_TRUE(f2.is_ready());
  EXPECT_STATUS_OK(f2.get());
}

TEST(WriteConnectionResumed, FlushAfterPermanentErrorReturnsStoredError) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush).WillOnce([](storage::WritePayload const&) {
    return make_ready_future(PermanentError());
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, nullptr,
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  future<Status> f1 = connection->Flush(TestPayload(1024));
  ASSERT_TRUE(f1.is_ready());
  EXPECT_THAT(f1.get(),
              StatusIs(PermanentError().code(), PermanentError().message()));

  future<Status> f2 = connection->Flush(TestPayload(512));
  ASSERT_TRUE(f2.is_ready());
  EXPECT_THAT(f2.get(),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

/// @test Verify that a resumed writer over real `AsyncWriterConnectionImpl`
/// instances serializes multi-chunk replay and `Close()` without precondition
/// errors, preserves bytes and offsets, finishes each stream once, and rejects
/// a late empty `Flush()` without reconnecting.
TEST(WriteConnectionResumed, ResumedOverRealImplSerializesAndFinishesOnce) {
  using Request = google::storage::v2::BidiWriteObjectRequest;
  using Response = google::storage::v2::BidiWriteObjectResponse;
  std::size_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::string const multi_chunk_payload =
      std::string(kChunk, 'A') + std::string(1024, 'B');
  std::string const flush_payload(1024, 'C');
  std::string const close_payload(512, 'D');
  std::string const expected_bytes =
      multi_chunk_payload + flush_payload + close_payload;

  AsyncSequencer<bool> sequencer;
  auto complete_step = [&](std::string_view expected_step, bool result) {
    ASSERT_FALSE(sequencer.empty()) << "Missing RPC: " << expected_step;
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, expected_step);
    next.first.set_value(result);
  };
  std::string stream2_written;
  int stream2_reads = 0;

  auto mock1 = std::make_unique<MockStream>();
  EXPECT_CALL(*mock1, Cancel).Times(1);
  EXPECT_CALL(*mock1, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.flush());
        return sequencer.PushBack("Stream1Chunk1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.write_offset(), static_cast<std::int64_t>(kChunk));
        EXPECT_TRUE(request.flush());
        return sequencer.PushBack("Stream1Chunk2Fail");
      });
  EXPECT_CALL(*mock1, Finish).WillOnce([&] {
    return sequencer.PushBack("Stream1Finish").then([](future<bool> f) {
      return f.get() ? Status{} : TransientError();
    });
  });

  Request initial_request;
  initial_request.mutable_write_object_spec()->set_appendable(true);
  Response first_response;
  first_response.mutable_write_handle()->set_handle("handle-1");

  std::shared_ptr<storage::internal::HashFunction> hash(
      storage::internal::CreateNullHashFunction());
  auto impl1 = std::make_unique<AsyncWriterConnectionImpl>(
      internal::MakeImmutableOptions(WatermarkOptions()), initial_request,
      std::move(mock1), hash,
      /*persisted_size=*/0);

  int resume_calls = 0;
  using WriteResult = WriteObject::WriteResult;
  WriterResultFactory factory =
      [&](Request const&) -> future<StatusOr<WriteResult>> {
    ++resume_calls;
    return sequencer.PushBack("Resume").then([&](future<bool> f)
                                                 -> StatusOr<WriteResult> {
      f.get();
      auto mock2 = std::make_unique<MockStream>();
      EXPECT_CALL(*mock2, Cancel).Times(1);
      EXPECT_CALL(*mock2, Write)
          .WillRepeatedly([&](Request const& request,
                              grpc::WriteOptions write_options) {
            EXPECT_EQ(request.write_offset(),
                      static_cast<std::int64_t>(stream2_written.size()));
            absl::Cord const content(GetContent(request.checksummed_data()));
            absl::AppendCordToString(content, &stream2_written);
            if (write_options.is_last_message()) {
              return sequencer.PushBack("Stream2CloseWrite");
            }
            return sequencer.PushBack(request.flush() ? "Stream2FlushLastChunk"
                                                      : "Stream2FlushChunk");
          });
      EXPECT_CALL(*mock2, Read)
          .WillRepeatedly([&]() -> future<std::optional<Response>> {
            int const index = stream2_reads++;
            return sequencer.PushBack("Stream2Read" + std::to_string(index + 1))
                .then([&, index](future<bool> f2) -> std::optional<Response> {
                  f2.get();
                  if (index == 0 || index == 1) {
                    Response response;
                    response.set_persisted_size(
                        static_cast<std::int64_t>(stream2_written.size()));
                    return response;
                  }
                  return std::nullopt;
                });
          });
      EXPECT_CALL(*mock2, Finish).WillOnce([&] {
        return sequencer.PushBack("Stream2Finish").then([](future<bool> f2) {
          return f2.get() ? Status{} : PermanentError();
        });
      });
      Response resume_response;
      resume_response.set_persisted_size(0);
      resume_response.mutable_write_handle()->set_handle("handle-2");
      return WriteResult{std::move(mock2), std::move(resume_response)};
    });
  };

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(std::move(factory), std::move(impl1),
                                  initial_request, hash, first_response,
                                  WatermarkOptions());

  // The first write spans two chunks and exceeds the high watermark, so the
  // following flush queues while it is pending.
  future<Status> write1 =
      connection->Write(storage::WritePayload(multi_chunk_payload));
  ASSERT_FALSE(write1.is_ready());
  future<Status> flush =
      connection->Flush(storage::WritePayload(flush_payload));

  ASSERT_NO_FATAL_FAILURE(complete_step("Stream1Chunk1", true));
  ASSERT_NO_FATAL_FAILURE(complete_step("Stream1Chunk2Fail", false));
  ASSERT_NO_FATAL_FAILURE(complete_step("Stream1Finish", false));
  ASSERT_NO_FATAL_FAILURE(complete_step("Resume", true));

  // Replay sends the multi-chunk buffered payload in two chunks before Read1.
  for (std::string_view const step :
       {"Stream2FlushChunk", "Stream2FlushLastChunk", "Stream2Read1"}) {
    ASSERT_NO_FATAL_FAILURE(complete_step(step, true));
  }
  ASSERT_TRUE(write1.is_ready());
  EXPECT_THAT(write1.get(), testing_util::IsOk());
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), testing_util::IsOk());

  future<Status> closed =
      connection->Close(storage::WritePayload(close_payload));
  // `Close()` flushes the newly appended bytes before closing the inner
  // connection.
  for (std::string_view const step :
       {"Stream2FlushLastChunk", "Stream2Read2", "Stream2CloseWrite",
        "Stream2Read3", "Stream2Finish"}) {
    ASSERT_NO_FATAL_FAILURE(complete_step(step, true));
  }
  ASSERT_TRUE(closed.is_ready());
  EXPECT_THAT(closed.get(), testing_util::IsOk());
  EXPECT_EQ(resume_calls, 1);
  EXPECT_EQ(stream2_written, expected_bytes);

  // This empty flush reaches the finished inner connection. The default
  // retry policy treats its rejection as permanent, so there is no reconnect.
  future<Status> late_flush = connection->Flush({});
  ASSERT_TRUE(late_flush.is_ready());
  EXPECT_THAT(late_flush.get(),
              StatusIs(StatusCode::kFailedPrecondition,
                       ::testing::HasSubstr("on a finished stream")));
  EXPECT_EQ(resume_calls, 1);
  EXPECT_TRUE(sequencer.empty());

  connection.reset();
  EXPECT_TRUE(sequencer.empty());
}

class WriterConnectionResumedDestroyTest
    : public ::testing::TestWithParam<bool> {};

/// @test Verify that destroying an appendable (resumed) writer while an
/// underlying `AsyncWriterConnectionImpl` write is still in flight does not
/// cause a use-after-free when the in-flight write later completes (either
/// succeeding or failing).
TEST_P(WriterConnectionResumedDestroyTest, PendingWriteOutlivesConnection) {
  bool const write_succeeds = GetParam();
  AsyncSequencer<bool> sequencer;

  auto mock_stream = std::make_unique<MockStream>();
  EXPECT_CALL(*mock_stream, Cancel).Times(::testing::AtLeast(1));
  EXPECT_CALL(*mock_stream, Write)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&,
                    grpc::WriteOptions) {
        return sequencer.PushBack("StreamWrite");
      });
  EXPECT_CALL(*mock_stream, Finish).WillOnce([&]() {
    return sequencer.PushBack("StreamFinish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });

  auto hash = std::make_shared<storage::testing::MockHashFunction>();
  EXPECT_CALL(*hash, Update(An<std::int64_t>(), An<absl::Cord const&>(),
                            An<std::uint32_t>()))
      .WillRepeatedly(Return(Status{}));

  google::storage::v2::BidiWriteObjectRequest initial_request;
  initial_request.mutable_write_object_spec()->set_appendable(true);
  auto impl = std::make_unique<AsyncWriterConnectionImpl>(
      google::cloud::internal::MakeImmutableOptions(WatermarkOptions()),
      initial_request, std::move(mock_stream), hash, /*persisted_size=*/0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(impl), initial_request, hash,
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  // Buffer is below the high-water mark, so `Write()` returns immediately while
  // the underlying `AsyncWriterConnectionImpl::Write()` is still in flight.
  future<Status> write = connection->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());

  // Pop the pending stream write, then destroy the resumed writer before the
  // stream write completes.
  std::pair<promise<bool>, std::string> pending_write =
      sequencer.PopFrontWithName();
  ASSERT_EQ(pending_write.second, "StreamWrite");
  connection.reset();

  // Completing the pending write after destruction must not use-after-free.
  pending_write.first.set_value(write_succeeds);

  std::pair<promise<bool>, std::string> pending_finish =
      sequencer.PopFrontWithName();
  ASSERT_EQ(pending_finish.second, "StreamFinish");
  pending_finish.first.set_value(write_succeeds);
}

INSTANTIATE_TEST_SUITE_P(WriteOutcome, WriterConnectionResumedDestroyTest,
                         ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "WriteSucceeds" : "WriteFails";
                         });

enum class CloseFinalizedTrigger {
  kQueuedBehindWrite,
  kSecondWriteAfterUnpersistedWrite,
  kQueuedUnsentWriteBehindWrite,
  kQueuedBehindFlush,
  kCalledDuringResume,
  kAfterCloseFailed,
  kAfterEmptyCloseFailed,
  kAfterFinalizeFailed,
  kAfterFinalizeFailedWithFinalizeTimeAndHandle,
  kAfterResumeFinalized,
  kAfterResumeFinalizedFromFlush,
  kAfterResumeFinalizeFromFlush,
  kAfterResumeFinalizePayload,
};

struct ResumedCloseFinalizedCase {
  std::string name;
  CloseFinalizedTrigger trigger;
  std::int64_t initial_offset;
  std::int64_t finalized_size;
  StatusCode expected_code;
};

std::unique_ptr<MockAsyncWriterConnection> MakeResumedMock(
    std::int64_t initial_offset) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(initial_offset)));
  return mock;
}

bool IsFlushCallbackTrigger(CloseFinalizedTrigger trigger) {
  return trigger == CloseFinalizedTrigger::kAfterResumeFinalizedFromFlush ||
         trigger == CloseFinalizedTrigger::kAfterResumeFinalizeFromFlush;
}

bool IsFlushTrigger(CloseFinalizedTrigger trigger) {
  return trigger == CloseFinalizedTrigger::kQueuedBehindFlush ||
         IsFlushCallbackTrigger(trigger);
}

bool IsPostResumeTrigger(CloseFinalizedTrigger trigger) {
  return trigger == CloseFinalizedTrigger::kAfterResumeFinalized ||
         trigger == CloseFinalizedTrigger::kAfterResumeFinalizedFromFlush ||
         trigger == CloseFinalizedTrigger::kAfterResumeFinalizeFromFlush ||
         trigger == CloseFinalizedTrigger::kAfterResumeFinalizePayload;
}

bool HasSecondWrite(CloseFinalizedTrigger trigger) {
  return trigger == CloseFinalizedTrigger::kQueuedUnsentWriteBehindWrite ||
         trigger == CloseFinalizedTrigger::kSecondWriteAfterUnpersistedWrite;
}

bool NeedsQueuedClose(CloseFinalizedTrigger trigger) {
  return trigger != CloseFinalizedTrigger::kCalledDuringResume &&
         !IsPostResumeTrigger(trigger);
}

std::uint64_t ExpectedPayloadBytes(CloseFinalizedTrigger trigger) {
  if (trigger == CloseFinalizedTrigger::kAfterEmptyCloseFailed) return 0;
  if (HasSecondWrite(trigger)) return 2048;
  return 1024;
}

bool IsFinalizeTrigger(CloseFinalizedTrigger trigger) {
  return trigger == CloseFinalizedTrigger::kAfterFinalizeFailed ||
         trigger == CloseFinalizedTrigger::
                        kAfterFinalizeFailedWithFinalizeTimeAndHandle;
}

char const* ExpectedTriggerOpName(CloseFinalizedTrigger trigger) {
  if (IsFlushTrigger(trigger)) return "Flush";
  if (trigger == CloseFinalizedTrigger::kAfterCloseFailed ||
      trigger == CloseFinalizedTrigger::kAfterEmptyCloseFailed) {
    return "Close";
  }
  if (IsFinalizeTrigger(trigger)) return "Finalize";
  return "Write";
}

void ExpectFinalizedSizeMetadata(Status const& status,
                                 std::int64_t initial_offset,
                                 std::uint64_t expected_size,
                                 std::int64_t finalized_size,
                                 std::optional<std::int64_t> submitted_size) {
  if (status.code() == StatusCode::kInternal) {
    EXPECT_THAT(status.error_info().metadata(),
                IsSupersetOf({Pair("gcloud-cpp.storage.resend_offset",
                                   std::to_string(initial_offset)),
                              Pair("gcloud-cpp.storage.persisted_size",
                                   std::to_string(finalized_size))}));
    return;
  }
  if (status.code() != StatusCode::kDataLoss) return;
  auto const finalized_u64 = static_cast<std::uint64_t>(finalized_size);
  char const* expected_msg = "more bytes than buffered";
  if (finalized_u64 < expected_size) {
    expected_msg = "before all buffered bytes were persisted";
  } else if (submitted_size) {
    expected_msg = "more bytes than submitted";
  }
  EXPECT_THAT(status.message(), HasSubstr(expected_msg));
  EXPECT_THAT(status.error_info().metadata(),
              AllOf(IsSupersetOf({Pair("gcloud-cpp.storage.expected_size",
                                       std::to_string(expected_size)),
                                  Pair("gcloud-cpp.storage.finalized_size",
                                       std::to_string(finalized_size))}),
                    Not(Contains(Key("gcloud-cpp.storage.upload_id")))));
  if (submitted_size) {
    EXPECT_THAT(status.error_info().metadata(),
                Contains(Pair("gcloud-cpp.storage.submitted_size",
                              std::to_string(*submitted_size))));
  } else {
    EXPECT_THAT(status.error_info().metadata(),
                Not(Contains(Key("gcloud-cpp.storage.submitted_size"))));
  }
}

void ConfigureResumedInitialMock(MockAsyncWriterConnection& mock,
                                 CloseFinalizedTrigger trigger,
                                 AsyncSequencer<bool>& sequencer) {
  if (IsFlushTrigger(trigger)) {
    EXPECT_CALL(mock, Flush).WillOnce([&](storage::WritePayload const&) {
      return sequencer.PushBack("Flush").then(
          [](future<bool>) { return TransientError(); });
    });
    return;
  }
  if (trigger == CloseFinalizedTrigger::kAfterCloseFailed) {
    // Keep PersistedState() unchanged so the payload stays buffered on Close().
    EXPECT_CALL(mock, Flush).WillOnce([](storage::WritePayload const&) {
      return make_ready_future(Status{});
    });
    EXPECT_CALL(mock, Close).WillOnce([&](storage::WritePayload const&) {
      return sequencer.PushBack("Close").then(
          [](future<bool>) { return TransientError(); });
    });
    return;
  }
  if (trigger == CloseFinalizedTrigger::kAfterEmptyCloseFailed) {
    EXPECT_CALL(mock, Close).WillOnce([&](storage::WritePayload const&) {
      return sequencer.PushBack("Close").then(
          [](future<bool>) { return TransientError(); });
    });
    return;
  }
  if (trigger == CloseFinalizedTrigger::kSecondWriteAfterUnpersistedWrite) {
    EXPECT_CALL(mock, Write)
        .WillOnce([](storage::WritePayload const&) {
          return make_ready_future(Status{});
        })
        .WillOnce([&](storage::WritePayload const&) {
          return sequencer.PushBack("Write").then(
              [](future<bool>) { return TransientError(); });
        });
    return;
  }
  if (IsFinalizeTrigger(trigger)) {
    EXPECT_CALL(mock, Write).WillOnce([](storage::WritePayload const&) {
      return make_ready_future(Status{});
    });
    EXPECT_CALL(mock, Finalize).WillOnce([&](storage::WritePayload const&) {
      return sequencer.PushBack("Finalize").then([](future<bool>) {
        return StatusOr<google::storage::v2::Object>(TransientError());
      });
    });
    return;
  }
  EXPECT_CALL(mock, Write).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });
  if (IsPostResumeTrigger(trigger)) EXPECT_CALL(mock, Close).Times(0);
}

void VerifyFlushCallbackClose(storage::AsyncWriterConnection& connection,
                              ResumedCloseFinalizedCase const& param,
                              Status const& st) {
  bool const check_finalize =
      param.trigger == CloseFinalizedTrigger::kAfterResumeFinalizeFromFlush;
  if (param.expected_code == StatusCode::kCancelled ||
      (check_finalize && param.expected_code == StatusCode::kOk)) {
    EXPECT_STATUS_OK(st);
    google::storage::v2::Object expected = TestObject();
    expected.set_size(param.finalized_size);
    EXPECT_THAT(
        connection.PersistedState(),
        VariantWith<google::storage::v2::Object>(IsProtoEqual(expected)));
    future<StatusOr<std::int64_t>> q = connection.Query();
    EXPECT_TRUE(q.is_ready());
    if (q.is_ready()) {
      EXPECT_THAT(q.get(), IsOkAndHolds(param.finalized_size));
    }
  } else {
    EXPECT_THAT(st, StatusIs(param.expected_code));
  }
  if (check_finalize) {
    future<StatusOr<google::storage::v2::Object>> cb_fin =
        connection.Finalize({});
    EXPECT_TRUE(cb_fin.is_ready());
    if (!cb_fin.is_ready()) return;
    StatusOr<google::storage::v2::Object> fin_res = cb_fin.get();
    if (param.expected_code == StatusCode::kOk) {
      google::storage::v2::Object expected = TestObject();
      expected.set_size(param.finalized_size);
      EXPECT_THAT(fin_res, IsOkAndHolds(IsProtoEqual(expected)));
    } else {
      EXPECT_THAT(fin_res, StatusIs(param.expected_code));
      ExpectFinalizedSizeMetadata(
          fin_res.status(), param.initial_offset,
          static_cast<std::uint64_t>(param.initial_offset) + 1024,
          param.finalized_size, std::nullopt);
    }
    return;
  }
  future<Status> cb_close = connection.Close({});
  EXPECT_TRUE(cb_close.is_ready());
  if (!cb_close.is_ready()) return;
  Status close_st = cb_close.get();
  EXPECT_THAT(close_st, StatusIs(param.expected_code));
  ExpectFinalizedSizeMetadata(
      close_st, param.initial_offset,
      static_cast<std::uint64_t>(param.initial_offset) + 1024,
      param.finalized_size, std::nullopt);
}

void VerifyFinalizeOnResumeResult(
    storage::AsyncWriterConnection const& connection,
    ResumedCloseFinalizedCase const& param, std::uint64_t expected_size,
    bool with_finalize_time_and_handle,
    future<StatusOr<google::storage::v2::Object>> finalize) {
  ASSERT_TRUE(finalize.is_ready());
  StatusOr<google::storage::v2::Object> res = finalize.get();
  EXPECT_THAT(res, StatusIs(param.expected_code));
  if (param.expected_code == StatusCode::kOk) {
    google::storage::v2::Object expected = TestObject();
    expected.set_size(param.finalized_size);
    if (with_finalize_time_and_handle) {
      expected.mutable_finalize_time()->set_seconds(1234567890);
      ASSERT_TRUE(connection.WriteHandle().has_value());
      EXPECT_EQ(connection.WriteHandle()->handle(), "initial-handle");
    }
    EXPECT_THAT(res, IsOkAndHolds(IsProtoEqual(expected)));
  }
  ExpectFinalizedSizeMetadata(res.status(), param.initial_offset, expected_size,
                              param.finalized_size, std::nullopt);
}

class WriterConnectionResumedCloseFinalizedOnResumeTest
    : public ::testing::TestWithParam<ResumedCloseFinalizedCase> {};

TEST_P(WriterConnectionResumedCloseFinalizedOnResumeTest,
       CompletesCloseWithExpectedStatus) {
  ResumedCloseFinalizedCase const& param = GetParam();
  AsyncSequencer<bool> sequencer;
  google::storage::v2::BidiWriteObjectRequest initial_request;
  google::storage::v2::BidiWriteObjectResponse first_response;
  bool const with_finalize_time_and_handle =
      param.trigger ==
      CloseFinalizedTrigger::kAfterFinalizeFailedWithFinalizeTimeAndHandle;
  if (with_finalize_time_and_handle) {
    first_response.mutable_write_handle()->set_handle("initial-handle");
  }
  auto mock = MakeResumedMock(param.initial_offset);
  ConfigureResumedInitialMock(*mock, param.trigger, sequencer);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        return sequencer.PushBack("Resume").then(
            [size = param.finalized_size,
             with_finalize_time_and_handle](future<bool>) {
              auto stream = std::make_unique<MockStream>();
              EXPECT_CALL(*stream, Cancel).Times(1);
              EXPECT_CALL(*stream, Finish).WillOnce([] {
                return make_ready_future(Status{});
              });
              google::storage::v2::BidiWriteObjectResponse response;
              google::storage::v2::Object object = TestObject();
              object.set_size(size);
              if (with_finalize_time_and_handle) {
                object.mutable_finalize_time()->set_seconds(1234567890);
                response.mutable_write_handle()->set_handle(
                    "finalized-reply-handle");
              }
              *response.mutable_resource() = std::move(object);
              return StatusOr<WriteObject::WriteResult>(
                  WriteObject::WriteResult{std::move(stream),
                                           std::move(response)});
            });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(mock_factory.AsStdFunction(), std::move(mock),
                                  initial_request, nullptr, first_response,
                                  WatermarkOptions());

  future<Status> op = make_ready_future(Status{});
  future<Status> close;
  future<StatusOr<google::storage::v2::Object>> finalize;
  bool flush_cb_ran = false;
  if (param.trigger == CloseFinalizedTrigger::kAfterCloseFailed) {
    close = connection->Close(TestPayload(1024));
    ASSERT_FALSE(close.is_ready());
  } else if (param.trigger == CloseFinalizedTrigger::kAfterEmptyCloseFailed) {
    close = connection->Close({});
    ASSERT_FALSE(close.is_ready());
  } else if (IsFinalizeTrigger(param.trigger)) {
    finalize = connection->Finalize(TestPayload(1024));
    ASSERT_FALSE(finalize.is_ready());
  } else {
    op = IsFlushTrigger(param.trigger) ? connection->Flush(TestPayload(1024))
                                       : connection->Write(TestPayload(1024));
    if (HasSecondWrite(param.trigger)) {
      future<Status> queued = connection->Write(TestPayload(1024));
      ASSERT_TRUE(queued.is_ready());
      EXPECT_STATUS_OK(queued.get());
    }
    if (IsFlushCallbackTrigger(param.trigger)) {
      op = op.then([&](future<Status> f) {
        Status st = f.get();
        VerifyFlushCallbackClose(*connection, param, st);
        flush_cb_ran = true;
        return st;
      });
    } else if (NeedsQueuedClose(param.trigger)) {
      close = connection->Close({});
      ASSERT_FALSE(close.is_ready());
    }
  }

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, ExpectedTriggerOpName(param.trigger));
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  if (param.trigger == CloseFinalizedTrigger::kCalledDuringResume) {
    close = connection->Close({});
    ASSERT_FALSE(close.is_ready());
  }
  next.first.set_value(true);

  bool const unsent_write =
      param.trigger == CloseFinalizedTrigger::kQueuedUnsentWriteBehindWrite;
  std::uint64_t const expected_size =
      static_cast<std::uint64_t>(param.initial_offset) +
      ExpectedPayloadBytes(param.trigger);
  std::optional<std::int64_t> const submitted_size =
      unsent_write ? std::make_optional(param.initial_offset + 1024)
                   : std::nullopt;
  if (IsFinalizeTrigger(param.trigger)) {
    return VerifyFinalizeOnResumeResult(*connection, param, expected_size,
                                        with_finalize_time_and_handle,
                                        std::move(finalize));
  }
  if (IsFlushCallbackTrigger(param.trigger)) {
    ASSERT_TRUE(op.is_ready());
    StatusCode const expected_op = param.expected_code == StatusCode::kCancelled
                                       ? StatusCode::kOk
                                       : param.expected_code;
    EXPECT_THAT(op.get(), StatusIs(expected_op));
    EXPECT_TRUE(flush_cb_ran);
    return;
  }
  if (param.trigger == CloseFinalizedTrigger::kAfterResumeFinalizePayload) {
    future<StatusOr<google::storage::v2::Object>> bad =
        connection->Finalize(TestPayload(64));
    ASSERT_TRUE(bad.is_ready());
    EXPECT_THAT(bad.get(), StatusIs(StatusCode::kCancelled));
    future<StatusOr<google::storage::v2::Object>> empty =
        connection->Finalize({});
    ASSERT_TRUE(empty.is_ready());
    google::storage::v2::Object expected = TestObject();
    expected.set_size(param.finalized_size);
    EXPECT_THAT(empty.get(), IsOkAndHolds(IsProtoEqual(expected)));
    return;
  }
  if (param.trigger == CloseFinalizedTrigger::kAfterResumeFinalized) {
    future<Status> late_flush = connection->Flush({});
    ASSERT_TRUE(late_flush.is_ready());
    EXPECT_THAT(late_flush.get(), StatusIs(param.expected_code));
    close = connection->Close({});
  }
  ASSERT_TRUE(close.is_ready());
  Status close_status = close.get();
  EXPECT_THAT(close_status, StatusIs(param.expected_code));
  ExpectFinalizedSizeMetadata(close_status, param.initial_offset, expected_size,
                              param.finalized_size, submitted_size);
  if (param.expected_code == StatusCode::kOk) {
    google::storage::v2::Object expected = TestObject();
    expected.set_size(param.finalized_size);
    EXPECT_THAT(
        connection->PersistedState(),
        VariantWith<google::storage::v2::Object>(IsProtoEqual(expected)));
    future<StatusOr<std::int64_t>> q = connection->Query();
    ASSERT_TRUE(q.is_ready());
    EXPECT_THAT(q.get(), IsOkAndHolds(param.finalized_size));
  }
  if (param.expected_code == StatusCode::kInternal) {
    EXPECT_THAT(connection->PersistedState(),
                VariantWith<std::int64_t>(param.initial_offset));
  }
  ASSERT_TRUE(op.is_ready());
  if (param.trigger == CloseFinalizedTrigger::kQueuedBehindFlush) {
    EXPECT_THAT(op.get(), StatusIs(param.expected_code));
  } else {
    EXPECT_STATUS_OK(op.get());
  }
}

INSTANTIATE_TEST_SUITE_P(
    FinalizedSize, WriterConnectionResumedCloseFinalizedOnResumeTest,
    ::testing::Values(
        ResumedCloseFinalizedCase{"WriteCompleteSize",
                                  CloseFinalizedTrigger::kQueuedBehindWrite, 0,
                                  1024, StatusCode::kOk},
        ResumedCloseFinalizedCase{"WriteMissingBytes",
                                  CloseFinalizedTrigger::kQueuedBehindWrite, 0,
                                  512, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"WriteOversized",
                                  CloseFinalizedTrigger::kQueuedBehindWrite, 0,
                                  1025, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"WriteNonZeroOffsetMissingBytes",
                                  CloseFinalizedTrigger::kQueuedBehindWrite,
                                  512, 1024, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"WriteFinalizedBeforeOffset",
                                  CloseFinalizedTrigger::kQueuedBehindWrite,
                                  512, 256, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"WriteNegativeFinalizedSize",
                                  CloseFinalizedTrigger::kQueuedBehindWrite, 0,
                                  -1, StatusCode::kInternal},
        ResumedCloseFinalizedCase{
            "SecondWriteAfterUnpersistedCompleteSize",
            CloseFinalizedTrigger::kSecondWriteAfterUnpersistedWrite, 0, 2048,
            StatusCode::kOk},
        ResumedCloseFinalizedCase{
            "WriteUnsentQueuedBytes",
            CloseFinalizedTrigger::kQueuedUnsentWriteBehindWrite, 0, 2048,
            StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{
            "WriteNearInt64MaxMissingBytes",
            CloseFinalizedTrigger::kQueuedBehindWrite,
            (std::numeric_limits<std::int64_t>::max)() - 1024,
            (std::numeric_limits<std::int64_t>::max)() - 1,
            StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"FlushCompleteSize",
                                  CloseFinalizedTrigger::kQueuedBehindFlush, 0,
                                  1024, StatusCode::kOk},
        ResumedCloseFinalizedCase{"FlushMissingBytes",
                                  CloseFinalizedTrigger::kQueuedBehindFlush, 0,
                                  512, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"DuringResumeCompleteSize",
                                  CloseFinalizedTrigger::kCalledDuringResume, 0,
                                  1024, StatusCode::kOk},
        ResumedCloseFinalizedCase{"DuringResumeMissingBytes",
                                  CloseFinalizedTrigger::kCalledDuringResume, 0,
                                  512, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"AfterCloseFailedMissingBytes",
                                  CloseFinalizedTrigger::kAfterCloseFailed, 0,
                                  512, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"AfterEmptyCloseFailedNonZeroOffset",
                                  CloseFinalizedTrigger::kAfterEmptyCloseFailed,
                                  512, 512, StatusCode::kOk},
        ResumedCloseFinalizedCase{"AfterFinalizeFailedCompleteSize",
                                  CloseFinalizedTrigger::kAfterFinalizeFailed,
                                  0, 1024, StatusCode::kOk},
        ResumedCloseFinalizedCase{
            "AfterFinalizeFailedWithFinalizeTimeAndHandle",
            CloseFinalizedTrigger::
                kAfterFinalizeFailedWithFinalizeTimeAndHandle,
            0, 1024, StatusCode::kOk},
        ResumedCloseFinalizedCase{"AfterFinalizeFailedMissingBytes",
                                  CloseFinalizedTrigger::kAfterFinalizeFailed,
                                  0, 512, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"AfterFinalizeFailedOversized",
                                  CloseFinalizedTrigger::kAfterFinalizeFailed,
                                  0, 1025, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{"AfterResumeCompleteSize",
                                  CloseFinalizedTrigger::kAfterResumeFinalized,
                                  0, 1024, StatusCode::kCancelled},
        ResumedCloseFinalizedCase{"AfterResumeMissingBytes",
                                  CloseFinalizedTrigger::kAfterResumeFinalized,
                                  0, 512, StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{
            "AfterResumeFromFlushCallback",
            CloseFinalizedTrigger::kAfterResumeFinalizedFromFlush, 0, 1024,
            StatusCode::kCancelled},
        ResumedCloseFinalizedCase{
            "AfterResumeFromFlushCallbackMissingBytes",
            CloseFinalizedTrigger::kAfterResumeFinalizedFromFlush, 0, 512,
            StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{
            "AfterResumeFinalizeFromFlush",
            CloseFinalizedTrigger::kAfterResumeFinalizeFromFlush, 0, 1024,
            StatusCode::kOk},
        ResumedCloseFinalizedCase{
            "AfterResumeFinalizeFromFlushMissingBytes",
            CloseFinalizedTrigger::kAfterResumeFinalizeFromFlush, 0, 512,
            StatusCode::kDataLoss},
        ResumedCloseFinalizedCase{
            "AfterResumeFinalizePayloadRejected",
            CloseFinalizedTrigger::kAfterResumeFinalizePayload, 0, 1024,
            StatusCode::kCancelled}),
    [](::testing::TestParamInfo<ResumedCloseFinalizedCase> const& info) {
      return info.param.name;
    });

enum class FinishWaitAction {
  kUnchanged,
  kCancelQueuedClose,
  kCloseWithPayload,
};

class WriterConnectionResumedDelayedFinishTest
    : public ::testing::TestWithParam<FinishWaitAction> {};

TEST_P(WriterConnectionResumedDelayedFinishTest,
       HandleOnlyFinalizedRetainsStreamUntilFinish) {
  FinishWaitAction const action = GetParam();
  AsyncSequencer<bool> sequencer;
  promise<Status> finish_promise;
  std::weak_ptr<int> stream_lifetime;
  auto mock = MakeResumedMock(0);
  if (action == FinishWaitAction::kCancelQueuedClose) {
    EXPECT_CALL(*mock, Cancel).Times(1);
  }
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest req) {
        req.set_state_lookup(true);
        auto stream = std::make_unique<MockStream>();
        auto sentinel = std::make_shared<int>(1);
        stream_lifetime = sentinel;
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Write).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Read)
            .WillOnce([] {
              google::storage::v2::BidiWriteObjectResponse r;
              r.mutable_write_handle()->set_handle("new-handle");
              return make_ready_future(std::make_optional(std::move(r)));
            })
            .WillOnce([&] {
              return sequencer.PushBack("FinalRead").then([](future<bool>) {
                google::storage::v2::BidiWriteObjectResponse r;
                google::storage::v2::Object obj = TestObject();
                obj.set_size(1024);
                *r.mutable_resource() = std::move(obj);
                return std::make_optional(std::move(r));
              });
            });
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Finish)
            .WillOnce([&finish_promise, sentinel = std::move(sentinel)] {
              return finish_promise.get_future();
            });
        auto open = std::make_shared<WriteObject>(std::move(stream), req);
        return open->Call().then(
            [open](future<StatusOr<WriteObject::WriteResult>> f) mutable {
              open.reset();
              return f.get();
            });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
  future<Status> write = connection->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());
  future<Status> close;
  if (action != FinishWaitAction::kCloseWithPayload) {
    close = connection->Close({});
    ASSERT_FALSE(close.is_ready());
  }

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "FinalRead");
  next.first.set_value(true);

  if (action == FinishWaitAction::kCancelQueuedClose) {
    connection->Cancel();
  } else if (action == FinishWaitAction::kCloseWithPayload) {
    close = connection->Close(TestPayload(64));
  }
  // Close() and the unadopted stream must both wait until Finish() completes.
  ASSERT_FALSE(close.is_ready());
  EXPECT_FALSE(stream_lifetime.expired());
  finish_promise.set_value(Status{});
  EXPECT_TRUE(stream_lifetime.expired());
  ASSERT_TRUE(close.is_ready());
  Status close_status = close.get();
  if (action == FinishWaitAction::kUnchanged) {
    EXPECT_STATUS_OK(close_status);
  } else if (action == FinishWaitAction::kCancelQueuedClose) {
    EXPECT_THAT(close_status, StatusIs(StatusCode::kCancelled));
  } else {
    EXPECT_THAT(close_status, StatusIs(StatusCode::kDataLoss));
    ExpectFinalizedSizeMetadata(close_status, 0, 1088, 1024, std::nullopt);
  }
}

INSTANTIATE_TEST_SUITE_P(
    FinishWait, WriterConnectionResumedDelayedFinishTest,
    ::testing::Values(FinishWaitAction::kUnchanged,
                      FinishWaitAction::kCancelQueuedClose,
                      FinishWaitAction::kCloseWithPayload),
    [](::testing::TestParamInfo<FinishWaitAction> const& info) {
      if (info.param == FinishWaitAction::kUnchanged) return "Unchanged";
      if (info.param == FinishWaitAction::kCancelQueuedClose) {
        return "CancelQueuedClose";
      }
      return "CloseWithPayload";
    });

class WriterConnectionResumedCancelResumeTest
    : public ::testing::TestWithParam<bool> {};

TEST_P(WriterConnectionResumedCancelResumeTest,
       CancelsPendingFactoryAndIgnoresOkResult) {
  bool const return_finalized = GetParam();
  AsyncSequencer<bool> sequencer;
  promise<Status> finish_promise;
  auto mock = MakeResumedMock(0);
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        return sequencer.PushBack("Resume").then([&](future<bool>) {
          auto stream = std::make_unique<MockStream>();
          EXPECT_CALL(*stream, Write).Times(0);
          EXPECT_CALL(*stream, Cancel).Times(1);
          EXPECT_CALL(*stream, Finish).WillOnce([&finish_promise] {
            return finish_promise.get_future();
          });
          google::storage::v2::BidiWriteObjectResponse response;
          if (return_finalized) {
            google::storage::v2::Object obj = TestObject();
            obj.set_size(1024);
            *response.mutable_resource() = std::move(obj);
          } else {
            response.set_persisted_size(0);
            response.mutable_write_handle()->set_handle("leaked-handle");
          }
          return StatusOr<WriteObject::WriteResult>(
              WriteObject::WriteResult{std::move(stream), std::move(response)});
        });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
  future<Status> write = connection->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());
  future<Status> close = connection->Close({});
  ASSERT_FALSE(close.is_ready());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  connection->Cancel();
  EXPECT_EQ(sequencer.CancelCount("Resume"), 1);
  next.first.set_value(true);

  ASSERT_FALSE(close.is_ready());
  finish_promise.set_value(Status{});
  ASSERT_TRUE(close.is_ready());
  EXPECT_THAT(close.get(), StatusIs(StatusCode::kCancelled));
  EXPECT_EQ(connection->WriteHandle(), std::nullopt);
}

INSTANTIATE_TEST_SUITE_P(ResumeOutcome, WriterConnectionResumedCancelResumeTest,
                         ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "Finalized" : "Active";
                         });

TEST(WriterConnectionResumed, ResumeMissingUploadStateReturnsInternalError) {
  AsyncSequencer<bool> sequencer;
  promise<Status> finish_promise;
  auto mock = MakeResumedMock(0);
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        return sequencer.PushBack("Resume").then([&](future<bool>) {
          auto stream = std::make_unique<MockStream>();
          EXPECT_CALL(*stream, Cancel).Times(1);
          EXPECT_CALL(*stream, Finish).WillOnce([&finish_promise] {
            return finish_promise.get_future();
          });
          google::storage::v2::BidiWriteObjectResponse response;
          response.mutable_write_handle()->set_handle("leaked-handle");
          return StatusOr<WriteObject::WriteResult>(
              WriteObject::WriteResult{std::move(stream), std::move(response)});
        });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
  future<Status> write = connection->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());
  future<Status> close = connection->Close({});
  ASSERT_FALSE(close.is_ready());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  ASSERT_FALSE(close.is_ready());
  finish_promise.set_value(Status{});
  ASSERT_TRUE(close.is_ready());
  EXPECT_THAT(close.get(), StatusIs(StatusCode::kInternal));
  EXPECT_EQ(connection->WriteHandle(), std::nullopt);
}

TEST(WriterConnectionResumed, CancelDuringWriteObjectFirstRead) {
  AsyncSequencer<bool> sequencer;
  promise<std::optional<google::storage::v2::BidiWriteObjectResponse>>
      first_read;
  bool stream_cancelled = false;
  auto mock = MakeResumedMock(0);
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest req) {
        req.set_state_lookup(true);
        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Write).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Read).WillOnce([&first_read] {
          return first_read.get_future();
        });
        EXPECT_CALL(*stream, Cancel).WillOnce([&stream_cancelled] {
          stream_cancelled = true;
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(Status{});
        });
        auto open = std::make_shared<WriteObject>(std::move(stream), req);
        return open->Call().then(
            [open](future<StatusOr<WriteObject::WriteResult>> f) mutable {
              open.reset();
              return f.get();
            });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
  future<Status> write = connection->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());
  future<Status> close = connection->Close({});
  ASSERT_FALSE(close.is_ready());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  EXPECT_FALSE(stream_cancelled);

  connection->Cancel();
  EXPECT_TRUE(stream_cancelled);
  ASSERT_FALSE(close.is_ready());

  first_read.set_value(std::nullopt);
  ASSERT_TRUE(close.is_ready());
  EXPECT_THAT(close.get(), StatusIs(StatusCode::kCancelled));
}

TEST(WriterConnectionResumed, CancelReachesSecondFactoryAndInsideFactory) {
  // 1. Inline completion of first resume fails immediately and starts a second
  // resume; Cancel() must still reach the second factory exactly once.
  {
    AsyncSequencer<bool> sequencer;
    auto mock = MakeResumedMock(0);
    EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const&) {
      return sequencer.PushBack("Write").then(
          [](future<bool>) { return TransientError(); });
    });

    MockFactory mock_factory;
    EXPECT_CALL(mock_factory, Call)
        .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
          auto stream = std::make_unique<MockStream>();
          EXPECT_CALL(*stream, Write).WillOnce([] {
            return make_ready_future(false);
          });
          EXPECT_CALL(*stream, Finish).WillOnce([] {
            return make_ready_future(TransientError());
          });
          EXPECT_CALL(*stream, Cancel).WillRepeatedly(Return());
          google::storage::v2::BidiWriteObjectResponse response;
          response.set_persisted_size(0);
          return make_ready_future(
              StatusOr<WriteObject::WriteResult>(WriteObject::WriteResult{
                  std::move(stream), std::move(response)}));
        })
        .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
          return sequencer.PushBack("Resume2").then([](future<bool>) {
            return StatusOr<WriteObject::WriteResult>(
                Status(StatusCode::kCancelled, "cancelled"));
          });
        });

    std::unique_ptr<storage::AsyncWriterConnection> connection =
        MakeWriterConnectionResumed(
            mock_factory.AsStdFunction(), std::move(mock),
            google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
            google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
    future<Status> write = connection->Write(TestPayload(1024));
    ASSERT_TRUE(write.is_ready());
    EXPECT_STATUS_OK(write.get());
    future<Status> close = connection->Close({});
    ASSERT_FALSE(close.is_ready());

    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Write");
    next.first.set_value(true);

    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Resume2");
    connection->Cancel();
    EXPECT_EQ(sequencer.CancelCount("Resume2"), 1);
    next.first.set_value(true);
    ASSERT_TRUE(close.is_ready());
    EXPECT_THAT(close.get(), StatusIs(StatusCode::kCancelled));
  }

  // 2. Cancel() invoked synchronously inside factory_() before it returns its
  // future must cancel that returned future once Resume() regains control.
  {
    AsyncSequencer<bool> sequencer;
    auto mock = MakeResumedMock(0);
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const&) {
      return sequencer.PushBack("Write").then(
          [](future<bool>) { return TransientError(); });
    });

    std::unique_ptr<storage::AsyncWriterConnection> connection;
    MockFactory mock_factory;
    EXPECT_CALL(mock_factory, Call)
        .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
          connection->Cancel();
          return sequencer.PushBack("Resume").then([](future<bool>) {
            return StatusOr<WriteObject::WriteResult>(
                Status(StatusCode::kCancelled, "cancelled"));
          });
        });

    connection = MakeWriterConnectionResumed(
        mock_factory.AsStdFunction(), std::move(mock),
        google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
        google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
    future<Status> write = connection->Write(TestPayload(1024));
    ASSERT_TRUE(write.is_ready());
    EXPECT_STATUS_OK(write.get());
    future<Status> close = connection->Close({});
    ASSERT_FALSE(close.is_ready());

    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Write");
    next.first.set_value(true);

    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Resume");
    EXPECT_EQ(sequencer.CancelCount("Resume"), 1);
    next.first.set_value(true);
    ASSERT_TRUE(close.is_ready());
    EXPECT_THAT(close.get(), StatusIs(StatusCode::kCancelled));
  }
}

TEST(WriterConnectionResumed, CloseQueuedBehindFailedWriteResumesUnfinalized) {
  AsyncSequencer<bool> sequencer;
  google::storage::v2::BidiWriteObjectRequest initial_request;
  google::storage::v2::BidiWriteObjectResponse first_response;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto stream_calls = std::make_shared<int>(0);
  auto mock = MakeResumedMock(0);
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        return sequencer.PushBack("Resume").then([&](future<bool>) {
          auto stream = std::make_unique<MockStream>();
          RecordStreamWrites(*stream, sequencer, persisted, stream_calls);
          // Return EOF after the flush read so OnClose() terminates.
          EXPECT_CALL(*stream, Read)
              .WillOnce([persisted] {
                google::storage::v2::BidiWriteObjectResponse r;
                r.set_persisted_size(*persisted);
                return make_ready_future(std::make_optional(r));
              })
              .WillRepeatedly([] {
                return make_ready_future(
                    std::optional<
                        google::storage::v2::BidiWriteObjectResponse>{});
              });
          google::storage::v2::BidiWriteObjectResponse response;
          response.set_persisted_size(0);
          return StatusOr<WriteObject::WriteResult>(
              WriteObject::WriteResult{std::move(stream), std::move(response)});
        });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(mock_factory.AsStdFunction(), std::move(mock),
                                  initial_request, MakeMockHash(),
                                  first_response, WatermarkOptions());
  future<Status> write = connection->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());
  future<Status> close = connection->Close({});
  ASSERT_FALSE(close.is_ready());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);
  ASSERT_FALSE(close.is_ready());
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamFlush");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "StreamFlush");
  next.first.set_value(true);

  ASSERT_TRUE(close.is_ready());
  EXPECT_STATUS_OK(close.get());
}

TEST(WriterConnectionResumed, DestroyDuringResumeDrainsOpenStream) {
  AsyncSequencer<bool> sequencer;
  promise<Status> finish_promise;
  std::weak_ptr<int> stream_lifetime;
  auto mock = MakeResumedMock(0);
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        return sequencer.PushBack("Resume").then([&](future<bool>) {
          auto stream = std::make_unique<MockStream>();
          auto sentinel = std::make_shared<int>(1);
          stream_lifetime = sentinel;
          EXPECT_CALL(*stream, Cancel).Times(1);
          EXPECT_CALL(*stream, Finish)
              .WillOnce([&finish_promise, sentinel = std::move(sentinel)] {
                return finish_promise.get_future();
              });
          google::storage::v2::BidiWriteObjectResponse response;
          response.set_persisted_size(0);
          return StatusOr<WriteObject::WriteResult>(
              WriteObject::WriteResult{std::move(stream), std::move(response)});
        });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
  future<Status> write = connection->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");

  connection.reset();
  next.first.set_value(true);
  EXPECT_FALSE(stream_lifetime.expired());
  finish_promise.set_value(Status{});
  EXPECT_TRUE(stream_lifetime.expired());
}

struct ChainedReconnectOrderCase {
  std::string name;
  bool close_op;
  bool cross_thread;
  bool active_resume;
  std::int64_t finalized_size;
  StatusCode expected_code;
};

class WriterConnectionResumedChainedReconnectOrderTest
    : public ::testing::TestWithParam<ChainedReconnectOrderCase> {};

TEST_P(WriterConnectionResumedChainedReconnectOrderTest,
       MatchesExpectedCallbackOrder) {
  ChainedReconnectOrderCase const& param = GetParam();
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&sequencer, persisted](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Flush1").then(
            [persisted, size](future<bool>) {
              *persisted += size;
              return Status{};
            });
      })
      .WillOnce([](storage::WritePayload const&) {
        return make_ready_future(TransientError());
      });
  auto make_finalized_result = [size = param.finalized_size] {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Cancel).Times(1);
    EXPECT_CALL(*stream, Finish).WillOnce([] {
      return make_ready_future(Status{});
    });
    google::storage::v2::BidiWriteObjectResponse response;
    google::storage::v2::Object obj = TestObject();
    obj.set_size(size);
    *response.mutable_resource() = std::move(obj);
    return StatusOr<WriteObject::WriteResult>(
        WriteObject::WriteResult{std::move(stream), std::move(response)});
  };
  auto make_active_result = [size = param.finalized_size] {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(0));
    EXPECT_CALL(*stream, Write)
        .WillOnce([](google::storage::v2::BidiWriteObjectRequest const&,
                     grpc::WriteOptions) { return make_ready_future(true); })
        .WillOnce([](google::storage::v2::BidiWriteObjectRequest const&,
                     grpc::WriteOptions) { return make_ready_future(true); });
    EXPECT_CALL(*stream, Read)
        .WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.set_persisted_size(2048);
          return make_ready_future(std::make_optional(std::move(r)));
        })
        .WillOnce([] {
          return make_ready_future(
              std::optional<google::storage::v2::BidiWriteObjectResponse>{});
        });
    EXPECT_CALL(*stream, Finish).WillOnce([] {
      return make_ready_future(Status{});
    });
    google::storage::v2::BidiWriteObjectResponse response;
    response.set_persisted_size(size);
    return StatusOr<WriteObject::WriteResult>(
        WriteObject::WriteResult{std::move(stream), std::move(response)});
  };
  promise<StatusOr<WriteObject::WriteResult>> resume_promise;
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        if (param.cross_thread) return resume_promise.get_future();
        return make_ready_future(make_finalized_result());
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  std::vector<int> order;
  future<Status> f1 = connection->Flush(TestPayload(1024));
  future<Status> f2 = connection->Flush({});
  future<void> d3;
  future<void> d1 = f1.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    order.push_back(1);
    future<Status> op3 = param.close_op ? connection->Close(TestPayload(1024))
                                        : connection->Flush(TestPayload(1024));
    d3 = op3.then([&](future<Status> g) {
      EXPECT_THAT(g.get(), StatusIs(param.expected_code));
      order.push_back(3);
    });
    if (param.cross_thread) {
      StatusOr<WriteObject::WriteResult> resumed =
          param.active_resume ? make_active_result() : make_finalized_result();
      std::thread worker([&resume_promise, r = std::move(resumed)]() mutable {
        resume_promise.set_value(std::move(r));
      });
      worker.join();
      EXPECT_TRUE(d3.is_ready());
      if (d3.is_ready()) d3.get();
    }
  });
  future<void> d2 = f2.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    order.push_back(2);
  });

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush1");
  next.first.set_value(true);
  ASSERT_TRUE(d1.is_ready());
  ASSERT_TRUE(d2.is_ready());
  if (param.cross_thread) {
    EXPECT_THAT(order, ElementsAre(1, 3, 2));
  } else {
    ASSERT_TRUE(d3.is_ready());
    EXPECT_THAT(order, ElementsAre(1, 2, 3));
  }
}

INSTANTIATE_TEST_SUITE_P(
    Outcome, WriterConnectionResumedChainedReconnectOrderTest,
    ::testing::Values(
        ChainedReconnectOrderCase{"Finalized", false, false, false, 2048,
                                  StatusCode::kOk},
        ChainedReconnectOrderCase{"SizeMismatch", false, false, false, 2047,
                                  StatusCode::kDataLoss},
        ChainedReconnectOrderCase{"Closed", true, false, false, 2048,
                                  StatusCode::kOk},
        ChainedReconnectOrderCase{"CrossThreadFinalized", false, true, false,
                                  2048, StatusCode::kOk},
        ChainedReconnectOrderCase{"CrossThreadActiveClose", true, true, true,
                                  1024, StatusCode::kOk}),
    [](::testing::TestParamInfo<ChainedReconnectOrderCase> const& info) {
      return info.param.name;
    });

struct FailedTerminalResumeCase {
  std::string name;
  bool is_finalize;
  bool use_active_resource;
};

class WriterConnectionResumedFailedTerminalResumeTest
    : public ::testing::TestWithParam<FailedTerminalResumeCase> {};

TEST_P(WriterConnectionResumedFailedTerminalResumeTest,
       ActiveResumeDrainsStreamAndKeepsHandle) {
  FailedTerminalResumeCase const& param = GetParam();
  AsyncSequencer<bool> sequencer;
  promise<Status> finish_promise;
  Status const op_error = TransientError();
  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_write_handle()->set_handle("initial-handle");

  auto mock = MakeResumedMock(0);
  if (param.is_finalize) {
    EXPECT_CALL(*mock, Finalize).WillOnce([&](storage::WritePayload const&) {
      return sequencer.PushBack("Op").then([](future<bool>) {
        return StatusOr<google::storage::v2::Object>(TransientError());
      });
    });
  } else {
    EXPECT_CALL(*mock, Close).WillOnce([&](storage::WritePayload const&) {
      return sequencer.PushBack("Op").then(
          [](future<bool>) { return TransientError(); });
    });
  }

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        return sequencer.PushBack("Resume").then([&](future<bool>) {
          auto stream = std::make_unique<MockStream>();
          EXPECT_CALL(*stream, Cancel).Times(1);
          EXPECT_CALL(*stream, Finish).WillOnce([&finish_promise] {
            return finish_promise.get_future();
          });
          google::storage::v2::BidiWriteObjectResponse response;
          if (param.use_active_resource) {
            response.mutable_resource()->set_size(0);
          } else {
            response.set_persisted_size(0);
          }
          response.mutable_write_handle()->set_handle("new-handle");
          return StatusOr<WriteObject::WriteResult>(
              WriteObject::WriteResult{std::move(stream), std::move(response)});
        });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(mock_factory.AsStdFunction(), std::move(mock),
                                  google::storage::v2::BidiWriteObjectRequest{},
                                  MakeMockHash(), first_response,
                                  WatermarkOptions());

  bool const is_finalize = param.is_finalize;
  future<Status> op =
      is_finalize ? connection->Finalize({}).then(
                        [](future<StatusOr<google::storage::v2::Object>> f) {
                          return f.get().status();
                        })
                  : connection->Close({});
  ASSERT_FALSE(op.is_ready());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Op");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Resume");
  next.first.set_value(true);

  ASSERT_FALSE(op.is_ready());
  finish_promise.set_value(Status{});
  ASSERT_TRUE(op.is_ready());
  EXPECT_THAT(op.get(), StatusIs(op_error.code()));
  ASSERT_TRUE(connection->WriteHandle().has_value());
  EXPECT_EQ(connection->WriteHandle()->handle(), "initial-handle");
}

INSTANTIATE_TEST_SUITE_P(
    Op, WriterConnectionResumedFailedTerminalResumeTest,
    ::testing::Values(
        FailedTerminalResumeCase{"Close", false, false},
        FailedTerminalResumeCase{"Finalize", true, false},
        FailedTerminalResumeCase{"CloseActiveResource", false, true},
        FailedTerminalResumeCase{"FinalizeActiveResource", true, true}),
    [](::testing::TestParamInfo<FailedTerminalResumeCase> const& info) {
      return info.param.name;
    });

TEST(WriterConnectionResumed, MultiChunkFirstChunkFailureRejectsFullFinalized) {
  static auto constexpr kMax = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  static std::size_t constexpr kPayloadSize = kMax + 1024;
  AsyncSequencer<bool> sequencer;

  auto mock_stream = std::make_unique<MockStream>();
  EXPECT_CALL(*mock_stream, Cancel).Times(::testing::AtLeast(0));
  EXPECT_CALL(*mock_stream, Write)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions) {
        EXPECT_EQ(GetContent(request.checksummed_data()).size(), kMax);
        EXPECT_FALSE(request.flush());
        return sequencer.PushBack("StreamWrite").then([](future<bool>) {
          return false;
        });
      });
  EXPECT_CALL(*mock_stream, Finish).WillOnce([] {
    return make_ready_future(TransientError());
  });

  google::storage::v2::BidiWriteObjectRequest initial_request;
  initial_request.mutable_write_object_spec()->set_appendable(true);
  std::shared_ptr<storage::testing::MockHashFunction> hash = MakeMockHash();
  auto impl = std::make_unique<AsyncWriterConnectionImpl>(
      google::cloud::internal::MakeImmutableOptions(WatermarkOptions()),
      initial_request, std::move(mock_stream), hash, /*persisted_size=*/0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        return sequencer.PushBack("Resume").then([](future<bool>) {
          auto stream = std::make_unique<MockStream>();
          EXPECT_CALL(*stream, Cancel).Times(1);
          EXPECT_CALL(*stream, Finish).WillOnce([] {
            return make_ready_future(Status{});
          });
          google::storage::v2::BidiWriteObjectResponse response;
          google::storage::v2::Object obj = TestObject();
          obj.set_size(static_cast<std::int64_t>(kPayloadSize));
          *response.mutable_resource() = std::move(obj);
          return StatusOr<WriteObject::WriteResult>(
              WriteObject::WriteResult{std::move(stream), std::move(response)});
        });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(impl), initial_request, hash,
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());
  future<Status> close = connection->Close(TestPayload(kPayloadSize));
  ASSERT_FALSE(close.is_ready());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "StreamWrite");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Resume");
  next.first.set_value(true);

  ASSERT_TRUE(close.is_ready());
  Status st = close.get();
  EXPECT_THAT(st, StatusIs(StatusCode::kDataLoss));
  ExpectFinalizedSizeMetadata(st, 0, kPayloadSize,
                              static_cast<std::int64_t>(kPayloadSize),
                              static_cast<std::int64_t>(kMax));
}

TEST(WriterConnectionResumed, CrossThreadNestedFlushesStayFifo) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  promise<bool> flush2_promise;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&sequencer, persisted](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return sequencer.PushBack("Flush1").then(
            [persisted, size](future<bool>) {
              *persisted += size;
              return Status{};
            });
      })
      .WillOnce([&flush2_promise, persisted](storage::WritePayload const& p) {
        auto const size = static_cast<std::int64_t>(p.size());
        return flush2_promise.get_future().then(
            [persisted, size](future<bool>) {
              *persisted += size;
              return Status{};
            });
      })
      .WillOnce([persisted](storage::WritePayload const& p) {
        *persisted += static_cast<std::int64_t>(p.size());
        return make_ready_future(Status{});
      });

  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  std::vector<int> order;
  future<Status> f1 = connection->Flush(TestPayload(1024));
  future<Status> f2 = connection->Flush({});
  future<void> d3;
  future<void> d4;
  future<void> d5;
  future<void> d1 = f1.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    order.push_back(1);
    future<Status> f3 = connection->Flush(TestPayload(1024));
    future<Status> f4 = connection->Flush({});
    d3 = f3.then([&](future<Status> g) {
      EXPECT_STATUS_OK(g.get());
      order.push_back(3);
      future<Status> f5 = connection->Flush(TestPayload(1024));
      d5 = f5.then([&](future<Status> h) {
        EXPECT_STATUS_OK(h.get());
        order.push_back(5);
      });
    });
    d4 = f4.then([&](future<Status> g) {
      EXPECT_STATUS_OK(g.get());
      order.push_back(4);
    });
    std::thread worker([&flush2_promise] { flush2_promise.set_value(true); });
    worker.join();
    EXPECT_TRUE(d3.is_ready());
    if (d3.is_ready()) d3.get();
    EXPECT_TRUE(d4.is_ready());
    if (d4.is_ready()) d4.get();
    EXPECT_TRUE(d5.is_ready());
    if (d5.is_ready()) d5.get();
  });
  future<void> d2 = f2.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    order.push_back(2);
  });

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush1");
  next.first.set_value(true);
  ASSERT_TRUE(d1.is_ready());
  ASSERT_TRUE(d2.is_ready());
  EXPECT_THAT(order, ElementsAre(1, 3, 4, 5, 2));
}

class WriterConnectionResumedFlushBoundaryTest
    : public ::testing::TestWithParam<bool> {
 protected:
  static std::size_t constexpr kMax = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);

  static Options FlushOptions(bool explicit_flush) {
    return WatermarkOptions()
        .set<storage::BufferedUploadLwmOption>(explicit_flush ? 4 * kMax
                                                              : kMax + 2048)
        .set<storage::BufferedUploadHwmOption>(explicit_flush ? 8 * kMax
                                                              : 2 * kMax);
  }

  static std::unique_ptr<MockAsyncWriterConnection> MakeTrackedMock(
      std::shared_ptr<std::int64_t> const& persisted) {
    auto mock = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
    EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
    EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
      return MakePersistedState(*persisted);
    });
    return mock;
  }

  static void PopAndComplete(AsyncSequencer<bool>& sequencer,
                             char const* name) {
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, name);
    next.first.set_value(true);
  }

  static auto ExpectWrite(AsyncSequencer<bool>& sequencer, char const* name,
                          std::size_t expected_size) {
    return [&sequencer, name, expected_size](storage::WritePayload const& p) {
      EXPECT_EQ(p.size(), expected_size);
      return sequencer.PushBack(name).then(
          [](future<bool>) { return Status{}; });
    };
  }

  static auto ExpectFlush(AsyncSequencer<bool>& sequencer,
                          std::shared_ptr<std::int64_t> persisted,
                          char const* name, std::size_t expected_size,
                          std::int64_t next_persisted) {
    return [&sequencer, persisted = std::move(persisted), name, expected_size,
            next_persisted](storage::WritePayload const& p) {
      EXPECT_EQ(p.size(), expected_size);
      return sequencer.PushBack(name).then(
          [persisted, next_persisted](future<bool>) {
            *persisted = next_persisted;
            return Status{};
          });
    };
  }
};

TEST_P(WriterConnectionResumedFlushBoundaryTest,
       LaterWritesDoNotSlideFlushBoundary) {
  bool const explicit_flush = GetParam();
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  std::unique_ptr<MockAsyncWriterConnection> mock = MakeTrackedMock(persisted);
  EXPECT_CALL(*mock, Write)
      .WillOnce(ExpectWrite(sequencer, "Write1", kMax))
      .WillOnce(ExpectWrite(sequencer, "TrailingWrite", 3072))
      .WillOnce(ExpectWrite(sequencer, "Write3", kMax));
  EXPECT_CALL(*mock, Flush)
      .WillOnce(ExpectFlush(sequencer, persisted, "Flush2", kMax,
                            static_cast<std::int64_t>(2 * kMax)))
      .WillOnce(ExpectFlush(sequencer, persisted, "Flush4", 2048,
                            static_cast<std::int64_t>(3 * kMax + 5120)));

  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{},
          FlushOptions(explicit_flush));

  future<Status> op = explicit_flush
                          ? connection->Flush(TestPayload(kMax + 2048))
                          : connection->Write(TestPayload(kMax + 2048));
  future<Status> extra = connection->Write(TestPayload(kMax + 1024));
  EXPECT_EQ(op.is_ready(), !explicit_flush);
  EXPECT_EQ(extra.is_ready(), explicit_flush);

  PopAndComplete(sequencer, "Write1");
  PopAndComplete(sequencer, "Flush2");
  ASSERT_TRUE(op.is_ready());
  EXPECT_STATUS_OK(op.get());
  ASSERT_TRUE(extra.is_ready());
  EXPECT_STATUS_OK(extra.get());
  EXPECT_THAT(connection->PersistedState(),
              VariantWith<std::int64_t>(static_cast<std::int64_t>(2 * kMax)));
  PopAndComplete(sequencer, "TrailingWrite");

  // Next multi-chunk batch must write its first chunk and flush on the second.
  future<Status> batch2 = explicit_flush
                              ? connection->Flush(TestPayload(kMax + 2048))
                              : connection->Write(TestPayload(kMax + 2048));
  PopAndComplete(sequencer, "Write3");
  PopAndComplete(sequencer, "Flush4");
  ASSERT_TRUE(batch2.is_ready());
  EXPECT_STATUS_OK(batch2.get());
}

TEST_P(WriterConnectionResumedFlushBoundaryTest,
       NextBatchAfterFlushReplacesTarget) {
  bool const explicit_flush = GetParam();
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  std::unique_ptr<MockAsyncWriterConnection> mock = MakeTrackedMock(persisted);
  EXPECT_CALL(*mock, Write)
      .WillOnce(ExpectWrite(sequencer, "Write1", kMax))
      .WillOnce(ExpectWrite(sequencer, "Write3", kMax))
      .WillOnce(ExpectWrite(sequencer, "TrailingWrite", 3072));
  EXPECT_CALL(*mock, Flush)
      .WillOnce(ExpectFlush(sequencer, persisted, "Flush2", kMax,
                            static_cast<std::int64_t>(2 * kMax)))
      .WillOnce(ExpectFlush(sequencer, persisted, "Flush4", kMax,
                            static_cast<std::int64_t>(4 * kMax)));

  MockFactory mock_factory;
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{},
          FlushOptions(explicit_flush));

  future<Status> op1 = explicit_flush
                           ? connection->Flush(TestPayload(kMax + 2048))
                           : connection->Write(TestPayload(kMax + 2048));
  future<Status> op2 = explicit_flush
                           ? connection->Flush(TestPayload(2 * kMax + 1024))
                           : connection->Write(TestPayload(2 * kMax + 1024));
  future<Status> extra = make_ready_future(Status{});
  if (explicit_flush) extra = connection->Write(TestPayload(kMax));

  PopAndComplete(sequencer, "Write1");
  PopAndComplete(sequencer, "Flush2");
  ASSERT_TRUE(op1.is_ready());
  EXPECT_STATUS_OK(op1.get());
  EXPECT_FALSE(op2.is_ready());

  if (!explicit_flush) extra = connection->Write(TestPayload(kMax));
  PopAndComplete(sequencer, "Write3");
  PopAndComplete(sequencer, "Flush4");
  ASSERT_TRUE(op2.is_ready());
  EXPECT_STATUS_OK(op2.get());
  ASSERT_TRUE(extra.is_ready());
  EXPECT_STATUS_OK(extra.get());
  PopAndComplete(sequencer, "TrailingWrite");
}

TEST_P(WriterConnectionResumedFlushBoundaryTest,
       ResumeShiftsFlushBoundaryIntoFirstReplayChunk) {
  bool const explicit_flush = GetParam();
  AsyncSequencer<bool> sequencer;
  auto mock = MakeResumedMock(0);
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const& p) {
    EXPECT_EQ(p.size(), kMax);
    return sequencer.PushBack("Write1").then(
        [](future<bool>) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const&) {
        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(0));
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(Status{});
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& r,
                          grpc::WriteOptions) {
              EXPECT_TRUE(r.flush());
              EXPECT_EQ(GetContent(r.checksummed_data()).size(), kMax);
              EXPECT_EQ(r.write_offset(), static_cast<std::int64_t>(kMax));
              return sequencer.PushBack("ReplayFlush1");
            })
            .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& r,
                          grpc::WriteOptions) {
              EXPECT_FALSE(r.flush());
              EXPECT_EQ(GetContent(r.checksummed_data()).size(), 3072);
              EXPECT_EQ(r.write_offset(), static_cast<std::int64_t>(2 * kMax));
              return sequencer.PushBack("ReplayTrailingWrite");
            });
        EXPECT_CALL(*stream, Read).WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.set_persisted_size(static_cast<std::int64_t>(2 * kMax));
          return make_ready_future(std::make_optional(std::move(r)));
        });
        google::storage::v2::BidiWriteObjectResponse response;
        response.set_persisted_size(static_cast<std::int64_t>(kMax));
        return make_ready_future(StatusOr<WriteObject::WriteResult>(
            WriteObject::WriteResult{std::move(stream), std::move(response)}));
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{},
          FlushOptions(explicit_flush));

  future<Status> op = explicit_flush
                          ? connection->Flush(TestPayload(kMax + 2048))
                          : connection->Write(TestPayload(kMax + 2048));
  future<Status> extra = connection->Write(TestPayload(kMax + 1024));

  PopAndComplete(sequencer, "Write1");
  PopAndComplete(sequencer, "ReplayFlush1");
  ASSERT_TRUE(op.is_ready());
  EXPECT_STATUS_OK(op.get());
  ASSERT_TRUE(extra.is_ready());
  EXPECT_STATUS_OK(extra.get());
  EXPECT_THAT(connection->PersistedState(),
              VariantWith<std::int64_t>(static_cast<std::int64_t>(2 * kMax)));
  PopAndComplete(sequencer, "ReplayTrailingWrite");
}

INSTANTIATE_TEST_SUITE_P(Mode, WriterConnectionResumedFlushBoundaryTest,
                         ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "ExplicitFlush" : "LowWatermark";
                         });

TEST(WriterConnectionResumed, ReconnectRedirectSkipsEmptyRequestHandle) {
  AsyncSequencer<bool> sequencer;
  google::rpc::Status rpc_status;
  rpc_status.set_code(static_cast<int>(StatusCode::kAborted));
  google::storage::v2::BidiWriteObjectRedirectedError redirect;
  redirect.set_routing_token("redirect-token");
  redirect.set_generation(4321);
  ASSERT_TRUE(rpc_status.add_details()->PackFrom(redirect));
  std::string payload;
  ASSERT_TRUE(rpc_status.SerializeToString(&payload));
  Status redirect_status(StatusCode::kAborted, "redirect");
  internal::SetPayload(redirect_status, internal::StatusPayloadGrpcProto(),
                       payload);

  auto mock = MakeResumedMock(0);
  EXPECT_CALL(*mock, Flush).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Flush1").then(
        [redirect_status](future<bool>) { return redirect_status; });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest request) {
        EXPECT_EQ(request.append_object_spec().generation(), 4321);
        EXPECT_EQ(request.append_object_spec().routing_token(),
                  "redirect-token");
        return sequencer.PushBack("Resume1").then([req = std::move(request)](
                                                      future<bool>) mutable {
          auto stream = std::make_unique<MockStream>();
          EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(0));
          EXPECT_CALL(*stream, Write).WillOnce([] {
            return make_ready_future(false);
          });
          EXPECT_CALL(*stream, Finish).WillOnce([] {
            return make_ready_future(TransientError());
          });
          req.mutable_append_object_spec()
              ->mutable_write_handle()
              ->clear_handle();
          google::storage::v2::BidiWriteObjectResponse response;
          response.set_persisted_size(0);
          return StatusOr<WriteObject::WriteResult>(WriteObject::WriteResult{
              std::move(stream), std::move(response), std::move(req)});
        });
      })
      .WillOnce([&](google::storage::v2::BidiWriteObjectRequest const& req) {
        EXPECT_TRUE(req.append_object_spec().has_write_handle());
        EXPECT_EQ(req.append_object_spec().write_handle().handle(),
                  "initial-handle");
        EXPECT_EQ(req.append_object_spec().generation(), 4321);
        EXPECT_TRUE(req.append_object_spec().routing_token().empty());
        return make_ready_future(
            StatusOr<WriteObject::WriteResult>(PermanentError()));
      });

  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_write_handle()->set_handle("initial-handle");
  first_response.mutable_resource()->set_generation(1111);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(mock_factory.AsStdFunction(), std::move(mock),
                                  google::storage::v2::BidiWriteObjectRequest{},
                                  MakeMockHash(), first_response,
                                  WatermarkOptions());

  future<Status> flush = connection->Flush(TestPayload(1024));
  for (char const* step : {"Flush1", "Resume1"}) {
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, step);
    next.first.set_value(true);
  }
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), StatusIs(PermanentError().code()));
  ASSERT_TRUE(connection->WriteHandle().has_value());
  EXPECT_EQ(connection->WriteHandle()->handle(), "initial-handle");
}

TEST(WriterConnectionResumed, OnQueryAdvanceAllowsEmptyCloseFinalized) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, WriteHandle).WillRepeatedly(Return(std::nullopt));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&sequencer, persisted](storage::WritePayload const&) {
        return sequencer.PushBack("Flush").then([persisted](future<bool>) {
          *persisted = 2048;
          return Status{};
        });
      });
  EXPECT_CALL(*mock, Close).WillOnce([](storage::WritePayload const&) {
    return make_ready_future(TransientError());
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([](google::storage::v2::BidiWriteObjectRequest const&) {
        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(Status{});
        });
        google::storage::v2::BidiWriteObjectResponse response;
        google::storage::v2::Object obj = TestObject();
        obj.set_size(2048);
        *response.mutable_resource() = std::move(obj);
        return make_ready_future(StatusOr<WriteObject::WriteResult>(
            WriteObject::WriteResult{std::move(stream), std::move(response)}));
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(
          mock_factory.AsStdFunction(), std::move(mock),
          google::storage::v2::BidiWriteObjectRequest{}, MakeMockHash(),
          google::storage::v2::BidiWriteObjectResponse{}, WatermarkOptions());

  future<Status> flush = connection->Flush(TestPayload(1024));
  future<Status> queued = connection->Write(TestPayload(1024));
  ASSERT_TRUE(queued.is_ready());
  EXPECT_STATUS_OK(queued.get());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(flush.is_ready());
  EXPECT_STATUS_OK(flush.get());

  future<Status> close = connection->Close({});
  ASSERT_TRUE(close.is_ready());
  EXPECT_STATUS_OK(close.get());
}

TEST(WriterConnectionResumed,
     ActiveResourceResumeReplaysAndKeepsValidMetadata) {
  auto mock = MakeResumedMock(0);
  EXPECT_CALL(*mock, Flush).WillOnce([](storage::WritePayload const&) {
    return make_ready_future(TransientError());
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([](google::storage::v2::BidiWriteObjectRequest const&) {
        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(0));
        EXPECT_CALL(*stream, Write)
            .WillOnce([](google::storage::v2::BidiWriteObjectRequest const& r,
                         grpc::WriteOptions) {
              EXPECT_EQ(r.write_offset(), 512);
              EXPECT_EQ(GetContent(r.checksummed_data()).size(), 512);
              return make_ready_future(false);
            });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(TransientError());
        });
        google::storage::v2::BidiWriteObjectResponse response;
        response.mutable_resource()->set_size(512);
        response.mutable_write_handle()->clear_handle();
        return make_ready_future(StatusOr<WriteObject::WriteResult>(
            WriteObject::WriteResult{std::move(stream), std::move(response)}));
      })
      .WillOnce([](google::storage::v2::BidiWriteObjectRequest const& req) {
        EXPECT_TRUE(req.append_object_spec().has_write_handle());
        EXPECT_EQ(req.append_object_spec().write_handle().handle(),
                  "initial-handle");
        EXPECT_EQ(req.append_object_spec().generation(), 1111);
        return make_ready_future(
            StatusOr<WriteObject::WriteResult>(PermanentError()));
      });

  google::storage::v2::BidiWriteObjectResponse first_response;
  first_response.mutable_write_handle()->set_handle("initial-handle");
  first_response.mutable_resource()->set_generation(1111);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(mock_factory.AsStdFunction(), std::move(mock),
                                  google::storage::v2::BidiWriteObjectRequest{},
                                  MakeMockHash(), first_response,
                                  WatermarkOptions());

  future<Status> flush = connection->Flush(TestPayload(1024));
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), StatusIs(PermanentError().code()));
  ASSERT_TRUE(connection->WriteHandle().has_value());
  EXPECT_EQ(connection->WriteHandle()->handle(), "initial-handle");
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

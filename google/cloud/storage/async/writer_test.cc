// Copyright 2023 Google LLC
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

#include "google/cloud/storage/async/writer.h"
#include "google/cloud/storage/mocks/mock_async_writer_connection.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <memory>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage_mocks::MockAsyncWriterConnection;
using ::google::cloud::testing_util::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::UnorderedElementsAre;
using ::testing::VariantWith;

template <typename Matcher>
auto WritePayloadContents(Matcher&& m) {
  return ResultOf(
      "WritePayload contents are",
      [](WritePayload const& p) { return p.payload(); },
      std::forward<Matcher>(m));
}

TEST(AsyncWriterTest, Basic) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, UploadId).WillOnce(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillOnce(Return(16384));
  EXPECT_CALL(*mock, Write(WritePayloadContents(ElementsAre("aaa"))))
      .WillOnce([] { return make_ready_future(Status{}); });
  EXPECT_CALL(*mock, Write(WritePayloadContents(ElementsAre("bbb"))))
      .WillOnce([] { return make_ready_future(Status{}); });
  EXPECT_CALL(*mock, Finalize(WritePayloadContents(ElementsAre("ccc"))))
      .WillOnce([] {
        return make_ready_future(make_status_or(google::storage::v2::Object{}));
      });
  EXPECT_CALL(*mock, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"hk0", "v0"}, {"hk1", "v1"}},
                                   {{"tk0", "v0"}, {"tk1", "v1"}}}));

  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncWriter writer(std::move(mock));
  EXPECT_EQ(writer.UploadId(), "test-upload-id");
  EXPECT_THAT(writer.PersistedState(), VariantWith<std::int64_t>(16384));
  token = writer.Write(std::move(token), WritePayload{std::string("aaa")})
              .get()
              .value();
  token = writer.Write(std::move(token), WritePayload{std::string("bbb")})
              .get()
              .value();
  auto const actual =
      writer.Finalize(std::move(token), WritePayload{std::string("ccc")}).get();
  EXPECT_STATUS_OK(actual);

  auto const metadata = writer.GetRequestMetadata();
  EXPECT_THAT(metadata.headers,
              UnorderedElementsAre(Pair("hk0", "v0"), Pair("hk1", "v1")));
  EXPECT_THAT(metadata.trailers,
              UnorderedElementsAre(Pair("tk0", "v0"), Pair("tk1", "v1")));
}

TEST(AsyncWriterTest, FinalizeEmpty) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, Write(WritePayloadContents(ElementsAre("aaa"))))
      .WillOnce([] { return make_ready_future(Status{}); });
  EXPECT_CALL(*mock, Write(WritePayloadContents(ElementsAre("bbb"))))
      .WillOnce([] { return make_ready_future(Status{}); });
  EXPECT_CALL(*mock, Finalize(WritePayloadContents(IsEmpty()))).WillOnce([] {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncWriter writer(std::move(mock));
  token = writer.Write(std::move(token), WritePayload{std::string("aaa")})
              .get()
              .value();
  token = writer.Write(std::move(token), WritePayload{std::string("bbb")})
              .get()
              .value();
  auto const actual = writer.Finalize(std::move(token)).get();
  EXPECT_STATUS_OK(actual);
}

TEST(AsyncWriterTest, Flush) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, Flush(WritePayloadContents(IsEmpty()))).WillOnce([] {
    return make_ready_future(Status{});
  });

  AsyncWriter writer(std::move(mock));
  auto const actual = writer.Flush().get();
  EXPECT_STATUS_OK(actual);
}

TEST(AsyncWriterTest, ErrorOnFlush) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Flush(WritePayloadContents(IsEmpty()))).WillOnce([] {
    return make_ready_future(PermanentError());
  });

  AsyncWriter writer(std::move(mock));
  auto const actual = writer.Flush().get();
  EXPECT_THAT(actual, StatusIs(PermanentError().code()));
}

TEST(AsyncWriterTest, FlushOnDefaultConstructed) {
  AsyncWriter writer;
  auto const actual = writer.Flush().get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kCancelled, "closed stream"));
}

TEST(AsyncWriterTest, FlushThenWrite) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto* mock_ptr = mock.get();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, Flush(WritePayloadContents(IsEmpty()))).WillOnce([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, Write).WillOnce([](auto const&) {
    return make_ready_future(Status{});
  });

  AsyncWriter writer(std::move(mock));
  ASSERT_STATUS_OK(writer.Flush().get());

  auto token = storage_internal::MakeAsyncToken(mock_ptr);
  auto const actual = writer.Write(std::move(token), {}).get();
  EXPECT_STATUS_OK(actual);
}

TEST(AsyncWriterTest, MultipleFlushesAreQueuedAndSequential) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ::testing::InSequence sequence;
  // Expect three flushes, each with empty payload, and simulate delayed
  // completion.
  EXPECT_CALL(*mock, Flush(WritePayloadContents(IsEmpty()))).WillOnce([] {
    // Simulate async completion for first flush
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, Flush(WritePayloadContents(IsEmpty()))).WillOnce([] {
    // Simulate async completion for second flush
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, Flush(WritePayloadContents(IsEmpty()))).WillOnce([] {
    // Simulate async completion for third flush
    return make_ready_future(Status{});
  });

  AsyncWriter writer(std::move(mock));
  // Issue three flushes in quick succession
  auto f1 = writer.Flush();
  auto f2 = writer.Flush();
  auto f3 = writer.Flush();

  // All futures should be satisfied in order
  EXPECT_STATUS_OK(f1.get());
  EXPECT_STATUS_OK(f2.get());
  EXPECT_STATUS_OK(f3.get());
}

TEST(AsyncWriterTest, Close) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, Close(WritePayloadContents(IsEmpty()))).WillOnce([] {
    return make_ready_future(Status{});
  });

  AsyncWriter writer(std::move(mock));
  auto const actual = writer.Close().get();
  EXPECT_STATUS_OK(actual);
}

TEST(AsyncWriterTest, CloseOnDefaultConstructed) {
  AsyncWriter writer;
  auto const actual = writer.Close().get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kCancelled, "closed stream"));
}

TEST(AsyncWriterTest, CloseOnMovedWriter) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Close(WritePayloadContents(IsEmpty()))).WillOnce([] {
    return make_ready_future(Status{});
  });
  AsyncWriter writer(std::move(mock));
  AsyncWriter moved(std::move(writer));
  auto const actual = moved.Close().get();
  EXPECT_STATUS_OK(actual);
}

TEST(AsyncWriterTest, ErrorOnWriteAfterClose) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto* mock_ptr = mock.get();
  EXPECT_CALL(*mock, Close(WritePayloadContents(IsEmpty()))).WillOnce([] {
    return make_ready_future(Status{});
  });

  AsyncWriter writer(std::move(mock));
  ASSERT_STATUS_OK(writer.Close().get());

  // Create a token for the (now invalid) writer.
  auto token = storage_internal::MakeAsyncToken(mock_ptr);
  auto const actual = writer.Write(std::move(token), {}).get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kCancelled));
}

TEST(AsyncWriterTest, ErrorOnClose) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Close(WritePayloadContents(IsEmpty()))).WillOnce([] {
    return make_ready_future(PermanentError());
  });

  AsyncWriter writer(std::move(mock));
  auto const actual = writer.Close().get();
  EXPECT_THAT(actual, StatusIs(PermanentError().code()));
}

TEST(AsyncWriterTest, ErrorDuringWrite) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Write).WillOnce([] {
    return make_ready_future(PermanentError());
  });

  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncWriter writer(std::move(mock));
  auto const actual = writer.Write(std::move(token), WritePayload{}).get();
  EXPECT_THAT(actual, StatusIs(PermanentError().code()));
}

TEST(AsyncWriterTest, ErrorOnFinalize) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Finalize).WillOnce([] {
    return make_ready_future(
        StatusOr<google::storage::v2::Object>(PermanentError()));
  });

  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncWriter writer(std::move(mock));
  auto const actual = writer.Finalize(std::move(token), WritePayload{}).get();
  EXPECT_THAT(actual, StatusIs(PermanentError().code()));
}

TEST(AsyncWriterTest, ErrorOnClosedStream) {
  AsyncWriter writer;
  int placeholder = 0;
  auto const actual =
      writer
          .Write(storage_internal::MakeAsyncToken(&placeholder), WritePayload{})
          .get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kCancelled));
}

TEST(AsyncWriterTest, ErrorWithInvalidToken) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();

  AsyncWriter writer(std::move(mock));
  auto const actual = writer.Write(AsyncToken(), WritePayload{}).get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument));
}

TEST(AsyncWriterTest, ErrorWithMismatchedToken) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();

  AsyncWriter writer(std::move(mock));
  int placeholder = 0;
  auto const actual =
      writer
          .Write(storage_internal::MakeAsyncToken(&placeholder), WritePayload{})
          .get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument));
}

/// @test Verify that `AsyncWriter` operations do not access member variables
/// after a synchronous callback destroys the `AsyncWriter`.
///
/// `writer_` is the sole owner of `mock_`, so each test also verifies that the
/// operation keeps the connection alive until the call completes.
class AsyncWriterLifetimeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto mock = std::make_unique<MockAsyncWriterConnection>();
    mock_ = mock.get();
    writer_ = std::make_unique<AsyncWriter>(std::move(mock));
  }

  AsyncToken Token() { return storage_internal::MakeAsyncToken(mock_); }
  void DestroyWriter() { writer_.reset(); }

  MockAsyncWriterConnection* mock_ = nullptr;
  std::unique_ptr<AsyncWriter> writer_;
};

TEST_F(AsyncWriterLifetimeTest, WriteSurvivesWriterDestroyedByCallback) {
  EXPECT_CALL(*mock_, Write).WillOnce([this] {
    DestroyWriter();
    return make_ready_future(Status{});
  });
  StatusOr<AsyncToken> const actual =
      writer_->Write(Token(), WritePayload{}).get();
  EXPECT_STATUS_OK(actual);
}

TEST_F(AsyncWriterLifetimeTest, FinalizeSurvivesWriterDestroyedByCallback) {
  EXPECT_CALL(*mock_, Finalize).WillOnce([this] {
    DestroyWriter();
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });
  StatusOr<google::storage::v2::Object> const actual =
      writer_->Finalize(Token(), WritePayload{}).get();
  EXPECT_STATUS_OK(actual);
}

TEST_F(AsyncWriterLifetimeTest, FlushSurvivesWriterDestroyedByCallback) {
  EXPECT_CALL(*mock_, Flush).WillOnce([this] {
    DestroyWriter();
    return make_ready_future(Status{});
  });
  Status const actual = writer_->Flush().get();
  EXPECT_STATUS_OK(actual);
}

TEST_F(AsyncWriterLifetimeTest, CloseSurvivesWriterDestroyedByCallback) {
  EXPECT_CALL(*mock_, Close).WillOnce([this] {
    // A callback that re-enters the writer while `Close()` is still running
    // must observe a closed stream rather than reach the connection.
    EXPECT_THAT(writer_->Write(Token(), WritePayload{}).get(),
                StatusIs(StatusCode::kCancelled, HasSubstr("closed stream")));
    EXPECT_THAT(writer_->Finalize(Token(), WritePayload{}).get(),
                StatusIs(StatusCode::kCancelled, HasSubstr("closed stream")));
    EXPECT_THAT(writer_->Flush().get(),
                StatusIs(StatusCode::kCancelled, HasSubstr("closed stream")));
    DestroyWriter();
    return make_ready_future(Status{});
  });
  Status const actual = writer_->Close().get();
  EXPECT_STATUS_OK(actual);
}

/// @test Verify `AsyncWriter::Flush()` rejected while `Write()` is pending
/// preserves token ownership so `Write()` returns the token and a follow-up
/// `Finalize()` succeeds.
TEST(AsyncWriterTest, FlushRejectedDuringPendingWritePreservesToken) {
  promise<Status> write_promise;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Write).WillOnce([&] {
    return write_promise.get_future();
  });
  EXPECT_CALL(*mock, Flush).WillOnce([] {
    return make_ready_future(Status(StatusCode::kFailedPrecondition,
                                    "Flush() while Write() in flight"));
  });
  EXPECT_CALL(*mock, Finalize).WillOnce([] {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  AsyncToken token = storage_internal::MakeAsyncToken(mock.get());
  AsyncWriter writer(std::move(mock));

  future<StatusOr<AsyncToken>> pending_write =
      writer.Write(std::move(token), WritePayload{std::string("aaa")});
  ASSERT_FALSE(pending_write.is_ready());

  future<Status> rejected_flush = writer.Flush();
  ASSERT_TRUE(rejected_flush.is_ready());
  EXPECT_THAT(rejected_flush.get(), StatusIs(StatusCode::kFailedPrecondition));

  write_promise.set_value(Status{});
  ASSERT_TRUE(pending_write.is_ready());
  StatusOr<AsyncToken> returned_token = pending_write.get();
  ASSERT_STATUS_OK(returned_token);
  EXPECT_STATUS_OK(writer.Finalize(*std::move(returned_token)).get());
}

/// @test Verify `AsyncWriter::Write()` rejected while `Flush()` is pending
/// consumes its moved-in `AsyncToken` (no replacement token is returned on
/// error) while the pending `Flush()` still completes `OK`.
TEST(AsyncWriterTest, WriteRejectedDuringPendingFlushConsumesToken) {
  promise<Status> flush_promise;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Flush).WillOnce([&] {
    return flush_promise.get_future();
  });
  EXPECT_CALL(*mock, Write).WillOnce([] {
    return make_ready_future(Status(StatusCode::kFailedPrecondition,
                                    "Write() while Flush() in flight"));
  });

  AsyncToken token = storage_internal::MakeAsyncToken(mock.get());
  AsyncWriter writer(std::move(mock));

  future<Status> pending_flush = writer.Flush();
  ASSERT_FALSE(pending_flush.is_ready());

  future<StatusOr<AsyncToken>> rejected_write =
      writer.Write(std::move(token), WritePayload{std::string("aaa")});
  ASSERT_TRUE(rejected_write.is_ready());
  EXPECT_THAT(rejected_write.get(), StatusIs(StatusCode::kFailedPrecondition));

  flush_promise.set_value(Status{});
  ASSERT_TRUE(pending_flush.is_ready());
  EXPECT_STATUS_OK(pending_flush.get());
}

/// @test Verify `AsyncWriter::Finalize()` rejected while `Flush()` is pending
/// consumes its moved-in `AsyncToken` while the pending `Flush()` completes
/// `OK`.
TEST(AsyncWriterTest, FinalizeRejectedDuringPendingFlushConsumesToken) {
  promise<Status> flush_promise;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Flush).WillOnce([&] {
    return flush_promise.get_future();
  });
  EXPECT_CALL(*mock, Finalize).WillOnce([] {
    return make_ready_future(StatusOr<google::storage::v2::Object>(
        Status(StatusCode::kFailedPrecondition,
               "Finalize() while Flush() in flight")));
  });

  AsyncToken token = storage_internal::MakeAsyncToken(mock.get());
  AsyncWriter writer(std::move(mock));

  future<Status> pending_flush = writer.Flush();
  ASSERT_FALSE(pending_flush.is_ready());

  future<StatusOr<google::storage::v2::Object>> rejected_finalize =
      writer.Finalize(std::move(token), WritePayload{});
  ASSERT_TRUE(rejected_finalize.is_ready());
  EXPECT_THAT(rejected_finalize.get(),
              StatusIs(StatusCode::kFailedPrecondition));

  flush_promise.set_value(Status{});
  ASSERT_TRUE(pending_flush.is_ready());
  EXPECT_STATUS_OK(pending_flush.get());
}

/// @test Verify `AsyncWriter::Close()` rejected while `Flush()` is pending
/// detaches the writer so subsequent wrapper calls return
/// `CANCELLED("closed stream")`, while the pending `Flush()` keeps the
/// connection alive and completes `OK`.
TEST(AsyncWriterTest, CloseRejectedDuringPendingFlushDetachesWriter) {
  promise<Status> flush_promise;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Flush).WillOnce([&] {
    return flush_promise.get_future();
  });
  EXPECT_CALL(*mock, Close).WillOnce([] {
    return make_ready_future(Status(StatusCode::kFailedPrecondition,
                                    "Close() while Flush() in flight"));
  });

  AsyncWriter writer(std::move(mock));

  future<Status> pending_flush = writer.Flush();
  ASSERT_FALSE(pending_flush.is_ready());

  future<Status> rejected_close = writer.Close();
  ASSERT_TRUE(rejected_close.is_ready());
  EXPECT_THAT(rejected_close.get(), StatusIs(StatusCode::kFailedPrecondition));
  EXPECT_THAT(writer.Flush().get(),
              StatusIs(StatusCode::kCancelled, "closed stream"));

  ASSERT_FALSE(pending_flush.is_ready());
  flush_promise.set_value(Status{});
  ASSERT_TRUE(pending_flush.is_ready());
  EXPECT_STATUS_OK(pending_flush.get());
}

/// @test Verify `AsyncWriter::Close()` rejected while `Write()` is pending
/// detaches the writer from its underlying connection so subsequent wrapper
/// calls return `CANCELLED("closed stream")`, while the pending `Write()` keeps
/// the connection alive and completes `OK`.
TEST(AsyncWriterTest, CloseRejectedDuringPendingWriteDetachesWriter) {
  promise<Status> write_promise;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Write).WillOnce([&] {
    return write_promise.get_future();
  });
  EXPECT_CALL(*mock, Close).WillOnce([] {
    return make_ready_future(Status(StatusCode::kFailedPrecondition,
                                    "Close() while Write() in flight"));
  });

  AsyncToken token = storage_internal::MakeAsyncToken(mock.get());
  AsyncWriter writer(std::move(mock));

  future<StatusOr<AsyncToken>> pending_write =
      writer.Write(std::move(token), WritePayload{std::string("aaa")});
  ASSERT_FALSE(pending_write.is_ready());

  future<Status> rejected_close = writer.Close();
  ASSERT_TRUE(rejected_close.is_ready());
  EXPECT_THAT(rejected_close.get(), StatusIs(StatusCode::kFailedPrecondition));
  EXPECT_THAT(writer.Flush().get(),
              StatusIs(StatusCode::kCancelled, HasSubstr("closed stream")));

  write_promise.set_value(Status{});
  ASSERT_TRUE(pending_write.is_ready());
  StatusOr<AsyncToken> returned_token = pending_write.get();
  ASSERT_STATUS_OK(returned_token);
  EXPECT_THAT(writer.Finalize(*std::move(returned_token)).get(),
              StatusIs(StatusCode::kCancelled, HasSubstr("closed stream")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

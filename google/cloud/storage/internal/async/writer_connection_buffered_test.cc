// Copyright 2024 Google LLC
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

#include "google/cloud/storage/internal/async/writer_connection_buffered.h"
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
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/cord.h"
#include <gmock/gmock.h>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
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
using ::testing::AllOf;
using ::testing::AtLeast;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::InSequence;
using ::testing::IsSupersetOf;
using ::testing::Key;
using ::testing::Not;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::UnorderedElementsAre;
using ::testing::VariantWith;

using MockFactory = ::testing::MockFunction<
    future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>()>;

Options TestOptions() {
  return Options{}
      .set<storage::BufferedUploadLwmOption>(16 * 1024)
      .set<storage::BufferedUploadHwmOption>(32 * 1024);
}

std::variant<std::int64_t, google::storage::v2::Object> MakePersistedState(
    std::int64_t persisted_size) {
  return persisted_size;
}

auto TestObject() {
  auto object = google::storage::v2::Object{};
  object.set_bucket("projects/_/buckets/test-bucket");
  object.set_name("test-object");
  return object;
}

storage::WritePayload TestPayload(std::size_t n) {
  return storage::WritePayload(std::string(n, 'A'));
}

/// Configures `mock` so every `Write()` and `Flush()` is recorded in
/// `sequencer` (as `"Write" + tag` / `"Flush" + tag`) and counted in `*calls`.
/// A successful `Flush()` advances `*persisted` by the payload size.
void RecordWritesAndFlushes(MockAsyncWriterConnection& mock,
                            AsyncSequencer<bool>& sequencer,
                            std::shared_ptr<std::int64_t> const& persisted,
                            std::shared_ptr<int> const& calls,
                            std::string const& tag) {
  EXPECT_CALL(mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(mock, Write)
      .WillRepeatedly([&sequencer, calls, tag](storage::WritePayload const&) {
        ++*calls;
        return sequencer.PushBack("Write" + tag).then([](auto) {
          return Status{};
        });
      });
  EXPECT_CALL(mock, Flush)
      .WillRepeatedly(
          [&sequencer, persisted, calls, tag](storage::WritePayload const& p) {
            ++*calls;
            auto const size = static_cast<std::int64_t>(p.size());
            return sequencer.PushBack("Flush" + tag)
                .then([persisted, size](auto f) {
                  if (!f.get()) return TransientError();
                  *persisted += size;
                  return Status{};
                });
          });
}

TEST(WriteConnectionBuffered, FinalizeEmpty) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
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

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  auto finalize = connection->Finalize({});
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionBuffered, FinalizedOnConstruction) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly(Return(TestObject()));
  EXPECT_CALL(*mock, Finalize).Times(0);
  EXPECT_CALL(*mock, Flush).Times(0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(
      connection->PersistedState(),
      VariantWith<google::storage::v2::Object>(IsProtoEqual(TestObject())));

  future<Status> flush = connection->Flush({});
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), StatusIs(StatusCode::kCancelled));

  auto finalize = connection->Finalize({});
  EXPECT_TRUE(finalize.is_ready());
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionBuffered, FinalizedOnResume) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  // This Finalize call will fail, triggering a resume.
  EXPECT_CALL(*mock, Finalize).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([](auto) {
      return StatusOr<google::storage::v2::Object>(TransientError());
    });
  });

  MockFactory mock_factory;
  // The resume will succeed and return a new mock that reports the object is
  // already finalized.
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Resume").then([](auto) {
      auto resumed_mock = std::make_unique<MockAsyncWriterConnection>();
      EXPECT_CALL(*resumed_mock, PersistedState)
          .WillRepeatedly(Return(TestObject()));
      return make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
          std::move(resumed_mock)));
    });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto finalize = connection->Finalize({});
  ASSERT_FALSE(finalize.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  // The overall operation should succeed because the resume found the finalized
  // object.
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionBuffered, FinalizeFailsAndResumeFails) {
  AsyncSequencer<bool> sequencer;
  auto resume_error = PermanentError();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Finalize).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([](auto) {
      return StatusOr<google::storage::v2::Object>(TransientError());
    });
  });
  EXPECT_CALL(*mock, Flush).Times(0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Retry").then([&](auto) {
      return StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
          resume_error);
    });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto finalize = connection->Finalize({});
  ASSERT_FALSE(finalize.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Retry");
  next.first.set_value(true);

  // The finalization should fail with the error from the failed resume attempt.
  EXPECT_THAT(finalize.get(), StatusIs(resume_error.code()));
  future<Status> flush = connection->Flush({});
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), Eq(resume_error));
}

TEST(WriteConnectionBuffered, WriteResumes) {
  AsyncSequencer<bool> sequencer;
  auto make_mock =
      [&sequencer]() -> std::unique_ptr<storage::AsyncWriterConnection> {
    auto mock = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
    EXPECT_CALL(*mock, PersistedState)
        .WillRepeatedly(Return(MakePersistedState(0)));
    EXPECT_CALL(*mock, Write).WillRepeatedly([&](auto) {
      return sequencer.PushBack("Write").then([](auto f) {
        if (!f.get()) return TransientError();
        return Status{};
      });
    });
    return mock;
  };

  auto mock = make_mock();
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return make_ready_future(make_status_or(make_mock()));
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  auto write = connection->Write(TestPayload(16));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
}

TEST(WriteConnectionBuffered, WriteBuffers) {
  AsyncSequencer<bool> sequencer;

  auto expected_write_size = [](std::size_t n) {
    return ResultOf(
        "payload size", [](auto payload) { return payload.size(); }, Eq(n));
  };

  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, Write(expected_write_size(8 * 1024))).WillOnce([&](auto) {
    return sequencer.PushBack("Write").then([](auto) { return Status{}; });
  });
  EXPECT_CALL(*mock, Flush(expected_write_size(24 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto) {
          *mock_persisted_size = 32 * 1024;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  // TestOptions() configures the buffered writer to block once 32KiB of data
  // are buffered. First verify we can write without blocking.
  auto w0 = connection->Write(TestPayload(8 * 1024));
  ASSERT_TRUE(w0.is_ready());
  EXPECT_STATUS_OK(w0.get());

  // The first connection->Write() should trigger a Write() request to drain the
  // buffer.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");

  auto w1 = connection->Write(TestPayload(8 * 1024));
  ASSERT_TRUE(w1.is_ready());
  EXPECT_STATUS_OK(w1.get());
  auto w2 = connection->Write(TestPayload(8 * 1024));
  ASSERT_TRUE(w2.is_ready());
  EXPECT_STATUS_OK(w2.get());

  // This blocks as it fills the buffer.
  auto w3 = connection->Write(TestPayload(8 * 1024));
  ASSERT_FALSE(w3.is_ready());

  // Satisfying the first Write() call should trigger a second one.
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  ASSERT_TRUE(w3.is_ready());
  EXPECT_STATUS_OK(w3.get());
}

TEST(WriteConnectionBuffered, WritePartialFlushAndFinalize) {
  AsyncSequencer<bool> sequencer;

  auto expected_write_size = [](std::size_t n) {
    return ResultOf(
        "payload size", [](auto payload) { return payload.size(); }, Eq(n));
  };

  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, Write(expected_write_size(8 * 1024))).WillOnce([&](auto) {
    return sequencer.PushBack("Write").then([](auto) { return Status{}; });
  });
  EXPECT_CALL(*mock, Flush(expected_write_size(24 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto) {
          *mock_persisted_size = 24 * 1024;
          return Status{};
        });
      });
  // The Finalize() call will flush the remaining data.
  EXPECT_CALL(*mock, Flush(expected_write_size(32 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush2").then([mock_persisted_size](auto) {
          *mock_persisted_size = 24 * 1024 + 32 * 1024;
          return Status{};
        });
      });
  EXPECT_CALL(*mock, Finalize(expected_write_size(0))).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([](auto) {
      return make_status_or(TestObject());
    });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  // TestOptions() configures the buffered writer to block once 32KiB of data
  // are buffered. First verify we can write without blocking.
  auto w0 = connection->Write(TestPayload(8 * 1024));
  ASSERT_TRUE(w0.is_ready());
  EXPECT_STATUS_OK(w0.get());

  // The first connection->Write() should trigger a Write() request to drain the
  // buffer.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");

  // Simulate a large write that fills the buffer
  auto w1 = connection->Write(TestPayload(24 * 1024));
  ASSERT_FALSE(w1.is_ready());

  // Satisfying the first Write() call should trigger a second one.
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  // That should free enough data in the buffer to continue writing.
  ASSERT_TRUE(w1.is_ready());
  EXPECT_STATUS_OK(w1.get());

  // Assume there is now a Finalize() call.
  auto finalize = connection->Finalize(TestPayload(32 * 1024));
  EXPECT_FALSE(finalize.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);

  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionBuffered, ReconnectError) {
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, PersistedState)
      .Times(AtLeast(1))
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Write).WillOnce([&](auto) {
    return sequencer.PushBack("Write").then(
        [](auto) { return TransientError(); });
  });
  EXPECT_CALL(*mock, Flush).Times(0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(1).WillOnce([&sequencer] {
    return sequencer.PushBack("Retry").then([](auto) {
      return StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
          TransientError());
    });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto write = connection->Write(TestPayload(8 * 1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(false);

  // At this point `mock_factory()` should have been called.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Retry");
  next.first.set_value(false);

  // Normally the factory implements the retry loop. In this test that is
  // simulated by `mock_factory`. Once the retry loop fails all RPCs fail.
  write = connection->Write(TestPayload(8 * 1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_THAT(write.get(), StatusIs(TransientError().code()));

  future<Status> flush = connection->Flush(TestPayload(8 * 1024));
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), StatusIs(TransientError().code()));

  auto finalize = connection->Finalize(TestPayload(8 * 1024));
  ASSERT_TRUE(finalize.is_ready());
  EXPECT_THAT(finalize.get(), StatusIs(TransientError().code()));
}

TEST(WriteConnectionBuffered, FinalizeSucceedsThenError) {
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Finalize).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([](auto) {
      return make_status_or(TestObject());
    });
  });
  // This background Write will fail, triggering a resume.
  EXPECT_CALL(*mock, Write).WillOnce([&](auto) {
    return sequencer.PushBack("Write").then(
        [](auto) { return TransientError(); });
  });

  MockFactory mock_factory;
  // The resume attempt will fail permanently.
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then(
        [](auto) -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
          return PermanentError();
        });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Successfully finalize.
  auto finalize = connection->Finalize({});
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));

  // The first Write() after finalize.
  auto write1 = connection->Write(TestPayload(1));
  EXPECT_STATUS_OK(write1.get());

  // Now, drive the background operations that lead to the permanent error
  // state.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  // After the background error, any new Write() calls should fail immediately.
  auto write2 = connection->Write(TestPayload(1));
  EXPECT_THAT(write2.get(), StatusIs(PermanentError().code()));
}

TEST(WriteConnectionBuffered, RewindError) {
  AsyncSequencer<bool> sequencer;

  auto expected_write_size = [](std::size_t n) {
    return ResultOf(
        "payload size", [](auto payload) { return payload.size(); }, Eq(n));
  };

  auto mock_persisted_size = std::make_shared<std::int64_t>(32 * 1024);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, Flush(expected_write_size(32 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto) {
          *mock_persisted_size = 16 * 1024;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(),
              VariantWith<std::int64_t>(32 * 1024));

  // TestOptions() configures the buffered writer to block once 32KiB of data
  // are buffered. First verify we can write without blocking.
  auto write = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(write.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  ASSERT_TRUE(write.is_ready());
  auto status = write.get();
  EXPECT_THAT(status, StatusIs(StatusCode::kInternal));
  EXPECT_THAT(
      status.error_info().metadata(),
      IsSupersetOf({Pair("gcloud-cpp.storage.upload_id", "test-upload-id"),
                    Pair("gcloud-cpp.storage.resend_offset", "32768"),
                    Pair("gcloud-cpp.storage.persisted_size", "16384")}));
}

TEST(WriteConnectionBuffered, FastForwardError) {
  AsyncSequencer<bool> sequencer;

  auto expected_write_size = [](std::size_t n) {
    return ResultOf(
        "payload size", [](auto payload) { return payload.size(); }, Eq(n));
  };

  auto mock_persisted_size = std::make_shared<std::int64_t>(32 * 1024);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
  EXPECT_CALL(*mock, Flush(expected_write_size(32 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto) {
          *mock_persisted_size = 128 * 1024;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(),
              VariantWith<std::int64_t>(32 * 1024));

  // TestOptions() configures the buffered writer to block once 32KiB of data
  // are buffered. First verify we can write without blocking.
  auto write = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(write.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  ASSERT_TRUE(write.is_ready());
  auto status = write.get();
  EXPECT_THAT(status, StatusIs(StatusCode::kInternal));
  EXPECT_THAT(
      status.error_info().metadata(),
      IsSupersetOf({Pair("gcloud-cpp.storage.upload_id", "test-upload-id"),
                    Pair("gcloud-cpp.storage.resend_offset", "32768"),
                    Pair("gcloud-cpp.storage.persisted_size", "131072")}));
}

std::unique_ptr<MockAsyncWriterConnection> MakeOffsetMock(
    std::int64_t initial_offset) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(initial_offset)));
  return mock;
}

void ReleaseSteps(AsyncSequencer<bool>& sequencer,
                  std::initializer_list<char const*> steps) {
  for (char const* step : steps) {
    ASSERT_FALSE(sequencer.empty()) << step;
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, step);
    next.first.set_value(true);
  }
}

struct NegativeOffsetCase {
  std::string name;
  std::int64_t initial_offset;
  std::int64_t reported_offset;
};

class WriterConnectionBufferedNegativeOffsetTest
    : public ::testing::TestWithParam<NegativeOffsetCase> {};

TEST_P(WriterConnectionBufferedNegativeOffsetTest,
       RejectsNegativeInitialPersistedSizeOnFlush) {
  NegativeOffsetCase const param = GetParam();
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillOnce(Return(MakePersistedState(param.initial_offset)))
      .WillRepeatedly(Return(MakePersistedState(param.reported_offset)));
  EXPECT_CALL(*mock, Flush).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Flush").then(
        [](future<bool>) { return Status{}; });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

  future<Status> flush = connection->Flush(TestPayload(16));
  ASSERT_FALSE(flush.is_ready());

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");
  next.first.set_value(true);

  ASSERT_TRUE(flush.is_ready());
  Status status = flush.get();
  EXPECT_THAT(status, StatusIs(StatusCode::kInternal, HasSubstr("negative")));
  EXPECT_THAT(status.error_info().metadata(),
              AllOf(IsSupersetOf({Pair("gcloud-cpp.storage.resend_offset",
                                       std::to_string(param.initial_offset)),
                                  Pair("gcloud-cpp.storage.persisted_size",
                                       std::to_string(param.reported_offset))}),
                    Not(Contains(Key("gcloud-cpp.storage.upload_id")))));
}

TEST_P(WriterConnectionBufferedNegativeOffsetTest,
       RejectsNegativeOffsetOnResume) {
  NegativeOffsetCase const param = GetParam();
  AsyncSequencer<bool> sequencer;

  std::unique_ptr<MockAsyncWriterConnection> mock =
      MakeOffsetMock(param.initial_offset);
  EXPECT_CALL(*mock, Flush).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Flush").then(
        [](future<bool>) { return TransientError(); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then([param](future<bool>) {
      auto resumed = std::make_unique<MockAsyncWriterConnection>();
      EXPECT_CALL(*resumed, PersistedState)
          .WillRepeatedly(Return(MakePersistedState(param.reported_offset)));
      return make_status_or(
          std::unique_ptr<storage::AsyncWriterConnection>(std::move(resumed)));
    });
  });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

  future<Status> flush = connection->Flush(TestPayload(16));
  ReleaseSteps(sequencer, {"Flush", "Resume"});

  ASSERT_TRUE(flush.is_ready());
  Status status = flush.get();
  EXPECT_THAT(status, StatusIs(StatusCode::kInternal, HasSubstr("negative")));
  EXPECT_THAT(status.error_info().metadata(),
              AllOf(IsSupersetOf({Pair("gcloud-cpp.storage.resend_offset",
                                       std::to_string(param.initial_offset)),
                                  Pair("gcloud-cpp.storage.persisted_size",
                                       std::to_string(param.reported_offset))}),
                    Not(Contains(Key("gcloud-cpp.storage.upload_id")))));
  EXPECT_THAT(connection->PersistedState(),
              VariantWith<std::int64_t>(param.initial_offset));
}

INSTANTIATE_TEST_SUITE_P(
    NegativeOffsets, WriterConnectionBufferedNegativeOffsetTest,
    ::testing::Values(
        NegativeOffsetCase{"NegativeThenZero", -10, 0},
        NegativeOffsetCase{"Int64MinThenZero",
                           std::numeric_limits<std::int64_t>::min(), 0},
        NegativeOffsetCase{"NegativeThenInt64Max", -1,
                           std::numeric_limits<std::int64_t>::max()},
        NegativeOffsetCase{"ZeroThenNegative", 0, -10}),
    [](::testing::TestParamInfo<NegativeOffsetCase> const& info) {
      return info.param.name;
    });

enum class InvalidResumeTrigger { kFlush, kFinalize, kClose };

struct ResumedInvalidStateCase {
  std::string name;
  bool finalized;
  std::int64_t initial_offset;
  std::int64_t resumed_value;
  InvalidResumeTrigger trigger;
};

class TrackedMock : public MockAsyncWriterConnection {
 public:
  explicit TrackedMock(std::shared_ptr<bool> destroyed)
      : destroyed_(std::move(destroyed)) {}
  ~TrackedMock() override { *destroyed_ = true; }

 private:
  std::shared_ptr<bool> destroyed_;
};

class WriterConnectionBufferedResumedInvalidStateTest
    : public ::testing::TestWithParam<ResumedInvalidStateCase> {};

TEST_P(WriterConnectionBufferedResumedInvalidStateTest,
       PreservesStateOnInvalidResume) {
  ResumedInvalidStateCase const param = GetParam();
  AsyncSequencer<bool> sequencer;

  std::unique_ptr<MockAsyncWriterConnection> mock =
      MakeOffsetMock(param.initial_offset);
  char const* expected_op = "Flush";
  switch (param.trigger) {
    case InvalidResumeTrigger::kFlush:
      EXPECT_CALL(*mock, Flush).WillOnce([&](storage::WritePayload const&) {
        return sequencer.PushBack("Flush").then(
            [](future<bool>) { return TransientError(); });
      });
      break;
    case InvalidResumeTrigger::kFinalize:
      expected_op = "Finalize";
      EXPECT_CALL(*mock, Finalize).WillOnce([&](storage::WritePayload const&) {
        return sequencer.PushBack("Finalize").then([](future<bool>) {
          return StatusOr<google::storage::v2::Object>(TransientError());
        });
      });
      break;
    case InvalidResumeTrigger::kClose:
      expected_op = "Close";
      EXPECT_CALL(*mock, Close).WillOnce([&](storage::WritePayload const&) {
        return sequencer.PushBack("Close").then(
            [](future<bool>) { return TransientError(); });
      });
      break;
  }

  auto resumed_destroyed = std::make_shared<bool>(false);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then([param,
                                              resumed_destroyed](future<bool>) {
      auto resumed = std::make_unique<TrackedMock>(resumed_destroyed);
      if (param.finalized) {
        google::storage::v2::Object object = TestObject();
        object.set_size(param.resumed_value);
        EXPECT_CALL(*resumed, PersistedState).WillRepeatedly(Return(object));
      } else {
        EXPECT_CALL(*resumed, PersistedState)
            .WillRepeatedly(Return(MakePersistedState(param.resumed_value)));
      }
      return make_status_or(
          std::unique_ptr<storage::AsyncWriterConnection>(std::move(resumed)));
    });
  });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

  future<Status> pending;
  switch (param.trigger) {
    case InvalidResumeTrigger::kFlush:
      pending = connection->Flush(TestPayload(16));
      break;
    case InvalidResumeTrigger::kFinalize:
      pending = connection->Finalize(storage::WritePayload{})
                    .then([](future<StatusOr<google::storage::v2::Object>> f) {
                      return f.get().status();
                    });
      break;
    case InvalidResumeTrigger::kClose:
      pending = connection->Close(storage::WritePayload{});
      break;
  }
  bool destroyed_before_callback = false;
  pending = pending.then([&](future<Status> f) {
    destroyed_before_callback = *resumed_destroyed;
    return f.get();
  });
  ReleaseSteps(sequencer, {expected_op, "Resume"});

  ASSERT_TRUE(pending.is_ready());
  EXPECT_TRUE(destroyed_before_callback);
  Status status = pending.get();
  if (param.initial_offset < 0 || param.resumed_value < 0) {
    EXPECT_THAT(status, StatusIs(StatusCode::kInternal, HasSubstr("negative")));
    EXPECT_THAT(status.error_info().metadata(),
                Not(Contains(Key("gcloud-cpp.storage.upload_id"))));
  } else {
    EXPECT_THAT(status, StatusIs(StatusCode::kInternal));
  }
  EXPECT_THAT(status.error_info().metadata(),
              IsSupersetOf({Pair("gcloud-cpp.storage.resend_offset",
                                 std::to_string(param.initial_offset)),
                            Pair("gcloud-cpp.storage.persisted_size",
                                 std::to_string(param.resumed_value))}));
  EXPECT_THAT(connection->PersistedState(),
              VariantWith<std::int64_t>(param.initial_offset));
}

INSTANTIATE_TEST_SUITE_P(
    InvalidResumedStates, WriterConnectionBufferedResumedInvalidStateTest,
    ::testing::Values(
        ResumedInvalidStateCase{"PositiveRewind", false, 16, 8,
                                InvalidResumeTrigger::kFlush},
        ResumedInvalidStateCase{"FastForward", false, 0, 128,
                                InvalidResumeTrigger::kFlush},
        ResumedInvalidStateCase{"FinalizeFastForward", false, 0, 128,
                                InvalidResumeTrigger::kFinalize},
        ResumedInvalidStateCase{"CloseFastForward", false, 0, 128,
                                InvalidResumeTrigger::kClose},
        ResumedInvalidStateCase{"FinalizeFinalizedFastForward", true, 0, 128,
                                InvalidResumeTrigger::kFinalize},
        ResumedInvalidStateCase{"CloseFinalizedFastForward", true, 0, 128,
                                InvalidResumeTrigger::kClose},
        ResumedInvalidStateCase{"FinalizedObjectMinusOne", true, 0, -1,
                                InvalidResumeTrigger::kFlush},
        ResumedInvalidStateCase{"NegativeOffsetFinalizedZero", true, -10, 0,
                                InvalidResumeTrigger::kFlush}),
    [](::testing::TestParamInfo<ResumedInvalidStateCase> const& info) {
      return info.param.name;
    });

TEST(WriteConnectionBuffered, RejectsFastForwardPastSubmittedWithQueuedWrite) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Flush).WillOnce([&](storage::WritePayload const& p) {
    EXPECT_EQ(p.size(), 16U);
    return sequencer.PushBack("Flush").then([persisted](future<bool>) {
      *persisted = 17;
      return Status{};
    });
  });
  EXPECT_CALL(*mock, Write).Times(0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

  future<Status> flush = connection->Flush(TestPayload(16));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");
  // Queue unsent bytes while the first flush is in flight.
  future<Status> queued = connection->Write(TestPayload(16));
  EXPECT_TRUE(queued.is_ready());
  EXPECT_STATUS_OK(queued.get());
  next.first.set_value(true);

  ASSERT_TRUE(flush.is_ready());
  Status status = flush.get();
  EXPECT_THAT(status, StatusIs(StatusCode::kInternal, HasSubstr("too high")));
  EXPECT_THAT(status.error_info().metadata(),
              IsSupersetOf({Pair("gcloud-cpp.storage.resend_offset", "0"),
                            Pair("gcloud-cpp.storage.persisted_size", "17")}));
}

TEST(WriteConnectionBuffered, RejectsOffsetOverflowAtInt64Max) {
  static constexpr std::int64_t kMaxOffset =
      (std::numeric_limits<std::int64_t>::max)();
  auto make_at_limit_mock = [](AsyncSequencer<bool>& sequencer) {
    auto persisted = std::make_shared<std::int64_t>(kMaxOffset - 2);
    auto mock = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
    EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
      return MakePersistedState(*persisted);
    });
    EXPECT_CALL(*mock, Flush)
        .WillOnce([&sequencer, persisted](storage::WritePayload const& p) {
          EXPECT_EQ(p.size(), 2U);
          return sequencer.PushBack("Flush").then([persisted](future<bool>) {
            *persisted = kMaxOffset;
            return Status{};
          });
        });
    return mock;
  };
  auto expect_overflow = [](Status const& status, std::int64_t resend_offset,
                            std::size_t buffered_size,
                            std::size_t payload_size) {
    EXPECT_THAT(status,
                StatusIs(StatusCode::kOutOfRange, HasSubstr("overflow")));
    EXPECT_THAT(status.error_info().metadata(),
                IsSupersetOf({Pair("gcloud-cpp.storage.resend_offset",
                                   std::to_string(resend_offset)),
                              Pair("gcloud-cpp.storage.buffered_size",
                                   std::to_string(buffered_size)),
                              Pair("gcloud-cpp.storage.payload_size",
                                   std::to_string(payload_size))}));
  };

  {
    AsyncSequencer<bool> sequencer;
    MockFactory mock_factory;
    EXPECT_CALL(mock_factory, Call).Times(0);
    std::unique_ptr<storage::AsyncWriterConnection> connection =
        MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                     make_at_limit_mock(sequencer),
                                     TestOptions());
    future<Status> first = connection->Flush(TestPayload(2));
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Flush");
    future<Status> write = connection->Write(TestPayload(1));
    ASSERT_TRUE(write.is_ready());
    expect_overflow(write.get(), kMaxOffset - 2, 2, 1);
    future<Status> flush = connection->Flush(TestPayload(1));
    ASSERT_TRUE(flush.is_ready());
    expect_overflow(flush.get(), kMaxOffset - 2, 2, 1);
    next.first.set_value(true);
    ASSERT_TRUE(first.is_ready());
    EXPECT_STATUS_OK(first.get());
    future<Status> at_max = connection->Flush(TestPayload(1));
    ASSERT_TRUE(at_max.is_ready());
    expect_overflow(at_max.get(), kMaxOffset, 0, 1);
  }
  {
    AsyncSequencer<bool> sequencer;
    MockFactory mock_factory;
    EXPECT_CALL(mock_factory, Call).Times(0);
    std::unique_ptr<MockAsyncWriterConnection> mock =
        make_at_limit_mock(sequencer);
    google::storage::v2::Object expected = TestObject();
    expected.set_size(kMaxOffset);
    EXPECT_CALL(*mock, Finalize)
        .WillOnce([&sequencer, expected](storage::WritePayload const& p) {
          EXPECT_TRUE(p.empty());
          return sequencer.PushBack("Finalize").then([expected](future<bool>) {
            return make_status_or(expected);
          });
        });
    std::unique_ptr<storage::AsyncWriterConnection> connection =
        MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                     std::move(mock), TestOptions());
    future<Status> first = connection->Flush(TestPayload(2));
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Flush");
    future<StatusOr<google::storage::v2::Object>> finalize =
        connection->Finalize(TestPayload(1));
    ASSERT_TRUE(finalize.is_ready());
    expect_overflow(finalize.get().status(), kMaxOffset - 2, 2, 1);
    next.first.set_value(true);
    ASSERT_TRUE(first.is_ready());
    EXPECT_STATUS_OK(first.get());
    future<StatusOr<google::storage::v2::Object>> ok_finalize =
        connection->Finalize({});
    ReleaseSteps(sequencer, {"Finalize"});
    ASSERT_TRUE(ok_finalize.is_ready());
    EXPECT_THAT(ok_finalize.get(), IsOkAndHolds(IsProtoEqual(expected)));
  }
  {
    AsyncSequencer<bool> sequencer;
    MockFactory mock_factory;
    EXPECT_CALL(mock_factory, Call).Times(0);
    std::unique_ptr<MockAsyncWriterConnection> mock =
        make_at_limit_mock(sequencer);
    EXPECT_CALL(*mock, Close)
        .WillOnce([&sequencer](storage::WritePayload const& p) {
          EXPECT_TRUE(p.empty());
          return sequencer.PushBack("Close").then(
              [](future<bool>) { return Status{}; });
        });
    std::unique_ptr<storage::AsyncWriterConnection> connection =
        MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                     std::move(mock), TestOptions());
    future<Status> first = connection->Flush(TestPayload(2));
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Flush");
    future<Status> close = connection->Close(TestPayload(1));
    ASSERT_TRUE(close.is_ready());
    expect_overflow(close.get(), kMaxOffset - 2, 2, 1);
    next.first.set_value(true);
    ASSERT_TRUE(first.is_ready());
    EXPECT_STATUS_OK(first.get());
    future<Status> ok_close = connection->Close({});
    ReleaseSteps(sequencer, {"Close"});
    ASSERT_TRUE(ok_close.is_ready());
    EXPECT_STATUS_OK(ok_close.get());
  }
}

TEST(WriteConnectionBuffered, AllowsEmptyFinalizeAtInt64Max) {
  AsyncSequencer<bool> sequencer;
  static constexpr std::int64_t kMaxOffset =
      (std::numeric_limits<std::int64_t>::max)();
  google::storage::v2::Object expected = TestObject();
  expected.set_size(kMaxOffset);
  std::unique_ptr<MockAsyncWriterConnection> mock = MakeOffsetMock(kMaxOffset);
  EXPECT_CALL(*mock, Finalize).WillOnce([&](storage::WritePayload const& p) {
    EXPECT_TRUE(p.empty());
    return sequencer.PushBack("Finalize").then([expected](future<bool>) {
      return make_status_or(expected);
    });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());
  future<StatusOr<google::storage::v2::Object>> finalize =
      connection->Finalize({});
  ReleaseSteps(sequencer, {"Finalize"});
  ASSERT_TRUE(finalize.is_ready());
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(expected)));
}

TEST(WriteConnectionBuffered, StoredWriteErrorPrecedesOffsetOverflow) {
  static constexpr std::int64_t kMaxOffset =
      (std::numeric_limits<std::int64_t>::max)();
  auto make_writer = [](AsyncSequencer<bool>& sequencer,
                        MockFactory& mock_factory) {
    std::unique_ptr<MockAsyncWriterConnection> mock =
        MakeOffsetMock(kMaxOffset - 1);
    EXPECT_CALL(*mock, Flush).Times(0);
    EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const& p) {
      EXPECT_EQ(p.size(), 1U);
      return sequencer.PushBack("Write").then(
          [](future<bool>) { return PermanentError(); });
    });
    EXPECT_CALL(mock_factory, Call).Times(0);
    return MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                        std::move(mock), TestOptions());
  };

  {
    AsyncSequencer<bool> sequencer;
    MockFactory mock_factory;
    std::unique_ptr<storage::AsyncWriterConnection> connection =
        make_writer(sequencer, mock_factory);
    future<Status> write = connection->Write(TestPayload(1));
    ASSERT_TRUE(write.is_ready());
    EXPECT_STATUS_OK(write.get());
    ReleaseSteps(sequencer, {"Write"});

    future<Status> write2 = connection->Write(TestPayload(1));
    ASSERT_TRUE(write2.is_ready());
    EXPECT_THAT(write2.get(), Eq(PermanentError()));
    future<Status> flush = connection->Flush(TestPayload(1));
    ASSERT_TRUE(flush.is_ready());
    EXPECT_THAT(flush.get(), Eq(PermanentError()));
    future<StatusOr<google::storage::v2::Object>> finalize =
        connection->Finalize(TestPayload(1));
    ASSERT_TRUE(finalize.is_ready());
    EXPECT_THAT(finalize.get().status(), Eq(PermanentError()));
    future<StatusOr<google::storage::v2::Object>> finalize2 =
        connection->Finalize({});
    ASSERT_TRUE(finalize2.is_ready());
    EXPECT_THAT(finalize2.get(), StatusIs(StatusCode::kFailedPrecondition));
    future<Status> close_after_finalize = connection->Close({});
    ASSERT_TRUE(close_after_finalize.is_ready());
    EXPECT_THAT(close_after_finalize.get(),
                StatusIs(StatusCode::kFailedPrecondition));
  }
  {
    AsyncSequencer<bool> sequencer;
    MockFactory mock_factory;
    std::unique_ptr<storage::AsyncWriterConnection> connection =
        make_writer(sequencer, mock_factory);
    future<Status> write = connection->Write(TestPayload(1));
    ASSERT_TRUE(write.is_ready());
    EXPECT_STATUS_OK(write.get());
    ReleaseSteps(sequencer, {"Write"});

    future<Status> close = connection->Close(TestPayload(1));
    ASSERT_TRUE(close.is_ready());
    EXPECT_THAT(close.get(), Eq(PermanentError()));
    future<Status> close2 = connection->Close({});
    ASSERT_TRUE(close2.is_ready());
    EXPECT_THAT(close2.get(), StatusIs(StatusCode::kFailedPrecondition));
    future<StatusOr<google::storage::v2::Object>> finalize_after_close =
        connection->Finalize({});
    ASSERT_TRUE(finalize_after_close.is_ready());
    EXPECT_THAT(finalize_after_close.get(),
                StatusIs(StatusCode::kFailedPrecondition));
  }
}

TEST(WriteConnectionBuffered,
     EmptyCloseAtPositiveOffsetReturnsOriginalErrorOnNonFinalizedResume) {
  AsyncSequencer<bool> sequencer;
  std::unique_ptr<MockAsyncWriterConnection> mock = MakeOffsetMock(16);
  EXPECT_CALL(*mock, Close).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Close").then(
        [](future<bool>) { return TransientError(); });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then([](future<bool>) {
      return make_status_or(
          std::unique_ptr<storage::AsyncWriterConnection>(MakeOffsetMock(16)));
    });
  });
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());
  future<Status> close = connection->Close({});
  ReleaseSteps(sequencer, {"Close", "Resume"});
  ASSERT_TRUE(close.is_ready());
  EXPECT_THAT(close.get(), Eq(TransientError()));
}

TEST(WriteConnectionBuffered, ResumesPartialBelowWatermarkWrite) {
  AsyncSequencer<bool> sequencer;
  std::unique_ptr<MockAsyncWriterConnection> mock = MakeOffsetMock(0);
  EXPECT_CALL(*mock, Flush).Times(0);
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const& p) {
    EXPECT_EQ(p.size(), 2048U);
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then([&](future<bool>) {
      std::unique_ptr<MockAsyncWriterConnection> resumed = MakeOffsetMock(1024);
      EXPECT_CALL(*resumed, Flush).Times(0);
      EXPECT_CALL(*resumed, Write)
          .WillOnce([&](storage::WritePayload const& p) {
            std::string actual;
            for (std::string_view chunk : p.payload()) actual.append(chunk);
            EXPECT_EQ(actual, std::string(1024, 'B'));
            return sequencer.PushBack("ResumedWrite").then([](future<bool>) {
              return Status{};
            });
          });
      return make_status_or(
          std::unique_ptr<storage::AsyncWriterConnection>(std::move(resumed)));
    });
  });
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());
  future<Status> write = connection->Write(
      storage::WritePayload(std::string(1024, 'A') + std::string(1024, 'B')));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());
  ReleaseSteps(sequencer, {"Write", "Resume", "ResumedWrite"});
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(1024));
}

TEST(WriteConnectionBuffered,
     RejectsFinalizedResumePastSubmittedWithQueuedFlush) {
  AsyncSequencer<bool> sequencer;
  std::unique_ptr<MockAsyncWriterConnection> mock = MakeOffsetMock(0);
  EXPECT_CALL(*mock, Flush).WillOnce([&](storage::WritePayload const& p) {
    EXPECT_EQ(p.size(), 16U);
    return sequencer.PushBack("Flush").then(
        [](future<bool>) { return TransientError(); });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then([](future<bool>) {
      auto resumed = std::make_unique<MockAsyncWriterConnection>();
      google::storage::v2::Object object = TestObject();
      object.set_size(32);
      EXPECT_CALL(*resumed, PersistedState).WillRepeatedly(Return(object));
      return make_status_or(
          std::unique_ptr<storage::AsyncWriterConnection>(std::move(resumed)));
    });
  });
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());
  future<Status> first = connection->Flush(TestPayload(16));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");
  future<Status> second = connection->Flush(TestPayload(16));
  ASSERT_FALSE(second.is_ready());
  next.first.set_value(true);
  ReleaseSteps(sequencer, {"Resume"});
  ASSERT_TRUE(first.is_ready());
  ASSERT_TRUE(second.is_ready());
  Status status1 = first.get();
  Status status2 = second.get();
  EXPECT_THAT(status1, StatusIs(StatusCode::kInternal, HasSubstr("too high")));
  EXPECT_THAT(status2, StatusIs(StatusCode::kInternal, HasSubstr("too high")));
  EXPECT_THAT(
      status1.error_info().metadata(),
      IsSupersetOf({Pair("gcloud-cpp.storage.upload_id", "test-upload-id"),
                    Pair("gcloud-cpp.storage.resend_offset", "0"),
                    Pair("gcloud-cpp.storage.persisted_size", "32")}));
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));
}

TEST(WriteConnectionBuffered,
     RejectsResumeIntoUnsentChunkAfterFirstChunkFailure) {
  static auto constexpr kMaxChunk = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  AsyncSequencer<bool> sequencer;
  std::unique_ptr<MockAsyncWriterConnection> mock = MakeOffsetMock(0);
  EXPECT_CALL(*mock, Write).WillOnce([&](storage::WritePayload const& p) {
    EXPECT_EQ(p.size(), kMaxChunk);
    return sequencer.PushBack("Write").then(
        [](future<bool>) { return TransientError(); });
  });
  EXPECT_CALL(*mock, Flush).Times(0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then([](future<bool>) {
      return make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
          MakeOffsetMock(static_cast<std::int64_t>(kMaxChunk) + 1)));
    });
  });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());
  future<Status> flush = connection->Flush(TestPayload(kMaxChunk + 16));
  ReleaseSteps(sequencer, {"Write", "Resume"});

  ASSERT_TRUE(flush.is_ready());
  Status status = flush.get();
  EXPECT_THAT(status, StatusIs(StatusCode::kInternal, HasSubstr("too high")));
  EXPECT_THAT(
      status.error_info().metadata(),
      IsSupersetOf({Pair("gcloud-cpp.storage.resend_offset", std::string("0")),
                    Pair("gcloud-cpp.storage.persisted_size",
                         std::to_string(kMaxChunk + 1))}));
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));
}

TEST(WriteConnectionBuffered, MultiChunkFlushCompletesWithoutWaitingForExtra) {
  static auto constexpr kMaxChunk = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), kMaxChunk);
        return sequencer.PushBack("Write1").then(
            [](future<bool>) { return Status{}; });
      })
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), 1U);
        return sequencer.PushBack("WriteExtra").then([](future<bool>) {
          return Status{};
        });
      });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), 16U);
        return sequencer.PushBack("Flush0").then([persisted](future<bool>) {
          *persisted = 16;
          return Status{};
        });
      })
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), kMaxChunk);
        return sequencer.PushBack("Flush2").then([persisted](future<bool>) {
          *persisted = 16 + static_cast<std::int64_t>(2 * kMaxChunk);
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

  future<Status> init = connection->Flush(TestPayload(16));
  future<Status> flush = connection->Flush(TestPayload(2 * kMaxChunk));
  future<Status> extra = connection->Write(TestPayload(1));
  ASSERT_FALSE(init.is_ready());
  ASSERT_FALSE(flush.is_ready());
  ReleaseSteps(sequencer, {"Flush0"});
  ASSERT_TRUE(init.is_ready());
  EXPECT_STATUS_OK(init.get());
  ReleaseSteps(sequencer, {"Write1"});
  ASSERT_FALSE(flush.is_ready());
  ReleaseSteps(sequencer, {"Flush2"});

  ASSERT_TRUE(flush.is_ready());
  EXPECT_STATUS_OK(flush.get());
  ASSERT_TRUE(extra.is_ready());
  EXPECT_STATUS_OK(extra.get());
  ReleaseSteps(sequencer, {"WriteExtra"});
  EXPECT_THAT(
      connection->PersistedState(),
      VariantWith<std::int64_t>(16 + static_cast<std::int64_t>(2 * kMaxChunk)));
}

TEST(WriteConnectionBuffered, LwmFlushDoesNotStarveUnderSustainedWrites) {
  static auto constexpr kMaxChunk = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([persisted] {
    return MakePersistedState(*persisted);
  });
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), kMaxChunk);
        return sequencer.PushBack("Write1").then(
            [](future<bool>) { return Status{}; });
      })
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), kMaxChunk);
        return sequencer.PushBack("Write3").then(
            [](future<bool>) { return Status{}; });
      })
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), 1U);
        return sequencer.PushBack("WriteExtra").then([](future<bool>) {
          return Status{};
        });
      });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), 16U);
        return sequencer.PushBack("Flush0").then([persisted](future<bool>) {
          *persisted = 16;
          return Status{};
        });
      })
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), kMaxChunk);
        return sequencer.PushBack("Flush2").then([persisted](future<bool>) {
          *persisted = 16 + static_cast<std::int64_t>(2 * kMaxChunk);
          return Status{};
        });
      })
      .WillOnce([&](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), kMaxChunk);
        return sequencer.PushBack("Flush4").then([persisted](future<bool>) {
          *persisted = 16 + static_cast<std::int64_t>(4 * kMaxChunk);
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

  future<Status> init = connection->Flush(TestPayload(16));
  ReleaseSteps(sequencer, {"Flush0"});
  ASSERT_TRUE(init.is_ready());
  EXPECT_STATUS_OK(init.get());

  future<Status> w1 = connection->Write(TestPayload(2 * kMaxChunk));
  future<Status> w2 = connection->Write(TestPayload(2 * kMaxChunk));
  ASSERT_FALSE(w1.is_ready());
  ASSERT_FALSE(w2.is_ready());
  ReleaseSteps(sequencer, {"Write1", "Flush2"});
  future<Status> w3 = connection->Write(TestPayload(1));
  ASSERT_FALSE(w3.is_ready());
  ReleaseSteps(sequencer, {"Write3", "Flush4"});

  ASSERT_TRUE(w1.is_ready());
  EXPECT_STATUS_OK(w1.get());
  ASSERT_TRUE(w2.is_ready());
  EXPECT_STATUS_OK(w2.get());
  ASSERT_TRUE(w3.is_ready());
  EXPECT_STATUS_OK(w3.get());
  ReleaseSteps(sequencer, {"WriteExtra"});
  EXPECT_THAT(
      connection->PersistedState(),
      VariantWith<std::int64_t>(16 + static_cast<std::int64_t>(4 * kMaxChunk)));
}

std::unique_ptr<MockAsyncWriterConnection> MakeTwoChunkFailingMock(
    AsyncSequencer<bool>& sequencer, std::size_t max_chunk) {
  std::unique_ptr<MockAsyncWriterConnection> mock = MakeOffsetMock(0);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&, max_chunk](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), max_chunk);
        return sequencer.PushBack("Write1").then(
            [](future<bool>) { return Status{}; });
      });
  EXPECT_CALL(*mock, Flush)
      .WillOnce([&, max_chunk](storage::WritePayload const& p) {
        EXPECT_EQ(p.size(), max_chunk);
        return sequencer.PushBack("Flush1").then(
            [](future<bool>) { return TransientError(); });
      });
  return mock;
}

TEST(WriteConnectionBuffered, LwmFlushResumeUpdatesTarget) {
  static auto constexpr kMaxChunk = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  AsyncSequencer<bool> sequencer;
  std::unique_ptr<MockAsyncWriterConnection> mock =
      MakeTwoChunkFailingMock(sequencer, kMaxChunk);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&] {
        return sequencer.PushBack("Resume1").then([&](future<bool>) {
          std::unique_ptr<MockAsyncWriterConnection> r =
              MakeOffsetMock(static_cast<std::int64_t>(kMaxChunk));
          EXPECT_CALL(*r, Write).Times(0);
          EXPECT_CALL(*r, Flush).WillOnce([&](storage::WritePayload const& p) {
            EXPECT_EQ(p.size(), kMaxChunk);
            return sequencer.PushBack("Flush2").then(
                [](future<bool>) { return TransientError(); });
          });
          return make_status_or(
              std::unique_ptr<storage::AsyncWriterConnection>(std::move(r)));
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Resume2").then([&](future<bool>) {
          auto persisted = std::make_shared<std::int64_t>(
              static_cast<std::int64_t>(2 * kMaxChunk));
          auto r = std::make_unique<MockAsyncWriterConnection>();
          EXPECT_CALL(*r, UploadId).WillRepeatedly(Return("test-upload-id"));
          EXPECT_CALL(*r, PersistedState).WillRepeatedly([persisted] {
            return MakePersistedState(*persisted);
          });
          EXPECT_CALL(*r, Write).WillOnce([&](storage::WritePayload const& p) {
            EXPECT_EQ(p.size(), kMaxChunk);
            return sequencer.PushBack("Write3").then(
                [](future<bool>) { return Status{}; });
          });
          EXPECT_CALL(*r, Flush)
              .WillOnce([&, persisted](storage::WritePayload const& p) {
                EXPECT_EQ(p.size(), kMaxChunk);
                return sequencer.PushBack("Flush4").then(
                    [persisted](future<bool>) {
                      *persisted = static_cast<std::int64_t>(4 * kMaxChunk);
                      return Status{};
                    });
              });
          return make_status_or(
              std::unique_ptr<storage::AsyncWriterConnection>(std::move(r)));
        });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());
  future<Status> w1 = connection->Write(TestPayload(2 * kMaxChunk));
  future<Status> w2 = connection->Write(TestPayload(2 * kMaxChunk));
  ReleaseSteps(sequencer, {"Write1", "Flush1", "Resume1", "Flush2", "Resume2",
                           "Write3", "Flush4"});
  ASSERT_TRUE(w1.is_ready());
  EXPECT_STATUS_OK(w1.get());
  ASSERT_TRUE(w2.is_ready());
  EXPECT_STATUS_OK(w2.get());
  EXPECT_THAT(
      connection->PersistedState(),
      VariantWith<std::int64_t>(static_cast<std::int64_t>(4 * kMaxChunk)));
}

TEST(WriteConnectionBuffered, RejectsLiveFlushFastForwardAfterReplay) {
  static auto constexpr kMaxChunk = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  static std::size_t constexpr kHalfChunk = kMaxChunk / 2;
  AsyncSequencer<bool> sequencer;
  std::unique_ptr<MockAsyncWriterConnection> mock =
      MakeTwoChunkFailingMock(sequencer, kMaxChunk);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then([&](future<bool>) {
      auto persisted =
          std::make_shared<std::int64_t>(static_cast<std::int64_t>(kHalfChunk));
      auto resumed = std::make_unique<MockAsyncWriterConnection>();
      EXPECT_CALL(*resumed, UploadId).WillRepeatedly(Return("test-upload-id"));
      EXPECT_CALL(*resumed, PersistedState).WillRepeatedly([persisted] {
        return MakePersistedState(*persisted);
      });
      EXPECT_CALL(*resumed, Write).Times(0);
      EXPECT_CALL(*resumed, Flush)
          .WillOnce([&, persisted](storage::WritePayload const& p) {
            EXPECT_EQ(p.size(), kMaxChunk);
            return sequencer.PushBack("Flush2").then([persisted](future<bool>) {
              *persisted = static_cast<std::int64_t>(2 * kMaxChunk);
              return Status{};
            });
          });
      return make_status_or(
          std::unique_ptr<storage::AsyncWriterConnection>(std::move(resumed)));
    });
  });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());
  future<Status> first = connection->Flush(TestPayload(kMaxChunk + kHalfChunk));
  future<Status> second = connection->Flush(TestPayload(kHalfChunk));
  ReleaseSteps(sequencer, {"Write1", "Flush1", "Resume", "Flush2"});

  ASSERT_TRUE(first.is_ready());
  ASSERT_TRUE(second.is_ready());
  Status status = first.get();
  EXPECT_THAT(status, StatusIs(StatusCode::kInternal, HasSubstr("too high")));
  EXPECT_THAT(second.get(),
              StatusIs(StatusCode::kInternal, HasSubstr("too high")));
  EXPECT_THAT(status.error_info().metadata(),
              IsSupersetOf({Pair("gcloud-cpp.storage.resend_offset",
                                 std::to_string(kHalfChunk)),
                            Pair("gcloud-cpp.storage.persisted_size",
                                 std::to_string(2 * kMaxChunk))}));
}

TEST(WriteConnectionBuffered, SecondResumeKeepsMaxSubmittedOffset) {
  static auto constexpr kMaxChunk = static_cast<std::size_t>(
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
  static std::size_t constexpr kHalfChunk = kMaxChunk / 2;
  AsyncSequencer<bool> sequencer;
  std::unique_ptr<MockAsyncWriterConnection> mock =
      MakeTwoChunkFailingMock(sequencer, kMaxChunk);

  auto make_resumed = [&](std::int64_t offset, std::size_t expected_flush,
                          char const* flush_step, Status flush_status) {
    std::unique_ptr<MockAsyncWriterConnection> resumed = MakeOffsetMock(offset);
    EXPECT_CALL(*resumed, Write).Times(0);
    EXPECT_CALL(*resumed, Flush)
        .WillOnce([&, expected_flush, flush_step, s = std::move(flush_status)](
                      storage::WritePayload const& p) {
          EXPECT_EQ(p.size(), expected_flush);
          return sequencer.PushBack(flush_step).then([s](future<bool>) {
            return s;
          });
        });
    return make_status_or(
        std::unique_ptr<storage::AsyncWriterConnection>(std::move(resumed)));
  };

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&] {
        return sequencer.PushBack("Resume1").then([&](future<bool>) {
          return make_resumed(static_cast<std::int64_t>(kHalfChunk), kMaxChunk,
                              "Flush2", TransientError());
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Resume2").then([&](future<bool>) {
          return make_resumed(static_cast<std::int64_t>(2 * kMaxChunk), 0U,
                              "Flush3", Status{});
        });
      });

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());
  future<Status> first = connection->Flush(TestPayload(kMaxChunk + kHalfChunk));
  future<Status> second = connection->Flush(TestPayload(kHalfChunk));
  ReleaseSteps(sequencer,
               {"Write1", "Flush1", "Resume1", "Flush2", "Resume2", "Flush3"});

  ASSERT_TRUE(first.is_ready());
  EXPECT_STATUS_OK(first.get());
  ASSERT_TRUE(second.is_ready());
  EXPECT_STATUS_OK(second.get());
  EXPECT_THAT(
      connection->PersistedState(),
      VariantWith<std::int64_t>(static_cast<std::int64_t>(2 * kMaxChunk)));
}

TEST(WriteConnectionBuffered, Cancel) {
  AsyncSequencer<bool> sequencer;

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

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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

TEST(WriteConnectionBuffered, Flush) {
  AsyncSequencer<bool> sequencer;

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
  EXPECT_CALL(*mock, Flush(expected_write_size(8 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto) {
          *mock_persisted_size = 8 * 1024;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto w0 = connection->Flush(TestPayload(8 * 1024));
  ASSERT_FALSE(w0.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  EXPECT_STATUS_OK(w0.get());
}

TEST(WriteConnectionBuffered, FlushWithEmptyPayload) {
  AsyncSequencer<bool> sequencer;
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
  // This flush is for the empty payload.
  EXPECT_CALL(*mock, Flush(expected_write_size(0)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush").then([mock_persisted_size](auto) {
          // *mock_persisted_size = 0; // Empty payload, so it's 0, which is the
          // current value
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  auto f = connection->Flush({});
  ASSERT_FALSE(f.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);
  EXPECT_STATUS_OK(f.get());
}

TEST(WriteConnectionBuffered, ErrorFailsPendingFlushes) {
  AsyncSequencer<bool> sequencer;
  auto flush_error = TransientError();
  auto resume_error = Status(StatusCode::kAborted, "resume loop failed");

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then([&](auto) { return flush_error; });
  });

  MockFactory mock_factory;
  // The implementation calls Resume on a permanent error.
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Resume").then(
        [&](auto) -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
          return resume_error;
        });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // These flushes are issued without waiting and will be queued.
  auto f1 = connection->Flush(TestPayload(1));
  auto f2 = connection->Flush(TestPayload(1));
  ASSERT_FALSE(f1.is_ready());
  ASSERT_FALSE(f2.is_ready());

  // Let the flush complete with a permanent error.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);

  // This triggers the resume attempt.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  EXPECT_THAT(f1.get(), StatusIs(resume_error.code()));
  EXPECT_THAT(f2.get(), StatusIs(resume_error.code()));
}

TEST(WriteConnectionBuffered, FlushResumesAndDoesNotCompletePrematurely) {
  AsyncSequencer<bool> sequencer;

  auto expected_write_size = [](std::size_t n) {
    return ResultOf(
        "payload size", [](auto payload) { return payload.size(); }, Eq(n));
  };

  auto mock1 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock1, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock1, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  // The first flush fails, triggering resume.
  EXPECT_CALL(*mock1, Flush(expected_write_size(8 * 1024))).WillOnce([&](auto) {
    return sequencer.PushBack("Flush1").then(
        [](auto) { return Status(StatusCode::kUnavailable, "try again"); });
  });

  auto mock2 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock2, UploadId).WillRepeatedly(Return("test-upload-id"));
  // OnResume will query persisted state. We return 0, meaning the data was
  // lost.
  auto mock2_persisted_size = std::make_shared<std::int64_t>(0);
  EXPECT_CALL(*mock2, PersistedState).WillRepeatedly([mock2_persisted_size] {
    return MakePersistedState(*mock2_persisted_size);
  });
  // The resumed connection should receive the Flush call again.
  EXPECT_CALL(*mock2, Flush(expected_write_size(8 * 1024)))
      .WillOnce([&, mock2_persisted_size](auto) {
        return sequencer.PushBack("Flush2").then([mock2_persisted_size](auto) {
          *mock2_persisted_size = 8 * 1024;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Resume").then([&](auto) {
      return make_status_or(
          std::unique_ptr<storage::AsyncWriterConnection>(std::move(mock2)));
    });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock1), TestOptions());

  auto f = connection->Flush(TestPayload(8 * 1024));
  ASSERT_FALSE(f.is_ready());

  // Let the first flush fail.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(true);

  // Trigger resume.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  // The flush promise must not be ready yet, because the data has not been
  // flushed on the new connection.
  ASSERT_FALSE(f.is_ready());

  // Let the second flush succeed.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush2");
  next.first.set_value(true);

  // Now the flush promise should be completed.
  ASSERT_TRUE(f.is_ready());
  EXPECT_STATUS_OK(f.get());
}

// Verifies that multiple queued Flush() operations track their
// respective cumulative byte offsets and that each flush future is satisfied
// only when the server's persisted_size reaches or exceeds its target offset.
TEST(WriteConnectionBuffered, InterleavedMultiFlush) {
  AsyncSequencer<bool> sequencer;

  auto expected_write_size = [](std::size_t n) {
    return ResultOf(
        "payload size", [](auto payload) { return payload.size(); }, Eq(n));
  };

  auto mock_persisted_size = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });

  // Expect two 32 KiB flushes in sequence.
  EXPECT_CALL(*mock, Flush(expected_write_size(32 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush1").then([mock_persisted_size](auto) {
          *mock_persisted_size = 32 * 1024;
          return Status{};
        });
      })
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush2").then([mock_persisted_size](auto) {
          *mock_persisted_size = 64 * 1024;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Issue first Flush() of 32 KiB.
  auto f1 = connection->Flush(TestPayload(32 * 1024));
  ASSERT_FALSE(f1.is_ready());

  // Issue second Flush() of 32 KiB while the first is still in-flight.
  auto f2 = connection->Flush(TestPayload(32 * 1024));
  ASSERT_FALSE(f2.is_ready());

  // Complete the first flush on the mock (persisted_size reaches 32 KiB).
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(true);

  // f1 must be satisfied with OK, while f2 must remain pending because its
  // target offset (64 KiB) has not yet been reached.
  ASSERT_TRUE(f1.is_ready());
  EXPECT_STATUS_OK(f1.get());
  ASSERT_FALSE(f2.is_ready());

  // Complete the second flush on the mock (persisted_size reaches 64 KiB).
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush2");
  next.first.set_value(true);

  // Now f2 must also be satisfied with OK.
  ASSERT_TRUE(f2.is_ready());
  EXPECT_STATUS_OK(f2.get());
}

TEST(WriteConnectionBuffered, FinalizeWhileFlushing) {
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));

  // An explicit 0-byte flush triggers a `Flush` on the underlying connection.
  EXPECT_CALL(*mock, Flush).WillOnce([&](auto payload) {
    EXPECT_TRUE(payload.empty());
    return sequencer.PushBack("Flush").then([](auto) { return Status{}; });
  });
  // Finalize should only be dispatched after Flush has completed.
  EXPECT_CALL(*mock, Finalize).WillOnce([&](auto payload) {
    EXPECT_TRUE(payload.empty());
    return sequencer.PushBack("Finalize").then([](auto) {
      return make_status_or(TestObject());
    });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Trigger an explicit `Flush` with no data.
  auto flush = connection->Flush(storage::WritePayload{});
  ASSERT_FALSE(flush.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");

  // While `Flush` is in-flight, call `Finalize`.
  // Because the `writing_` flag remains true during `FlushStep`, `Finalize`
  // must be queued and must not call `mock->Finalize` concurrently.
  auto finalize = connection->Finalize(storage::WritePayload{});
  ASSERT_FALSE(finalize.is_ready());

  // Complete the `Flush` step.
  next.first.set_value(true);

  // `Flush` promise is satisfied.
  ASSERT_TRUE(flush.is_ready());
  EXPECT_STATUS_OK(flush.get());

  // Only now should `Finalize` be dispatched to the underlying connection.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);

  ASSERT_TRUE(finalize.is_ready());
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionBuffered, WriteWhileFlushing) {
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));

  EXPECT_CALL(*mock, Flush).WillOnce([&](auto payload) {
    EXPECT_TRUE(payload.empty());
    return sequencer.PushBack("Flush").then([](auto) { return Status{}; });
  });
  EXPECT_CALL(*mock, Write).WillOnce([&](auto payload) {
    EXPECT_EQ(payload.size(), 1024);
    return sequencer.PushBack("Write").then([](auto) { return Status{}; });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto flush = connection->Flush(storage::WritePayload{});
  ASSERT_FALSE(flush.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");

  // Call `Write` while `Flush` is in-flight.
  auto write = connection->Write(TestPayload(1024));

  // Complete `Flush`.
  next.first.set_value(true);

  ASSERT_TRUE(flush.is_ready());
  EXPECT_STATUS_OK(flush.get());

  // Now `Write` should execute.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);

  EXPECT_STATUS_OK(write.get());
}

TEST(WriteConnectionBuffered, CloseEmpty) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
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

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  EXPECT_EQ(connection->UploadId(), "test-upload-id");
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));

  auto close = connection->Close({});
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Close");
  next.first.set_value(true);
  EXPECT_STATUS_OK(close.get());
}

TEST(WriteConnectionBuffered, DuplicateCloseFails) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Close).WillOnce([](auto) {
    return make_ready_future(Status{});
  });

  MockFactory mock_factory;
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto close1 = connection->Close({});
  auto close2 = connection->Close({});

  EXPECT_STATUS_OK(close1.get());
  EXPECT_THAT(close2.get(), StatusIs(StatusCode::kFailedPrecondition));
}

TEST(WriteConnectionBuffered, CloseWithPayload) {
  AsyncSequencer<bool> sequencer;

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

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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

TEST(WriteConnectionBuffered, CloseFailsAndResumeFails) {
  AsyncSequencer<bool> sequencer;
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
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Retry").then([&](auto) {
      return StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
          resume_error);
    });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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

TEST(WriteConnectionBuffered, CloseFailsAndResumeSucceedsButNotClosed) {
  AsyncSequencer<bool> sequencer;
  auto close_error = TransientError();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Flush").then(
        [](future<bool>) { return Status{}; });
  });
  EXPECT_CALL(*mock, Close).WillOnce([&](auto) {
    return sequencer.PushBack("Close").then(
        [close_error](auto) { return close_error; });
  });

  auto resumed_destroyed = std::make_shared<bool>(false);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Resume").then([resumed_destroyed](auto) {
      auto resumed_mock = std::make_unique<TrackedMock>(resumed_destroyed);
      EXPECT_CALL(*resumed_mock, PersistedState)
          .WillRepeatedly(Return(MakePersistedState(8)));
      return make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
          std::move(resumed_mock)));
    });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Leave 16 unpersisted bytes buffered so resumed offset 8 is valid.
  future<Status> flush = connection->Flush(TestPayload(16));
  auto next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(flush.is_ready());
  ASSERT_STATUS_OK(flush.get());

  bool destroyed_before_callback = false;
  auto close = connection->Close({}).then([&](future<Status> f) {
    destroyed_before_callback = *resumed_destroyed;
    return f.get();
  });
  ASSERT_FALSE(close.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Close");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  ASSERT_TRUE(close.is_ready());
  EXPECT_TRUE(destroyed_before_callback);
  EXPECT_THAT(close.get(), StatusIs(close_error.code()));
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));
}

TEST(WriteConnectionBuffered, CloseFailsAndResumeSucceedsAndFinalized) {
  AsyncSequencer<bool> sequencer;
  auto close_error = TransientError();
  auto write_error = TransientError();
  auto resume2_error = PermanentError();

  auto mock1 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock1, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock1, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock1, Close).WillOnce([&](auto) {
    return sequencer.PushBack("Close").then(
        [close_error](auto) { return close_error; });
  });

  auto resumed_mock = std::make_unique<MockAsyncWriterConnection>();
  auto* resumed_mock_ptr = resumed_mock.get();

  // Mock Write on the resumed connection to fail, to trigger a second resume.
  EXPECT_CALL(*resumed_mock_ptr, Write).WillOnce([&](auto) {
    return sequencer.PushBack("Write2").then(
        [write_error](auto) { return write_error; });
  });

  MockFactory mock_factory;
  {
    InSequence seq;
    // The resume will succeed and return a new mock that reports the object is
    // already finalized (which implies closed).
    EXPECT_CALL(mock_factory, Call)
        .WillOnce([&, rm = std::move(resumed_mock)]() mutable {
          return sequencer.PushBack("Resume").then([rm = std::move(rm)](
                                                       auto) mutable {
            EXPECT_CALL(*rm, PersistedState)
                .WillRepeatedly(Return(TestObject()));
            return make_status_or(
                std::unique_ptr<storage::AsyncWriterConnection>(std::move(rm)));
          });
        });
    // The second resume (after write failure) will fail.
    EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
      return sequencer.PushBack("Resume2").then([resume2_error](auto) {
        return StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
            resume2_error);
      });
    });
  }

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock1), TestOptions());

  auto close = connection->Close({});
  ASSERT_FALSE(close.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Close");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  EXPECT_STATUS_OK(close.get());

  // Write to the closed connection. Since HWM is 32KB, writing 16 bytes
  // returns OK immediately because it is buffered.
  auto w = connection->Write(TestPayload(16));
  ASSERT_TRUE(w.is_ready());
  EXPECT_STATUS_OK(w.get());

  // However, the background write loop will call resumed_mock->Write.
  // Let that background Write fail.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write2");
  next.first.set_value(true);

  // This triggers a second Resume. If resuming_ was not reset in SetClosed,
  // this would hang because Resume would return early and not call
  // mock_factory.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume2");
  next.first.set_value(true);

  // A subsequent write should fail immediately with the second resume error.
  auto w2 = connection->Write(TestPayload(16));
  ASSERT_TRUE(w2.is_ready());
  EXPECT_THAT(w2.get(), StatusIs(resume2_error.code()));
}

TEST(WriteConnectionBuffered, Query) {
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Query).WillOnce([&]() {
    return sequencer.PushBack("Query").then(
        [](auto) { return StatusOr<std::int64_t>(TransientError()); });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto query = connection->Query();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Query");
  next.first.set_value(true);
  ASSERT_TRUE(query.is_ready());
  EXPECT_THAT(query.get(), StatusIs(TransientError().code()));
}

TEST(WriteConnectionBuffered, GetRequestMetadata) {
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"k1", "v1"}, {"k1", "v2"}, {"k2", "v3"}},
                                   {{"t1", "v4"}, {"t2", "v5"}}}));

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());
  auto const actual = connection->GetRequestMetadata();
  EXPECT_THAT(actual.headers,
              UnorderedElementsAre(Pair("k1", "v1"), Pair("k1", "v2"),
                                   Pair("k2", "v3")));
  EXPECT_THAT(actual.trailers,
              UnorderedElementsAre(Pair("t1", "v4"), Pair("t2", "v5")));
}

TEST(WriteConnectionBuffered, FlushSendsAllBufferedData) {
  AsyncSequencer<bool> sequencer;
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
  // The first Write() (8KiB) is immediately sent, not buffered.
  EXPECT_CALL(*mock, Write(expected_write_size(8 * 1024))).WillOnce([&](auto) {
    return sequencer.PushBack("Write-8K").then([](auto) { return Status{}; });
  });
  // The Flush() call has 4KiB of data. Since the buffer is empty, this
  // 4KiB is flushed.
  EXPECT_CALL(*mock, Flush(expected_write_size(4 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush-4K").then([mock_persisted_size](auto) {
          *mock_persisted_size = 8 * 1024 + 4 * 1024;
          return Status{};
        });
      });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Write some data. This is below the LWM, but it is sent immediately.
  auto w0 = connection->Write(TestPayload(8 * 1024));
  ASSERT_TRUE(w0.is_ready());
  EXPECT_STATUS_OK(w0.get());

  // Now flush, with a bit more data.
  auto f1 = connection->Flush(TestPayload(4 * 1024));
  ASSERT_FALSE(f1.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write-8K");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush-4K");
  next.first.set_value(true);

  EXPECT_STATUS_OK(f1.get());
}

TEST(WriteConnectionBuffered, FinalizeSendsAllBufferedData) {
  AsyncSequencer<bool> sequencer;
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
  // The first Write() (8KiB) is immediately sent, not buffered.
  EXPECT_CALL(*mock, Write(expected_write_size(8 * 1024))).WillOnce([&](auto) {
    return sequencer.PushBack("Write-8K").then([](auto) { return Status{}; });
  });
  // The Finalize() call has 4KiB of data. Since the buffer is empty, this
  // 4KiB is flushed.
  EXPECT_CALL(*mock, Flush(expected_write_size(4 * 1024)))
      .WillOnce([&, mock_persisted_size](auto) {
        return sequencer.PushBack("Flush-4K").then([mock_persisted_size](auto) {
          *mock_persisted_size = 8 * 1024 + 4 * 1024;
          return Status{};
        });
      });
  // After the flush, the buffer is empty, and we can finalize.
  EXPECT_CALL(*mock, Finalize(expected_write_size(0))).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([](auto) {
      return make_status_or(TestObject());
    });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Write some data. This is below the LWM, but it is sent immediately.
  auto w0 = connection->Write(TestPayload(8 * 1024));
  ASSERT_TRUE(w0.is_ready());
  EXPECT_STATUS_OK(w0.get());

  // Now finalize, with a bit more data.
  auto f1 = connection->Finalize(TestPayload(4 * 1024));
  ASSERT_FALSE(f1.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write-8K");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush-4K");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);

  EXPECT_THAT(f1.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionBuffered, WriteTriggersMultipleFlushes) {
  AsyncSequencer<bool> sequencer;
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

  {
    InSequence seq;
    // Expect two separate flushes as the buffer fills up twice.
    EXPECT_CALL(*mock, Flush(expected_write_size(32 * 1024)))
        .WillOnce([&, mock_persisted_size](auto) {
          return sequencer.PushBack("Flush1").then([mock_persisted_size](auto) {
            *mock_persisted_size = 32 * 1024;
            return Status{};
          });
        });

    EXPECT_CALL(*mock, Flush(expected_write_size(32 * 1024)))
        .WillOnce([&, mock_persisted_size](auto) {
          return sequencer.PushBack("Flush2").then([mock_persisted_size](auto) {
            *mock_persisted_size = 64 * 1024;
            return Status{};
          });
        });
  }

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Write enough data to go over the HWM and block.
  auto w1 = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w1.is_ready());

  // Satisfy the first flush, which should unblock w1.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(true);
  EXPECT_STATUS_OK(w1.get());

  // Write enough data again to go over the HWM and block.
  auto w2 = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w2.is_ready());

  // Satisfy the second flush, which should unblock w2.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush2");
  next.first.set_value(true);
  EXPECT_STATUS_OK(w2.get());
}

TEST(WriteConnectionBuffered, MultipleConcurrentFlushesAreQueued) {
  AsyncSequencer<bool> sequencer;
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

  {
    InSequence seq;
    // The implementation sends the first Flush() payload immediately.
    EXPECT_CALL(*mock, Flush(expected_write_size(4096)))
        .WillOnce([&, mock_persisted_size](auto) {
          return sequencer.PushBack("Flush1").then([mock_persisted_size](auto) {
            *mock_persisted_size = 4096;
            return Status{};
          });
        });

    EXPECT_CALL(*mock, Flush(expected_write_size(8192)))
        .Times(1)
        .WillOnce([&, mock_persisted_size](auto) {
          return sequencer.PushBack("Flush2").then([mock_persisted_size](auto) {
            *mock_persisted_size = 4096 + 8192;
            return Status{};
          });
        });
  }

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Call Flush twice without waiting.
  auto f1 = connection->Flush(TestPayload(4096));
  auto f2 = connection->Flush(TestPayload(8192));
  ASSERT_FALSE(f1.is_ready());
  ASSERT_FALSE(f2.is_ready());

  // Satisfy the initial Flush(4k) call.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(true);

  // After the Query, the first Flush future should be completed.
  EXPECT_STATUS_OK(f1.get());

  // Satisfy the second Flush call.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush2");
  next.first.set_value(true);

  EXPECT_STATUS_OK(f2.get());
}

TEST(WriteConnectionBuffered, FinalizeWithEmptyPayloadIsImmediate) {
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));

  // With an empty buffer, Finalize({}) should immediately call the underlying
  // Finalize() without any intermediate Flush() or Query() calls.
  EXPECT_CALL(*mock, Finalize).WillOnce([&](auto payload) {
    EXPECT_TRUE(payload.empty());
    return sequencer.PushBack("Finalize").then([](auto) {
      return make_status_or(TestObject());
    });
  });

  // Ensure no Flush or Query is ever called in this scenario.
  EXPECT_CALL(*mock, Flush).Times(0);
  EXPECT_CALL(*mock, Query).Times(0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto final_status = connection->Finalize({});
  ASSERT_FALSE(final_status.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);

  EXPECT_THAT(final_status.get(), IsOkAndHolds(IsProtoEqual(TestObject())));
}

TEST(WriteConnectionBuffered, FinalizeFailsThenResumeFails) {
  AsyncSequencer<bool> sequencer;
  auto const transient_error = TransientError();
  auto const resume_error = PermanentError();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Finalize).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([&](auto) {
      return StatusOr<google::storage::v2::Object>(transient_error);
    });
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Resume").then(
        [&](auto) -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
          return resume_error;
        });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto finalize = connection->Finalize({});
  ASSERT_FALSE(finalize.is_ready());

  // Let the Finalize call fail.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);

  // This triggers the resume attempt, which will also fail.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  // The finalization should fail with the error from the resume attempt.
  EXPECT_THAT(finalize.get(), StatusIs(resume_error.code()));
}

TEST(WriteConnectionBuffered,
     FinalizeFailsThenResumeSucceedsButObjectStillMissing) {
  AsyncSequencer<bool> sequencer;
  auto const original_finalize_error = TransientError();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush).WillOnce([&](storage::WritePayload const&) {
    return sequencer.PushBack("Flush").then(
        [](future<bool>) { return Status{}; });
  });
  EXPECT_CALL(*mock, Finalize).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([&](auto) {
      return StatusOr<google::storage::v2::Object>(original_finalize_error);
    });
  });

  auto resumed_destroyed = std::make_shared<bool>(false);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Resume").then([resumed_destroyed](auto) {
      // The resume itself succeeds, but the new connection reports that the
      // object is still not finalized.
      auto resumed_mock = std::make_unique<TrackedMock>(resumed_destroyed);
      EXPECT_CALL(*resumed_mock, PersistedState)
          .WillRepeatedly(Return(MakePersistedState(8)));
      return make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
          std::move(resumed_mock)));
    });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Leave 16 unpersisted bytes buffered so resumed offset 8 is valid.
  future<Status> flush = connection->Flush(TestPayload(16));
  auto next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Flush");
  next.first.set_value(true);
  ASSERT_TRUE(flush.is_ready());
  ASSERT_STATUS_OK(flush.get());

  bool destroyed_before_callback = false;
  auto finalize = connection->Finalize({}).then(
      [&](future<StatusOr<google::storage::v2::Object>> f) {
        destroyed_before_callback = *resumed_destroyed;
        return f.get();
      });
  ASSERT_FALSE(finalize.is_ready());

  // Let the original finalize call fail.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);

  // Let the resume attempt succeed.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  // With the bug fixed, the logic enters the was_finalizing block and fails
  // with the original error. No retry is attempted.
  ASSERT_TRUE(finalize.is_ready());
  EXPECT_TRUE(destroyed_before_callback);
  EXPECT_THAT(finalize.get(), StatusIs(original_finalize_error.code()));
  EXPECT_THAT(connection->PersistedState(), VariantWith<std::int64_t>(0));
}

TEST(WriteConnectionBuffered, SetFinalizedIsIdempotent) {
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));

  // This Finalize will succeed.
  EXPECT_CALL(*mock, Finalize).WillOnce([&](auto) {
    return sequencer.PushBack("Finalize").then([](auto) {
      return make_status_or(TestObject());
    });
  });
  // This Flush will fail, triggering a resume.
  EXPECT_CALL(*mock, Flush).WillOnce([&](auto) {
    return sequencer.PushBack("Flush").then(
        [](auto) { return TransientError(); });
  });
  EXPECT_CALL(*mock, Query).Times(0);

  MockFactory mock_factory;
  // The resume attempt will discover the object is already finalized.
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return sequencer.PushBack("Resume").then(
        [](auto) -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
          auto resumed_mock = std::make_unique<MockAsyncWriterConnection>();
          EXPECT_CALL(*resumed_mock, PersistedState)
              .WillRepeatedly(Return(TestObject()));
          return std::unique_ptr<storage::AsyncWriterConnection>(
              std::move(resumed_mock));
        });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Step 1: Successfully finalize the connection.
  auto finalize = connection->Finalize({});
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finalize");
  next.first.set_value(true);
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(TestObject())));

  // The final promise is now completed. The idempotency guard should be active.

  // Step 2: Start a *new* operation that fails and triggers a resume.
  auto flush = connection->Flush({});

  // Step 3: Let the Flush operation fail.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush");
  next.first.set_value(true);  // This makes it return TransientError

  // Step 4: The failure triggers a resume. Let the resume succeed.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);
}

TEST(WriteConnectionBuffered, ResetWriteOffsetOnResume) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto* mock_ptr = mock.get();

  EXPECT_CALL(*mock_ptr, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock_ptr, PersistedState)
      .WillOnce(
          Return(MakePersistedState(0)));  // Initial state: 0 bytes persisted.

  EXPECT_CALL(*mock_ptr, Write).WillOnce([&](auto) {
    return sequencer.PushBack("Write").then([](auto f) {
      if (!f.get()) return TransientError();  // This write will fail.
      return Status{};
    });
  });

  MockFactory mock_factory;
  auto resumed_mock = std::make_unique<MockAsyncWriterConnection>();
  auto* resumed_mock_ptr = resumed_mock.get();

  EXPECT_CALL(mock_factory, Call).WillOnce([&]() {
    return sequencer.PushBack("Resume").then([&](auto) {
      // The resumed connection reports that 1024 bytes have been persisted.
      EXPECT_CALL(*resumed_mock_ptr, PersistedState)
          .WillRepeatedly(Return(MakePersistedState(1024)));
      // We expect the next write on the resumed stream to send the remaining
      // 1024 bytes. If the write offset was not reset to 0, this size would be
      // incorrect.
      EXPECT_CALL(*resumed_mock_ptr, Write).WillOnce([&](auto payload) {
        EXPECT_EQ(payload.size(), 1024);
        return sequencer.PushBack("ResumedWrite").then([](auto) {
          return Status{};
        });
      });
      return make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
          std::move(resumed_mock)));
    });
  });

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  // Write a total of 2048 bytes.
  auto write = connection->Write(TestPayload(2048));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "ResumedWrite");
  next.first.set_value(true);

  EXPECT_STATUS_OK(write.get());
}

TEST(WriteConnectionBuffered, CloseAfterFinalizeFails) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Finalize).WillOnce([](auto) {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  MockFactory mock_factory;
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto finalize = connection->Finalize({});
  auto close = connection->Close({});

  EXPECT_STATUS_OK(finalize.get());
  EXPECT_THAT(close.get(), StatusIs(StatusCode::kFailedPrecondition));
}

TEST(WriteConnectionBuffered, FinalizeAfterCloseFails) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Close).WillOnce([](auto) {
    return make_ready_future(Status{});
  });

  MockFactory mock_factory;
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto close = connection->Close({});
  auto finalize = connection->Finalize({});

  EXPECT_STATUS_OK(close.get());
  EXPECT_THAT(finalize.get(), StatusIs(StatusCode::kFailedPrecondition));
}

TEST(WriteConnectionBuffered, DuplicateFinalizeFails) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Finalize).WillOnce([](auto) {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  MockFactory mock_factory;
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto finalize1 = connection->Finalize({});
  auto finalize2 = connection->Finalize({});

  EXPECT_STATUS_OK(finalize1.get());
  EXPECT_THAT(finalize2.get(), StatusIs(StatusCode::kFailedPrecondition));
}

/// Fixture parameterized by whether the terminal error comes from a failed
/// reconnect (`true`) or a permanent write error (`false`).
class WriterConnectionBufferedErrorTest
    : public ::testing::TestWithParam<bool> {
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
              StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
                  expected_error_))));
    } else {
      // Include `ErrorInfo` so tests verify the exact status is preserved.
      write_error_ =
          Status(StatusCode::kFailedPrecondition, "Object is finalized",
                 ErrorInfo("FINALIZED", "storage.googleapis.com", {}));
      expected_error_ = write_error_;
      EXPECT_CALL(factory_, Call).Times(0);
    }
    connection_ = MakeWriterConnectionBuffered(factory_.AsStdFunction(),
                                               std::move(mock), TestOptions());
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
TEST_P(WriterConnectionBufferedErrorTest,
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
TEST_P(WriterConnectionBufferedErrorTest,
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
TEST_P(WriterConnectionBufferedErrorTest,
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

INSTANTIATE_TEST_SUITE_P(WriteConnectionBuffered,
                         WriterConnectionBufferedErrorTest, ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "ReconnectFailed" : "Permanent";
                         });

/// @test Verify that a permanent error does not attempt a resume, and that
/// subsequent `Write()` and `Flush()` calls fail immediately with the stored
/// error and release their payloads while the connection is still alive.
TEST(WriteConnectionBuffered, PermanentErrorNoResume) {
  // Declared before `connection` so the backing storage and flags outlive any
  // `Cord` retained by the connection. Use 64 KiB so appending to the resend
  // buffer shares the external reference rather than copying.
  std::string const payload_data(64 * 1024, 'x');
  bool write_payload_released = false;
  bool flush_payload_released = false;
  AsyncSequencer<bool> sequencer;
  auto failed_precondition =
      Status(StatusCode::kFailedPrecondition, "precondition failed");

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Write).WillOnce([&](auto) {
    return sequencer.PushBack("Write").then(
        [failed_precondition](auto) { return failed_precondition; });
  });
  EXPECT_CALL(*mock, Flush).Times(0);

  MockFactory mock_factory;
  // factory_ should NOT be called because error is permanent
  // (FAILED_PRECONDITION).
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

  auto write1 = connection->Write(TestPayload(1));
  EXPECT_STATUS_OK(write1.get());

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, Eq("Write"));
  next.first.set_value(true);

  future<Status> write2 = connection->Write(storage::WritePayload(
      absl::MakeCordFromExternal(payload_data, [&write_payload_released] {
        write_payload_released = true;
      })));
  ASSERT_TRUE(write2.is_ready());
  EXPECT_THAT(write2.get(), Eq(failed_precondition));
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
/// error as permanent, no resume is attempted and subsequent `Write()` and
/// `Flush()` calls fail immediately with that error.
TEST(WriteConnectionBuffered, CustomRetryPolicyOption) {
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
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Write).WillOnce([&](auto) {
    return sequencer.PushBack("Write").then(
        [](auto) { return TransientError(); });
  });
  EXPECT_CALL(*mock, Flush).Times(0);

  MockFactory mock_factory;
  // factory_ should NOT be called because error is permanent per custom policy.
  EXPECT_CALL(mock_factory, Call).Times(0);

  auto options = TestOptions().set<storage::AsyncRetryPolicyOption>(
      std::make_shared<CustomAsyncRetryPolicy>());

  auto connection = MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                                 std::move(mock), options);

  auto write1 = connection->Write(TestPayload(1));
  EXPECT_STATUS_OK(write1.get());

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, Eq("Write"));
  next.first.set_value(true);

  auto write2 = connection->Write(TestPayload(1));
  ASSERT_TRUE(write2.is_ready());
  EXPECT_THAT(write2.get(), Eq(TransientError()));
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

class WriterConnectionBufferedFlushCallbackTest
    : public ::testing::TestWithParam<ChainedOpCase> {};

/// @test Verify that an operation chained from a `Flush()` continuation is
/// dispatched to the underlying connection before the continuation returns.
TEST_P(WriterConnectionBufferedFlushCallbackTest,
       ChainedOpDispatchedBeforeCallbackReturns) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls, "");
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
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
    WriteConnectionBuffered, WriterConnectionBufferedFlushCallbackTest,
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
/// another thread does not race with `OnQuery()` on `writing_`.
TEST(WriteConnectionBuffered, FlushCallbackCrossThreadFlush) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto mock_persisted_size = std::make_shared<std::int64_t>(0);

  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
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
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered, FlushFuturesCompleteInOrderWithInlineCompletion) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  auto mock_persisted_size = std::make_shared<std::int64_t>(0);

  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillRepeatedly([mock_persisted_size] {
    return MakePersistedState(*mock_persisted_size);
  });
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
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered, SmallWriteDoesNotCancelQueuedFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls, "");
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered, ChainedSmallWriteDoesNotCancelQueuedFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls, "");
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered, HwmWaitersStayBlockedUntilBelowLwm) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls, "");
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered, HwmWriteCallbackChainedOpDispatchedBeforeReturn) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls, "");
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered, HwmWriteCallbackChainedOpDispatchedAfterResume) {
  AsyncSequencer<bool> sequencer;
  auto persisted1 = std::make_shared<std::int64_t>(0);
  auto calls1 = std::make_shared<int>(0);
  auto mock1 = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock1, sequencer, persisted1, calls1, "1");
  // The resumed connection reports that all 32 KiB were persisted.
  auto persisted2 = std::make_shared<std::int64_t>(32 * 1024);
  auto calls2 = std::make_shared<int>(0);
  auto mock2 = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock2, sequencer, persisted2, calls2, "2");

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncWriterConnection>(std::move(mock2))));
  });
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock1), TestOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());
  future<Status> chained;
  auto callback_done = w.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    chained = connection->Write(TestPayload(1024));
    EXPECT_EQ(*calls2, 1);
  });

  // Fail the flush to trigger a `Resume()`.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(false);
  ASSERT_TRUE(callback_done.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write2");
  next.first.set_value(true);
  EXPECT_STATUS_OK(chained.get());
}

/// @test Verify that a small `Write()` chained from a high-water mark
/// continuation during a `Resume()` does not cancel a pending `Flush()`.
TEST(WriteConnectionBuffered, ChainedSmallWriteAfterResumeKeepsPendingFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted1 = std::make_shared<std::int64_t>(0);
  auto calls1 = std::make_shared<int>(0);
  auto mock1 = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock1, sequencer, persisted1, calls1, "1");
  auto persisted2 = std::make_shared<std::int64_t>(32 * 1024);
  auto calls2 = std::make_shared<int>(0);
  auto mock2 = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock2, sequencer, persisted2, calls2, "2");

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncWriterConnection>(std::move(mock2))));
  });
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock1), TestOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());
  auto flush = connection->Flush(TestPayload(1024));
  future<Status> chained;
  auto callback_done = w.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    chained = connection->Write(TestPayload(1024));
  });

  // Fail the flush. The resumed connection reports 32 KiB persisted, leaving
  // 1 KiB (below the low-water mark) buffered for the pending `Flush()`.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(false);
  ASSERT_TRUE(callback_done.is_ready());
  ASSERT_FALSE(flush.is_ready());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush2");
  next.first.set_value(true);
  ASSERT_TRUE(flush.is_ready());
  EXPECT_STATUS_OK(flush.get());
  EXPECT_STATUS_OK(chained.get());
}

/// @test Verify that a `Resume()` does not release `Write()` calls blocked at
/// the high-water mark while the buffer is still above the low-water mark.
TEST(WriteConnectionBuffered, HwmWaitersStayBlockedAfterResumeUntilBelowLwm) {
  AsyncSequencer<bool> sequencer;
  auto persisted1 = std::make_shared<std::int64_t>(0);
  auto calls1 = std::make_shared<int>(0);
  auto mock1 = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock1, sequencer, persisted1, calls1, "1");
  // The resumed connection reports that nothing was persisted.
  auto persisted2 = std::make_shared<std::int64_t>(0);
  auto calls2 = std::make_shared<int>(0);
  auto mock2 = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock2, sequencer, persisted2, calls2, "2");

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncWriterConnection>(std::move(mock2))));
  });
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock1), TestOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());

  // Fail the flush to trigger a `Resume()`. All 32 KiB are still buffered,
  // which is above the 16 KiB low-water mark, so `w` must stay blocked.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush1");
  next.first.set_value(false);
  EXPECT_FALSE(w.is_ready());

  // Once the resumed connection persists the data, `w` is released.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Flush2");
  next.first.set_value(true);
  ASSERT_TRUE(w.is_ready());
  EXPECT_STATUS_OK(w.get());
}

/// @test Verify that, with a zero low-water mark, a `Write()` blocked at the
/// high-water mark is released once the buffer drains, and that the writer
/// does not keep issuing empty flushes afterwards.
TEST(WriteConnectionBuffered, HwmWaiterReleasedWhenBufferDrainsWithZeroLwm) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock, sequencer, persisted, calls, "");
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock),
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
TEST(WriteConnectionBuffered, ChainedInlineFlushDoesNotOvertakeEarlierFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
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
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered,
     HwmWaiterChainedInlineFlushDoesNotOvertakePendingFlush) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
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
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered, ChainedOpPermanentErrorDoesNotRestartWriteLoop) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto write_calls = std::make_shared<int>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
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
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock), TestOptions());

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
/// the failed connection.
TEST(WriteConnectionBuffered,
     ChainedOpPermanentErrorAfterResumeDoesNotRestartWriteLoop) {
  AsyncSequencer<bool> sequencer;
  auto persisted1 = std::make_shared<std::int64_t>(0);
  auto calls1 = std::make_shared<int>(0);
  auto mock1 = std::make_unique<MockAsyncWriterConnection>();
  RecordWritesAndFlushes(*mock1, sequencer, persisted1, calls1, "1");
  // Reporting all data persisted releases `w` as part of the resume itself;
  // the chained `Write()` then fails inline.
  auto write_calls2 = std::make_shared<int>(0);
  auto mock2 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock2, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock2, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(32 * 1024)));
  EXPECT_CALL(*mock2, Write)
      .WillRepeatedly([write_calls2](storage::WritePayload const&) {
        ++*write_calls2;
        return make_ready_future(PermanentError());
      });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncWriterConnection>(std::move(mock2))));
  });
  auto connection = MakeWriterConnectionBuffered(
      mock_factory.AsStdFunction(), std::move(mock1), TestOptions());

  auto w = connection->Write(TestPayload(32 * 1024));
  ASSERT_FALSE(w.is_ready());
  auto callback_done = w.then([&](future<Status> f) {
    EXPECT_STATUS_OK(f.get());
    (void)connection->Write(TestPayload(1024));
  });

  // A failed flush triggers the `Resume()`.
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, Eq("Flush1"));
  next.first.set_value(false);
  ASSERT_TRUE(callback_done.is_ready());
  EXPECT_THAT(*write_calls2, Eq(1));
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

class WriterConnectionBufferedLifetimeTest
    : public ::testing::TestWithParam<WriterOp> {};

/// @test Verify that no operation accesses the writer state after a
/// synchronous callback destroys the connection.
///
/// A second thread is required because the write loop is idle with a pending
/// future only while a `Flush()` callback is running, and that callback's
/// continuation holds a reference to the writer state. Calling the operation
/// from another thread while the `Flush()` callback is in flight lets the
/// callback unwind and drop its reference before the operation returns.
TEST_P(WriterConnectionBufferedLifetimeTest,
       SurvivesConnectionDestroyedByCallback) {
  AsyncSequencer<bool> sequencer;
  auto persisted = std::make_shared<std::int64_t>(0);
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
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
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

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

INSTANTIATE_TEST_SUITE_P(WriteConnectionBuffered,
                         WriterConnectionBufferedLifetimeTest,
                         ::testing::Values(WriterOp::kWrite, WriterOp::kFlush,
                                           WriterOp::kFinalize,
                                           WriterOp::kClose),
                         [](::testing::TestParamInfo<WriterOp> const& info) {
                           return WriterOpName(info.param);
                         });

/// Regular (non-appendable) buckets persist resumable uploads in multiples of
/// this size until the upload is finalized.
std::int64_t constexpr kPersistQuantum = 256 * 1024;

/// @test Verify that the documented `StartBufferedUpload` sample finalizes on
/// a regular bucket: back-to-back `Write()` calls totaling 15,890 bytes, then
/// `Finalize({})`, over a real `AsyncWriterConnectionImpl` whose stream only
/// persists 256 KiB multiples before `finish_write`.
TEST(WriteConnectionBuffered, FinalizeUnalignedMultiWriteSampleShape) {
  using Request = google::storage::v2::BidiWriteObjectRequest;
  using Response = google::storage::v2::BidiWriteObjectResponse;
  using MockStream =
      ::google::cloud::mocks::MockAsyncStreamingReadWriteRpc<Request, Response>;

  AsyncSequencer<bool> sequencer;
  std::int64_t server_received_bytes = 0;
  std::deque<Response> server_responses;
  bool server_finalized = false;

  auto mock_stream = std::make_unique<MockStream>();
  EXPECT_CALL(*mock_stream, Cancel).Times(AtLeast(0));
  EXPECT_CALL(*mock_stream, Write)
      .WillRepeatedly([&](Request const& request, grpc::WriteOptions) {
        server_received_bytes += static_cast<std::int64_t>(
            request.checksummed_data().content().size());
        if (request.finish_write()) {
          Response response;
          *response.mutable_resource() = TestObject();
          response.mutable_resource()->set_size(server_received_bytes);
          server_responses.push_back(std::move(response));
          server_finalized = true;
          return sequencer.PushBack("StreamWriteFinalize");
        }
        if (request.flush() && request.state_lookup()) {
          // Regular GCS buckets only persist complete 256 KiB multiples when
          // `finish_write` is false.
          Response response;
          response.set_persisted_size(server_received_bytes / kPersistQuantum *
                                      kPersistQuantum);
          server_responses.push_back(std::move(response));
          return sequencer.PushBack("StreamWriteFlush");
        }
        return sequencer.PushBack("StreamWrite");
      });
  EXPECT_CALL(*mock_stream, Read).WillRepeatedly([&]() {
    // After the finalize response the service ends the stream.
    if (server_responses.empty() && server_finalized) {
      return sequencer.PushBack("StreamEndOfStream").then([](future<bool> f) {
        f.get();
        return std::optional<Response>();
      });
    }
    // Otherwise the service sends exactly one response per flush; a `Read()`
    // with no response queued would block until the stream is cancelled.
    if (server_responses.empty()) {
      return sequencer.PushBack("StreamReadWithNoServerResponse")
          .then([](future<bool> f) {
            f.get();
            return std::optional<Response>();
          });
    }
    Response next_response = std::move(server_responses.front());
    server_responses.pop_front();
    return sequencer.PushBack("StreamRead")
        .then([r = std::move(next_response)](future<bool> f) mutable {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(std::move(r));
        });
  });
  EXPECT_CALL(*mock_stream, Finish).WillRepeatedly([&]() {
    return sequencer.PushBack("StreamFinish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });

  auto hash = std::make_shared<storage::testing::MockHashFunction>();
  EXPECT_CALL(*hash, Update(::testing::_, ::testing::An<absl::Cord const&>(),
                            ::testing::_))
      .WillRepeatedly(Return(Status{}));
  EXPECT_CALL(*hash, Finish)
      .WillRepeatedly(Return(storage::internal::HashValues{}));

  Request initial_request;
  initial_request.set_upload_id("test-upload-id");
  auto impl = std::make_unique<AsyncWriterConnectionImpl>(
      google::cloud::internal::MakeImmutableOptions(TestOptions()),
      std::move(initial_request), std::move(mock_stream), std::move(hash),
      /*persisted_size=*/0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(impl), TestOptions());

  // Mirror `StartBufferedUpload` in `storage_async_samples.cc`, in a schedule
  // where the first `Write()` (14 bytes) is still in flight when the rest of
  // the data and `Finalize({})` arrive, so the writer must flush the remaining
  // 15,876 bytes before it can finalize.
  EXPECT_STATUS_OK(connection->Write(TestPayload(14)).get());
  EXPECT_STATUS_OK(connection->Write(TestPayload(15876)).get());
  future<StatusOr<google::storage::v2::Object>> finalize =
      connection->Finalize(storage::WritePayload{});

  std::vector<std::string> calls;
  while (!finalize.is_ready()) {
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    calls.push_back(next.second);
    if (next.second == "StreamReadWithNoServerResponse") {
      // Unblock the stream so a regression fails this test instead of
      // hanging it.
      ADD_FAILURE() << "Finalize() waited for a second response to a flush";
      next.first.set_value(false);
      std::pair<promise<bool>, std::string> finish =
          sequencer.PopFrontWithName();
      ASSERT_EQ(finish.second, "StreamFinish");
      finish.first.set_value(false);
      return;
    }
    next.first.set_value(true);
  }

  // One flush with a single response, then `finish_write` on the same stream.
  EXPECT_THAT(calls,
              ElementsAre("StreamWrite", "StreamWriteFlush", "StreamRead",
                          "StreamWriteFinalize", "StreamRead",
                          "StreamEndOfStream", "StreamFinish"));
  google::storage::v2::Object expected = TestObject();
  expected.set_size(15890);
  EXPECT_THAT(finalize.get(), IsOkAndHolds(IsProtoEqual(expected)));
}

/// The service-side state of an upload simulated by
/// `ExpectQuantizedPersistence()`.
struct QuantizedUpload {
  std::int64_t sent = 0;
  std::int64_t persisted = 0;
  int empty_flushes = 0;
};

/// Configures `mock` to behave like an upload to a regular bucket: `Flush()`
/// acknowledges every byte, but `PersistedState()` only advances in
/// `kPersistQuantum` multiples. Each call is recorded in `sequencer` as
/// `"Write"`, `"Flush"`, `"EmptyFlush"`, `"Finalize"` or `"Close"`. Completing
/// a call with `false` fails it with a permanent error, which ends the upload
/// without a `Resume()`.
void ExpectQuantizedPersistence(
    MockAsyncWriterConnection& mock, AsyncSequencer<bool>& sequencer,
    std::shared_ptr<QuantizedUpload> const& upload) {
  EXPECT_CALL(mock, UploadId).WillRepeatedly(Return("test-upload-id"));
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
/// the writer must make on a regular bucket.
struct UnalignedUploadCase {
  std::string name;
  std::function<future<Status>(storage::AsyncWriterConnection&)> run;
  std::int64_t total_size;
  std::vector<std::string> expected_calls;
};

class WriterConnectionBufferedUnalignedTest
    : public ::testing::TestWithParam<UnalignedUploadCase> {};

/// @test Verify that an upload whose size is not a multiple of 256 KiB reaches
/// `Finalize()` or `Close()` after flushing on a regular bucket, and that every
/// byte is sent exactly once. The terminal operation is already pending when
/// the flush completes; `LwmFlushOnRegularBucketLeavesWriterIdle` covers a
/// flush that completes while the writer is otherwise idle.
TEST_P(WriterConnectionBufferedUnalignedTest, ReachesTerminalOperation) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

  future<Status> done = GetParam().run(*connection);
  std::vector<std::string> calls = RunUntilReady(sequencer, done);

  EXPECT_THAT(calls, Eq(GetParam().expected_calls));
  EXPECT_STATUS_OK(done.get());
  EXPECT_EQ(upload->empty_flushes, 0);
  EXPECT_EQ(upload->sent, GetParam().total_size);
}

INSTANTIATE_TEST_SUITE_P(
    WriteConnectionBuffered, WriterConnectionBufferedUnalignedTest,
    ::testing::Values(
        // The documented sample: the first `Write()` is in flight while the
        // rest is buffered, so `Finalize({})` must flush the remainder.
        UnalignedUploadCase{"QueuedWritesThenFinalize",
                            [](storage::AsyncWriterConnection& c) {
                              EXPECT_STATUS_OK(c.Write(TestPayload(14)).get());
                              EXPECT_STATUS_OK(
                                  c.Write(TestPayload(15876)).get());
                              return FinalizeStatus(c, {});
                            },
                            15890,
                            {"Write", "Flush", "Finalize"}},
        UnalignedUploadCase{"FinalizePayloadBelowLwm",
                            [](storage::AsyncWriterConnection& c) {
                              return FinalizeStatus(c, TestPayload(1000));
                            },
                            1000,
                            {"Flush", "Finalize"}},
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
        // On a real regular bucket the service rejects this `Close()` with
        // `INVALID_ARGUMENT`; the writer must still send it, not stall.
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
/// data, even though a regular bucket persists none of it, and that the
/// unpersisted bytes are not sent again by the following `Finalize()`.
TEST(WriteConnectionBuffered, ExplicitFlushUnalignedCompletes) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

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

/// @test Verify that two `Flush()` calls on a regular bucket complete in order,
/// each once the flush carrying its data is acknowledged: the second call's
/// data is still unsent when the first flush completes.
TEST(WriteConnectionBuffered, InterleavedUnalignedFlushesCompleteInOrder) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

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
/// low-water mark on a regular bucket, instead of flushing the unpersisted
/// bytes again, so the next call after `Finalize()` is the finalize itself.
/// Unlike the `ReachesTerminalOperation` cases, no terminal operation is
/// pending when the flush completes.
TEST(WriteConnectionBuffered, LwmFlushOnRegularBucketLeavesWriterIdle) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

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
/// once its data is flushed to a regular bucket. The unpersisted bytes stay
/// above the low-water mark, but no further flush could persist them.
TEST(WriteConnectionBuffered, HwmWaiterReleasedByUnalignedFlush) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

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
TEST(WriteConnectionBuffered, WritesAboveHwmWithUnpersistedTailFlushOnceEach) {
  AsyncSequencer<bool> sequencer;
  auto upload = std::make_shared<QuantizedUpload>();
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  ExpectQuantizedPersistence(*mock, sequencer, upload);
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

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

/// @test Verify that bytes a regular bucket acknowledged but did not persist
/// are sent again after a `Resume()`, because the resumed upload continues
/// from the persisted size.
TEST(WriteConnectionBuffered, ResumeReplaysUnpersistedFlushedData) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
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
  auto resumed = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*resumed, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*resumed, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*resumed, Flush).WillOnce([&](storage::WritePayload const& p) {
    EXPECT_EQ(p.size(), 1500);
    return sequencer.PushBack("ResumedFlush").then([](future<bool>) {
      return Status{};
    });
  });
  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncWriterConnection>(std::move(resumed))));
  });
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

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
  ASSERT_EQ(next.second, "ResumedFlush");
  next.first.set_value(true);
  ASSERT_TRUE(f2.is_ready());
  EXPECT_STATUS_OK(f2.get());
}

TEST(WriteConnectionBuffered, FlushAfterPermanentErrorReturnsStoredError) {
  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillRepeatedly(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState)
      .WillRepeatedly(Return(MakePersistedState(0)));
  EXPECT_CALL(*mock, Flush).WillOnce([](storage::WritePayload const&) {
    return make_ready_future(PermanentError());
  });

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(mock), TestOptions());

  future<Status> f1 = connection->Flush(TestPayload(1024));
  ASSERT_TRUE(f1.is_ready());
  EXPECT_THAT(f1.get(),
              StatusIs(PermanentError().code(), PermanentError().message()));

  future<Status> f2 = connection->Flush(TestPayload(512));
  ASSERT_TRUE(f2.is_ready());
  EXPECT_THAT(f2.get(),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

/// @test Verify that a buffered writer over real `AsyncWriterConnectionImpl`
/// instances serializes multi-chunk replay and finalization without
/// precondition errors, preserves bytes and offsets, finishes each stream once,
/// and rejects a late empty `Flush()` without reconnecting.
TEST(WriteConnectionBuffered, BufferedOverRealImplSerializesAndFinishesOnce) {
  using Request = google::storage::v2::BidiWriteObjectRequest;
  using Response = google::storage::v2::BidiWriteObjectResponse;
  using MockStream =
      ::google::cloud::mocks::MockAsyncStreamingReadWriteRpc<Request, Response>;
  std::size_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::string const multi_chunk_payload =
      std::string(kChunk, 'A') + std::string(1024, 'B');
  std::string const flush1_payload(1024, 'C');
  std::string const flush2_payload(512, 'D');
  std::string const write2_payload(512, 'E');
  std::string const finalize_payload(1024, 'F');
  std::string const expected_bytes = multi_chunk_payload + flush1_payload +
                                     flush2_payload + write2_payload +
                                     finalize_payload;

  AsyncSequencer<bool> sequencer;
  auto complete_step = [&](std::string_view expected_step, bool result) {
    ASSERT_FALSE(sequencer.empty()) << "Missing RPC: " << expected_step;
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, expected_step);
    next.first.set_value(result);
  };
  std::string stream2_written;
  int stream2_reads = 0;

  auto make_stream1 = [&] {
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Write)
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
    EXPECT_CALL(*mock, Finish).WillOnce([&] {
      return sequencer.PushBack("Stream1Finish").then([](future<bool> f) {
        return f.get() ? Status{} : TransientError();
      });
    });
    return mock;
  };

  auto make_stream2 = [&] {
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Write)
        .WillRepeatedly([&](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.write_offset(),
                    static_cast<std::int64_t>(stream2_written.size()));
          absl::Cord const content(GetContent(request.checksummed_data()));
          absl::AppendCordToString(content, &stream2_written);
          if (request.finish_write()) {
            return sequencer.PushBack("Stream2FinalizeWrite");
          }
          return sequencer.PushBack(request.flush() ? "Stream2FlushLastChunk"
                                                    : "Stream2FlushChunk");
        });
    EXPECT_CALL(*mock, Read)
        .WillRepeatedly([&]() -> future<std::optional<Response>> {
          int const index = stream2_reads++;
          return sequencer.PushBack("Stream2Read" + std::to_string(index + 1))
              .then([&, index](future<bool> f) -> std::optional<Response> {
                f.get();
                if (index == 0 || index == 1) {
                  Response response;
                  response.set_persisted_size(
                      static_cast<std::int64_t>(stream2_written.size()));
                  return response;
                }
                if (index == 2) {
                  google::storage::v2::Object object = TestObject();
                  object.set_size(
                      static_cast<std::int64_t>(stream2_written.size()));
                  Response response;
                  *response.mutable_resource() = std::move(object);
                  return response;
                }
                return std::nullopt;
              });
        });
    EXPECT_CALL(*mock, Finish).WillOnce([&] {
      return sequencer.PushBack("Stream2Finish").then([](future<bool> f) {
        return f.get() ? Status{} : PermanentError();
      });
    });
    return mock;
  };

  Request initial_request;
  initial_request.set_upload_id("test-upload-id");
  std::shared_ptr<storage::internal::HashFunction> hash1(
      storage::internal::CreateNullHashFunction());
  auto impl1 = std::make_unique<AsyncWriterConnectionImpl>(
      internal::MakeImmutableOptions(TestOptions()), initial_request,
      make_stream1(), hash1,
      /*persisted_size=*/0);
  int resume_calls = 0;
  WriterConnectionFactory factory = [&]()
      -> future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> {
    ++resume_calls;
    return sequencer.PushBack("Resume").then(
        [&](future<bool> f)
            -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
          f.get();
          std::shared_ptr<storage::internal::HashFunction> hash2(
              storage::internal::CreateNullHashFunction());
          return std::unique_ptr<storage::AsyncWriterConnection>(
              std::make_unique<AsyncWriterConnectionImpl>(
                  internal::MakeImmutableOptions(TestOptions()),
                  initial_request, make_stream2(), hash2,
                  /*persisted_size=*/0));
        });
  };

  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(std::move(factory), std::move(impl1),
                                   TestOptions());

  // The first write spans two chunks and exceeds the high watermark, so
  // subsequent flushes and writes queue while it is pending.
  future<Status> write1 =
      connection->Write(storage::WritePayload(multi_chunk_payload));
  ASSERT_FALSE(write1.is_ready());
  future<Status> flush1 =
      connection->Flush(storage::WritePayload(flush1_payload));
  future<Status> flush2 =
      connection->Flush(storage::WritePayload(flush2_payload));
  future<Status> write2 =
      connection->Write(storage::WritePayload(write2_payload));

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
  ASSERT_TRUE(flush1.is_ready());
  EXPECT_THAT(flush1.get(), testing_util::IsOk());
  ASSERT_TRUE(flush2.is_ready());
  EXPECT_THAT(flush2.get(), testing_util::IsOk());
  ASSERT_TRUE(write2.is_ready());
  EXPECT_THAT(write2.get(), testing_util::IsOk());

  future<StatusOr<google::storage::v2::Object>> finalized =
      connection->Finalize(storage::WritePayload(finalize_payload));
  // `Finalize()` flushes the newly appended bytes before finalizing the inner
  // connection.
  for (std::string_view const step :
       {"Stream2FlushLastChunk", "Stream2Read2", "Stream2FinalizeWrite",
        "Stream2Read3", "Stream2Read4", "Stream2Finish"}) {
    ASSERT_NO_FATAL_FAILURE(complete_step(step, true));
  }

  ASSERT_TRUE(finalized.is_ready());
  StatusOr<google::storage::v2::Object> object = finalized.get();
  ASSERT_THAT(object, testing_util::IsOk());
  EXPECT_EQ(object->size(), static_cast<std::int64_t>(expected_bytes.size()));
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

class WriterConnectionBufferedDestroyTest
    : public ::testing::TestWithParam<bool> {};

/// @test Verify that destroying a buffered writer while an underlying
/// `AsyncWriterConnectionImpl` write is still in flight does not cause a
/// use-after-free when the in-flight write later completes (either succeeding
/// or failing).
TEST_P(WriterConnectionBufferedDestroyTest, PendingWriteOutlivesConnection) {
  bool const write_succeeds = GetParam();
  using Request = google::storage::v2::BidiWriteObjectRequest;
  using Response = google::storage::v2::BidiWriteObjectResponse;
  using MockStream =
      ::google::cloud::mocks::MockAsyncStreamingReadWriteRpc<Request, Response>;

  AsyncSequencer<bool> sequencer;
  auto mock_stream = std::make_unique<MockStream>();
  EXPECT_CALL(*mock_stream, Cancel).Times(AtLeast(1));
  EXPECT_CALL(*mock_stream, Write)
      .WillOnce([&](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("StreamWrite");
      });
  EXPECT_CALL(*mock_stream, Finish).WillOnce([&]() {
    return sequencer.PushBack("StreamFinish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });

  auto hash = std::make_shared<storage::testing::MockHashFunction>();
  EXPECT_CALL(*hash, Update(::testing::_, ::testing::An<absl::Cord const&>(),
                            ::testing::_))
      .WillRepeatedly(Return(Status{}));

  Request initial_request;
  initial_request.set_upload_id("test-upload-id");
  auto impl = std::make_unique<AsyncWriterConnectionImpl>(
      google::cloud::internal::MakeImmutableOptions(TestOptions()),
      std::move(initial_request), std::move(mock_stream), std::move(hash),
      /*persisted_size=*/0);

  MockFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(mock_factory.AsStdFunction(),
                                   std::move(impl), TestOptions());

  // Buffer is below the high-water mark, so `Write()` returns immediately while
  // the underlying `AsyncWriterConnectionImpl::Write()` is still in flight.
  future<Status> write = connection->Write(TestPayload(1024));
  ASSERT_TRUE(write.is_ready());
  EXPECT_STATUS_OK(write.get());

  // Pop the pending stream write, then destroy the buffered writer before the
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

INSTANTIATE_TEST_SUITE_P(WriteOutcome, WriterConnectionBufferedDestroyTest,
                         ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "WriteSucceeds" : "WriteFails";
                         });

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

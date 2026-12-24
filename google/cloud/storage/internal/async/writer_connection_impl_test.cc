// Copyright 2023 Google LLC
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

// TODO(#16404): Remove deprecation disable include.
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/storage/internal/async/writer_connection_impl.h"
#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/writer.h"
#include "google/cloud/storage/internal/async/write_object.h"
#include "google/cloud/storage/internal/async/writer_connection_buffered.h"
#include "google/cloud/storage/internal/async/writer_connection_resumed.h"
#include "google/cloud/storage/internal/crc32c.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/grpc/object_metadata_parser.h"
#include "google/cloud/storage/internal/hash_function_impl.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_hash_function.h"
#include "google/cloud/internal/status_payload_keys.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/cord.h"
#include <gmock/gmock.h>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

using ::google::cloud::storage::WritePayload;
using ::google::cloud::storage::testing::MockHashFunction;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::An;
using ::testing::HasSubstr;
using ::testing::Pair;
using ::testing::Return;
using ::testing::UnorderedElementsAre;
using ::testing::VariantWith;

using Request = google::storage::v2::BidiWriteObjectRequest;
using Response = google::storage::v2::BidiWriteObjectResponse;
using MockStream =
    ::google::cloud::mocks::MockAsyncStreamingReadWriteRpc<Request, Response>;

auto TestOptions() {
  return google::cloud::internal::MakeImmutableOptions(
      Options{}.set<storage::RestEndpointOption>(
          "https://test-only.p.googleapis.com"));
}

auto MakeTestResponse() {
  Response response;
  response.mutable_resource()->set_size(2048);
  response.mutable_resource()->set_bucket("projects/_/buckets/test-bucket");
  response.mutable_resource()->set_name("test-object");
  return response;
}

auto MakeTestObject() {
  auto object = google::storage::v2::Object{};
  object.set_size(2048);
  object.set_bucket("projects/_/buckets/test-bucket");
  object.set_name("test-object");
  return object;
}

auto MakeRequest() {
  auto request = Request{};
  request.set_upload_id("test-upload-id");
  // We use this field as a canary to verify the request fields are preserved.
  request.mutable_common_object_request_params()->set_encryption_algorithm(
      "test-only-algo");
  return request;
}

TEST(AsyncWriterConnectionTest, Basic) {
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"hk0", "v0"}, {"hk1", "v1"}},
                                   {{"tk0", "v0"}, {"tk1", "v1"}}}));
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(0);
  EXPECT_CALL(*hash, Finish).Times(0);

  AsyncWriterConnectionImpl tested(TestOptions(), MakeRequest(),
                                   std::move(mock), hash, 1024);
  EXPECT_EQ(tested.UploadId(), "test-upload-id");
  EXPECT_THAT(tested.PersistedState(), VariantWith<std::int64_t>(1024));

  auto const metadata = tested.GetRequestMetadata();
  EXPECT_THAT(metadata.headers,
              UnorderedElementsAre(Pair("hk0", "v0"), Pair("hk1", "v1")));
  EXPECT_THAT(metadata.trailers,
              UnorderedElementsAre(Pair("tk0", "v0"), Pair("tk1", "v1")));
}

TEST(AsyncWriterConnectionTest, ResumeFinalized) {
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(0);
  EXPECT_CALL(*hash, Finish).Times(0);

  AsyncWriterConnectionImpl tested(TestOptions(), MakeRequest(),
                                   std::move(mock), hash, MakeTestObject());
  EXPECT_EQ(tested.UploadId(), "test-upload-id");
  EXPECT_THAT(tested.PersistedState(), VariantWith<google::storage::v2::Object>(
                                           IsProtoEqual(MakeTestObject())));
}

TEST(AsyncWriterConnectionTest, Cancel) {
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(2);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(0);
  EXPECT_CALL(*hash, Finish).Times(0);

  AsyncWriterConnectionImpl tested(TestOptions(), MakeRequest(),
                                   std::move(mock), hash, 1024);
  tested.Cancel();
  EXPECT_EQ(tested.UploadId(), "test-upload-id");
  EXPECT_THAT(tested.PersistedState(), VariantWith<std::int64_t>(1024));
}

TEST(AsyncWriterConnectionTest, WriteSimple) {
  auto constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  auto constexpr kWriteCount = 4;
  auto constexpr kChunkCount = 5;
  std::int64_t offset = 3 * kChunk;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .Times(kWriteCount * kChunkCount)
      .WillRepeatedly([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.write_offset(), offset);
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        EXPECT_FALSE(wopt.is_last_message());
        offset += kChunk;
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _))
      .Times(kWriteCount * kChunkCount);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, offset);

  for (int i = 0; i != kWriteCount; ++i) {
    auto response =
        tested->Write(WritePayload(std::string(kChunkCount * kChunk, 'A')));
    for (int j = 0; j != kChunkCount; ++j) {
      auto next = sequencer.PopFrontWithName();
      ASSERT_THAT(next.second, "Write");
      next.first.set_value(true);
    }
    EXPECT_STATUS_OK(response.get());
  }

  tested = {};
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);
}

TEST(AsyncWriterConnectionTest, WriteError) {
  auto constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 0);

  auto response = tested->Write(WritePayload(std::string(kChunk, 'A')));
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(false);  // Detect an error on Write()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(false);  // Return an error from Finish()
  EXPECT_THAT(response.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, UnexpectedWriteFailsWithoutError) {
  auto constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 0);

  auto response = tested->Write(WritePayload(std::string(kChunk, 'A')));
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(false);  // Detect an error on Write()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);  // Return success from Finish()
  EXPECT_THAT(response.get(), StatusIs(StatusCode::kInternal));
}

TEST(AsyncWriterConnectionTest, FinalizeEmpty) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](auto f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  auto object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())))
      << "=" << object->DebugString();

  tested = {};
}

TEST(AsyncWriterConnectionTest, FinalizeFails) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(false);  // Detect an error on Write()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(false);  // Return success from Finish()
  EXPECT_THAT(response.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, UnexpectedFinalizeFailsWithoutError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(false);  // Detect an error on Write()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);  // Return success from Finish()
  EXPECT_THAT(response.get(), StatusIs(StatusCode::kInternal));
}

TEST(AsyncWriterConnectionTest, QueryFinalFails) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&]() {
    return sequencer.PushBack("Read").then([](auto f) {
      if (!f.get()) return std::optional<Response>();
      return std::make_optional(MakeTestResponse());
    });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read");
  next.first.set_value(false);  // Detect an error during Read()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(false);  // Return success from Finish()
  EXPECT_THAT(response.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, UnexpectedQueryFinalFailsWithoutError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&]() {
    return sequencer.PushBack("Read").then([](auto f) {
      if (!f.get()) return std::optional<Response>();
      return std::make_optional(MakeTestResponse());
    });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read");
  next.first.set_value(false);  // Detect an error during Read()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);  // Return success from Finish()
  EXPECT_THAT(response.get(), StatusIs(StatusCode::kInternal));
}

TEST(AsyncWriterConnectionTest, UnexpectedQueryFinalMissingResource) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](auto f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(Response{});
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 0);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(response.get(), StatusIs(StatusCode::kInternal));

  tested = {};
}

TEST(AsyncWriterConnectionTest, FlushEmpty) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read).WillOnce([&]() {
    return sequencer.PushBack("Read").then([](auto f) {
      if (!f.get()) return std::optional<Response>();
      auto response = Response{};
      response.set_persisted_size(16384);
      return std::make_optional(std::move(response));
    });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto flush = tested->Flush(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read");
  next.first.set_value(true);
  EXPECT_THAT(flush.get(), IsOk());

  auto query = tested->Query();
  EXPECT_THAT(query.get(), IsOkAndHolds(16384));

  tested = {};
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);
}

TEST(AsyncWriterConnectionTest, FlushFails) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(false);  // Detect an error on Write()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(false);  // Return error from Finish()
  EXPECT_THAT(response.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, UnexpectedFlushFailsWithoutError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(false);  // Detect an error on Write()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);  // Return success from Finish()
  EXPECT_THAT(response.get(), StatusIs(StatusCode::kInternal));
}

TEST(AsyncWriterConnectionTest, FlushFailsOnRead) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&]() {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::optional<Response>(); });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto flush = tested->Flush(WritePayload{std::string("fake-payload-data")});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read");
  next.first.set_value(false);  // Detect error from Read()

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(false);  // Return error from Finish()
  EXPECT_THAT(flush.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, UnexpectedFlushFailsOnReadWithoutError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&]() {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::optional<Response>(); });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto flush = tested->Flush(WritePayload{std::string("fake-payload-data")});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read");
  next.first.set_value(false);  // Detect error from Read()

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);  // Return success from Finish()
  EXPECT_THAT(flush.get(), StatusIs(StatusCode::kInternal));
}

TEST(AsyncWriterConnectionTest, FlushFailsWithRedirect) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&]() {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::optional<Response>(); });
  });

  google::rpc::Status rpc_status;
  rpc_status.set_code(static_cast<int>(StatusCode::kAborted));
  rpc_status.set_message("redirect");
  google::storage::v2::BidiWriteObjectRedirectedError redirect;
  redirect.mutable_write_handle()->set_handle("redirect-handle");
  redirect.set_routing_token("redirect-token");
  redirect.set_generation(4321);
  (void)rpc_status.add_details()->PackFrom(redirect);
  std::string rpc_status_payload;
  ASSERT_TRUE(rpc_status.SerializeToString(&rpc_status_payload));
  Status status(StatusCode::kAborted, "redirect");
  internal::SetPayload(status, internal::StatusPayloadGrpcProto(),
                       rpc_status_payload);

  EXPECT_CALL(*mock, Finish).WillOnce([&, status] {
    return sequencer.PushBack("Finish").then([s = status](auto f) -> Status {
      if (f.get()) return Status{};
      return s;
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto flush = tested->Flush(WritePayload{std::string("fake-payload-data")});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read");
  next.first.set_value(false);  // Detect error from Read()

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(false);  // Return error from Finish()
  EXPECT_THAT(flush.get(), StatusIs(StatusCode::kAborted));
}

TEST(AsyncWriterConnectionTest, FinalizeAppendableNoChecksum) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](auto f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto request = MakeRequest();
  request.mutable_write_object_spec()->set_appendable(true);
  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), std::move(request), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  auto object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())))
      << "=" << object->DebugString();

  tested = {};
}

TEST(AsyncWriterConnectionTest, FinalizeAppendableWithExpectedChecksum) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), 123456);
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](auto f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto request = MakeRequest();
  request.mutable_write_object_spec()->set_appendable(true);

  auto options = internal::MakeImmutableOptions(
      Options{}.set<storage::UseCrc32cValueOption>(123456));

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      options, std::move(request), std::move(mock), hash, 1024);
  auto response = tested->Finalize(WritePayload{});

  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  auto object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())))
      << "=" << object->DebugString();

  tested = {};
}

TEST(AsyncWriterConnectionTest,
     FinalizeAppendableWithExpectedChecksumFromCurrentOptions) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), 654321);
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](auto f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  // It shouldn't call Finish() because we use kFinalize!
  EXPECT_CALL(*hash, Finish).Times(0);

  auto request = MakeRequest();
  request.mutable_write_object_spec()->set_appendable(true);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), std::move(request), std::move(mock), hash, 1024);

  internal::OptionsSpan span(
      Options{}.set<storage::UseCrc32cValueOption>(654321));
  auto response = tested->Finalize(WritePayload{});

  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  auto object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())))
      << "=" << object->DebugString();

  tested = {};
}

TEST(AsyncWriterConnectionTest,
     FinalizeNonAppendableWithExpectedChecksumFromCurrentOptions) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), 654321);
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](auto f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  // It shouldn't call Finish() because we use kFinalize!
  EXPECT_CALL(*hash, Finish).Times(0);

  auto request = MakeRequest();
  // Ensure it's explicitly not appendable.
  request.mutable_write_object_spec()->set_appendable(false);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), std::move(request), std::move(mock), hash, 1024);

  internal::OptionsSpan span(
      Options{}.set<storage::UseCrc32cValueOption>(654321));
  auto response = tested->Finalize(WritePayload{});

  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  auto object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())))
      << "=" << object->DebugString();

  tested = {};
}

TEST(AsyncWriterConnectionTest,
     FinalizeNonAppendableWithExpectedMD5FromCurrentOptions) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().md5_hash(), "test-md5");
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](auto f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  // It shouldn't call Finish() because we use kFinalize!
  EXPECT_CALL(*hash, Finish).Times(0);

  auto request = MakeRequest();
  // Ensure it's explicitly not appendable.
  request.mutable_write_object_spec()->set_appendable(false);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), std::move(request), std::move(mock), hash, 1024);

  internal::OptionsSpan span(
      Options{}.set<storage::UseMD5ValueOption>("test-md5"));
  auto response = tested->Finalize(WritePayload{});

  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  auto object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())))
      << "=" << object->DebugString();

  tested = {};
}

TEST(AsyncWriterConnectionTest, ResumeWithHandle) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  std::vector<std::string> seen_handles;

  EXPECT_CALL(*mock, Write)
      .Times(1)
      .WillRepeatedly([&](Request const& req, grpc::WriteOptions) {
        EXPECT_TRUE(req.has_append_object_spec());
        EXPECT_TRUE(req.append_object_spec().has_write_handle());
        seen_handles.push_back(
            req.append_object_spec().write_handle().handle());
        return sequencer.PushBack("Write");
      });

  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  google::storage::v2::BidiWriteObjectRequest req;
  req.mutable_append_object_spec()->set_bucket("bucket");
  req.mutable_append_object_spec()->set_object("object");
  req.mutable_append_object_spec()->mutable_write_handle()->set_handle(
      "test-handle");

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), req, std::move(mock), hash, 0);

  auto result = tested->Write(WritePayload("payload"));
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);
  EXPECT_STATUS_OK(result.get());

  ASSERT_EQ(seen_handles.size(), 1);
  EXPECT_EQ(seen_handles[0], "test-handle");
}

TEST(AsyncWriterConnectionTest, CloseEmpty) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&] {
        return sequencer.PushBack("Read1").then([](auto f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(Response{});
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto close = tested->Close(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(close.get(), IsOk());
  tested = {};
}

TEST(AsyncWriterConnectionTest, CloseError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto response = tested->Close(WritePayload{});
  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(false);  // Detect an error on Write()
  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(false);  // Return error from Finish()
  EXPECT_THAT(response.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, CloseMultipleResponsesBeforeEOF) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        EXPECT_TRUE(wopt.is_last_message());
        return sequencer.PushBack("Write");
      });

  // Simulate the scenario where Close() prompts the server to return multiple
  // intermediate response messages before sending EOF. The client should
  // successfully consume all responses and complete Finish() cleanly without
  // hanging.
  EXPECT_CALL(*mock, Read)
      .WillOnce([&] {
        return sequencer.PushBack("Read1").then([](auto f) {
          f.get();
          return std::make_optional(Response{});
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          auto r = Response{};
          r.mutable_write_handle()->set_handle("intermediate-handle");
          return std::make_optional(r);
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Read3").then([](auto f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, 1024);
  auto close = tested->Close(WritePayload{});

  auto next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read2");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Read3");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_THAT(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(close.get(), IsOk());
  tested = {};
}

TEST(AsyncWriterConnectionTest, FlushConsumesIntermediateMessagesBeforeSize) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);

  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });

  // We simulate a scenario where Flush() causes GCS to send
  // multiple responses. The first is an intermediate message (no size).
  // The second is the actual persisted_size response.
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](auto f) {
          f.get();
          auto r = Response{};
          r.mutable_write_handle()->set_handle("intermediate-handle");
          return std::make_optional(r);
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](auto f) {
          f.get();
          auto r = Response{};
          r.set_persisted_size(1024);
          return std::make_optional(r);
        });
      });

  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](auto f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  Request request;
  request.mutable_write_object_spec()->mutable_resource()->set_bucket(
      "test-bucket");
  request.mutable_write_object_spec()->mutable_resource()->set_name(
      "test-object");

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), request, std::move(mock), hash,
      /*persisted_size=*/0);

  auto flush = tested->Flush(WritePayload{std::string("fake-payload")});

  auto next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);

  // The client requests the first read. We satisfy it with the intermediate
  // message.
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);

  // The client requests the second read. We satisfy it with the persisted_size.
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read2");
  next.first.set_value(true);

  // The flush should finally resolve successfully.
  auto result = flush.get();
  EXPECT_STATUS_OK(result);

  tested.reset();
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test Verify that `Flush()` completes on the first response carrying
/// `persisted_size`, even when it is smaller than the bytes sent. Regular
/// buckets only persist 256 KiB multiples until the upload is finalized, and
/// the service sends no further response for the flush.
TEST(AsyncWriterConnectionTest, FlushPersistedSizeLagsExpectedOffset) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        return sequencer.PushBack("Write");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          if (!f.get()) return std::optional<Response>();
          Response response;
          response.set_persisted_size(0);
          return std::make_optional(std::move(response));
        });
      })
      // The service sends nothing else for this flush; a second `Read()` would
      // block until the stream is cancelled.
      .WillRepeatedly([&]() {
        return sequencer.PushBack("UnexpectedExtraRead")
            .then([](future<bool> f) {
              f.get();
              return std::optional<Response>();
            });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);
  // 15,890 bytes matches the 1,000-line payload in `StartBufferedUpload`
  // (`storage_async_samples.cc`); a regular bucket persists none of it.
  future<Status> flush = tested->Flush(WritePayload(std::string(15890, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);

  EXPECT_TRUE(flush.is_ready());
  if (!flush.is_ready()) {
    // Unblock the extra `Read()` and the resulting `Finish()` so a regression
    // fails this test instead of hanging it.
    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "UnexpectedExtraRead");
    next.first.set_value(false);
    next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Finish");
    next.first.set_value(false);
    return;
  }
  EXPECT_THAT(flush.get(), IsOk());
  EXPECT_THAT(tested->PersistedState(), VariantWith<std::int64_t>(0));

  tested.reset();
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test Verify that consecutive `Flush()` calls on one stream each consume
/// exactly the one response the service sends for them, so a lagging
/// `persisted_size` from an earlier flush is never mistaken for a later one.
TEST(AsyncWriterConnectionTest, ConsecutiveFlushesEachReadOneResponse) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .Times(2)
      .WillRepeatedly([&](Request const& request, grpc::WriteOptions) {
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        return sequencer.PushBack("Write");
      });
  // 200 KiB persists nothing; 200 KiB more crosses one 256 KiB boundary.
  auto respond = [&](std::string name, std::int64_t persisted_size) {
    return sequencer.PushBack(std::move(name))
        .then([persisted_size](future<bool> f) {
          if (!f.get()) return std::optional<Response>();
          Response response;
          response.set_persisted_size(persisted_size);
          return std::make_optional(std::move(response));
        });
  };
  EXPECT_CALL(*mock, Read)
      .WillOnce([&] { return respond("Read1", 0); })
      .WillOnce([&] { return respond("Read2", 256 * 1024); });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(2);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> flush1 =
      tested->Flush(WritePayload(std::string(200 * 1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);
  ASSERT_TRUE(flush1.is_ready());
  EXPECT_THAT(flush1.get(), IsOk());
  EXPECT_THAT(tested->PersistedState(), VariantWith<std::int64_t>(0));

  future<Status> flush2 =
      tested->Flush(WritePayload(std::string(200 * 1024, 'A')));
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read2");
  next.first.set_value(true);
  ASSERT_TRUE(flush2.is_ready());
  EXPECT_THAT(flush2.get(), IsOk());
  EXPECT_THAT(tested->PersistedState(), VariantWith<std::int64_t>(256 * 1024));

  tested.reset();
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(AsyncWriterConnectionTest, DestroyWithWriteInFlightSucceeds) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> write = tested->Write(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");

  // Destroy while Write() is still in flight. Finish() must not be called until
  // the in-flight Write() completes.
  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(true);
  EXPECT_THAT(write.get(), IsOk());

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(AsyncWriterConnectionTest, DestroyWithWriteInFlightFails) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> write = tested->Write(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(false);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(false);
  EXPECT_THAT(write.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, DestroyWithFlushWriteInFlight) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).Times(0);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> flush = tested->Flush(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(false);
  EXPECT_THAT(flush.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, DestroyWithFlushReadInFlight) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then([](future<bool> f) {
      if (!f.get()) return std::optional<Response>();
      Response response;
      response.set_persisted_size(1024);
      return std::make_optional(std::move(response));
    });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> flush = tested->Flush(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(true);
  EXPECT_THAT(flush.get(), IsOk());

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(AsyncWriterConnectionTest, DestroyWithFinalizeReadInFlight) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then(
        [](future<bool>) { return std::optional<Response>(); });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).WillOnce(Return(storage::internal::HashValues{}));

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<StatusOr<google::storage::v2::Object>> finalize =
      tested->Finalize(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(false);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(false);
  EXPECT_THAT(finalize.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, DestroyWithCloseReadInFlight) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then(
        [](future<bool>) { return std::optional<Response>(); });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> close = tested->Close(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(false);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(false);
  EXPECT_THAT(close.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, DestroyWithFlushWriteInFlightFinishOk) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).Times(0);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> flush = tested->Flush(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
  EXPECT_THAT(flush.get(), StatusIs(StatusCode::kCancelled));
}

TEST(AsyncWriterConnectionTest, DestroyWithFlushReadWriteHandleOnlyInFlight) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then([](future<bool> f) {
      if (!f.get()) return std::optional<Response>();
      Response response;
      response.mutable_write_handle()->set_handle("refreshed-handle");
      return std::make_optional(std::move(response));
    });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> flush = tested->Flush(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
  EXPECT_THAT(flush.get(), StatusIs(StatusCode::kCancelled));
}

TEST(AsyncWriterConnectionTest, DestroyWithFinalizeWriteInFlightFinishOk) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).Times(0);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish).WillOnce(Return(storage::internal::HashValues{}));

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<StatusOr<google::storage::v2::Object>> finalize =
      tested->Finalize(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
  EXPECT_THAT(finalize.get(), StatusIs(StatusCode::kCancelled));
}

TEST(AsyncWriterConnectionTest, DestroyWithCloseWriteInFlightFinishOk) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).Times(0);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> close = tested->Close(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
  EXPECT_THAT(close.get(), StatusIs(StatusCode::kCancelled));
}

static_assert(!std::is_copy_constructible<AsyncWriterConnectionImpl>::value,
              "copies would share the stream state");
static_assert(!std::is_copy_assignable<AsyncWriterConnectionImpl>::value,
              "copies would share the stream state");

/// @test Destroying the connection cancels the stream, so a pending `Flush()`
/// read normally completes with no response.
TEST(AsyncWriterConnectionTest, DestroyWithFlushReadInFlightReadFails) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then([](future<bool> f) {
      if (!f.get()) return std::optional<Response>();
      Response response;
      response.set_persisted_size(1024);
      return std::make_optional(std::move(response));
    });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> flush = tested->Flush(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(false);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(false);
  EXPECT_THAT(flush.get(), StatusIs(PermanentError().code()));
}

/// @test A `Flush()` response with the object resource completes the
/// operation, so `Finish()` still runs once the connection is destroyed.
TEST(AsyncWriterConnectionTest, FlushReturnsResource) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then([](future<bool> f) {
      if (!f.get()) return std::optional<Response>();
      return std::make_optional(MakeTestResponse());
    });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> flush = tested->Flush(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read");
  next.first.set_value(true);
  EXPECT_THAT(flush.get(), IsOk());
  EXPECT_THAT(
      tested->PersistedState(),
      VariantWith<google::storage::v2::Object>(IsProtoEqual(MakeTestObject())));

  tested.reset();
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test Destroying the connection while `Finish()` is already pending (after
/// a failed `Write()`) does not call `Finish()` again.
TEST(AsyncWriterConnectionTest, DestroyWithFinishInFlight) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> write = tested->Write(WritePayload(std::string(1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");

  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(false);
  EXPECT_THAT(write.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, FinalizeMultiChunk) {
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;
  std::uint32_t constexpr kExpectedCrc32c = 123456;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + kChunk);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + 2 * kChunk);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), kExpectedCrc32c);
        EXPECT_TRUE(request.object_checksums().md5_hash().empty());
        return sequencer.PushBack("Write3");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(3);
  EXPECT_CALL(*hash, Finish)
      .WillOnce(Return(
          storage::internal::HashValues{Crc32cFromProto(kExpectedCrc32c), ""}));

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, kInitialOffset);
  future<StatusOr<google::storage::v2::Object>> response =
      tested->Finalize(WritePayload(std::string(2 * kChunk + 1024, 'A')));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write3");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);

  StatusOr<google::storage::v2::Object> object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())));
  tested.reset();
}

TEST(AsyncWriterConnectionTest,
     FinalizeMultiChunkNonAppendableWithExpectedChecksums) {
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;
  std::uint32_t constexpr kExpectedCrc32c = 654321;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset);
        EXPECT_TRUE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + kChunk);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + 2 * kChunk);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), kExpectedCrc32c);
        EXPECT_EQ(request.object_checksums().md5_hash(), "test-md5");
        return sequencer.PushBack("Write3");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(3);
  EXPECT_CALL(*hash, Finish).Times(0);

  Request request = MakeRequest();
  request.mutable_write_object_spec()->set_appendable(false);
  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), std::move(request), std::move(mock), hash, kInitialOffset);

  internal::OptionsSpan span(
      Options{}
          .set<storage::UseCrc32cValueOption>(kExpectedCrc32c)
          .set<storage::UseMD5ValueOption>("test-md5"));
  future<StatusOr<google::storage::v2::Object>> response =
      tested->Finalize(WritePayload(std::string(2 * kChunk + 1024, 'A')));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write3");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);

  StatusOr<google::storage::v2::Object> object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())));
  tested.reset();
}

TEST(AsyncWriterConnectionTest,
     FinalizeMultiChunkAppendableWithExpectedChecksum) {
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;
  std::uint32_t constexpr kExpectedCrc32c = 123456;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset);
        EXPECT_TRUE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + kChunk);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + 2 * kChunk);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), kExpectedCrc32c);
        EXPECT_TRUE(request.object_checksums().md5_hash().empty());
        return sequencer.PushBack("Write3");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(3);
  EXPECT_CALL(*hash, Finish).Times(0);

  Request request = MakeRequest();
  request.mutable_write_object_spec()->set_appendable(true);
  google::cloud::internal::ImmutableOptions options =
      internal::MakeImmutableOptions(
          Options{}.set<storage::UseCrc32cValueOption>(kExpectedCrc32c));
  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      std::move(options), std::move(request), std::move(mock), hash,
      kInitialOffset);

  future<StatusOr<google::storage::v2::Object>> response =
      tested->Finalize(WritePayload(std::string(2 * kChunk + 1024, 'A')));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write3");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);

  StatusOr<google::storage::v2::Object> object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())));
  tested.reset();
}

TEST(AsyncWriterConnectionTest, FinalizeExactChunkBoundary) {
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;
  std::uint32_t constexpr kExpectedCrc32c = 123456;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), kExpectedCrc32c);
        EXPECT_TRUE(request.object_checksums().md5_hash().empty());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write1");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  EXPECT_CALL(*hash, Finish)
      .WillOnce(Return(
          storage::internal::HashValues{Crc32cFromProto(kExpectedCrc32c), ""}));

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, kInitialOffset);
  future<StatusOr<google::storage::v2::Object>> response =
      tested->Finalize(WritePayload(std::string(kChunk, 'A')));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);

  StatusOr<google::storage::v2::Object> object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())));
  tested.reset();
}

TEST(AsyncWriterConnectionTest, FinalizeMultiChunkExactBoundary) {
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;
  std::uint32_t constexpr kExpectedCrc32c = 123456;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + kChunk);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), kExpectedCrc32c);
        EXPECT_TRUE(request.object_checksums().md5_hash().empty());
        return sequencer.PushBack("Write2");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(2);
  EXPECT_CALL(*hash, Finish)
      .WillOnce(Return(
          storage::internal::HashValues{Crc32cFromProto(kExpectedCrc32c), ""}));

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, kInitialOffset);
  future<StatusOr<google::storage::v2::Object>> response =
      tested->Finalize(WritePayload(std::string(2 * kChunk, 'A')));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);

  StatusOr<google::storage::v2::Object> object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())));
  tested.reset();
}

TEST(AsyncWriterConnectionTest, FinalizeMultiChunkAppendableWithoutChecksum) {
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset);
        EXPECT_TRUE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_EQ(request.common_object_request_params().encryption_algorithm(),
                  "test-only-algo");
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + kChunk);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + 2 * kChunk);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write3");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          if (!f.get()) return std::optional<Response>();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(3);
  EXPECT_CALL(*hash, Finish).Times(0);

  Request request = MakeRequest();
  request.mutable_write_object_spec()->set_appendable(true);
  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), std::move(request), std::move(mock), hash, kInitialOffset);

  future<StatusOr<google::storage::v2::Object>> response =
      tested->Finalize(WritePayload(std::string(2 * kChunk + 1024, 'A')));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write3");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read1");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Read2");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(true);

  StatusOr<google::storage::v2::Object> object = response.get();
  EXPECT_THAT(object, IsOkAndHolds(IsProtoEqual(MakeTestObject())));
  tested.reset();
}

TEST(AsyncWriterConnectionTest, DestroyWithFinalizeMultiChunkInFlight) {
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + kChunk);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      });
  EXPECT_CALL(*mock, Read).Times(0);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(2);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, kInitialOffset);

  future<StatusOr<google::storage::v2::Object>> finalize =
      tested->Finalize(WritePayload(std::string(2 * kChunk + 1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");

  // Destroy while chunk 1 is in flight. Finish() must wait until the in-flight
  // multi-chunk Finalize() completes.
  tested.reset();
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write2");
  EXPECT_TRUE(sequencer.empty());

  next.first.set_value(false);
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(false);
  EXPECT_THAT(finalize.get(), StatusIs(PermanentError().code()));
}

TEST(AsyncWriterConnectionTest, FinalizeMultiChunkFailsMidStream) {
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), kInitialOffset + kChunk);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      });
  EXPECT_CALL(*mock, Read).Times(0);
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      if (f.get()) return Status{};
      return PermanentError();
    });
  });
  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(2);
  EXPECT_CALL(*hash, Finish).Times(0);

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, kInitialOffset);

  future<StatusOr<google::storage::v2::Object>> finalize =
      tested->Finalize(WritePayload(std::string(2 * kChunk + 1024, 'A')));
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write2");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Finish");
  next.first.set_value(false);
  EXPECT_THAT(finalize.get(), StatusIs(PermanentError().code()));
  tested.reset();
}

namespace {

// Arbitrary non-zero CRC32C returned by `MockHashFunction::Finish()`.
std::uint32_t constexpr kTestCrc32c = 123456;

// These mocks dispatch the next RPC inline. Waiting for an absent step would
// hang the test if an operation were rejected instead of dispatched.
void CompleteStep(AsyncSequencer<bool>& sequencer, std::string_view expected,
                  bool result) {
  ASSERT_FALSE(sequencer.empty()) << "Missing RPC: " << expected;
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, expected);
  next.first.set_value(result);
}

enum class WriterOp { kWrite, kFlush, kFinalize, kClose };

std::string_view WriterOpName(WriterOp op) {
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

future<Status> InvokeOpStatus(storage::AsyncWriterConnection& conn, WriterOp op,
                              WritePayload payload) {
  switch (op) {
    case WriterOp::kWrite:
      return conn.Write(std::move(payload));
    case WriterOp::kFlush:
      return conn.Flush(std::move(payload));
    case WriterOp::kFinalize:
      return conn.Finalize(std::move(payload))
          .then([](future<StatusOr<google::storage::v2::Object>> f) {
            return f.get().status();
          });
    case WriterOp::kClose:
      return conn.Close(std::move(payload));
  }
  return make_ready_future(Status{});
}

enum class ActivePhase {
  kWriteSingleChunk,
  kWriteMultiChunk,
  kFlushWritePhase,
  kFlushReadPhase,
};

struct OverlapCase {
  std::string name;
  ActivePhase active;
  WriterOp overlapping;
};

std::vector<OverlapCase> MakeOverlapCases() {
  std::vector<OverlapCase> cases;
  std::pair<ActivePhase, std::string_view> const phases[] = {
      {ActivePhase::kWriteSingleChunk, "WriteSingleChunk"},
      {ActivePhase::kWriteMultiChunk, "WriteMultiChunk"},
      {ActivePhase::kFlushWritePhase, "FlushWritePhase"},
      {ActivePhase::kFlushReadPhase, "FlushReadPhase"},
  };
  WriterOp const ops[] = {WriterOp::kWrite, WriterOp::kFlush,
                          WriterOp::kFinalize, WriterOp::kClose};
  for (auto const& [phase, phase_name] : phases) {
    for (WriterOp const op : ops) {
      cases.push_back(
          {std::string(phase_name) + "Then" + std::string(WriterOpName(op)),
           phase, op});
    }
  }
  return cases;
}

class AsyncWriterConnectionImplOverlapTest
    : public ::testing::TestWithParam<OverlapCase> {};

/// @test Verify overlapping operations on `AsyncWriterConnectionImpl` are
/// rejected with `FAILED_PRECONDITION` without issuing extra RPCs or mutating
/// transport state, and that subsequent operations succeed once the in-flight
/// operation completes.
TEST_P(AsyncWriterConnectionImplOverlapTest, RejectsOverlapAndRecovers) {
  OverlapCase const& param = GetParam();
  std::int64_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  std::int64_t constexpr kInitialOffset = 1024;
  std::int64_t const first_payload_size =
      param.active == ActivePhase::kWriteMultiChunk ? kChunk + 1024 : 1024;
  std::int64_t constexpr kFollowUpSize = 256;
  bool const finish_with_close = param.overlapping == WriterOp::kClose;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);

  int const first_writes =
      param.active == ActivePhase::kWriteMultiChunk ? 2 : 1;
  int write_count = 0;
  EXPECT_CALL(*mock, Write)
      .Times(first_writes + 2)
      .WillRepeatedly([&](Request const& request, grpc::WriteOptions) {
        int const index = write_count++;
        if (index == 0) {
          EXPECT_EQ(request.write_offset(), kInitialOffset);
          EXPECT_TRUE(request.has_upload_id());
        } else if (index == first_writes) {
          // Follow-up write must start at the exact offset produced by the
          // first operation and keep `upload_id` cleared, verifying the
          // rejected overlap did not mutate `offset_` or reset
          // `first_request_`.
          EXPECT_EQ(request.write_offset(),
                    kInitialOffset + first_payload_size);
          EXPECT_FALSE(request.has_upload_id());
        } else if (index == first_writes + 1) {
          EXPECT_EQ(request.write_offset(),
                    kInitialOffset + first_payload_size + kFollowUpSize);
          EXPECT_FALSE(request.has_upload_id());
        }
        return sequencer.PushBack("Write" + std::to_string(index + 1));
      });

  bool const active_is_flush = param.active == ActivePhase::kFlushWritePhase ||
                               param.active == ActivePhase::kFlushReadPhase;
  int const expected_reads =
      (active_is_flush ? 1 : 0) + (finish_with_close ? 1 : 2);
  int read_count = 0;
  EXPECT_CALL(*mock, Read)
      .Times(expected_reads)
      .WillRepeatedly([&]() -> future<std::optional<Response>> {
        int const index = read_count++;
        return sequencer.PushBack("Read" + std::to_string(index + 1))
            .then([index, active_is_flush, finish_with_close,
                   persisted = kInitialOffset + first_payload_size](
                      future<bool> f) -> std::optional<Response> {
              f.get();
              if (active_is_flush && index == 0) {
                Response response;
                response.set_persisted_size(persisted);
                return response;
              }
              if (!finish_with_close && index == (active_is_flush ? 1 : 0)) {
                return MakeTestResponse();
              }
              return std::nullopt;
            });
      });

  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then(
        [](future<bool> f) { return f.get() ? Status{} : PermanentError(); });
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _))
      .Times(first_writes + 2);
  if (finish_with_close) {
    EXPECT_CALL(*hash, Finish).Times(0);
  } else {
    EXPECT_CALL(*hash, Finish)
        .WillOnce(Return(
            storage::internal::HashValues{Crc32cFromProto(kTestCrc32c), ""}));
  }

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash, kInitialOffset);

  future<Status> in_flight =
      active_is_flush
          ? tested->Flush(WritePayload(std::string(first_payload_size, 'A')))
          : tested->Write(WritePayload(std::string(first_payload_size, 'A')));

  ASSERT_FALSE(sequencer.empty()) << "Missing RPC: Write1";
  std::pair<promise<bool>, std::string> pending = sequencer.PopFrontWithName();
  ASSERT_EQ(pending.second, "Write1");
  if (param.active == ActivePhase::kWriteMultiChunk) {
    pending.first.set_value(true);
    ASSERT_FALSE(sequencer.empty()) << "Missing RPC: Write2";
    pending = sequencer.PopFrontWithName();
    ASSERT_EQ(pending.second, "Write2");
  } else if (param.active == ActivePhase::kFlushReadPhase) {
    pending.first.set_value(true);
    ASSERT_FALSE(sequencer.empty()) << "Missing RPC: Read1";
    pending = sequencer.PopFrontWithName();
    ASSERT_EQ(pending.second, "Read1");
  }

  future<Status> rejected = InvokeOpStatus(*tested, param.overlapping,
                                           WritePayload(std::string(512, 'Z')));
  ASSERT_TRUE(rejected.is_ready());
  EXPECT_THAT(
      rejected.get(),
      StatusIs(
          StatusCode::kFailedPrecondition,
          AllOf(HasSubstr(std::string(WriterOpName(param.overlapping)) + "()"),
                HasSubstr("while another operation is in flight"))));
  EXPECT_TRUE(sequencer.empty());

  // Snapshot getters remain callable while an operation is in flight.
  EXPECT_EQ(tested->UploadId(), "test-upload-id");
  EXPECT_THAT(tested->PersistedState(),
              VariantWith<std::int64_t>(kInitialOffset));
  EXPECT_EQ(tested->WriteHandle(), std::nullopt);
  EXPECT_THAT(tested->Query().get(), IsOkAndHolds(kInitialOffset));

  pending.first.set_value(true);
  if (param.active == ActivePhase::kFlushWritePhase) {
    ASSERT_FALSE(sequencer.empty()) << "Missing RPC: Read1";
    std::pair<promise<bool>, std::string> read = sequencer.PopFrontWithName();
    ASSERT_EQ(read.second, "Read1");
    read.first.set_value(true);
  }
  ASSERT_TRUE(in_flight.is_ready());
  EXPECT_THAT(in_flight.get(), IsOk());

  future<Status> follow_up =
      tested->Write(WritePayload(std::string(kFollowUpSize, 'B')));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(
      sequencer, "Write" + std::to_string(first_writes + 1), true));
  ASSERT_TRUE(follow_up.is_ready());
  EXPECT_THAT(follow_up.get(), IsOk());

  future<Status> terminal =
      finish_with_close
          ? tested->Close(WritePayload{})
          : InvokeOpStatus(*tested, WriterOp::kFinalize, WritePayload{});
  ASSERT_NO_FATAL_FAILURE(CompleteStep(
      sequencer, "Write" + std::to_string(first_writes + 2), true));
  if (!finish_with_close) {
    ASSERT_NO_FATAL_FAILURE(
        CompleteStep(sequencer, active_is_flush ? "Read2" : "Read1", true));
    ASSERT_NO_FATAL_FAILURE(
        CompleteStep(sequencer, active_is_flush ? "Read3" : "Read2", true));
  } else {
    ASSERT_NO_FATAL_FAILURE(
        CompleteStep(sequencer, active_is_flush ? "Read2" : "Read1", true));
  }
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Finish", true));
  ASSERT_TRUE(terminal.is_ready());
  EXPECT_THAT(terminal.get(), IsOk());
}

INSTANTIATE_TEST_SUITE_P(OverlapMatrix, AsyncWriterConnectionImplOverlapTest,
                         ::testing::ValuesIn(MakeOverlapCases()),
                         [](::testing::TestParamInfo<OverlapCase> const& info) {
                           return info.param.name;
                         });

struct RpcStep {
  std::string_view name;
  bool value;
};

struct TerminalCase {
  std::string name;
  WriterOp initial_op;
  std::vector<RpcStep> steps;
  // Index of the step to pause on (popped from `sequencer` without resolving)
  // before issuing the rejected operation, or `steps.size()` to complete the
  // initial operation before rejecting.
  std::size_t pause_at;
  bool expect_in_flight;
  bool finish_ok;
  WriterOp rejected;
};

std::vector<TerminalCase> MakeTerminalCases() {
  struct StateSpec {
    std::string_view name;
    WriterOp initial_op;
    std::vector<RpcStep> steps;
    std::size_t pause_at;
    bool expect_in_flight;
    bool finish_ok;
  };
  std::vector<StateSpec> const specs = {
      {"FinalizeWritePhase",
       WriterOp::kFinalize,
       {{"Write", true}, {"Read1", true}, {"Read2", true}, {"Finish", true}},
       0,
       true,
       true},
      {"FinalizeReadPhase",
       WriterOp::kFinalize,
       {{"Write", true}, {"Read1", true}, {"Read2", true}, {"Finish", true}},
       1,
       true,
       true},
      {"FinalizeFinishPhase",
       WriterOp::kFinalize,
       {{"Write", true}, {"Read1", true}, {"Read2", true}, {"Finish", true}},
       3,
       false,
       true},
      {"FinalizeCompletedOk",
       WriterOp::kFinalize,
       {{"Write", true}, {"Read1", true}, {"Read2", true}, {"Finish", true}},
       4,
       false,
       true},
      {"FinalizeCompletedError",
       WriterOp::kFinalize,
       {{"Write", true}, {"Read1", true}, {"Read2", true}, {"Finish", false}},
       4,
       false,
       false},
      {"CloseWritePhase",
       WriterOp::kClose,
       {{"Write", true}, {"Read1", true}, {"Finish", true}},
       0,
       true,
       true},
      {"CloseReadPhase",
       WriterOp::kClose,
       {{"Write", true}, {"Read1", true}, {"Finish", true}},
       1,
       true,
       true},
      {"CloseFinishPhase",
       WriterOp::kClose,
       {{"Write", true}, {"Read1", true}, {"Finish", true}},
       2,
       false,
       true},
      {"CloseCompletedOk",
       WriterOp::kClose,
       {{"Write", true}, {"Read1", true}, {"Finish", true}},
       3,
       false,
       true},
      {"CloseCompletedError",
       WriterOp::kClose,
       {{"Write", true}, {"Read1", true}, {"Finish", false}},
       3,
       false,
       false},
      {"WriteFailedFinishPending",
       WriterOp::kWrite,
       {{"Write", false}, {"Finish", false}},
       1,
       false,
       false},
      {"WriteFailedFinishDone",
       WriterOp::kWrite,
       {{"Write", false}, {"Finish", false}},
       2,
       false,
       false},
      {"FlushFailedFinishPending",
       WriterOp::kFlush,
       {{"Write", false}, {"Finish", false}},
       1,
       false,
       false},
      {"FlushFailedFinishDone",
       WriterOp::kFlush,
       {{"Write", false}, {"Finish", false}},
       2,
       false,
       false},
      {"FlushReadFailedFinishPending",
       WriterOp::kFlush,
       {{"Write", true}, {"Read1", false}, {"Finish", false}},
       2,
       false,
       false},
      {"FlushReadFailedFinishDone",
       WriterOp::kFlush,
       {{"Write", true}, {"Read1", false}, {"Finish", false}},
       3,
       false,
       false},
  };
  WriterOp const ops[] = {WriterOp::kWrite, WriterOp::kFlush,
                          WriterOp::kFinalize, WriterOp::kClose};
  std::vector<TerminalCase> cases;
  for (StateSpec const& spec : specs) {
    for (WriterOp const op : ops) {
      cases.push_back(
          {std::string(spec.name) + "Then" + std::string(WriterOpName(op)),
           spec.initial_op, spec.steps, spec.pause_at, spec.expect_in_flight,
           spec.finish_ok, op});
    }
  }
  return cases;
}

void ExpectTerminalStreamReads(MockStream& mock,
                               AsyncSequencer<bool>& sequencer,
                               WriterOp initial_op, bool expects_read) {
  if (!expects_read) {
    EXPECT_CALL(mock, Read).Times(0);
    return;
  }
  if (initial_op == WriterOp::kFinalize) {
    EXPECT_CALL(mock, Read)
        .WillOnce([&] {
          return sequencer.PushBack("Read1").then([](future<bool> f) {
            f.get();
            return std::make_optional(MakeTestResponse());
          });
        })
        .WillOnce([&] {
          return sequencer.PushBack("Read2").then([](future<bool> f) {
            f.get();
            return std::optional<Response>();
          });
        });
    return;
  }
  EXPECT_CALL(mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read1").then([](future<bool> f) {
      f.get();
      return std::optional<Response>();
    });
  });
}

class AsyncWriterConnectionImplTerminalTest
    : public ::testing::TestWithParam<TerminalCase> {};

/// @test Verify operations issued while a terminal operation is in flight or
/// after the stream has entered `Finish()` fail immediately with
/// `FAILED_PRECONDITION`, without extra RPCs or hash updates, while snapshot
/// getters continue to work.
TEST_P(AsyncWriterConnectionImplTerminalTest, RejectsPostTerminalAndFailedOps) {
  TerminalCase const& param = GetParam();
  bool const finish_already_done = param.pause_at == param.steps.size();

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  ON_CALL(*mock, Write).WillByDefault([] { return make_ready_future(false); });
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("Write");
  });
  bool const expects_read =
      param.steps.size() >= 2 && param.steps[1].name == "Read1";
  ExpectTerminalStreamReads(*mock, sequencer, param.initial_op, expects_read);
  // A second Finish() must fail its call count, not throw on an invalid
  // default future during teardown.
  ON_CALL(*mock, Finish).WillByDefault([] {
    return make_ready_future(PermanentError());
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then(
        [](future<bool> f) { return f.get() ? Status{} : PermanentError(); });
  });
  if (finish_already_done) {
    EXPECT_CALL(*mock, GetRequestMetadata)
        .WillOnce(Return(RpcMetadata{{{"hk", "hv"}}, {{"tk", "tv"}}}));
  }

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  if (param.initial_op == WriterOp::kFinalize) {
    EXPECT_CALL(*hash, Finish)
        .WillOnce(Return(
            storage::internal::HashValues{Crc32cFromProto(kTestCrc32c), ""}));
  } else {
    EXPECT_CALL(*hash, Finish).Times(0);
  }

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);
  future<Status> first_op = InvokeOpStatus(*tested, param.initial_op,
                                           WritePayload(std::string(512, 'A')));

  for (std::size_t i = 0; i < param.pause_at; ++i) {
    ASSERT_NO_FATAL_FAILURE(
        CompleteStep(sequencer, param.steps[i].name, param.steps[i].value));
  }
  std::optional<promise<bool>> paused;
  if (!finish_already_done) {
    ASSERT_FALSE(sequencer.empty())
        << "Missing RPC: " << param.steps[param.pause_at].name;
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, param.steps[param.pause_at].name);
    paused = std::move(next.first);
  } else {
    ASSERT_TRUE(first_op.is_ready());
    EXPECT_THAT(first_op.get(), param.finish_ok
                                    ? StatusIs(StatusCode::kOk)
                                    : StatusIs(PermanentError().code()));
  }

  future<Status> rejected = InvokeOpStatus(*tested, param.rejected,
                                           WritePayload(std::string(128, 'Z')));
  ASSERT_TRUE(rejected.is_ready());
  std::string const expected_reason =
      param.expect_in_flight ? "while another operation is in flight"
                             : "on a finished stream";
  EXPECT_THAT(
      rejected.get(),
      StatusIs(
          StatusCode::kFailedPrecondition,
          AllOf(HasSubstr(std::string(WriterOpName(param.rejected)) + "()"),
                HasSubstr(expected_reason))));
  EXPECT_TRUE(sequencer.empty());

  // Snapshot getters remain callable in every state; GetRequestMetadata() is
  // verified once after Finish() completes per AsyncStreamingReadWriteRpc.
  EXPECT_EQ(tested->UploadId(), "test-upload-id");
  bool const finalize_read1_completed =
      param.initial_op == WriterOp::kFinalize && param.pause_at >= 2;
  if (finalize_read1_completed) {
    EXPECT_THAT(tested->PersistedState(),
                VariantWith<google::storage::v2::Object>(
                    IsProtoEqual(MakeTestObject())));
    EXPECT_THAT(tested->Query().get(), IsOkAndHolds(MakeTestObject().size()));
  } else {
    EXPECT_THAT(tested->PersistedState(), VariantWith<std::int64_t>(0));
    EXPECT_THAT(tested->Query().get(), IsOkAndHolds(0));
  }
  EXPECT_EQ(tested->WriteHandle(), std::nullopt);
  if (finish_already_done) {
    RpcMetadata const metadata = tested->GetRequestMetadata();
    EXPECT_THAT(metadata.headers, UnorderedElementsAre(Pair("hk", "hv")));
    EXPECT_THAT(metadata.trailers, UnorderedElementsAre(Pair("tk", "tv")));
  }

  if (paused.has_value()) {
    paused->set_value(param.steps[param.pause_at].value);
    for (std::size_t i = param.pause_at + 1; i < param.steps.size(); ++i) {
      ASSERT_NO_FATAL_FAILURE(
          CompleteStep(sequencer, param.steps[i].name, param.steps[i].value));
    }
    ASSERT_TRUE(first_op.is_ready());
    EXPECT_THAT(first_op.get(), param.finish_ok
                                    ? StatusIs(StatusCode::kOk)
                                    : StatusIs(PermanentError().code()));
  }
}

INSTANTIATE_TEST_SUITE_P(
    TerminalMatrix, AsyncWriterConnectionImplTerminalTest,
    ::testing::ValuesIn(MakeTerminalCases()),
    [](::testing::TestParamInfo<TerminalCase> const& info) {
      return info.param.name;
    });

/// @test Verify an appendable `AsyncWriterConnectionImpl` constructed with an
/// `Object` `persisted_state_` still allows `Write()`, `Flush()`, and
/// `Finalize()`.
TEST(AsyncWriterConnectionTest, AppendableOpenAllowsWriteFlushAndFinalize) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.write_offset(), 2048);
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.write_offset(), 2560);
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.write_offset(), 3072);
        EXPECT_TRUE(request.finish_write());
        return sequencer.PushBack("Write3");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&] {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          f.get();
          Response response;
          response.set_persisted_size(3072);
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Read3").then([](future<bool> f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then(
        [](future<bool> f) { return f.get() ? Status{} : PermanentError(); });
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(3);
  EXPECT_CALL(*hash, Finish).Times(0);

  Request request = MakeRequest();
  request.mutable_write_object_spec()->set_appendable(true);
  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), std::move(request), std::move(mock), hash,
      MakeTestObject());

  future<Status> write = tested->Write(WritePayload(std::string(512, 'A')));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Write1", true));
  ASSERT_TRUE(write.is_ready());
  EXPECT_THAT(write.get(), IsOk());

  future<Status> flush = tested->Flush(WritePayload(std::string(512, 'B')));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Write2", true));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Read1", true));
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), IsOk());

  future<StatusOr<google::storage::v2::Object>> finalized =
      tested->Finalize(WritePayload{});
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Write3", true));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Read2", true));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Read3", true));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Finish", true));
  ASSERT_TRUE(finalized.is_ready());
  EXPECT_THAT(finalized.get(), IsOkAndHolds(IsProtoEqual(MakeTestObject())));
}

/// @test Verify an appendable stream stays open when a flush reports a
/// resource. The first message was already sent when the stream was opened.
TEST(AsyncWriterConnectionTest, FlushReturnsResourceAllowsFollowUpWrite) {
  Request request;
  request.mutable_write_object_spec()->set_appendable(true);
  Response response = MakeTestResponse();
  response.mutable_resource()->set_size(1024);
  response.mutable_write_handle()->set_handle("open-handle");

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([](Request const& write_request, grpc::WriteOptions) {
        EXPECT_EQ(write_request.write_offset(), 0);
        EXPECT_FALSE(write_request.has_write_object_spec());
        EXPECT_TRUE(write_request.flush());
        return make_ready_future(true);
      })
      .WillOnce([](Request const& write_request, grpc::WriteOptions) {
        EXPECT_EQ(write_request.write_offset(), 1024);
        EXPECT_FALSE(write_request.flush());
        return make_ready_future(true);
      });
  EXPECT_CALL(*mock, Read).WillOnce([response] {
    return make_ready_future(std::make_optional(response));
  });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(2);

  AsyncWriterConnectionImpl tested(TestOptions(), std::move(request),
                                   std::move(mock), hash, /*persisted_size=*/0,
                                   /*first_request=*/false);

  future<Status> flush = tested.Flush(WritePayload(std::string(1024, 'A')));
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), IsOk());
  EXPECT_THAT(tested.PersistedState(), VariantWith<google::storage::v2::Object>(
                                           IsProtoEqual(response.resource())));

  future<Status> write = tested.Write(WritePayload(std::string(512, 'B')));
  ASSERT_TRUE(write.is_ready());
  EXPECT_THAT(write.get(), IsOk());
}

/// @test Verify a handle refresh alone does not acknowledge a flush, so the
/// connection rejects an overlapping write until the read carrying the
/// persisted size completes.
TEST(AsyncWriterConnectionTest, FlushHandleOnlyRejectsOverlap) {
  promise<std::optional<Response>> acknowledgement;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  ON_CALL(*mock, Write).WillByDefault([] { return make_ready_future(false); });
  EXPECT_CALL(*mock, Write).WillOnce([] { return make_ready_future(true); });
  EXPECT_CALL(*mock, Read)
      .WillOnce([] {
        Response handle;
        handle.mutable_write_handle()->set_handle("refreshed-handle");
        return make_ready_future(std::make_optional(std::move(handle)));
      })
      .WillOnce([&] { return acknowledgement.get_future(); });
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  AsyncWriterConnectionImpl tested(TestOptions(), MakeRequest(),
                                   std::move(mock), hash, /*persisted_size=*/0);

  future<Status> flush = tested.Flush({});
  ASSERT_FALSE(flush.is_ready());
  ASSERT_TRUE(tested.WriteHandle().has_value());
  EXPECT_EQ(tested.WriteHandle()->handle(), "refreshed-handle");

  future<Status> rejected = tested.Write(WritePayload(std::string("x")));
  ASSERT_TRUE(rejected.is_ready());
  EXPECT_THAT(rejected.get(), StatusIs(StatusCode::kFailedPrecondition));

  Response response;
  response.set_persisted_size(0);
  acknowledgement.set_value(std::move(response));
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), IsOk());
}

/// @test Verify chaining `Flush()` and `Finalize()` directly inside `Write()`
/// and `Flush()` `.then()` success continuations succeeds because
/// `CompleteOpLocked()` decrements `in_flight_` before returning.
TEST(AsyncWriterConnectionTest, ChainedOpFromCallbackSucceeds) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Write)
      .WillOnce([&](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write3");
      });
  EXPECT_CALL(*mock, Read)
      .WillOnce([&] {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          f.get();
          Response response;
          response.set_persisted_size(1024);
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::make_optional(MakeTestResponse());
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Read3").then([](future<bool> f) {
          f.get();
          return std::optional<Response>();
        });
      });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then(
        [](future<bool> f) { return f.get() ? Status{} : PermanentError(); });
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(3);
  EXPECT_CALL(*hash, Finish)
      .WillOnce(Return(
          storage::internal::HashValues{Crc32cFromProto(kTestCrc32c), ""}));

  auto conn = std::make_shared<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<StatusOr<google::storage::v2::Object>> chained =
      conn->Write(WritePayload(std::string(512, 'A')))
          .then([conn](future<Status> f) -> future<Status> {
            Status status = f.get();
            if (!status.ok()) return make_ready_future(std::move(status));
            return conn->Flush(WritePayload(std::string(512, 'B')));
          })
          .then([conn](future<Status> f)
                    -> future<StatusOr<google::storage::v2::Object>> {
            Status status = f.get();
            if (!status.ok()) {
              return make_ready_future(
                  StatusOr<google::storage::v2::Object>(std::move(status)));
            }
            return conn->Finalize(WritePayload{});
          });

  for (std::string_view const expected :
       {"Write1", "Write2", "Read1", "Write3", "Read2", "Read3", "Finish"}) {
    ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, expected, true));
  }
  ASSERT_TRUE(chained.is_ready());
  EXPECT_THAT(chained.get(), IsOkAndHolds(IsProtoEqual(MakeTestObject())));
}

/// @test Verify synchronous re-entrancy inside `StreamingRpc::Write()` rejects
/// overlapping `Flush()` and `Close()` calls with `FAILED_PRECONDITION` because
/// `++in_flight_` happens before unlocking `mu_`.
TEST(AsyncWriterConnectionTest, ReentrantFlushAndCloseDuringRpcWriteRejected) {
  AsyncSequencer<bool> sequencer;
  std::unique_ptr<AsyncWriterConnectionImpl> tested;
  future<Status> reentrant_flush;
  future<Status> reentrant_close;

  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  ON_CALL(*mock, Write).WillByDefault([] { return make_ready_future(false); });
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    reentrant_flush = tested->Flush({});
    reentrant_close = tested->Close({});
    return sequencer.PushBack("Write1");
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then(
        [](future<bool> f) { return f.get() ? Status{} : PermanentError(); });
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

  tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  future<Status> write = tested->Write(WritePayload(std::string(512, 'A')));
  ASSERT_TRUE(reentrant_flush.valid());
  ASSERT_TRUE(reentrant_flush.is_ready());
  EXPECT_THAT(
      reentrant_flush.get(),
      StatusIs(StatusCode::kFailedPrecondition,
               AllOf(HasSubstr("Flush()"),
                     HasSubstr("while another operation is in flight"))));
  ASSERT_TRUE(reentrant_close.valid());
  ASSERT_TRUE(reentrant_close.is_ready());
  EXPECT_THAT(
      reentrant_close.get(),
      StatusIs(StatusCode::kFailedPrecondition,
               AllOf(HasSubstr("Close()"),
                     HasSubstr("while another operation is in flight"))));

  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Write1", true));
  ASSERT_TRUE(write.is_ready());
  EXPECT_THAT(write.get(), IsOk());

  tested.reset();
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Finish", true));
}

class AsyncWriterConnectionImplConcurrentAdmissionTest
    : public ::testing::TestWithParam<WriterOp> {};

/// @test Verify two threads racing `Write()` against another operation on an
/// idle `AsyncWriterConnectionImpl` admit exactly one RPC and reject the loser
/// with `FAILED_PRECONDITION` naming the losing operation.
TEST_P(AsyncWriterConnectionImplConcurrentAdmissionTest, AdmitsExactlyOne) {
  WriterOp const second_op = GetParam();
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  ON_CALL(*mock, Write).WillByDefault([] { return make_ready_future(false); });
  EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
    return sequencer.PushBack("FirstWrite");
  });
  if (second_op == WriterOp::kFinalize) {
    EXPECT_CALL(*mock, Read)
        .Times(::testing::AtMost(2))
        .WillOnce([&] {
          return sequencer.PushBack("FirstRead1").then([](future<bool> f) {
            f.get();
            return std::make_optional(MakeTestResponse());
          });
        })
        .WillOnce([&] {
          return sequencer.PushBack("FirstRead2").then([](future<bool> f) {
            f.get();
            return std::optional<Response>();
          });
        });
  } else if (second_op == WriterOp::kFlush || second_op == WriterOp::kClose) {
    EXPECT_CALL(*mock, Read).Times(::testing::AtMost(1)).WillOnce([&] {
      return sequencer.PushBack("FirstRead1")
          .then([second_op](future<bool> f) -> std::optional<Response> {
            f.get();
            if (second_op == WriterOp::kFlush) {
              Response response;
              response.set_persisted_size(256);
              return response;
            }
            return std::nullopt;
          });
    });
  } else {
    EXPECT_CALL(*mock, Read).Times(0);
  }
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then(
        [](future<bool> f) { return f.get() ? Status{} : PermanentError(); });
  });

  auto hash = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);
  if (second_op == WriterOp::kFinalize) {
    EXPECT_CALL(*hash, Finish)
        .Times(::testing::AtMost(1))
        .WillRepeatedly(Return(
            storage::internal::HashValues{Crc32cFromProto(kTestCrc32c), ""}));
  } else {
    EXPECT_CALL(*hash, Finish).Times(0);
  }

  auto tested = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), std::move(mock), hash,
      /*persisted_size=*/0);

  std::mutex start_mu;
  std::condition_variable start_cv;
  int arrived = 0;
  auto wait_at_barrier = [&] {
    std::unique_lock<std::mutex> lk(start_mu);
    ++arrived;
    start_cv.notify_all();
    return start_cv.wait_for(lk, std::chrono::seconds(10),
                             [&] { return arrived == 2; });
  };

  future<Status> write_future;
  future<Status> second_future;
  std::thread t1([&] {
    ASSERT_TRUE(wait_at_barrier());
    write_future = tested->Write(WritePayload(std::string(256, 'A')));
  });
  std::thread t2([&] {
    ASSERT_TRUE(wait_at_barrier());
    second_future =
        InvokeOpStatus(*tested, second_op, WritePayload(std::string(256, 'B')));
  });
  t1.join();
  t2.join();
  ASSERT_TRUE(write_future.valid());
  ASSERT_TRUE(second_future.valid());

  bool const write_won = !write_future.is_ready();
  bool const second_won = !second_future.is_ready();
  ASSERT_NE(write_won, second_won);

  future<Status>& winner = write_won ? write_future : second_future;
  future<Status>& loser = write_won ? second_future : write_future;
  WriterOp const losing_op = write_won ? second_op : WriterOp::kWrite;
  ASSERT_TRUE(loser.is_ready());
  EXPECT_THAT(
      loser.get(),
      StatusIs(StatusCode::kFailedPrecondition,
               AllOf(HasSubstr(std::string(WriterOpName(losing_op)) + "()"),
                     HasSubstr("while another operation is in flight"))));

  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "FirstWrite", true));
  bool const winner_terminates =
      second_won &&
      (second_op == WriterOp::kClose || second_op == WriterOp::kFinalize);
  if (second_won && second_op != WriterOp::kWrite) {
    ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "FirstRead1", true));
    if (second_op == WriterOp::kFinalize) {
      ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "FirstRead2", true));
    }
    if (winner_terminates) {
      ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Finish", true));
    }
  }
  ASSERT_TRUE(winner.is_ready());
  EXPECT_THAT(winner.get(), IsOk());

  tested.reset();
  if (!winner_terminates) {
    ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Finish", true));
  }
  EXPECT_TRUE(sequencer.empty());
}

INSTANTIATE_TEST_SUITE_P(ConcurrentAdmission,
                         AsyncWriterConnectionImplConcurrentAdmissionTest,
                         ::testing::Values(WriterOp::kWrite, WriterOp::kFlush,
                                           WriterOp::kFinalize,
                                           WriterOp::kClose),
                         [](::testing::TestParamInfo<WriterOp> const& info) {
                           return "WriteVs" +
                                  std::string(WriterOpName(info.param));
                         });

/// @test Verify public `AsyncWriter` over `AsyncWriterConnectionImpl` preserves
/// token ownership on rejected `Flush()`, keeps post-`Finalize()` metadata
/// getters working while rejecting post-`Finalize()` `Flush()`, and detaches
/// the wrapper on a rejected `Close()` while the in-flight `Write()` completes.
TEST(AsyncWriterConnectionTest,
     UnbufferedAsyncWriterEnforcesOrderingAndOwnership) {
  // 1. Overlapping Flush() during Write() is rejected without consuming token;
  //    Finalize() succeeds; post-Finalize() Flush() fails with
  //    FAILED_PRECONDITION while GetRequestMetadata() still succeeds.
  {
    AsyncSequencer<bool> sequencer;
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Write)
        .WillOnce([&](Request const&, grpc::WriteOptions) {
          return sequencer.PushBack("Write1");
        })
        .WillOnce([&](Request const&, grpc::WriteOptions) {
          return sequencer.PushBack("Write2");
        });
    EXPECT_CALL(*mock, Read)
        .WillOnce([&] {
          return sequencer.PushBack("Read1").then([](future<bool> f) {
            f.get();
            return std::make_optional(MakeTestResponse());
          });
        })
        .WillOnce([&] {
          return sequencer.PushBack("Read2").then([](future<bool> f) {
            f.get();
            return std::optional<Response>();
          });
        });
    EXPECT_CALL(*mock, Finish).WillOnce([&] {
      return sequencer.PushBack("Finish").then(
          [](future<bool> f) { return f.get() ? Status{} : PermanentError(); });
    });
    EXPECT_CALL(*mock, GetRequestMetadata)
        .WillOnce(Return(RpcMetadata{{{"hk", "hv"}}, {{"tk", "tv"}}}));
    auto hash = std::make_shared<MockHashFunction>();
    EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(2);
    EXPECT_CALL(*hash, Finish)
        .WillOnce(Return(
            storage::internal::HashValues{Crc32cFromProto(kTestCrc32c), ""}));

    auto impl = std::make_unique<AsyncWriterConnectionImpl>(
        TestOptions(), MakeRequest(), std::move(mock), hash,
        /*persisted_size=*/0);
    storage::AsyncToken token = MakeAsyncToken(impl.get());
    storage::AsyncWriter writer(std::move(impl));

    future<StatusOr<storage::AsyncToken>> write =
        writer.Write(std::move(token), WritePayload(std::string(512, 'A')));
    ASSERT_FALSE(sequencer.empty()) << "Missing RPC: Write1";
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Write1");

    future<Status> overlap_flush = writer.Flush();
    ASSERT_TRUE(overlap_flush.is_ready());
    EXPECT_THAT(overlap_flush.get(),
                StatusIs(StatusCode::kFailedPrecondition,
                         HasSubstr("while another operation is in flight")));

    next.first.set_value(true);
    ASSERT_TRUE(write.is_ready());
    StatusOr<storage::AsyncToken> next_token = write.get();
    ASSERT_THAT(next_token, IsOk());

    future<StatusOr<google::storage::v2::Object>> finalized =
        writer.Finalize(*std::move(next_token));
    for (std::string_view const step : {"Write2", "Read1", "Read2", "Finish"}) {
      ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, step, true));
    }
    ASSERT_TRUE(finalized.is_ready());
    EXPECT_THAT(finalized.get(), IsOkAndHolds(IsProtoEqual(MakeTestObject())));

    future<Status> late_flush = writer.Flush();
    ASSERT_TRUE(late_flush.is_ready());
    EXPECT_THAT(late_flush.get(), StatusIs(StatusCode::kFailedPrecondition,
                                           HasSubstr("on a finished stream")));
    EXPECT_EQ(writer.UploadId(), "test-upload-id");
    EXPECT_THAT(writer.PersistedState(),
                VariantWith<google::storage::v2::Object>(
                    IsProtoEqual(MakeTestObject())));
    RpcMetadata const metadata = writer.GetRequestMetadata();
    EXPECT_THAT(metadata.headers, UnorderedElementsAre(Pair("hk", "hv")));
  }

  // 2. Overlapping Close() during Write() returns FAILED_PRECONDITION and
  //    detaches the writer from its underlying connection, so later wrapper
  //    calls return CANCELLED("closed stream") while the in-flight Write()
  //    still completes cleanly.
  {
    AsyncSequencer<bool> sequencer;
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
      return sequencer.PushBack("Write1");
    });
    EXPECT_CALL(*mock, Finish).WillOnce([&] {
      return sequencer.PushBack("Finish").then(
          [](future<bool> f) { return f.get() ? Status{} : PermanentError(); });
    });
    auto hash = std::make_shared<MockHashFunction>();
    EXPECT_CALL(*hash, Update(_, An<absl::Cord const&>(), _)).Times(1);

    auto impl = std::make_unique<AsyncWriterConnectionImpl>(
        TestOptions(), MakeRequest(), std::move(mock), hash,
        /*persisted_size=*/0);
    storage::AsyncToken token = MakeAsyncToken(impl.get());
    storage::AsyncWriter writer(std::move(impl));

    future<StatusOr<storage::AsyncToken>> write =
        writer.Write(std::move(token), WritePayload(std::string(512, 'A')));
    ASSERT_FALSE(sequencer.empty()) << "Missing RPC: Write1";
    std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, "Write1");

    future<Status> overlap_close = writer.Close();
    ASSERT_TRUE(overlap_close.is_ready());
    EXPECT_THAT(overlap_close.get(),
                StatusIs(StatusCode::kFailedPrecondition,
                         HasSubstr("while another operation is in flight")));

    EXPECT_THAT(writer.Flush().get(),
                StatusIs(StatusCode::kCancelled, HasSubstr("closed stream")));
    next.first.set_value(true);
    ASSERT_TRUE(write.is_ready());
    StatusOr<storage::AsyncToken> next_token = write.get();
    ASSERT_THAT(next_token, IsOk());
    EXPECT_THAT(writer.Write(*std::move(next_token), WritePayload{}).get(),
                StatusIs(StatusCode::kCancelled, HasSubstr("closed stream")));

    ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Finish", true));
  }
}

/// @test Verify `AsyncWriterConnectionBuffered` over real
/// `AsyncWriterConnectionImpl` instances serializes multi-chunk writes,
/// interleaved flushes, reconnect replay, and finalization without triggering
/// precondition violations, writes the exact payload bytes contiguously, calls
/// `Finish()` once per stream, and returns `FAILED_PRECONDITION` without
/// reconnecting or issuing another RPC on a post-`Finalize()` `Flush()`.
TEST(AsyncWriterConnectionTest, BufferedOverRealImplSerializesAndFinishesOnce) {
  std::size_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  // Non-default small watermarks ensure the chunk-sized write triggers
  // high-watermark backpressure and exercises buffered replay.
  std::size_t constexpr kLowWatermark = 16 * 1024;
  std::size_t constexpr kHighWatermark = 32 * 1024;
  std::string const chunk_payload =
      std::string(kChunk, 'A') + std::string(1024, 'B');
  std::string const flush1_payload(1024, 'C');
  std::string const flush2_payload(512, 'D');
  std::string const write2_payload(512, 'E');
  std::string const finalize_payload(1024, 'F');
  std::string const expected_bytes = chunk_payload + flush1_payload +
                                     flush2_payload + write2_payload +
                                     finalize_payload;

  AsyncSequencer<bool> sequencer;
  std::string written_stream2;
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
                    static_cast<std::int64_t>(written_stream2.size()));
          absl::Cord const content(GetContent(request.checksummed_data()));
          absl::AppendCordToString(content, &written_stream2);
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
                      static_cast<std::int64_t>(written_stream2.size()));
                  return response;
                }
                if (index == 2) {
                  google::storage::v2::Object object = MakeTestObject();
                  object.set_size(
                      static_cast<std::int64_t>(written_stream2.size()));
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

  std::shared_ptr<storage::internal::HashFunction> hash1(
      storage::internal::CreateNullHashFunction());
  auto impl1 = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), MakeRequest(), make_stream1(), hash1,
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
                  TestOptions(), MakeRequest(), make_stream2(), hash2,
                  /*persisted_size=*/0));
        });
  };

  Options const buffered_opts =
      Options{}
          .set<storage::BufferedUploadLwmOption>(kLowWatermark)
          .set<storage::BufferedUploadHwmOption>(kHighWatermark);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionBuffered(std::move(factory), std::move(impl1),
                                   buffered_opts);

  // Exceeds MAX_WRITE_CHUNK_BYTES and HWM so `write1` drives a multi-chunk
  // `PartialUpload` while overlapping `Flush()` and `Write()` calls queue.
  future<Status> write1 = connection->Write(WritePayload(chunk_payload));
  ASSERT_FALSE(write1.is_ready());
  future<Status> flush1 = connection->Flush(WritePayload(flush1_payload));
  future<Status> flush2 = connection->Flush(WritePayload(flush2_payload));
  future<Status> write2 = connection->Write(WritePayload(write2_payload));

  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Stream1Chunk1", true));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Stream1Chunk2Fail", false));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Stream1Finish", false));
  ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, "Resume", true));

  // Replay sends the multi-chunk buffered payload in two chunks before Read1.
  for (std::string_view const step :
       {"Stream2FlushChunk", "Stream2FlushLastChunk", "Stream2Read1"}) {
    ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, step, true));
  }
  ASSERT_TRUE(write1.is_ready());
  EXPECT_THAT(write1.get(), IsOk());
  ASSERT_TRUE(flush1.is_ready());
  EXPECT_THAT(flush1.get(), IsOk());
  ASSERT_TRUE(flush2.is_ready());
  EXPECT_THAT(flush2.get(), IsOk());
  ASSERT_TRUE(write2.is_ready());
  EXPECT_THAT(write2.get(), IsOk());

  future<StatusOr<google::storage::v2::Object>> finalized =
      connection->Finalize(WritePayload(finalize_payload));
  // `Buffered::Finalize()` drains the newly appended bytes via `FlushStep()`
  // before issuing `FinalizeStep({})`.
  for (std::string_view const step :
       {"Stream2FlushLastChunk", "Stream2Read2", "Stream2FinalizeWrite",
        "Stream2Read3", "Stream2Read4", "Stream2Finish"}) {
    ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, step, true));
  }

  ASSERT_TRUE(finalized.is_ready());
  StatusOr<google::storage::v2::Object> object = finalized.get();
  ASSERT_THAT(object, IsOk());
  EXPECT_EQ(object->size(), static_cast<std::int64_t>(expected_bytes.size()));
  EXPECT_EQ(resume_calls, 1);
  EXPECT_EQ(written_stream2, expected_bytes);

  // `Buffered::SetFinalized()` leaves the decorator idle with an OK status, so
  // a late `Flush()` reaches the finished unbuffered connection and fails
  // without reconnecting or issuing an RPC.
  future<Status> late_flush = connection->Flush({});
  ASSERT_TRUE(late_flush.is_ready());
  EXPECT_THAT(late_flush.get(), StatusIs(StatusCode::kFailedPrecondition,
                                         HasSubstr("on a finished stream")));
  EXPECT_EQ(resume_calls, 1);
  EXPECT_TRUE(sequencer.empty());

  connection.reset();
  EXPECT_TRUE(sequencer.empty());
}

/// @test Verify `AsyncWriterConnectionResumed` over real
/// `AsyncWriterConnectionImpl` instances serializes multi-chunk writes,
/// interleaved flushes, reconnect replay, and `Close()` without triggering
/// precondition violations, persists the exact payload bytes contiguously,
/// calls `Finish()` once per stream, and returns `FAILED_PRECONDITION` without
/// reconnecting or issuing another RPC on a post-`Close()` `Flush()`.
TEST(AsyncWriterConnectionTest, ResumedOverRealImplSerializesAndFinishesOnce) {
  std::size_t constexpr kChunk =
      google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES;
  // Non-default small watermarks ensure the chunk-sized write triggers
  // high-watermark backpressure and exercises buffered replay.
  std::size_t constexpr kLowWatermark = 16 * 1024;
  std::size_t constexpr kHighWatermark = 32 * 1024;
  std::string const chunk_payload =
      std::string(kChunk, 'A') + std::string(1024, 'B');
  std::string const flush_payload(1024, 'C');
  std::string const close_payload(512, 'D');
  std::string const expected_bytes =
      chunk_payload + flush_payload + close_payload;

  AsyncSequencer<bool> sequencer;
  std::string written_stream2;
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

  Request initial_request = MakeRequest();
  initial_request.mutable_write_object_spec()->set_appendable(true);
  Response first_response;
  first_response.mutable_write_handle()->set_handle("handle-1");

  std::shared_ptr<storage::internal::HashFunction> hash(
      storage::internal::CreateNullHashFunction());
  auto impl1 = std::make_unique<AsyncWriterConnectionImpl>(
      TestOptions(), initial_request, std::move(mock1), hash,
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
                      static_cast<std::int64_t>(written_stream2.size()));
            absl::Cord const content(GetContent(request.checksummed_data()));
            absl::AppendCordToString(content, &written_stream2);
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
                        static_cast<std::int64_t>(written_stream2.size()));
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
      Response resume_resp;
      resume_resp.set_persisted_size(0);
      resume_resp.mutable_write_handle()->set_handle("handle-2");
      return WriteResult{std::move(mock2), std::move(resume_resp)};
    });
  };

  Options const resumed_opts =
      Options{}
          .set<storage::BufferedUploadLwmOption>(kLowWatermark)
          .set<storage::BufferedUploadHwmOption>(kHighWatermark);
  std::unique_ptr<storage::AsyncWriterConnection> connection =
      MakeWriterConnectionResumed(std::move(factory), std::move(impl1),
                                  initial_request, hash, first_response,
                                  resumed_opts);

  future<Status> write1 = connection->Write(WritePayload(chunk_payload));
  ASSERT_FALSE(write1.is_ready());
  future<Status> flush = connection->Flush(WritePayload(flush_payload));

  for (std::string_view const step :
       {"Stream1Chunk1", "Stream1Chunk2Fail", "Stream1Finish", "Resume"}) {
    ASSERT_NO_FATAL_FAILURE(CompleteStep(
        sequencer, step, step == "Stream1Chunk1" || step == "Resume"));
  }
  for (std::string_view const step :
       {"Stream2FlushChunk", "Stream2FlushLastChunk", "Stream2Read1"}) {
    ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, step, true));
  }
  ASSERT_TRUE(write1.is_ready());
  EXPECT_THAT(write1.get(), IsOk());
  ASSERT_TRUE(flush.is_ready());
  EXPECT_THAT(flush.get(), IsOk());

  future<Status> closed = connection->Close(WritePayload(close_payload));
  // `Resumed::Close()` drains the newly appended bytes via `FlushStep()`
  // before issuing `CloseStep({})`.
  for (std::string_view const step :
       {"Stream2FlushLastChunk", "Stream2Read2", "Stream2CloseWrite",
        "Stream2Read3", "Stream2Finish"}) {
    ASSERT_NO_FATAL_FAILURE(CompleteStep(sequencer, step, true));
  }
  ASSERT_TRUE(closed.is_ready());
  EXPECT_THAT(closed.get(), IsOk());
  EXPECT_EQ(resume_calls, 1);
  EXPECT_EQ(written_stream2, expected_bytes);

  // `Resumed::SetClosed()` leaves the decorator idle with an OK status, so a
  // late `Flush()` reaches the finished unbuffered connection and fails without
  // reconnecting or issuing an RPC.
  future<Status> late_flush = connection->Flush({});
  ASSERT_TRUE(late_flush.is_ready());
  EXPECT_THAT(late_flush.get(), StatusIs(StatusCode::kFailedPrecondition,
                                         HasSubstr("on a finished stream")));
  EXPECT_EQ(resume_calls, 1);
  EXPECT_TRUE(sequencer.empty());

  connection.reset();
  EXPECT_TRUE(sequencer.empty());
}

}  // namespace

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

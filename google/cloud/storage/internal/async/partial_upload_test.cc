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

#include "google/cloud/storage/internal/async/partial_upload.h"
#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/storage/internal/crc32c.h"
#include "google/cloud/storage/internal/hash_function_impl.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using Request = google::storage::v2::BidiWriteObjectRequest;
using Response = google::storage::v2::BidiWriteObjectResponse;
using MockStream =
    ::google::cloud::mocks::MockAsyncStreamingReadWriteRpc<Request, Response>;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;

auto constexpr kExpectedChunkSize = 2 * 1024 * 1024L;

std::string RandomData(google::cloud::internal::DefaultPRNG& generator,
                       std::size_t size) {
  return google::cloud::internal::Sample(
      generator, static_cast<int>(size),
      "abcdefghijklmnopqrstuvwxyz0123456789");
}

TEST(PartialUpload, FinalizeEmptyWithoutChecksum) {
  AsyncSequencer<bool> sequencer;

  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&sequencer](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_append_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_EQ(request.checksummed_data().crc32c(), 0);
        EXPECT_EQ(request.object_checksums().crc32c(), 0);
        EXPECT_TRUE(wopt.is_last_message());
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  auto call = PartialUpload::Call(std::move(rpc), std::move(hash), request,
                                  absl::Cord(), PartialUpload::kFinalize);
  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, FinalizeEmpty) {
  AsyncSequencer<bool> sequencer;

  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&sequencer](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_TRUE(request.finish_write());
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.checksummed_data().crc32c(), 0);
        EXPECT_EQ(request.object_checksums().crc32c(), 0);
        EXPECT_TRUE(wopt.is_last_message());
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  auto call =
      PartialUpload::Call(std::move(rpc), std::move(hash), request,
                          absl::Cord(), PartialUpload::kFinalizeWithChecksum);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, FinalizeChunkAligned) {
  auto generator = google::cloud::internal::DefaultPRNG(std::random_device{}());
  auto const buffer = RandomData(generator, 2 * kExpectedChunkSize);
  auto const view = std::string_view(buffer.data(), buffer.size());

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(),
                  Crc32c(view.substr(0, kExpectedChunkSize)));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(),
                  Crc32c(view.substr(kExpectedChunkSize)));
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), Crc32c(view));
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  auto call = PartialUpload::Call(std::move(rpc), std::move(hash), request,
                                  absl::Cord(buffer),
                                  PartialUpload::kFinalizeWithChecksum);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, FinalizeChunkPartial) {
  auto generator = google::cloud::internal::DefaultPRNG(std::random_device{}());
  auto const buffer = RandomData(generator, 2 * kExpectedChunkSize + 1024);
  auto const view = std::string_view(buffer.data(), buffer.size());
  auto const v0 = view.substr(0, kExpectedChunkSize);
  auto const v1 = view.substr(kExpectedChunkSize, kExpectedChunkSize);
  auto const v2 = view.substr(2 * kExpectedChunkSize);

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v0));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v1));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v2));
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), Crc32c(view));
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  auto call = PartialUpload::Call(std::move(rpc), std::move(hash), request,
                                  absl::Cord(buffer),
                                  PartialUpload::kFinalizeWithChecksum);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, FlushChunkEmpty) {
  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), 0);
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  auto call = PartialUpload::Call(std::move(rpc), std::move(hash), request,
                                  absl::Cord(), PartialUpload::kFlush);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, FlushChunkAligned) {
  auto generator = google::cloud::internal::DefaultPRNG(std::random_device{}());
  auto const buffer = RandomData(generator, kExpectedChunkSize);
  auto const view = std::string_view(buffer.data(), buffer.size());

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(view));
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  auto call = PartialUpload::Call(std::move(rpc), std::move(hash), request,
                                  absl::Cord(buffer), PartialUpload::kFlush);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, FlushChunkPartial) {
  auto generator = google::cloud::internal::DefaultPRNG(std::random_device{}());
  auto const buffer = RandomData(generator, 2 * kExpectedChunkSize + 1024);
  auto const view = std::string_view(buffer.data(), buffer.size());
  auto const v0 = view.substr(0, kExpectedChunkSize);
  auto const v1 = view.substr(kExpectedChunkSize, kExpectedChunkSize);
  auto const v2 = view.substr(2 * kExpectedChunkSize);

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v0));
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v1));
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v2));
        EXPECT_FALSE(request.has_object_checksums());
        EXPECT_TRUE(request.flush());
        EXPECT_TRUE(request.state_lookup());
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  auto call = PartialUpload::Call(std::move(rpc), std::move(hash), request,
                                  absl::Cord(buffer), PartialUpload::kFlush);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, NotFinalizeChunkPartial) {
  auto generator = google::cloud::internal::DefaultPRNG(std::random_device{}());
  auto const buffer = RandomData(generator, 2 * kExpectedChunkSize + 1024);
  auto const view = std::string_view(buffer.data(), buffer.size());

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(),
                  Crc32c(view.substr(0, kExpectedChunkSize)));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(),
                  Crc32c(view.substr(kExpectedChunkSize, kExpectedChunkSize)));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(),
                  Crc32c(view.substr(2 * kExpectedChunkSize)));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  auto call = PartialUpload::Call(std::move(rpc), std::move(hash), request,
                                  absl::Cord(buffer), PartialUpload::kNone);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, ErrorOnWrite) {
  auto generator = google::cloud::internal::DefaultPRNG(std::random_device{}());

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write).Times(2).WillRepeatedly([&sequencer] {
    return sequencer.PushBack("Write");
  });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  auto call = PartialUpload::Call(
      std::move(rpc), std::move(hash), request,
      absl::Cord(RandomData(generator, 2 * kExpectedChunkSize)),
      PartialUpload::kNone);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(false);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(false));
}

TEST(PartialUpload, ErrorOnChecksums) {
  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Cancel).WillOnce([&sequencer] {
    return sequencer.PushBack("Cancel");
  });

  auto hash = std::make_unique<storage::internal::PrecomputedHashFunction>(
      storage::internal::HashValues{"invalid", ""});
  Request request;
  request.set_upload_id("test-upload-id");
  auto call =
      PartialUpload::Call(std::move(rpc), std::move(hash), request,
                          absl::Cord(), PartialUpload::kFinalizeWithChecksum);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Cancel");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, StatusIs(StatusCode::kInvalidArgument));
}

TEST(PartialUpload, ClearsSpecAfterFirstChunk) {
  auto generator = google::cloud::internal::DefaultPRNG(std::random_device{}());
  auto const buffer = RandomData(generator, 2 * kExpectedChunkSize + 1024);

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        // The oneof field must be set on the first message.
        EXPECT_TRUE(request.has_append_object_spec());
        EXPECT_EQ(request.append_object_spec().object(), "test-object");
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        // These fields must be cleared after the first message.
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_append_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        return sequencer.PushBack("Write");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        // These fields must be cleared after the first message.
        EXPECT_FALSE(request.has_write_object_spec());
        EXPECT_FALSE(request.has_append_object_spec());
        EXPECT_FALSE(request.has_upload_id());
        return sequencer.PushBack("Write");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.mutable_append_object_spec()->set_object("test-object");

  auto call = PartialUpload::Call(std::move(rpc), std::move(hash), request,
                                  absl::Cord(buffer), PartialUpload::kFinalize);

  auto result = call->Start();

  auto next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_THAT(next.second, "Write");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  auto success = result.get();
  EXPECT_THAT(success, IsOkAndHolds(true));
}

TEST(PartialUpload, FinalizeMultiChunkWithDeferredObjectChecksums) {
  google::cloud::internal::DefaultPRNG generator(std::random_device{}());
  std::string const buffer =
      RandomData(generator, 2 * kExpectedChunkSize + 1024);
  std::string_view const view(buffer.data(), buffer.size());
  std::string_view const v0 = view.substr(0, kExpectedChunkSize);
  std::string_view const v1 =
      view.substr(kExpectedChunkSize, kExpectedChunkSize);
  std::string_view const v2 = view.substr(2 * kExpectedChunkSize);
  std::uint32_t constexpr kExpectedCrc32c = 987654;

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v0));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v1));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v2));
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), kExpectedCrc32c);
        EXPECT_EQ(request.object_checksums().md5_hash(), "expected-md5");
        return sequencer.PushBack("Write3");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  google::storage::v2::ObjectChecksums checksums;
  checksums.set_crc32c(kExpectedCrc32c);
  checksums.set_md5_hash("expected-md5");

  std::shared_ptr<PartialUpload> call = PartialUpload::Call(
      std::move(rpc), std::move(hash), request, absl::Cord(buffer),
      PartialUpload::kFinalize, std::move(checksums));

  future<StatusOr<bool>> result = call->Start();

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write2");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write3");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  EXPECT_THAT(result.get(), IsOkAndHolds(true));
}

TEST(PartialUpload, FinalizeMultiChunkExplicitChecksumsOverridePrepopulated) {
  google::cloud::internal::DefaultPRNG generator(std::random_device{}());
  std::string const buffer =
      RandomData(generator, 2 * kExpectedChunkSize + 1024);
  std::string_view const view(buffer.data(), buffer.size());
  std::string_view const v0 = view.substr(0, kExpectedChunkSize);
  std::string_view const v1 =
      view.substr(kExpectedChunkSize, kExpectedChunkSize);
  std::string_view const v2 = view.substr(2 * kExpectedChunkSize);
  std::uint32_t constexpr kExplicitCrc32c = 135791;
  std::uint32_t constexpr kStaleCrc32c = 999999;

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v0));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v1));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v2));
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), kExplicitCrc32c);
        EXPECT_EQ(request.object_checksums().md5_hash(), "explicit-md5");
        return sequencer.PushBack("Write3");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  request.set_finish_write(true);
  request.mutable_object_checksums()->set_crc32c(kStaleCrc32c);
  request.mutable_object_checksums()->set_md5_hash("stale-md5");

  google::storage::v2::ObjectChecksums explicit_checksums;
  explicit_checksums.set_crc32c(kExplicitCrc32c);
  explicit_checksums.set_md5_hash("explicit-md5");

  std::shared_ptr<PartialUpload> call = PartialUpload::Call(
      std::move(rpc), std::move(hash), request, absl::Cord(buffer),
      PartialUpload::kFinalize, std::move(explicit_checksums));

  future<StatusOr<bool>> result = call->Start();

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write2");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write3");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  EXPECT_THAT(result.get(), IsOkAndHolds(true));
}

TEST(PartialUpload, FinalizeMultiChunkWithPrepopulatedRequest) {
  google::cloud::internal::DefaultPRNG generator(std::random_device{}());
  std::string const buffer =
      RandomData(generator, 2 * kExpectedChunkSize + 1024);
  std::string_view const view(buffer.data(), buffer.size());
  std::string_view const v0 = view.substr(0, kExpectedChunkSize);
  std::string_view const v1 =
      view.substr(kExpectedChunkSize, kExpectedChunkSize);
  std::string_view const v2 = view.substr(2 * kExpectedChunkSize);
  std::uint32_t constexpr kExpectedCrc32c = 246810;

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v0));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v1));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v2));
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), kExpectedCrc32c);
        EXPECT_EQ(request.object_checksums().md5_hash(), "prepopulated-md5");
        return sequencer.PushBack("Write3");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  request.set_finish_write(true);
  request.set_flush(true);
  request.set_state_lookup(true);
  request.mutable_object_checksums()->set_crc32c(kExpectedCrc32c);
  request.mutable_object_checksums()->set_md5_hash("prepopulated-md5");

  std::shared_ptr<PartialUpload> call =
      PartialUpload::Call(std::move(rpc), std::move(hash), request,
                          absl::Cord(buffer), PartialUpload::kFinalize);

  future<StatusOr<bool>> result = call->Start();

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write2");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write3");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  EXPECT_THAT(result.get(), IsOkAndHolds(true));
}

TEST(PartialUpload, FinalizeWithChecksumClearsPrepopulatedFields) {
  google::cloud::internal::DefaultPRNG generator(std::random_device{}());
  std::string const buffer =
      RandomData(generator, 2 * kExpectedChunkSize + 1024);
  std::string_view const view(buffer.data(), buffer.size());
  std::string_view const v0 = view.substr(0, kExpectedChunkSize);
  std::string_view const v1 =
      view.substr(kExpectedChunkSize, kExpectedChunkSize);
  std::string_view const v2 = view.substr(2 * kExpectedChunkSize);

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v0));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v1));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_TRUE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_TRUE(request.finish_write());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v2));
        EXPECT_TRUE(request.has_object_checksums());
        EXPECT_EQ(request.object_checksums().crc32c(), Crc32c(view));
        EXPECT_TRUE(request.object_checksums().md5_hash().empty());
        return sequencer.PushBack("Write3");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  request.set_finish_write(true);
  request.set_flush(true);
  request.set_state_lookup(true);
  request.mutable_object_checksums()->set_crc32c(Crc32c(view) ^ 1U);
  request.mutable_object_checksums()->set_md5_hash("stale-md5");
  // Explicit checksums are ignored for `kFinalizeWithChecksum`, the final
  // message uses the checksums computed by the hash function.
  google::storage::v2::ObjectChecksums explicit_checksums;
  explicit_checksums.set_crc32c(Crc32c(view) ^ 2U);
  explicit_checksums.set_md5_hash("explicit-md5");

  std::shared_ptr<PartialUpload> call = PartialUpload::Call(
      std::move(rpc), std::move(hash), request, absl::Cord(buffer),
      PartialUpload::kFinalizeWithChecksum, std::move(explicit_checksums));

  future<StatusOr<bool>> result = call->Start();

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write2");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write3");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  EXPECT_THAT(result.get(), IsOkAndHolds(true));
}

struct NonFinalizeActionCase {
  PartialUpload::LastMessageAction action;
  bool expect_flush;
  bool expect_last_message;
};

class PartialUploadNonFinalizePrepopulatedTest
    : public ::testing::TestWithParam<NonFinalizeActionCase> {};

TEST_P(PartialUploadNonFinalizePrepopulatedTest,
       ClearsPrepopulatedFieldsAcrossChunks) {
  NonFinalizeActionCase const param = GetParam();
  google::cloud::internal::DefaultPRNG generator(std::random_device{}());
  std::string const buffer =
      RandomData(generator, 2 * kExpectedChunkSize + 1024);
  std::string_view const view(buffer.data(), buffer.size());
  std::string_view const v0 = view.substr(0, kExpectedChunkSize);
  std::string_view const v1 =
      view.substr(kExpectedChunkSize, kExpectedChunkSize);
  std::string_view const v2 = view.substr(2 * kExpectedChunkSize);

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_TRUE(request.has_upload_id());
        EXPECT_EQ(request.upload_id(), "test-upload-id");
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v0));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(request.flush());
        EXPECT_FALSE(request.state_lookup());
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v1));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_EQ(wopt.is_last_message(), param.expect_last_message);
        EXPECT_EQ(request.write_offset(), 2 * kExpectedChunkSize);
        EXPECT_FALSE(request.has_upload_id());
        EXPECT_FALSE(request.finish_write());
        EXPECT_EQ(request.flush(), param.expect_flush);
        EXPECT_EQ(request.state_lookup(), param.expect_flush);
        EXPECT_EQ(request.checksummed_data().crc32c(), Crc32c(v2));
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write3");
      });

  auto hash = std::make_unique<storage::internal::Crc32cHashFunction>();
  Request request;
  request.set_upload_id("test-upload-id");
  request.set_finish_write(true);
  request.set_flush(true);
  request.set_state_lookup(true);
  request.mutable_object_checksums()->set_crc32c(123456);
  request.mutable_object_checksums()->set_md5_hash("stale-md5");
  // Explicit checksums are ignored for non-finalize actions.
  google::storage::v2::ObjectChecksums explicit_checksums;
  explicit_checksums.set_crc32c(654321);
  explicit_checksums.set_md5_hash("explicit-md5");

  std::shared_ptr<PartialUpload> call = PartialUpload::Call(
      std::move(rpc), std::move(hash), request, absl::Cord(buffer),
      param.action, std::move(explicit_checksums));

  future<StatusOr<bool>> result = call->Start();

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write2");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write3");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  EXPECT_THAT(result.get(), IsOkAndHolds(true));
}

INSTANTIATE_TEST_SUITE_P(
    NonFinalizeActions, PartialUploadNonFinalizePrepopulatedTest,
    ::testing::Values(NonFinalizeActionCase{PartialUpload::kNone,
                                            /*expect_flush=*/false,
                                            /*expect_last_message=*/false},
                      NonFinalizeActionCase{PartialUpload::kFlush,
                                            /*expect_flush=*/true,
                                            /*expect_last_message=*/false},
                      NonFinalizeActionCase{PartialUpload::kFlushAndClose,
                                            /*expect_flush=*/true,
                                            /*expect_last_message=*/true}));

TEST(PartialUpload, ErrorOnChecksumsMultiChunk) {
  google::cloud::internal::DefaultPRNG generator(std::random_device{}());
  std::string const buffer =
      RandomData(generator, 2 * kExpectedChunkSize + 1024);

  AsyncSequencer<bool> sequencer;
  auto rpc = std::make_unique<MockStream>();
  EXPECT_CALL(*rpc, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), 0);
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write1");
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions wopt) {
        EXPECT_FALSE(wopt.is_last_message());
        EXPECT_EQ(request.write_offset(), kExpectedChunkSize);
        EXPECT_FALSE(request.finish_write());
        EXPECT_FALSE(request.has_object_checksums());
        return sequencer.PushBack("Write2");
      });
  EXPECT_CALL(*rpc, Cancel).WillOnce([&sequencer] {
    return sequencer.PushBack("Cancel");
  });

  auto hash = std::make_unique<storage::internal::PrecomputedHashFunction>(
      storage::internal::HashValues{"invalid", ""});
  Request request;
  request.set_upload_id("test-upload-id");
  std::shared_ptr<PartialUpload> call = PartialUpload::Call(
      std::move(rpc), std::move(hash), request, absl::Cord(buffer),
      PartialUpload::kFinalizeWithChecksum);

  future<StatusOr<bool>> result = call->Start();

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write1");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write2");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Cancel");
  next.first.set_value(true);

  ASSERT_TRUE(result.is_ready());
  EXPECT_THAT(result.get(), StatusIs(StatusCode::kInvalidArgument));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

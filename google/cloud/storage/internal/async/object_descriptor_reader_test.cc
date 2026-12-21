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

#include "google/cloud/storage/internal/async/object_descriptor_reader.h"
#include "google/cloud/storage/async/reader.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <memory>
#include <optional>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::ReadPayload;
using ::google::cloud::testing_util::StatusIs;
using ::google::protobuf::TextFormat;
using ::testing::ElementsAre;
using ::testing::ResultOf;
using ::testing::VariantWith;

TEST(ObjectDescriptorReader, Basic) {
  auto impl = std::make_shared<ReadRange>(10000, 30);
  auto tested = ObjectDescriptorReader(impl);

  auto data = google::storage::v2::ObjectRangeData{};
  auto constexpr kData0 = R"pb(
    checksummed_data { content: "0123456789" }
    read_range { read_offset: 10000 read_length: 10 read_id: 7 }
    range_end: false
  )pb";
  EXPECT_TRUE(TextFormat::ParseFromString(kData0, &data));
  impl->OnRead(std::move(data), /*is_transcoded=*/false);

  auto actual = tested.Read().get();
  EXPECT_THAT(actual,
              VariantWith<ReadPayload>(ResultOf(
                  "contents", [](ReadPayload const& p) { return p.contents(); },
                  ElementsAre("0123456789"))));
}

TEST(ObjectDescriptorReader, CancelCompletesPendingReadAndStopsResume) {
  auto impl = std::make_shared<ReadRange>(10000, 30);
  ObjectDescriptorReader tested(impl);

  future<ObjectDescriptorReader::ReadResponse> pending = tested.Read();
  EXPECT_FALSE(pending.is_ready());

  tested.Cancel();

  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
  EXPECT_TRUE(impl->IsDone());
  EXPECT_EQ(impl->RangeForResume(7), std::nullopt);
}

TEST(ObjectDescriptorReader, AsyncReaderDestructorCompletesPendingRead) {
  auto impl = std::make_shared<ReadRange>(0, 100);
  auto conn = std::make_unique<ObjectDescriptorReader>(impl);
  storage::AsyncToken token = MakeAsyncToken(conn.get());

  future<StatusOr<std::pair<ReadPayload, storage::AsyncToken>>> pending;
  {
    storage::AsyncReader reader(std::move(conn));
    pending = reader.Read(std::move(token));
    EXPECT_FALSE(pending.is_ready());
  }

  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
}

TEST(ObjectDescriptorReader, AsyncReaderDestructorReleasesReadRange) {
  std::weak_ptr<ReadRange> weak;
  {
    auto impl = std::make_shared<ReadRange>(0, 100);
    weak = impl;
    auto conn = std::make_unique<ObjectDescriptorReader>(std::move(impl));
    storage::AsyncReader reader(std::move(conn));
  }
  EXPECT_TRUE(weak.expired());
}

TEST(ObjectDescriptorReader, CancelStopsFutureChunksAndReturnsCancelled) {
  auto impl = std::make_shared<ReadRange>(0, 20);
  ObjectDescriptorReader tested(impl);

  auto data0 = google::storage::v2::ObjectRangeData{};
  constexpr char const* kData0 = R"pb(
    checksummed_data { content: "0123456789" }
    read_range { read_offset: 0 read_length: 10 read_id: 7 }
    range_end: false
  )pb";
  ASSERT_TRUE(TextFormat::ParseFromString(kData0, &data0));
  impl->OnRead(std::move(data0), /*is_transcoded=*/false);

  tested.Cancel();

  // Subsequent chunks arriving after Cancel() must be ignored.
  auto data1 = google::storage::v2::ObjectRangeData{};
  constexpr char const* kData1 = R"pb(
    checksummed_data { content: "abcdefghij" }
    read_range { read_offset: 10 read_length: 10 read_id: 7 }
    range_end: true
  )pb";
  ASSERT_TRUE(TextFormat::ParseFromString(kData1, &data1));
  impl->OnRead(std::move(data1), /*is_transcoded=*/false);

  // Draining any previously buffered chunk followed by Read() ends with
  // kCancelled (never delivering post-cancel data or OK).
  ObjectDescriptorReader::ReadResponse first = tested.Read().get();
  EXPECT_THAT(first,
              VariantWith<ReadPayload>(ResultOf(
                  "contents", [](ReadPayload const& p) { return p.contents(); },
                  ElementsAre("0123456789"))));
  ObjectDescriptorReader::ReadResponse second = tested.Read().get();
  EXPECT_THAT(second, VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(ObjectDescriptorReader, CancelAfterRangeEndPreservesOkStatus) {
  auto impl = std::make_shared<ReadRange>(0, 10);
  ObjectDescriptorReader tested(impl);

  auto data = google::storage::v2::ObjectRangeData{};
  constexpr char const* kData = R"pb(
    checksummed_data { content: "0123456789" }
    read_range { read_offset: 0 read_length: 10 read_id: 7 }
    range_end: true
  )pb";
  ASSERT_TRUE(TextFormat::ParseFromString(kData, &data));
  impl->OnRead(std::move(data), /*is_transcoded=*/false);

  // `~AsyncReader()` calls `Cancel()` when the final status has not yet been
  // read; `ReadRange::OnFinish()` must keep the original OK status.
  tested.Cancel();

  ObjectDescriptorReader::ReadResponse first = tested.Read().get();
  EXPECT_THAT(first,
              VariantWith<ReadPayload>(ResultOf(
                  "contents", [](ReadPayload const& p) { return p.contents(); },
                  ElementsAre("0123456789"))));
  ObjectDescriptorReader::ReadResponse second = tested.Read().get();
  EXPECT_THAT(second, VariantWith<Status>(StatusIs(StatusCode::kOk)));
}

TEST(ObjectDescriptorReader,
     CancelInvokesCallbackOnceAndSurvivesInlineDestroy) {
  auto impl = std::make_shared<ReadRange>(0, 20);
  std::weak_ptr<ReadRange> weak_impl = impl;
  int cancel_count = 0;
  auto tested = std::make_unique<ObjectDescriptorReader>(
      std::move(impl), [&cancel_count] { ++cancel_count; });
  future<ObjectDescriptorReader::ReadResponse> pending = tested->Read().then(
      [&tested](future<ObjectDescriptorReader::ReadResponse> f) {
        tested.reset();
        return f.get();
      });

  // `Cancel()` copies `impl_` and `on_cancel_` before completing the pending
  // `Read()` inline, so destroying the sole owner inside the continuation must
  // stay safe.
  ObjectDescriptorReader* raw = tested.get();
  raw->Cancel();
  EXPECT_TRUE(weak_impl.expired());
  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
  EXPECT_EQ(cancel_count, 1);

  auto second_impl = std::make_shared<ReadRange>(0, 20);
  ObjectDescriptorReader repeat(second_impl,
                                [&cancel_count] { ++cancel_count; });
  repeat.Cancel();
  repeat.Cancel();
  EXPECT_EQ(cancel_count, 2);
}

TEST(ObjectDescriptorReader, CancelAfterRangeEndSkipsCallback) {
  auto impl = std::make_shared<ReadRange>(0, 10);
  int cancel_count = 0;
  ObjectDescriptorReader tested(impl, [&cancel_count] { ++cancel_count; });
  google::storage::v2::ObjectRangeData data;
  static constexpr char const* kData = R"pb(
    checksummed_data { content: "0123456789" }
    read_range { read_offset: 0 read_length: 10 read_id: 7 }
    range_end: true
  )pb";
  ASSERT_TRUE(TextFormat::ParseFromString(kData, &data));
  EXPECT_TRUE(impl->OnRead(std::move(data), /*is_transcoded=*/false));

  tested.Cancel();
  EXPECT_EQ(cancel_count, 0);
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ResultOf(
                  "contents", [](ReadPayload const& p) { return p.contents(); },
                  ElementsAre("0123456789"))));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kOk)));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

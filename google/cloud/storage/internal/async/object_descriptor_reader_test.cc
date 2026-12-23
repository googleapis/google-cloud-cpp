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
#include <string>
#include <utility>
#include <vector>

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
  int callback_count = 0;
  ObjectDescriptorReader tested(impl, [&] { ++callback_count; });

  auto data = google::storage::v2::ObjectRangeData{};
  constexpr char const* kData = R"pb(
    checksummed_data { content: "0123456789" }
    read_range { read_offset: 0 read_length: 10 read_id: 7 }
    range_end: true
  )pb";
  ASSERT_TRUE(TextFormat::ParseFromString(kData, &data));
  impl->OnRead(std::move(data), /*is_transcoded=*/false);

  // `~AsyncReader()` calls `Cancel()` when the final status has not yet been
  // read; `ReadRange::OnFinish()` must keep the original OK status and skip
  // `on_cancel`.
  tested.Cancel();
  EXPECT_EQ(callback_count, 0);

  ObjectDescriptorReader::ReadResponse first = tested.Read().get();
  EXPECT_THAT(first,
              VariantWith<ReadPayload>(ResultOf(
                  "contents", [](ReadPayload const& p) { return p.contents(); },
                  ElementsAre("0123456789"))));
  ObjectDescriptorReader::ReadResponse second = tested.Read().get();
  EXPECT_THAT(second, VariantWith<Status>(StatusIs(StatusCode::kOk)));
}

TEST(ObjectDescriptorReader, CancelAfterFinishSkipsCallback) {
  auto impl = std::make_shared<ReadRange>(0, 20);
  int callback_count = 0;
  ObjectDescriptorReader tested(impl, [&] { ++callback_count; });

  EXPECT_TRUE(impl->OnFinish(Status(StatusCode::kPermissionDenied, "denied")));
  tested.Cancel();
  EXPECT_EQ(callback_count, 0);
}

TEST(ObjectDescriptorReader, OnCancelCallbackRunsOnceAfterImplDone) {
  auto impl = std::make_shared<ReadRange>(0, 10);
  int cancel_calls = 0;
  bool done_when_callback_ran = false;
  ObjectDescriptorReader tested(impl, [&] {
    ++cancel_calls;
    done_when_callback_ran = impl->IsDone();
  });

  tested.Cancel();
  tested.Cancel();
  EXPECT_EQ(cancel_calls, 1);
  EXPECT_TRUE(done_when_callback_ran);
}

TEST(ObjectDescriptorReader, OnCancelCallbackSurvivesInlineReaderDestruction) {
  auto impl = std::make_shared<ReadRange>(0, 10);
  bool cancel_called = false;
  auto tested = std::make_unique<ObjectDescriptorReader>(
      impl, [&cancel_called] { cancel_called = true; });

  ObjectDescriptorReader* raw = tested.get();
  future<void> pending = raw->Read().then(
      [holder = std::move(tested)](
          future<ObjectDescriptorReader::ReadResponse> f) mutable {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(),
                    VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
        holder.reset();
      });

  raw->Cancel();
  ASSERT_TRUE(pending.is_ready());
  EXPECT_TRUE(cancel_called);
}

TEST(ObjectDescriptorReader,
     OnCancelCallbackRunsBeforePendingReadContinuation) {
  auto impl = std::make_shared<ReadRange>(0, 10);
  std::vector<std::string> events;
  bool done_when_callback_ran = false;
  ObjectDescriptorReader tested(impl, [&] {
    done_when_callback_ran = impl->IsDone();
    events.emplace_back("on_cancel");
  });

  future<void> pending = tested.Read().then(
      [&events](future<ObjectDescriptorReader::ReadResponse> f) {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(),
                    VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
        events.emplace_back("read_done");
      });

  tested.Cancel();
  ASSERT_TRUE(pending.is_ready());
  EXPECT_TRUE(done_when_callback_ran);
  EXPECT_THAT(events, ElementsAre("on_cancel", "read_done"));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

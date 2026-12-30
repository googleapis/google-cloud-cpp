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

#include "google/cloud/storage/async/object_descriptor.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/mocks/mock_async_object_descriptor_connection.h"
#include "google/cloud/storage/mocks/mock_async_reader_connection.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <array>
#include <cstdint>
#include <limits>
#include <string>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage_mocks::MockAsyncObjectDescriptorConnection;
using ::google::cloud::storage_mocks::MockAsyncReaderConnection;
using ::google::cloud::testing_util::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Return;
using ReadParams = ObjectDescriptorConnection::ReadParams;
using ReadResponse = AsyncReaderConnection::ReadResponse;

TEST(ObjectDescriptor, Basic) {
  auto mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*mock, metadata).WillOnce(Return(std::nullopt));
  EXPECT_CALL(*mock, Read)
      .WillOnce([](ReadParams p) -> std::unique_ptr<AsyncReaderConnection> {
        EXPECT_EQ(p.start, 100);
        EXPECT_EQ(p.length, 200);
        auto reader = std::make_unique<MockAsyncReaderConnection>();
        EXPECT_CALL(*reader, Read)
            .WillOnce([] {
              return make_ready_future(ReadResponse(ReadPayload(
                  std::string("The quick brown fox jumps over the lazy dog"))));
            })
            .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
        return reader;
      });

  auto tested = ObjectDescriptor(mock);
  EXPECT_FALSE(tested.metadata().has_value());
  AsyncReader reader;
  AsyncToken token;
  std::tie(reader, token) = tested.Read(100, 200);
  ASSERT_TRUE(token.valid());

  auto r1 = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(r1);
  ReadPayload payload;
  std::tie(payload, token) = *std::move(r1);
  EXPECT_THAT(payload.contents(),
              ElementsAre("The quick brown fox jumps over the lazy dog"));

  auto r2 = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(r2);
  std::tie(payload, token) = *std::move(r2);
  EXPECT_FALSE(token.valid());
}

TEST(ObjectDescriptor, ReadFromOffset) {
  auto mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*mock, metadata).WillOnce(Return(std::nullopt));
  EXPECT_CALL(*mock, Read)
      .WillOnce([](ReadParams p) -> std::unique_ptr<AsyncReaderConnection> {
        EXPECT_EQ(p.start, 10);
        EXPECT_EQ(p.length, 0);
        auto reader = std::make_unique<MockAsyncReaderConnection>();
        EXPECT_CALL(*reader, Read)
            .WillOnce([] {
              auto response =
                  std::string("The quick brown fox jumps over the lazy dog")
                      .substr(10);
              return make_ready_future(ReadResponse(ReadPayload(response)));
            })
            .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
        return reader;
      });

  auto tested = ObjectDescriptor(mock);
  EXPECT_FALSE(tested.metadata().has_value());
  AsyncReader reader;
  AsyncToken token;
  std::tie(reader, token) = tested.ReadFromOffset(10);
  ASSERT_TRUE(token.valid());

  auto r1 = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(r1);
  ReadPayload payload;
  std::tie(payload, token) = *std::move(r1);
  EXPECT_THAT(payload.contents(),
              ElementsAre("brown fox jumps over the lazy dog"));

  auto r2 = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(r2);
  std::tie(payload, token) = *std::move(r2);
  EXPECT_FALSE(token.valid());
}

TEST(ObjectDescriptor, ReadLast) {
  auto mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*mock, metadata).WillOnce(Return(std::nullopt));
  EXPECT_CALL(*mock, Read)
      .WillOnce([](ReadParams p) -> std::unique_ptr<AsyncReaderConnection> {
        EXPECT_EQ(p.start, -15);
        EXPECT_EQ(p.length, 0);
        auto reader = std::make_unique<MockAsyncReaderConnection>();
        EXPECT_CALL(*reader, Read)
            .WillOnce([] {
              std::string full_response(
                  "The quick brown fox jumps over the lazy dog");
              auto response = full_response.substr(full_response.size() - 15);
              return make_ready_future(ReadResponse(ReadPayload(response)));
            })
            .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
        return reader;
      });

  auto tested = ObjectDescriptor(mock);
  EXPECT_FALSE(tested.metadata().has_value());
  AsyncReader reader;
  AsyncToken token;
  std::tie(reader, token) = tested.ReadLast(15);
  ASSERT_TRUE(token.valid());

  auto r1 = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(r1);
  ReadPayload payload;
  std::tie(payload, token) = *std::move(r1);
  EXPECT_THAT(payload.contents(), ElementsAre("er the lazy dog"));

  auto r2 = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(r2);
  std::tie(payload, token) = *std::move(r2);
  EXPECT_FALSE(token.valid());
}

TEST(ObjectDescriptor, ReadLastRejectsNonPositive) {
  std::array<std::int64_t, 5> constexpr kInvalidValues = {
      0, -1, -15, (std::numeric_limits<std::int64_t>::min)() + 1,
      (std::numeric_limits<std::int64_t>::min)()};
  auto mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*mock, Read).Times(0);
  ObjectDescriptor tested(mock);
  for (std::int64_t const limit : kInvalidValues) {
    SCOPED_TRACE("ReadLast(" + std::to_string(limit) + ")");
    AsyncReader reader;
    AsyncToken token;
    std::tie(reader, token) = tested.ReadLast(limit);
    ASSERT_TRUE(token.valid());
    future<StatusOr<std::pair<ReadPayload, AsyncToken>>> f =
        reader.Read(std::move(token));
    ASSERT_TRUE(f.is_ready());
    EXPECT_THAT(f.get(),
                StatusIs(StatusCode::kOutOfRange,
                         HasSubstr("ReadLast(" + std::to_string(limit) + ")")));
  }
}

TEST(ObjectDescriptor, ReadLastPositiveBoundaries) {
  std::array<std::int64_t, 2> constexpr kPositiveValues = {
      1, (std::numeric_limits<std::int64_t>::max)()};
  for (std::int64_t const limit : kPositiveValues) {
    SCOPED_TRACE("ReadLast(" + std::to_string(limit) + ")");
    auto mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
    EXPECT_CALL(*mock, Read)
        .WillOnce(
            [limit](ReadParams p) -> std::unique_ptr<AsyncReaderConnection> {
              EXPECT_EQ(p.start, -limit);
              EXPECT_EQ(p.length, 0);
              auto reader = std::make_unique<MockAsyncReaderConnection>();
              EXPECT_CALL(*reader, Read).WillOnce([] {
                return make_ready_future(ReadResponse(Status{}));
              });
              return reader;
            });
    ObjectDescriptor tested(mock);
    AsyncReader reader;
    AsyncToken token;
    std::tie(reader, token) = tested.ReadLast(limit);
    ASSERT_TRUE(token.valid());
    future<StatusOr<std::pair<ReadPayload, AsyncToken>>> f =
        reader.Read(std::move(token));
    ASSERT_TRUE(f.is_ready());
    StatusOr<std::pair<ReadPayload, AsyncToken>> r = f.get();
    ASSERT_STATUS_OK(r);
    EXPECT_FALSE(r->second.valid());
  }
}

TEST(ObjectDescriptor, ReadExceedsMaxRangeDoesNotForceNewStream) {
  auto mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  auto constexpr kMaxRange = 1024;
  EXPECT_CALL(*mock, options)
      .WillRepeatedly(Return(Options{}.set<MaximumRangeSizeOption>(kMaxRange)));

  EXPECT_CALL(*mock, MakeSubsequentStream).Times(0);

  EXPECT_CALL(*mock, Read)
      .WillOnce([&](ReadParams p) -> std::unique_ptr<AsyncReaderConnection> {
        EXPECT_EQ(p.start, 100);
        EXPECT_EQ(p.length, kMaxRange + 1);
        auto reader = std::make_unique<MockAsyncReaderConnection>();
        EXPECT_CALL(*reader, Read)
            .WillOnce([] {
              return make_ready_future(
                  ReadResponse(ReadPayload(std::string("some data"))));
            })
            .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
        return reader;
      });

  auto tested = ObjectDescriptor(mock);
  AsyncReader reader;
  AsyncToken token;
  std::tie(reader, token) = tested.Read(100, kMaxRange + 1);
  ASSERT_TRUE(token.valid());

  auto r1 = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(r1);
  ReadPayload payload;
  std::tie(payload, token) = *std::move(r1);
  EXPECT_THAT(payload.contents(), ElementsAre("some data"));

  auto r2 = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(r2);
  std::tie(payload, token) = *std::move(r2);
  EXPECT_FALSE(token.valid());
}

TEST(ObjectDescriptor, IsOpen) {
  auto mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*mock, IsOpen).WillOnce(Return(true)).WillOnce(Return(false));

  auto tested = ObjectDescriptor(mock);
  EXPECT_TRUE(tested.IsOpen());
  EXPECT_FALSE(tested.IsOpen());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

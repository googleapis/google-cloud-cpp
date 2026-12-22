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

#include "google/cloud/storage/async/reader.h"
#include "google/cloud/storage/mocks/mock_async_reader_connection.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/future.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage_mocks::MockAsyncReaderConnection;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::StatusIs;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::Pair;
using ::testing::Return;
using ::testing::UnorderedElementsAre;

using ReadResponse = AsyncReaderConnection::ReadResponse;
using ReadResult = StatusOr<std::pair<ReadPayload, AsyncToken>>;

TEST(AsyncReader, Basic) {
  auto mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*mock, Read)
      .WillOnce([] {
        return make_ready_future(ReadResponse(ReadPayload("test-message-1")));
      })
      .WillOnce([] {
        return make_ready_future(ReadResponse(ReadPayload("test-message-2")));
      })
      .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
  EXPECT_CALL(*mock, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"hk0", "v0"}, {"hk1", "v1"}},
                                   {{"tk0", "v0"}, {"tk1", "v1"}}}));

  ReadPayload payload;
  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncReader reader(std::move(mock));

  auto p = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(p);
  std::tie(payload, token) = *std::move(p);
  ASSERT_TRUE(token.valid());
  EXPECT_THAT(payload.contents(), ElementsAre("test-message-1"));

  p = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(p);
  std::tie(payload, token) = *std::move(p);
  ASSERT_TRUE(token.valid());
  EXPECT_THAT(payload.contents(), ElementsAre("test-message-2"));

  EXPECT_THAT(reader.GetRequestMetadata().headers, IsEmpty());

  p = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(p);
  std::tie(payload, token) = *std::move(p);
  ASSERT_FALSE(token.valid());

  auto const metadata = reader.GetRequestMetadata();
  EXPECT_THAT(metadata.headers,
              UnorderedElementsAre(Pair("hk0", "v0"), Pair("hk1", "v1")));
  EXPECT_THAT(metadata.trailers,
              UnorderedElementsAre(Pair("tk0", "v0"), Pair("tk1", "v1")));
}

TEST(AsyncReader, ErrorDuringRead) {
  auto mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*mock, Read)
      .WillOnce([] {
        return make_ready_future(ReadResponse(ReadPayload("test-message-1")));
      })
      .WillOnce(
          [] { return make_ready_future(ReadResponse(PermanentError())); });

  ReadPayload payload;
  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncReader reader(std::move(mock));

  auto p = reader.Read(std::move(token)).get();
  ASSERT_STATUS_OK(p);
  std::tie(payload, token) = *std::move(p);
  ASSERT_TRUE(token.valid());
  EXPECT_THAT(payload.contents(), ElementsAre("test-message-1"));

  p = reader.Read(std::move(token)).get();
  EXPECT_THAT(p, StatusIs(PermanentError().code()));
}

TEST(AsyncReader, Discard) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockAsyncReaderConnection>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read/1").then(
        [](auto) { return ReadResponse(ReadPayload("test-message-1")); });
  });
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read/2").then(
        [](auto) { return ReadResponse(ReadPayload("test-message-2")); });
  });
  EXPECT_CALL(*mock, Read).WillOnce([&] {
    return sequencer.PushBack("Read/3").then(
        [](auto) { return ReadResponse(Status{}); });
  });

  ReadPayload payload;
  auto token = storage_internal::MakeAsyncToken(mock.get());

  {
    AsyncReader reader(std::move(mock));
    auto pending = reader.Read(std::move(token));
    auto s = sequencer.PopFrontWithName();
    EXPECT_THAT(s.second, "Read/1");
    s.first.set_value(true);
    auto p = pending.get();
    ASSERT_STATUS_OK(p);
    std::tie(payload, token) = *std::move(p);
    ASSERT_TRUE(token.valid());
    EXPECT_THAT(payload.contents(), ElementsAre("test-message-1"));
  }
  // The destructor should setup a background task to cancel the streaming RPC
  // and discard any data until the RPC finishes.
  auto s = sequencer.PopFrontWithName();
  EXPECT_THAT(s.second, "Read/2");
  s.first.set_value(true);

  s = sequencer.PopFrontWithName();
  EXPECT_THAT(s.second, "Read/3");
  s.first.set_value(false);
}

TEST(AsyncReader, ErrorOnClosedStream) {
  AsyncReader reader;
  auto const actual =
      reader.Read(storage_internal::MakeAsyncToken(&reader)).get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kCancelled));
  RpcMetadata const metadata = reader.GetRequestMetadata();
  EXPECT_THAT(metadata.headers, IsEmpty());
  EXPECT_THAT(metadata.trailers, IsEmpty());
}

TEST(AsyncReader, NullConnection) {
  auto reader = std::make_unique<AsyncReader>(nullptr);
  auto const actual = reader->Read(AsyncToken()).get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kCancelled));
  RpcMetadata const metadata = reader->GetRequestMetadata();
  EXPECT_THAT(metadata.headers, IsEmpty());
  EXPECT_THAT(metadata.trailers, IsEmpty());
  EXPECT_NO_FATAL_FAILURE(reader.reset());
}

TEST(AsyncReader, ErrorWithInvalidToken) {
  auto mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadResponse(Status{}));
  });

  AsyncReader reader(std::move(mock));
  auto const actual = reader.Read(AsyncToken()).get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument));
}

TEST(AsyncReader, ErrorWithMismatchedToken) {
  auto mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadResponse(Status{}));
  });

  int placeholder = 0;
  AsyncReader reader(std::move(mock));
  auto const actual =
      reader.Read(storage_internal::MakeAsyncToken(&placeholder)).get();
  EXPECT_THAT(actual, StatusIs(StatusCode::kInvalidArgument));
}

/// Records how a `TrackedConnection` is used.
struct ReadTracker {
  int reads = 0;
  int pending = 0;
  int overlapping = 0;
  bool destroyed = false;
  bool destroyed_with_pending_read = false;
};

/// A mock connection where each `Read()` waits on a sequencer.
class TrackedConnection : public MockAsyncReaderConnection {
 public:
  TrackedConnection(std::shared_ptr<ReadTracker> tracker,
                    AsyncSequencer<ReadResponse>& sequencer)
      : tracker_(std::move(tracker)) {
    EXPECT_CALL(*this, Read).WillRepeatedly([t = tracker_, &sequencer] {
      ++t->reads;
      if (t->pending != 0) ++t->overlapping;
      ++t->pending;
      return sequencer.PushBack("Read").then([t](future<ReadResponse> f) {
        --t->pending;
        return f.get();
      });
    });
  }
  ~TrackedConnection() override {
    tracker_->destroyed = true;
    tracker_->destroyed_with_pending_read = tracker_->pending != 0;
  }

 private:
  std::shared_ptr<ReadTracker> tracker_;
};

ReadResponse PayloadResponse() { return ReadPayload("test-only-payload"); }

ReadResponse CancelledResponse() {
  return Status(StatusCode::kCancelled, "cancelled");
}

TEST(AsyncReader, DestroyBeforeFirstRead) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto reader = std::make_unique<AsyncReader>(std::move(mock));
  reader.reset();
  ASSERT_EQ(tracker->reads, 1);
  EXPECT_FALSE(tracker->destroyed);
  sequencer.PopFront().set_value(CancelledResponse());
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, DestroyWithPendingReadPayload) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  auto reader = std::make_unique<AsyncReader>(std::move(mock));
  auto pending = reader->Read(std::move(token));
  reader.reset();
  // The background drain must wait for the pending `Read()`.
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_EQ(tracker->overlapping, 0);

  sequencer.PopFront().set_value(PayloadResponse());
  ReadResult r = pending.get();
  ASSERT_STATUS_OK(r);
  EXPECT_TRUE(r->second.valid());
  ASSERT_EQ(tracker->reads, 2);
  EXPECT_FALSE(tracker->destroyed);

  sequencer.PopFront().set_value(CancelledResponse());
  EXPECT_EQ(tracker->overlapping, 0);
  EXPECT_TRUE(tracker->destroyed);
  EXPECT_FALSE(tracker->destroyed_with_pending_read);
}

TEST(AsyncReader, DestroyWithPendingReadOk) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  auto reader = std::make_unique<AsyncReader>(std::move(mock));
  auto pending = reader->Read(std::move(token));
  reader.reset();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_FALSE(tracker->destroyed);

  sequencer.PopFront().set_value(ReadResponse(Status{}));
  ReadResult r = pending.get();
  ASSERT_STATUS_OK(r);
  EXPECT_FALSE(r->second.valid());
  // The download is finished, there is nothing to drain.
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, DestroyWithPendingReadError) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  auto reader = std::make_unique<AsyncReader>(std::move(mock));
  auto pending = reader->Read(std::move(token));
  reader.reset();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_FALSE(tracker->destroyed);

  sequencer.PopFront().set_value(ReadResponse(PermanentError()));
  EXPECT_THAT(pending.get(), StatusIs(PermanentError().code()));
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, DestroyWithCancelCompletingReadWithStatus) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).WillOnce([&sequencer] {
    sequencer.PopFront().set_value(CancelledResponse());
  });

  auto token = storage_internal::MakeAsyncToken(mock.get());
  auto reader = std::make_unique<AsyncReader>(std::move(mock));
  auto pending = reader->Read(std::move(token));
  reader.reset();
  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, DestroyWithCancelCompletingReadWithPayload) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).WillOnce([&sequencer] {
    sequencer.PopFront().set_value(PayloadResponse());
  });

  auto token = storage_internal::MakeAsyncToken(mock.get());
  auto reader = std::make_unique<AsyncReader>(std::move(mock));
  auto pending = reader->Read(std::move(token));
  reader.reset();
  EXPECT_STATUS_OK(pending.get());
  ASSERT_EQ(tracker->reads, 2);
  EXPECT_EQ(tracker->overlapping, 0);

  sequencer.PopFront().set_value(CancelledResponse());
  EXPECT_EQ(tracker->reads, 2);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, DestroyAfterStatus) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  auto reader = std::make_unique<AsyncReader>(std::move(mock));
  auto pending = reader->Read(std::move(token));
  sequencer.PopFront().set_value(ReadResponse(PermanentError()));
  EXPECT_THAT(pending.get(), StatusIs(PermanentError().code()));
  reader.reset();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, MoveConstructWithPendingRead) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(0);
  EXPECT_CALL(*mock, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"hk0", "v0"}}, {{"tk0", "v0"}}}));

  auto token = storage_internal::MakeAsyncToken(mock.get());
  auto source = std::make_unique<AsyncReader>(std::move(mock));
  auto pending = source->Read(std::move(token));
  auto reader = std::make_unique<AsyncReader>(std::move(*source));
  // NOLINTNEXTLINE(bugprone-use-after-move)
  EXPECT_THAT(source->GetRequestMetadata().headers, IsEmpty());
  source.reset();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_FALSE(tracker->destroyed);

  sequencer.PopFront().set_value(ReadResponse(Status{}));
  ReadResult r = pending.get();
  ASSERT_STATUS_OK(r);
  EXPECT_FALSE(r->second.valid());
  // The new owner sees the end of the download.
  EXPECT_THAT(reader->GetRequestMetadata().headers,
              ElementsAre(Pair("hk0", "v0")));
  reader.reset();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, VectorReallocateWithPendingRead) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  std::vector<AsyncReader> readers;
  readers.emplace_back(std::move(mock));
  auto pending = readers.front().Read(std::move(token));
  readers.emplace_back();  // grows the vector and moves `readers[0]`

  sequencer.PopFront().set_value(ReadResponse(Status{}));
  ReadResult r = pending.get();
  ASSERT_STATUS_OK(r);
  EXPECT_FALSE(r->second.valid());
  readers.clear();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, MoveAssignBeforeFirstRead) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(1);

  AsyncReader reader(std::move(mock));
  reader = AsyncReader();
  ASSERT_EQ(tracker->reads, 1);
  EXPECT_FALSE(tracker->destroyed);
  sequencer.PopFront().set_value(CancelledResponse());
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, MoveAssignWithPendingReadPayload) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncReader reader(std::move(mock));
  auto pending = reader.Read(std::move(token));
  reader = AsyncReader();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_FALSE(tracker->destroyed);

  sequencer.PopFront().set_value(PayloadResponse());
  EXPECT_STATUS_OK(pending.get());
  ASSERT_EQ(tracker->reads, 2);
  sequencer.PopFront().set_value(CancelledResponse());
  EXPECT_EQ(tracker->overlapping, 0);
  EXPECT_TRUE(tracker->destroyed);
  EXPECT_FALSE(tracker->destroyed_with_pending_read);
}

TEST(AsyncReader, MoveAssignWithPendingReadError) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(1);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncReader reader(std::move(mock));
  auto pending = reader.Read(std::move(token));
  reader = AsyncReader();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_FALSE(tracker->destroyed);

  sequencer.PopFront().set_value(CancelledResponse());
  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, MoveAssignAfterStatus) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncReader reader(std::move(mock));
  auto pending = reader.Read(std::move(token));
  sequencer.PopFront().set_value(ReadResponse(Status{}));
  EXPECT_STATUS_OK(pending.get());
  reader = AsyncReader();
  EXPECT_EQ(tracker->reads, 1);
  EXPECT_TRUE(tracker->destroyed);
}

TEST(AsyncReader, MoveAssignReplacesReaderWithPendingRead) {
  AsyncSequencer<ReadResponse> s1;
  auto t1 = std::make_shared<ReadTracker>();
  auto m1 = std::make_unique<TrackedConnection>(t1, s1);
  EXPECT_CALL(*m1, Cancel).Times(1);
  AsyncSequencer<ReadResponse> s2;
  auto t2 = std::make_shared<ReadTracker>();
  auto m2 = std::make_unique<TrackedConnection>(t2, s2);
  EXPECT_CALL(*m2, Cancel).Times(0);
  EXPECT_CALL(*m2, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"hk0", "v0"}}, {{"tk0", "v0"}}}));

  auto token1 = storage_internal::MakeAsyncToken(m1.get());
  auto token2 = storage_internal::MakeAsyncToken(m2.get());
  AsyncReader reader(std::move(m1));
  AsyncReader other(std::move(m2));
  auto pending1 = reader.Read(std::move(token1));
  reader = std::move(other);
  EXPECT_EQ(t1->reads, 1);
  EXPECT_FALSE(t1->destroyed);

  // The new connection works through the assigned-to reader.
  auto pending2 = reader.Read(std::move(token2));
  s2.PopFront().set_value(ReadResponse(Status{}));
  EXPECT_STATUS_OK(pending2.get());
  EXPECT_THAT(reader.GetRequestMetadata().headers,
              ElementsAre(Pair("hk0", "v0")));

  // The replaced connection finishes in the background.
  s1.PopFront().set_value(CancelledResponse());
  EXPECT_THAT(pending1.get(), StatusIs(StatusCode::kCancelled));
  EXPECT_EQ(t1->reads, 1);
  EXPECT_TRUE(t1->destroyed);
  EXPECT_FALSE(t2->destroyed);
}

TEST(AsyncReader, ReadSurvivesReaderDestroyedByCallback) {
  auto reader = std::make_unique<AsyncReader>();
  auto mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Read)
      .WillOnce([&reader] {
        // The application destroys the reader before `Read()` returns.
        reader.reset();
        return make_ready_future(PayloadResponse());
      })
      .WillOnce([] { return make_ready_future(CancelledResponse()); });

  auto token = storage_internal::MakeAsyncToken(mock.get());
  *reader = AsyncReader(std::move(mock));
  ReadResult r = reader->Read(std::move(token)).get();
  EXPECT_STATUS_OK(r);
}

TEST(AsyncReader, SelfMoveAssignWithPendingRead) {
  AsyncSequencer<ReadResponse> sequencer;
  auto tracker = std::make_shared<ReadTracker>();
  auto mock = std::make_unique<TrackedConnection>(tracker, sequencer);
  EXPECT_CALL(*mock, Cancel).Times(0);

  auto token = storage_internal::MakeAsyncToken(mock.get());
  AsyncReader reader(std::move(mock));
  auto pending = reader.Read(std::move(token));
  AsyncReader& alias = reader;
  reader = std::move(alias);
  EXPECT_FALSE(tracker->destroyed);

  sequencer.PopFront().set_value(ReadResponse(Status{}));
  EXPECT_STATUS_OK(pending.get());
  EXPECT_FALSE(tracker->destroyed);
  EXPECT_EQ(tracker->reads, 1);
}

TEST(AsyncReader, DestructorSkipsDiscardWhenCancelCompletesPendingRead) {
  promise<ReadResponse> p;
  auto mock = std::make_unique<MockAsyncReaderConnection>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, Read).WillOnce([&p] { return p.get_future(); });
  EXPECT_CALL(*mock, Cancel).WillOnce([&p] {
    p.set_value(ReadResponse(Status(StatusCode::kCancelled, "cancelled")));
  });

  AsyncToken token = storage_internal::MakeAsyncToken(mock.get());
  future<StatusOr<std::pair<ReadPayload, AsyncToken>>> pending;
  {
    AsyncReader reader(std::move(mock));
    pending = reader.Read(std::move(token));
    EXPECT_FALSE(pending.is_ready());
  }

  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
}

TEST(AsyncReader, DestructorDrainsWhenCancelCompletesPendingReadWithPayload) {
  promise<ReadResponse> p;
  auto mock = std::make_unique<MockAsyncReaderConnection>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, Read).WillOnce([&p] { return p.get_future(); });
  EXPECT_CALL(*mock, Cancel).WillOnce([&p] {
    p.set_value(ReadResponse(ReadPayload("test-message-1")));
  });
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadResponse(Status{}));
  });

  AsyncToken token = storage_internal::MakeAsyncToken(mock.get());
  future<StatusOr<std::pair<ReadPayload, AsyncToken>>> pending;
  {
    AsyncReader reader(std::move(mock));
    pending = reader.Read(std::move(token));
    EXPECT_FALSE(pending.is_ready());
  }

  ASSERT_TRUE(pending.is_ready());
  StatusOr<std::pair<ReadPayload, AsyncToken>> actual = pending.get();
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(actual->first.contents(), ElementsAre("test-message-1"));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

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

#include "google/cloud/storage/internal/async/write_object.h"
#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <google/protobuf/text_format.h>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::StatusIs;
using ::google::protobuf::TextFormat;
using ::testing::AllOf;
using ::testing::Field;
using ::testing::NotNull;

using MockStream = google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
    google::storage::v2::BidiWriteObjectRequest,
    google::storage::v2::BidiWriteObjectResponse>;

TEST(WriteObjectTest, Basic) {
  auto constexpr kText = R"pb(
    resource { bucket: "projects/_/buckets/test-bucket", name: "test-object" }
    appendable: true
  )pb";
  auto constexpr kWriteResponse = R"pb(
    persisted_size: 2048
    write_handle { handle: "handle-123" }
  )pb";

  auto request = google::storage::v2::BidiWriteObjectRequest{};
  ASSERT_TRUE(
      TextFormat::ParseFromString(kText, request.mutable_write_object_spec()));
  auto expected_response = google::storage::v2::BidiWriteObjectResponse{};
  ASSERT_TRUE(TextFormat::ParseFromString(kWriteResponse, &expected_response));

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&sequencer]() {
    return sequencer.PushBack("Start").then([](auto f) { return f.get(); });
  });

  EXPECT_CALL(*mock, Write)
      .WillOnce([&sequencer, request](
                    google::storage::v2::BidiWriteObjectRequest const& actual,
                    grpc::WriteOptions) {
        EXPECT_THAT(actual, IsProtoEqual(request));
        return sequencer.PushBack("Write").then([](auto f) { return f.get(); });
      });

  EXPECT_CALL(*mock, Read).WillOnce([&sequencer, expected_response]() {
    return sequencer.PushBack("Read").then([expected_response](auto) {
      return std::make_optional(expected_response);
    });
  });

  auto write_object = std::make_shared<WriteObject>(std::move(mock), request);
  auto pending = write_object->Call();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(true);

  auto result = pending.get();
  auto expected_result = [expected_response, request]() {
    return AllOf(
        Field(&WriteObject::WriteResult::stream, NotNull()),
        Field(&WriteObject::WriteResult::first_response,
              IsProtoEqual(expected_response)),
        Field(&WriteObject::WriteResult::request, IsProtoEqual(request)));
  };
  ASSERT_THAT(result, IsOkAndHolds(expected_result()));
}

TEST(WriteObject, BasicWriteHandle) {
  auto constexpr kText = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    object: "test-object"
    generation: 42
    routing_token: "test-routing-token"
    write_handle { handle: "handle-123" }
  )pb";

  auto constexpr kWriteResponse = R"pb(
    resource { bucket: "projects/_/buckets/test-bucket" name: "test-object" }
    write_handle { handle: "handle-123" }
  )pb";

  auto request = google::storage::v2::BidiWriteObjectRequest{};
  ASSERT_TRUE(
      TextFormat::ParseFromString(kText, request.mutable_append_object_spec()));
  auto expected_response = google::storage::v2::BidiWriteObjectResponse{};
  ASSERT_TRUE(TextFormat::ParseFromString(kWriteResponse, &expected_response));

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();

  EXPECT_CALL(*mock, Start).WillOnce([&sequencer]() {
    return sequencer.PushBack("Start").then([](auto f) { return f.get(); });
  });
  EXPECT_CALL(*mock, Write)
      .WillOnce([&sequencer, expected_request = request](
                    google::storage::v2::BidiWriteObjectRequest const& request,
                    grpc::WriteOptions) {
        EXPECT_THAT(request, IsProtoEqual(expected_request));
        return sequencer.PushBack("Write").then([](auto f) { return f.get(); });
      });
  EXPECT_CALL(*mock, Read).WillOnce([&sequencer, expected_response]() {
    return sequencer.PushBack("Read").then([expected_response](auto) {
      return std::make_optional(expected_response);
    });
  });

  auto write_object = std::make_shared<WriteObject>(std::move(mock), request);
  auto pending = write_object->Call();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(true);

  auto response = pending.get();
  auto expected_result = [expected_response, request]() {
    return AllOf(
        Field(&WriteObject::WriteResult::stream, NotNull()),
        Field(&WriteObject::WriteResult::first_response,
              IsProtoEqual(expected_response)),
        Field(&WriteObject::WriteResult::request, IsProtoEqual(request)));
  };
  ASSERT_THAT(response, IsOkAndHolds(expected_result()));
}

TEST(WriteObject, StartError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();

  EXPECT_CALL(*mock, Start).WillOnce([&sequencer]() {
    return sequencer.PushBack("Start").then([](auto f) { return f.get(); });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });

  auto write_object = std::make_shared<WriteObject>(
      std::move(mock), google::storage::v2::BidiWriteObjectRequest{});
  auto pending = write_object->Call();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // simulate an error
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto result = pending.get();
  EXPECT_THAT(result, StatusIs(PermanentError().code()));
}

TEST(WriteObject, WriteError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();

  EXPECT_CALL(*mock, Start).WillOnce([&sequencer]() {
    return sequencer.PushBack("Start").then([](auto f) { return f.get(); });
  });
  EXPECT_CALL(*mock, Write).WillOnce([&sequencer]() {
    return sequencer.PushBack("Write").then([](auto f) { return f.get(); });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });

  auto write_object = std::make_shared<WriteObject>(
      std::move(mock), google::storage::v2::BidiWriteObjectRequest{});
  auto pending = write_object->Call();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(false);  // simulate the error
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto result = pending.get();
  EXPECT_THAT(result, StatusIs(PermanentError().code()));
}

TEST(WriteObject, ReadError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();

  EXPECT_CALL(*mock, Start).WillOnce([&sequencer]() {
    return sequencer.PushBack("Start").then([](auto f) { return f.get(); });
  });
  EXPECT_CALL(*mock, Write).WillOnce([&sequencer]() {
    return sequencer.PushBack("Write").then([](auto f) { return f.get(); });
  });
  EXPECT_CALL(*mock, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read").then([](auto) {
      return std::optional<google::storage::v2::BidiWriteObjectResponse>();
    });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });

  auto write_object = std::make_shared<WriteObject>(
      std::move(mock), google::storage::v2::BidiWriteObjectRequest{});
  auto pending = write_object->Call();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(false);  // simulate the error
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto result = pending.get();
  ASSERT_THAT(result, StatusIs(PermanentError().code()));
}

TEST(WriteObject, UnexpectedFinish) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_unique<MockStream>();

  EXPECT_CALL(*mock, Start).WillOnce([&sequencer]() {
    return sequencer.PushBack("Start").then([](auto f) { return f.get(); });
  });
  EXPECT_CALL(*mock, Write).WillOnce([&sequencer]() {
    return sequencer.PushBack("Write").then([](auto f) { return f.get(); });
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then([](auto) { return Status{}; });
  });

  auto write_object = std::make_shared<WriteObject>(
      std::move(mock), google::storage::v2::BidiWriteObjectRequest{});
  auto pending = write_object->Call();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(false);  // simulate the error
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  auto result = pending.get();
  EXPECT_THAT(result, StatusIs(StatusCode::kInternal));
}

TEST(WriteObject, CancelDuringRead) {
  AsyncSequencer<bool> sequencer;
  promise<std::optional<google::storage::v2::BidiWriteObjectResponse>>
      read_promise;
  bool finish_called = false;
  auto mock = std::make_unique<MockStream>();

  EXPECT_CALL(*mock, Start).WillOnce([&sequencer] {
    return sequencer.PushBack("Start");
  });
  EXPECT_CALL(*mock, Write).WillOnce([&sequencer] {
    return sequencer.PushBack("Write");
  });
  EXPECT_CALL(*mock, Read).WillOnce([&read_promise] {
    return read_promise.get_future();
  });
  EXPECT_CALL(*mock, Cancel).WillOnce([&read_promise, &finish_called] {
    // Complete Read() inline inside Cancel(); Finish() must wait until Cancel()
    // returns.
    read_promise.set_value(std::nullopt);
    EXPECT_FALSE(finish_called);
  });
  EXPECT_CALL(*mock, Finish).WillOnce([&finish_called] {
    finish_called = true;
    return make_ready_future(Status{});
  });

  auto write_object = std::make_shared<WriteObject>(
      std::move(mock), google::storage::v2::BidiWriteObjectRequest{});
  future<StatusOr<WriteObject::WriteResult>> pending = write_object->Call();
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);
  ASSERT_FALSE(pending.is_ready());

  pending.cancel();
  EXPECT_TRUE(finish_called);
  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
}

TEST(WriteObject, CancelDuringFinishAndNonOkFinish) {
  // 1. Cancel() after Finish() has already started is ignored so an unexpected
  // OK Finish() still reports kInternal instead of kCancelled.
  {
    promise<Status> finish_p;
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Write).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Read).WillOnce([] {
      return make_ready_future(
          std::optional<google::storage::v2::BidiWriteObjectResponse>{});
    });
    EXPECT_CALL(*mock, Cancel).Times(0);
    EXPECT_CALL(*mock, Finish).WillOnce([&] { return finish_p.get_future(); });

    auto write_object = std::make_shared<WriteObject>(
        std::move(mock), google::storage::v2::BidiWriteObjectRequest{});
    future<StatusOr<WriteObject::WriteResult>> pending = write_object->Call();
    ASSERT_FALSE(pending.is_ready());
    pending.cancel();
    finish_p.set_value(Status{});
    ASSERT_TRUE(pending.is_ready());
    EXPECT_THAT(pending.get(), StatusIs(StatusCode::kInternal));
  }

  // 2. A non-OK Finish() status takes precedence over cancelled_.
  {
    promise<std::optional<google::storage::v2::BidiWriteObjectResponse>> read_p;
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Write).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Read).WillOnce([&] { return read_p.get_future(); });
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Finish).WillOnce([] {
      return make_ready_future(PermanentError());
    });

    auto write_object = std::make_shared<WriteObject>(
        std::move(mock), google::storage::v2::BidiWriteObjectRequest{});
    future<StatusOr<WriteObject::WriteResult>> pending = write_object->Call();
    ASSERT_FALSE(pending.is_ready());
    pending.cancel();
    read_p.set_value(std::nullopt);
    ASSERT_TRUE(pending.is_ready());
    EXPECT_THAT(pending.get(), StatusIs(PermanentError().code()));
  }
}

enum class CancelStage { kStart, kWrite, kRead };

class WriteObjectCancelRaceTest : public ::testing::TestWithParam<CancelStage> {
};

TEST_P(WriteObjectCancelRaceTest, LateSuccessStillFinishesAndCancels) {
  CancelStage const stage = GetParam();
  promise<bool> start_p;
  promise<bool> write_p;
  promise<std::optional<google::storage::v2::BidiWriteObjectResponse>> read_p;
  auto mock = std::make_unique<MockStream>();
  EXPECT_CALL(*mock, Start).WillOnce([&] { return start_p.get_future(); });
  if (stage == CancelStage::kStart) {
    EXPECT_CALL(*mock, Write).Times(0);
    EXPECT_CALL(*mock, Read).Times(0);
  } else {
    EXPECT_CALL(*mock, Write).WillOnce([&] { return write_p.get_future(); });
    if (stage == CancelStage::kWrite) {
      EXPECT_CALL(*mock, Read).Times(0);
    } else {
      EXPECT_CALL(*mock, Read).WillOnce([&] { return read_p.get_future(); });
    }
  }
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });

  auto write_object = std::make_shared<WriteObject>(
      std::move(mock), google::storage::v2::BidiWriteObjectRequest{});
  future<StatusOr<WriteObject::WriteResult>> pending = write_object->Call();
  if (stage != CancelStage::kStart) start_p.set_value(true);
  if (stage == CancelStage::kRead) write_p.set_value(true);

  pending.cancel();
  ASSERT_FALSE(pending.is_ready());
  if (stage == CancelStage::kStart) {
    start_p.set_value(true);
  } else if (stage == CancelStage::kWrite) {
    write_p.set_value(true);
  } else {
    google::storage::v2::BidiWriteObjectResponse response;
    response.set_persisted_size(1024);
    read_p.set_value(std::move(response));
  }
  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
}

INSTANTIATE_TEST_SUITE_P(CancelStages, WriteObjectCancelRaceTest,
                         ::testing::Values(CancelStage::kStart,
                                           CancelStage::kWrite,
                                           CancelStage::kRead),
                         [](::testing::TestParamInfo<CancelStage> const& info) {
                           if (info.param == CancelStage::kStart)
                             return "Start";
                           if (info.param == CancelStage::kWrite)
                             return "Write";
                           return "Read";
                         });

TEST(WriteObject, StateLookupSkipsHandleOnlyReplies) {
  // 1. Repeated handle-only replies followed by persisted_size preserve the
  // latest handle.
  {
    google::storage::v2::BidiWriteObjectRequest request;
    request.set_state_lookup(true);
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Write).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.mutable_write_handle()->set_handle("h1");
          return make_ready_future(std::make_optional(std::move(r)));
        })
        .WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.mutable_write_handle()->set_handle("h2");
          return make_ready_future(std::make_optional(std::move(r)));
        })
        .WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.mutable_write_handle()->clear_handle();
          return make_ready_future(std::make_optional(std::move(r)));
        })
        .WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.set_persisted_size(768);
          r.mutable_write_handle()->clear_handle();
          return make_ready_future(std::make_optional(std::move(r)));
        });

    auto write_object = std::make_shared<WriteObject>(std::move(mock), request);
    future<StatusOr<WriteObject::WriteResult>> pending = write_object->Call();
    ASSERT_TRUE(pending.is_ready());
    StatusOr<WriteObject::WriteResult> result = pending.get();
    ASSERT_STATUS_OK(result);
    EXPECT_EQ(result->first_response.persisted_size(), 768);
    EXPECT_EQ(result->first_response.write_handle().handle(), "h2");
  }

  // 2. Handle-only reply followed by a finalized resource omits write_handle.
  {
    google::storage::v2::BidiWriteObjectRequest request;
    request.set_state_lookup(true);
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Write).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.mutable_write_handle()->set_handle("h1");
          return make_ready_future(std::make_optional(std::move(r)));
        })
        .WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.mutable_resource()->set_size(1024);
          return make_ready_future(std::make_optional(std::move(r)));
        });

    auto write_object = std::make_shared<WriteObject>(std::move(mock), request);
    future<StatusOr<WriteObject::WriteResult>> pending = write_object->Call();
    ASSERT_TRUE(pending.is_ready());
    StatusOr<WriteObject::WriteResult> result = pending.get();
    ASSERT_STATUS_OK(result);
    EXPECT_TRUE(result->first_response.has_resource());
    EXPECT_EQ(result->first_response.resource().size(), 1024);
    EXPECT_FALSE(result->first_response.has_write_handle());
  }

  // 3. EOF after a handle-only reply finishes and returns the Finish() error.
  {
    google::storage::v2::BidiWriteObjectRequest request;
    request.set_state_lookup(true);
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Write).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          google::storage::v2::BidiWriteObjectResponse r;
          r.mutable_write_handle()->set_handle("h1");
          return make_ready_future(std::make_optional(std::move(r)));
        })
        .WillOnce([] {
          return make_ready_future(
              std::optional<google::storage::v2::BidiWriteObjectResponse>{});
        });
    EXPECT_CALL(*mock, Finish).WillOnce([] {
      return make_ready_future(TransientError());
    });

    auto write_object = std::make_shared<WriteObject>(std::move(mock), request);
    future<StatusOr<WriteObject::WriteResult>> pending = write_object->Call();
    ASSERT_TRUE(pending.is_ready());
    EXPECT_THAT(pending.get(), StatusIs(TransientError().code()));
  }

  // 4. Without state_lookup, a handle-only reply returns immediately without
  // issuing another Read().
  {
    google::storage::v2::BidiWriteObjectRequest request;
    request.set_state_lookup(false);
    auto mock = std::make_unique<MockStream>();
    EXPECT_CALL(*mock, Start).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Write).WillOnce([] { return make_ready_future(true); });
    EXPECT_CALL(*mock, Read).WillOnce([] {
      google::storage::v2::BidiWriteObjectResponse r;
      r.mutable_write_handle()->set_handle("h1");
      return make_ready_future(std::make_optional(std::move(r)));
    });

    auto write_object = std::make_shared<WriteObject>(std::move(mock), request);
    future<StatusOr<WriteObject::WriteResult>> pending = write_object->Call();
    ASSERT_TRUE(pending.is_ready());
    StatusOr<WriteObject::WriteResult> result = pending.get();
    ASSERT_STATUS_OK(result);
    EXPECT_EQ(result->first_response.write_handle().handle(), "h1");
    EXPECT_FALSE(result->first_response.has_resource());
    EXPECT_FALSE(result->first_response.has_persisted_size());
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

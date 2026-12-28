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

#include "google/cloud/storage/internal/async/reader_connection_resume.h"
#include "google/cloud/storage/async/reader.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/internal/async/read_payload_impl.h"
#include "google/cloud/storage/internal/async/reader_connection_impl.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/mocks/mock_async_reader_connection.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_hash_function.h"
#include "google/cloud/storage/testing/mock_hash_validator.h"
#include "google/cloud/storage/testing/mock_resume_policy.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_async_streaming_read_rpc.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/match.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <atomic>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::ReadPayload;
using ::google::cloud::storage::ResumePolicy;
using ::google::cloud::storage::testing::MockHashFunction;
using ::google::cloud::storage::testing::MockHashValidator;
using ::google::cloud::storage::testing::MockResumePolicy;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::ScopedLog;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::AnyOf;
using ::testing::AtMost;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::UnorderedElementsAre;
using ::testing::VariantWith;

using MockReader = ::google::cloud::storage_mocks::MockAsyncReaderConnection;
using ReadResponse =
    ::google::cloud::storage::AsyncReaderConnection::ReadResponse;

using MockAsyncReaderConnectionFactory = ::testing::MockFunction<
    future<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>>(
        storage::Generation, std::int64_t)>;

// The `[gcs-retry]` records, in order. Everything else the library logs is
// noise for these tests.
std::vector<std::string> RetryRecords(ScopedLog& log) {
  std::vector<std::string> records;
  for (auto const& line : log.ExtractLines()) {
    if (absl::StrContains(line, "[gcs-retry]")) records.push_back(line);
  }
  return records;
}

auto WithGeneration(std::int64_t expected) {
  return ::testing::ResultOf(
      "generation value is",
      [](storage::Generation const& g) { return g.value_or(0); },
      ::testing::Eq(expected));
}

auto WithoutGeneration() {
  return ::testing::ResultOf(
      "generation is not set",
      [](storage::Generation const& g) { return g.has_value(); },
      ::testing::Eq(false));
}

auto MakeTestObject() {
  auto constexpr kObject = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    name: "test-object"
    generation: 1234
    size: 4096
  )pb";
  auto object = google::storage::v2::Object{};
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kObject, &object));
  return object;
}

auto constexpr kReadSize = 500;
auto constexpr kRangeStart = 10000;

auto MakeMockReaderPartial(std::int64_t offset)
    -> std::unique_ptr<storage::AsyncReaderConnection> {
  auto mock = std::make_unique<MockReader>();
  EXPECT_CALL(*mock, Read)
      .WillOnce([offset] {
        auto payload = ReadPayload(std::string(kReadSize, '1'))
                           .set_metadata(MakeTestObject())
                           .set_offset(kRangeStart + offset);
        return make_ready_future(ReadResponse(std::move(payload)));
      })
      .WillOnce([offset] {
        auto payload = ReadPayload(std::string(kReadSize, '2'))
                           .set_offset(kRangeStart + offset + kReadSize);
        return make_ready_future(ReadResponse(std::move(payload)));
      })
      .WillOnce(
          [] { return make_ready_future(ReadResponse(TransientError())); });
  EXPECT_CALL(*mock, GetRequestMetadata).Times(0);
  return mock;
}

auto MakeMockReaderFull(int offset)
    -> std::unique_ptr<storage::AsyncReaderConnection> {
  auto mock = std::make_unique<MockReader>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Read).WillOnce([offset] {
      auto payload = ReadPayload(std::string(kReadSize, '3'))
                         .set_metadata(MakeTestObject())
                         .set_offset(kRangeStart + offset);
      return make_ready_future(ReadResponse(std::move(payload)));
    });
    EXPECT_CALL(*mock, Read).WillOnce([] {
      return make_ready_future(ReadResponse(Status{}));
    });
  }
  EXPECT_CALL(*mock, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"hk0", "v0"}, {"hk1", "v1"}},
                                   {{"tk0", "v0"}, {"tk1", "v1"}}}));
  return mock;
}

auto MakeMockReaderTransient()
    -> StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> {
  return TransientError();
}

auto MakeMockReaderStartAndTransient()
    -> std::unique_ptr<storage::AsyncReaderConnection> {
  auto mock = std::make_unique<MockReader>();
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadResponse(TransientError()));
  });
  EXPECT_CALL(*mock, GetRequestMetadata).Times(0);
  return mock;
}

auto ContentsMatch(std::size_t size, char c) {
  return ResultOf(
      "contents match", [](ReadPayload const& p) { return p.contents(); },
      ElementsAre(Eq(std::string(size, c))));
}

auto IsInitialRead() {
  return VariantWith<ReadPayload>(
      AllOf(ContentsMatch(kReadSize, '1'),
            ResultOf(
                "metadata", [](ReadPayload const& p) { return p.metadata(); },
                Optional(IsProtoEqual(MakeTestObject()))),
            ResultOf(
                "offset", [](ReadPayload const& p) { return p.offset(); },
                kRangeStart)));
}

TEST(AsyncReaderConnectionResume, Resume) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    return make_ready_future(make_status_or(MakeMockReaderPartial(0)));
  });
  EXPECT_CALL(mock_factory, Call(WithGeneration(1234), 2 * kReadSize))
      .WillOnce([&] {
        return make_ready_future(
            make_status_or(MakeMockReaderPartial(2 * kReadSize)));
      })
      .WillOnce([&] {
        return make_ready_future(
            make_status_or(MakeMockReaderFull(4 * kReadSize)));
      });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(5);  // Per Read() success
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillRepeatedly(Return(ResumePolicy::kContinue));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  EXPECT_THAT(tested.Read().get(), IsInitialRead());
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '2')));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '1')));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '2')));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '3')));

  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  auto const metadata = tested.GetRequestMetadata();
  EXPECT_THAT(metadata.headers,
              UnorderedElementsAre(Pair("hk0", "v0"), Pair("hk1", "v1")));
  EXPECT_THAT(metadata.trailers,
              UnorderedElementsAre(Pair("tk0", "v0"), Pair("tk1", "v1")));
}

/// Returns a reader that immediately fails with a transient error.
StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>
MakeMockReaderStalled() {
  auto mock = std::make_unique<MockReader>();
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadResponse(TransientError()));
  });
  return std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock));
}

/// Returns a reader that immediately reports a successful end-of-stream.
StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>
MakeMockReaderFinished() {
  auto mock = std::make_unique<MockReader>();
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadResponse(Status{}));
  });
  return std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock));
}

TEST(AsyncReaderConnectionResume, LogsResume) {
  ScopedLog log;

  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([] { return make_ready_future(MakeMockReaderStalled()); })
      .WillOnce([] { return make_ready_future(MakeMockReaderFinished()); });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(0);
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillOnce(Return(ResumePolicy::kContinue));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), std::nullopt, "test-bucket", "test-object");

  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  EXPECT_THAT(
      log.ExtractLines(),
      Contains(AllOf(HasSubstr("[gcs-retry]"), HasSubstr("ReadObject/resume"),
                     HasSubstr("test-bucket/test-object"),
                     HasSubstr("attempt 1"))));
}

TEST(AsyncReaderConnectionResume, NoLogsWithoutResume) {
  ScopedLog log;

  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([] {
    return make_ready_future(MakeMockReaderFinished());
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(0);
  EXPECT_CALL(*resume_policy, OnFinish).Times(AtMost(1));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), std::nullopt, "test-bucket", "test-object");

  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  EXPECT_THAT(log.ExtractLines(), Not(Contains(HasSubstr("[gcs-retry]"))));
}

/// @test A failure the resume policy refuses to resume is not reported.
///
/// The record says "transient error, retried". If the policy stops, the read
/// is over and the error is returned to the caller, so there is no retry to
/// describe.
TEST(AsyncReaderConnectionResume, NoLogsWhenResumePolicyStops) {
  ScopedLog log;

  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([] {
    return make_ready_future(MakeMockReaderStalled());
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(0);
  EXPECT_CALL(*resume_policy, OnFinish).WillOnce(Return(ResumePolicy::kStop));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), std::nullopt, "test-bucket", "test-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<Status>(StatusIs(TransientError().code())));

  EXPECT_THAT(log.ExtractLines(), Not(Contains(HasSubstr("[gcs-retry]"))));
}

/// @test A permanent error is not reported, even if the policy resumes it.
///
/// The built-in resume policies only count failures, so they return
/// `kContinue` for `PERMISSION_DENIED` as well. The reader factory's retry
/// loop is what gives up on it, and the error reaches the caller. Nothing was
/// retried, so a "transient error" record would be misleading.
TEST(AsyncReaderConnectionResume, NoLogsForPermanentErrors) {
  ScopedLog log;

  auto const permanent = Status(StatusCode::kPermissionDenied, "uh-oh");
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&] {
        auto mock = std::make_unique<MockReader>();
        EXPECT_CALL(*mock, Read).WillOnce([&] {
          return make_ready_future(ReadResponse(permanent));
        });
        return make_ready_future(
            StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>(
                std::move(mock)));
      })
      .WillOnce([&] {
        return make_ready_future(
            StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>(
                permanent));
      });

  AsyncReaderConnectionResume tested(
      storage::LimitedErrorCountResumePolicy(3)(),
      storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), std::nullopt, "test-bucket", "test-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kPermissionDenied)));

  EXPECT_THAT(log.ExtractLines(), Not(Contains(HasSubstr("[gcs-retry]"))));
}

/// Returns a reader that serves one payload and then fails transiently.
StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>
MakeMockReaderDataThenStalled() {
  auto mock = std::make_unique<MockReader>();
  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadResponse(ReadPayload(std::string(16, 'A'))));
  });
  EXPECT_CALL(*mock, Read).WillOnce([] {
    return make_ready_future(ReadResponse(TransientError()));
  });
  return std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock));
}

/// @test The attempt number counts consecutive failures, not the whole read.
///
/// Data arriving means the previous trouble is over. A download that hiccups
/// once an hour for a day should report "attempt 1" each time, not "attempt
/// 24": the number is there to say how stuck this read is right now.
TEST(AsyncReaderConnectionResume, ResumeCountRestartsAfterData) {
  ScopedLog log;

  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([] { return make_ready_future(MakeMockReaderStalled()); })
      .WillOnce(
          [] { return make_ready_future(MakeMockReaderDataThenStalled()); })
      .WillOnce([] { return make_ready_future(MakeMockReaderFinished()); });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);
  EXPECT_CALL(*resume_policy, OnFinish)
      .Times(2)
      .WillRepeatedly(Return(ResumePolicy::kContinue));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), std::nullopt, "test-bucket", "test-object");

  // The first read stalls, resumes, and then returns the data.
  EXPECT_THAT(tested.Read().get(), VariantWith<storage::ReadPayload>(_));
  // The second one stalls again, resumes, and reaches the end of the stream.
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  auto const matches = [](int attempt) {
    return AllOf(HasSubstr("[gcs-retry]"), HasSubstr("ReadObject/resume"),
                 HasSubstr("test-bucket/test-object"),
                 HasSubstr("attempt " + std::to_string(attempt)));
  };
  EXPECT_THAT(RetryRecords(log), ElementsAre(matches(1), matches(1)));
}

TEST(AsyncReaderConnectionResume, HashValidation) {
  auto hash_function = std::make_shared<MockHashFunction>();
  // Normally the `AsyncReaderConnectionImpl` would call
  // `hash_function->Update()`. Here we are mocking the `*ConnectionImpl`, so
  // only `ProcessHashValues()` and `Finish()` get called.
  EXPECT_CALL(*hash_function, Finish)
      .WillOnce(Return(storage::internal::HashValues{"crc32c", "md5"}));

  auto hash_validator = std::make_unique<MockHashValidator>();
  EXPECT_CALL(*hash_validator, ProcessHashValues)
      .WillOnce([](storage::internal::HashValues const& hv) {
        EXPECT_EQ(hv.crc32c, "crc32c");
        EXPECT_EQ(hv.md5, "md5");
      })
      .WillOnce([](storage::internal::HashValues const& hv) {
        EXPECT_THAT(hv.crc32c, IsEmpty());
        EXPECT_THAT(hv.md5, IsEmpty());
      });
  EXPECT_CALL(std::move(*hash_validator), Finish)
      .WillOnce([](storage::internal::HashValues const&) {
        return storage::internal::HashValidator::Result{
            /*.received=*/{}, /*.computed=*/{}, /*.is_mismatch=*/false};
      });

  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          auto payload = ReadPayload(std::string(kReadSize, '1'));
          ReadPayloadImpl::SetObjectHashes(
              payload, storage::internal::HashValues{"crc32c", "md5"});
          return make_ready_future(ReadResponse(std::move(payload)));
        })
        .WillOnce([] {
          auto payload = ReadPayload(std::string(kReadSize, '2'));
          return make_ready_future(ReadResponse(std::move(payload)));
        })
        .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(2);  // Per Read() success
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), std::move(hash_function),
      std::move(hash_validator), mock_factory.AsStdFunction());
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '1')));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '2')));
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));
}

TEST(AsyncReaderConnectionResume, HashValidationWithError) {
  auto hash_function = std::make_shared<MockHashFunction>();
  // Normally the `AsyncReaderConnectionImpl` would call
  // `hash_function->Update()`. Here we are mocking the `*ConnectionImpl`, so
  // only `ProcessHashValues()` and `Finish()` get called.
  EXPECT_CALL(*hash_function, Finish)
      .WillOnce(Return(storage::internal::HashValues{"crc32c", "md5"}));

  auto hash_validator = std::make_unique<MockHashValidator>();
  EXPECT_CALL(*hash_validator, ProcessHashValues)
      .WillOnce([](storage::internal::HashValues const& hv) {
        EXPECT_EQ(hv.crc32c, "crc32c");
        EXPECT_EQ(hv.md5, "md5");
      })
      .WillOnce([](storage::internal::HashValues const& hv) {
        EXPECT_THAT(hv.crc32c, IsEmpty());
        EXPECT_THAT(hv.md5, IsEmpty());
      });
  EXPECT_CALL(std::move(*hash_validator), Finish)
      .WillOnce([](storage::internal::HashValues const&) {
        return storage::internal::HashValidator::Result{
            /*.received=*/{"crc32c", "md5"},
            /*.computed=*/{"crc32c-computed", "md5-computed"},
            /*.is_mismatch=*/true};
      });

  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          auto payload = ReadPayload(std::string(kReadSize, '1'));
          ReadPayloadImpl::SetObjectHashes(
              payload, storage::internal::HashValues{"crc32c", "md5"});
          return make_ready_future(ReadResponse(std::move(payload)));
        })
        .WillOnce([] {
          auto payload = ReadPayload(std::string(kReadSize, '2'));
          return make_ready_future(ReadResponse(std::move(payload)));
        })
        .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(2);  // Per Read() success
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), std::move(hash_function),
      std::move(hash_validator), mock_factory.AsStdFunction());
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '1')));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '2')));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
}

TEST(AsyncReaderConnectionResume, Cancel) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Read).WillOnce([] {
      return make_ready_future(ReadResponse(TransientError()));
    });
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(0);  // Per Read() success
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillRepeatedly(Return(ResumePolicy::kStop));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(TransientError()));
  EXPECT_NO_FATAL_FAILURE(tested.Cancel());
}

static_assert(!std::is_copy_constructible<AsyncReaderConnectionResume>::value,
              "copies would share the download state");
static_assert(!std::is_copy_assignable<AsyncReaderConnectionResume>::value,
              "copies would share the download state");

TEST(AsyncReaderConnectionResume, CancelCompletesPendingRead) {
  AsyncSequencer<ReadResponse> sequencer;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&sequencer] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read).WillOnce([&sequencer] {
      return sequencer.PushBack("Read");
    });
    // `Cancel()` completes the pending `Read()` before returning.
    EXPECT_CALL(*mock, Cancel).WillOnce([&sequencer] {
      sequencer.PopFront().set_value(
          ReadResponse(Status(StatusCode::kCancelled, "cancelled")));
    });
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto pending = tested.Read();
  tested.Cancel();
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(AsyncReaderConnectionResume, CancelBeforeRead) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).Times(0);
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  tested.Cancel();
  EXPECT_THAT(tested.Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(AsyncReaderConnectionResume, CancelDoesNotResume) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          return make_ready_future(ReadResponse(ReadPayload("test-only")));
        })
        .WillOnce(
            [] { return make_ready_future(ReadResponse(TransientError())); });
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  EXPECT_THAT(tested.Read().get(), VariantWith<ReadPayload>(_));
  tested.Cancel();
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(TransientError()));
}

TEST(AsyncReaderConnectionResume, DestroyWithPendingOpen) {
  AsyncSequencer<bool> sequencer;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&sequencer] {
    return sequencer.PushBack("Open").then([](future<bool>) {
      auto mock = std::make_unique<MockReader>();
      EXPECT_CALL(*mock, Read).WillOnce([] {
        return make_ready_future(ReadResponse(Status{}));
      });
      return make_status_or(
          std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock)));
    });
  });

  auto tested = std::make_unique<AsyncReaderConnectionResume>(
      std::make_unique<MockResumePolicy>(),
      storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto pending = tested->Read();
  tested.reset();
  sequencer.PopFront().set_value(true);
  EXPECT_THAT(pending.get(), VariantWith<Status>(IsOk()));
}

TEST(AsyncReaderConnectionResume, DestroyWithPendingRead) {
  AsyncSequencer<bool> sequencer;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&sequencer] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read).WillOnce([&sequencer] {
      return sequencer.PushBack("Read").then(
          [](future<bool>) { return ReadResponse(ReadPayload("test-only")); });
    });
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);

  auto tested = std::make_unique<AsyncReaderConnectionResume>(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto pending = tested->Read();
  tested.reset();
  sequencer.PopFront().set_value(true);
  EXPECT_THAT(pending.get(), VariantWith<ReadPayload>(_));
}

TEST(AsyncReaderConnectionResume, DestroyAsyncReaderDuringOpen) {
  AsyncSequencer<bool> sequencer;
  int open_calls = 0;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillRepeatedly([&] {
    ++open_calls;
    return sequencer.PushBack("Open").then([](future<bool>) {
      auto mock = std::make_unique<MockReader>();
      EXPECT_CALL(*mock, Cancel).Times(1);
      EXPECT_CALL(*mock, Read).WillOnce([] {
        return make_ready_future(
            ReadResponse(Status(StatusCode::kCancelled, "cancelled")));
      });
      return make_status_or(
          std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock)));
    });
  });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  auto connection = std::make_unique<AsyncReaderConnectionResume>(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto token = MakeAsyncToken(connection.get());
  auto reader = std::make_unique<storage::AsyncReader>(std::move(connection));
  auto pending = reader->Read(std::move(token));
  reader.reset();
  EXPECT_EQ(open_calls, 1);
  // Destroying the reader stops the retry loop that opens the connection.
  EXPECT_EQ(sequencer.CancelCount("Open"), 1);

  sequencer.PopFront().set_value(true);
  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
  EXPECT_EQ(open_calls, 1);
}

TEST(AsyncReaderConnectionResume, CancelStopsPendingOpen) {
  AsyncSequencer<bool> sequencer;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&sequencer] {
    return sequencer.PushBack("Open").then([](future<bool>) {
      return StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>(
          Status(StatusCode::kCancelled, "cancelled"));
    });
  });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto pending = tested.Read();
  tested.Cancel();
  EXPECT_EQ(sequencer.CancelCount("Open"), 1);

  sequencer.PopFront().set_value(false);
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(AsyncReaderConnectionResume, CancelWhileOpenStarts) {
  AsyncSequencer<bool> sequencer;
  MockAsyncReaderConnectionFactory mock_factory;
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  // `Cancel()` runs after the open starts, but before it is tracked.
  EXPECT_CALL(mock_factory, Call).WillOnce([&] {
    tested.Cancel();
    return sequencer.PushBack("Open").then([](future<bool>) {
      return StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>(
          Status(StatusCode::kCancelled, "cancelled"));
    });
  });
  auto pending = tested.Read();
  EXPECT_EQ(sequencer.CancelCount("Open"), 1);

  sequencer.PopFront().set_value(false);
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(AsyncReaderConnectionResume, CancelReadStopsPendingOpen) {
  AsyncSequencer<bool> sequencer;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([&sequencer] {
    return sequencer.PushBack("Open").then([](future<bool>) {
      return StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>(
          Status(StatusCode::kCancelled, "cancelled"));
    });
  });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto pending = tested.Read();
  // Cancelling the `Read()` future stops the retry loop that opens the stream.
  pending.cancel();
  EXPECT_EQ(sequencer.CancelCount("Open"), 1);

  sequencer.PopFront().set_value(false);
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(AsyncReaderConnectionResume, CancelDuringResume) {
  AsyncSequencer<bool> sequencer;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([] {
        auto mock = std::make_unique<MockReader>();
        EXPECT_CALL(*mock, Read).WillOnce([] {
          return make_ready_future(ReadResponse(TransientError()));
        });
        // `Cancel()` reaches the old connection too.
        EXPECT_CALL(*mock, Cancel).Times(1);
        return make_ready_future(make_status_or(
            std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
      })
      .WillOnce([&sequencer] {
        return sequencer.PushBack("Open").then([](future<bool>) {
          auto mock = std::make_unique<MockReader>();
          EXPECT_CALL(*mock, Cancel).Times(1);
          EXPECT_CALL(*mock, Read).WillOnce([] {
            return make_ready_future(
                ReadResponse(Status(StatusCode::kCancelled, "cancelled")));
          });
          return make_status_or(
              std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock)));
        });
      });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillOnce(Return(ResumePolicy::kContinue));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto pending = tested.Read();
  EXPECT_FALSE(pending.is_ready());
  tested.Cancel();
  EXPECT_EQ(sequencer.CancelCount("Open"), 1);

  sequencer.PopFront().set_value(true);
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(AsyncReaderConnectionResume, DestroyAsyncReaderDuringOpenDrainsPayload) {
  AsyncSequencer<bool> sequencer;
  int open_calls = 0;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillRepeatedly([&] {
    ++open_calls;
    return sequencer.PushBack("Open").then([](future<bool>) {
      auto mock = std::make_unique<MockReader>();
      EXPECT_CALL(*mock, Cancel).Times(1);
      // The new stream has a buffered payload before it returns the error.
      EXPECT_CALL(*mock, Read)
          .WillOnce([] {
            return make_ready_future(ReadResponse(ReadPayload("test-only")));
          })
          .WillOnce([] {
            return make_ready_future(
                ReadResponse(Status(StatusCode::kCancelled, "cancelled")));
          });
      return make_status_or(
          std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock)));
    });
  });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  auto connection = std::make_unique<AsyncReaderConnectionResume>(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto token = MakeAsyncToken(connection.get());
  auto reader = std::make_unique<storage::AsyncReader>(std::move(connection));
  auto pending = reader->Read(std::move(token));
  reader.reset();
  EXPECT_EQ(sequencer.CancelCount("Open"), 1);

  sequencer.PopFront().set_value(true);
  StatusOr<std::pair<ReadPayload, storage::AsyncToken>> actual = pending.get();
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(actual->first.contents(), ElementsAre("test-only"));
  EXPECT_EQ(open_calls, 1);
}

TEST(AsyncReaderConnectionResume, DestroyAsyncReaderDoesNotResume) {
  int open_calls = 0;
  int reads_after_destroy = 0;
  bool destroyed = false;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillRepeatedly([&] {
    ++open_calls;
    auto cancelled = std::make_shared<bool>(false);
    auto remaining = std::make_shared<int>(4);
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Cancel).WillRepeatedly([cancelled] {
      *cancelled = true;
    });
    EXPECT_CALL(*mock, Read).WillRepeatedly([&, cancelled, remaining] {
      if (*cancelled) {
        return make_ready_future(
            ReadResponse(Status(StatusCode::kCancelled, "cancelled")));
      }
      if (*remaining == 0) return make_ready_future(ReadResponse(Status{}));
      --*remaining;
      if (destroyed) ++reads_after_destroy;
      return make_ready_future(ReadResponse(ReadPayload("test-only")));
    });
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  // Use the default resume policy, which resumes after a `kCancelled` error.
  auto connection = std::make_unique<AsyncReaderConnectionResume>(
      storage::StopOnConsecutiveErrorsResumePolicy()(),
      storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto token = MakeAsyncToken(connection.get());
  auto reader = std::make_unique<storage::AsyncReader>(std::move(connection));
  EXPECT_STATUS_OK(reader->Read(std::move(token)).get());
  destroyed = true;
  reader.reset();

  EXPECT_EQ(open_calls, 1);
  EXPECT_EQ(reads_after_destroy, 0);
}

TEST(AsyncReaderConnectionResume, GetRequestMetadata) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read).WillOnce([] {
      return make_ready_future(ReadResponse(TransientError()));
    });
    EXPECT_CALL(*mock, GetRequestMetadata)
        .WillOnce(Return(RpcMetadata{{{"hk0", "v0"}, {"hk1", "v1"}},
                                     {{"tk0", "v0"}, {"tk1", "v1"}}}));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(0);  // Per Read() success
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillRepeatedly(Return(ResumePolicy::kStop));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  auto const m0 = tested.GetRequestMetadata();
  EXPECT_THAT(m0.headers, IsEmpty());
  EXPECT_THAT(m0.trailers, IsEmpty());
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(TransientError()));
  auto const m1 = tested.GetRequestMetadata();
  EXPECT_THAT(m1.headers,
              UnorderedElementsAre(Pair("hk0", "v0"), Pair("hk1", "v1")));
  EXPECT_THAT(m1.trailers,
              UnorderedElementsAre(Pair("tk0", "v0"), Pair("tk1", "v1")));
}

TEST(AsyncReaderConnectionResume, ResumeUpdatesOffset) {
  MockAsyncReaderConnectionFactory mock_factory;
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
      return make_ready_future(make_status_or(MakeMockReaderPartial(0)));
    });
    EXPECT_CALL(mock_factory, Call(WithGeneration(1234), 2 * kReadSize))
        .WillOnce([] {
          return make_ready_future(
              make_status_or(MakeMockReaderStartAndTransient()));
        });
    EXPECT_CALL(mock_factory, Call(WithGeneration(1234), 0)).WillOnce([] {
      return make_ready_future(
          make_status_or(MakeMockReaderStartAndTransient()));
    });
    EXPECT_CALL(mock_factory, Call(WithGeneration(1234), 0)).WillOnce([] {
      return make_ready_future(
          make_status_or(MakeMockReaderFull(2 * kReadSize)));
    });
  }

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(3);  // Per Read() success
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillRepeatedly(Return(ResumePolicy::kContinue));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '1')));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '2')));
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '3')));
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  auto const metadata = tested.GetRequestMetadata();
  EXPECT_THAT(metadata.headers,
              UnorderedElementsAre(Pair("hk0", "v0"), Pair("hk1", "v1")));
  EXPECT_THAT(metadata.trailers,
              UnorderedElementsAre(Pair("tk0", "v0"), Pair("tk1", "v1")));
}

/// @test Verify the connection does *not* resume if there is an error.
TEST(AsyncReaderConnectionResume, StopOnReconnectError) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([&] {
    return make_ready_future(make_status_or(MakeMockReaderPartial(0)));
  });
  EXPECT_CALL(mock_factory, Call(WithGeneration(1234), 2 * kReadSize))
      .WillOnce([&] { return make_ready_future(MakeMockReaderTransient()); });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(2);  // Per Read() success
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillRepeatedly(Return(ResumePolicy::kContinue));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  EXPECT_THAT(tested.Read().get(), IsInitialRead());
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '2')));
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(TransientError()));
}

/// @test Verify the connection does *not* resume if the download is interrupted
/// too many times.
TEST(AsyncReaderConnectionResume, StopAfterTooManyReconnects) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithoutGeneration(), 0)).WillOnce([] {
    return make_ready_future(make_status_or(MakeMockReaderPartial(0)));
  });

  EXPECT_CALL(mock_factory, Call(WithGeneration(1234), _)).WillRepeatedly([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read).WillOnce([] {
      return make_ready_future(ReadResponse(TransientError()));
    });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(2);  // Once per Read()
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillOnce(Return(ResumePolicy::kContinue))
      .WillOnce(Return(ResumePolicy::kContinue))
      .WillOnce(Return(ResumePolicy::kStop));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());
  EXPECT_THAT(tested.Read().get(), IsInitialRead());
  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '2')));

  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(TransientError()));
  auto const metadata = tested.GetRequestMetadata();
  EXPECT_THAT(metadata.headers, IsEmpty());
  EXPECT_THAT(metadata.trailers, IsEmpty());
}

TEST(AsyncReaderConnectionResume, OverrunLogging) {
  ScopedLog log;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          return make_ready_future(
              ReadResponse(ReadPayload(std::string(15, '1'))));
        })
        .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), /*requested_length=*/10, "my-bucket",
      "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(15, '1')));
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  auto lines = log.ExtractLines();
  EXPECT_EQ(lines.size(), 1);
  EXPECT_THAT(
      lines[0],
      HasSubstr(
          "storage: received 5 more bytes than requested from GCS for bucket "
          "\"my-bucket\", object \"my-object\""));
}

TEST(AsyncReaderConnectionResume, ReadLastLessIndexNoLogging) {
  ScopedLog log;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          return make_ready_future(
              ReadResponse(ReadPayload(std::string(50, '1'))));
        })
        .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);

  // ReadLast(100)
  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), /*requested_length=*/100, "my-bucket",
      "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(50, '1')));
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  auto lines = log.ExtractLines();
  EXPECT_TRUE(lines.empty());
}

TEST(AsyncReaderConnectionResume, ReadLastOvershootLogging) {
  ScopedLog log;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          return make_ready_future(
              ReadResponse(ReadPayload(std::string(60, '1'))));
        })
        .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);

  // ReadLast(50)
  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), /*requested_length=*/50, "my-bucket",
      "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(60, '1')));
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  auto lines = log.ExtractLines();
  EXPECT_EQ(lines.size(), 1);
  EXPECT_THAT(
      lines[0],
      HasSubstr(
          "storage: received 10 more bytes than requested from GCS for bucket "
          "\"my-bucket\", object \"my-object\""));
}

TEST(AsyncReaderConnectionResume, TranscodingSuppressesWarning) {
  ScopedLog log;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read).WillOnce([] {
      auto payload = ReadPayload(std::string(15, '1'));
      auto metadata = google::storage::v2::Object{};
      metadata.set_content_encoding("gzip");
      payload.set_metadata(std::move(metadata));
      return make_ready_future(ReadResponse(std::move(payload)));
    });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), /*requested_length=*/10, "my-bucket",
      "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(15, '1')));

  auto lines = log.ExtractLines();
  EXPECT_TRUE(lines.empty());
}

TEST(AsyncReaderConnectionResume, ZeroLengthOverrunLogging) {
  ScopedLog log;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce(
            [] { return make_ready_future(ReadResponse(ReadPayload("1"))); })
        .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), /*requested_length=*/0, "my-bucket",
      "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(1, '1')));
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));

  auto lines = log.ExtractLines();
  EXPECT_EQ(lines.size(), 1);
  EXPECT_THAT(
      lines[0],
      HasSubstr(
          "storage: received 1 more bytes than requested from GCS for bucket "
          "\"my-bucket\", object \"my-object\""));
}

TEST(AsyncReaderConnectionResume, TranscodingIgnoresChecksumMismatch) {
  auto hash_function = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash_function, Finish)
      .WillOnce(Return(storage::internal::HashValues{"crc32c", "md5"}));

  auto hash_validator = std::make_unique<MockHashValidator>();
  EXPECT_CALL(*hash_validator, ProcessHashValues).Times(1);
  EXPECT_CALL(std::move(*hash_validator), Finish)
      .WillOnce([](storage::internal::HashValues const&) {
        return storage::internal::HashValidator::Result{
            /*.received=*/{"wrong-crc32c", "wrong-md5"},
            /*.computed=*/{"crc32c", "md5"},
            /*.is_mismatch=*/true};
      });

  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          auto payload = ReadPayload(std::string(10, '1'));
          auto metadata = google::storage::v2::Object{};
          metadata.set_content_encoding("gzip");
          payload.set_metadata(std::move(metadata));
          return make_ready_future(ReadResponse(std::move(payload)));
        })
        .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), std::move(hash_function),
      std::move(hash_validator), mock_factory.AsStdFunction(),
      /*requested_length=*/10, "my-bucket", "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(10, '1')));
  // Should return Status::OK instead of DataLoss!
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));
}

TEST(AsyncReaderConnectionResume, NoResumeIfRequestSatisfied) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          return make_ready_future(
              ReadResponse(ReadPayload(std::string(10, '1'))));
        })
        .WillOnce([] {
          // Simulate transient error to trigger reconnection
          return make_ready_future(ReadResponse(TransientError()));
        });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  // Since we received 10 bytes for a 10-byte request, we should NOT attempt to
  // reconnect! The factory's Call should NOT be called a second time.
  EXPECT_CALL(mock_factory, Call(WithGeneration(1234), 10)).Times(0);

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);
  // Reconnect is bypassed, so OnFinish should NOT be called because we return
  // OK directly.
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), /*requested_length=*/10, "my-bucket",
      "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(10, '1')));
  // Should return Status::OK directly instead of TransientError!
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));
}

TEST(AsyncReaderConnectionResume, NoResumeIfRequestExceeded) {
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          return make_ready_future(
              ReadResponse(ReadPayload(std::string(15, '1'))));
        })
        .WillOnce([] {
          // Simulate transient error to trigger reconnection
          return make_ready_future(ReadResponse(TransientError()));
        });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  // Since we received 15 bytes for a 10-byte request, we should NOT attempt to
  // reconnect! The factory's Call should NOT be called a second time.
  EXPECT_CALL(mock_factory, Call(WithGeneration(1234), 15)).Times(0);

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);
  EXPECT_CALL(*resume_policy, OnFinish).Times(0);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction(), /*requested_length=*/10, "my-bucket",
      "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(15, '1')));
  // Should return Status::OK directly instead of TransientError!
  EXPECT_THAT(tested.Read().get(), VariantWith<Status>(IsOk()));
}

TEST(AsyncReaderConnectionResume, TranscodingFailsOnRealChecksumMismatch) {
  auto hash_function = std::make_shared<MockHashFunction>();
  EXPECT_CALL(*hash_function, Finish)
      .WillOnce(Return(storage::internal::HashValues{"crc32c", "md5"}));

  auto hash_validator = std::make_unique<MockHashValidator>();
  EXPECT_CALL(*hash_validator, ProcessHashValues).Times(1);
  EXPECT_CALL(std::move(*hash_validator), Finish)
      .WillOnce([](storage::internal::HashValues const&) {
        return storage::internal::HashValidator::Result{
            /*.received=*/{"wrong-crc32c", "wrong-md5"},
            /*.computed=*/{"crc32c", "md5"},
            /*.is_mismatch=*/true};
      });

  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0)).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          auto payload = ReadPayload(std::string(10, '1'));
          auto metadata = google::storage::v2::Object{};
          metadata.set_content_encoding("gzip");
          metadata.set_size(10);  // Set size equal to received bytes!
          payload.set_metadata(std::move(metadata));
          return make_ready_future(ReadResponse(std::move(payload)));
        })
        .WillOnce([] { return make_ready_future(ReadResponse(Status{})); });
    EXPECT_CALL(*mock, GetRequestMetadata).Times(AtMost(1));
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), std::move(hash_function),
      std::move(hash_validator), mock_factory.AsStdFunction(),
      /*requested_length=*/10, "my-bucket", "my-object");

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(10, '1')));
  // Should return InvalidArgumentError (mismatched checksums)!
  EXPECT_THAT(tested.Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
}

TEST(AsyncReaderConnectionResume, ConcurrentCancelAndMetadataDuringResume) {
  AsyncSequencer<bool> sequencer;
  promise<void> metadata_entered;
  future<void> metadata_entered_fut = metadata_entered.get_future();
  promise<void> release_metadata;
  future<void> release_metadata_fut = release_metadata.get_future();
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call)
      .WillOnce([&] {
        auto mock = std::make_unique<MockReader>();
        EXPECT_CALL(*mock, Cancel).Times(0);
        EXPECT_CALL(*mock, GetRequestMetadata).WillOnce([&] {
          metadata_entered.set_value();
          release_metadata_fut.get();
          return RpcMetadata{{{"hk", "v1"}}, {}};
        });
        EXPECT_CALL(*mock, Read)
            .WillOnce([] {
              return make_ready_future(
                  ReadResponse(ReadPayload(std::string(kReadSize, '1'))
                                   .set_metadata(MakeTestObject())));
            })
            .WillOnce([] {
              return make_ready_future(ReadResponse(TransientError()));
            });
        return make_ready_future(make_status_or(
            std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
      })
      .WillOnce([&sequencer] {
        return sequencer.PushBack("Open").then([&sequencer](future<bool>) {
          auto cancelled = std::make_shared<std::atomic<bool>>(false);
          auto mock = std::make_unique<MockReader>();
          EXPECT_CALL(*mock, Cancel).WillOnce([cancelled] {
            cancelled->store(true);
          });
          EXPECT_CALL(*mock, GetRequestMetadata)
              .WillOnce(Return(RpcMetadata{{{"hk", "v2"}}, {}}));
          EXPECT_CALL(*mock, Read).WillOnce([&sequencer, cancelled] {
            return sequencer.PushBack("Read2").then([cancelled](future<bool>) {
              if (cancelled->load()) {
                return ReadResponse(
                    Status(StatusCode::kCancelled, "cancelled"));
              }
              return ReadResponse(Status{});
            });
          });
          return make_status_or(
              std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock)));
        });
      });
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);
  EXPECT_CALL(*resume_policy, OnFinish)
      .WillOnce(Return(ResumePolicy::kContinue));

  AsyncReaderConnectionResume tested(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());

  EXPECT_THAT(tested.Read().get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '1')));

  future<ReadResponse> pending = tested.Read();
  ASSERT_FALSE(pending.is_ready());
  promise<bool> open = sequencer.PopFront();

  RpcMetadata paused_meta;
  std::thread metadata_thread(
      [&] { paused_meta = tested.GetRequestMetadata(); });
  metadata_entered_fut.get();

  // Install the replacement reader while `v1`'s `GetRequestMetadata()` is still
  // running on `metadata_thread`.
  open.set_value(true);
  RpcMetadata fresh_meta = tested.GetRequestMetadata();
  release_metadata.set_value();
  metadata_thread.join();

  EXPECT_THAT(paused_meta.headers, UnorderedElementsAre(Pair("hk", "v1")));
  EXPECT_THAT(fresh_meta.headers, UnorderedElementsAre(Pair("hk", "v2")));

  tested.Cancel();
  EXPECT_FALSE(pending.is_ready());
  sequencer.PopFront().set_value(true);
  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(AsyncReaderConnectionResume, ResumePolicyCanCallMetadataAndCancel) {
  ScopedLog log;
  MockAsyncReaderConnectionFactory mock_factory;
  EXPECT_CALL(mock_factory, Call).WillOnce([] {
    auto mock = std::make_unique<MockReader>();
    EXPECT_CALL(*mock, Cancel).Times(1);
    EXPECT_CALL(*mock, GetRequestMetadata)
        .WillOnce(Return(RpcMetadata{{{"hk", "v1"}}, {}}));
    EXPECT_CALL(*mock, Read)
        .WillOnce([] {
          return make_ready_future(
              ReadResponse(ReadPayload(std::string(kReadSize, '1'))));
        })
        .WillOnce(
            [] { return make_ready_future(ReadResponse(TransientError())); });
    return make_ready_future(make_status_or(
        std::unique_ptr<storage::AsyncReaderConnection>(std::move(mock))));
  });

  std::unique_ptr<AsyncReaderConnectionResume> tested;
  auto resume_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*resume_policy, OnStartSuccess).WillOnce([&] {
    EXPECT_THAT(tested->GetRequestMetadata().headers,
                UnorderedElementsAre(Pair("hk", "v1")));
  });
  EXPECT_CALL(*resume_policy, OnFinish).WillOnce([&](Status const&) {
    tested->Cancel();
    return ResumePolicy::kContinue;
  });

  tested = std::make_unique<AsyncReaderConnectionResume>(
      std::move(resume_policy), storage::internal::CreateNullHashFunction(),
      storage::internal::CreateNullHashValidator(),
      mock_factory.AsStdFunction());

  future<ReadResponse> first = tested->Read();
  ASSERT_TRUE(first.is_ready());
  EXPECT_THAT(first.get(),
              VariantWith<ReadPayload>(ContentsMatch(kReadSize, '1')));
  future<ReadResponse> second = tested->Read();
  ASSERT_TRUE(second.is_ready());
  EXPECT_THAT(second.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
  EXPECT_THAT(RetryRecords(log), IsEmpty());
}

TEST(AsyncReaderConnectionResume, OverrunLogBackendCanDestroyReader) {
  struct CallbackBackend : public LogBackend {
    std::function<void(LogRecord const&)> fn;
    void Process(LogRecord const& lr) override { fn(lr); }
    void ProcessWithOwnership(LogRecord lr) override { fn(lr); }
  };

  for (Status const& final_status : {Status{}, TransientError()}) {
    AsyncSequencer<ReadResponse> sequencer;
    MockAsyncReaderConnectionFactory mock_factory;
    EXPECT_CALL(mock_factory, Call(WithGeneration(0), 0))
        .WillOnce([&sequencer] {
          auto mock = std::make_unique<MockReader>();
          EXPECT_CALL(*mock, Cancel).Times(1);
          EXPECT_CALL(*mock, Read)
              .WillOnce([] {
                return make_ready_future(
                    ReadResponse(ReadPayload(std::string(15, '1'))));
              })
              .WillOnce([&sequencer] { return sequencer.PushBack("Read"); });
          return make_ready_future(
              make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
                  std::move(mock))));
        });

    auto resume_policy = std::make_unique<MockResumePolicy>();
    EXPECT_CALL(*resume_policy, OnStartSuccess).Times(1);
    EXPECT_CALL(*resume_policy, OnFinish).Times(0);

    auto connection = std::make_unique<AsyncReaderConnectionResume>(
        std::move(resume_policy), storage::internal::CreateNullHashFunction(),
        storage::internal::CreateNullHashValidator(),
        mock_factory.AsStdFunction(), /*requested_length=*/10, "my-bucket",
        "my-object");
    storage::AsyncToken token = MakeAsyncToken(connection.get());
    auto reader = std::make_unique<storage::AsyncReader>(std::move(connection));

    int overrun_logs = 0;
    auto backend = std::make_shared<CallbackBackend>();
    backend->fn = [&](LogRecord const& lr) {
      if (absl::StrContains(lr.message, "more bytes than requested")) {
        ++overrun_logs;
        reader.reset();
      }
    };
    LogSink::BackendId const id = LogSink::Instance().AddBackend(backend);
    struct RemoveGuard {
      LogSink::BackendId id;
      ~RemoveGuard() { LogSink::Instance().RemoveBackend(id); }
    } const guard{id};

    future<StatusOr<std::pair<ReadPayload, storage::AsyncToken>>> first =
        reader->Read(std::move(token));
    ASSERT_TRUE(first.is_ready());
    StatusOr<std::pair<ReadPayload, storage::AsyncToken>> chunk = first.get();
    ASSERT_STATUS_OK(chunk);
    EXPECT_THAT(chunk->first, ContentsMatch(15, '1'));

    future<StatusOr<std::pair<ReadPayload, storage::AsyncToken>>> second =
        reader->Read(std::move(chunk->second));
    ASSERT_FALSE(second.is_ready());
    sequencer.PopFront().set_value(ReadResponse(final_status));

    ASSERT_TRUE(second.is_ready());
    StatusOr<std::pair<ReadPayload, storage::AsyncToken>> done = second.get();
    ASSERT_STATUS_OK(done);
    EXPECT_FALSE(done->second.valid());
    EXPECT_EQ(overrun_logs, 1);
    EXPECT_EQ(reader, nullptr);
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

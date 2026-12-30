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

#include "google/cloud/storage/internal/async/object_descriptor_impl.h"
#include "google/cloud/storage/internal/async/options.h"

// TODO(v-pratap): Remove this when EnableMD5ValidationOption and
// EnableCrc32cValidationOption are removed.
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/reader.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/async/open_object.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/hash_validator.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_resume_policy.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/fake_completion_queue_impl.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/match.h"
#include "google/storage/v2/storage.pb.h"
#include <google/protobuf/text_format.h>
#include <google/protobuf/util/message_differencer.h>
#include <gmock/gmock.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

struct ObjectDescriptorImplTestPeer {
  static std::vector<std::int64_t> QueuedReadIds(
      ObjectDescriptorImpl const& impl) {
    std::lock_guard<std::mutex> lk(impl.mu_);
    std::vector<std::int64_t> ids;
    if (impl.stream_manager_->Empty()) return ids;
    auto it = impl.stream_manager_->GetFirstStream();
    for (auto const& r : it->stream->next_request.read_ranges()) {
      ids.push_back(r.read_id());
    }
    return ids;
  }

  static bool TryIsResuming(ObjectDescriptorImpl const& impl) {
    std::unique_lock<std::mutex> lk(impl.mu_, std::try_to_lock);
    if (!lk.owns_lock() || impl.stream_manager_->Empty()) return false;
    auto it = impl.stream_manager_->GetFirstStream();
    return it->stream && it->stream->resuming;
  }

  static void SetRangeHashFunction(
      ObjectDescriptorImpl& impl, std::int64_t read_id,
      std::shared_ptr<storage::internal::HashFunction> hash_function) {
    std::shared_ptr<ReadRange> range;
    {
      std::lock_guard<std::mutex> lk(impl.mu_);
      auto it = impl.stream_manager_->FindByRangeId(read_id);
      if (it == impl.stream_manager_->End()) return;
      range = it->active_ranges.at(read_id).range;
    }
    range->EnableFullObjectValidation(
        std::move(hash_function), storage::internal::CreateNullHashValidator(),
        /*is_transcoded=*/false, /*object_size=*/std::nullopt);
  }

  static std::int64_t ComputeInitialUnreadBytes(
      ObjectDescriptorImpl const& impl, std::int64_t start,
      std::int64_t length) {
    std::unique_lock<std::mutex> lk(impl.mu_);
    return impl.ComputeInitialUnreadBytes(start, length, lk);
  }

  static std::int64_t FirstStreamUnreadBytes(ObjectDescriptorImpl const& impl) {
    std::lock_guard<std::mutex> lk(impl.mu_);
    if (impl.stream_manager_->Empty()) return 0;
    return impl.stream_manager_->GetFirstStream()->total_unread_bytes;
  }
};

namespace {

using ::google::cloud::storage::testing::MockResumePolicy;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::FakeCompletionQueueImpl;
using ::google::cloud::testing_util::FakeSteadyClock;
using ::google::cloud::testing_util::InstallSpanCatcher;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::google::cloud::testing_util::OTelAttribute;
using ::google::cloud::testing_util::ScopedLog;
using ::google::cloud::testing_util::SpanHasAttributes;
using ::google::cloud::testing_util::SpanNamed;
using ::google::cloud::testing_util::StatusIs;
using ::google::protobuf::TextFormat;
using ::testing::_;
using ::testing::AllOf;
using ::testing::AnyNumber;
using ::testing::AtLeast;
using ::testing::AtMost;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::IsFalse;
using ::testing::IsTrue;
using ::testing::Not;
using ::testing::NotNull;
using ::testing::Optional;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::VariantWith;

using Request = google::storage::v2::BidiReadObjectRequest;
using Response = google::storage::v2::BidiReadObjectResponse;
using MockStream =
    google::cloud::mocks::MockAsyncStreamingReadWriteRpc<Request, Response>;
using MockFactory =
    ::testing::MockFunction<future<StatusOr<OpenStreamResult>>(Request)>;

auto constexpr kMetadataText = R"pb(
  bucket: "projects/_/buckets/test-bucket"
  name: "test-object"
  generation: 42
)pb";

auto NoResume() { return storage::LimitedErrorCountResumePolicy(0)(); }

// Returns a completion queue that never executes scheduled work, for tests
// that do not inspect range-cancellation notifications.
CompletionQueue IdleCompletionQueue() {
  return CompletionQueue(std::make_shared<FakeCompletionQueueImpl>());
}

// The `[gcs-retry]` records, in order. Everything else the library logs is
// noise for these tests.
std::vector<std::string> RetryRecords(ScopedLog& log) {
  std::vector<std::string> records;
  for (auto const& line : log.ExtractLines()) {
    if (absl::StrContains(line, "[gcs-retry]")) records.push_back(line);
  }
  return records;
}

auto MakeTested(
    std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactory make_stream,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream,
    std::function<bool()> transport_ok = [] { return true; }) {
  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  return std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), std::move(resume_policy), std::move(make_stream),
      std::move(read_object_spec), std::move(stream), std::move(options),
      std::move(transport_ok));
}

MATCHER_P(IsProtoEqualModuloRepeatedFieldOrdering, value,
          "Checks whether protos are equal, ignoring repeated field ordering") {
  std::string delta;
  google::protobuf::util::MessageDifferencer differencer;
  differencer.set_repeated_field_comparison(
      google::protobuf::util::MessageDifferencer::AS_SET);
  differencer.ReportDifferencesToString(&delta);
  if (differencer.Compare(arg, value)) return true;
  *result_listener << "\n" << delta;
  return false;
}

/// @test Verify opening a stream and closing it produces the expected results.
TEST(ObjectDescriptorImpl, LifecycleNoRead) {
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  auto response = Response{};
  EXPECT_TRUE(
      TextFormat::ParseFromString(kMetadataText, response.mutable_metadata()));
  tested->Start(std::move(response));
  EXPECT_TRUE(tested->metadata().has_value());

  auto expected_metadata = google::storage::v2::Object{};
  EXPECT_TRUE(TextFormat::ParseFromString(kMetadataText, &expected_metadata));
  EXPECT_THAT(tested->metadata(), Optional(IsProtoEqual(expected_metadata)));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  tested.reset();
}

/// @test A stream that closes cleanly must not be reported as a retry.
TEST(ObjectDescriptorImpl, CleanFinishIsNotReportedAsRetry) {
  ScopedLog log;

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then([](auto) { return Status{}; });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  // `LimitedErrorCountResumePolicy` returns `kContinue` for an OK status, so
  // the descriptor opens a replacement stream even after a clean close.
  EXPECT_CALL(factory, Call)
      .Times(AnyNumber())
      .WillRepeatedly([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });

  auto tested = MakeTested(storage::LimitedErrorCountResumePolicy(3)(),
                           factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  auto response = Response{};
  EXPECT_TRUE(
      TextFormat::ParseFromString(kMetadataText, response.mutable_metadata()));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  tested.reset();

  // The stream ended successfully, yet the resume policy still says
  // `kContinue`, so the descriptor reconnects. That reconnect must not be
  // reported: otherwise every completed download emits a warning.
  //
  // The replacement streams this test hands out do fail, and reporting *those*
  // is correct, so the invariant is specifically that no OK status is ever
  // described as an error.
  EXPECT_THAT(log.ExtractLines(), Not(Contains(HasSubstr("status=OK"))));
}

/// @test A re-open that follows a clean close uses the silent factory.
TEST(ObjectDescriptorImpl, CleanResumeUsesTheSilentFactory) {
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then([](auto) { return Status{}; });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  MockFactory clean_factory;
  // The re-open after the clean close must go to the silent factory. The
  // reporting one is used later, when the replacement re-open fails for good
  // and the descriptor queues a fresh stream; that is not what is under test
  // here, so it is merely permitted.
  EXPECT_CALL(factory, Call)
      .Times(AnyNumber())
      .WillRepeatedly([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });
  EXPECT_CALL(clean_factory, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  Options options;
  // Keep `MakeSubsequentStream()` out of the way.
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  factories.make_clean_resume_stream = clean_factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options,
      std::function<bool()>{});
  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  tested.reset();
}

/// @test A re-open that follows a stream failure uses the reporting factory.
///
/// Only the clean-close case is silenced. A resume that is recovering from a
/// broken stream may itself be throttled, and those retries are exactly the
/// stall the application cannot otherwise see.
TEST(ObjectDescriptorImpl, FailedResumeUsesTheReportingFactory) {
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return TransientError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  MockFactory clean_factory;
  EXPECT_CALL(factory, Call)
      .Times(AtLeast(1))
      .WillRepeatedly([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });
  // The stream failed, so nothing here may take the silent path.
  EXPECT_CALL(clean_factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  factories.make_clean_resume_stream = clean_factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options,
      std::function<bool()>{});
  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(false);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  tested.reset();
}

/// @test A permanent stream failure is not reported, even though it resumes.
///
/// The built-in resume policies only count failures, so they return
/// `kContinue` for `PERMISSION_DENIED` as well, and the descriptor re-opens.
/// It is the retry loop inside the factory that gives up on it. Nothing was
/// retried, so a "transient error" record would be misleading.
TEST(ObjectDescriptorImpl, NoRetryLogForPermanentStreamFailure) {
  ScopedLog log;

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return Status(StatusCode::kPermissionDenied, "uh-oh"); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  // The descriptor still re-opens: only the reporting changes, not whether the
  // stream is resumed.
  EXPECT_CALL(factory, Call)
      .Times(AtLeast(1))
      .WillRepeatedly([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options,
      std::function<bool()>{});
  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(false);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  tested.reset();

  EXPECT_THAT(RetryRecords(log), IsEmpty());
}

/// @test The attempt number counts consecutive resumes of the same stream.
///
/// The count has to restart with each new stream. A long-lived descriptor may
/// be resumed many times over its life, and a number that only ever grows says
/// nothing about how bad the current stall is.
TEST(ObjectDescriptorImpl, ResumeAttemptCountsConsecutiveFailures) {
  ScopedLog log;

  AsyncSequencer<bool> sequencer;
  auto make_failing_stream = [&sequencer](std::string const& name) {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Read).WillOnce([&sequencer, name]() {
      return sequencer.PushBack("Read/" + name).then([](auto) {
        return std::optional<Response>{};
      });
    });
    EXPECT_CALL(*stream, Finish).WillOnce([&sequencer, name]() {
      return sequencer.PushBack("Finish/" + name).then([](auto) {
        return TransientError();
      });
    });
    EXPECT_CALL(*stream, Cancel).Times(AtMost(1));
    return stream;
  };

  MockFactory factory;
  // The first resume re-opens successfully, which is what restarts the count.
  // The second one fails outright, so the stream that failed is resumed again
  // and its own count continues.
  EXPECT_CALL(factory, Call)
      .WillOnce([&](Request const&) {
        auto result = OpenStreamResult{
            std::make_shared<OpenStream>(make_failing_stream("s2")),
            Response{}};
        return make_ready_future(StatusOr<OpenStreamResult>(std::move(result)));
      })
      .WillOnce([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
      })
      .WillOnce([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      })
      // The descriptor gives up at that point and queues a replacement stream.
      .WillRepeatedly([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  factories.make_clean_resume_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(3)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(make_failing_stream("s1")), options,
      std::function<bool()>{});
  tested->Start(Response{});

  for (auto const& name : {std::string("s1"), std::string("s2")}) {
    auto read = sequencer.PopFrontWithName();
    EXPECT_EQ(read.second, "Read/" + name);
    read.first.set_value(false);

    auto finish = sequencer.PopFrontWithName();
    EXPECT_EQ(finish.second, "Finish/" + name);
    finish.first.set_value(true);
  }

  tested.reset();

  // The first stream fails: attempt 1. Its re-open succeeds, so the second
  // stream starts over: attempt 1 again. That re-open fails, and the same
  // stream is resumed once more: attempt 2.
  auto const matches = [](int attempt) {
    return AllOf(HasSubstr("[gcs-retry]"), HasSubstr("Open/resume"),
                 HasSubstr("attempt " + std::to_string(attempt)));
  };
  EXPECT_THAT(RetryRecords(log),
              ElementsAre(matches(1), matches(1), matches(2)));
}

/// @test Verify that Cancel() is called if OnFinish() is delayed.
TEST(ObjectDescriptorImpl, LifecycleCancelRacesWithFinish) {
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  // This time we expect Cancel() because we will delay OnFinish().
  EXPECT_CALL(*stream, Cancel).Times(1);

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  auto response = Response{};
  EXPECT_TRUE(
      TextFormat::ParseFromString(kMetadataText, response.mutable_metadata()));
  tested->Start(std::move(response));
  EXPECT_TRUE(tested->metadata().has_value());

  auto expected_metadata = google::storage::v2::Object{};
  EXPECT_TRUE(TextFormat::ParseFromString(kMetadataText, &expected_metadata));
  EXPECT_THAT(tested->metadata(), Optional(IsProtoEqual(expected_metadata)));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  // This pops the future that OnFinish() waits for.
  auto finish = sequencer.PopFrontWithName();
  EXPECT_EQ(finish.second, "Finish");

  // Reset the descriptor *before* OnFinish() gets to run. This invokes the
  // destructor, which calls Cancel() on any streams that have not yet been
  // removed by OnFinish().
  tested.reset();

  // Now allow OnFinish() to run.
  finish.first.set_value(true);
}

/// @test Read a single stream and then close.
TEST(ObjectDescriptorImpl, ReadSingleRange) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
  )pb";
  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 20000 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));
  EXPECT_TRUE(tested->metadata().has_value());

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto expected_metadata = google::storage::v2::Object{};
  EXPECT_TRUE(TextFormat::ParseFromString(kMetadataText, &expected_metadata));
  EXPECT_THAT(tested->metadata(), Optional(IsProtoEqual(expected_metadata)));

  auto s1 = tested->Read({20000, 100});
  auto s1r1 = s1->Read();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);
  read1.first.set_value(true);

  // The future returned by `Read()` should become satisfied at this point.
  // We expect it to contain the right data.
  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));
  // Since the `range_end()` flag is set, we expect the stream to finish with
  // success.
  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test Reading multiple ranges creates a single request.
TEST(ObjectDescriptorImpl, ReadMultipleRanges) {
  auto constexpr kLength = 100;
  auto constexpr kOffset = 20000;
  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
  )pb";
  auto constexpr kRequest2 = R"pb(
    read_ranges { read_id: 2 read_offset: 40000 read_length: 100 }
    read_ranges { read_id: 3 read_offset: 60000 read_length: 100 }
  )pb";
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 20000 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest2, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });

  EXPECT_CALL(*stream, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          // Simulate a response with 3 out of order messages.
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillRepeatedly([&]() {
        return sequencer.PushBack("Read[2]").then(
            [&](auto) { return std::optional<Response>{}; });
      });

  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));
  EXPECT_TRUE(tested->metadata().has_value());

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({kOffset, kLength});
  ASSERT_THAT(s1, NotNull());

  // Asking for data should result in an immediate `Write()` message with the
  // first range.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");

  // Additional ranges are queued until the first `Write()` call is completed.
  auto s2 = tested->Read({2 * kOffset, kLength});
  ASSERT_THAT(s2, NotNull());

  auto s3 = tested->Read({3 * kOffset, kLength});
  ASSERT_THAT(s3, NotNull());

  // Complete the first `Write()` call, that should result in a second
  // `Write()` call with the two additional ranges.
  next.first.set_value(true);

  // And then the follow up `Write()` message with the queued information.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[2]");
  next.first.set_value(true);

  auto s1r1 = s1->Read();
  auto s2r1 = s2->Read();
  auto s3r1 = s3->Read();
  EXPECT_FALSE(s1r1.is_ready());
  EXPECT_FALSE(s2r1.is_ready());
  EXPECT_FALSE(s3r1.is_ready());

  read1.first.set_value(true);

  // The future returned by `Read()` should become satisfied at this point.
  // We expect it to contain the right data.
  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));
  // Since the `range_end()` flag is set, we expect the stream to finish with
  // success.
  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  // Simulate a clean shutdown with an unrecoverable error.
  auto last_read = sequencer.PopFrontWithName();
  EXPECT_EQ(last_read.second, "Read[2]");
  last_read.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_TRUE(s2r1.is_ready());
  EXPECT_TRUE(s3r1.is_ready());
  EXPECT_THAT(s2r1.get(), VariantWith<Status>(PermanentError()));
  EXPECT_THAT(s3r1.get(), VariantWith<Status>(PermanentError()));
}

/// @test Reading a range may require many messages.
TEST(ObjectDescriptorImpl, ReadSingleRangeManyMessages) {
  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
  )pb";
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 20000 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
      }
    }
  )pb";
  auto constexpr kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 20026 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
      }
    }
  )pb";
  auto constexpr kOffset = 20000;
  auto constexpr kLength = 100;

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });

  EXPECT_CALL(*stream, Read)
      .WillOnce([&]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read[2]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(response);
        });
      })
      .WillRepeatedly([&]() {
        return sequencer.PushBack("Read[3]").then(
            [&](auto) { return std::optional<Response>{}; });
      });

  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));
  EXPECT_TRUE(tested->metadata().has_value());

  auto read = sequencer.PopFrontWithName();
  EXPECT_EQ(read.second, "Read[1]");

  auto s1 = tested->Read({kOffset, kLength});
  ASSERT_THAT(s1, NotNull());

  // Asking for data should result in an immediate `Write()` message with the
  // first range.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);

  auto s1r1 = s1->Read();
  EXPECT_FALSE(s1r1.is_ready());

  read.first.set_value(true);

  // The future returned by `Read()` should become satisfied at this point.
  // We expect it to contain the right data.
  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));

  auto s1r2 = s1->Read();
  EXPECT_FALSE(s1r2.is_ready());

  read = sequencer.PopFrontWithName();
  EXPECT_EQ(read.second, "Read[2]");
  read.first.set_value(true);

  // The future returned by `Read()` should become satisfied at this point.
  // We expect it to contain the right data.
  EXPECT_THAT(s1r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));

  // Since the `range_end()` flag is set, we expect the stream to finish with
  // success.
  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  auto last_read = sequencer.PopFrontWithName();
  EXPECT_EQ(last_read.second, "Read[3]");
  last_read.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test When the underlying stream fails with unrecoverable errors all ranges
/// fail.
TEST(ObjectDescriptorImpl, AllRangesFailOnUnrecoverableError) {
  auto constexpr kLength = 100;
  auto constexpr kOffset = 20000;
  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
  )pb";
  auto constexpr kRequest2 = R"pb(
    read_ranges { read_id: 2 read_offset: 40000 read_length: 100 }
    read_ranges { read_id: 3 read_offset: 60000 read_length: 100 }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest2, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });

  EXPECT_CALL(*stream, Read).WillOnce([&]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });

  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  tested->Start(Response{});
  EXPECT_FALSE(tested->metadata().has_value());

  auto read = sequencer.PopFrontWithName();
  EXPECT_EQ(read.second, "Read[1]");

  auto s1 = tested->Read({kOffset, kLength});
  ASSERT_THAT(s1, NotNull());

  // Asking for data should result in an immediate `Write()` message with the
  // first range.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");

  // Additional ranges are queued until the first `Write()` call is completed.
  auto s2 = tested->Read({2 * kOffset, kLength});
  ASSERT_THAT(s2, NotNull());

  auto s3 = tested->Read({3 * kOffset, kLength});
  ASSERT_THAT(s3, NotNull());

  // Complete the first `Write()` call, that should result in a second
  // `Write()` call with the two additional ranges.
  next.first.set_value(true);

  // And then the follow up `Write()` message with the queued information.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[2]");
  next.first.set_value(true);

  auto s1r1 = s1->Read();
  auto s2r1 = s2->Read();
  auto s3r1 = s3->Read();
  EXPECT_FALSE(s1r1.is_ready());
  EXPECT_FALSE(s2r1.is_ready());
  EXPECT_FALSE(s3r1.is_ready());

  // Simulate a failure.
  read.first.set_value(false);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  // All the ranges fail with the same error.
  EXPECT_THAT(s1r1.get(), VariantWith<Status>(PermanentError()));
  EXPECT_THAT(s2r1.get(), VariantWith<Status>(PermanentError()));
  EXPECT_THAT(s3r1.get(), VariantWith<Status>(PermanentError()));
}

auto InitialStream(AsyncSequencer<bool>& sequencer) {
  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
  )pb";
  auto constexpr kRequest2 = R"pb(
    read_ranges { read_id: 2 read_offset: 40000 read_length: 100 }
    read_ranges { read_id: 3 read_offset: 60000 read_length: 100 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      read_range { read_id: 1 read_offset: 20000 }
      checksummed_data { content: "0123456789" crc32c: 0x280c069e }
    }
    object_data_ranges {
      read_range { read_id: 2 read_offset: 40000 }
      checksummed_data { content: "0123456789" crc32c: 0x280c069e }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 3 read_offset: 40000 }
      checksummed_data { content: "0123456789" crc32c: 0x280c069e }
    }
  )pb";

  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));  // Always called by OpenStream
  EXPECT_CALL(*stream, Write)
      .WillOnce([=, &sequencer](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest2, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });

  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });

  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return TransientError(); });
  });

  return stream;
}

/// @test Verify that resuming a stream adjusts all offsets.
TEST(ObjectDescriptorImpl, ResumeRangesOnRecoverableError) {
// There is a problem with this test and certain versions of MSVC (19.43.34808)
// skipping it on WIN32 for now.
#ifdef _WIN32
  GTEST_SKIP();
#endif

  ScopedLog log;

  auto constexpr kLength = 100;
  auto constexpr kOffset = 20000;
  auto constexpr kReadSpecText = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 24
    if_generation_match: 42
  )pb";
  // The resume request should include all the remaining ranges, starting from
  // the remaining offset (10 bytes after the start).
  auto constexpr kResumeRequest = R"pb(
    read_object_spec {
      bucket: "test-only-invalid"
      object: "test-object"
      generation: 24
      if_generation_match: 42
      read_handle { handle: "handle-12345" }
    }
    read_ranges { read_id: 1 read_offset: 20010 read_length: 90 }
    read_ranges { read_id: 2 read_offset: 40010 read_length: 90 }
  )pb";
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  AsyncSequencer<bool> sequencer;
  Request expected_resume_request;
  ASSERT_TRUE(
      TextFormat::ParseFromString(kResumeRequest, &expected_resume_request));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& request) {
    EXPECT_THAT(request, IsProtoEqualModuloRepeatedFieldOrdering(
                             expected_resume_request));
    // Resume with an unrecoverable failure to simplify the test.
    return sequencer.PushBack("Factory").then(
        [](auto) { return StatusOr<OpenStreamResult>(PermanentError()); });
  });

  auto spec = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kReadSpecText, &spec));
  auto tested = MakeTested(
      storage::LimitedErrorCountResumePolicy(1)(), factory.AsStdFunction(),
      spec, std::make_shared<OpenStream>(InitialStream(sequencer)));
  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));
  EXPECT_TRUE(tested->metadata().has_value());

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({kOffset, kLength});
  ASSERT_THAT(s1, NotNull());

  // Asking for data should result in an immediate `Write()` message with the
  // first range.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");

  // Additional ranges are queued until the first `Write()` call is completed.
  auto s2 = tested->Read({2 * kOffset, kLength});
  ASSERT_THAT(s2, NotNull());

  auto s3 = tested->Read({3 * kOffset, kLength});
  ASSERT_THAT(s3, NotNull());

  // Complete the first `Write()` call, that should result in a second
  // `Write()` call with the two additional ranges.
  next.first.set_value(true);

  // And then the follow up `Write()` message with the queued information.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[2]");
  next.first.set_value(true);

  auto s1r1 = s1->Read();
  auto s2r1 = s2->Read();
  auto s3r1 = s3->Read();
  EXPECT_FALSE(s1r1.is_ready());
  EXPECT_FALSE(s2r1.is_ready());
  EXPECT_FALSE(s3r1.is_ready());

  // Simulate a partial read.
  read1.first.set_value(true);
  // The ranges should have some data.
  EXPECT_TRUE(s1r1.is_ready());
  EXPECT_TRUE(s2r1.is_ready());
  EXPECT_TRUE(s3r1.is_ready());

  auto expected_r1 = VariantWith<storage::ReadPayload>(ResultOf(
      "contents are",
      [](storage::ReadPayload const& p) { return p.contents(); },
      ElementsAre(std::string_view{"0123456789"})));

  EXPECT_THAT(s1r1.get(), expected_r1);
  EXPECT_THAT(s2r1.get(), expected_r1);
  EXPECT_THAT(s3r1.get(), expected_r1);

  auto s1r2 = s1->Read();
  auto s2r2 = s2->Read();
  auto s3r2 = s3->Read();
  EXPECT_FALSE(s1r2.is_ready());
  EXPECT_FALSE(s2r2.is_ready());
  // The third range should be fully done.
  EXPECT_TRUE(s3r2.is_ready());
  EXPECT_THAT(s3r2.get(), VariantWith<Status>(IsOk()));

  // Simulate the recoverable failure.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(false);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Factory");
  next.first.set_value(true);

  // All the ranges fail with the same error.
  EXPECT_THAT(s1r2.get(), VariantWith<Status>(PermanentError()));
  EXPECT_THAT(s2r2.get(), VariantWith<Status>(PermanentError()));

  // The first failure was recoverable, so the descriptor resumed the stream.
  // That has to be visible, otherwise the application only sees the extra
  // latency.
  EXPECT_THAT(log.ExtractLines(),
              Contains(AllOf(HasSubstr("[gcs-retry]"), HasSubstr("Open/resume"),
                             HasSubstr("test-only-invalid/test-object"))));
}

Status RedirectError(std::string_view handle, std::string_view token) {
  auto details = [&] {
    auto redirected = google::storage::v2::BidiReadObjectRedirectedError{};
    redirected.mutable_read_handle()->set_handle(std::string(handle));
    redirected.set_routing_token(std::string(token));
    auto details_proto = google::rpc::Status{};
    details_proto.set_code(grpc::StatusCode::UNAVAILABLE);
    details_proto.set_message("redirect");
    (void)details_proto.add_details()->PackFrom(redirected);

    std::string details;
    (void)details_proto.SerializeToString(&details);
    return details;
  };

  return google::cloud::MakeStatusFromRpcError(
      grpc::Status(grpc::StatusCode::UNAVAILABLE, "redirect", details()));
}

/// @test Verify that resuming a stream uses a handle and routing token.
TEST(ObjectDescriptorImpl, PendingFinish) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  AsyncSequencer<bool> sequencer;

  auto initial_stream = [&sequencer]() {
    auto constexpr kRequest1 = R"pb(
      read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
    )pb";

    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Cancel)
        .Times(AtMost(1));  // Always called by OpenStream
    EXPECT_CALL(*stream, Write)
        .WillOnce([=, &sequencer](Request const& request, grpc::WriteOptions) {
          auto expected = Request{};
          EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
          EXPECT_THAT(request, IsProtoEqual(expected));
          return sequencer.PushBack("Write[1]").then([](auto) {
            return false;
          });
        });

    EXPECT_CALL(*stream, Read).WillOnce([&]() {
      return sequencer.PushBack("Read[1]").then(
          [](auto) { return std::optional<Response>{}; });
    });

    EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
      return sequencer.PushBack("Finish").then(
          [](auto) { return TransientError(); });
    });

    return stream;
  };

  auto constexpr kLength = 100;
  auto constexpr kOffset = 20000;
  auto constexpr kReadSpecText = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 24
    if_generation_match: 42
  )pb";

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  auto spec = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kReadSpecText, &spec));
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(), spec,
                           std::make_shared<OpenStream>(initial_stream()));
  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));
  EXPECT_TRUE(tested->metadata().has_value());

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({kOffset, kLength});
  ASSERT_THAT(s1, NotNull());

  // Asking for data should result in an immediate `Write()` message with the
  // first range.
  auto write1 = sequencer.PopFrontWithName();
  EXPECT_EQ(write1.second, "Write[1]");

  // Simulate a (nearly) simultaneous error where `Write()` fails while `Read()`
  // is still parked: `OnWrite()` requests `Finish()`, which `OpenStream` defers
  // until `Read()` drains.
  write1.first.set_value(false);
  EXPECT_TRUE(sequencer.empty());
  read1.first.set_value(false);
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  // The ranges fails with the same error.
  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(TransientError()));
}

/// @test Verify that resuming a stream uses a handle and routing token.
TEST(ObjectDescriptorImpl, ResumeUsesRouting) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  AsyncSequencer<bool> sequencer;

  auto initial_stream = [&sequencer]() {
    auto constexpr kRequest1 = R"pb(
      read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
    )pb";

    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Cancel).Times(AtMost(1));
    EXPECT_CALL(*stream, Write)
        .WillOnce([=, &sequencer](Request const& request, grpc::WriteOptions) {
          auto expected = Request{};
          EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
          EXPECT_THAT(request, IsProtoEqual(expected));
          return sequencer.PushBack("Write[1]").then([](auto f) {
            return f.get();
          });
        });

    EXPECT_CALL(*stream, Read).WillOnce([&]() {
      return sequencer.PushBack("Read[1]").then(
          [](auto) { return std::optional<Response>{}; });
    });

    EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
      return sequencer.PushBack("Finish").then([](auto) {
        return RedirectError("handle-redirect-3456", "token-redirect-3456");
      });
    });

    return stream;
  };

  auto constexpr kLength = 100;
  auto constexpr kOffset = 20000;
  auto constexpr kReadSpecText = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 24
    if_generation_match: 42
  )pb";
  // The resume request should include all the remaining ranges, starting from
  // the remaining offset (10 bytes after the start).
  auto constexpr kResumeRequest = R"pb(
    read_object_spec {
      bucket: "test-only-invalid"
      object: "test-object"
      generation: 24
      if_generation_match: 42
      read_handle { handle: "handle-redirect-3456" }
      routing_token: "token-redirect-3456"
    }
    read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
  )pb";

  Request expected_resume_request;
  ASSERT_TRUE(
      TextFormat::ParseFromString(kResumeRequest, &expected_resume_request));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& request) {
    EXPECT_THAT(request, IsProtoEqualModuloRepeatedFieldOrdering(
                             expected_resume_request));
    // Resume with an unrecoverable failure to simplify the test.
    return sequencer.PushBack("Factory").then(
        [](auto) { return StatusOr<OpenStreamResult>(PermanentError()); });
  });

  auto spec = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kReadSpecText, &spec));
  auto tested = MakeTested(storage::LimitedErrorCountResumePolicy(1)(),
                           factory.AsStdFunction(), spec,
                           std::make_shared<OpenStream>(initial_stream()));
  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));
  EXPECT_TRUE(tested->metadata().has_value());

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({kOffset, kLength});
  ASSERT_THAT(s1, NotNull());

  // Asking for data should result in an immediate `Write()` message with the
  // first range.
  auto write1 = sequencer.PopFrontWithName();
  EXPECT_EQ(write1.second, "Write[1]");

  // Simulate the recoverable failure.
  read1.first.set_value(false);
  write1.first.set_value(false);
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Factory");
  next.first.set_value(true);

  // The ranges fails with the same error.
  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(PermanentError()));
}

Status PartialFailure(std::int64_t read_id) {
  auto details = [&] {
    auto error = google::storage::v2::BidiReadObjectError{};
    auto& range_error = *error.add_read_range_errors();
    range_error.set_read_id(read_id);
    range_error.mutable_status()->set_code(grpc::StatusCode::INVALID_ARGUMENT);
    range_error.mutable_status()->set_message("out of range read");

    auto details_proto = google::rpc::Status{};
    details_proto.set_code(grpc::StatusCode::INVALID_ARGUMENT);
    details_proto.set_message("some reads are out of range");
    (void)details_proto.add_details()->PackFrom(error);

    std::string details;
    (void)details_proto.SerializeToString(&details);
    return details;
  };

  return google::cloud::MakeStatusFromRpcError(
      grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "redirect", details()));
}

/// @test When the underlying stream fails with unrecoverable errors all ranges
/// fail.
TEST(ObjectDescriptorImpl, RecoverFromPartialFailure) {
  ScopedLog log;

  auto constexpr kLength = 100;
  auto constexpr kOffset = 20000;
  auto constexpr kReadSpecText = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 24
    if_generation_match: 42
  )pb";
  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
  )pb";
  auto constexpr kRequest2 = R"pb(
    read_ranges { read_id: 2 read_offset: 4000000 read_length: 100 }
    read_ranges { read_id: 3 read_offset: 60000 read_length: 100 }
  )pb";

  // The resume request should include all the remaining ranges.
  auto constexpr kResumeRequest = R"pb(
    read_object_spec {
      bucket: "test-only-invalid"
      object: "test-object"
      generation: 24
      if_generation_match: 42
    }
    read_ranges { read_id: 1 read_offset: 20000 read_length: 100 }
    read_ranges { read_id: 3 read_offset: 60000 read_length: 100 }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      })
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest2, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });

  EXPECT_CALL(*stream, Read).WillOnce([&]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });

  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then([](auto) {
      // Return an error, indicating that range #2 is invalid. It should
      // resume with the new ranges.
      return PartialFailure(2);
    });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  Request expected_resume_request;
  ASSERT_TRUE(
      TextFormat::ParseFromString(kResumeRequest, &expected_resume_request));
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& request) {
    EXPECT_THAT(request, IsProtoEqualModuloRepeatedFieldOrdering(
                             expected_resume_request));
    // Resume with an unrecoverable failure to simplify the test.
    return sequencer.PushBack("Factory").then(
        [](auto) { return StatusOr<OpenStreamResult>(PermanentError()); });
  });

  auto spec = google::storage::v2::BidiReadObjectSpec{};
  EXPECT_TRUE(TextFormat::ParseFromString(kReadSpecText, &spec));
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(), spec,
                           std::make_shared<OpenStream>(std::move(stream)));
  tested->Start(Response{});
  EXPECT_FALSE(tested->metadata().has_value());

  auto read = sequencer.PopFrontWithName();
  EXPECT_EQ(read.second, "Read[1]");

  auto s1 = tested->Read({kOffset, kLength});
  ASSERT_THAT(s1, NotNull());

  // Asking for data should result in an immediate `Write()` message with the
  // first range.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");

  // Additional ranges are queued until the first `Write()` call is completed.
  auto s2 = tested->Read({2 * kOffset * 100, kLength});
  ASSERT_THAT(s2, NotNull());

  auto s3 = tested->Read({3 * kOffset, kLength});
  ASSERT_THAT(s3, NotNull());

  // Complete the first `Write()` call, that should result in a second
  // `Write()` call with the two additional ranges.
  next.first.set_value(true);

  // And then the follow up `Write()` message with the queued information.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[2]");
  next.first.set_value(true);

  auto s1r1 = s1->Read();
  auto s2r1 = s2->Read();
  auto s3r1 = s3->Read();
  EXPECT_FALSE(s1r1.is_ready());
  EXPECT_FALSE(s2r1.is_ready());
  EXPECT_FALSE(s3r1.is_ready());

  // Simulate a failure.
  read.first.set_value(false);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  // Range 2 should fail with the invalid argument error.
  EXPECT_THAT(s2r1.get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Factory");
  next.first.set_value(true);

  // All the other ranges fail with the same error.
  EXPECT_THAT(s1r1.get(), VariantWith<Status>(PermanentError()));
  EXPECT_THAT(s3r1.get(), VariantWith<Status>(PermanentError()));

  // The stream ended to report a per-range error, and range #2 was completed
  // with that error rather than retried. Re-opening the stream carries the
  // ranges that are left; it is not a retry of anything, and calling it one
  // would attach a "transient error retried" warning to a permanent failure
  // the application has already been told about.
  EXPECT_THAT(log.ExtractLines(), Not(Contains(HasSubstr("[gcs-retry]"))));
}

/// @test Verify that subsequent streams are created lazily on demand rather
/// than proactively on Start().
TEST(ObjectDescriptorImpl, LazyStreamCreation) {
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write(_, _)).WillOnce([](Request const&, auto) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream, Read).WillOnce([&] {
    return sequencer.PushBack("Read").then(
        [](auto) { return std::optional<Response>(); });
  });
  EXPECT_CALL(*stream, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));  // Always called by OpenStream

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).WillOnce([&] {
    return sequencer.PushBack("Read2").then(
        [](auto) { return std::optional<Response>(); });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  // Calling MakeSubsequentStream() once must invoke the factory exactly once
  // (no speculative pre-opening on Start() and no extra N+1 stream queued after
  // stream2 opens).
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& request) {
    EXPECT_TRUE(request.read_ranges().empty());
    return sequencer.PushBack("Factory").then([&stream2](future<bool>) {
      return StatusOr<OpenStreamResult>(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));

  tested->Start(Response{});

  auto read_called = sequencer.PopFrontWithName();
  EXPECT_EQ(read_called.second, "Read");
  EXPECT_TRUE(sequencer.empty());

  // Make stream1 busy, then request a subsequent stream on demand.
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();

  auto factory_called = sequencer.PopFrontWithName();
  EXPECT_EQ(factory_called.second, "Factory");
  factory_called.first.set_value(true);

  auto read2_called = sequencer.PopFrontWithName();
  EXPECT_EQ(read2_called.second, "Read2");
  EXPECT_TRUE(sequencer.empty());

  tested->Cancel();
  read_called.first.set_value(false);
  read2_called.first.set_value(false);
}

/// @test Verify a new stream is used if all existing streams are busy.
TEST(ObjectDescriptorImpl, MakeSubsequentStreamCreatesNewWhenAllBusy) {
  AsyncSequencer<bool> sequencer;

  // Setup for the first stream, which remains open and busy.
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
        EXPECT_EQ(request.read_ranges(0).read_length(), 100);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  // Setup for the second stream, opened on demand by MakeSubsequentStream().
  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
        EXPECT_EQ(request.read_ranges(0).read_length(), 200);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  // Factory is called once on demand by MakeSubsequentStream() for stream2.
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  // Start a read on stream1 to make it busy.
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});

  // Since stream1 is busy, MakeSubsequentStream() opens stream2 on demand.
  tested->MakeSubsequentStream();
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  // A new read is routed to stream2.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});

  tested->Cancel();
  read1.first.set_value(false);
  read2.first.set_value(false);
}

/// @test Verify reusing an idle stream that is already last is a no-op.
TEST(ObjectDescriptorImpl, MakeSubsequentStreamReusesIdleStreamAlreadyLast) {
  AsyncSequencer<bool> sequencer;

  // Setup for the first and only stream.
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
        EXPECT_EQ(request.read_ranges(0).read_length(), 100);
        return make_ready_future(true);
      });

  EXPECT_CALL(*stream1, Read)
      .WillOnce([&] {  // From Start()
        return sequencer.PushBack("Read[1.1]").then([](auto) {
          auto resp = Response{};
          auto* r = resp.add_object_data_ranges();
          r->set_range_end(true);
          r->mutable_read_range()->set_read_id(0);
          r->mutable_read_range()->set_read_offset(0);
          return std::make_optional(std::move(resp));
        });
      })
      .WillOnce([&] {  // Park stream1 open and idle before reuse check.
        return sequencer.PushBack("Read[1.2]").then([](auto) {
          return std::optional<Response>{};
        });
      });

  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream1)));
  auto start_response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(
      R"pb(object_data_ranges { read_range { read_id: 0 read_offset: 0 } })pb",
      &start_response));
  tested->Start(std::move(start_response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1.1]");
  read1.first.set_value(true);

  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[1.2]");

  // stream1 is still alive and idle; MakeSubsequentStream() reuses it without
  // invoking the factory, and a follow-up Read() writes directly to stream1.
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});

  tested->Cancel();
  read2.first.set_value(false);
  tested.reset();
}

/// @test Verify an idle stream at the front is moved to the back and reused.
TEST(ObjectDescriptorImpl, MakeSubsequentStreamReusesAndMovesIdleStream) {
  AsyncSequencer<bool> sequencer;

  // First stream setup
  auto stream1 = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
          EXPECT_EQ(request.read_ranges(0).read_length(), 100);
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 200);
          EXPECT_EQ(request.read_ranges(0).read_length(), 300);
          return make_ready_future(true);
        });
  }

  EXPECT_CALL(*stream1, Read)
      .WillOnce([&] {  // From Start()
        return sequencer.PushBack("Read[1.1]").then([](auto) {
          return std::make_optional(Response{});
        });
      })
      .WillOnce([] {  // Complete reader1 (read_id=1) so stream1 becomes idle.
        auto response = Response{};
        auto* r = response.add_object_data_ranges();
        r->set_range_end(true);
        r->mutable_read_range()->set_read_id(1);
        r->mutable_read_range()->set_read_offset(0);
        return make_ready_future(std::make_optional(std::move(response)));
      })
      .WillOnce([&] {  // Keep stream1 open and idle until teardown.
        return sequencer.PushBack("Read[1.parked]").then([](auto) {
          return std::optional<Response>{};
        });
      });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  // Second stream setup
  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write(_, _))
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
        EXPECT_EQ(request.read_ranges(0).read_length(), 200);
        return sequencer.PushBack("Write[2.1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream2, Read).WillOnce([&] {
    return sequencer.PushBack("Read[2.1]").then([](auto) {
      return std::optional<Response>{};
    });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  // Factory is called exactly once (for stream2 on the first
  // MakeSubsequentStream()); the second MakeSubsequentStream() reuses idle
  // stream1.
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&] {
    auto resp = Response{};
    EXPECT_TRUE(TextFormat::ParseFromString(R"pb(object_data_ranges {
                                                   read_range {
                                                     read_id: 0
                                                     read_offset: 0
                                                   }
                                                 })pb",
                                            &resp));
    return make_ready_future(StatusOr<OpenStreamResult>(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), std::move(resp)}));
  });

  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream1)));

  auto start_response = Response{};
  ASSERT_TRUE(TextFormat::ParseFromString(
      R"pb(object_data_ranges { read_range { read_id: 0 read_offset: 0 } })pb",
      &start_response));
  tested->Start(std::move(start_response));

  auto read1_1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1_1.second, "Read[1.1]");

  // Make stream1 busy
  auto reader1 = tested->Read({0, 100});

  // Create and switch to a new stream. This happens before the first
  // stream is finished.
  tested->MakeSubsequentStream();

  auto read2_1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2_1.second, "Read[2.1]");

  // Make stream2 busy
  auto reader2 = tested->Read({100, 200});
  auto write2_1 = sequencer.PopFrontWithName();
  EXPECT_EQ(write2_1.second, "Write[2.1]");
  write2_1.first.set_value(true);  // Complete write immediately

  // Make stream1 IDLE while keeping it parked and alive.
  auto r1f1 = reader1->Read();
  read1_1.first.set_value(true);
  auto read1_parked = sequencer.PopFrontWithName();
  EXPECT_EQ(read1_parked.second, "Read[1.parked]");
  ASSERT_THAT(r1f1.get(), VariantWith<storage::ReadPayload>(_));
  auto r1f2 = reader1->Read();
  ASSERT_THAT(r1f2.get(), VariantWith<Status>(IsOk()));

  // Call MakeSubsequentStream. It finds idle stream1, moves it, and returns
  // without calling factory. reader3 must write directly to stream1.
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  auto reader3 = tested->Read({200, 300});
  tested->Cancel();
  read1_parked.first.set_value(false);
  read2_1.first.set_value(false);
  tested.reset();
}

/// @test Verify that a successful resume executes the OnResume logic correctly.
TEST(ObjectDescriptorImpl, OnResumeSuccessful) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  // To keep Stream 1 alive during startup, the first Read returns a valid
  // (empty) response. Subsequent reads return nullopt to trigger the
  // Finish/Resume logic.
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&] {
        return sequencer.PushBack("Read[1]").then(
            [](auto) { return std::make_optional(Response{}); });
      })
      .WillRepeatedly([&] {
        return sequencer.PushBack("Read[Loop]").then([](auto) {
          return std::optional<Response>{};
        });
      });

  EXPECT_CALL(*stream1, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish[1]").then([](auto) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Write)
      .WillOnce([&](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  // The resumed stream to starts reading immediately.
  EXPECT_CALL(*stream2, Read).WillRepeatedly([&] {
    return sequencer.PushBack("Read[2]").then(
        [](auto) { return std::make_optional(Response{}); });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](auto) {
    return sequencer.PushBack("ResumeFactory").then([&](auto) {
      return StatusOr<OpenStreamResult>(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  auto tested = MakeTested(storage::LimitedErrorCountResumePolicy(1)(),
                           factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream1)));

  tested->Start(Response{});
  auto r1 = sequencer.PopFrontWithName();
  EXPECT_EQ(r1.second, "Read[1]");
  r1.first.set_value(true);

  // Register the read range.
  auto reader = tested->Read({0, 100});

  bool write1_seen = false;
  bool read_loop_seen = false;
  promise<bool> fail_stream_promise;

  while (!write1_seen || !read_loop_seen) {
    auto event = sequencer.PopFrontWithName();
    if (event.second == "Write[1]") {
      EXPECT_FALSE(write1_seen);
      write1_seen = true;
      event.first.set_value(true);
    } else if (event.second == "Read[Loop]") {
      EXPECT_FALSE(read_loop_seen);
      read_loop_seen = true;
      fail_stream_promise = std::move(event.first);
    } else {
      FAIL() << "Unexpected event: " << event.second;
    }
  }

  // Trigger Failure on Stream 1.
  fail_stream_promise.set_value(true);

  auto f1 = sequencer.PopFrontWithName();
  EXPECT_EQ(f1.second, "Finish[1]");
  f1.first.set_value(true);

  auto resume = sequencer.PopFrontWithName();
  EXPECT_EQ(resume.second, "ResumeFactory");
  resume.first.set_value(true);

  // The OnResume block calls OnRead, which triggers Read() on Stream 2.
  auto r2 = sequencer.PopFrontWithName();
  EXPECT_EQ(r2.second, "Read[2]");
  r2.first.set_value(true);

  tested.reset();
}

/// @test Verify Read() behavior when all streams have failed permanently.
TEST(ObjectDescriptorImpl, ReadFailsWhenAllStreamsAreDead) {
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();

  // Initial Read returns empty (EOF) to trigger Finish
  EXPECT_CALL(*stream, Read).WillOnce([&] {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });

  EXPECT_CALL(*stream, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));

  tested->Start(Response{});

  auto e1 = sequencer.PopFrontWithName();
  EXPECT_EQ(e1.second, "Read[1]");
  e1.first.set_value(true);

  auto finish = sequencer.PopFrontWithName();
  EXPECT_EQ(finish.second, "Finish");
  finish.first.set_value(true);

  // At this point, the only active stream failed permanently and was removed.
  // The manager is now EMPTY.

  auto reader = tested->Read({0, 100});

  // The Read() should immediately fail with FailedPrecondition.
  auto result = reader->Read().get();
  EXPECT_THAT(result,
              VariantWith<Status>(StatusIs(StatusCode::kFailedPrecondition)));
}

/// @test Verify that disabling multi-stream optimization prevents background
/// stream creation.
TEST(ObjectDescriptorImpl, MultiStreamOptimizationDisabled) {
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();

  EXPECT_CALL(*stream, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream, Cancel).Times(1);

  MockFactory factory;
  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  tested->MakeSubsequentStream();

  tested.reset();
}

/// @test Verify that IsOpen() is true by default.
TEST(ObjectDescriptorImpl, IsOpenTrueByDefault) {
  MockFactory factory;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  EXPECT_TRUE(tested->IsOpen());
}

/// @test Verify that IsOpen() is false after Cancel().
TEST(ObjectDescriptorImpl, IsOpenFalseOnCancel) {
  MockFactory factory;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream, Cancel).Times(AtMost(2));
  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));
  EXPECT_TRUE(tested->IsOpen());
  tested->Cancel();
  EXPECT_FALSE(tested->IsOpen());
}

/// @test Verify that IsOpen() is false if transport health check fails.
TEST(ObjectDescriptorImpl, IsOpenFalseOnPermanentError) {
  MockFactory factory;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));
  bool transport_ok = true;
  auto transport_ok_callback = [&transport_ok] { return transport_ok; };

  auto tested = MakeTested(NoResume(), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)),
                           transport_ok_callback);

  EXPECT_TRUE(tested->IsOpen());
  transport_ok = false;
  EXPECT_FALSE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl, IsOpenFalseOnTransportFailure) {
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Cancel).Times(1);
  EXPECT_CALL(*stream, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  MockFactory factory;
  auto transport_ok = [] { return false; };
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), Options{},
      std::move(transport_ok));
  EXPECT_FALSE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl, IsOpenTrueOnTransportSuccess) {
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Cancel).Times(1);
  EXPECT_CALL(*stream, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  MockFactory factory;
  auto transport_ok = [] { return true; };
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), Options{},
      std::move(transport_ok));
  EXPECT_TRUE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl, FullReadChecksumValidationSuccess) {
  auto constexpr kResponseMetadata = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums {
        crc32c: 576848900
        md5_hash: "\236\020\175\235\067\053\266\202\153\330\035\065\102\244\031\326"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 0 read_length: 43 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  // Without the multi-stream optimization the failed stream is not replaced.
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponseMetadata, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 43});
  auto s1r1 = s1->Read();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);
  read1.first.set_value(true);

  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));

  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, FullReadChecksumValidationMismatchCrc32c) {
  auto constexpr kResponseMetadata = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums {
        crc32c: 12345
        md5_hash: "\236\020\175\235\067\053\266\202\153\330\035\065\102\244\031\326"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 0 read_length: 43 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  // Without the multi-stream optimization the failed stream is not replaced.
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponseMetadata, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 43});
  auto s1r1 = s1->Read();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);
  read1.first.set_value(true);

  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));

  EXPECT_THAT(s1->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, FullReadChecksumValidationMismatchMd5) {
  auto constexpr kResponseMetadata = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums {
        crc32c: 576848900
        md5_hash: "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 0 read_length: 43 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  // Without the multi-stream optimization the failed stream is not replaced.
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponseMetadata, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 43});
  auto s1r1 = s1->Read();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);
  read1.first.set_value(true);

  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));

  EXPECT_THAT(s1->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PartialReadChecksumValidationBypassed) {
  auto constexpr kResponseMetadata = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 100
      checksums {
        crc32c: 12345
        md5_hash: "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 0 read_length: 43 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  // Without the multi-stream optimization the failed stream is not replaced.
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponseMetadata, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 43});
  auto s1r1 = s1->Read();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);
  read1.first.set_value(true);

  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));

  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test Verify that reading an unfinalized object (e.g. appendable object
/// without finalize_time) from offset 0 bypasses full-object checksum
/// validation against open-time metadata checksums, while still validating
/// chunk-level CRC32C.
TEST(ObjectDescriptorImpl,
     UnfinalizedObjectReadFromOffset0BypassesFullChecksumValidation) {
  auto constexpr kResponseMetadata = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 16
      checksums {
        crc32c: 12345
        md5_hash: "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 0 read_length: 0 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  // Without the multi-stream optimization the failed stream is not replaced.
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponseMetadata, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 0});
  auto s1r1 = s1->Read();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);
  read1.first.set_value(true);

  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));

  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test Verify that reading an unfinalized object from offset 0 still
/// validates chunk-level CRC32C and fails with DATA_LOSS if a chunk contains
/// corrupted data.
TEST(ObjectDescriptorImpl,
     UnfinalizedObjectReadFromOffset0FailsOnCorruptChunkCrc32c) {
  auto constexpr kResponseMetadata = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 16
      checksums {
        crc32c: 12345
        md5_hash: "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kRequest1 = R"pb(
    read_ranges { read_id: 1 read_offset: 0 read_length: 0 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 999999
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kRequest1, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  // Without the multi-stream optimization the failed stream is not replaced.
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponseMetadata, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 0});
  auto s1r1 = s1->Read();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);
  read1.first.set_value(true);

  EXPECT_THAT(s1r1.get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  EXPECT_THAT(s1->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedCacheHit) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);

  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<ReadRangesOption>({{0, 15}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 15});
  ASSERT_THAT(s1, NotNull());

  auto s1r1 = s1->Read();
  EXPECT_FALSE(s1r1.is_ready());

  read1.first.set_value(true);

  EXPECT_TRUE(s1r1.is_ready());
  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"Pre-warmed data"}))));

  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedCacheMiss) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kExpectedRequest = R"pb(
    read_ranges { read_id: 2 read_offset: 100 read_length: 15 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 100 }
      checksummed_data { content: "Missed range data" }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });

  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<ReadRangesOption>({{0, 15}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({100, 15});
  ASSERT_THAT(s1, NotNull());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);

  auto s1r1 = s1->Read();
  EXPECT_FALSE(s1r1.is_ready());

  read1.first.set_value(true);

  EXPECT_TRUE(s1r1.is_ready());
  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"Missed range data"}))));

  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedPacingEviction) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  static constexpr char const* kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "123456" }
    }
  )pb";

  static constexpr char const* kExpectedRequest = R"pb(
    read_object_spec {
      generation: 42
      read_handle { handle: "handle-23456" }
    }
    read_ranges { read_id: 2 read_offset: 0 read_length: 10 }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);

  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then([](auto) {
      auto response = Response{};
      EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
      return std::make_optional(response);
    });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return Status(StatusCode::kCancelled, "cancelled"); });
  });
  EXPECT_CALL(*stream, Cancel).Times(1);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const& request) {
    auto expected = Request{};
    EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
    EXPECT_THAT(request, IsProtoEqual(expected));
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<ReadRangesOption>({{0, 10}});
  options.set<PreWarmBufferLimitOption>(5);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  auto finish = sequencer.PopFrontWithName();
  EXPECT_EQ(finish.second, "Finish");

  auto s1 = tested->Read({0, 10});
  ASSERT_THAT(s1, NotNull());

  finish.first.set_value(true);
}

TEST(ObjectDescriptorImpl, InitialReadRangesExactRangeCacheHit) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Exact hit data" }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);

  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<ReadRangesOption>({{0, 1024}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 1024});
  ASSERT_THAT(s1, NotNull());

  auto s1r1 = s1->Read();
  EXPECT_FALSE(s1r1.is_ready());

  read1.first.set_value(true);

  EXPECT_TRUE(s1r1.is_ready());
  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"Exact hit data"}))));

  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, InitialReadRangesSubRangeCacheMiss) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kExpectedRequest = R"pb(
    read_ranges { read_id: 2 read_offset: 0 read_length: 512 }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 0 }
      checksummed_data { content: "Sub range data" }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([&](Request const& request, grpc::WriteOptions) {
        auto expected = Request{};
        EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });

  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([&](auto) {
          auto response = Response{};
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(response);
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<ReadRangesOption>({{0, 1024}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({0, 512});
  ASSERT_THAT(s1, NotNull());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);

  auto s1r1 = s1->Read();
  EXPECT_FALSE(s1r1.is_ready());

  read1.first.set_value(true);

  EXPECT_TRUE(s1r1.is_ready());
  EXPECT_THAT(s1r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"Sub range data"}))));

  EXPECT_THAT(s1->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PreWarmBufferLimitEvictionTombstone) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  static constexpr char const* kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "123456" }
    }
  )pb";

  static constexpr char const* kExpectedRequest = R"pb(
    read_object_spec {
      generation: 42
      read_handle { handle: "handle-23456" }
    }
    read_ranges { read_id: 2 read_offset: 0 read_length: 10 }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);

  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then([](auto) {
      auto response = Response{};
      EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
      return std::make_optional(response);
    });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return Status(StatusCode::kCancelled, "cancelled"); });
  });
  EXPECT_CALL(*stream, Cancel).Times(1);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const& request) {
    auto expected = Request{};
    EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
    EXPECT_THAT(request, IsProtoEqual(expected));
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<ReadRangesOption>({{0, 10}});
  // Evict if buffer exceeds 5 bytes.
  options.set<PreWarmBufferLimitOption>(5);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  auto finish = sequencer.PopFrontWithName();
  EXPECT_EQ(finish.second, "Finish");

  // Pre-warmed range should be evicted. Fallback RPC will be requested on the
  // replacement stream.
  auto s1 = tested->Read({0, 10});
  ASSERT_THAT(s1, NotNull());

  finish.first.set_value(true);
}

TEST(ObjectDescriptorImpl, DuplicateInitialRangesDeduplication) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();

  // We expect no extra Write calls since duplicates are deduplicated.
  EXPECT_CALL(*stream, Write).Times(0);

  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](auto) { return PermanentError(); });
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<ReadRangesOption>({{0, 1024}, {0, 1024}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test Verify that when a stream fails and triggers resumption, concurrent
/// Read() requests queued while reconnecting are not dropped and are flushed to
/// the newly connected stream.
TEST(ObjectDescriptorImpl, ResumeRacesWithConcurrentRead) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillRepeatedly([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write)
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](auto f) {
      if (f.get()) return TransientError();
      return PermanentError();
    });
  });

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      })
      .WillRepeatedly(
          []() { return make_ready_future(std::optional<Response>{}); });
  EXPECT_CALL(*stream2, Write)
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream2, Finish).WillRepeatedly([]() {
    return make_ready_future(Status{});
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });
  EXPECT_CALL(
      factory,
      Call(ResultOf([](Request const& r) { return !r.read_ranges().empty(); },
                    true)))
      .WillOnce([&stream2](Request const&) {
        auto response = Response{};
        return make_ready_future(make_status_or(
            OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                             std::move(response)}));
      });

  auto tested = MakeTested(storage::LimitedErrorCountResumePolicy(3)(),
                           factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream1)));

  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({1000, 100});
  ASSERT_THAT(s1, NotNull());
  auto write1 = sequencer.PopFrontWithName();
  EXPECT_EQ(write1.second, "Write[1]");
  write1.first.set_value(true);

  // Trigger stream 1 failure and Resume
  read1.first.set_value(false);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  // Concurrently issue Read for range 2 while Resume is connecting stream 2
  auto s2 = tested->Read({2000, 100});
  ASSERT_THAT(s2, NotNull());

  // Stream 2 should be read and receive the flushed Write[2] with range 2
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  auto write2 = sequencer.PopFrontWithName();
  EXPECT_EQ(write2.second, "Write[2]");
  write2.first.set_value(true);

  tested.reset();
  read2.first.set_value(false);
}

/// @test Verify that callbacks from discarded/stale stream instances are
/// ignored and do not affect the newly active stream.
TEST(ObjectDescriptorImpl, IgnoresCallbacksFromStaleStreams) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillRepeatedly([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write)
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  int stream1_finish_calls = 0;
  EXPECT_CALL(*stream1, Finish).WillOnce([&stream1_finish_calls]() {
    ++stream1_finish_calls;
    return make_ready_future(TransientError());
  });

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      })
      .WillRepeatedly(
          []() { return make_ready_future(std::optional<Response>{}); });
  EXPECT_CALL(*stream2, Write)
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });
  int stream2_finish_calls = 0;
  EXPECT_CALL(*stream2, Finish).WillRepeatedly([&stream2_finish_calls]() {
    ++stream2_finish_calls;
    return make_ready_future(Status{});
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });
  EXPECT_CALL(
      factory,
      Call(ResultOf([](Request const& r) { return !r.read_ranges().empty(); },
                    true)))
      .WillOnce([&stream2](Request const&) {
        auto response = Response{};
        return make_ready_future(make_status_or(
            OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                             std::move(response)}));
      });

  auto tested = MakeTested(storage::LimitedErrorCountResumePolicy(3)(),
                           factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream1)));

  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({1000, 100});
  ASSERT_THAT(s1, NotNull());
  auto write1 = sequencer.PopFrontWithName();
  EXPECT_EQ(write1.second, "Write[1]");

  // Stream 1 fails on read while Write[1] is still in flight. OpenStream defers
  // Finish[1] until Write[1] drains.
  read1.first.set_value(false);
  EXPECT_EQ(stream1_finish_calls, 0);
  EXPECT_TRUE(sequencer.empty());

  // When Write[1] completes, OpenStream::EndOp() runs Finish[1] synchronously,
  // resuming stream 2 before ObjectDescriptorImpl::OnWrite() runs with the
  // stale stream 1 callback. It must NOT call Finish[2] on stream 2.
  write1.first.set_value(false);
  EXPECT_EQ(stream1_finish_calls, 1);
  EXPECT_EQ(stream2_finish_calls, 0);

  // Stream 2 is now active
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  EXPECT_TRUE(sequencer.empty());

  tested.reset();
  read2.first.set_value(false);
}

/// @test Verify that when a stream is cancelled due to a stall watchdog timeout
/// (StatusCode::kCancelled), it is treated as resumable by the resume policy
/// and automatically resumed.
TEST(ObjectDescriptorImpl, ResumeOnStallTimeout) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillRepeatedly([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write)
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](auto f) {
      if (f.get()) return Status(StatusCode::kCancelled, "Stream stalled");
      return PermanentError();
    });
  });

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      })
      .WillRepeatedly(
          []() { return make_ready_future(std::optional<Response>{}); });
  EXPECT_CALL(*stream2, Write)
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream2, Finish).WillRepeatedly([]() {
    return make_ready_future(Status{});
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });
  EXPECT_CALL(
      factory,
      Call(ResultOf([](Request const& r) { return !r.read_ranges().empty(); },
                    true)))
      .WillOnce([&stream2](Request const&) {
        auto response = Response{};
        return make_ready_future(make_status_or(
            OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                             std::move(response)}));
      });

  auto tested = MakeTested(storage::LimitedErrorCountResumePolicy(3)(),
                           factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream1)));

  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({1000, 100});
  ASSERT_THAT(s1, NotNull());
  auto write1 = sequencer.PopFrontWithName();
  EXPECT_EQ(write1.second, "Write[1]");
  write1.first.set_value(true);

  // Watchdog cancels stream 1 on read stall
  read1.first.set_value(false);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  // If resumed, stream 2 is connected and Read[2] is invoked
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  tested.reset();
  read2.first.set_value(false);
}

/// @test Verify that when a stream starts successfully, the resume policy is
/// notified via OnStartSuccess().
TEST(ObjectDescriptorImpl, NotifiesResumePolicyOnStartSuccess) {
  auto mock_policy = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*mock_policy, clone).WillOnce([]() {
    auto p = std::make_unique<MockResumePolicy>();
    EXPECT_CALL(*p, OnStartSuccess).Times(::testing::AtLeast(1));
    return p;
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Read).WillRepeatedly([]() {
    return make_ready_future(std::optional<Response>{});
  });
  EXPECT_CALL(*stream, Write)
      .WillRepeatedly([](Request const&, grpc::WriteOptions) {
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream, Finish).WillRepeatedly([]() {
    return make_ready_future(Status{});
  });

  auto tested = MakeTested(std::move(mock_policy), factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream)));

  tested->Start(Response{});
}

/// @test Verify that when the user explicitly cancels ObjectDescriptorImpl,
/// streams are cancelled and no resume attempts are made.
TEST(ObjectDescriptorImpl, UserCancelStopsStreamWithoutResume) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Cancel).Times(::testing::AtLeast(1));
  EXPECT_CALL(*stream1, Write)
      .Times(AtMost(1))
      .WillRepeatedly([](Request const&, grpc::WriteOptions) {
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](auto) {
      return Status(StatusCode::kCancelled, "Cancelled by user");
    });
  });

  MockFactory factory;
  // Factory should NEVER be called on user cancellation.
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(2)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);

  Response start_resp;
  tested->Start(std::move(start_resp));

  auto r1 = tested->Read({100, 50});
  ASSERT_THAT(r1, NotNull());

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  // User explicitly cancels.
  tested->Cancel();
  EXPECT_FALSE(tested->IsOpen());

  read1.first.set_value(true);

  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_EQ(finish1.second, "Finish[1]");
  finish1.first.set_value(true);

  // No resume factory calls happen.
  EXPECT_TRUE(sequencer.empty());
  EXPECT_FALSE(tested->IsOpen());
}

/// @test Verify that range requests arriving during multiple consecutive
/// transient reconnection retries are preserved across all attempts and
/// flushed to the new stream once reconnected.
TEST(ObjectDescriptorImpl, ConcurrentReadPreservedAcrossMultipleResumeRetries) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillRepeatedly([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write)
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](auto f) {
      if (f.get()) return TransientError();
      return PermanentError();
    });
  });

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](auto) { return std::optional<Response>{}; });
      })
      .WillRepeatedly(
          []() { return make_ready_future(std::optional<Response>{}); });
  EXPECT_CALL(*stream2, Write)
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream2, Finish).WillRepeatedly([]() {
    return make_ready_future(Status{});
  });

  MockFactory factory;
  int retry_count = 0;
  EXPECT_CALL(factory, Call).WillRepeatedly([&](Request const& r) {
    ++retry_count;
    if (retry_count == 1) {
      return sequencer.PushBack("Factory[1]").then([](auto f) {
        if (f.get()) {
          return StatusOr<OpenStreamResult>(TransientError());
        }
        return StatusOr<OpenStreamResult>(PermanentError());
      });
    }
    // Second attempt must contain both range 1 and range 2
    EXPECT_EQ(r.read_ranges_size(), 2);
    return sequencer.PushBack("Factory[2]").then([&stream2](auto f) {
      if (f.get()) {
        auto response = Response{};
        return make_status_or(
            OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                             std::move(response)});
      }
      return StatusOr<OpenStreamResult>(PermanentError());
    });
  });

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(3)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)),
      Options{}.set<storage::EnableMultiStreamOptimizationOption>(false));

  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  auto s1 = tested->Read({1000, 100});
  ASSERT_THAT(s1, NotNull());
  auto write1 = sequencer.PopFrontWithName();
  EXPECT_EQ(write1.second, "Write[1]");
  write1.first.set_value(true);

  // Trigger stream 1 failure
  read1.first.set_value(false);

  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_EQ(finish1.second, "Finish[1]");
  finish1.first.set_value(true);

  // Factory attempt 1 is invoked
  auto factory1 = sequencer.PopFrontWithName();
  EXPECT_EQ(factory1.second, "Factory[1]");

  // While reconnection attempt 1 is in-flight, add range 2 concurrently
  auto s2 = tested->Read({2000, 100});
  ASSERT_THAT(s2, NotNull());

  // Factory attempt 1 fails with TransientError
  factory1.first.set_value(true);

  // Factory attempt 2 is invoked with both range 1 and range 2
  auto factory2 = sequencer.PopFrontWithName();
  EXPECT_EQ(factory2.second, "Factory[2]");

  // While factory attempt 2 is in-flight, add range 3 concurrently
  auto s3 = tested->Read({3000, 100});
  ASSERT_THAT(s3, NotNull());

  // Factory attempt 2 succeeds with stream2
  factory2.first.set_value(true);

  // Range 3 (queued during factory attempt 2) is flushed to stream 2 first
  auto write2 = sequencer.PopFrontWithName();
  EXPECT_EQ(write2.second, "Write[2]");
  write2.first.set_value(true);

  // Stream 2 is read
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  EXPECT_EQ(retry_count, 2);

  tested->Cancel();
  read2.first.set_value(false);
}

/// @test Verify that a stream waiting for a reconnection is not offered as an
/// "idle" stream, and that new reads are not parked on it.
TEST(ObjectDescriptorImpl, ResumingStreamIsNotReusedAsIdleStream) {
  AsyncSequencer<bool> sequencer;
  AsyncSequencer<bool> factory_sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](auto) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).WillRepeatedly([&sequencer]() {
    return sequencer.PushBack("Read[2]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  // Both reads issued while stream 1 is reconnecting must be written to the
  // healthy stream2: reader1 hits the idle-stream branch, and reader2 (while
  // stream2 is busy with reader1) exercises the `!rs->resuming` guard so it
  // does not get parked on 0-range resuming stream1.
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Write)
        .WillOnce([&sequencer](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
          return sequencer.PushBack("Write[2.1]").then([](auto f) {
            return f.get();
          });
        });
    EXPECT_CALL(*stream2, Write)
        .WillOnce([&sequencer](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
          return sequencer.PushBack("Write[2.2]").then([](auto f) {
            return f.get();
          });
        });
  }
  EXPECT_CALL(*stream2, Finish).Times(AtMost(1)).WillRepeatedly([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](auto) { return Status{}; });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  // The first factory call is the reconnection attempt for stream 1 (left in
  // flight while we verify MakeSubsequentStream()). The second call is the
  // on-demand subsequent stream triggered by MakeSubsequentStream(), which
  // produces stream 2.
  int factory_calls = 0;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([&](Request const&) {
    int const call = ++factory_calls;
    char const* name = call == 1 ? "Factory[resume]" : "Factory[subsequent]";
    return factory_sequencer.PushBack(name).then(
        [&stream2, call](auto f) -> StatusOr<OpenStreamResult> {
          if (call != 2 || !f.get()) return TransientError();
          return make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(std::move(stream2)), Response{}});
        });
  });

  auto tested = MakeTested(storage::LimitedErrorCountResumePolicy(3)(),
                           factory.AsStdFunction(),
                           google::storage::v2::BidiReadObjectSpec{},
                           std::make_shared<OpenStream>(std::move(stream1)));

  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_THAT(read1.second, Eq("Read[1]"));

  // Stream 1 fails while it has no active ranges, e.g. the stall watchdog
  // cancelled an idle stream. The descriptor starts a reconnection which does
  // not complete yet, leaving the entry in the `resuming` state.
  read1.first.set_value(false);
  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_THAT(finish1.second, Eq("Finish[1]"));
  finish1.first.set_value(true);
  auto reconnect = factory_sequencer.PopFrontWithName();
  EXPECT_THAT(reconnect.second, Eq("Factory[resume]"));

  // The application asks for an additional stream. The only entry is waiting
  // to reconnect, so the descriptor must open a new subsequent stream instead
  // of reporting that it reused an idle one.
  tested->MakeSubsequentStream();
  auto subsequent = factory_sequencer.PopFrontWithName();
  EXPECT_THAT(subsequent.second, Eq("Factory[subsequent]"));
  subsequent.first.set_value(true);
  EXPECT_THAT(tested->StreamSize(), Eq(std::size_t{2}));

  // The new reads must go to the healthy stream2. reader1 makes stream2 busy,
  // and reader2 verifies SelectStreamForRead() skips 0-range resuming stream1
  // in favor of busy stream2.
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_THAT(read2.second, Eq("Read[2]"));
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  EXPECT_THAT(reader1, NotNull());
  auto write2_1 = sequencer.PopFrontWithName();
  EXPECT_THAT(write2_1.second, Eq("Write[2.1]"));
  write2_1.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 100});
  EXPECT_THAT(reader2, NotNull());
  auto write2_2 = sequencer.PopFrontWithName();
  EXPECT_THAT(write2_2.second, Eq("Write[2.2]"));
  write2_2.first.set_value(true);

  tested.reset();
  read2.first.set_value(false);
  reconnect.first.set_value(false);
  while (!sequencer.empty()) sequencer.PopFront().set_value(false);
  while (!factory_sequencer.empty()) {
    factory_sequencer.PopFront().set_value(false);
  }
}

/// @test Verify the resume policy is told the actual status of the stream.
TEST(ObjectDescriptorImpl, ResumePolicyObservesCancelledStatus) {
  AsyncSequencer<bool> sequencer;
  std::optional<Status> policy_status;
  auto prototype = std::make_unique<MockResumePolicy>();
  EXPECT_CALL(*prototype, clone).WillRepeatedly([&policy_status]() {
    auto policy = std::make_unique<MockResumePolicy>();
    EXPECT_CALL(*policy, OnStartSuccess).Times(AnyNumber());
    EXPECT_CALL(*policy, OnFinish)
        .WillRepeatedly([&policy_status](Status const& status) {
          policy_status = status;
          return storage::ResumePolicy::kStop;
        });
    return policy;
  });

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](auto) {
      return Status(StatusCode::kCancelled, "Stream stalled");
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), std::move(prototype), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);

  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_THAT(read1.second, Eq("Read[1]"));
  read1.first.set_value(false);

  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_THAT(finish1.second, Eq("Finish[1]"));
  finish1.first.set_value(true);

  EXPECT_THAT(policy_status.has_value(), IsTrue());
  if (policy_status.has_value()) {
    EXPECT_THAT(*policy_status,
                StatusIs(StatusCode::kCancelled, "Stream stalled"));
  }

  tested.reset();
  while (!sequencer.empty()) sequencer.PopFront().set_value(false);
}

/// @test Verify the resume budget is consumed across successful reconnects.
TEST(ObjectDescriptorImpl, ResumeBudgetIsNotResetByASuccessfulReconnect) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write)
      .WillOnce([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[1]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](auto) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[2]").then(
        [](auto) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Write)
      .Times(AtMost(1))
      .WillRepeatedly([&sequencer](Request const&, grpc::WriteOptions) {
        return sequencer.PushBack("Write[2]").then([](auto f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream2, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](auto) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  // Only reconnection attempts carrying ranges to resume are counted.
  int resume_attempts = 0;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillRepeatedly(
          [&](Request const& request) -> future<StatusOr<OpenStreamResult>> {
            if (request.read_ranges().empty()) {
              return make_ready_future(
                  StatusOr<OpenStreamResult>(TransientError()));
            }
            if (++resume_attempts != 1) {
              return make_ready_future(
                  StatusOr<OpenStreamResult>(TransientError()));
            }
            return make_ready_future(make_status_or(OpenStreamResult{
                std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
          });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  // A budget of exactly one resume for the lifetime of this descriptor.
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);

  tested->Start(Response{});

  // `Start()` leaves a read outstanding on stream 1.
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_THAT(read1.second, Eq("Read[1]"));

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  EXPECT_THAT(reader, NotNull());
  auto write1 = sequencer.PopFrontWithName();
  EXPECT_THAT(write1.second, Eq("Write[1]"));
  write1.first.set_value(true);

  // First failure: consumes the single resume allowed by the policy.
  read1.first.set_value(false);
  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_THAT(finish1.second, Eq("Finish[1]"));
  finish1.first.set_value(true);
  EXPECT_THAT(resume_attempts, Eq(1));

  // Second failure, on the replacement stream. The budget is exhausted, so the
  // descriptor must give up instead of reconnecting again.
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_THAT(read2.second, Eq("Read[2]"));
  read2.first.set_value(false);

  auto finish2 = sequencer.PopFrontWithName();
  EXPECT_THAT(finish2.second, Eq("Finish[2]"));
  finish2.first.set_value(true);

  EXPECT_THAT(resume_attempts, Eq(1));
  EXPECT_THAT(tested->IsOpen(), IsFalse());

  tested.reset();
  while (!sequencer.empty()) sequencer.PopFront().set_value(false);
}

// Builds a response whose string fields (bucket, object name, 16-byte raw MD5
// digest, and read_handle) exceed SSO capacity on libstdc++/libc++, exercising
// heap allocation and deallocation when `metadata_` and `read_object_spec_` are
// updated in `OnRead()`.
Response MakeMetadataUpdateResponse(int seq) {
  Response response;
  google::storage::v2::Object* metadata = response.mutable_metadata();
  metadata->set_bucket("projects/_/buckets/test-bucket-long-non-sso-name");
  metadata->set_name("test-object-with-long-non-sso-allocated-name");
  metadata->set_generation(42);
  metadata->set_size(43);
  metadata->mutable_finalize_time()->set_seconds(1234567890 + seq);
  metadata->mutable_checksums()->set_crc32c(576848900);
  metadata->mutable_checksums()->set_md5_hash(
      std::string(16, static_cast<char>('a' + (seq % 26))));
  response.mutable_read_handle()->set_handle(
      "handle-with-long-non-sso-payload-" + std::to_string(seq));
  return response;
}

/// @test Verify concurrent Read() calls do not race with OnRead() updating
/// metadata_ and read_object_spec_.
TEST(ObjectDescriptorImpl, ConcurrentReadAndMetadataUpdate) {
  AsyncSequencer<bool> cq;
  std::atomic<int> seq{0};
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillRepeatedly([&cq](Request const&, grpc::WriteOptions) {
        return cq.PushBack("Write").then([](auto f) { return f.get(); });
      });
  EXPECT_CALL(*stream, Read).WillRepeatedly([&cq, &seq]() {
    return cq.PushBack("Read").then([&seq](auto f) -> std::optional<Response> {
      if (!f.get()) return std::nullopt;
      return MakeMetadataUpdateResponse(++seq);
    });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&cq]() {
    return cq.PushBack("Finish").then([](auto) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .Times(AtMost(1))
      .WillRepeatedly([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);

  google::storage::v2::BidiReadObjectSpec spec;
  spec.set_bucket("projects/_/buckets/test-bucket-long-non-sso-name");
  spec.set_object("test-object-with-long-non-sso-allocated-name");

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      std::move(spec), std::make_shared<OpenStream>(std::move(stream)),
      options);

  tested->Start(MakeMetadataUpdateResponse(0));

  std::atomic<bool> stop{false};
  std::thread cq_thread([&] {
    while (true) {
      auto [p, name] = cq.PopFrontWithName();
      if (name == "Finish") {
        p.set_value(true);
        break;
      }
      if (name == "Read" && stop.load(std::memory_order_relaxed)) {
        p.set_value(false);
        continue;
      }
      p.set_value(true);
    }
  });

  constexpr int kReaderThreads = 4;
  constexpr int kReadsPerThread = 200;
  std::vector<std::thread> readers;
  readers.reserve(kReaderThreads);
  for (int t = 0; t < kReaderThreads; ++t) {
    readers.emplace_back([&, t] {
      for (int i = 0; i < kReadsPerThread; ++i) {
        auto params =
            (i % 2 == 0)
                ? storage::ObjectDescriptorConnection::ReadParams{0, 43}
                : storage::ObjectDescriptorConnection::ReadParams{10, 10};
        std::unique_ptr<storage::AsyncReaderConnection> reader =
            tested->Read(params);
        EXPECT_THAT(reader, NotNull());
        if ((i + t) % 8 == 0) {
          (void)tested->metadata();
          (void)tested->StreamSize();
        }
      }
    });
  }

  for (auto& r : readers) r.join();
  stop.store(true, std::memory_order_relaxed);
  cq_thread.join();

  tested.reset();
  while (!cq.empty()) cq.PopFront().set_value(false);
}

/// @test Verify concurrent MakeSubsequentStream(), Read(), metadata(), and
/// StreamSize() calls do not race when new streams deliver metadata updates.
TEST(ObjectDescriptorImpl, ConcurrentMultiStreamReadAndStreamSize) {
  AsyncSequencer<bool> sequencer;
  auto configure_stream = [&sequencer](MockStream& s) {
    EXPECT_CALL(s, Write).WillRepeatedly(
        [](Request const&, grpc::WriteOptions) {
          return make_ready_future(true);
        });
    EXPECT_CALL(s, Read).WillRepeatedly([&sequencer] {
      return sequencer.PushBack("Read").then(
          [](auto) { return std::optional<Response>{}; });
    });
    EXPECT_CALL(s, Finish).Times(AtMost(1)).WillRepeatedly(
        [] { return make_ready_future(PermanentError()); });
    EXPECT_CALL(s, Cancel).Times(AtMost(1));
  };

  auto initial_stream = std::make_unique<MockStream>();
  configure_stream(*initial_stream);

  constexpr std::size_t kExtraStreams = 8;
  std::vector<std::unique_ptr<MockStream>> extra_streams;
  extra_streams.reserve(kExtraStreams);
  for (std::size_t i = 0; i < kExtraStreams; ++i) {
    auto s = std::make_unique<MockStream>();
    configure_stream(*s);
    extra_streams.push_back(std::move(s));
  }

  std::atomic<std::size_t> next_stream{0};
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillRepeatedly([&](Request const&)
                          -> future<StatusOr<OpenStreamResult>> {
        std::size_t const idx =
            next_stream.fetch_add(1, std::memory_order_relaxed);
        if (idx >= extra_streams.size()) {
          return make_ready_future(
              StatusOr<OpenStreamResult>(PermanentError()));
        }
        return sequencer.PushBack("Open").then(
            [&, idx](auto f) -> StatusOr<OpenStreamResult> {
              if (!f.get()) return PermanentError();
              return OpenStreamResult{
                  std::make_shared<OpenStream>(std::move(extra_streams[idx])),
                  MakeMetadataUpdateResponse(static_cast<int>(idx + 1))};
            });
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);

  google::storage::v2::BidiReadObjectSpec spec;
  spec.set_bucket("projects/_/buckets/test-bucket-long-non-sso-name");
  spec.set_object("test-object-with-long-non-sso-allocated-name");

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      std::move(spec), std::make_shared<OpenStream>(std::move(initial_stream)),
      options);

  tested->Start(MakeMetadataUpdateResponse(0));

  std::vector<promise<bool>> held_reads;
  std::thread cq_thread([&] {
    while (true) {
      auto [p, name] = sequencer.PopFrontWithName();
      if (name == "Stop") {
        p.set_value(false);
        break;
      }
      if (name == "Open") {
        p.set_value(true);
        continue;
      }
      held_reads.push_back(std::move(p));
    }
  });

  constexpr int kWorkerThreads = 4;
  constexpr int kOpsPerThread = 100;
  std::vector<std::thread> workers;
  workers.reserve(kWorkerThreads);
  for (int t = 0; t < kWorkerThreads; ++t) {
    workers.emplace_back([&, t] {
      for (int i = 0; i < kOpsPerThread; ++i) {
        if ((i + t) % 4 == 0) {
          tested->MakeSubsequentStream();
        }
        std::unique_ptr<storage::AsyncReaderConnection> reader =
            tested->Read({0, 43});
        EXPECT_THAT(reader, NotNull());
        EXPECT_GE(tested->StreamSize(), std::size_t{1});
        EXPECT_TRUE(tested->metadata().has_value());
      }
    });
  }

  for (auto& w : workers) w.join();
  (void)sequencer.PushBack("Stop");
  cq_thread.join();

  EXPECT_GE(tested->StreamSize(), std::size_t{2});
  tested->Cancel();
  tested.reset();
  for (auto& p : held_reads) p.set_value(false);
  while (!sequencer.empty()) sequencer.PopFront().set_value(false);
}

/// @test A subsequent stream that opens after the descriptor is destroyed is
/// closed, and the open is cancelled when the descriptor is destroyed.
TEST(ObjectDescriptorImpl, SubsequentStreamOpenedAfterDestructionIsClosed) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).Times(0);
  EXPECT_CALL(*stream2, Write).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return sequencer.PushBack("Factory").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  // Make stream1 busy, so `MakeSubsequentStream()` starts a new stream on
  // demand.
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto opening = sequencer.PopFrontWithName();
  EXPECT_EQ(opening.second, "Factory");

  tested.reset();
  EXPECT_EQ(sequencer.CancelCount("Factory"), 1);
  // The open ignores the cancellation and succeeds.
  opening.first.set_value(true);
  read1.first.set_value(true);
}

/// @test A subsequent stream that opens after `Cancel()` is closed, and
/// `Cancel()` cancels the open.
TEST(ObjectDescriptorImpl, SubsequentStreamOpenedAfterCancelIsClosed) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).Times(0);
  EXPECT_CALL(*stream2, Write).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return sequencer.PushBack("Factory").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto opening = sequencer.PopFrontWithName();
  EXPECT_EQ(opening.second, "Factory");

  // Unlike the destructor, an explicit `Cancel()` leaves the descriptor alive
  // when the open completes.
  tested->Cancel();
  EXPECT_EQ(sequencer.CancelCount("Factory"), 1);
  opening.first.set_value(true);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
  read1.first.set_value(true);
}

/// @test An open that completes from within its cancellation callback does not
/// deadlock `Cancel()`, and the stream it opened is closed.
TEST(ObjectDescriptorImpl, SubsequentStreamOpenedDuringCancelIsClosed) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).Times(0);
  EXPECT_CALL(*stream2, Write).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  // The cancellation callback completes the open immediately, so the
  // descriptor's continuation runs inside `Cancel()`.
  std::optional<promise<StatusOr<OpenStreamResult>>> opening;
  opening.emplace([&opening, &stream2] {
    opening->set_value(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&opening](Request const&) {
    return opening->get_future();
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();

  tested->Cancel();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
  read1.first.set_value(true);
}

/// @test `Cancel()` cancels every open in flight, not just one, and closes each
/// stream that opens anyway.
TEST(ObjectDescriptorImpl, CancelCancelsAllPendingOpens) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto make_unused_stream = [] {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Read).Times(0);
    EXPECT_CALL(*stream, Write).Times(0);
    ::testing::InSequence seq;
    EXPECT_CALL(*stream, Cancel).Times(1);
    EXPECT_CALL(*stream, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
    return stream;
  };
  auto stream2 = make_unused_stream();
  auto stream3 = make_unused_stream();

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&](Request const&) {
        return sequencer.PushBack("Factory[1]").then([&stream2](future<bool>) {
          return make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(std::move(stream2)), Response{}});
        });
      })
      .WillOnce([&](Request const&) {
        return sequencer.PushBack("Factory[2]").then([&stream3](future<bool>) {
          return make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(std::move(stream3)), Response{}});
        });
      });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  // Keep stream1 busy, so each `MakeSubsequentStream()` starts a new open.
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto opening1 = sequencer.PopFrontWithName();
  EXPECT_EQ(opening1.second, "Factory[1]");
  tested->MakeSubsequentStream();
  auto opening2 = sequencer.PopFrontWithName();
  EXPECT_EQ(opening2.second, "Factory[2]");

  tested->Cancel();
  EXPECT_EQ(sequencer.CancelCount("Factory[1]"), 1);
  EXPECT_EQ(sequencer.CancelCount("Factory[2]"), 1);

  // The opens ignore the cancellation and succeed, one at a time.
  opening1.first.set_value(true);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  opening2.first.set_value(true);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
  read1.first.set_value(true);
}

/// @test An open that is already satisfied runs its continuation inline. If
/// that continuation leads to `Cancel()`, the open is not left tracked and
/// nothing deadlocks.
TEST(ObjectDescriptorImpl, InlineSubsequentStreamCancelsDescriptor) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  // Set once `tested` exists. The first `Read()` on the subsequent stream
  // cancels the descriptor from inside `MakeSubsequentStream()`.
  ObjectDescriptorImpl* raw = nullptr;
  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read).WillOnce([&raw] {
    raw->Cancel();
    return make_ready_future(std::optional<Response>{});
  });
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  raw = tested.get();
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  EXPECT_FALSE(tested->IsOpen());

  tested.reset();
  read1.first.set_value(true);
}

/// @test A stream re-opened after a failure, which opens after the descriptor
/// is destroyed, is closed, and the re-open is cancelled.
TEST(ObjectDescriptorImpl, ResumeStreamOpenedAfterDestructionIsClosed) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).Times(0);
  EXPECT_CALL(*stream2, Write).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return sequencer.PushBack("Resume").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);
  auto resume = sequencer.PopFrontWithName();
  EXPECT_EQ(resume.second, "Resume");

  tested.reset();
  EXPECT_EQ(sequencer.CancelCount("Resume"), 1);
  // The re-open ignores the cancellation and succeeds.
  resume.first.set_value(true);
}

/// @test A stream re-opened after a clean close, which opens after the
/// descriptor is destroyed, is closed, and the re-open is cancelled.
TEST(ObjectDescriptorImpl, CleanResumeStreamOpenedAfterDestructionIsClosed) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return Status{};
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).Times(0);
  EXPECT_CALL(*stream2, Write).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);
  MockFactory clean_factory;
  EXPECT_CALL(clean_factory, Call).WillOnce([&](Request const&) {
    return sequencer.PushBack("CleanResume").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  factories.make_clean_resume_stream = clean_factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options,
      [] { return true; });
  tested->Start(Response{});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);
  auto resume = sequencer.PopFrontWithName();
  EXPECT_EQ(resume.second, "CleanResume");

  tested.reset();
  EXPECT_EQ(sequencer.CancelCount("CleanResume"), 1);
  resume.first.set_value(true);
}

/// @test With the multi-stream optimization disabled, a stream that fails
/// permanently is not replaced by a background stream nothing can use.
TEST(ObjectDescriptorImpl, OnFinishDoesNotQueuePendingStreamWhenDisabled) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);
  EXPECT_EQ(tested->StreamSize(), std::size_t{0});

  tested.reset();
}

/// @test A stream re-opened after a failure, which opens after `Cancel()`, is
/// closed, and `Cancel()` cancels the re-open.
TEST(ObjectDescriptorImpl, ResumeStreamOpenedAfterCancelIsClosed) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).Times(0);
  EXPECT_CALL(*stream2, Write).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return sequencer.PushBack("Resume").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);
  auto resume = sequencer.PopFrontWithName();
  EXPECT_EQ(resume.second, "Resume");

  // Unlike the destructor, an explicit `Cancel()` leaves the descriptor alive
  // when the re-open completes.
  tested->Cancel();
  EXPECT_EQ(sequencer.CancelCount("Resume"), 1);
  // The re-open ignores the cancellation and succeeds.
  resume.first.set_value(true);
  EXPECT_FALSE(tested->IsOpen());
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
}

/// @test A re-open that starts while `Cancel()` runs is cancelled, and the
/// stream it opens is closed.
TEST(ObjectDescriptorImpl, ResumeCancelledDuringFactoryCallIsClosed) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).Times(0);
  EXPECT_CALL(*stream2, Write).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  // The descriptor is cancelled after `Resume()` releases its lock, but before
  // the re-open is tracked.
  std::shared_ptr<ObjectDescriptorImpl> tested;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    tested->Cancel();
    return sequencer.PushBack("Resume").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);
  auto resume = sequencer.PopFrontWithName();
  EXPECT_EQ(resume.second, "Resume");
  EXPECT_EQ(sequencer.CancelCount("Resume"), 1);

  // The re-open ignores the cancellation and succeeds.
  resume.first.set_value(true);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
}

/// @test After `Cancel()`, `MakeSubsequentStream()` does not open new streams.
TEST(ObjectDescriptorImpl, MakeSubsequentStreamDoesNotQueueAfterCancel) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  // Make stream1 busy, so `MakeSubsequentStream()` would need a new stream.
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->Cancel();
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
  read1.first.set_value(true);
}

/**
 * The timers of a mock `CompletionQueue`.
 *
 * As with a real `CompletionQueue`, cancelling a timer completes it with an
 * error. The test expires the timers that are still pending.
 */
class FakeTimers {
 public:
  using TimerResult = StatusOr<std::chrono::system_clock::time_point>;

  FakeTimers() = default;
  FakeTimers(FakeTimers const&) = delete;
  FakeTimers& operator=(FakeTimers const&) = delete;
  ~FakeTimers() { CompleteAll(CancelledTimer()); }

  CompletionQueue MakeQueue() {
    auto mock = std::make_shared<MockCompletionQueueImpl>();
    EXPECT_CALL(*mock, MakeRelativeTimer).WillRepeatedly([this] {
      std::lock_guard<std::mutex> lk(mu_);
      int const id = ++id_generator_;
      auto [it, inserted] = pending_.emplace(
          id, promise<TimerResult>([this, id] { Cancel(id); }));
      return it->second.get_future();
    });
    return CompletionQueue(std::move(mock));
  }

  std::size_t pending() {
    std::lock_guard<std::mutex> lk(mu_);
    return pending_.size();
  }

  void ExpireAll() { CompleteAll(std::chrono::system_clock::now()); }

 private:
  static TimerResult CancelledTimer() {
    return internal::CancelledError("test-only", GCP_ERROR_INFO());
  }

  void Cancel(int id) {
    promise<TimerResult> timer(null_promise_t{});
    {
      std::lock_guard<std::mutex> lk(mu_);
      auto it = pending_.find(id);
      if (it == pending_.end()) return;
      timer = std::move(it->second);
      pending_.erase(it);
    }
    timer.set_value(CancelledTimer());
  }

  // Completing a timer runs its callbacks, which may create new timers.
  void CompleteAll(TimerResult const& result) {
    std::map<int, promise<TimerResult>> timers;
    {
      std::lock_guard<std::mutex> lk(mu_);
      timers.swap(pending_);
    }
    for (auto& [id, timer] : timers) timer.set_value(result);
  }

  std::mutex mu_;
  int id_generator_ = 0;
  std::map<int, promise<TimerResult>> pending_;
};

/// `Read()` calls parked on mock streams. As with gRPC, cancelling a stream
/// completes the parked calls without a response.
class ParkedReads {
 public:
  using ReadType = std::optional<Response>;

  ParkedReads() = default;
  ParkedReads(ParkedReads const&) = delete;
  ParkedReads& operator=(ParkedReads const&) = delete;
  ~ParkedReads() { Cancel(); }

  future<ReadType> Park() {
    std::lock_guard<std::mutex> lk(mu_);
    parked_.emplace_back();
    return parked_.back().get_future();
  }

  std::size_t size() {
    std::lock_guard<std::mutex> lk(mu_);
    return parked_.size();
  }

  void Complete(Response response) {
    promise<ReadType> read(null_promise_t{});
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (parked_.empty()) return;
      read = std::move(parked_.front());
      parked_.pop_front();
    }
    read.set_value(std::move(response));
  }

  void Cancel() {
    std::deque<promise<ReadType>> parked;
    {
      std::lock_guard<std::mutex> lk(mu_);
      parked.swap(parked_);
    }
    for (auto& read : parked) read.set_value(std::nullopt);
  }

 private:
  std::mutex mu_;
  std::deque<promise<ReadType>> parked_;
};

Options StallTimeoutOptions() {
  return Options{}
      .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(1))
      .set<storage::EnableMultiStreamOptimizationOption>(false);
}

/// Returns the last chunk of the range with id @p read_id.
Response RangeData(std::int64_t read_id) {
  auto constexpr kText = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_offset: 0 }
      checksummed_data { content: "data" }
    }
  )pb";
  auto response = Response{};
  EXPECT_TRUE(TextFormat::ParseFromString(kText, &response));
  response.mutable_object_data_ranges(0)->mutable_read_range()->set_read_id(
      read_id);
  return response;
}

/**
 * Opens a stream using `OpenObject`, which applies
 * `DownloadStallTimeoutOption`.
 *
 * The handshake completes immediately. Any other `Read()` calls park in
 * @p reads. Each `Write()` calls @p on_write before it completes.
 */
std::shared_ptr<OpenStream> OpenWithStallTimeout(
    CompletionQueue cq, ParkedReads& reads, std::function<void()> on_write) {
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Start).WillOnce([] { return make_ready_future(true); });
  EXPECT_CALL(*stream, Write).WillRepeatedly([on_write = std::move(on_write)] {
    on_write();
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream, Read)
      .WillOnce(
          [] { return make_ready_future(std::make_optional(Response{})); })
      .WillRepeatedly([&reads] { return reads.Park(); });
  EXPECT_CALL(*stream, Cancel).WillRepeatedly([&reads] { reads.Cancel(); });
  EXPECT_CALL(*stream, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
  });
  storage::testing::MockStorageStub stub;
  EXPECT_CALL(stub, AsyncBidiReadObject).WillOnce([&stream] {
    return std::unique_ptr<OpenStream::StreamingRpc>(std::move(stream));
  });
  auto open = std::make_shared<OpenObject>(
      stub, cq, std::make_shared<grpc::ClientContext>(),
      internal::MakeImmutableOptions(StallTimeoutOptions()), Request{});
  StatusOr<OpenStreamResult> result = open->Call().get();
  EXPECT_THAT(result, IsOk());
  if (!result) return nullptr;
  return std::move(result->stream);
}

std::shared_ptr<OpenStream> OpenWithStallTimeout(CompletionQueue cq,
                                                 ParkedReads& reads) {
  return OpenWithStallTimeout(std::move(cq), reads, [] {});
}

OpenStreamFactory NoReopen() {
  return [](Request const&) {
    ADD_FAILURE() << "unexpected re-open";
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  };
}

/// @test A stream without active ranges does not arm the stall timer.
TEST(ObjectDescriptorImpl, IdleDescriptorDoesNotArmStallTimer) {
  FakeTimers timers;
  ParkedReads reads;
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), NoReopen(),
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(timers.MakeQueue(), reads), StallTimeoutOptions());
  tested->Start(Response{});
  EXPECT_EQ(reads.size(), std::size_t{1});
  EXPECT_EQ(timers.pending(), std::size_t{0});

  // A new range makes the parked `Read()` wait for data.
  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 4});
  EXPECT_EQ(timers.pending(), std::size_t{1});
  reads.Complete(RangeData(1));
  EXPECT_THAT(reader->Read().get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  // The range is done, so the next parked `Read()` is idle again.
  EXPECT_EQ(reads.size(), std::size_t{1});
  EXPECT_EQ(timers.pending(), std::size_t{0});
}

/// @test Idle periods do not count as failures against the resume policy.
TEST(ObjectDescriptorImpl, IdleTimeoutsDoNotExhaustLimitedResumePolicy) {
  FakeTimers timers;
  ParkedReads reads;
  CompletionQueue cq = timers.MakeQueue();
  int reopen_count = 0;
  auto reopen = [&](Request const&) {
    ++reopen_count;
    return make_ready_future(make_status_or(
        OpenStreamResult{OpenWithStallTimeout(cq, reads), Response{}}));
  };
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      reopen, google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(cq, reads), StallTimeoutOptions());
  tested->Start(Response{});

  // Stay idle for longer than the resume policy tolerates stall timeouts.
  timers.ExpireAll();
  timers.ExpireAll();
  EXPECT_EQ(reopen_count, 0);
  EXPECT_TRUE(tested->IsOpen());

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 4});
  auto payload = reader->Read();
  reads.Complete(RangeData(1));
  EXPECT_THAT(payload.get(), VariantWith<storage::ReadPayload>(_));
}

/// @test A stalled `Read()` with active ranges still cancels the stream.
TEST(ObjectDescriptorImpl, StalledActiveRangeCancelsStream) {
  FakeTimers timers;
  ParkedReads reads;
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), NoReopen(),
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(timers.MakeQueue(), reads), StallTimeoutOptions());
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 4});
  auto payload = reader->Read();
  timers.ExpireAll();
  EXPECT_THAT(payload.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
  EXPECT_FALSE(tested->IsOpen());
}

/// @test After a stall, the resumed stream applies the timeout to the ranges
/// it carries over, including ranges requested while it reopens.
TEST(ObjectDescriptorImpl, ResumedStreamArmsStallTimerForActiveRanges) {
  FakeTimers timers;
  ParkedReads reads;
  CompletionQueue cq = timers.MakeQueue();
  promise<StatusOr<OpenStreamResult>> reopened;
  int reopen_count = 0;
  auto reopen = [&](Request const&) {
    ++reopen_count;
    return reopened.get_future();
  };
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      reopen, google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(cq, reads), StallTimeoutOptions());
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 4});
  auto payload1 = reader1->Read();
  timers.ExpireAll();
  EXPECT_EQ(reopen_count, 1);

  // The stalled stream is gone, so this range waits for the new stream.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({0, 4});
  auto payload2 = reader2->Read();
  EXPECT_EQ(timers.pending(), std::size_t{0});

  reopened.set_value(make_status_or(
      OpenStreamResult{OpenWithStallTimeout(cq, reads), Response{}}));
  EXPECT_EQ(timers.pending(), std::size_t{1});
  reads.Complete(RangeData(1));
  EXPECT_THAT(payload1.get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_EQ(timers.pending(), std::size_t{1});
  reads.Complete(RangeData(2));
  EXPECT_THAT(payload2.get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_EQ(timers.pending(), std::size_t{0});
}

/// @test Pre-warmed ranges are active until they complete.
TEST(ObjectDescriptorImpl, PrewarmedRangesArmStallTimer) {
  FakeTimers timers;
  ParkedReads reads;
  Options options = StallTimeoutOptions();
  options.set<ReadRangesOption>({{0, 4}});
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), NoReopen(),
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(timers.MakeQueue(), reads), options);
  tested->Start(Response{});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  reads.Complete(RangeData(1));
  EXPECT_EQ(reads.size(), std::size_t{1});
  EXPECT_EQ(timers.pending(), std::size_t{0});
}

/// @test Streams from `MakeSubsequentStream()` do not arm the stall timer
/// while idle.
TEST(ObjectDescriptorImpl, IdleSubsequentStreamDoesNotArmStallTimer) {
  FakeTimers timers;
  ParkedReads reads;
  CompletionQueue cq = timers.MakeQueue();
  auto reopen = [&](Request const&) {
    return make_ready_future(make_status_or(
        OpenStreamResult{OpenWithStallTimeout(cq, reads), Response{}}));
  };
  Options options = StallTimeoutOptions();
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), reopen,
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(cq, reads), options);
  tested->Start(Response{});

  // Make the first stream busy, so `MakeSubsequentStream()` adds a stream.
  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 4});
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(reads.size(), std::size_t{2});
  EXPECT_EQ(timers.pending(), std::size_t{1});
}

/// @test A range that completes before `Read()` marks the stream active does
/// not leave the next, idle `Read()` with a stall timer.
TEST(ObjectDescriptorImpl, RangeDoneDuringFlushLeavesStreamIdle) {
  FakeTimers timers;
  ParkedReads reads;
  // The write completes the parked `Read()` with all the data for the range,
  // so `DoRead()` marks the stream idle before `Read()` marks it active.
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), NoReopen(),
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(timers.MakeQueue(), reads,
                           [&reads] { reads.Complete(RangeData(1)); }),
      StallTimeoutOptions());
  tested->Start(Response{});
  EXPECT_EQ(reads.size(), std::size_t{1});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 4});
  EXPECT_EQ(reads.size(), std::size_t{1});
  EXPECT_EQ(timers.pending(), std::size_t{0});
  EXPECT_THAT(reader->Read().get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));
}

/// @test When `Flush()` drops the last active range because it was cancelled
/// before it was sent, the parked `Read()` is idle again.
TEST(ObjectDescriptorImpl, CancelledQueuedRangeLeavesStreamIdle) {
  FakeTimers timers;
  ParkedReads reads;
  std::shared_ptr<ObjectDescriptorImpl> tested;
  std::unique_ptr<storage::AsyncReaderConnection> queued;
  bool first_write = true;
  // While the first write from the descriptor is pending, queue a second range,
  // complete the first range, and cancel the second range before it is sent.
  // The parked `Read()` is active for the queued range when the write
  // completes. The handshake write runs before `tested` is set, so skip it.
  auto on_write = [&] {
    if (!tested || !first_write) return;
    first_write = false;
    queued = tested->Read({4, 4});
    reads.Complete(RangeData(1));
    EXPECT_NE(timers.pending(), std::size_t{0});
    queued->Cancel();
  };
  tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), NoReopen(),
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(timers.MakeQueue(), reads, on_write),
      StallTimeoutOptions());
  tested->Start(Response{});
  EXPECT_EQ(reads.size(), std::size_t{1});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 4});
  EXPECT_FALSE(first_write);
  EXPECT_EQ(reads.size(), std::size_t{1});
  EXPECT_EQ(timers.pending(), std::size_t{0});
  EXPECT_THAT(reader->Read().get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));
  EXPECT_THAT(queued->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

/// @test When `Flush()` drops a cancelled queued range while another range is
/// still active, the parked `Read()` keeps its stall timer armed.
TEST(ObjectDescriptorImpl, CancelledQueuedRangeKeepsStallTimerArmed) {
  FakeTimers timers;
  ParkedReads reads;
  std::shared_ptr<ObjectDescriptorImpl> tested;
  std::unique_ptr<storage::AsyncReaderConnection> queued;
  bool first_write = true;
  // While the first write from the descriptor is pending, queue a second range
  // and cancel it before it is sent, leaving the first range active.
  // The handshake write runs before `tested` is set, so skip it.
  auto on_write = [&] {
    if (!tested || !first_write) return;
    first_write = false;
    queued = tested->Read({4, 4});
    EXPECT_NE(timers.pending(), std::size_t{0});
    queued->Cancel();
  };
  tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), NoReopen(),
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(timers.MakeQueue(), reads, on_write),
      StallTimeoutOptions());
  tested->Start(Response{});
  EXPECT_EQ(reads.size(), std::size_t{1});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 4});
  EXPECT_FALSE(first_write);
  EXPECT_EQ(reads.size(), std::size_t{1});
  EXPECT_EQ(timers.pending(), std::size_t{1});
  future<storage::AsyncReaderConnection::ReadResponse> cancelled =
      queued->Read();
  ASSERT_TRUE(cancelled.is_ready());
  EXPECT_THAT(cancelled.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));

  reads.Complete(RangeData(1));
  EXPECT_EQ(reads.size(), std::size_t{1});
  EXPECT_EQ(timers.pending(), std::size_t{0});
  future<storage::AsyncReaderConnection::ReadResponse> payload = reader->Read();
  ASSERT_TRUE(payload.is_ready());
  EXPECT_THAT(payload.get(), VariantWith<storage::ReadPayload>(_));
  future<storage::AsyncReaderConnection::ReadResponse> done = reader->Read();
  ASSERT_TRUE(done.is_ready());
  EXPECT_THAT(done.get(), VariantWith<Status>(IsOk()));
}

TEST(ObjectDescriptorImpl, PrewarmedRangeValidatesChunkCrc32c) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 15
      finalize_time { seconds: 1234567890 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 999999 }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 15}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::pair<promise<bool>, std::string> read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 15});
  ASSERT_THAT(reader, NotNull());
  future<storage::AsyncReaderConnection::ReadResponse> pending = reader->Read();
  EXPECT_FALSE(pending.is_ready());

  read1.first.set_value(true);

  EXPECT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  EXPECT_THAT(reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeValidatesChunkCrc32cBeforeRead) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 15
      finalize_time { seconds: 1234567890 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 999999 }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 15}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  // Deliver the corrupt chunk before `Read()` claims the pre-warmed range.
  std::pair<promise<bool>, std::string> read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 15});
  ASSERT_THAT(reader, NotNull());
  EXPECT_THAT(reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeValidatesChunkCrc32cInFirstResponse) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 15
      finalize_time { seconds: 1234567890 }
    }
    read_handle { handle: "handle-12345" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 999999 }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 15}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 15});
  ASSERT_THAT(reader, NotNull());
  EXPECT_THAT(reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeValidatesFullObjectCrc32c) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 12345 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 43}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::pair<promise<bool>, std::string> read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 43});
  ASSERT_THAT(reader, NotNull());
  EXPECT_THAT(reader->Read().get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{
                      "The quick brown fox jumps over the lazy dog"}))));
  EXPECT_THAT(reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl,
     PrewarmedRangeValidatesFullObjectMultiChunkCrc32cMismatch) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 12345 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "The quick brown fox" crc32c: 1400790260 }
    }
  )pb";

  auto constexpr kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 19 }
      checksummed_data {
        content: " jumps over the lazy dog"
        crc32c: 3533375134
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[2]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"The quick brown fox"}))));

  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);
  EXPECT_THAT(r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{" jumps over the lazy dog"}))));

  EXPECT_THAT(reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl,
     PrewarmedRangeValidatesFullObjectMultiChunkCrc32cSuccess) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 576848900 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "The quick brown fox" crc32c: 1400790260 }
    }
  )pb";

  auto constexpr kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 19 }
      checksummed_data {
        content: " jumps over the lazy dog"
        crc32c: 3533375134
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[2]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"The quick brown fox"}))));

  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);
  EXPECT_THAT(r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{" jumps over the lazy dog"}))));

  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeValidatesFullObjectMd5) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums {
        crc32c: 576848900
        md5_hash: "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "The quick brown fox" crc32c: 1400790260 }
    }
  )pb";

  auto constexpr kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 19 }
      checksummed_data {
        content: " jumps over the lazy dog"
        crc32c: 3533375134
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[2]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kMD5);
  options.set<ReadRangesOption>({{0, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(), VariantWith<storage::ReadPayload>(_));

  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);
  EXPECT_THAT(r2.get(), VariantWith<storage::ReadPayload>(_));

  EXPECT_THAT(reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeValidatesFullObjectMd5Success) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums {
        crc32c: 576848900
        md5_hash: "\236\020\175\235\067\053\266\202\153\330\035\065\102\244\031\326"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kMD5);
  options.set<ReadRangesOption>({{0, 43}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 43});
  ASSERT_THAT(reader, NotNull());
  EXPECT_THAT(reader->Read().get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl,
     PrewarmedRangeClaimedBeforeMetadataValidatesFullObject) {
  auto constexpr kResponse1 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 12345 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 43}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  // Start with a response that has no metadata yet.
  tested->Start(Response{});

  // Claim the pre-warmed range before metadata arrives.
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 43});
  ASSERT_THAT(reader, NotNull());
  future<storage::AsyncReaderConnection::ReadResponse> pending = reader->Read();

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  EXPECT_THAT(pending.get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedPartialRangeValidatesChunkCrc32cOnly) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 100
      finalize_time { seconds: 1234567890 }
      checksums {
        crc32c: 12345
        md5_hash: "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 10 }
      checksummed_data { content: "Pre-warmed data" crc32c: 1170211193 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 30 }
      checksummed_data { content: "0123456789abcde" crc32c: 999999 }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);
  options.set<ReadRangesOption>({{10, 15}, {30, 15}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> good_reader =
      tested->Read({10, 15});
  ASSERT_THAT(good_reader, NotNull());
  EXPECT_THAT(good_reader->Read().get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"Pre-warmed data"}))));
  EXPECT_THAT(good_reader->Read().get(), VariantWith<Status>(IsOk()));

  std::unique_ptr<storage::AsyncReaderConnection> bad_reader =
      tested->Read({30, 15});
  ASSERT_THAT(bad_reader, NotNull());
  EXPECT_THAT(bad_reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedUnfinalizedRangeValidatesChunkCrc32cOnly) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 15
      checksums {
        crc32c: 12345
        md5_hash: "\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 1170211193 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 999999 }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);
  options.set<ReadRangesOption>({{0, 0}, {0, 15}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> good_reader =
      tested->Read({0, 0});
  ASSERT_THAT(good_reader, NotNull());
  EXPECT_THAT(good_reader->Read().get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(good_reader->Read().get(), VariantWith<Status>(IsOk()));

  std::unique_ptr<storage::AsyncReaderConnection> bad_reader =
      tested->Read({0, 15});
  ASSERT_THAT(bad_reader, NotNull());
  EXPECT_THAT(bad_reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedGzipRangeFullObjectValidation) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 15
      content_encoding: "gzip"
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 12345 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  // Range 1 receives 15 bytes (matching compressed object size -> full-object
  // validation runs and catches the metadata CRC32C mismatch).
  // Range 2 receives 43 decompressed bytes (!= 15 -> full-object mismatch is
  // bypassed while chunk CRC32C still passes).
  // Range 3 receives a decompressed chunk with a bad chunk CRC32C -> fails
  // with INVALID_ARGUMENT.
  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 1170211193 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 3 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 999999
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 15}, {0, 0}, {0, 100}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> compressed_reader =
      tested->Read({0, 15});
  ASSERT_THAT(compressed_reader, NotNull());
  EXPECT_THAT(compressed_reader->Read().get(),
              VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(compressed_reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  std::unique_ptr<storage::AsyncReaderConnection> decompressed_reader =
      tested->Read({0, 0});
  ASSERT_THAT(decompressed_reader, NotNull());
  EXPECT_THAT(decompressed_reader->Read().get(),
              VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(decompressed_reader->Read().get(), VariantWith<Status>(IsOk()));

  std::unique_ptr<storage::AsyncReaderConnection> corrupt_decompressed_reader =
      tested->Read({0, 100});
  ASSERT_THAT(corrupt_decompressed_reader, NotNull());
  EXPECT_THAT(corrupt_decompressed_reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeValidatesChecksumsAcrossResume) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums {
        crc32c: 576848900
        md5_hash: "\236\020\175\235\067\053\266\202\153\330\035\065\102\244\031\326"
      }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kChunk1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "The quick brown fox" crc32c: 1400790260 }
    }
  )pb";

  auto constexpr kExpectedResumeRequest = R"pb(
    read_object_spec {
      generation: 42
      read_handle { handle: "handle-12345" }
    }
    read_ranges { read_id: 1 read_offset: 19 read_length: 0 }
  )pb";

  auto constexpr kResumedFirstResponse = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums {
        crc32c: 576848900
        md5_hash: "\236\020\175\235\067\053\266\202\153\330\035\065\102\244\031\326"
      }
    }
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 19 }
      checksummed_data {
        content: " jumps over the lazy dog"
        crc32c: 3533375134
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write).Times(0);
  EXPECT_CALL(*stream1, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kChunk1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[3]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([=, &sequencer, &stream2](Request const& request) {
        Request expected;
        EXPECT_TRUE(
            TextFormat::ParseFromString(kExpectedResumeRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Resume").then([=, &stream2](future<bool>) {
          Response resumed_response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResumedFirstResponse,
                                                  &resumed_response));
          return make_status_or(
              OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                               std::move(resumed_response)});
        });
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::EnableCrc32cValidationOption>(true);
  options.set<storage::EnableMD5ValidationOption>(true);
  options.set<ReadRangesOption>({{0, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"The quick brown fox"}))));

  // Trigger stream disconnect and resume before chunk 2 arrives.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  EXPECT_THAT(r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{" jumps over the lazy dog"}))));
  // Full-object CRC32C and MD5 computed across both chunks must match.
  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[2]");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeDetectsMismatchAcrossResume) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 12345 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  auto constexpr kChunk1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "The quick brown fox" crc32c: 1400790260 }
    }
  )pb";

  auto constexpr kResumedFirstResponse = R"pb(
    read_handle { handle: "handle-23456" }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 19 }
      checksummed_data {
        content: " jumps over the lazy dog"
        crc32c: 3533375134
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write).Times(0);
  EXPECT_CALL(*stream1, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kChunk1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[3]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([=, &sequencer, &stream2](Request const&) {
        return sequencer.PushBack("Resume").then([=, &stream2](future<bool>) {
          Response resumed_response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResumedFirstResponse,
                                                  &resumed_response));
          return make_status_or(
              OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                               std::move(resumed_response)});
        });
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(), VariantWith<storage::ReadPayload>(_));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Resume");
  next.first.set_value(true);

  EXPECT_THAT(r2.get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[2]");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedBatchCorruptChunkDoesNotEvictOrHideError) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 100
      finalize_time { seconds: 1234567890 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  // Single response with:
  // - chunk 1 for range 1 (15 bytes, corrupt CRC32C -> fails and refunds
  // pacing)
  // - chunk 2 for range 1 (25 bytes, must be skipped because range 1 is done;
  //   it exceeds the 20-byte budget, so charging it would evict range 1)
  // - chunk 1 for range 2 (15 bytes, valid CRC32C -> must fit in 20-byte budget
  //   since range 1's discarded bytes were refunded)
  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 999999 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 15 }
      checksummed_data {
        content: "0123456789abcdefghijklmno"
        crc32c: 2532168036
      }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 40 }
      checksummed_data { content: "Pre-warmed data" crc32c: 1170211193 }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  // Neither range may be evicted into a dynamic fallback Write.
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 40}, {40, 15}});
  options.set<PreWarmBufferLimitOption>(20);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 40});
  ASSERT_THAT(reader1, NotNull());
  EXPECT_THAT(reader1->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({40, 15});
  ASSERT_THAT(reader2, NotNull());
  EXPECT_THAT(reader2->Read().get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"Pre-warmed data"}))));
  EXPECT_THAT(reader2->Read().get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeFullObjectPredicateBoundaries) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 43
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 12345 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  // All three ranges receive valid chunk CRC32Cs on a finalized object with a
  // mismatched full-object metadata CRC32C:
  // - id 1 ({10, 0}): non-zero offset with length 0 -> partial -> OK
  // - id 2 ({0, 10}): offset 0 with length < size -> partial -> OK
  // - id 3 ({0, 100}): offset 0 with length > size -> full-object -> DATA_LOSS
  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 10 }
      checksummed_data { content: "Pre-warmed data" crc32c: 1170211193 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 0 }
      checksummed_data { content: "0123456789" crc32c: 671876766 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 3 read_offset: 0 }
      checksummed_data {
        content: "The quick brown fox jumps over the lazy dog"
        crc32c: 576848900
      }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{10, 0}, {0, 10}, {0, 100}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> nonzero_offset_reader =
      tested->Read({10, 0});
  ASSERT_THAT(nonzero_offset_reader, NotNull());
  EXPECT_THAT(nonzero_offset_reader->Read().get(),
              VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(nonzero_offset_reader->Read().get(), VariantWith<Status>(IsOk()));

  std::unique_ptr<storage::AsyncReaderConnection> short_length_reader =
      tested->Read({0, 10});
  ASSERT_THAT(short_length_reader, NotNull());
  EXPECT_THAT(short_length_reader->Read().get(),
              VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(short_length_reader->Read().get(), VariantWith<Status>(IsOk()));

  std::unique_ptr<storage::AsyncReaderConnection> longer_length_reader =
      tested->Read({0, 100});
  ASSERT_THAT(longer_length_reader, NotNull());
  EXPECT_THAT(longer_length_reader->Read().get(),
              VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(longer_length_reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kDataLoss)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedRangeEvictedBeforeMetadataDoesNotCrash) {
  static constexpr char const* kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 1170211193 }
    }
  )pb";

  static constexpr char const* kResponse2 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 15
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 1170211193 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  static constexpr char const* kExpectedFallbackRequest = R"pb(
    read_ranges { read_id: 2 read_offset: 0 read_length: 0 }
  )pb";

  static constexpr char const* kResponse3 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 1170211193 }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then([](future<bool>) {
      Response response;
      EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
      return std::make_optional(std::move(response));
    });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return Status(StatusCode::kCancelled, "cancelled");
    });
  });
  EXPECT_CALL(*stream, Cancel).Times(1);

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write)
      .WillOnce([&sequencer](Request const& request, grpc::WriteOptions) {
        Request expected;
        EXPECT_TRUE(
            TextFormat::ParseFromString(kExpectedFallbackRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](future<bool> f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse3, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[4]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream2, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
    Response metadata_response;
    EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &metadata_response));
    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                         std::move(metadata_response)}));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{0, 0}});
  options.set<PreWarmBufferLimitOption>(5);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  // Start without metadata.
  tested->Start(Response{});

  // Read[1] exceeds the 5-byte pacing limit, evicting and destroying range 1
  // while `pending_metadata_ranges_` still holds an expired weak_ptr to it,
  // and cancelling the sole-range stream.
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  // Finishing stream1 opens stream2 with kResponse2 (metadata); the expired
  // weak_ptr entry in `pending_metadata_ranges_` must be skipped.
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  // Claiming `{0, 0}` now takes the dynamic fallback path cleanly.
  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_THAT(reader, NotNull());
  future<storage::AsyncReaderConnection::ReadResponse> pending = reader->Read();

  std::pair<promise<bool>, std::string> read3 = sequencer.PopFrontWithName();
  EXPECT_EQ(read3.second, "Read[3]");
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write[1]");
  next.first.set_value(true);
  read3.first.set_value(true);

  ASSERT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"Pre-warmed data"}))));
  future<storage::AsyncReaderConnection::ReadResponse> done = reader->Read();
  ASSERT_TRUE(done.is_ready());
  EXPECT_THAT(done.get(), VariantWith<Status>(IsOk()));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[4]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[2]");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, PrewarmedTailRangeAutoCompletesAndValidatesCrc32c) {
  auto constexpr kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
      size: 100
      finalize_time { seconds: 1234567890 }
      checksums { crc32c: 12345 }
    }
    read_handle { handle: "handle-12345" }
  )pb";

  // Range 1 (`{-10, 0}`) receives 4 + 6 = 10 bytes with `range_end: false`
  // across two responses and must auto-complete using
  // `NormalizeReadLimit(-10, 0)` == 10. Range 2 (`{-15, 0}`) receives a corrupt
  // chunk and fails with INVALID_ARGUMENT.
  auto constexpr kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: -10 }
      checksummed_data { content: "0123" crc32c: 104424121 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: -15 }
      checksummed_data { content: "Pre-warmed data" crc32c: 999999 }
    }
  )pb";

  auto constexpr kResponse2 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: -6 }
      checksummed_data { content: "456789" crc32c: 1725988515 }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[1]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([=, &sequencer]() {
        return sequencer.PushBack("Read[2]").then([=](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  options.set<ReadRangesOption>({{-10, 0}, {-15, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &response));
  tested->Start(std::move(response));

  std::unique_ptr<storage::AsyncReaderConnection> tail_reader =
      tested->Read({-10, 0});
  ASSERT_THAT(tail_reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = tail_reader->Read();
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"0123"}))));

  future<storage::AsyncReaderConnection::ReadResponse> r2 = tail_reader->Read();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);
  EXPECT_THAT(r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"456789"}))));

  // Auto-completed at 10 bytes even though `range_end` was false.
  future<storage::AsyncReaderConnection::ReadResponse> done =
      tail_reader->Read();
  ASSERT_TRUE(done.is_ready());
  EXPECT_THAT(done.get(), VariantWith<Status>(IsOk()));

  std::unique_ptr<storage::AsyncReaderConnection> bad_tail_reader =
      tested->Read({-15, 0});
  ASSERT_THAT(bad_tail_reader, NotNull());
  EXPECT_THAT(bad_tail_reader->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(ObjectDescriptorImpl, OnFinishReleasesMutexBeforeNotifyingRanges) {
  bool got_metadata = false;
  bool is_open = true;
  bool reentrant_ready = false;
  std::optional<storage::AsyncReaderConnection::ReadResponse> reentrant_read;
  std::optional<storage::AsyncReaderConnection::ReadResponse> observed;

  auto mock = std::make_unique<MockStream>();
  promise<std::optional<Response>> read_promise;
  promise<Status> finish_promise;
  EXPECT_CALL(*mock, Write).WillOnce([] { return make_ready_future(true); });
  EXPECT_CALL(*mock, Read).WillOnce([&] { return read_promise.get_future(); });
  EXPECT_CALL(*mock, Finish).WillOnce([&] {
    return finish_promise.get_future();
  });
  EXPECT_CALL(*mock, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(mock)), options);

  tested->Start(MakeMetadataUpdateResponse(0));

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 43});
  future<void> read_done = reader->Read().then(
      [&](future<storage::AsyncReaderConnection::ReadResponse> f) {
        // Re-entering ObjectDescriptorImpl (acquiring `mu_`) inside the
        // ReadRange completion callback hangs (self-deadlocks) if OnFinish()
        // still holds `mu_`, and a re-entrant Read() would attach to the dead
        // stream if it were not already detached from `stream_manager_`.
        got_metadata = tested->metadata().has_value();
        is_open = tested->IsOpen();
        std::unique_ptr<storage::AsyncReaderConnection> reentrant_reader =
            tested->Read({0, 43});
        future<storage::AsyncReaderConnection::ReadResponse> reentrant_future =
            reentrant_reader->Read();
        reentrant_ready = reentrant_future.is_ready();
        if (reentrant_ready) {
          reentrant_read = reentrant_future.get();
        }
        observed = f.get();
      });

  read_promise.set_value(std::nullopt);
  finish_promise.set_value(PermanentError());

  read_done.get();
  EXPECT_TRUE(got_metadata);
  EXPECT_FALSE(is_open);
  EXPECT_TRUE(reentrant_ready);
  EXPECT_THAT(
      reentrant_read,
      Optional(VariantWith<Status>(StatusIs(StatusCode::kFailedPrecondition))));
  EXPECT_THAT(observed,
              Optional(VariantWith<Status>(StatusIs(PermanentError().code()))));
}

/// @test Verify that an unbounded initial read range receives all chunks
/// without logging an overrun warning.
TEST(ObjectDescriptorImpl, InitialReadRangesUnboundedReceivesAllChunks) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "chunk1" }
    }
  )pb";
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 6 }
      checksummed_data { content: "chunk2" }
    }
  )pb";

  ScopedLog log;
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[1]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{0, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());
  read1.first.set_value(true);
  EXPECT_TRUE(r1.is_ready());
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"chunk1"}))));

  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");
  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  read2.first.set_value(true);
  EXPECT_TRUE(r2.is_ready());
  EXPECT_THAT(r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"chunk2"}))));

  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("more bytes than requested"))));
}

/// @test Verify that an unbounded initial read range from a non-zero offset
/// receives all chunks without logging an overrun warning.
TEST(ObjectDescriptorImpl, InitialReadRangesFromOffsetReceivesAllChunks) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 100 }
      checksummed_data { content: "chunk1" }
    }
  )pb";
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 106 }
      checksummed_data { content: "chunk2" }
    }
  )pb";

  ScopedLog log;
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[1]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{100, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({100, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());
  read1.first.set_value(true);
  EXPECT_TRUE(r1.is_ready());
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"chunk1"}))));

  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");
  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  read2.first.set_value(true);
  EXPECT_TRUE(r2.is_ready());
  EXPECT_THAT(r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"chunk2"}))));

  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("more bytes than requested"))));
}

/// @test Verify that a tail initial read range receives multiple chunks up to
/// its tail limit without logging an overrun warning.
TEST(ObjectDescriptorImpl, InitialReadRangesTailReceivesAllChunks) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 90 }
      checksummed_data { content: "chunk1" }
    }
  )pb";
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 96 }
      checksummed_data { content: "tail" }
    }
  )pb";

  ScopedLog log;
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[1]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{-10, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({-10, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());
  read1.first.set_value(true);
  EXPECT_TRUE(r1.is_ready());
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"chunk1"}))));

  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");
  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  read2.first.set_value(true);
  EXPECT_TRUE(r2.is_ready());
  EXPECT_THAT(r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"tail"}))));

  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("more bytes than requested"))));
}

/// @test Verify that a tail initial read range shorter than the requested tail
/// limit completes cleanly without logging an overrun warning.
TEST(ObjectDescriptorImpl, InitialReadRangesTailShorterThanLimit) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kResponse1 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "short" }
    }
  )pb";

  ScopedLog log;
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[1]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{-10, 0}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({-10, 0});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());
  read1.first.set_value(true);
  EXPECT_TRUE(r1.is_ready());
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"short"}))));

  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("more bytes than requested"))));
}

// Opens a descriptor with the initial read range `{start, length}`, fails the
// first stream before any data arrives, and verifies the resume request asks
// for `expected_resume_length` bytes and the reader gets `expected_content`.
void VerifyInitialRangeResumesWithLimit(std::int64_t start, std::int64_t length,
                                        std::int64_t expected_resume_length,
                                        char const* response2_text,
                                        std::string_view expected_content) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";

  ScopedLog log;
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write).Times(0);
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  bool resumed_with_range = false;
  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer, &resumed_with_range, response2_text]() {
        return sequencer.PushBack("Read[2]").then(
            [&resumed_with_range, response2_text](future<bool>) {
              Response response;
              if (resumed_with_range) {
                EXPECT_TRUE(
                    TextFormat::ParseFromString(response2_text, &response));
              }
              return std::make_optional(std::move(response));
            });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream2, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&stream2, &resumed_with_range, start,
                 expected_resume_length](Request const& request) {
        Request expected;
        expected.mutable_read_object_spec()->set_generation(42);
        expected.mutable_read_object_spec()->mutable_read_handle()->set_handle(
            "handle-12345");
        google::storage::v2::ReadRange* expected_range =
            expected.add_read_ranges();
        expected_range->set_read_id(1);
        expected_range->set_read_offset(start);
        expected_range->set_read_length(expected_resume_length);
        EXPECT_THAT(request, IsProtoEqual(expected));
        resumed_with_range = !request.read_ranges().empty();
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{start, length}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({start, length});
  ASSERT_THAT(reader, NotNull());
  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  EXPECT_TRUE(r1.is_ready());
  if (r1.is_ready()) {
    EXPECT_THAT(r1.get(),
                VariantWith<storage::ReadPayload>(ResultOf(
                    "contents are",
                    [](storage::ReadPayload const& p) { return p.contents(); },
                    ElementsAre(expected_content))));
    future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
    EXPECT_TRUE(r2.is_ready());
    if (r2.is_ready()) {
      EXPECT_THAT(r2.get(), VariantWith<Status>(IsOk()));
    }
  }

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[2]");
  next.first.set_value(true);

  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("more bytes than requested"))));
}

/// @test Verify that an unbounded initial read range is re-requested when the
/// stream resumes before the first chunk arrives.
TEST(ObjectDescriptorImpl, InitialReadRangesUnboundedResumesBeforeFirstChunk) {
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "full-data" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(0, 0, 0, kResponse2, "full-data");
}

/// @test Verify that an unbounded initial read range is re-requested when the
/// stream closes cleanly before the first chunk arrives.
TEST(ObjectDescriptorImpl,
     InitialReadRangesUnboundedResumesOnCleanCloseBeforeFirstChunk) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kExpectedResumeRequest = R"pb(
    read_object_spec {
      generation: 42
      read_handle { handle: "handle-12345" }
    }
    read_ranges { read_id: 1 read_offset: 0 read_length: 0 }
  )pb";
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "full-data" }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write).Times(0);
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return Status{};
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  bool resumed_with_range = false;
  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer, &resumed_with_range]() {
        return sequencer.PushBack("Read[2]").then(
            [&resumed_with_range](future<bool>) {
              Response response;
              if (resumed_with_range) {
                EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
              }
              return std::make_optional(std::move(response));
            });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream2, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  MockFactory clean_factory;
  EXPECT_CALL(clean_factory, Call).Times(0);
  EXPECT_CALL(factory, Call)
      .WillOnce([&stream2, &resumed_with_range](Request const& request) {
        Request expected;
        EXPECT_TRUE(
            TextFormat::ParseFromString(kExpectedResumeRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        resumed_with_range = !request.read_ranges().empty();
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{0, 0}});

  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  factories.make_clean_resume_stream = clean_factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options,
      [] { return true; });

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_THAT(reader, NotNull());
  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  EXPECT_TRUE(r1.is_ready());
  if (r1.is_ready()) {
    EXPECT_THAT(r1.get(),
                VariantWith<storage::ReadPayload>(ResultOf(
                    "contents are",
                    [](storage::ReadPayload const& p) { return p.contents(); },
                    ElementsAre(std::string_view{"full-data"}))));
    EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));
  }

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[2]");
  next.first.set_value(true);
}

/// @test Verify that an unbounded initial read range is re-requested when a
/// sibling range fails with a per-range error before the first chunk arrives.
TEST(ObjectDescriptorImpl,
     InitialReadRangesUnboundedResumesOnSiblingRangeErrorBeforeFirstChunk) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kExpectedResumeRequest = R"pb(
    read_object_spec {
      generation: 42
      read_handle { handle: "handle-12345" }
    }
    read_ranges { read_id: 1 read_offset: 0 read_length: 0 }
  )pb";
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "full-data" }
    }
  )pb";

  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write).Times(0);
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return PartialFailure(2);
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  bool resumed_with_range = false;
  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer, &resumed_with_range]() {
        return sequencer.PushBack("Read[2]").then(
            [&resumed_with_range](future<bool>) {
              Response response;
              if (resumed_with_range) {
                EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
              }
              return std::make_optional(std::move(response));
            });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream2, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&stream2, &resumed_with_range](Request const& request) {
        Request expected;
        EXPECT_TRUE(
            TextFormat::ParseFromString(kExpectedResumeRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        resumed_with_range = !request.read_ranges().empty();
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{0, 0}, {100, 10}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  ASSERT_THAT(reader1, NotNull());
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  ASSERT_THAT(reader2, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader1->Read();
  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader2->Read();
  EXPECT_FALSE(r1.is_ready());
  EXPECT_FALSE(r2.is_ready());

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[1]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  EXPECT_TRUE(r2.is_ready());
  EXPECT_THAT(r2.get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  EXPECT_TRUE(r1.is_ready());
  if (r1.is_ready()) {
    EXPECT_THAT(r1.get(),
                VariantWith<storage::ReadPayload>(ResultOf(
                    "contents are",
                    [](storage::ReadPayload const& p) { return p.contents(); },
                    ElementsAre(std::string_view{"full-data"}))));
    EXPECT_THAT(reader1->Read().get(), VariantWith<Status>(IsOk()));
  }

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[2]");
  next.first.set_value(true);
}

/// @test Verify that a tail initial read range is re-requested with the
/// normalized tail length when the stream resumes before the first chunk.
TEST(ObjectDescriptorImpl, InitialReadRangesTailResumesBeforeFirstChunk) {
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 90 }
      checksummed_data { content: "0123456789" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(-10, 0, 10, kResponse2, "0123456789");
}

/// @test Verify that an initial read range with `INT64_MIN` offset clamps its
/// normalized limit to `INT64_MAX` without signed overflow.
TEST(ObjectDescriptorImpl, InitialReadRangesMinOffsetClampsLimit) {
  static constexpr std::int64_t kMinOffset =
      (std::numeric_limits<std::int64_t>::min)();
  static constexpr std::int64_t kMaxLimit =
      (std::numeric_limits<std::int64_t>::max)();
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "clamped-data" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(kMinOffset, 0, kMaxLimit, kResponse2,
                                     "clamped-data");
}

/// @test Verify that an initial read range with a negative length does not
/// auto-complete early or log an overrun warning if chunks arrive for it.
TEST(ObjectDescriptorImpl, InitialReadRangesNegativeLengthReceivesAllChunks) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "chunk1" }
    }
  )pb";
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 6 }
      checksummed_data { content: "chunk2" }
    }
  )pb";

  ScopedLog log;
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[1]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{0, -5}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, -5});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());
  read1.first.set_value(true);
  EXPECT_TRUE(r1.is_ready());
  EXPECT_THAT(r1.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"chunk1"}))));

  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");
  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  read2.first.set_value(true);
  EXPECT_TRUE(r2.is_ready());
  EXPECT_THAT(r2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents are",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre(std::string_view{"chunk2"}))));

  EXPECT_THAT(reader->Read().get(), VariantWith<Status>(IsOk()));

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("more bytes than requested"))));
}

void VerifyReadResumesWithLimit(std::int64_t start, std::int64_t length,
                                std::int64_t expected_resume_length) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "data" }
    }
  )pb";

  ScopedLog log;
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write)
      .WillOnce([&sequencer, start, length](Request const& request,
                                            grpc::WriteOptions) {
        Request expected;
        google::storage::v2::ReadRange* expected_range =
            expected.add_read_ranges();
        expected_range->set_read_id(1);
        expected_range->set_read_offset(start);
        expected_range->set_read_length(length);
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("Write[1]").then([](future<bool> f) {
          return f.get();
        });
      });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer]() {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  bool resumed_with_range = false;
  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read)
      .WillOnce([&sequencer, &resumed_with_range]() {
        return sequencer.PushBack("Read[2]").then(
            [&resumed_with_range](future<bool>) {
              Response response;
              if (resumed_with_range) {
                EXPECT_TRUE(TextFormat::ParseFromString(kResponse2, &response));
              }
              return std::make_optional(std::move(response));
            });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[3]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream2, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish[2]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&stream2, &resumed_with_range, start,
                 expected_resume_length](Request const& request) {
        Request expected;
        expected.mutable_read_object_spec()->set_generation(42);
        expected.mutable_read_object_spec()->mutable_read_handle()->set_handle(
            "handle-12345");
        google::storage::v2::ReadRange* expected_range =
            expected.add_read_ranges();
        expected_range->set_read_id(1);
        expected_range->set_read_offset(start);
        expected_range->set_read_length(expected_resume_length);
        EXPECT_THAT(request, IsProtoEqual(expected));
        resumed_with_range = !request.read_ranges().empty();
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({start, length});
  ASSERT_THAT(reader, NotNull());

  auto write1 = sequencer.PopFrontWithName();
  EXPECT_EQ(write1.second, "Write[1]");
  write1.first.set_value(true);

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());

  read1.first.set_value(true);

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[1]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  EXPECT_TRUE(r1.is_ready());
  if (r1.is_ready()) {
    EXPECT_THAT(r1.get(),
                VariantWith<storage::ReadPayload>(ResultOf(
                    "contents are",
                    [](storage::ReadPayload const& p) { return p.contents(); },
                    ElementsAre(std::string_view{"data"}))));
    future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
    EXPECT_TRUE(r2.is_ready());
    if (r2.is_ready()) {
      EXPECT_THAT(r2.get(), VariantWith<Status>(IsOk()));
    }
  }

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[3]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish[2]");
  next.first.set_value(true);

  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("more bytes than requested"))));
}

/// @test Verify that a tail initial read range with an explicit positive length
/// preserves that length when resuming before the first chunk.
TEST(ObjectDescriptorImpl,
     InitialReadRangesTailWithBoundedLengthResumesWithLength) {
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 90 }
      checksummed_data { content: "abcd" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(-10, 4, 4, kResponse2, "abcd");
}

/// @test Verify that a tail initial read range with an explicit positive length
/// auto-completes once the requested bytes arrive even if `range_end` is false.
TEST(ObjectDescriptorImpl,
     InitialReadRangesTailWithBoundedLengthAutoCompletes) {
  static constexpr char const* kResponse0 = R"pb(
    metadata {
      bucket: "projects/_/buckets/test-bucket"
      name: "test-object"
      generation: 42
    }
    read_handle { handle: "handle-12345" }
  )pb";
  static constexpr char const* kResponse1 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 90 }
      checksummed_data { content: "abcd" }
    }
  )pb";

  ScopedLog log;
  AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read)
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[1]").then([](future<bool>) {
          Response response;
          EXPECT_TRUE(TextFormat::ParseFromString(kResponse1, &response));
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&sequencer]() {
        return sequencer.PushBack("Read[2]").then(
            [](future<bool>) { return std::optional<Response>{}; });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
    return sequencer.PushBack("Finish").then(
        [](future<bool>) { return PermanentError(); });
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{-10, 4}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);

  Response first_response;
  EXPECT_TRUE(TextFormat::ParseFromString(kResponse0, &first_response));
  tested->Start(std::move(first_response));

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({-10, 4});
  ASSERT_THAT(reader, NotNull());

  future<storage::AsyncReaderConnection::ReadResponse> r1 = reader->Read();
  EXPECT_FALSE(r1.is_ready());
  read1.first.set_value(true);
  EXPECT_TRUE(r1.is_ready());
  if (r1.is_ready()) {
    EXPECT_THAT(r1.get(),
                VariantWith<storage::ReadPayload>(ResultOf(
                    "contents are",
                    [](storage::ReadPayload const& p) { return p.contents(); },
                    ElementsAre(std::string_view{"abcd"}))));
  }

  future<storage::AsyncReaderConnection::ReadResponse> r2 = reader->Read();
  EXPECT_TRUE(r2.is_ready());
  if (r2.is_ready()) {
    EXPECT_THAT(r2.get(), VariantWith<Status>(IsOk()));
  }

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read[2]");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(log.ExtractLines(),
              Not(Contains(HasSubstr("more bytes than requested"))));
}

/// @test Verify that a tail initial read range whose positive length exceeds
/// `|offset|` caps its normalized limit at `|offset|`.
TEST(ObjectDescriptorImpl, InitialReadRangesTailWithExcessLengthClampsToTail) {
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 90 }
      checksummed_data { content: "0123456789" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(-10, 20, 10, kResponse2, "0123456789");
}

/// @test Verify that an initial read range with a negative length keeps it on
/// pre-chunk resume, so the service rejects the resumed range like the first
/// request.
TEST(ObjectDescriptorImpl,
     InitialReadRangesNegativeLengthResumesWithSameLength) {
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "full-data" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(0, -5, -5, kResponse2, "full-data");
}

/// @test Verify that a tail initial read range with a negative length keeps it
/// on pre-chunk resume instead of turning it into a tail read.
TEST(ObjectDescriptorImpl,
     InitialReadRangesTailWithNegativeLengthResumesWithSameLength) {
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 90 }
      checksummed_data { content: "0123456789" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(-10, -5, -5, kResponse2, "0123456789");
}

/// @test Verify that a bounded initial read range at offset 0 preserves its
/// limit on pre-chunk resume and auto-completes once satisfied.
TEST(ObjectDescriptorImpl,
     InitialReadRangesBoundedAtZeroResumesBeforeFirstChunk) {
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "0123456789" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(0, 10, 10, kResponse2, "0123456789");
}

/// @test Verify that an unbounded initial read range from a positive offset
/// resumes with `read_length: 0` before the first chunk arrives.
TEST(ObjectDescriptorImpl, InitialReadRangesFromOffsetResumesBeforeFirstChunk) {
  static constexpr char const* kResponse2 = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 100 }
      checksummed_data { content: "offset-data" }
    }
  )pb";
  VerifyInitialRangeResumesWithLimit(100, 0, 0, kResponse2, "offset-data");
}

/// @test Verify that `Read({0, 10})` preserves its bounded limit on pre-chunk
/// resume.
TEST(ObjectDescriptorImpl, ReadBoundedAtZeroResumesBeforeFirstChunk) {
  VerifyReadResumesWithLimit(0, 10, 10);
}

/// @test Verify that `Read({-10, 0})` normalizes its tail limit on pre-chunk
/// resume.
TEST(ObjectDescriptorImpl, ReadTailResumesBeforeFirstChunk) {
  VerifyReadResumesWithLimit(-10, 0, 10);
}

/// @test Verify that `Read({-10, 4})` preserves its explicit positive length
/// on pre-chunk resume.
TEST(ObjectDescriptorImpl, ReadTailWithBoundedLengthResumesBeforeFirstChunk) {
  VerifyReadResumesWithLimit(-10, 4, 4);
}

/// @test Verify that `Read({-10, 20})` caps its normalized limit at `|offset|`
/// on pre-chunk resume.
TEST(ObjectDescriptorImpl, ReadTailWithExcessLengthClampsToTailOnResume) {
  VerifyReadResumesWithLimit(-10, 20, 10);
}

/// @test Verify that `Read({INT64_MIN, 0})` clamps its normalized limit to
/// `INT64_MAX` on pre-chunk resume without signed overflow.
TEST(ObjectDescriptorImpl, ReadMinOffsetClampsLimitOnResume) {
  static constexpr std::int64_t kMinOffset =
      (std::numeric_limits<std::int64_t>::min)();
  static constexpr std::int64_t kMaxLimit =
      (std::numeric_limits<std::int64_t>::max)();
  VerifyReadResumesWithLimit(kMinOffset, 0, kMaxLimit);
}

/// @test Verify that `Read({0, -5})` keeps its negative length on pre-chunk
/// resume, so the service rejects the resumed range like the first request.
TEST(ObjectDescriptorImpl, ReadNegativeLengthResumesWithSameLength) {
  VerifyReadResumesWithLimit(0, -5, -5);
}

/// @test Verify that `Read({-10, -5})` keeps its negative length on pre-chunk
/// resume instead of turning it into a tail read.
TEST(ObjectDescriptorImpl, ReadTailWithNegativeLengthResumesWithSameLength) {
  VerifyReadResumesWithLimit(-10, -5, -5);
}

TEST(ObjectDescriptorImpl, CancelledRangeDropsLateDataAndIsOmittedFromResume) {
  auto stream1 = std::make_unique<MockStream>();
  promise<std::optional<Response>> read1_p;
  promise<std::optional<Response>> read2_p;
  promise<Status> finish1_p;
  EXPECT_CALL(*stream1, Write).WillRepeatedly([] {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&read1_p] { return read1_p.get_future(); })
      .WillOnce([&read2_p] { return read2_p.get_future(); });
  EXPECT_CALL(*stream1, Finish).WillOnce([&finish1_p] {
    return finish1_p.get_future();
  });
  EXPECT_CALL(*stream1, Cancel).Times(0);

  auto stream2 = std::make_unique<MockStream>();
  promise<std::optional<Response>> stream2_read_p;
  EXPECT_CALL(*stream2, Read).WillOnce([&stream2_read_p] {
    return stream2_read_p.get_future();
  });
  EXPECT_CALL(*stream2, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  Request resume_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&resume_request, &stream2](Request const& request) {
        resume_request = request;
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 20});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({20, 20});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({40, 20});

  // Cancel reader1 before a late chunk arrives for it.
  reader1->Cancel();

  constexpr char const* kResponse = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 read_length: 10 }
      checksummed_data { content: "0123456789" }
    }
    object_data_ranges {
      range_end: false
      read_range { read_id: 2 read_offset: 20 read_length: 10 }
      checksummed_data { content: "abcdefghij" }
    }
  )pb";
  Response response;
  ASSERT_TRUE(TextFormat::ParseFromString(kResponse, &response));
  read1_p.set_value(std::move(response));

  // Late chunk for cancelled reader1 must be dropped; reader2 gets its chunk.
  EXPECT_THAT(reader1->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
  EXPECT_THAT(reader2->Read().get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre("abcdefghij"))));

  // Cancel reader3 *after* the OnRead() sweep above; OnRangeCancelled() erases
  // it from active_ranges before Resume() runs, so Resume() omits it too.
  reader3->Cancel();

  // Fail stream1 transiently to trigger Resume().
  read2_p.set_value(std::nullopt);
  finish1_p.set_value(TransientError());

  // Resume must include only the still-active reader2 (with remaining offset
  // and length), omitting both cancelled reader1 and reader3.
  ASSERT_EQ(resume_request.read_ranges_size(), 1);
  EXPECT_EQ(resume_request.read_ranges(0).read_id(), 2);
  EXPECT_EQ(resume_request.read_ranges(0).read_offset(), 30);
  EXPECT_EQ(resume_request.read_ranges(0).read_length(), 10);

  EXPECT_THAT(reader3->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));

  tested->Cancel();
  stream2_read_p.set_value(std::nullopt);
}

TEST(ObjectDescriptorImpl,
     BidiReadObjectErrorForSweptCancelledRangeResumesHealthySiblings) {
  auto stream1 = std::make_unique<MockStream>();
  promise<std::optional<Response>> read1_p;
  promise<std::optional<Response>> read2_p;
  promise<Status> finish1_p;
  EXPECT_CALL(*stream1, Write).WillRepeatedly([] {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&read1_p] { return read1_p.get_future(); })
      .WillOnce([&read2_p] { return read2_p.get_future(); });
  EXPECT_CALL(*stream1, Finish).WillOnce([&finish1_p] {
    return finish1_p.get_future();
  });
  EXPECT_CALL(*stream1, Cancel).Times(0);

  auto stream2 = std::make_unique<MockStream>();
  promise<std::optional<Response>> stream2_read_p;
  promise<Status> stream2_finish_p;
  EXPECT_CALL(*stream2, Read).WillOnce([&stream2_read_p] {
    return stream2_read_p.get_future();
  });
  EXPECT_CALL(*stream2, Finish).WillOnce([&stream2_finish_p] {
    return stream2_finish_p.get_future();
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  Request resume_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&resume_request, &stream2](Request const& request) {
        resume_request = request;
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  // `NoResume()` stops on any stream-level failure, so only `kRangeError`
  // classification can resume healthy sibling reader2.
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 20});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({20, 20});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({40, 20});

  // Cancel reader1 and reader2, then deliver a chunk for reader3 while both
  // read_id=1 and read_id=2 are tracked in cancelled_read_ids.
  reader1->Cancel();
  reader2->Cancel();
  constexpr char const* kResponse = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 3 read_offset: 40 read_length: 10 }
      checksummed_data { content: "abcdefghij" }
    }
  )pb";
  Response response;
  ASSERT_TRUE(TextFormat::ParseFromString(kResponse, &response));
  read1_p.set_value(std::move(response));
  EXPECT_THAT(reader3->Read().get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre("abcdefghij"))));

  // Server ends stream1 with a BidiReadObjectError naming only the cancelled
  // read_id=1. ClassifyFinish() must treat it as kRangeError and resume
  // reader3 without charging NoResume().
  read2_p.set_value(std::nullopt);
  finish1_p.set_value(PartialFailure(1));

  ASSERT_EQ(resume_request.read_ranges_size(), 1);
  EXPECT_EQ(resume_request.read_ranges(0).read_id(), 3);
  EXPECT_EQ(resume_request.read_ranges(0).read_offset(), 50);
  EXPECT_EQ(resume_request.read_ranges(0).read_length(), 10);

  // On the resumed stream2, Resume() cleared cancelled_read_ids, so a bogus
  // BidiReadObjectError for the other cancelled ID (read_id=2) falls through to
  // NoResume() instead of matching a stale entry.
  stream2_read_p.set_value(std::nullopt);
  stream2_finish_p.set_value(PartialFailure(2));
  EXPECT_THAT(reader3->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  EXPECT_FALSE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl, RangeEndClearsCancelledReadIdTracking) {
  auto stream1 = std::make_unique<MockStream>();
  promise<std::optional<Response>> read1_p;
  promise<std::optional<Response>> read2_p;
  promise<Status> finish1_p;
  EXPECT_CALL(*stream1, Write).WillRepeatedly([] {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&read1_p] { return read1_p.get_future(); })
      .WillOnce([&read2_p] { return read2_p.get_future(); });
  EXPECT_CALL(*stream1, Finish).WillOnce([&finish1_p] {
    return finish1_p.get_future();
  });
  EXPECT_CALL(*stream1, Cancel).Times(0);

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({20, 20});

  // Cancel reader1, then receive range_end=true for reader1 in the same batch.
  reader1->Cancel();
  constexpr char const* kResponse = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 read_length: 10 }
      checksummed_data { content: "0123456789" }
    }
    object_data_ranges {
      range_end: false
      read_range { read_id: 2 read_offset: 20 read_length: 10 }
      checksummed_data { content: "abcdefghij" }
    }
  )pb";
  Response response;
  ASSERT_TRUE(TextFormat::ParseFromString(kResponse, &response));
  read1_p.set_value(std::move(response));
  EXPECT_THAT(reader2->Read().get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre("abcdefghij"))));

  // Since range_end=true already arrived for read_id=1, it was not kept in
  // cancelled_read_ids, so a stray BidiReadObjectError(1) hits NoResume().
  read2_p.set_value(std::nullopt);
  finish1_p.set_value(PartialFailure(1));
  EXPECT_THAT(reader2->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  EXPECT_FALSE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl,
     FlushFiltersCancelledRangesQueuedBehindPendingWrite) {
  auto stream1 = std::make_unique<MockStream>();
  promise<std::optional<Response>> read1_p;
  promise<bool> write1_p;
  promise<bool> write2_p;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream1, Write)
        .WillOnce([&write1_p](Request const& req, grpc::WriteOptions) {
          EXPECT_EQ(req.read_ranges_size(), 1);
          EXPECT_EQ(req.read_ranges(0).read_id(), 1);
          return write1_p.get_future();
        });
    EXPECT_CALL(*stream1, Write)
        .WillOnce([&write2_p](Request const& req, grpc::WriteOptions) {
          // Only read_id=3 must be flushed; cancelled read_id=2 is filtered.
          EXPECT_EQ(req.read_ranges_size(), 1);
          EXPECT_EQ(req.read_ranges(0).read_id(), 3);
          return write2_p.get_future();
        });
    EXPECT_CALL(*stream1, Write)
        .WillOnce([](Request const& req, grpc::WriteOptions) {
          // Cancelled read_id=4 produced no empty Write; read_id=5 flushes.
          EXPECT_EQ(req.read_ranges_size(), 1);
          EXPECT_EQ(req.read_ranges(0).read_id(), 5);
          return make_ready_future(true);
        });
  }
  EXPECT_CALL(*stream1, Read).WillOnce([&read1_p] {
    return read1_p.get_future();
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  // read_id=1 starts Write[1] and holds write_pending=true.
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 20});
  // read_id=2 and read_id=3 queue in next_request behind Write[1].
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({20, 20});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({40, 20});
  reader2->Cancel();

  // Completing Write[1] flushes only read_id=3 (Write[2]).
  write1_p.set_value(true);

  // Queue read_id=4 behind Write[2] and cancel it; completing Write[2] must
  // skip issuing an empty Write and leave write_pending=false so read_id=5
  // flushes immediately.
  std::unique_ptr<storage::AsyncReaderConnection> reader4 =
      tested->Read({60, 20});
  reader4->Cancel();
  write2_p.set_value(true);

  std::unique_ptr<storage::AsyncReaderConnection> reader5 =
      tested->Read({80, 20});

  tested->Cancel();
  read1_p.set_value(std::nullopt);
}

Response RangeChunk(std::int64_t read_id, std::int64_t read_offset,
                    std::string_view content) {
  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(
      "object_data_ranges { range_end: false checksummed_data { content: \"" +
          std::string(content) + "\" } }",
      &response));
  auto* rr = response.mutable_object_data_ranges(0)->mutable_read_range();
  rr->set_read_id(read_id);
  rr->set_read_offset(read_offset);
  return response;
}

Response CorruptRangeChunk(std::int64_t read_id, std::int64_t read_offset,
                           std::string_view content, bool range_end) {
  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(
      std::string("object_data_ranges { range_end: ") +
          (range_end ? "true" : "false") + " checksummed_data { content: \"" +
          std::string(content) + "\" crc32c: 999999 } }",
      &response));
  auto* rr = response.mutable_object_data_ranges(0)->mutable_read_range();
  rr->set_read_id(read_id);
  rr->set_read_offset(read_offset);
  return response;
}

std::unique_ptr<MockStream> MakeParkedMockStream(ParkedReads& reads,
                                                 promise<Status>* finish_p,
                                                 int* cancel_count,
                                                 std::vector<Request>* writes) {
  auto stream = std::make_unique<MockStream>();
  if (writes != nullptr) {
    EXPECT_CALL(*stream, Write)
        .WillRepeatedly([writes](Request const& req, grpc::WriteOptions) {
          writes->push_back(req);
          return make_ready_future(true);
        });
  } else {
    EXPECT_CALL(*stream, Write).WillRepeatedly([] {
      return make_ready_future(true);
    });
  }
  EXPECT_CALL(*stream, Read).WillRepeatedly([&reads] { return reads.Park(); });
  if (finish_p != nullptr) {
    EXPECT_CALL(*stream, Finish).WillOnce([finish_p] {
      return finish_p->get_future();
    });
  } else {
    EXPECT_CALL(*stream, Finish).WillRepeatedly([] {
      return make_ready_future(Status{});
    });
  }
  bool const cancel_reads = finish_p != nullptr || cancel_count != nullptr;
  EXPECT_CALL(*stream, Cancel)
      .WillRepeatedly([&reads, cancel_count, cancel_reads] {
        if (cancel_count != nullptr) ++(*cancel_count);
        if (cancel_reads) reads.Cancel();
      });
  return stream;
}

std::unique_ptr<MockStream> MakeParkedMockStream(ParkedReads& reads) {
  return MakeParkedMockStream(reads, nullptr, nullptr, nullptr);
}

enum class SoleRangeStopTrigger {
  kReaderCancel,
  kClaimedPrewarmedCancel,
  kPacingEviction,
  kChunkCrcError,
};

class CancelledSentRangeTest
    : public ::testing::TestWithParam<SoleRangeStopTrigger> {};

TEST_P(CancelledSentRangeTest, CancelledSentRangeStopsStreamTransfer) {
  SoleRangeStopTrigger const trigger = GetParam();
  ParkedReads reads;
  int cancel_count = 0;
  promise<Status> finish_p;
  finish_p.set_value(Status(StatusCode::kCancelled, "cancelled"));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  if (trigger == SoleRangeStopTrigger::kClaimedPrewarmedCancel) {
    options.set<ReadRangesOption>({{0, 0}});
  } else if (trigger == SoleRangeStopTrigger::kPacingEviction) {
    options.set<ReadRangesOption>({{0, 0}});
    options.set<PreWarmBufferLimitOption>(4);
  } else if (trigger == SoleRangeStopTrigger::kChunkCrcError) {
    options.set<storage::DownloadChecksumValidationOption>(
        storage::ChecksumAlgorithm::kCrc32c);
  }

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads, &finish_p, &cancel_count, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader;
  if (trigger == SoleRangeStopTrigger::kPacingEviction) {
    // Deliver a chunk exceeding PreWarmBufferLimitOption(4) to evict read_id=1.
    reads.Complete(RangeChunk(1, 0, "012345"));
  } else if (trigger == SoleRangeStopTrigger::kChunkCrcError) {
    reader = tested->Read({0, 0});
    reads.Complete(CorruptRangeChunk(1, 0, "abcd", /*range_end=*/false));
    future<storage::AsyncReaderConnection::ReadResponse> err = reader->Read();
    ASSERT_TRUE(err.is_ready());
    EXPECT_THAT(err.get(),
                VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  } else {
    reader = tested->Read({0, 0});
    reads.Complete(RangeChunk(1, 0, "abcd"));
    future<storage::AsyncReaderConnection::ReadResponse> first = reader->Read();
    ASSERT_TRUE(first.is_ready());
    EXPECT_THAT(first.get(),
                VariantWith<storage::ReadPayload>(ResultOf(
                    "contents",
                    [](storage::ReadPayload const& p) { return p.contents(); },
                    ElementsAre("abcd"))));
    reader->Cancel();
  }

  int pulled_after_cancel = 0;
  for (int i = 0; i < 100 && reads.size() != 0; ++i) {
    ++pulled_after_cancel;
    reads.Complete(RangeChunk(1, (i + 1) * 4, "abcd"));
  }

  EXPECT_EQ(cancel_count, 1);
  EXPECT_LE(pulled_after_cancel, 1);
}

INSTANTIATE_TEST_SUITE_P(
    ObjectDescriptorImpl, CancelledSentRangeTest,
    ::testing::Values(SoleRangeStopTrigger::kReaderCancel,
                      SoleRangeStopTrigger::kClaimedPrewarmedCancel,
                      SoleRangeStopTrigger::kPacingEviction,
                      SoleRangeStopTrigger::kChunkCrcError));

TEST(ObjectDescriptorImpl, NewRangeAvoidsStreamDrainingCancelledRange) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  std::vector<Request> stream1_writes;
  ParkedReads reads2;
  std::vector<Request> stream2_writes;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, nullptr, nullptr, &stream2_writes);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, &stream1_writes)),
      options);
  tested->Start(Response{});

  // Put two ranges on stream1: reader1 (will be cancelled) and sibling.
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> sibling =
      tested->Read({10, 10});

  // Open stream2 with two active ranges so it has MORE active ranges than
  // stream1 once reader1 is swept.
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({110, 10});
  ASSERT_EQ(stream1_writes.size(), 2U);
  ASSERT_EQ(stream2_writes.size(), 2U);

  // Cancel reader1 and deliver a chunk so stream1 records read_id=1 in
  // cancelled_read_ids while sibling stays active.
  reader1->Cancel();
  reads1.Complete(RangeChunk(1, 0, "abcd"));

  // A new Read() must prefer clean stream2 over draining stream1.
  std::unique_ptr<storage::AsyncReaderConnection> reader4 =
      tested->Read({200, 10});
  EXPECT_EQ(stream1_writes.size(), 2U);
  EXPECT_EQ(stream2_writes.size(), 3U);

  // Drain stream2 too, then complete sibling on stream1 so stream1
  // self-cancels (resuming=true) while its Finish() stays parked. A new Read()
  // must fall back to non-resuming draining stream2 rather than stream1.
  reader2->Cancel();
  reads2.Complete(RangeChunk(3, 100, "abcd"));
  reads1.Complete(RangeData(2));
  future<storage::AsyncReaderConnection::ReadResponse> sibling_payload =
      sibling->Read();
  ASSERT_TRUE(sibling_payload.is_ready());
  EXPECT_THAT(sibling_payload.get(), VariantWith<storage::ReadPayload>(_));
  future<storage::AsyncReaderConnection::ReadResponse> sibling_done =
      sibling->Read();
  ASSERT_TRUE(sibling_done.is_ready());
  EXPECT_THAT(sibling_done.get(), VariantWith<Status>(IsOk()));

  std::unique_ptr<storage::AsyncReaderConnection> reader5 =
      tested->Read({300, 10});
  EXPECT_EQ(stream1_writes.size(), 2U);
  EXPECT_EQ(stream2_writes.size(), 4U);
  reads2.Complete(RangeData(6));
  future<storage::AsyncReaderConnection::ReadResponse> reader5_payload =
      reader5->Read();
  ASSERT_TRUE(reader5_payload.is_ready());
  EXPECT_THAT(reader5_payload.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre("data"))));

  tested->Cancel();
  finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  reads1.Cancel();
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl,
     ReadRangeErrorForEvictedPrewarmedRangeResumesSiblings) {
  auto stream1 = std::make_unique<MockStream>();
  promise<std::optional<Response>> read1_p;
  promise<std::optional<Response>> read2_p;
  promise<Status> finish1_p;
  EXPECT_CALL(*stream1, Write).WillRepeatedly([] {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&read1_p] { return read1_p.get_future(); })
      .WillOnce([&read2_p] { return read2_p.get_future(); });
  EXPECT_CALL(*stream1, Finish).WillOnce([&finish1_p] {
    return finish1_p.get_future();
  });
  EXPECT_CALL(*stream1, Cancel).Times(0);

  ParkedReads reads2;
  std::unique_ptr<MockStream> stream2 = MakeParkedMockStream(reads2);

  Request resume_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&resume_request, &stream2](Request const& request) {
        resume_request = request;
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<ReadRangesOption>({{0, 0}});
  options.set<PreWarmBufferLimitOption>(4);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});

  // Evict pre-warmed read_id=1 via pacing limit while read_id=2 stays active.
  read1_p.set_value(RangeChunk(1, 0, "012345"));

  // Server ends stream1 with a BidiReadObjectError naming evicted read_id=1.
  // ClassifyFinish() must treat it as kRangeError and resume reader2 even under
  // NoResume().
  read2_p.set_value(std::nullopt);
  finish1_p.set_value(PartialFailure(1));

  ASSERT_EQ(resume_request.read_ranges_size(), 1);
  EXPECT_EQ(resume_request.read_ranges(0).read_id(), 2);
  EXPECT_EQ(resume_request.read_ranges(0).read_offset(), 100);
  EXPECT_EQ(resume_request.read_ranges(0).read_length(), 10);
  EXPECT_TRUE(tested->IsOpen());

  tested->Cancel();
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl, ChunkCrcErrorTracksDrainingAndMatchesBidiError) {
  auto stream1 = std::make_unique<MockStream>();
  promise<std::optional<Response>> read1_p;
  promise<std::optional<Response>> read2_p;
  promise<Status> finish1_p;
  EXPECT_CALL(*stream1, Write).WillRepeatedly([] {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&read1_p] { return read1_p.get_future(); })
      .WillOnce([&read2_p] { return read2_p.get_future(); });
  EXPECT_CALL(*stream1, Finish).WillOnce([&finish1_p] {
    return finish1_p.get_future();
  });
  EXPECT_CALL(*stream1, Cancel).Times(0);

  ParkedReads reads2;
  int stream2_cancel_count = 0;
  std::unique_ptr<MockStream> stream2 = MakeParkedMockStream(reads2);
  EXPECT_CALL(*stream2, Cancel).WillRepeatedly([&stream2_cancel_count] {
    ++stream2_cancel_count;
  });

  Request resume_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&resume_request, &stream2](Request const& request) {
        resume_request = request;
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});

  // Fail chunk CRC on read_id=1 before range_end while read_id=2 stays active.
  read1_p.set_value(CorruptRangeChunk(1, 0, "abcd", /*range_end=*/false));
  future<storage::AsyncReaderConnection::ReadResponse> err1 = reader1->Read();
  ASSERT_TRUE(err1.is_ready());
  EXPECT_THAT(err1.get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  // Server ends stream1 with a BidiReadObjectError naming CRC-failed read_id=1.
  // ClassifyFinish() must treat it as kRangeError and resume reader2 even under
  // NoResume().
  read2_p.set_value(std::nullopt);
  finish1_p.set_value(PartialFailure(1));

  ASSERT_EQ(resume_request.read_ranges_size(), 1);
  EXPECT_EQ(resume_request.read_ranges(0).read_id(), 2);
  EXPECT_EQ(resume_request.read_ranges(0).read_offset(), 100);
  EXPECT_EQ(resume_request.read_ranges(0).read_length(), 10);
  EXPECT_TRUE(tested->IsOpen());

  // A chunk CRC failure on the final chunk (`range_end=true`) must NOT record
  // the id as draining or cancel stream2.
  reads2.Complete(CorruptRangeChunk(2, 100, "abcd", /*range_end=*/true));
  future<storage::AsyncReaderConnection::ReadResponse> err2 = reader2->Read();
  ASSERT_TRUE(err2.is_ready());
  EXPECT_THAT(err2.get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  EXPECT_EQ(stream2_cancel_count, 0);
  EXPECT_TRUE(tested->IsOpen());

  tested->Cancel();
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl, SharedStreamKeepsHealthySiblingAlive) {
  ParkedReads reads;
  int cancel_count = 0;

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads, nullptr, &cancel_count, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});

  reader1->Cancel();
  reads.Complete(RangeChunk(1, 0, "skip"));
  EXPECT_EQ(cancel_count, 0);

  reads.Complete(RangeData(2));
  future<storage::AsyncReaderConnection::ReadResponse> payload =
      reader2->Read();
  ASSERT_TRUE(payload.is_ready());
  EXPECT_THAT(payload.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre("data"))));
  future<storage::AsyncReaderConnection::ReadResponse> done = reader2->Read();
  ASSERT_TRUE(done.is_ready());
  EXPECT_THAT(done.get(), VariantWith<Status>(IsOk()));
  // Once sibling finishes, only cancelled read_id=1 remains, so stream cancels.
  EXPECT_EQ(cancel_count, 1);
}

enum class ResumePolicyKind { kNoResume, kStopOnConsecutiveErrors };

class SoleCancelledResumeBudgetTest
    : public ::testing::TestWithParam<std::tuple<ResumePolicyKind, bool>> {};

TEST_P(SoleCancelledResumeBudgetTest,
       SoleCancelledStreamPreservesIsOpenAndResumeBudget) {
  ResumePolicyKind const policy_kind = std::get<0>(GetParam());
  bool const with_queued_read = std::get<1>(GetParam());
  ScopedLog log;
  ParkedReads reads1;
  promise<Status> finish1_p;
  ParkedReads reads2;
  std::unique_ptr<MockStream> stream2 = MakeParkedMockStream(reads2);
  ParkedReads reads3;
  std::unique_ptr<MockStream> stream3 = MakeParkedMockStream(reads3);

  Request reopen_request;
  promise<StatusOr<OpenStreamResult>> reopen_p;
  MockFactory noisy_factory;
  MockFactory clean_factory;
  if (with_queued_read) {
    // A self-cancelled re-open carrying live queued ranges must use
    // `make_stream_` (not the silent factory) so transient open stalls are
    // logged, while still leaving `ResumePolicy` uncharged.
    EXPECT_CALL(clean_factory, Call).Times(0);
    if (policy_kind == ResumePolicyKind::kStopOnConsecutiveErrors) {
      EXPECT_CALL(noisy_factory, Call)
          .WillOnce([&reopen_request, &reopen_p](Request const& req) {
            reopen_request = req;
            return reopen_p.get_future();
          })
          .WillOnce([&stream3](Request const& req) {
            EXPECT_EQ(req.read_ranges_size(), 1);
            return make_ready_future(make_status_or(OpenStreamResult{
                std::make_shared<OpenStream>(std::move(stream3)), Response{}}));
          });
    } else {
      EXPECT_CALL(noisy_factory, Call)
          .WillOnce([&reopen_request, &reopen_p](Request const& req) {
            reopen_request = req;
            return reopen_p.get_future();
          });
    }
  } else {
    // An idle self-cancelled re-open (no live ranges) uses the silent factory.
    EXPECT_CALL(clean_factory, Call)
        .WillOnce([&reopen_request, &reopen_p](Request const& req) {
          reopen_request = req;
          return reopen_p.get_future();
        });
    if (policy_kind == ResumePolicyKind::kStopOnConsecutiveErrors) {
      EXPECT_CALL(noisy_factory, Call).WillOnce([&stream3](Request const&) {
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream3)), Response{}}));
      });
    } else {
      EXPECT_CALL(noisy_factory, Call).Times(0);
    }
  }

  std::unique_ptr<storage::ResumePolicy> policy =
      policy_kind == ResumePolicyKind::kNoResume
          ? NoResume()
          : storage::StopOnConsecutiveErrorsResumePolicy()();
  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  OpenStreamFactories factories;
  factories.make_stream = noisy_factory.AsStdFunction();
  factories.make_clean_resume_stream = clean_factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), std::move(policy), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      options, [] { return true; });
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  reader1->Cancel();

  std::unique_ptr<storage::AsyncReaderConnection> reader2;
  if (with_queued_read) {
    // Issue a concurrent Read() while self-cancel finish is in flight.
    reader2 = tested->Read({50, 10});
  }

  finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  if (with_queued_read) {
    ASSERT_EQ(reopen_request.read_ranges_size(), 1);
    EXPECT_EQ(reopen_request.read_ranges(0).read_id(), 2);
    EXPECT_EQ(reopen_request.read_ranges(0).read_offset(), 50);
    EXPECT_EQ(reopen_request.read_ranges(0).read_length(), 10);
  } else {
    EXPECT_EQ(reopen_request.read_ranges_size(), 0);
  }

  if (policy_kind == ResumePolicyKind::kStopOnConsecutiveErrors) {
    // Failing the self-cancel re-open with TransientError() must still find
    // `StopOnConsecutiveErrorsResumePolicy` uncharged so noisy_factory retries
    // once.
    reopen_p.set_value(StatusOr<OpenStreamResult>(TransientError()));
    EXPECT_TRUE(tested->IsOpen());
    if (with_queued_read) reads3.Complete(RangeData(2));
  } else {
    reopen_p.set_value(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    EXPECT_TRUE(tested->IsOpen());
    EXPECT_THAT(RetryRecords(log), IsEmpty());
    if (with_queued_read) reads2.Complete(RangeData(2));
  }

  if (with_queued_read) {
    future<storage::AsyncReaderConnection::ReadResponse> payload =
        reader2->Read();
    ASSERT_TRUE(payload.is_ready());
    EXPECT_THAT(payload.get(), VariantWith<storage::ReadPayload>(_));
  }
}

INSTANTIATE_TEST_SUITE_P(
    ObjectDescriptorImpl, SoleCancelledResumeBudgetTest,
    ::testing::Combine(
        ::testing::Values(ResumePolicyKind::kNoResume,
                          ResumePolicyKind::kStopOnConsecutiveErrors),
        ::testing::Bool()),
    [](::testing::TestParamInfo<std::tuple<ResumePolicyKind, bool>> const&
           info) {
      std::string name = std::get<0>(info.param) == ResumePolicyKind::kNoResume
                             ? "NoResume"
                             : "StopOnConsecutiveErrors";
      name += std::get<1>(info.param) ? "_WithQueuedRead" : "_Idle";
      return name;
    });

TEST(ObjectDescriptorImpl, CancelAfterRangeEndDoesNotCancelStream) {
  ParkedReads reads;
  int cancel_count = 0;
  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads, nullptr, &cancel_count, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 4});
  reads.Complete(RangeData(1));
  future<storage::AsyncReaderConnection::ReadResponse> payload = reader->Read();
  ASSERT_TRUE(payload.is_ready());
  EXPECT_THAT(payload.get(), VariantWith<storage::ReadPayload>(_));

  reader->Cancel();
  EXPECT_EQ(cancel_count, 0);
  EXPECT_TRUE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl,
     CancelReaderAfterDescriptorDestroyedCompletesCancelled) {
  ParkedReads reads;
  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  tested.reset();

  reader->Cancel();
  future<storage::AsyncReaderConnection::ReadResponse> f = reader->Read();
  ASSERT_TRUE(f.is_ready());
  EXPECT_THAT(f.get(), VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
}

TEST(ObjectDescriptorImpl,
     InlineCancelCompletionDroppingLastReferenceDoesNotDeadlock) {
  ParkedReads reads;
  std::shared_ptr<ObjectDescriptorImpl> tested;
  auto stream = MakeParkedMockStream(reads);
  EXPECT_CALL(*stream, Finish).WillRepeatedly([] {
    return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
  });
  EXPECT_CALL(*stream, Cancel).WillOnce([&reads, &tested] {
    // Drop the last external reference while inline completion runs.
    tested.reset();
    reads.Cancel();
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  reader->Cancel();
  EXPECT_EQ(tested, nullptr);
}

TEST(ObjectDescriptorImpl,
     CancelledQueuedRangeBehindPendingWriteCancelsDrainingStream) {
  ParkedReads reads;
  int cancel_count = 0;
  promise<bool> write2_p;
  auto stream = MakeParkedMockStream(reads, nullptr, &cancel_count, nullptr);
  EXPECT_CALL(*stream, Write)
      .WillOnce([] { return make_ready_future(true); })
      .WillOnce([&write2_p] { return write2_p.get_future(); });
  EXPECT_CALL(*stream, Finish).WillRepeatedly([] {
    return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
  });

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({10, 10});
  // reader3 queues in next_request behind Write[2].
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({20, 10});

  reader1->Cancel();
  reader2->Cancel();
  // reader3 is still queued in next_request (`is_queued` early return).
  reader3->Cancel();
  EXPECT_EQ(cancel_count, 0);

  // An OnRead() while Write[2] is pending must leave queued reader3 for Flush()
  // without cancelling the stream prematurely.
  reads.Complete(RangeChunk(1, 0, "skip"));
  EXPECT_EQ(cancel_count, 0);

  // Completing Write[2] flushes next_request, drops cancelled reader3, sees
  // active_ranges empty with cancelled_read_ids non-empty, and cancels stream.
  write2_p.set_value(true);
  EXPECT_EQ(cancel_count, 1);
}

TEST(ObjectDescriptorImpl,
     MultiStreamSelfCancelledDropsIdleAndReopensWhenActiveOrQueued) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  ParkedReads reads2;
  std::unique_ptr<MockStream> stream2 = MakeParkedMockStream(reads2);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  ASSERT_EQ(tested->StreamSize(), 2U);

  // Cancel stream1's sole range; completing Finish() must drop stream1 without
  // re-opening it.
  reader1->Cancel();
  finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  EXPECT_EQ(tested->StreamSize(), 1U);
  EXPECT_TRUE(tested->IsOpen());

  reads2.Complete(RangeData(2));
  future<storage::AsyncReaderConnection::ReadResponse> f = reader2->Read();
  ASSERT_TRUE(f.is_ready());
  EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));
  tested->Cancel();
}

enum class QueuedReadBeforeFinish { kKeepActive, kCancelBeforeFinish };

class MultiStreamSelfCancelledQueuedReadTest
    : public ::testing::TestWithParam<QueuedReadBeforeFinish> {};

TEST_P(MultiStreamSelfCancelledQueuedReadTest,
       ReopensForConcurrentReadAndDropsWhenCancelled) {
  bool const cancel_queued_before_finish =
      GetParam() == QueuedReadBeforeFinish::kCancelBeforeFinish;
  ParkedReads reads1;
  promise<Status> finish1_p;
  ParkedReads reads2;
  promise<Status> finish2_p;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, &finish2_p, nullptr, nullptr);
  ParkedReads reads3;
  std::unique_ptr<MockStream> stream3 = MakeParkedMockStream(reads3);

  Request reopen_request;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
    });
    EXPECT_CALL(factory, Call)
        .WillOnce([&reopen_request, &stream3](Request const& req) {
          reopen_request = req;
          return make_ready_future(make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(std::move(stream3)), Response{}}));
        });
  }

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});

  // Self-cancel both streams so both have `self_cancelled == true` while their
  // `Finish()` calls are parked. A new `Read()` queues onto `stream2` (at the
  // front of `streams_` with 0 active ranges).
  reader1->Cancel();
  reader2->Cancel();
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({200, 10});
  ASSERT_EQ(tested->StreamSize(), 2U);

  if (cancel_queued_before_finish) {
    // Cancel reader3 while stream2's Finish() is still in flight; OnFinish()
    // cleans up done ranges, sees self-cancelling sibling stream1, and drops
    // stream2. Finishing stream1 then sees no remaining stream and re-opens.
    reader3->Cancel();
    finish2_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
    EXPECT_EQ(tested->StreamSize(), 1U);
    finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
    EXPECT_EQ(reopen_request.read_ranges_size(), 0);
    EXPECT_EQ(tested->StreamSize(), 1U);
    EXPECT_TRUE(tested->IsOpen());
  } else {
    // stream2 keeps active reader3 and re-opens with it; once stream3 is live,
    // finishing stream1 drops the excess idle stream.
    finish2_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
    ASSERT_EQ(reopen_request.read_ranges_size(), 1);
    EXPECT_EQ(reopen_request.read_ranges(0).read_id(), 3);
    EXPECT_EQ(tested->StreamSize(), 2U);
    reads3.Complete(RangeData(3));
    future<storage::AsyncReaderConnection::ReadResponse> f = reader3->Read();
    ASSERT_TRUE(f.is_ready());
    EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));
    finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
    EXPECT_EQ(tested->StreamSize(), 1U);
    EXPECT_TRUE(tested->IsOpen());
  }
  tested->Cancel();
}

INSTANTIATE_TEST_SUITE_P(
    ObjectDescriptorImpl, MultiStreamSelfCancelledQueuedReadTest,
    ::testing::Values(QueuedReadBeforeFinish::kKeepActive,
                      QueuedReadBeforeFinish::kCancelBeforeFinish),
    [](::testing::TestParamInfo<QueuedReadBeforeFinish> const& info) {
      return info.param == QueuedReadBeforeFinish::kKeepActive
                 ? "KeepActive"
                 : "CancelBeforeFinish";
    });

TEST(ObjectDescriptorImpl,
     MultiStreamSelfCancelledReopensWhenSiblingFinishPending) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  ParkedReads reads2;
  promise<Status> finish2_p;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, &finish2_p, nullptr, nullptr);
  ParkedReads reads3;
  std::unique_ptr<MockStream> stream3 = MakeParkedMockStream(reads3);

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&stream2](Request const&) {
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      })
      .WillOnce([&stream3](Request const&) {
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream3)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  ASSERT_EQ(tested->StreamSize(), 2U);

  // stream2 enters DoFinish() (finish_pending=true, !resuming) before stream1's
  // Finish() completes. stream1 must re-open instead of dropping itself, so
  // stream2 failing with PermanentError() does not leave IsOpen() == false.
  reads2.Cancel();
  reader1->Cancel();
  finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  finish2_p.set_value(PermanentError());
  EXPECT_EQ(tested->StreamSize(), 1U);
  EXPECT_TRUE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl,
     MultiStreamSelfCancelledReopensWhenSiblingReopenFails) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  ParkedReads reads2;
  promise<Status> finish2_p;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, &finish2_p, nullptr, nullptr);
  ParkedReads reads3;
  std::unique_ptr<MockStream> stream3 = MakeParkedMockStream(reads3);

  promise<StatusOr<OpenStreamResult>> reopen2_p;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
    });
    EXPECT_CALL(factory, Call).WillOnce([&reopen2_p](Request const&) {
      return reopen2_p.get_future();
    });
    EXPECT_CALL(factory, Call).WillOnce([&stream3](Request const&) {
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream3)), Response{}}));
    });
  }

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  ASSERT_EQ(tested->StreamSize(), 2U);

  // stream2 fails transiently and is reconnecting (`resuming=true`, not
  // `self_cancelled`). stream1 must re-open instead of dropping itself, so
  // stream2's failed re-open does not leave the descriptor closed.
  reads2.Cancel();
  finish2_p.set_value(TransientError());
  reader1->Cancel();
  finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  reopen2_p.set_value(StatusOr<OpenStreamResult>(PermanentError()));

  EXPECT_EQ(tested->StreamSize(), 1U);
  EXPECT_TRUE(tested->IsOpen());
  future<storage::AsyncReaderConnection::ReadResponse> err = reader2->Read();
  ASSERT_TRUE(err.is_ready());
  EXPECT_THAT(err.get(),
              VariantWith<Status>(StatusIs(PermanentError().code())));
  tested->Cancel();
}

TEST(ObjectDescriptorImpl,
     MultiStreamSelfCancelledReopensWhenSiblingOpeningFails) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  ParkedReads reads3;
  std::unique_ptr<MockStream> stream3 = MakeParkedMockStream(reads3);

  promise<StatusOr<OpenStreamResult>> open2_p;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&open2_p](Request const&) {
      return open2_p.get_future();
    });
    EXPECT_CALL(factory, Call).WillOnce([&stream3](Request const&) {
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream3)), Response{}}));
    });
  }

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  tested->MakeSubsequentStream();
  // `StreamSize()` counts established streams only; the opening placeholder is
  // tracked alongside `stream1` in `stream_manager_`.
  ASSERT_EQ(tested->StreamSize(), 1U);

  // The only sibling is still opening (`opening=true`). stream1 must re-open
  // instead of dropping itself, so failing that open does not leave IsOpen()
  // false.
  reader1->Cancel();
  finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  open2_p.set_value(StatusOr<OpenStreamResult>(PermanentError()));

  EXPECT_EQ(tested->StreamSize(), 1U);
  EXPECT_TRUE(tested->IsOpen());
  tested->Cancel();
  reads3.Cancel();
}

TEST(ObjectDescriptorImpl, MakeSubsequentStreamSkipsStreamWithFinishPending) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  ParkedReads reads2;
  std::unique_ptr<MockStream> stream2 = MakeParkedMockStream(reads2);
  std::vector<Request> stream2_writes;
  EXPECT_CALL(*stream2, Write)
      .WillRepeatedly(
          [&stream2_writes](Request const& req, grpc::WriteOptions) {
            stream2_writes.push_back(req);
            return make_ready_future(true);
          });

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      options);
  tested->Start(Response{});

  // End Read() on idle stream1 so stream1 has finish_pending=true while
  // active_ranges and cancelled_read_ids are empty.
  reads1.Cancel();
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), 2U);

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 10});
  EXPECT_EQ(stream2_writes.size(), 1U);

  tested->Cancel();
  finish1_p.set_value(PermanentError());
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl,
     ReadPrefersReconnectingStreamOverFinishPendingAndDefersFlush) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  std::vector<Request> stream1_writes;
  ParkedReads reads2;
  promise<Status> finish2_p;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, &finish2_p, nullptr, nullptr);
  ParkedReads reads3;
  std::vector<Request> stream3_writes;
  std::unique_ptr<MockStream> stream3 =
      MakeParkedMockStream(reads3, nullptr, nullptr, &stream3_writes);

  Request reopen2_request;
  promise<StatusOr<OpenStreamResult>> reopen2_p;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
    });
    EXPECT_CALL(factory, Call)
        .WillOnce([&reopen2_request, &reopen2_p](Request const& req) {
          reopen2_request = req;
          return reopen2_p.get_future();
        });
  }

  class TransientOnlyResumePolicy : public storage::ResumePolicy {
   public:
    std::unique_ptr<storage::ResumePolicy> clone() const override {
      return std::make_unique<TransientOnlyResumePolicy>();
    }
    void OnStartSuccess() override {}
    Action OnFinish(Status const& status) override {
      return status.code() == TransientError().code() ? Action::kContinue
                                                      : Action::kStop;
    }
  };

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), std::make_unique<TransientOnlyResumePolicy>(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, &stream1_writes)),
      options);
  tested->Start(Response{});

  // stream1 is idle with Finish() parked (finish_pending=true, resuming=false),
  // so MakeSubsequentStream() skips it and opens stream2.
  reads1.Cancel();
  tested->MakeSubsequentStream();
  ASSERT_EQ(tested->StreamSize(), 2U);
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});

  // stream2 fails transiently and is reconnecting (resuming=true).
  reads2.Cancel();
  finish2_p.set_value(TransientError());

  // A new Read() must prefer reconnecting stream2 over finishing stream1.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({200, 10});
  EXPECT_THAT(stream1_writes, IsEmpty());

  // Failing stream1 permanently must remove it without failing reader2.
  finish1_p.set_value(PermanentError());
  EXPECT_EQ(tested->StreamSize(), 1U);
  EXPECT_TRUE(tested->IsOpen());

  reopen2_p.set_value(OpenStreamResult{
      std::make_shared<OpenStream>(std::move(stream3)), Response{}});
  ASSERT_EQ(reopen2_request.read_ranges_size(), 1);
  EXPECT_EQ(reopen2_request.read_ranges(0).read_id(), 1);
  ASSERT_EQ(stream3_writes.size(), 1U);
  ASSERT_EQ(stream3_writes[0].read_ranges_size(), 1);
  EXPECT_EQ(stream3_writes[0].read_ranges(0).read_id(), 2);

  reads3.Complete(RangeData(2));
  future<storage::AsyncReaderConnection::ReadResponse> f = reader2->Read();
  ASSERT_TRUE(f.is_ready());
  EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));

  tested->Cancel();
  reads3.Cancel();
}

TEST(ObjectDescriptorImpl, ReadPrefersClaimedPlaceholderOverFinishPending) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  std::vector<Request> stream1_writes;
  ParkedReads reads2;
  std::vector<Request> stream2_writes;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, nullptr, nullptr, &stream2_writes);

  promise<StatusOr<OpenStreamResult>> open2_p;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&open2_p](Request const&) {
    return open2_p.get_future();
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, &stream1_writes)),
      options);
  tested->Start(Response{});

  // stream1 is idle with Finish() parked (0 active ranges);
  // MakeSubsequentStream creates an opening placeholder that reader1 claims (1
  // active range).
  reads1.Cancel();
  tested->MakeSubsequentStream();
  ASSERT_EQ(tested->StreamSize(), 1U);
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});

  // reader2 must still prefer the claimed opening placeholder over empty
  // finishing stream1 so failing stream1 permanently does not fail reader2.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  EXPECT_THAT(stream1_writes, IsEmpty());

  finish1_p.set_value(PermanentError());
  EXPECT_EQ(tested->StreamSize(), 0U);
  EXPECT_TRUE(tested->IsOpen());

  open2_p.set_value(OpenStreamResult{
      std::make_shared<OpenStream>(std::move(stream2)), Response{}});
  EXPECT_EQ(tested->StreamSize(), 1U);
  ASSERT_EQ(stream2_writes.size(), 1U);
  ASSERT_EQ(stream2_writes[0].read_ranges_size(), 2);
  EXPECT_EQ(stream2_writes[0].read_ranges(0).read_id(), 1);
  EXPECT_EQ(stream2_writes[0].read_ranges(1).read_id(), 2);

  reads2.Complete(RangeData(2));
  future<storage::AsyncReaderConnection::ReadResponse> f = reader2->Read();
  ASSERT_TRUE(f.is_ready());
  EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));

  tested->Cancel();
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl, ReadDefersFlushWhileFinishPending) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  std::vector<Request> stream1_writes;
  ParkedReads reads2;
  std::unique_ptr<MockStream> stream2 = MakeParkedMockStream(reads2);

  Request reopen_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&reopen_request, &stream2](Request const& req) {
        reopen_request = req;
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, &stream1_writes)),
      options);
  tested->Start(Response{});

  // Park Finish() on the only stream; Read() must leave the range queued in
  // next_request without flushing until Finish() completes.
  reads1.Cancel();
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 10});
  EXPECT_THAT(stream1_writes, IsEmpty());
  EXPECT_THAT(ObjectDescriptorImplTestPeer::QueuedReadIds(*tested),
              ElementsAre(1));

  finish1_p.set_value(Status{});
  EXPECT_THAT(ObjectDescriptorImplTestPeer::QueuedReadIds(*tested), IsEmpty());
  ASSERT_EQ(reopen_request.read_ranges_size(), 1);
  EXPECT_EQ(reopen_request.read_ranges(0).read_id(), 1);

  reads2.Complete(RangeData(1));
  future<storage::AsyncReaderConnection::ReadResponse> f = reader->Read();
  ASSERT_TRUE(f.is_ready());
  EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));

  tested->Cancel();
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl,
     OnReadSkipsCleanupWhenFinishPendingDuringParkedReopen) {
  ParkedReads reads1;
  promise<bool> write1_p;
  promise<Status> finish1_p;
  finish1_p.set_value(TransientError());
  int read1_calls = 0;
  auto stream1 = MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr);
  EXPECT_CALL(*stream1, Write).WillOnce([&write1_p] {
    return write1_p.get_future();
  });
  EXPECT_CALL(*stream1, Read).WillRepeatedly([&reads1, &read1_calls] {
    ++read1_calls;
    return reads1.Park();
  });

  ParkedReads reads2;
  int stream2_cancel_count = 0;
  promise<Status> finish2_p;
  finish2_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, &finish2_p, &stream2_cancel_count, nullptr);

  Request reopen_request;
  promise<StatusOr<OpenStreamResult>> reopen_p;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call)
        .WillOnce([&reopen_request, &reopen_p](Request const& req) {
          reopen_request = req;
          return reopen_p.get_future();
        });
    EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
      return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
    });
  }

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  future<void> pending = reader->Read().then(
      [&write1_p,
       &reader](future<storage::AsyncReaderConnection::ReadResponse> f) {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));
        // Fail the write to enter DoFinish()/Resume() with the reopen parked,
        // then cancel reader before OnRead() re-acquires mu_.
        write1_p.set_value(false);
        reader->Cancel();
      });

  reads1.Complete(RangeChunk(1, 0, "abcd"));
  ASSERT_TRUE(pending.is_ready());
  EXPECT_EQ(read1_calls, 1);
  ASSERT_EQ(reopen_request.read_ranges_size(), 1);
  EXPECT_EQ(reopen_request.read_ranges(0).read_id(), 1);

  reopen_p.set_value(OpenStreamResult{
      std::make_shared<OpenStream>(std::move(stream2)), Response{}});
  // OnResume() processes the empty first response, sees cancelled read_id=1
  // still tracked on stream2, and cancels stream2 immediately without parking a
  // Read().
  EXPECT_EQ(stream2_cancel_count, 1);
  EXPECT_EQ(reads2.size(), 0U);
}

TEST(ObjectDescriptorImpl,
     OnReadSkipsRemainingBatchChunksWhenFinishPendingDuringParkedReopen) {
  ParkedReads reads1;
  promise<bool> write1_p;
  promise<Status> finish1_p;
  finish1_p.set_value(TransientError());
  auto stream1 = MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr);
  EXPECT_CALL(*stream1, Write)
      .WillOnce([] { return make_ready_future(true); })
      .WillOnce([&write1_p] { return write1_p.get_future(); });

  ParkedReads reads2;
  std::unique_ptr<MockStream> stream2 = MakeParkedMockStream(reads2);

  Request reopen_request;
  promise<StatusOr<OpenStreamResult>> reopen_p;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&reopen_request, &reopen_p](Request const& req) {
        reopen_request = req;
        return reopen_p.get_future();
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  future<void> pending1 = reader1->Read().then(
      [&write1_p](future<storage::AsyncReaderConnection::ReadResponse> f) {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));
        // Failing the pending write enters DoFinish()/Resume() with the reopen
        // parked, capturing reader2 at offset 100 before the second chunk in
        // this batch is processed.
        write1_p.set_value(false);
      });

  Response batch;
  auto constexpr kBatch = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "abcd" }
    }
    object_data_ranges {
      range_end: false
      read_range { read_id: 2 read_offset: 100 }
      checksummed_data { content: "efgh" }
    }
  )pb";
  ASSERT_TRUE(TextFormat::ParseFromString(kBatch, &batch));
  reads1.Complete(std::move(batch));
  ASSERT_TRUE(pending1.is_ready());

  // The second range's nonfinal chunk from the dying batch must be skipped so
  // reader2 does not receive it twice when stream2 replays from offset 100.
  future<storage::AsyncReaderConnection::ReadResponse> f2 = reader2->Read();
  EXPECT_FALSE(f2.is_ready());

  ASSERT_EQ(reopen_request.read_ranges_size(), 2);
  EXPECT_THAT(
      reopen_request.read_ranges(),
      Contains(AllOf(
          ::testing::Property(&google::storage::v2::ReadRange::read_id, 2),
          ::testing::Property(&google::storage::v2::ReadRange::read_offset,
                              100),
          ::testing::Property(&google::storage::v2::ReadRange::read_length,
                              10))));

  reopen_p.set_value(OpenStreamResult{
      std::make_shared<OpenStream>(std::move(stream2)), Response{}});
  reads2.Complete(RangeChunk(2, 100, "efgh"));
  ASSERT_TRUE(f2.is_ready());
  EXPECT_THAT(f2.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre("efgh"))));

  Response final_chunk;
  auto constexpr kFinalChunk = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 104 }
      checksummed_data { content: "ijkl01" }
    }
  )pb";
  ASSERT_TRUE(TextFormat::ParseFromString(kFinalChunk, &final_chunk));
  reads2.Complete(std::move(final_chunk));
  future<storage::AsyncReaderConnection::ReadResponse> f2_end = reader2->Read();
  ASSERT_TRUE(f2_end.is_ready());
  EXPECT_THAT(f2_end.get(),
              VariantWith<storage::ReadPayload>(ResultOf(
                  "contents",
                  [](storage::ReadPayload const& p) { return p.contents(); },
                  ElementsAre("ijkl01"))));
  future<storage::AsyncReaderConnection::ReadResponse> f2_done =
      reader2->Read();
  ASSERT_TRUE(f2_done.is_ready());
  EXPECT_THAT(f2_done.get(), VariantWith<Status>(IsOk()));

  tested->Cancel();
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl,
     ReaderCancelNotifiesBeforePendingReadContinuationStartsNewRange) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  int stream1_cancel_count = 0;
  std::vector<Request> stream1_writes;
  ParkedReads reads2;
  std::vector<Request> stream2_writes;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, nullptr, nullptr, &stream2_writes);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(
          reads1, &finish1_p, &stream1_cancel_count, &stream1_writes)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  tested->MakeSubsequentStream();
  // Give stream2 more active ranges than stream1 so a premature Read() before
  // on_cancel() would route onto stream1.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({110, 10});
  ASSERT_EQ(stream1_writes.size(), 1U);
  ASSERT_EQ(stream2_writes.size(), 2U);

  std::unique_ptr<storage::AsyncReaderConnection> reader4;
  future<void> pending = reader1->Read().then(
      [&tested,
       &reader4](future<storage::AsyncReaderConnection::ReadResponse> f) {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(),
                    VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
        reader4 = tested->Read({200, 10});
      });

  reader1->Cancel();
  ASSERT_TRUE(pending.is_ready());
  EXPECT_EQ(stream1_cancel_count, 1);
  EXPECT_EQ(stream1_writes.size(), 1U);
  EXPECT_EQ(stream2_writes.size(), 3U);

  tested->Cancel();
  finish1_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl,
     ChunkCrcErrorRecordsDrainingBeforePendingReadContinuationRetries) {
  ParkedReads reads1;
  int stream1_cancel_count = 0;
  std::vector<Request> stream1_writes;
  std::unique_ptr<MockStream> stream1 =
      MakeParkedMockStream(reads1, nullptr, nullptr, &stream1_writes);
  EXPECT_CALL(*stream1, Cancel).WillRepeatedly([&stream1_cancel_count] {
    ++stream1_cancel_count;
  });
  ParkedReads reads2;
  std::vector<Request> stream2_writes;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, nullptr, nullptr, &stream2_writes);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  // stream1 has reader1 + sibling (2 active ranges); stream2 has 3 active
  // ranges so it is busier than stream1.
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> sibling =
      tested->Read({10, 10});
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({110, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader4 =
      tested->Read({120, 10});
  ASSERT_EQ(stream1_writes.size(), 2U);
  ASSERT_EQ(stream2_writes.size(), 3U);

  std::unique_ptr<storage::AsyncReaderConnection> retry_reader;
  future<void> pending = reader1->Read().then(
      [&tested,
       &retry_reader](future<storage::AsyncReaderConnection::ReadResponse> f) {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(), VariantWith<Status>(
                                 StatusIs(StatusCode::kInvalidArgument)));
        // Inline retry must see stream1 already marked draining and pick busier
        // clean sibling stream2.
        retry_reader = tested->Read({500, 10});
      });

  reads1.Complete(CorruptRangeChunk(1, 0, "abcd", /*range_end=*/false));
  ASSERT_TRUE(pending.is_ready());
  EXPECT_EQ(stream1_cancel_count, 0);
  EXPECT_EQ(stream1_writes.size(), 2U);
  EXPECT_EQ(stream2_writes.size(), 4U);

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
}

TEST(ObjectDescriptorImpl,
     ChunkCrcErrorCancelsSoleRangeStreamBeforePendingReadContinuationRetries) {
  ParkedReads reads;
  promise<Status> finish_p;
  int cancel_count = 0;
  std::vector<Request> writes;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });
  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads, &finish_p, &cancel_count, &writes)),
      options);
  tested->Start(Response{});
  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  ASSERT_EQ(writes.size(), 1U);
  std::unique_ptr<storage::AsyncReaderConnection> retry_reader;
  future<void> pending = reader->Read().then(
      [&](future<storage::AsyncReaderConnection::ReadResponse> f) {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(), VariantWith<Status>(
                                 StatusIs(StatusCode::kInvalidArgument)));
        EXPECT_EQ(cancel_count, 1);
        retry_reader = tested->Read({500, 10});
        EXPECT_EQ(writes.size(), 1U);
      });
  reads.Complete(CorruptRangeChunk(1, 0, "abcd", /*range_end=*/false));
  ASSERT_TRUE(pending.is_ready());
  EXPECT_EQ(cancel_count, 1);
  EXPECT_EQ(writes.size(), 1U);
  finish_p.set_value(Status(StatusCode::kCancelled, "cancelled"));
  ASSERT_NE(retry_reader, nullptr);
  future<storage::AsyncReaderConnection::ReadResponse> res =
      retry_reader->Read();
  ASSERT_TRUE(res.is_ready());
  EXPECT_THAT(res.get(),
              VariantWith<Status>(StatusIs(TransientError().code())));
  tested->Cancel();
  reads.Cancel();
}

TEST(ObjectDescriptorImpl, PacingEvictionOnRangeEndDoesNotMarkStreamDraining) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::vector<Request> writes1;
  std::vector<Request> writes2;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, nullptr, nullptr, &writes2);
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });
  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  options.set<ReadRangesOption>({{0, 6}});
  options.set<PreWarmBufferLimitOption>(4);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, nullptr, nullptr, &writes1)),
      options);
  tested->Start(Response{});
  // stream1 has pre-warmed read_id=1 + reader2; stream2 has reader3 + reader4.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 10});
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({200, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader4 =
      tested->Read({210, 10});
  ASSERT_EQ(writes1.size(), 1U);
  ASSERT_EQ(writes2.size(), 2U);
  std::unique_ptr<storage::AsyncReaderConnection> inline_reader;
  future<void> pending = reader2->Read().then(
      [&](future<storage::AsyncReaderConnection::ReadResponse> f) {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));
        inline_reader = tested->Read({500, 10});
      });
  Response batch;
  auto constexpr kBatch = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "012345" }
    }
    object_data_ranges {
      range_end: false
      read_range { read_id: 2 read_offset: 100 }
      checksummed_data { content: "abcd" }
    }
  )pb";
  ASSERT_TRUE(TextFormat::ParseFromString(kBatch, &batch));
  reads1.Complete(std::move(batch));
  ASSERT_TRUE(pending.is_ready());
  ASSERT_EQ(writes1.size(), 2U);
  EXPECT_EQ(writes1.back().read_ranges(0).read_offset(), 500);
  EXPECT_EQ(writes2.size(), 2U);
  // Confirm read_id=1 was actually evicted rather than served from cache.
  std::unique_ptr<storage::AsyncReaderConnection> reread = tested->Read({0, 6});
  EXPECT_EQ(writes1.size() + writes2.size(), 5U);
  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
}

class ReaderDropDuringOnReadTest : public ::testing::TestWithParam<bool> {};

TEST_P(ReaderDropDuringOnReadTest, HandlesRangeEndAndInProgressRanges) {
  bool const range_end = GetParam();
  ParkedReads reads;
  int cancel_count = 0;
  int read_calls = 0;
  auto stream = MakeParkedMockStream(reads, nullptr, &cancel_count, nullptr);
  EXPECT_CALL(*stream, Read).WillRepeatedly([&reads, &read_calls] {
    ++read_calls;
    return reads.Park();
  });

  MockFactory factory;
  if (range_end) {
    EXPECT_CALL(factory, Call).Times(0);
  } else {
    EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
      return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
    });
  }

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, range_end ? 4 : 0});
  // Cancel inside the Read() continuation while OnRead() has mu_ unlocked.
  future<void> pending = reader->Read().then(
      [&reader](future<storage::AsyncReaderConnection::ReadResponse> f) {
        ASSERT_TRUE(f.is_ready());
        EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));
        reader->Cancel();
      });

  reads.Complete(range_end ? RangeData(1) : RangeChunk(1, 0, "abcd"));
  ASSERT_TRUE(pending.is_ready());
  if (range_end) {
    EXPECT_EQ(cancel_count, 0);
    EXPECT_EQ(read_calls, 2);
    EXPECT_TRUE(tested->IsOpen());
  } else {
    // OnRead() sees `self_cancelled` and calls DoFinish() without issuing a
    // redundant second stream->Read().
    EXPECT_EQ(cancel_count, 1);
    EXPECT_EQ(read_calls, 1);
  }
}

INSTANTIATE_TEST_SUITE_P(ObjectDescriptorImpl, ReaderDropDuringOnReadTest,
                         ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "RangeEnd" : "InProgress";
                         });

TEST(ObjectDescriptorImpl,
     CancelWhileFinishPendingDoesNotSwallowRealStreamError) {
  ParkedReads reads;
  promise<Status> finish_p;
  int cancel_count = 0;

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads, &finish_p, &cancel_count, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 0});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({10, 10});

  // Cancel reader1 while reader2 keeps stream alive, then end Read() so
  // DoFinish() parks Finish().
  reader1->Cancel();
  reads.Cancel();

  // Cancelling reader2 while Finish() is pending must not set self_cancelled
  // and mask the real PermanentError() on Finish().
  reader2->Cancel();
  EXPECT_EQ(cancel_count, 0);
  finish_p.set_value(PermanentError());
  EXPECT_FALSE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl, ResumeCleansQueuedCancelledRangesFromActiveRanges) {
  ParkedReads reads1;
  promise<bool> write1_p;
  promise<Status> finish1_p;
  int cancel_count = 0;
  auto stream1 =
      MakeParkedMockStream(reads1, &finish1_p, &cancel_count, nullptr);
  EXPECT_CALL(*stream1, Write).WillOnce([&write1_p] {
    return write1_p.get_future();
  });

  ParkedReads reads2;
  std::unique_ptr<MockStream> stream2 = MakeParkedMockStream(reads2);

  Request resume_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&resume_request, &stream2](Request const& req) {
        resume_request = req;
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
      });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  // Queue reader2 in next_request behind Write[1], then cancel it before
  // stream1 fails and runs Resume().
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({10, 10});
  reader2->Cancel();

  reads1.Cancel();
  finish1_p.set_value(TransientError());
  write1_p.set_value(true);
  EXPECT_EQ(cancel_count, 0);

  ASSERT_EQ(resume_request.read_ranges_size(), 1);
  EXPECT_EQ(resume_request.read_ranges(0).read_id(), 1);
  // Deliver reader1 on stream2; reader2 must have been cleaned from
  // active_ranges during Resume() so stream2 does not record it as cancelled
  // and self-cancel after reader1 ends.
  reads2.Complete(RangeData(1));
  EXPECT_TRUE(tested->IsOpen());
  future<storage::AsyncReaderConnection::ReadResponse> f = reader1->Read();
  ASSERT_TRUE(f.is_ready());
  EXPECT_THAT(f.get(), VariantWith<storage::ReadPayload>(_));
}

TEST(ObjectDescriptorImpl, TracingEnabledReaderCancelStopsStreamTransfer) {
  ParkedReads reads;
  int cancel_count = 0;

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  options.set<OpenTelemetryTracingOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads, nullptr, &cancel_count, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader = tested->Read({0, 0});
  reader->Cancel();
  EXPECT_EQ(cancel_count, 1);
}

/// How a test triggers cancellation of an `ObjectDescriptorImpl`.
enum class CancelTrigger {
  // Drop the last reference, which is the only path reachable from the public
  // API.
  kDestroy,
  // Call `Cancel()` directly while keeping the impl alive.
  kCancel,
};

std::ostream& operator<<(std::ostream& os, CancelTrigger trigger) {
  switch (trigger) {
    case CancelTrigger::kDestroy:
      return os << "Destroy";
    case CancelTrigger::kCancel:
      return os << "Cancel";
  }
  return os << "Unknown";
}

/// Parameter case for `ObjectDescriptorImplCancelRangeTest`: the range state
/// before cancellation and the data/status the reader must observe afterward.
struct RangeAtCancel {
  std::string name;
  // Text-proto response delivered by the stream before cancellation; empty if
  // no response is delivered.
  std::string initial_response_text;
  bool has_pending_read;
  std::vector<std::string> expected_data;
  StatusCode expected_status;
};

std::ostream& operator<<(std::ostream& os, RangeAtCancel const& range) {
  return os << range.name;
}

// The `Cancel()` tests start their first read with `Read({0, 100})`, which
// assigns `read_id: 1`. This text proto delivers a partial chunk for it.
constexpr std::string_view kPartialRangeResponse = R"pb(
  object_data_ranges {
    read_range { read_id: 1 read_offset: 0 }
    checksummed_data { content: "0123456789" }
  }
)pb";

// The same chunk marked as the final message (`range_end: true`) for
// `read_id: 1`.
constexpr std::string_view kCompleteRangeResponse = R"pb(
  object_data_ranges {
    range_end: true
    read_range { read_id: 1 read_offset: 0 }
    checksummed_data { content: "0123456789" }
  }
)pb";

using ReadResponse = storage::AsyncReaderConnection::ReadResponse;

// Returns the value of a future the test expects to be satisfied. Calling
// `get()` on one that is not would block the test forever.
ReadResponse GetNow(future<ReadResponse> pending) {
  if (pending.valid() && pending.is_ready()) return pending.get();
  ADD_FAILURE() << "the Read() has not completed";
  return Status(StatusCode::kUnknown, "the Read() has not completed");
}

ReadResponse ReadNow(storage::AsyncReaderConnection& reader) {
  return GetNow(reader.Read());
}

MATCHER_P(IsData, contents,
          "is a payload with contents " + ::testing::PrintToString(contents)) {
  return ::testing::ExplainMatchResult(
      VariantWith<storage::ReadPayload>(ResultOf(
          "contents",
          [](storage::ReadPayload const& payload) {
            return payload.contents();
          },
          ElementsAre(std::string_view{contents}))),
      arg, result_listener);
}

MATCHER(IsCancelled, "is a kCancelled status") {
  return ::testing::ExplainMatchResult(
      VariantWith<Status>(StatusIs(StatusCode::kCancelled)), arg,
      result_listener);
}

struct InlineStreamState {
  future<std::optional<Response>> ParkRead() {
    return read_promise.emplace().get_future();
  }

  void CompleteRead() { CompleteRead(std::nullopt); }

  void CompleteRead(std::optional<Response> response) {
    ASSERT_TRUE(read_promise.has_value());
    // Clear the pending read before its continuation can re-enter the stream.
    promise<std::optional<Response>> pending = std::move(*read_promise);
    read_promise.reset();
    pending.set_value(std::move(response));
  }

  Request request;
  std::optional<promise<std::optional<Response>>> read_promise;
  std::optional<promise<bool>> write_promise;
  ObjectDescriptorImpl* descriptor = nullptr;
  bool is_open_during_cancel = true;
  int finish_count = 0;
};

/**
 * Runs an `ObjectDescriptorImpl` over mock streams to test `Cancel()`.
 *
 * `Cancel()` schedules active-range notifications on the completion queue. Most
 * tests supply a `FakeCompletionQueueImpl` so they can assert reader state both
 * before and after the queued notification runs.
 */
class ObjectDescriptorImplCancelTest : public ::testing::Test {
 protected:
  void TearDown() override {
    // Complete any parked stream reads as gRPC does for a cancelled RPC, so
    // `OpenStream` proceeds to `Finish()`.
    while (!sequencer_.empty()) sequencer_.PopFront().set_value(false);
  }

  static Options SingleStreamOptions() {
    return Options{}.set<storage::EnableMultiStreamOptimizationOption>(false);
  }

  // Returns a mock stream whose `Read()` calls park in `sequencer_` as
  // "Read[<stream_id>]" and that expects one `Cancel()` and one `Finish()`.
  std::unique_ptr<MockStream> MakeStream(int stream_id,
                                         Status const& finish_status) {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Write)
        .WillRepeatedly([this, stream_id](Request const&, grpc::WriteOptions) {
          write_stream_ids_.push_back(stream_id);
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream, Read).WillRepeatedly([this, stream_id] {
      return sequencer_.PushBack("Read[" + std::to_string(stream_id) + "]")
          .then([this](future<bool> f) -> std::optional<Response> {
            if (!f.get()) return std::nullopt;
            return std::exchange(next_response_, std::nullopt);
          });
    });
    EXPECT_CALL(*stream, Finish).WillOnce([finish_status] {
      return make_ready_future(finish_status);
    });
    EXPECT_CALL(*stream, Cancel).WillOnce([this] { ++stream_cancel_count_; });
    return stream;
  }

  std::unique_ptr<MockStream> MakeStream(int stream_id) {
    return MakeStream(stream_id, Status(StatusCode::kCancelled, "cancelled"));
  }

  std::unique_ptr<MockStream> MakeInlineReadStream(
      int stream_id, std::shared_ptr<InlineStreamState> const& state,
      std::function<void()> const& on_cancel) {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Write)
        .WillOnce([this, stream_id, state](Request const& request,
                                           grpc::WriteOptions) {
          write_stream_ids_.push_back(stream_id);
          state->request = request;
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream, Read).WillOnce([state] { return state->ParkRead(); });
    EXPECT_CALL(*stream, Cancel).WillOnce([this, on_cancel] {
      ++stream_cancel_count_;
      on_cancel();
    });
    EXPECT_CALL(*stream, Finish).WillOnce([state] {
      ++state->finish_count;
      return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
    });
    return stream;
  }

  void StartDescriptor(CompletionQueue cq,
                       std::unique_ptr<storage::ResumePolicy> resume_policy,
                       std::unique_ptr<MockStream> stream, Options options) {
    tested_ = std::make_shared<ObjectDescriptorImpl>(
        std::move(cq), std::move(resume_policy), factory_.AsStdFunction(),
        google::storage::v2::BidiReadObjectSpec{},
        std::make_shared<OpenStream>(std::move(stream)), std::move(options),
        std::function<bool()>{});
    tested_->Start(Response{});
  }

  // Starts a single-stream descriptor that does not resume.
  void StartDescriptor() {
    StartDescriptor(CompletionQueue(cq_), NoResume(), MakeStream(1),
                    SingleStreamOptions());
  }

  // Pops the oldest parked stream `Read()` and checks that its label matches
  // @p expected_name.
  promise<bool> PopStreamRead(std::string const& expected_name) {
    std::pair<promise<bool>, std::string> next = sequencer_.PopFrontWithName();
    EXPECT_EQ(next.second, expected_name);
    return std::move(next.first);
  }

  // Completes @p stream_read with the parsed text proto @p response_text.
  void DeliverResponse(promise<bool> stream_read,
                       std::string const& response_text) {
    next_response_.emplace();
    ASSERT_TRUE(TextFormat::ParseFromString(response_text, &*next_response_));
    stream_read.set_value(true);
  }

  void TriggerCancel(CancelTrigger trigger) {
    switch (trigger) {
      case CancelTrigger::kDestroy:
        tested_.reset();
        break;
      case CancelTrigger::kCancel:
        tested_->Cancel();
        break;
    }
  }

  void RunCompletionQueue() { cq_->SimulateCompletion(/*ok=*/true); }

  AsyncSequencer<bool> sequencer_;
  MockFactory factory_;
  std::shared_ptr<FakeCompletionQueueImpl> cq_ =
      std::make_shared<FakeCompletionQueueImpl>();
  std::optional<Response> next_response_;
  std::vector<int> write_stream_ids_;
  int stream_cancel_count_ = 0;
  std::shared_ptr<ObjectDescriptorImpl> tested_;
};

class ObjectDescriptorImplCancelRangeTest
    : public ObjectDescriptorImplCancelTest,
      public ::testing::WithParamInterface<
          std::tuple<CancelTrigger, RangeAtCancel>> {};

/// @test Verify what a reader returns after its descriptor is cancelled, across
/// both cancellation triggers and every pre-cancel range state.
TEST_P(ObjectDescriptorImplCancelRangeTest, ReaderReturnsDataThenStatus) {
  CancelTrigger const trigger = std::get<0>(GetParam());
  RangeAtCancel const& range_case = std::get<1>(GetParam());

  StartDescriptor();
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  if (!range_case.initial_response_text.empty()) {
    DeliverResponse(PopStreamRead("Read[1]"), range_case.initial_response_text);
  }
  future<ReadResponse> pending_read;
  if (range_case.has_pending_read) pending_read = reader->Read();

  TriggerCancel(trigger);
  // `Cancel()` only queues the notification, so a pending read's continuation
  // does not run on the cancelling thread.
  if (range_case.has_pending_read) {
    EXPECT_FALSE(pending_read.is_ready());
  }
  RunCompletionQueue();

  for (std::string const& expected_chunk : range_case.expected_data) {
    EXPECT_THAT(ReadNow(*reader), IsData(expected_chunk));
  }
  ReadResponse const final_response = range_case.has_pending_read
                                          ? GetNow(std::move(pending_read))
                                          : ReadNow(*reader);
  EXPECT_THAT(final_response,
              VariantWith<Status>(StatusIs(range_case.expected_status)));
}

INSTANTIATE_TEST_SUITE_P(
    ObjectDescriptorImpl, ObjectDescriptorImplCancelRangeTest,
    ::testing::Combine(
        ::testing::Values(CancelTrigger::kDestroy, CancelTrigger::kCancel),
        ::testing::Values(RangeAtCancel{"ReadPending",
                                        "",
                                        /*has_pending_read=*/true,
                                        {},
                                        StatusCode::kCancelled},
                          RangeAtCancel{"NoReadYet",
                                        "",
                                        /*has_pending_read=*/false,
                                        {},
                                        StatusCode::kCancelled},
                          RangeAtCancel{"DataBuffered",
                                        std::string{kPartialRangeResponse},
                                        /*has_pending_read=*/false,
                                        {"0123456789"},
                                        StatusCode::kCancelled},
                          // A range that already finished before cancellation
                          // keeps its OK status.
                          RangeAtCancel{"RangeComplete",
                                        std::string{kCompleteRangeResponse},
                                        /*has_pending_read=*/false,
                                        {"0123456789"},
                                        StatusCode::kOk})),
    [](::testing::TestParamInfo<
        ObjectDescriptorImplCancelRangeTest::ParamType> const& info) {
      std::ostringstream os;
      os << std::get<0>(info.param) << std::get<1>(info.param);
      return std::move(os).str();
    });

/// @test Verify `Cancel()` does not schedule completion-queue work when no
/// active range needs notification.
TEST_F(ObjectDescriptorImplCancelTest, DoesNotQueueWorkWhenNoRangesActive) {
  StartDescriptor();
  tested_.reset();
  EXPECT_TRUE(cq_->empty());
}

/// @test Verify `Cancel()` completes ranges attached to a reconnecting stream,
/// both those written before the failure and those queued for the new stream.
TEST_F(ObjectDescriptorImplCancelTest, CompletesRangesOfReconnectingStream) {
  EXPECT_CALL(factory_, Call).WillOnce([this](Request const&) {
    return sequencer_.PushBack("Reconnect").then([](future<bool>) {
      return StatusOr<OpenStreamResult>(PermanentError());
    });
  });
  StartDescriptor(CompletionQueue(cq_),
                  storage::LimitedErrorCountResumePolicy(1)(),
                  MakeStream(1, TransientError()), SingleStreamOptions());

  std::unique_ptr<storage::AsyncReaderConnection> sent_reader =
      tested_->Read({0, 100});
  // Fail the stream so the descriptor enters the reconnecting state.
  PopStreamRead("Read[1]").set_value(false);
  std::unique_ptr<storage::AsyncReaderConnection> waiting_reader =
      tested_->Read({200, 100});
  // Only the first range was written; the second waits for the new stream.
  EXPECT_THAT(write_stream_ids_, ElementsAre(1));
  future<ReadResponse> sent_read = sent_reader->Read();
  future<ReadResponse> waiting_read = waiting_reader->Read();

  tested_.reset();
  RunCompletionQueue();

  EXPECT_THAT(GetNow(std::move(sent_read)), IsCancelled());
  EXPECT_THAT(GetNow(std::move(waiting_read)), IsCancelled());
}

/// @test Verify `Cancel()` completes active ranges across all managed streams.
TEST_F(ObjectDescriptorImplCancelTest, CompletesRangesOfAllStreams) {
  EXPECT_CALL(factory_, Call)
      .WillOnce([this](Request const&) {
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(MakeStream(2)), Response{}}));
      })
      .WillRepeatedly([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });
  StartDescriptor(
      CompletionQueue(cq_), NoResume(), MakeStream(1),
      Options{}.set<storage::EnableMultiStreamOptimizationOption>(true));

  std::unique_ptr<storage::AsyncReaderConnection> first_reader =
      tested_->Read({0, 100});
  // Stream 1 is busy, so `MakeSubsequentStream()` activates stream 2.
  tested_->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> second_reader =
      tested_->Read({200, 100});
  EXPECT_THAT(write_stream_ids_, ElementsAre(1, 2));
  future<ReadResponse> first_read = first_reader->Read();
  future<ReadResponse> second_read = second_reader->Read();

  tested_.reset();
  EXPECT_EQ(stream_cancel_count_, 2);
  RunCompletionQueue();

  EXPECT_THAT(GetNow(std::move(first_read)), IsCancelled());
  EXPECT_THAT(GetNow(std::move(second_read)), IsCancelled());
}

/// @test Verify `Cancel()` completes a claimed pre-warmed range and tears down
/// cleanly when an unclaimed pre-warmed range is also present.
TEST_F(ObjectDescriptorImplCancelTest, CompletesPrewarmedRanges) {
  StartDescriptor(
      CompletionQueue(cq_), NoResume(), MakeStream(1),
      SingleStreamOptions().set<ReadRangesOption>({{0, 100}, {200, 50}}));

  // Claims the first pre-warmed range while leaving the second unclaimed.
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  EXPECT_THAT(write_stream_ids_, IsEmpty());
  future<ReadResponse> pending_read = reader->Read();

  tested_.reset();
  EXPECT_FALSE(pending_read.is_ready());
  RunCompletionQueue();

  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());
}

/// @test Verify active ranges complete when the last reference to the
/// descriptor is released by a stream callback.
TEST_F(ObjectDescriptorImplCancelTest,
       CompletesRangesWhenDestroyedByStreamCallback) {
  StartDescriptor();
  std::unique_ptr<storage::AsyncReaderConnection> first_reader =
      tested_->Read({0, 100});
  std::unique_ptr<storage::AsyncReaderConnection> second_reader =
      tested_->Read({200, 100});
  // Drop the test's reference inside the stream callback so the callback's own
  // `shared_ptr` becomes the last reference and destroys the descriptor on
  // return.
  future<ReadResponse> first_read =
      first_reader->Read().then([this](future<ReadResponse> f) {
        tested_.reset();
        return f.get();
      });
  future<ReadResponse> second_read = second_reader->Read();

  DeliverResponse(PopStreamRead("Read[1]"), std::string{kPartialRangeResponse});
  EXPECT_EQ(stream_cancel_count_, 1);
  EXPECT_THAT(GetNow(std::move(first_read)), IsData("0123456789"));
  EXPECT_FALSE(second_read.is_ready());
  RunCompletionQueue();

  EXPECT_THAT(GetNow(std::move(second_read)), IsCancelled());
  EXPECT_THAT(ReadNow(*first_reader), IsCancelled());
}

/// @test Verify a cancellation continuation for one reader can safely read from
/// another reader of the same descriptor.
TEST_F(ObjectDescriptorImplCancelTest, CallbackCanReadFromAnotherReader) {
  StartDescriptor();
  // Declared before `first_reader` so they outlive its continuation.
  future<ReadResponse> second_read_from_callback;
  std::unique_ptr<storage::AsyncReaderConnection> second_reader =
      tested_->Read({200, 100});
  std::unique_ptr<storage::AsyncReaderConnection> first_reader =
      tested_->Read({0, 100});
  // Ranges are notified in arbitrary order, so `second_reader` may already be
  // cancelled or still awaiting notification when this continuation runs.
  future<ReadResponse> first_read = first_reader->Read().then(
      [&second_reader, &second_read_from_callback](future<ReadResponse> f) {
        second_read_from_callback = second_reader->Read();
        return f.get();
      });

  tested_.reset();
  RunCompletionQueue();

  EXPECT_THAT(GetNow(std::move(first_read)), IsCancelled());
  EXPECT_THAT(GetNow(std::move(second_read_from_callback)), IsCancelled());
}

/// @test Verify `Cancel()` releases the descriptor mutex before triggering
/// range notifications.
TEST_F(ObjectDescriptorImplCancelTest, NotifiesWithoutHoldingMutex) {
  StartDescriptor();
  // Declared before `reader` so it outlives the continuation.
  bool is_open_during_callback = true;
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  // A shut-down completion queue runs the notifications inline inside
  // `Cancel()`. Calling `IsOpen()` from the continuation would deadlock if
  // `mu_` were still held.
  cq_->Shutdown();
  future<ReadResponse> pending_read = reader->Read().then(
      [this, &is_open_during_callback](future<ReadResponse> f) {
        is_open_during_callback = tested_->IsOpen();
        return f.get();
      });

  tested_->Cancel();

  EXPECT_FALSE(is_open_during_callback);
  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());
}

/// @test Verify cancellation notifications run on a completion-queue thread
/// rather than on the thread that destroys the descriptor.
TEST_F(ObjectDescriptorImplCancelTest, NotifiesInCompletionQueueThread) {
  internal::AutomaticallyCreatedBackgroundThreads background_threads;
  StartDescriptor(background_threads.cq(), NoResume(), MakeStream(1),
                  SingleStreamOptions());
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  future<std::thread::id> notification_thread_id =
      reader->Read().then([](future<ReadResponse> f) {
        EXPECT_THAT(f.get(), IsCancelled());
        return std::this_thread::get_id();
      });

  tested_.reset();

  // Bound the wait so the test fails instead of hanging if nothing notifies the
  // reader.
  ASSERT_EQ(notification_thread_id.wait_for(std::chrono::seconds(60)),
            std::future_status::ready);
  EXPECT_NE(notification_thread_id.get(), std::this_thread::get_id());
}

/// @test Verify active ranges still complete inline on the destroying thread
/// when the completion queue has already been shut down.
TEST_F(ObjectDescriptorImplCancelTest, NotifiesAfterCompletionQueueShutdown) {
  internal::AutomaticallyCreatedBackgroundThreads background_threads;
  StartDescriptor(background_threads.cq(), NoResume(), MakeStream(1),
                  SingleStreamOptions());
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  future<ReadResponse> pending_read = reader->Read();
  background_threads.Shutdown();

  tested_.reset();

  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());
}

/// @test Verify a second `Cancel()` neither cancels streams nor queues
/// notifications again, and late stream data delivered after `Cancel()` is
/// ignored.
TEST_F(ObjectDescriptorImplCancelTest, IgnoresSecondCancelAndLateData) {
  StartDescriptor();
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  future<ReadResponse> pending_read = reader->Read();

  tested_->Cancel();
  tested_->Cancel();
  EXPECT_EQ(stream_cancel_count_, 1);
  EXPECT_EQ(cq_->size(), 1U);

  // Deliver a late response after `Cancel()` and before the completion queue
  // runs. `OpenStream::Read()` drops responses once cancelled, so `OnRead()`
  // exits without delivering data and the reader only sees `kCancelled`.
  DeliverResponse(PopStreamRead("Read[1]"), std::string{kPartialRangeResponse});
  EXPECT_FALSE(pending_read.is_ready());

  RunCompletionQueue();
  EXPECT_TRUE(cq_->empty());
  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());
}

/// Which pending RPC operation completes inline when a stream is cancelled.
enum class InlineStreamCompletion {
  kRead,
  kWrite,
};

std::ostream& operator<<(std::ostream& os, InlineStreamCompletion completion) {
  return os << (completion == InlineStreamCompletion::kRead ? "Read" : "Write");
}

class ObjectDescriptorImplCancelInlineStreamTest
    : public ObjectDescriptorImplCancelTest,
      public ::testing::WithParamInterface<
          std::tuple<CancelTrigger, InlineStreamCompletion>> {};

/// @test Verify `Cancel()` and destruction release the descriptor mutex before
/// cancelling a stream whose `Cancel()` completes a pending `Read()` or
/// `Write()` inline.
TEST_P(ObjectDescriptorImplCancelInlineStreamTest, CompletesWithoutDeadlock) {
  CancelTrigger const trigger = std::get<0>(GetParam());
  InlineStreamCompletion const completion = std::get<1>(GetParam());

  // Use a retrying resume policy and a transient finish error so that if
  // `OnFinish()` ran without observing `cancelled_`, it would attempt a resume
  // and fail this expectation.
  EXPECT_CALL(factory_, Call).Times(0);

  auto state = std::make_shared<InlineStreamState>();
  auto stream = std::make_unique<MockStream>();
  if (completion == InlineStreamCompletion::kRead) {
    EXPECT_CALL(*stream, Write)
        .WillRepeatedly([](Request const&, grpc::WriteOptions) {
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream, Read).WillOnce([state] { return state->ParkRead(); });
    EXPECT_CALL(*stream, Cancel).WillOnce([this, state] {
      ++stream_cancel_count_;
      // Probe `IsOpen()` directly so `CancelTrigger::kDestroy` (where weak
      // pointers in stream continuations have already expired) also verifies
      // that `mu_` is unlocked before `stream->Cancel()` runs.
      state->is_open_during_cancel = state->descriptor->IsOpen();
      state->CompleteRead();
    });
  } else {
    EXPECT_CALL(*stream, Write)
        .WillOnce([state](Request const&, grpc::WriteOptions) {
          state->write_promise.emplace();
          return state->write_promise->get_future();
        });
    EXPECT_CALL(*stream, Read).WillRepeatedly([this] {
      return sequencer_.PushBack("Read[1]").then(
          [](future<bool>) -> std::optional<Response> { return std::nullopt; });
    });
    EXPECT_CALL(*stream, Cancel).WillOnce([this, state] {
      ++stream_cancel_count_;
      state->is_open_during_cancel = state->descriptor->IsOpen();
      if (state->write_promise.has_value()) {
        promise<bool> p = std::move(*state->write_promise);
        state->write_promise.reset();
        p.set_value(false);
      }
    });
  }
  EXPECT_CALL(*stream, Finish).WillOnce([state] {
    ++state->finish_count;
    return make_ready_future(TransientError());
  });

  StartDescriptor(CompletionQueue(cq_),
                  storage::LimitedErrorCountResumePolicy(1)(),
                  std::move(stream), SingleStreamOptions());
  state->descriptor = tested_.get();
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  future<ReadResponse> pending_read = reader->Read();

  TriggerCancel(trigger);
  if (completion == InlineStreamCompletion::kWrite) {
    PopStreamRead("Read[1]").set_value(false);
  }

  EXPECT_FALSE(state->is_open_during_cancel);
  EXPECT_EQ(stream_cancel_count_, 1);
  EXPECT_EQ(state->finish_count, 1);
  EXPECT_FALSE(pending_read.is_ready());
  RunCompletionQueue();
  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());
}

INSTANTIATE_TEST_SUITE_P(
    ObjectDescriptorImpl, ObjectDescriptorImplCancelInlineStreamTest,
    ::testing::Combine(::testing::Values(CancelTrigger::kDestroy,
                                         CancelTrigger::kCancel),
                       ::testing::Values(InlineStreamCompletion::kRead,
                                         InlineStreamCompletion::kWrite)),
    [](::testing::TestParamInfo<
        ObjectDescriptorImplCancelInlineStreamTest::ParamType> const& info) {
      std::ostringstream os;
      os << std::get<0>(info.param) << std::get<1>(info.param);
      return std::move(os).str();
    });

/// @test Verify `Cancel()` releases the descriptor mutex before cancelling
/// streams across a multi-stream descriptor when every stream completes its
/// pending `Read()` inline.
TEST_F(ObjectDescriptorImplCancelTest,
       CancelReleasesMutexAcrossMultipleStreams) {
  auto state1 = std::make_shared<InlineStreamState>();
  auto state2 = std::make_shared<InlineStreamState>();
  std::unique_ptr<MockStream> stream1 =
      MakeInlineReadStream(1, state1, [state1] { state1->CompleteRead(); });
  std::unique_ptr<MockStream> stream2 =
      MakeInlineReadStream(2, state2, [state2] { state2->CompleteRead(); });
  std::shared_ptr<OpenStream> open_stream2 =
      std::make_shared<OpenStream>(std::move(stream2));
  EXPECT_CALL(factory_, Call).WillOnce([open_stream2](Request const&) {
    return make_ready_future(
        make_status_or(OpenStreamResult{open_stream2, Response{}}));
  });
  StartDescriptor(
      CompletionQueue(cq_), NoResume(), std::move(stream1),
      Options{}.set<storage::EnableMultiStreamOptimizationOption>(true));

  std::unique_ptr<storage::AsyncReaderConnection> first_reader =
      tested_->Read({0, 100});
  tested_->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> second_reader =
      tested_->Read({200, 100});
  EXPECT_THAT(write_stream_ids_, ElementsAre(1, 2));
  future<ReadResponse> first_read = first_reader->Read();
  future<ReadResponse> second_read = second_reader->Read();

  tested_->Cancel();

  EXPECT_EQ(stream_cancel_count_, 2);
  EXPECT_EQ(state1->finish_count, 1);
  EXPECT_EQ(state2->finish_count, 1);
  RunCompletionQueue();
  EXPECT_THAT(GetNow(std::move(first_read)), IsCancelled());
  EXPECT_THAT(GetNow(std::move(second_read)), IsCancelled());
}

/// @test Verify stream cancellation callbacks can re-enter `IsOpen()` and
/// `Cancel()` without deadlocking.
TEST_F(ObjectDescriptorImplCancelTest, CancelAllowsReentryFromStreamCancel) {
  auto is_open_during_cancel = std::make_shared<bool>(true);
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillRepeatedly([](Request const&, grpc::WriteOptions) {
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream, Read).WillRepeatedly([this] {
    return sequencer_.PushBack("Read[1]").then(
        [](future<bool>) -> std::optional<Response> { return std::nullopt; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
  });
  EXPECT_CALL(*stream, Cancel).WillOnce([this, is_open_during_cancel] {
    ++stream_cancel_count_;
    *is_open_during_cancel = tested_->IsOpen();
    tested_->Cancel();
  });

  StartDescriptor(CompletionQueue(cq_), NoResume(), std::move(stream),
                  SingleStreamOptions());
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  future<ReadResponse> pending_read = reader->Read();

  tested_->Cancel();

  EXPECT_FALSE(*is_open_during_cancel);
  EXPECT_EQ(stream_cancel_count_, 1);
  EXPECT_EQ(cq_->size(), 1U);
  RunCompletionQueue();
  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());
}

/// @test Verify cancelling a reader after `ObjectDescriptorImpl::Cancel()`
/// (while the descriptor is still alive and before the completion queue drains)
/// exits cleanly without touching stream state.
TEST_F(ObjectDescriptorImplCancelTest, ReaderCancelAfterDescriptorCancel) {
  StartDescriptor();
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  future<ReadResponse> pending_read = reader->Read();

  tested_->Cancel();
  reader->Cancel();
  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());

  RunCompletionQueue();
  EXPECT_TRUE(cq_->empty());
}

Response ParseResponse(std::string_view text) {
  Response response;
  EXPECT_TRUE(TextFormat::ParseFromString(text, &response));
  return response;
}

std::unique_ptr<MockStream> MakeParkedRpc(
    ParkedReads& reads, promise<Status>& finish_p,
    std::function<future<bool>()> on_write) {
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).WillRepeatedly([on_write = std::move(on_write)] {
    return on_write();
  });
  EXPECT_CALL(*stream, Read).WillRepeatedly([&reads] { return reads.Park(); });
  EXPECT_CALL(*stream, Finish).WillOnce([&finish_p] {
    return finish_p.get_future();
  });
  EXPECT_CALL(*stream, Cancel).Times(AtMost(1));
  return stream;
}

std::shared_ptr<OpenStream> MakeParkedStream(ParkedReads& reads,
                                             promise<Status>& finish_p) {
  return std::make_shared<OpenStream>(
      MakeParkedRpc(reads, finish_p, [] { return make_ready_future(true); }));
}

std::shared_ptr<ObjectDescriptorImpl> MakeSingleStreamDescriptor(
    ParkedReads& reads, promise<Status>& finish_p, OpenStreamFactory factory,
    Options options) {
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), std::move(factory),
      google::storage::v2::BidiReadObjectSpec{},
      MakeParkedStream(reads, finish_p), std::move(options));
  tested->Start(Response{});
  return tested;
}

std::string RangeIdPayload(std::size_t id) {
  return std::string{
      static_cast<char>('0' + (id / 1000) % 10),
      static_cast<char>('0' + (id / 100) % 10),
      static_cast<char>('0' + (id / 10) % 10),
      static_cast<char>('0' + id % 10),
  };
}

Status MultiRangePartialFailure(
    std::vector<std::tuple<std::int64_t, grpc::StatusCode,
                           std::string_view>> const& range_errors) {
  google::storage::v2::BidiReadObjectError error;
  for (auto const& [read_id, code, message] : range_errors) {
    google::storage::v2::ReadRangeError* range_error =
        error.add_read_range_errors();
    range_error->set_read_id(read_id);
    range_error->mutable_status()->set_code(code);
    range_error->mutable_status()->set_message(std::string(message));
  }
  google::rpc::Status details_proto;
  details_proto.set_code(grpc::StatusCode::INVALID_ARGUMENT);
  details_proto.set_message("multiple range errors");
  (void)details_proto.add_details()->PackFrom(error);
  std::string details;
  (void)details_proto.SerializeToString(&details);
  return google::cloud::MakeStatusFromRpcError(
      grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "redirect", details));
}

/// @test Verify many concurrent active ranges on a single stream deliver
/// out-of-order responses to the matching readers and complete cleanly.
TEST(ObjectDescriptorImpl, ManyConcurrentRangesDeliverOutOfOrder) {
  static constexpr std::size_t kActiveRanges = 500;
  ParkedReads reads;
  promise<Status> finish_p;
  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeSingleStreamDescriptor(reads, finish_p, NoReopen(), Options{});
  std::vector<std::unique_ptr<storage::AsyncReaderConnection>> readers;
  readers.reserve(kActiveRanges);
  for (std::size_t i = 0; i < kActiveRanges; ++i) {
    readers.push_back(tested->Read({static_cast<std::int64_t>(i * 4), 4}));
  }
  for (std::size_t i = kActiveRanges; i > 0; --i) {
    Response response = RangeData(static_cast<std::int64_t>(i));
    SetContent(
        *response.mutable_object_data_ranges(0)->mutable_checksummed_data(),
        absl::Cord(RangeIdPayload(i)));
    reads.Complete(std::move(response));
  }
  for (std::size_t i = 0; i < kActiveRanges; ++i) {
    std::string const expected = RangeIdPayload(i + 1);
    EXPECT_THAT(ReadNow(*readers[i]), IsData(expected));
    EXPECT_THAT(ReadNow(*readers[i]), VariantWith<Status>(IsOk()));
  }
  tested->Cancel();
  reads.Cancel();
  finish_p.set_value(Status{});
}

/// @test Cancelling one of two active ranges without further server responses
/// keeps the stall timer armed and tracks `cancelled_read_ids` for subsequent
/// `BidiReadObjectError`s; cancelling the last active range self-cancels the
/// draining stream and disarms the timer.
TEST(ObjectDescriptorImpl,
     CancelRangeWithoutServerResponseDisarmsTimerAndTracksError) {
  FakeTimers timers;
  ParkedReads reads;
  ParkedReads stream2_reads;
  promise<Status> finish1_p;
  promise<Status> stream2_finish_p;
  int stream2_cancel_count = 0;
  Request resume_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    resume_request = req;
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(
            MakeParkedMockStream(stream2_reads, &stream2_finish_p,
                                 &stream2_cancel_count, nullptr),
            timers.MakeQueue(), std::chrono::seconds(1)),
        Response{}}));
  });

  Options options = StallTimeoutOptions();
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedRpc(reads, finish1_p,
                        [] { return make_ready_future(true); }),
          timers.MakeQueue(), std::chrono::seconds(1)),
      options);
  tested->Start(Response{});
  EXPECT_EQ(timers.pending(), std::size_t{0});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 20});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({20, 20});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // Cancelling one of two active ranges keeps the stall timer armed and tracks
  // `read_id=1` in `cancelled_read_ids`.
  reader1->Cancel();
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // A `BidiReadObjectError` for locally-cancelled `read_id=1` classifies as
  // `kRangeError` and resumes `read_id=2` despite `NoResume()`.
  reads.Cancel();
  finish1_p.set_value(PartialFailure(1));

  ASSERT_EQ(resume_request.read_ranges_size(), 1);
  EXPECT_EQ(resume_request.read_ranges(0).read_id(), 2);
  EXPECT_EQ(resume_request.read_ranges(0).read_offset(), 20);
  EXPECT_EQ(resume_request.read_ranges(0).read_length(), 20);

  // Cancelling the sole remaining active range cancels the resumed stream and
  // disarms its timer.
  EXPECT_EQ(timers.pending(), std::size_t{1});
  EXPECT_EQ(stream2_cancel_count, 0);
  reader2->Cancel();
  EXPECT_EQ(stream2_cancel_count, 1);
  EXPECT_EQ(timers.pending(), std::size_t{0});

  tested->Cancel();
  stream2_reads.Cancel();
  stream2_finish_p.set_value(Status{});
}

/// @test Destroying an `AsyncReader` cancels both pre-warmed and dynamic traced
/// ranges and disarms the read stall timer immediately.
TEST(ObjectDescriptorImpl, CancelPrewarmedAndTracedReadersDisarmsTimer) {
  FakeTimers timers;
  ParkedReads reads1;
  ParkedReads reads2;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&](Request const&) {
        return make_ready_future(make_status_or(OpenStreamResult{
            OpenWithStallTimeout(timers.MakeQueue(), reads2), Response{}}));
      })
      .WillRepeatedly([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });

  Options options = StallTimeoutOptions();
  options.set<OpenTelemetryTracingOption>(true);
  options.set<ReadRangesOption>({{0, 10}});

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(timers.MakeQueue(), reads1), options);
  tested->Start(Response{});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  {
    storage::AsyncReader prewarmed(tested->Read({0, 10}));
    EXPECT_EQ(timers.pending(), std::size_t{1});
  }
  EXPECT_EQ(timers.pending(), std::size_t{0});

  {
    storage::AsyncReader dynamic_reader(tested->Read({20, 10}));
    EXPECT_EQ(timers.pending(), std::size_t{1});
  }
  EXPECT_EQ(timers.pending(), std::size_t{0});
}

/// @test Destroying pre-warmed and dynamic `AsyncReader`s after the
/// `ObjectDescriptorImpl` is destroyed does not dereference the descriptor.
TEST(ObjectDescriptorImpl, CancelReadersAfterDescriptorDestroyed) {
  ParkedReads reads;
  promise<Status> finish_p;
  Options options;
  options.set<ReadRangesOption>({{0, 10}});
  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeSingleStreamDescriptor(reads, finish_p, NoReopen(), options);
  {
    storage::AsyncReader prewarmed(tested->Read({0, 10}));
    storage::AsyncReader dynamic_reader(tested->Read({20, 10}));
    tested.reset();
  }
  reads.Cancel();
  finish_p.set_value(Status{});
}

/// @test Cancelling a range while its stream is reconnecting (`resuming ==
/// true`) preserves `cancelled_read_ids` onto the replacement stream.
TEST(ObjectDescriptorImpl, CancelRangeWhileResumingCarriesCancelledReadId) {
  ParkedReads reads1;
  ParkedReads reads2;
  ParkedReads reads3;
  promise<Status> finish1_p;
  promise<Status> finish2_p;
  promise<Status> finish3_p;
  promise<StatusOr<OpenStreamResult>> reopen_p;
  Request resume1_request;
  Request resume2_request;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
      resume1_request = req;
      return reopen_p.get_future();
    });
    EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
      resume2_request = req;
      return make_ready_future(make_status_or(
          OpenStreamResult{MakeParkedStream(reads3, finish3_p), Response{}}));
    });
  }

  std::shared_ptr<ObjectDescriptorImpl> tested = MakeSingleStreamDescriptor(
      reads1, finish1_p, factory.AsStdFunction(), Options{});
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({10, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({20, 10});

  reads1.Cancel();
  finish1_p.set_value(PartialFailure(1));
  EXPECT_THAT(ReadNow(*reader1),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  ASSERT_EQ(resume1_request.read_ranges_size(), 2);

  // Cancel reader2 while the reconnect open is still pending, then complete it.
  reader2->Cancel();
  reopen_p.set_value(
      OpenStreamResult{MakeParkedStream(reads2, finish2_p), Response{}});

  // `PartialFailure(2)` must classify as `kRangeError` and resume `read_id=3`.
  reads2.Cancel();
  finish2_p.set_value(PartialFailure(2));
  ASSERT_EQ(resume2_request.read_ranges_size(), 1);
  EXPECT_EQ(resume2_request.read_ranges(0).read_id(), 3);

  tested->Cancel();
  reads3.Cancel();
  finish3_p.set_value(Status{});
}

/// @test `Resume()` erases ranges already finished before `OnRead()` cleans up
/// so the replacement stream does not keep a zombie active range.
TEST(ObjectDescriptorImpl, ResumeErasesRangeCompletedBeforeWriteFailure) {
  FakeTimers timers;
  ParkedReads reads1;
  ParkedReads reads2;
  CompletionQueue cq = timers.MakeQueue();
  promise<bool> write1_p;
  promise<Status> finish1_p;
  Request resume_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    resume_request = req;
    return make_ready_future(make_status_or(
        OpenStreamResult{OpenWithStallTimeout(cq, reads2), Response{}}));
  });

  Options options = StallTimeoutOptions();
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedRpc(reads1, finish1_p,
                        [&write1_p] { return write1_p.get_future(); }),
          cq, std::chrono::seconds(1)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // Fail the pending `Write()` inline from `reader1`'s completion callback so
  // `Resume()` runs before `OnRead()` reaches `RecordAndCleanupDoneRanges()`.
  future<ReadResponse> pending1 =
      reader1->Read().then([&](future<ReadResponse> f) {
        write1_p.set_value(false);
        finish1_p.set_value(TransientError());
        return f.get();
      });
  reads1.Complete(ParseResponse(kCompleteRangeResponse));

  EXPECT_THAT(GetNow(std::move(pending1)), IsData("0123456789"));
  EXPECT_THAT(ReadNow(*reader1), VariantWith<Status>(IsOk()));
  EXPECT_EQ(resume_request.read_ranges_size(), 0);
  EXPECT_EQ(timers.pending(), std::size_t{0});
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
}

/// @test Cancelling a reader after normal `range_end=true` completion must not
/// insert its `read_id` into `cancelled_read_ids`.
TEST(ObjectDescriptorImpl, CancelAfterRangeEndDoesNotTrackCancelledReadId) {
  ParkedReads reads;
  promise<Status> finish_p;
  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeSingleStreamDescriptor(reads, finish_p, NoReopen(), Options{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({20, 20});

  reads.Complete(ParseResponse(kCompleteRangeResponse));

  // Cancel twice after normal completion.
  reader1->Cancel();
  reader1->Cancel();
  EXPECT_THAT(ReadNow(*reader1), IsData("0123456789"));
  EXPECT_THAT(ReadNow(*reader1), VariantWith<Status>(IsOk()));

  // A stray `BidiReadObjectError(1)` must not match `cancelled_read_ids`.
  reads.Cancel();
  finish_p.set_value(PartialFailure(1));
  EXPECT_THAT(ReadNow(*reader2),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  EXPECT_FALSE(tested->IsOpen());
}

/// @test A corrupt chunk followed by `range_end=true` for the same `read_id` in
/// one response skips the second chunk and clears `cancelled_read_ids`.
TEST(ObjectDescriptorImpl,
     BatchCorruptChunkFollowedByRangeEndSkipsChunkAndClearsTracking) {
  ParkedReads reads;
  promise<Status> finish_p;
  Options options;
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);
  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeSingleStreamDescriptor(reads, finish_p, NoReopen(), options);

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 40});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({40, 20});

  static constexpr std::string_view kBatchResponse = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 }
      checksummed_data { content: "Pre-warmed data" crc32c: 999999 }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 15 }
      checksummed_data {
        content: "0123456789abcdefghijklmno"
        crc32c: 2532168036
      }
    }
  )pb";
  reads.Complete(ParseResponse(kBatchResponse));
  EXPECT_THAT(ReadNow(*reader1),
              VariantWith<Status>(
                  StatusIs(StatusCode::kInvalidArgument, HasSubstr("crc32c"))));

  // `range_end=true` cleared `read_id=1`, so `PartialFailure(1)` hits NoResume.
  reads.Cancel();
  finish_p.set_value(PartialFailure(1));
  EXPECT_THAT(ReadNow(*reader2),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  EXPECT_FALSE(tested->IsOpen());
}

/// @test A range satisfied with OK without `range_end=true` is cleaned up
/// without marking the stream as draining (so it stays reusable and does not
/// self-cancel).
TEST(ObjectDescriptorImpl, SatisfiedRangeWithoutRangeEndDoesNotCancelStream) {
  ParkedReads reads;
  promise<Status> finish_p;
  int cancel_count = 0;
  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads, &finish_p, &cancel_count, nullptr)),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});

  static constexpr std::string_view kSatisfiedResponse = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 1 read_offset: 0 read_length: 10 }
      checksummed_data { content: "0123456789" }
    }
  )pb";
  reads.Complete(ParseResponse(kSatisfiedResponse));
  EXPECT_THAT(ReadNow(*reader1), IsData("0123456789"));
  EXPECT_THAT(ReadNow(*reader1), VariantWith<Status>(IsOk()));
  EXPECT_EQ(cancel_count, 0);
  EXPECT_TRUE(tested->IsOpen());
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  reads.Cancel();
  tested->Cancel();
  finish_p.set_value(Status{});
}

/// @test Re-entrant `Read()` and `Cancel()` calls inside a `range->OnRead()`
/// continuation do not deadlock or leak `cancelled_read_ids`.
TEST(ObjectDescriptorImpl, ReentrantCallbackDuringOnReadCanReadAndCancel) {
  ParkedReads reads;
  promise<Status> finish_p;
  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeSingleStreamDescriptor(reads, finish_p, NoReopen(), Options{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({10, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader3;

  future<ReadResponse> pending1 =
      reader1->Read().then([&](future<ReadResponse> f) {
        // Re-entrantly cancel sibling `reader2`, cancel self after `range_end`,
        // and start a brand-new `reader3`.
        reader2->Cancel();
        reader1->Cancel();
        reader3 = tested->Read({20, 10});
        return f.get();
      });

  reads.Complete(ParseResponse(kCompleteRangeResponse));

  EXPECT_THAT(GetNow(std::move(pending1)), IsData("0123456789"));
  EXPECT_THAT(ReadNow(*reader1), VariantWith<Status>(IsOk()));
  EXPECT_THAT(ReadNow(*reader2),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
  ASSERT_THAT(reader3, NotNull());

  static constexpr std::string_view kReader3Response = R"pb(
    object_data_ranges {
      range_end: false
      read_range { read_id: 3 read_offset: 20 read_length: 5 }
      checksummed_data { content: "hello" }
    }
  )pb";
  reads.Complete(ParseResponse(kReader3Response));
  EXPECT_THAT(ReadNow(*reader3), IsData("hello"));

  // `reader1` was already finished when its continuation called `Cancel()`, so
  // the re-entrant cancel must not leave ID 1 tracked in `cancelled_read_ids`.
  reads.Cancel();
  finish_p.set_value(PartialFailure(1));
  EXPECT_THAT(ReadNow(*reader3),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  EXPECT_FALSE(tested->IsOpen());
}

/// @test Once `Resume()` sets `resuming = true` during an `OnRead()` batch,
/// remaining chunks in the old batch are neither delivered nor allowed to clear
/// IDs cancelled during the reconnect.
TEST(ObjectDescriptorImpl, OldBatchSkipsDeliveryAndCleanupAfterResumeStarts) {
  ParkedReads reads1;
  ParkedReads reads2;
  ParkedReads reads3;
  int write_calls = 0;
  promise<bool> write3_p;
  promise<Status> finish1_p;
  promise<Status> finish2_p;
  promise<Status> finish3_p;
  promise<StatusOr<OpenStreamResult>> reopen_p;
  Request resume1_request;
  Request resume2_request;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
      resume1_request = req;
      return reopen_p.get_future();
    });
    EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
      resume2_request = req;
      return make_ready_future(make_status_or(
          OpenStreamResult{MakeParkedStream(reads3, finish3_p), Response{}}));
    });
  }

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(false);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedRpc(reads1, finish1_p,
                                                 [&write_calls, &write3_p] {
                                                   if (++write_calls < 3)
                                                     return make_ready_future(
                                                         true);
                                                   return write3_p.get_future();
                                                 })),
      options);
  tested->Start(Response{});

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({10, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({20, 10});
  EXPECT_EQ(write_calls, 3);

  future<ReadResponse> pending1 =
      reader1->Read().then([&](future<ReadResponse> f) {
        write3_p.set_value(false);
        finish1_p.set_value(TransientError());
        reader2->Cancel();
        return f.get();
      });
  static constexpr std::string_view kBatchResponse = R"pb(
    object_data_ranges {
      range_end: true
      read_range { read_id: 1 read_offset: 0 read_length: 10 }
      checksummed_data { content: "0123456789" }
    }
    object_data_ranges {
      range_end: true
      read_range { read_id: 2 read_offset: 10 read_length: 10 }
      checksummed_data { content: "abcdefghij" }
    }
    object_data_ranges {
      range_end: false
      read_range { read_id: 3 read_offset: 20 read_length: 10 }
      checksummed_data { content: "klmnopqrst" }
    }
  )pb";
  reads1.Complete(ParseResponse(kBatchResponse));

  EXPECT_THAT(GetNow(std::move(pending1)), IsData("0123456789"));
  EXPECT_THAT(ReadNow(*reader1), VariantWith<Status>(IsOk()));
  EXPECT_THAT(ReadNow(*reader2), IsCancelled());
  future<ReadResponse> pending3 = reader3->Read();
  EXPECT_FALSE(pending3.is_ready());
  EXPECT_THAT(
      resume1_request.read_ranges(),
      ::testing::UnorderedElementsAre(
          ::testing::Property(&google::storage::v2::ReadRange::read_id, 2),
          ::testing::Property(&google::storage::v2::ReadRange::read_id, 3)));

  // Complete the delayed reopen, then fail stream2 with `PartialFailure(2)`.
  // The old batch's `range_end: true` for ID 2 must not have erased it from
  // `cancelled_read_ids`, so ID 3 resumes from offset 20.
  reopen_p.set_value(
      OpenStreamResult{MakeParkedStream(reads2, finish2_p), Response{}});
  reads2.Cancel();
  finish2_p.set_value(PartialFailure(2));
  ASSERT_EQ(resume2_request.read_ranges_size(), 1);
  EXPECT_EQ(resume2_request.read_ranges(0).read_id(), 3);
  EXPECT_EQ(resume2_request.read_ranges(0).read_offset(), 20);
  EXPECT_EQ(resume2_request.read_ranges(0).read_length(), 10);

  Response r3_response = RangeData(3);
  SetContent(
      *r3_response.mutable_object_data_ranges(0)->mutable_checksummed_data(),
      absl::Cord("klmnopqrst"));
  reads3.Complete(std::move(r3_response));
  EXPECT_THAT(GetNow(std::move(pending3)), IsData("klmnopqrst"));
  EXPECT_THAT(ReadNow(*reader3), VariantWith<Status>(IsOk()));

  tested->Cancel();
  reads3.Cancel();
  finish3_p.set_value(Status{});
}

class BlockingHashFunction : public storage::internal::HashFunction {
 public:
  BlockingHashFunction(promise<void> entered, future<void> release)
      : entered_(std::move(entered)), release_(std::move(release)) {}

  std::string Name() const override { return "blocking"; }
  void Update(std::string_view) override {}
  Status Update(std::int64_t, std::string_view) override { return Status{}; }
  Status Update(std::int64_t, std::string_view, std::uint32_t) override {
    return Pause();
  }
  Status Update(std::int64_t, absl::Cord const&, std::uint32_t) override {
    return Pause();
  }
  storage::internal::HashValues Finish() override { return {}; }

 private:
  Status Pause() {
    if (!entered_once_.exchange(true)) {
      entered_.set_value();
      release_.wait();
    }
    return Status{};
  }

  std::atomic<bool> entered_once_{false};
  promise<void> entered_;
  future<void> release_;
};

struct BlockedDeliveryResumeSetup {
  static constexpr std::string_view kChunk = "abcdefghij";

  ~BlockedDeliveryResumeSetup() { ReleaseAndJoin(); }

  bool StartAndWaitForResume(OpenStreamFactory factory) {
    future<std::optional<Response>> first_read_f = first_read_p.get_future();
    promise<void> delivery_entered_p;
    future<void> delivery_entered = delivery_entered_p.get_future();

    auto stream1 = std::make_unique<MockStream>();
    EXPECT_CALL(*stream1, Write)
        .WillOnce([] { return make_ready_future(true); })
        .WillOnce([] { return make_ready_future(true); })
        .WillOnce([this] { return write3_p.get_future(); });
    EXPECT_CALL(*stream1, Read)
        .WillOnce([&first_read_f] { return std::move(first_read_f); })
        .WillRepeatedly(
            [] { return make_ready_future(std::optional<Response>{}); });
    EXPECT_CALL(*stream1, Finish).WillOnce([this] {
      return finish1_p.get_future();
    });
    EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

    Options options;
    options.set<storage::EnableMultiStreamOptimizationOption>(false);
    tested = std::make_shared<ObjectDescriptorImpl>(
        IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
        std::move(factory), google::storage::v2::BidiReadObjectSpec{},
        std::make_shared<OpenStream>(std::move(stream1)), options);
    tested->Start(Response{});

    reader1 = tested->Read({10, 10});
    reader2 = tested->Read({0, 0});
    cancelled_reader = tested->Read({30, 10});
    ObjectDescriptorImplTestPeer::SetRangeHashFunction(
        *tested, 2,
        std::make_shared<BlockingHashFunction>(
            std::move(delivery_entered_p), release_delivery_p.get_future()));

    Response batch = ParseResponse(kCompleteRangeResponse);
    google::storage::v2::ObjectRangeData* chunk2 =
        batch.add_object_data_ranges();
    chunk2->set_range_end(false);
    chunk2->mutable_read_range()->set_read_id(2);
    chunk2->mutable_read_range()->set_read_offset(0);
    SetContent(*chunk2->mutable_checksummed_data(), absl::Cord(kChunk));

    on_read_thread = std::thread([this, b = std::move(batch)]() mutable {
      first_read_p.set_value(std::move(b));
    });
    std::chrono::steady_clock::time_point const delivery_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!delivery_entered.is_ready()) {
      if (std::chrono::steady_clock::now() >= delivery_deadline) {
        ReleaseAndJoin();
        ADD_FAILURE() << "Timed out waiting for ApplyReadChunk() to pause";
        return false;
      }
      std::this_thread::yield();
    }

    // Trigger `Resume()` while `ApplyReadChunk()` holds `active_deliveries ==
    // 1`, then wait until `Resume()` is suspended in `delivery_cv_.wait()`.
    resume_thread = std::thread([this] {
      write3_p.set_value(false);
      finish1_p.set_value(TransientError());
    });
    std::chrono::steady_clock::time_point const resume_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ObjectDescriptorImplTestPeer::TryIsResuming(*tested)) {
      if (std::chrono::steady_clock::now() >= resume_deadline) {
        ReleaseAndJoin();
        ADD_FAILURE() << "Timed out waiting for Resume() to set resuming";
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }

  void ReleaseAndJoin() {
    if (!released) {
      released = true;
      release_delivery_p.set_value();
    }
    if (on_read_thread.joinable()) on_read_thread.join();
    if (resume_thread.joinable()) resume_thread.join();
  }

  promise<std::optional<Response>> first_read_p;
  promise<bool> write3_p;
  promise<Status> finish1_p;
  promise<void> release_delivery_p;
  bool released = false;
  std::shared_ptr<ObjectDescriptorImpl> tested;
  std::unique_ptr<storage::AsyncReaderConnection> reader1;
  std::unique_ptr<storage::AsyncReaderConnection> reader2;
  std::unique_ptr<storage::AsyncReaderConnection> cancelled_reader;
  std::thread on_read_thread;
  std::thread resume_thread;
};

/// @test Concurrent `OnRead()`, `Resume()`, `Read()`, and `Cancel()` calls
/// synchronize on `delivery_cv_`, never send a range added during the wait
/// twice, and clear `cancelled_read_ids` after the wait so ranges cancelled
/// during the wait do not leak onto the replacement stream.
TEST(ObjectDescriptorImpl, ConcurrentOnReadResumeAndReadDoNotDuplicateRange) {
  promise<Status> finish2_p;
  promise<std::optional<Response>> read2_p;
  std::mutex capture_mu;
  Request resume_request;
  std::vector<std::int64_t> stream2_written_ids;

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write)
      .WillRepeatedly([&capture_mu, &stream2_written_ids](Request const& req,
                                                          grpc::WriteOptions) {
        std::lock_guard<std::mutex> lk(capture_mu);
        for (google::storage::v2::ReadRange const& r : req.read_ranges()) {
          stream2_written_ids.push_back(r.read_id());
        }
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream2, Read).WillOnce([&read2_p] {
    return read2_p.get_future();
  });
  EXPECT_CALL(*stream2, Finish).WillOnce([&finish2_p] {
    return finish2_p.get_future();
  });
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::lock_guard<std::mutex> lk(capture_mu);
    resume_request = req;
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  BlockedDeliveryResumeSetup setup;
  ASSERT_TRUE(setup.StartAndWaitForResume(factory.AsStdFunction()));

  // Cancel sent `cancelled_reader` (read_id=3) and enqueue `reader4`
  // (read_id=4) while `Resume()` is waiting on `delivery_cv_`, then release
  // delivery so `Resume()` wakes up, clears `next_request` and
  // `cancelled_read_ids`, and builds the reopen request with `reader2` (at
  // offset `kChunk.size()`) and `reader4`.
  setup.cancelled_reader->Cancel();
  std::unique_ptr<storage::AsyncReaderConnection> reader4 =
      setup.tested->Read({20, 10});
  EXPECT_THAT(ObjectDescriptorImplTestPeer::QueuedReadIds(*setup.tested),
              ElementsAre(4));
  setup.ReleaseAndJoin();

  EXPECT_THAT(ReadNow(*setup.reader1), IsData("0123456789"));
  EXPECT_THAT(ReadNow(*setup.reader1), VariantWith<Status>(IsOk()));
  EXPECT_THAT(ReadNow(*setup.cancelled_reader), IsCancelled());
  ASSERT_THAT(reader4, NotNull());
  EXPECT_THAT(stream2_written_ids, IsEmpty());
  using ::testing::Property;
  using ReadRangeProto = google::storage::v2::ReadRange;
  EXPECT_THAT(
      resume_request.read_ranges(),
      ::testing::UnorderedElementsAre(
          AllOf(Property(&ReadRangeProto::read_id, 2),
                Property(&ReadRangeProto::read_offset,
                         static_cast<std::int64_t>(
                             BlockedDeliveryResumeSetup::kChunk.size()))),
          AllOf(Property(&ReadRangeProto::read_id, 4),
                Property(&ReadRangeProto::read_offset, 20),
                Property(&ReadRangeProto::read_length, 10))));
  EXPECT_THAT(ReadNow(*setup.reader2),
              IsData(BlockedDeliveryResumeSetup::kChunk));

  // `cancelled_reader` (read_id=3) was cancelled during the wait and omitted
  // from the reopen request, so `Resume()` cleared `cancelled_read_ids` after
  // the wait and `PartialFailure(3)` must not match on `stream2`.
  read2_p.set_value(std::nullopt);
  finish2_p.set_value(PartialFailure(3));
  EXPECT_FALSE(setup.tested->IsOpen());
  EXPECT_THAT(ReadNow(*setup.reader2),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  EXPECT_THAT(ReadNow(*reader4),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
}

/// @test Cancelling the descriptor while `Resume()` waits on `delivery_cv_`
/// prevents reopening a replacement stream after delivery finishes.
TEST(ObjectDescriptorImpl, CancelDescriptorWhileResumeWaitsSkipsReopen) {
  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  BlockedDeliveryResumeSetup setup;
  ASSERT_TRUE(setup.StartAndWaitForResume(factory.AsStdFunction()));
  setup.tested->Cancel();
  setup.ReleaseAndJoin();

  EXPECT_FALSE(setup.tested->IsOpen());
}

class EvictedPrewarmedRangeTrackingTest
    : public ::testing::TestWithParam<bool> {};

/// @test A pre-warmed range evicted by pacing before `range_end` stays tracked
/// in `cancelled_read_ids`; eviction on `range_end=true` clears it.
TEST_P(EvictedPrewarmedRangeTrackingTest, TracksEvictionUntilRangeEnd) {
  bool const send_range_end = GetParam();
  ParkedReads reads1;
  ParkedReads reads2;
  promise<Status> finish1_p;
  promise<Status> finish2_p;
  Request resume_request;
  MockFactory factory;
  if (send_range_end) {
    EXPECT_CALL(factory, Call).Times(0);
  } else {
    EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
      resume_request = req;
      return make_ready_future(make_status_or(
          OpenStreamResult{MakeParkedStream(reads2, finish2_p), Response{}}));
    });
  }

  Options options;
  options.set<ReadRangesOption>({{0, 15}});
  options.set<PreWarmBufferLimitOption>(5);
  std::shared_ptr<ObjectDescriptorImpl> tested = MakeSingleStreamDescriptor(
      reads1, finish1_p, factory.AsStdFunction(), options);
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({20, 20});

  Response response = RangeData(1);
  response.mutable_object_data_ranges(0)->set_range_end(send_range_end);
  SetContent(
      *response.mutable_object_data_ranges(0)->mutable_checksummed_data(),
      absl::Cord("0123456789abcde"));
  reads1.Complete(std::move(response));

  reads1.Cancel();
  finish1_p.set_value(PartialFailure(1));
  if (send_range_end) {
    EXPECT_THAT(ReadNow(*reader2),
                VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
    EXPECT_FALSE(tested->IsOpen());
    return;
  }

  ASSERT_EQ(resume_request.read_ranges_size(), 1);
  EXPECT_EQ(resume_request.read_ranges(0).read_id(), 2);
  EXPECT_EQ(resume_request.read_ranges(0).read_offset(), 20);
  EXPECT_EQ(resume_request.read_ranges(0).read_length(), 20);
  tested->Cancel();
  reads2.Cancel();
  finish2_p.set_value(Status{});
}

INSTANTIATE_TEST_SUITE_P(ObjectDescriptorImpl,
                         EvictedPrewarmedRangeTrackingTest, ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "ClearedOnRangeEnd"
                                             : "TrackedBeforeRangeEnd";
                         });

class BidiReadObjectErrorMultiRangeTest
    : public ::testing::TestWithParam<bool> {};

/// @test A `BidiReadObjectError` carrying multiple range errors notifies each
/// range with its own status (tolerating a callback cancelling a sibling range)
/// and resumes only healthy siblings.
TEST_P(BidiReadObjectErrorMultiRangeTest, NotifiesRangesAndResumesHealthy) {
  bool const cancel_reader2_in_callback = GetParam();
  ParkedReads reads1;
  ParkedReads reads2;
  promise<Status> finish1_p;
  promise<Status> finish2_p;
  Request resume_request;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    resume_request = req;
    return make_ready_future(make_status_or(
        OpenStreamResult{MakeParkedStream(reads2, finish2_p), Response{}}));
  });

  std::shared_ptr<ObjectDescriptorImpl> tested = MakeSingleStreamDescriptor(
      reads1, finish1_p, factory.AsStdFunction(), Options{});
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({10, 10});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({20, 10});

  future<ReadResponse> pending1 = reader1->Read();
  if (cancel_reader2_in_callback) {
    pending1 = pending1.then([&reader2](future<ReadResponse> f) {
      reader2->Cancel();
      return f.get();
    });
  }
  future<ReadResponse> pending2 = reader2->Read();

  reads1.Cancel();
  finish1_p.set_value(MultiRangePartialFailure({
      {1, grpc::StatusCode::PERMISSION_DENIED, "denied"},
      {2, grpc::StatusCode::OUT_OF_RANGE, "out of range"},
  }));

  EXPECT_THAT(
      GetNow(std::move(pending1)),
      VariantWith<Status>(StatusIs(StatusCode::kPermissionDenied, "denied")));
  if (cancel_reader2_in_callback) {
    EXPECT_THAT(GetNow(std::move(pending2)), IsCancelled());
  } else {
    EXPECT_THAT(
        GetNow(std::move(pending2)),
        VariantWith<Status>(StatusIs(StatusCode::kOutOfRange, "out of range")));
  }
  ASSERT_EQ(resume_request.read_ranges_size(), 1);
  EXPECT_EQ(resume_request.read_ranges(0).read_id(), 3);
  EXPECT_EQ(resume_request.read_ranges(0).read_offset(), 20);
  EXPECT_EQ(resume_request.read_ranges(0).read_length(), 10);

  tested->Cancel();
  reads2.Cancel();
  finish2_p.set_value(Status{});
}

INSTANTIATE_TEST_SUITE_P(ObjectDescriptorImpl,
                         BidiReadObjectErrorMultiRangeTest, ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "CallbackCancelsSibling"
                                             : "DistinctStatuses";
                         });

/// @test Verify `Cancel()` releases the descriptor mutex before cancelling a
/// stream whose deferred `Finish()` completes inline and invokes `OnFinish()`.
TEST_F(ObjectDescriptorImplCancelTest, CancelReleasesMutexBeforeInlineFinish) {
  // If `OnFinish()` did not observe `cancelled_`, the resume policy would
  // trigger a reconnect through `factory_`.
  EXPECT_CALL(factory_, Call).Times(0);

  auto state = std::make_shared<InlineStreamState>();
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillOnce([state](Request const&, grpc::WriteOptions) {
        state->write_promise.emplace();
        return state->write_promise->get_future();
      });
  EXPECT_CALL(*stream, Read).WillRepeatedly([this] {
    return sequencer_.PushBack("Read[1]").then(
        [](future<bool>) -> std::optional<Response> { return std::nullopt; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([state] {
    ++state->finish_count;
    return make_ready_future(TransientError());
  });
  EXPECT_CALL(*stream, Cancel).WillOnce([this, state] {
    ++stream_cancel_count_;
    if (state->write_promise.has_value()) {
      promise<bool> p = std::move(*state->write_promise);
      state->write_promise.reset();
      p.set_value(false);
    }
  });

  StartDescriptor(CompletionQueue(cq_),
                  storage::LimitedErrorCountResumePolicy(1)(),
                  std::move(stream), SingleStreamOptions());
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  future<ReadResponse> pending_read = reader->Read();

  // Fail `Read()` while `Write()` is still pending so `DoFinish()` calls
  // `OpenStream::Finish()` and defers `rpc_->Finish()` with `OnFinish()`
  // attached.
  PopStreamRead("Read[1]").set_value(false);
  ASSERT_EQ(state->finish_count, 0);

  // The inline write completion leaves only the cancellation in flight.
  // `OpenStream::Cancel()` calls `EndOp()` last, triggering the deferred
  // finish.
  tested_->Cancel();

  EXPECT_EQ(stream_cancel_count_, 1);
  EXPECT_EQ(state->finish_count, 1);
  RunCompletionQueue();
  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());
}

/// @test Verify `Cancel()` stays alive through active-range notification even
/// if a stream `Cancel()` callback drops the caller's last `shared_ptr` to the
/// descriptor.
TEST_F(ObjectDescriptorImplCancelTest,
       CancelSurvivesDescriptorDestructionInStreamCancel) {
  auto state = std::make_shared<InlineStreamState>();
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write)
      .WillRepeatedly([](Request const&, grpc::WriteOptions) {
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream, Read).WillOnce([state] { return state->ParkRead(); });
  EXPECT_CALL(*stream, Finish).WillOnce([state] {
    ++state->finish_count;
    return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
  });
  EXPECT_CALL(*stream, Cancel).WillOnce([this, state] {
    ++stream_cancel_count_;
    std::weak_ptr<ObjectDescriptorImpl> const weak = tested_;
    tested_.reset();
    EXPECT_FALSE(weak.expired());
    state->CompleteRead();
  });

  // Give the descriptor sole ownership of a shut-down completion queue so any
  // premature destruction of `*this` during `stream->Cancel()` frees the queue
  // before `Cancel()` calls `RunAsyncOrInline(cq_, ...)`.
  auto local_cq = std::make_shared<FakeCompletionQueueImpl>();
  local_cq->Shutdown();
  std::weak_ptr<FakeCompletionQueueImpl> const weak_cq = local_cq;
  StartDescriptor(CompletionQueue(std::move(local_cq)), NoResume(),
                  std::move(stream), SingleStreamOptions());
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  future<ReadResponse> pending_read = reader->Read();
  std::weak_ptr<ObjectDescriptorImpl> const weak_tested = tested_;
  ASSERT_EQ(tested_.use_count(), 1);

  tested_->Cancel();

  EXPECT_TRUE(weak_tested.expired());
  EXPECT_TRUE(weak_cq.expired());
  EXPECT_EQ(stream_cancel_count_, 1);
  EXPECT_EQ(state->finish_count, 1);
  EXPECT_THAT(GetNow(std::move(pending_read)), IsCancelled());
}

enum class ReadAfterCancelTiming {
  kInsideStreamCancel,
  kAfterReturn,
  kNoPriorReader,
};

struct NewReadAfterCancelCase {
  std::string name;
  ReadAfterCancelTiming timing;
  storage::ObjectDescriptorConnection::ReadParams params;
  bool enable_tracing;
};

struct NewReadAfterCancelState {
  std::unique_ptr<storage::AsyncReaderConnection> new_reader;
  future<ReadResponse> new_read;
  bool ready_at_start = false;
  bool finished = false;
};

class ObjectDescriptorImplCancelNewReadTest
    : public ObjectDescriptorImplCancelTest,
      public ::testing::WithParamInterface<NewReadAfterCancelCase> {};

/// @test Verify new non-prewarmed reads started during or after `Cancel()`
/// complete immediately with `kCancelled` instead of registering on a
/// cancelled stream.
TEST_P(ObjectDescriptorImplCancelNewReadTest, RejectsNewReadWithCancelled) {
  NewReadAfterCancelCase const& test_case = GetParam();
  EXPECT_CALL(factory_, Call).Times(0);

  auto span_catcher = InstallSpanCatcher();
  auto state = std::make_shared<NewReadAfterCancelState>();
  auto start_new_read = [this, params = test_case.params, state] {
    state->new_reader = tested_->Read(params);
    state->new_read = state->new_reader->Read();
    state->ready_at_start =
        state->new_read.valid() && state->new_read.is_ready();
  };

  auto stream = std::make_unique<MockStream>();
  if (test_case.timing == ReadAfterCancelTiming::kNoPriorReader) {
    EXPECT_CALL(*stream, Write).Times(0);
  } else {
    EXPECT_CALL(*stream, Write).WillOnce(Return(make_ready_future(true)));
  }
  EXPECT_CALL(*stream, Read).WillOnce([this] {
    return sequencer_.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([state] {
    state->finished = true;
    return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
  });
  EXPECT_CALL(*stream, Cancel)
      .WillOnce([this, timing = test_case.timing, start_new_read] {
        ++stream_cancel_count_;
        if (timing == ReadAfterCancelTiming::kInsideStreamCancel) {
          start_new_read();
        }
      });

  Options options = SingleStreamOptions();
  if (test_case.enable_tracing) options.set<OpenTelemetryTracingOption>(true);
  StartDescriptor(CompletionQueue(cq_), NoResume(), std::move(stream),
                  std::move(options));

  std::unique_ptr<storage::AsyncReaderConnection> original;
  future<ReadResponse> pending;
  if (test_case.timing != ReadAfterCancelTiming::kNoPriorReader) {
    original = tested_->Read({0, 100});
    pending = original->Read();
    ASSERT_FALSE(pending.is_ready());
  }

  tested_->Cancel();

  ASSERT_EQ(stream_cancel_count_, 1);
  ASSERT_FALSE(tested_->IsOpen());
  ASSERT_EQ(tested_->StreamSize(), 1U);
  PopStreamRead("Read[1]").set_value(false);
  ASSERT_TRUE(state->finished);
  if (test_case.timing == ReadAfterCancelTiming::kNoPriorReader) {
    ASSERT_TRUE(cq_->empty());
  } else {
    ASSERT_FALSE(pending.is_ready());
    ASSERT_EQ(cq_->size(), 1U);
    RunCompletionQueue();
    ASSERT_THAT(GetNow(std::move(pending)), IsCancelled());
    ASSERT_TRUE(cq_->empty());
  }

  if (test_case.timing != ReadAfterCancelTiming::kInsideStreamCancel) {
    start_new_read();
  }

  EXPECT_TRUE(cq_->empty());
  EXPECT_TRUE(state->ready_at_start);
  ASSERT_TRUE(state->new_read.valid());
  EXPECT_THAT(GetNow(std::move(state->new_read)), IsCancelled());
  if (test_case.enable_tracing) {
    // Both the pre-cancel read and the immediately rejected post-cancel read
    // must emit a ReadRange span.
    EXPECT_THAT(span_catcher->GetSpans(),
                ElementsAre(SpanNamed("storage::AsyncConnection::ReadRange"),
                            SpanNamed("storage::AsyncConnection::ReadRange")));
  } else {
    EXPECT_THAT(span_catcher->GetSpans(), IsEmpty());
  }
}

INSTANTIATE_TEST_SUITE_P(
    ObjectDescriptorImpl, ObjectDescriptorImplCancelNewReadTest,
    ::testing::Values(
        NewReadAfterCancelCase{"InsideStreamCancelBounded",
                               ReadAfterCancelTiming::kInsideStreamCancel,
                               {200, 100},
                               /*enable_tracing=*/false},
        NewReadAfterCancelCase{"AfterReturnUnbounded",
                               ReadAfterCancelTiming::kAfterReturn,
                               {200, 0},
                               /*enable_tracing=*/false},
        NewReadAfterCancelCase{"NoPriorReaderTail",
                               ReadAfterCancelTiming::kNoPriorReader,
                               {-100, 0},
                               /*enable_tracing=*/false},
        NewReadAfterCancelCase{"AfterReturnTracingEnabled",
                               ReadAfterCancelTiming::kAfterReturn,
                               {200, 100},
                               /*enable_tracing=*/true}),
    [](::testing::TestParamInfo<NewReadAfterCancelCase> const& info) {
      return info.param.name;
    });

enum class CancelledCacheMissKind {
  kAbsent,
  kEvicted,
  kAlreadyClaimed,
};

struct CancelledCacheMissCase {
  std::string name;
  CancelledCacheMissKind kind;
  storage::ObjectDescriptorConnection::ReadParams params;
  std::string expected_cache_status;
  bool expect_queued_cancel;
};

class ObjectDescriptorImplCancelCacheMissTest
    : public ObjectDescriptorImplCancelTest,
      public ::testing::WithParamInterface<CancelledCacheMissCase> {};

/// @test Verify pre-warmed cache misses (absent, evicted, or already claimed)
/// after `Cancel()` fail immediately with `kCancelled`, preserve tracing cache
/// status, and do not issue a fallback `Write()`.
TEST_P(ObjectDescriptorImplCancelCacheMissTest,
       RejectsMissWithCancelledAndPreservesCacheStatus) {
  CancelledCacheMissCase const& test_case = GetParam();
  EXPECT_CALL(factory_, Call).Times(0);
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Read).WillRepeatedly([this] {
    return sequencer_.PushBack("Read[1]").then(
        [this](future<bool> f) -> std::optional<Response> {
          if (!f.get()) return std::nullopt;
          return std::exchange(next_response_, std::nullopt);
        });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
  });
  EXPECT_CALL(*stream, Cancel).WillOnce([this] { ++stream_cancel_count_; });

  Options options = SingleStreamOptions()
                        .set<ReadRangesOption>({{0, 100}})
                        .set<OpenTelemetryTracingOption>(true);
  if (test_case.kind == CancelledCacheMissKind::kEvicted) {
    options.set<PreWarmBufferLimitOption>(5);
  }
  StartDescriptor(CompletionQueue(cq_), NoResume(), std::move(stream),
                  std::move(options));

  std::unique_ptr<storage::AsyncReaderConnection> claimed_reader;
  future<ReadResponse> claimed_read;
  if (test_case.kind == CancelledCacheMissKind::kEvicted) {
    // Exceed the pacing limit on the final chunk. Evicting the only range
    // mid-transfer would cancel and reopen the stream before `Cancel()`.
    DeliverResponse(PopStreamRead("Read[1]"),
                    std::string{kCompleteRangeResponse});
  }
  if (test_case.kind == CancelledCacheMissKind::kAlreadyClaimed) {
    claimed_reader = tested_->Read({0, 100});
    claimed_read = claimed_reader->Read();
  }

  tested_->Cancel();
  ASSERT_FALSE(sequencer_.empty());
  PopStreamRead("Read[1]").set_value(false);
  if (test_case.expect_queued_cancel) {
    ASSERT_EQ(cq_->size(), 1U);
    RunCompletionQueue();
  }
  if (test_case.kind == CancelledCacheMissKind::kAlreadyClaimed) {
    EXPECT_THAT(GetNow(std::move(claimed_read)), IsCancelled());
  }
  ASSERT_TRUE(cq_->empty());

  auto span_catcher = InstallSpanCatcher();
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read(test_case.params);
  EXPECT_THAT(ReadNow(*reader), IsCancelled());
  EXPECT_TRUE(cq_->empty());
  EXPECT_THAT(
      span_catcher->GetSpans(),
      ElementsAre(AllOf(SpanNamed("storage::AsyncConnection::ReadRange"),
                        SpanHasAttributes(OTelAttribute<std::string>(
                            "gl-cpp.initial-read-ranges.cache-status",
                            test_case.expected_cache_status)))));
}

INSTANTIATE_TEST_SUITE_P(
    ObjectDescriptorImpl, ObjectDescriptorImplCancelCacheMissTest,
    ::testing::Values(CancelledCacheMissCase{"Absent",
                                             CancelledCacheMissKind::kAbsent,
                                             {200, 100},
                                             "MISS",
                                             /*expect_queued_cancel=*/true},
                      CancelledCacheMissCase{"Evicted",
                                             CancelledCacheMissKind::kEvicted,
                                             {0, 100},
                                             "EVICTED",
                                             /*expect_queued_cancel=*/false},
                      CancelledCacheMissCase{
                          "AlreadyClaimed",
                          CancelledCacheMissKind::kAlreadyClaimed,
                          {0, 100},
                          "MISS",
                          /*expect_queued_cancel=*/true}),
    [](::testing::TestParamInfo<CancelledCacheMissCase> const& info) {
      return info.param.name;
    });

struct PrewarmedHitAfterCancelCase {
  std::string name;
  std::string response_text;
  bool expect_queued_cancel;
  bool drain_before_claim;
  StatusCode expected_status;
};

class ObjectDescriptorImplCancelPrewarmedHitTest
    : public ObjectDescriptorImplCancelTest,
      public ::testing::WithParamInterface<PrewarmedHitAfterCancelCase> {};

/// @test Verify claiming an unclaimed pre-warmed range after `Cancel()`
/// preserves buffered data and its terminal status (`kCancelled` via the queued
/// notification if unfinished at cancellation, or `kOk` if already complete),
/// whether claimed before or after the cancellation queue drains.
TEST_P(ObjectDescriptorImplCancelPrewarmedHitTest,
       PreservesBufferedDataAndTerminalStatus) {
  PrewarmedHitAfterCancelCase const& test_case = GetParam();
  StartDescriptor(CompletionQueue(cq_), NoResume(), MakeStream(1),
                  SingleStreamOptions().set<ReadRangesOption>({{0, 100}}));

  DeliverResponse(PopStreamRead("Read[1]"), test_case.response_text);

  tested_->Cancel();
  PopStreamRead("Read[1]").set_value(false);
  EXPECT_EQ(cq_->size(), test_case.expect_queued_cancel ? 1U : 0U);
  if (test_case.drain_before_claim) RunCompletionQueue();

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  EXPECT_THAT(write_stream_ids_, IsEmpty());
  EXPECT_THAT(ReadNow(*reader), IsData("0123456789"));
  if (test_case.expect_queued_cancel && !test_case.drain_before_claim) {
    future<ReadResponse> pending = reader->Read();
    EXPECT_FALSE(pending.is_ready());
    RunCompletionQueue();
    EXPECT_THAT(GetNow(std::move(pending)),
                VariantWith<Status>(StatusIs(test_case.expected_status)));
  } else {
    EXPECT_THAT(ReadNow(*reader),
                VariantWith<Status>(StatusIs(test_case.expected_status)));
  }
  EXPECT_TRUE(cq_->empty());
}

INSTANTIATE_TEST_SUITE_P(
    ObjectDescriptorImpl, ObjectDescriptorImplCancelPrewarmedHitTest,
    ::testing::Values(
        PrewarmedHitAfterCancelCase{
            "Partial", std::string{kPartialRangeResponse},
            /*expect_queued_cancel=*/true, /*drain_before_claim=*/true,
            StatusCode::kCancelled},
        PrewarmedHitAfterCancelCase{
            "PartialBeforeNotification", std::string{kPartialRangeResponse},
            /*expect_queued_cancel=*/true, /*drain_before_claim=*/false,
            StatusCode::kCancelled},
        PrewarmedHitAfterCancelCase{
            "Complete", std::string{kCompleteRangeResponse},
            /*expect_queued_cancel=*/false, /*drain_before_claim=*/false,
            StatusCode::kOk}),
    [](::testing::TestParamInfo<PrewarmedHitAfterCancelCase> const& info) {
      return info.param.name;
    });

/// @test Verify `Read()` keeps returning `kFailedPrecondition` when all streams
/// already failed permanently before `Cancel()` was called.
TEST_F(ObjectDescriptorImplCancelTest,
       ReadAfterAllStreamsFailedThenCancelReturnsFailedPrecondition) {
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).Times(0);
  EXPECT_CALL(*stream, Cancel).Times(0);
  EXPECT_CALL(*stream, Read).WillOnce([this] {
    return sequencer_.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([] {
    return make_ready_future(PermanentError());
  });

  StartDescriptor(CompletionQueue(cq_), NoResume(), std::move(stream),
                  SingleStreamOptions());
  PopStreamRead("Read[1]").set_value(false);
  ASSERT_EQ(tested_->StreamSize(), 0U);

  tested_->Cancel();

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested_->Read({0, 100});
  EXPECT_THAT(ReadNow(*reader),
              VariantWith<Status>(StatusIs(StatusCode::kFailedPrecondition)));
}

class CancelWithOpeningStreamTest : public ObjectDescriptorImplCancelTest,
                                    public ::testing::WithParamInterface<bool> {
};

/// @test A range waiting for a stream to open is cancelled even if the last
/// established stream has failed. A new read must not join the pending open.
TEST_P(CancelWithOpeningStreamTest, CancelsParkedRangeAndRejectsNewRead) {
  bool const established = GetParam();
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Write).WillOnce(Return(make_ready_future(true)));
  EXPECT_CALL(*stream, Read).WillOnce([this] {
    return sequencer_.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream, Finish)
      .WillOnce(Return(make_ready_future(PermanentError())));
  if (established) {
    EXPECT_CALL(*stream, Cancel).WillOnce([this] {
      ++stream_cancel_count_;
      std::unique_ptr<storage::AsyncReaderConnection> reader =
          tested_->Read({300, 100});
      EXPECT_THAT(ReadNow(*reader), IsCancelled());
    });
  } else {
    EXPECT_CALL(*stream, Cancel).Times(0);
  }
  EXPECT_CALL(factory_, Call).WillOnce([this](Request const&) {
    return sequencer_.PushBack("Factory").then([](future<bool>) {
      return StatusOr<OpenStreamResult>(PermanentError());
    });
  });
  StartDescriptor(
      CompletionQueue(cq_), NoResume(), std::move(stream),
      Options{}.set<storage::EnableMultiStreamOptimizationOption>(true));
  ASSERT_FALSE(sequencer_.empty());
  promise<bool> read = PopStreamRead("Read[1]");
  std::unique_ptr<storage::AsyncReaderConnection> first =
      tested_->Read({0, 100});
  future<ReadResponse> first_read = first->Read();
  tested_->MakeSubsequentStream();
  ASSERT_FALSE(sequencer_.empty());
  std::pair<promise<bool>, std::string> opening = sequencer_.PopFrontWithName();
  ASSERT_EQ(opening.second, "Factory");
  std::unique_ptr<storage::AsyncReaderConnection> parked =
      tested_->Read({100, 200});
  future<ReadResponse> parked_read = parked->Read();
  if (!established) {
    read.set_value(false);
    ASSERT_TRUE(first_read.is_ready());
    // Only the opening placeholder keeps the descriptor open.
    ASSERT_EQ(tested_->StreamSize(), 0U);
    ASSERT_TRUE(tested_->IsOpen());
  }
  ASSERT_FALSE(parked_read.is_ready());

  tested_->Cancel();

  EXPECT_FALSE(tested_->IsOpen());
  EXPECT_EQ(sequencer_.CancelCount("Factory"), 1U);
  EXPECT_EQ(stream_cancel_count_, established ? 1 : 0);
  EXPECT_EQ(first_read.is_ready(), !established);
  EXPECT_FALSE(parked_read.is_ready());
  ASSERT_EQ(cq_->size(), 1U);
  RunCompletionQueue();
  EXPECT_THAT(GetNow(std::move(parked_read)), IsCancelled());
  StatusCode const first_status =
      established ? StatusCode::kCancelled : PermanentError().code();
  EXPECT_THAT(GetNow(std::move(first_read)),
              VariantWith<Status>(StatusIs(first_status)));
  if (established) {
    read.set_value(false);
  } else {
    // The placeholder stays in `stream_manager_` after `Cancel()`, so a later
    // read fails with `kCancelled` rather than "all streams failed".
    std::unique_ptr<storage::AsyncReaderConnection> reader =
        tested_->Read({300, 100});
    EXPECT_THAT(ReadNow(*reader), IsCancelled());
  }
  opening.first.set_value(false);
  // A late open failure must not change cancellation into a stream failure.
  std::unique_ptr<storage::AsyncReaderConnection> after_failure =
      tested_->Read({400, 100});
  EXPECT_THAT(ReadNow(*after_failure), IsCancelled());
  EXPECT_TRUE(cq_->empty());
}

/// @test Verify `DoRead()` does not start a new stream `Read()` when `OnRead()`
/// delivers a response after `Cancel()` released `mu_` and before that stream's
/// `Cancel()` runs, while `Cancel()` still drives `Finish()` cleanly.
TEST_F(ObjectDescriptorImplCancelTest,
       CancelPreventsNewReadFromOnReadBeforeStreamCancel) {
  auto state1 = std::make_shared<InlineStreamState>();
  auto state2 = std::make_shared<InlineStreamState>();

  auto on_cancel = [this](InlineStreamState& current,
                          InlineStreamState& other) {
    if (stream_cancel_count_ == 1) {
      // Whichever stream is cancelled first, the other can still receive a
      // response before its own `Cancel()` runs.
      EXPECT_EQ(tested_->StreamSize(), 2U);
      ASSERT_EQ(other.request.read_ranges_size(), 1);
      google::storage::v2::ReadRange const& range =
          other.request.read_ranges(0);
      other.CompleteRead(
          RangeChunk(range.read_id(), range.read_offset(), "0123456789"));
      current.CompleteRead();
      return;
    }
    // The response must neither start a second read nor finish the stream.
    EXPECT_FALSE(current.read_promise.has_value());
    EXPECT_EQ(current.finish_count, 0);
  };
  std::unique_ptr<MockStream> stream1 = MakeInlineReadStream(
      1, state1, [on_cancel, state1, state2] { on_cancel(*state1, *state2); });
  std::unique_ptr<MockStream> stream2 = MakeInlineReadStream(
      2, state2, [on_cancel, state1, state2] { on_cancel(*state2, *state1); });

  std::shared_ptr<OpenStream> open_stream2 =
      std::make_shared<OpenStream>(std::move(stream2));
  EXPECT_CALL(factory_, Call).WillOnce([open_stream2](Request const&) {
    return make_ready_future(
        make_status_or(OpenStreamResult{open_stream2, Response{}}));
  });

  StartDescriptor(
      CompletionQueue(cq_), NoResume(), std::move(stream1),
      Options{}.set<storage::EnableMultiStreamOptimizationOption>(true));

  std::unique_ptr<storage::AsyncReaderConnection> first_reader =
      tested_->Read({0, 100});
  tested_->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> second_reader =
      tested_->Read({200, 100});
  EXPECT_THAT(write_stream_ids_, ElementsAre(1, 2));
  future<ReadResponse> first_read = first_reader->Read();
  future<ReadResponse> second_read = second_reader->Read();

  tested_->Cancel();

  EXPECT_EQ(stream_cancel_count_, 2);
  EXPECT_EQ(state1->finish_count, 1);
  EXPECT_EQ(state2->finish_count, 1);
  RunCompletionQueue();
  EXPECT_THAT(GetNow(std::move(first_read)), IsCancelled());
  EXPECT_THAT(GetNow(std::move(second_read)), IsCancelled());
  EXPECT_TRUE(cq_->empty());
}

INSTANTIATE_TEST_SUITE_P(ObjectDescriptorImpl, CancelWithOpeningStreamTest,
                         ::testing::Bool(),
                         [](::testing::TestParamInfo<bool> const& info) {
                           return info.param ? "Established"
                                             : "PlaceholderOnly";
                         });

/// @test A subsequent stream open that fails permanently is discarded cleanly
/// without disturbing the existing stream or stranding subsequent reads.
TEST(ObjectDescriptorImpl, SubsequentStreamFailureDoesNotLeak) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream1, Write)
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream1, Write)
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
          return make_ready_future(true);
        });
  }
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  EXPECT_TRUE(tested->IsOpen());
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  // A follow-up Read() while stream1 is busy must still write to stream1
  // (a leaked empty `opening` placeholder would have claimed and stalled it).
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});
  EXPECT_THAT(reader2, NotNull());

  tested.reset();
  read1.first.set_value(true);
}

/// @test A subsequent stream open that starts while `Cancel()` runs is
/// cancelled without deadlocking, and the stream it opens is closed.
TEST(ObjectDescriptorImpl, SubsequentStreamCancelledDuringFactoryCallIsClosed) {
  AsyncSequencer<bool> sequencer;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).Times(0);
  EXPECT_CALL(*stream2, Write).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  // The descriptor is cancelled after `MakeSubsequentStream()` releases its
  // lock, but before `TrackPendingOpen()` tracks the returned future.
  MockFactory factory;
  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    tested->Cancel();
    return sequencer.PushBack("Factory").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto opening = sequencer.PopFrontWithName();
  EXPECT_EQ(opening.second, "Factory");
  EXPECT_EQ(sequencer.CancelCount("Factory"), 1);

  // The open ignores the cancellation and succeeds.
  opening.first.set_value(true);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
  read1.first.set_value(true);
}

/// @test A Read() issued while a MakeSubsequentStream() open is still pending
/// routes to the new stream once it opens instead of piling onto a busy stream.
TEST(ObjectDescriptorImpl, ReadDuringPendingSubsequentStreamRoutesToNewStream) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
        EXPECT_EQ(request.read_ranges(0).read_length(), 100);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
        EXPECT_EQ(request.read_ranges(0).read_length(), 200);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& request) {
    EXPECT_TRUE(request.read_ranges().empty());
    return sequencer.PushBack("Factory").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  // Keep stream1 busy, start a subsequent stream open, and issue Read() before
  // the factory resolves.
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  auto opening = sequencer.PopFrontWithName();
  EXPECT_EQ(opening.second, "Factory");

  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  // Completing the factory open flushes reader2's range onto stream2.
  opening.first.set_value(true);
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  tested->Cancel();
  read1.first.set_value(false);
  read2.first.set_value(false);
}

/// @test If an async subsequent stream open fails after a Read() attached to
/// its placeholder, the range fails over to a healthy existing stream.
TEST(ObjectDescriptorImpl,
     ReadDuringPendingSubsequentStreamFailsOverOnOpenError) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
          EXPECT_EQ(request.read_ranges(0).read_length(), 100);
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
          EXPECT_EQ(request.read_ranges(0).read_length(), 200);
          return make_ready_future(true);
        });
  }
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&sequencer](Request const&) {
    return sequencer.PushBack("Factory").then([](future<bool>) {
      return StatusOr<OpenStreamResult>(PermanentError());
    });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto opening = sequencer.PopFrontWithName();
  EXPECT_EQ(opening.second, "Factory");

  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});

  // Open failure removes the placeholder and re-routes reader2 onto stream1.
  opening.first.set_value(false);
  EXPECT_TRUE(tested->IsOpen());
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested->Cancel();
  read1.first.set_value(false);
}

/// @test Cancelling the descriptor while a subsequent stream open is pending
/// fails any range attached to the placeholder and closes the late stream.
TEST(ObjectDescriptorImpl, CancelFailsRangesOnOpeningPlaceholder) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write(_, _))
      .WillOnce([](Request const&, grpc::WriteOptions) {
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read).Times(0);
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream2, Cancel).Times(1);
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "cancelled by test"))));
  }

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return sequencer.PushBack("Factory").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  auto cq = std::make_shared<FakeCompletionQueueImpl>();
  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      CompletionQueue(cq), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options,
      [] { return true; });
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto opening = sequencer.PopFrontWithName();
  EXPECT_EQ(opening.second, "Factory");

  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});
  future<storage::AsyncReaderConnection::ReadResponse> pending_read2 =
      reader2->Read();
  EXPECT_FALSE(pending_read2.is_ready());

  tested->Cancel();
  EXPECT_FALSE(pending_read2.is_ready());
  cq->SimulateCompletion(/*ok=*/true);
  ASSERT_TRUE(pending_read2.is_ready());
  EXPECT_THAT(pending_read2.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));

  // Even if the cancelled open finishes with a stream, it is closed unused.
  opening.first.set_value(true);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  tested.reset();
  read1.first.set_value(false);
}

/// @test MakeSubsequentStream() does not open a new stream once all existing
/// streams have failed permanently, keeping IsOpen() false.
TEST(ObjectDescriptorImpl, MakeSubsequentStreamNoOpWhenAllStreamsFailed) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(true);

  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_EQ(finish1.second, "Finish[1]");
  finish1.first.set_value(true);

  EXPECT_FALSE(tested->IsOpen());
  EXPECT_EQ(tested->StreamSize(), std::size_t{0});

  tested->MakeSubsequentStream();
  EXPECT_FALSE(tested->IsOpen());
  EXPECT_EQ(tested->StreamSize(), std::size_t{0});
}

/// @test Interleaved MakeSubsequentStream() calls open separate placeholders so
/// concurrent large reads do not pile onto a busy stream, and once all
/// placeholders are claimed subsequent reads route to the established stream.
TEST(ObjectDescriptorImpl, InterleavedMakeSubsequentStreamRoutesSeparately) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 300);
          return make_ready_future(true);
        });
  }
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 200);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  auto stream3 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream3, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream3, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[3]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream3, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream3, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&](Request const&) {
        return sequencer.PushBack("Factory[2]").then([&stream2](future<bool>) {
          return make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(std::move(stream2)), Response{}});
        });
      })
      .WillOnce([&](Request const&) {
        return sequencer.PushBack("Factory[3]").then([&stream3](future<bool>) {
          return make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(std::move(stream3)), Response{}});
        });
      });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto open2 = sequencer.PopFrontWithName();
  EXPECT_EQ(open2.second, "Factory[2]");

  tested->MakeSubsequentStream();
  auto open3 = sequencer.PopFrontWithName();
  EXPECT_EQ(open3.second, "Factory[3]");

  // Placeholder for Factory[3] is at the front, so reader2 claims it and
  // reader3 claims Factory[2]'s placeholder.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 100});
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({200, 100});
  // Both placeholders are now claimed, so the next read routes to established
  // stream1 immediately rather than queuing onto a claimed placeholder.
  std::unique_ptr<storage::AsyncReaderConnection> reader4 =
      tested->Read({300, 100});

  open2.first.set_value(true);
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  open3.first.set_value(true);
  auto read3 = sequencer.PopFrontWithName();
  EXPECT_EQ(read3.second, "Read[3]");
  EXPECT_EQ(tested->StreamSize(), std::size_t{3});

  tested->Cancel();
  read1.first.set_value(false);
  read2.first.set_value(false);
  read3.first.set_value(false);
}

/// @test If all existing streams fail permanently while a placeholder open is
/// in flight and the open also fails, attached ranges receive the error and
/// IsOpen() becomes false.
TEST(ObjectDescriptorImpl, PlaceholderOpenFailureWhenLastStreamDiedFailsRange) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write(_, _))
      .WillOnce([](Request const&, grpc::WriteOptions) {
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&sequencer](Request const&) {
    return sequencer.PushBack("Factory").then([](future<bool>) {
      return StatusOr<OpenStreamResult>(PermanentError());
    });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto opening = sequencer.PopFrontWithName();
  EXPECT_EQ(opening.second, "Factory");

  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});
  future<storage::AsyncReaderConnection::ReadResponse> pending_read2 =
      reader2->Read();

  // stream1 dies permanently while the placeholder open is still in flight.
  read1.first.set_value(true);
  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_EQ(finish1.second, "Finish[1]");
  finish1.first.set_value(true);
  EXPECT_TRUE(tested->IsOpen());

  // Now the placeholder open fails too; reader2 receives the error and
  // IsOpen() becomes false permanently.
  opening.first.set_value(false);
  ASSERT_TRUE(pending_read2.is_ready());
  EXPECT_THAT(pending_read2.get(),
              VariantWith<Status>(StatusIs(PermanentError().code())));
  EXPECT_FALSE(tested->IsOpen());
  EXPECT_EQ(tested->StreamSize(), std::size_t{0});
}

/// @test An idle established stream is preferred over an unclaimed opening
/// placeholder (first branch of `SelectStreamForRead`).
TEST(ObjectDescriptorImpl,
     ReadPrefersIdleEstablishedStreamOverUnclaimedPlaceholder) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
          return make_ready_future(true);
        });
  }
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&sequencer] {
        return sequencer.PushBack("Read[1a]").then([](future<bool>) {
          Response response;
          auto& range = *response.add_object_data_ranges();
          range.mutable_read_range()->set_read_id(1);
          range.mutable_read_range()->set_read_offset(0);
          range.mutable_read_range()->set_read_length(5);
          range.mutable_checksummed_data()->set_content("hello");
          range.set_range_end(true);
          return std::optional<Response>(std::move(response));
        });
      })
      .WillOnce([&sequencer] {
        return sequencer.PushBack("Read[1b]").then([](future<bool>) {
          return std::optional<Response>{};
        });
      });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return sequencer.PushBack("Factory[2]").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1a = sequencer.PopFrontWithName();
  EXPECT_EQ(read1a.second, "Read[1a]");

  // Make stream1 busy and start an opening placeholder.
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 5});
  tested->MakeSubsequentStream();
  auto open2 = sequencer.PopFrontWithName();
  EXPECT_EQ(open2.second, "Factory[2]");

  // Complete reader1 so stream1 becomes idle while Factory[2] is still pending.
  read1a.first.set_value(true);
  auto read1b = sequencer.PopFrontWithName();
  EXPECT_EQ(read1b.second, "Read[1b]");

  // The next Read() must pick the idle established stream1 over the unclaimed
  // placeholder, so stream2 performs no Write when it opens.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});

  open2.first.set_value(true);
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  tested->Cancel();
  read1b.first.set_value(false);
  read2.first.set_value(false);
}

/// @test A failed opening placeholder fails over its parked ranges to an
/// established stream rather than hopping onto another unclaimed placeholder.
TEST(ObjectDescriptorImpl,
     FailedPlaceholderFailsOverToEstablishedStreamNotAnotherPlaceholder) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
          return make_ready_future(true);
        });
  }
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&](Request const&) {
        return sequencer.PushBack("Factory[2]").then([&stream2](future<bool>) {
          return make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(std::move(stream2)), Response{}});
        });
      })
      .WillOnce([&sequencer](Request const&) {
        return sequencer.PushBack("Factory[3]").then([](future<bool>) {
          return StatusOr<OpenStreamResult>(PermanentError());
        });
      });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto open2 = sequencer.PopFrontWithName();
  EXPECT_EQ(open2.second, "Factory[2]");

  tested->MakeSubsequentStream();
  auto open3 = sequencer.PopFrontWithName();
  EXPECT_EQ(open3.second, "Factory[3]");

  // Factory[3] is at the front, so reader2 claims it while Factory[2] remains
  // unclaimed.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});

  // Failing Factory[3] must fail reader2 over to established stream1, not to
  // the unclaimed Factory[2] placeholder.
  open3.first.set_value(false);

  open2.first.set_value(true);
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  tested->Cancel();
  read1.first.set_value(false);
  read2.first.set_value(false);
}

/// @test A reader cancelled while its range is parked on an opening placeholder
/// is dropped by `Flush()` when the open succeeds and skipped on open failure.
TEST(ObjectDescriptorImpl, ReaderCancelledWhilePlaceholderOpeningIsNotWritten) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write).Times(0);
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return sequencer.PushBack("Factory[2]").then([&stream2](future<bool>) {
      return make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}});
    });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto open2 = sequencer.PopFrontWithName();
  EXPECT_EQ(open2.second, "Factory[2]");

  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});
  reader2->Cancel();
  EXPECT_THAT(reader2->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));

  // Completing Factory[2] must not send the cancelled range on the wire.
  open2.first.set_value(true);
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  // Also check the failure path: a cancelled range parked on a failing
  // placeholder is not migrated onto stream1 or stream2.
  tested->Cancel();
  read1.first.set_value(false);
  read2.first.set_value(false);

  // Separate descriptor to verify failure-path cancellation cleanly.
  AsyncSequencer<bool> seq2;
  auto s1 = std::make_unique<MockStream>();
  EXPECT_CALL(*s1, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
        return make_ready_future(true);
      });
  EXPECT_CALL(*s1, Read).WillOnce([&seq2] {
    return seq2.PushBack("Read[s1]").then([](future<bool>) {
      return std::optional<Response>{};
    });
  });
  EXPECT_CALL(*s1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*s1, Cancel).Times(AtMost(1));

  MockFactory factory2;
  EXPECT_CALL(factory2, Call).WillOnce([&seq2](Request const&) {
    return seq2.PushBack("Factory[s2]").then([](future<bool>) {
      return StatusOr<OpenStreamResult>(PermanentError());
    });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested2 =
      MakeTested(NoResume(), factory2.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(s1)));
  tested2->Start(Response{});
  auto r_s1 = seq2.PopFrontWithName();
  EXPECT_EQ(r_s1.second, "Read[s1]");

  std::unique_ptr<storage::AsyncReaderConnection> active =
      tested2->Read({0, 100});
  tested2->MakeSubsequentStream();
  auto open_s2 = seq2.PopFrontWithName();
  EXPECT_EQ(open_s2.second, "Factory[s2]");

  std::unique_ptr<storage::AsyncReaderConnection> cancelled =
      tested2->Read({200, 300});
  cancelled->Cancel();
  open_s2.first.set_value(false);

  tested2->Cancel();
  r_s1.first.set_value(false);
}

/// @test A read-to-EOF (`length == 0`) parked on an opening placeholder sends
/// `read_length == 0` on both open success and open-failure failover.
TEST(ObjectDescriptorImpl, ReadToEofParkedOnOpeningPlaceholderSendsZeroLength) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
          EXPECT_EQ(request.read_ranges(0).read_length(), 100);
          return make_ready_future(true);
        });
    EXPECT_CALL(*stream1, Write(_, _))
        .WillOnce([](Request const& request, grpc::WriteOptions) {
          EXPECT_EQ(request.read_ranges_size(), 1);
          EXPECT_EQ(request.read_ranges(0).read_offset(), 200);
          EXPECT_EQ(request.read_ranges(0).read_length(), 0);
          return make_ready_future(true);
        });
  }
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Write(_, _))
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
        EXPECT_EQ(request.read_ranges(0).read_length(), 0);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([&](Request const&) {
        return sequencer.PushBack("Factory[2]").then([&stream2](future<bool>) {
          return make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(std::move(stream2)), Response{}});
        });
      })
      .WillOnce([&sequencer](Request const&) {
        return sequencer.PushBack("Factory[3]").then([](future<bool>) {
          return StatusOr<OpenStreamResult>(PermanentError());
        });
      });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto open2 = sequencer.PopFrontWithName();
  EXPECT_EQ(open2.second, "Factory[2]");
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 0});

  tested->MakeSubsequentStream();
  auto open3 = sequencer.PopFrontWithName();
  EXPECT_EQ(open3.second, "Factory[3]");
  std::unique_ptr<storage::AsyncReaderConnection> reader3 =
      tested->Read({200, 0});

  // Fail Factory[3] first while stream1 is the only established stream; reader3
  // fails over to stream1 with read_length == 0.
  open3.first.set_value(false);

  // Then complete Factory[2]; reader2 flushes onto stream2 with
  // read_length == 0.
  open2.first.set_value(true);
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  tested->Cancel();
  read1.first.set_value(false);
  read2.first.set_value(false);
}

/// @test MakeSubsequentStream() uses the dedicated subsequent-stream factory
/// when supplied, while stream resume continues to use the main factory.
TEST(ObjectDescriptorImpl, MakeSubsequentStreamUsesDedicatedFactory) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write(_, _))
      .WillOnce([](Request const&, grpc::WriteOptions) {
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  auto resumed = std::make_unique<MockStream>();
  EXPECT_CALL(*resumed, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[resumed]").then([](future<bool>) {
      return std::optional<Response>{};
    });
  });
  EXPECT_CALL(*resumed, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*resumed, Cancel).Times(AtMost(1));

  MockFactory main_factory;
  EXPECT_CALL(main_factory, Call).WillOnce([&](Request const& request) {
    EXPECT_EQ(request.read_ranges_size(), 1);
    EXPECT_EQ(request.read_ranges(0).read_offset(), 0);
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(resumed)), Response{}}));
  });
  MockFactory subsequent_factory;
  EXPECT_CALL(subsequent_factory, Call).WillOnce([&](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
  });

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  OpenStreamFactories factories;
  factories.make_stream = main_factory.AsStdFunction();
  factories.make_subsequent_stream = subsequent_factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options,
      [] { return true; });
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  // Fail stream1 transiently; resume must call main_factory, not
  // subsequent_factory.
  read1.first.set_value(false);
  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_EQ(finish1.second, "Finish[1]");
  finish1.first.set_value(true);
  auto read_resumed = sequencer.PopFrontWithName();
  EXPECT_EQ(read_resumed.second, "Read[resumed]");

  tested->Cancel();
  read2.first.set_value(false);
  read_resumed.first.set_value(false);
}

/// @test A failed subsequent stream fails over its parked range onto a
/// remaining `resuming` stream when no established non-resuming stream exists.
TEST(ObjectDescriptorImpl, SubsequentStreamFailureFailsOverToResumingStream) {
  AsyncSequencer<bool> sequencer;
  AsyncSequencer<bool> factory_sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return TransientError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto resumed = std::make_unique<MockStream>();
  EXPECT_CALL(*resumed, Write)
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
        EXPECT_EQ(request.read_ranges(0).read_length(), 200);
        return make_ready_future(true);
      });
  EXPECT_CALL(*resumed, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[resumed]").then([](future<bool>) {
      return std::optional<Response>{};
    });
  });
  EXPECT_CALL(*resumed, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*resumed, Cancel).Times(AtMost(1));

  int factory_calls = 0;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([&](Request const&) {
    int const call = ++factory_calls;
    char const* name = call == 1 ? "Factory[resume]" : "Factory[subsequent]";
    return factory_sequencer.PushBack(name).then(
        [&resumed, call](future<bool> f) -> StatusOr<OpenStreamResult> {
          if (call == 1 && f.get()) {
            return make_status_or(OpenStreamResult{
                std::make_shared<OpenStream>(std::move(resumed)), Response{}});
          }
          return PermanentError();
        });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested = MakeTested(
      storage::LimitedErrorCountResumePolicy(1)(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  // Put stream1 into the `resuming` state with its resume open parked.
  read1.first.set_value(false);
  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_EQ(finish1.second, "Finish[1]");
  finish1.first.set_value(true);
  auto resume_open = factory_sequencer.PopFrontWithName();
  EXPECT_EQ(resume_open.second, "Factory[resume]");

  // Open a subsequent placeholder and attach a range to it, then fail the open.
  // Only the `resuming` stream remains, so SelectStreamForFailover() falls back
  // to it; once resumed, the failed-over range must be written to `resumed`.
  tested->MakeSubsequentStream();
  auto subsequent_open = factory_sequencer.PopFrontWithName();
  EXPECT_EQ(subsequent_open.second, "Factory[subsequent]");
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({100, 200});
  subsequent_open.first.set_value(false);

  resume_open.first.set_value(true);
  auto read_resumed = sequencer.PopFrontWithName();
  EXPECT_EQ(read_resumed.second, "Read[resumed]");

  tested->Cancel();
  read_resumed.first.set_value(false);
}

/// @test A failed opening placeholder prefers a busier clean established stream
/// over a less-busy draining sibling.
TEST(ObjectDescriptorImpl,
     SubsequentStreamFailurePrefersCleanOverDrainingEvenWhenBusier) {
  ParkedReads reads1;
  std::vector<Request> stream1_writes;
  ParkedReads reads2;
  std::vector<Request> stream2_writes;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, nullptr, nullptr, &stream2_writes);

  promise<StatusOr<OpenStreamResult>> open3_p;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
    });
    EXPECT_CALL(factory, Call).WillOnce([&open3_p](Request const&) {
      return open3_p.get_future();
    });
  }

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, nullptr, nullptr, &stream1_writes)),
      options);
  tested->Start(Response{});

  // stream1: clean with 2 active ranges.
  std::unique_ptr<storage::AsyncReaderConnection> s1_r1 = tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> s1_r2 =
      tested->Read({10, 10});
  // stream2: draining (1 cancelled range + 1 active range, less busy than
  // stream1).
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> s2_cancelled =
      tested->Read({100, 10});
  std::unique_ptr<storage::AsyncReaderConnection> s2_active =
      tested->Read({110, 10});
  s2_cancelled->Cancel();
  ASSERT_EQ(stream1_writes.size(), 2U);
  ASSERT_EQ(stream2_writes.size(), 2U);

  // Park reader on opening placeholder P3, then fail P3.
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> failover_reader =
      tested->Read({300, 10});
  open3_p.set_value(StatusOr<OpenStreamResult>(PermanentError()));

  ASSERT_EQ(stream1_writes.size(), 3U);
  EXPECT_EQ(stream1_writes.back().read_ranges(0).read_offset(), 300);
  EXPECT_EQ(stream2_writes.size(), 2U);

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
}

/// @test A failed opening placeholder prefers a busier draining established
/// stream over a less-busy reconnecting sibling.
TEST(ObjectDescriptorImpl,
     SubsequentStreamFailurePrefersDrainingOverReconnectingEvenWhenBusier) {
  ParkedReads reads1;
  std::vector<Request> stream1_writes;
  ParkedReads reads2;
  promise<Status> finish2_p;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, &finish2_p, nullptr, nullptr);

  promise<StatusOr<OpenStreamResult>> reopen2_p;
  promise<StatusOr<OpenStreamResult>> open3_p;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
    });
    EXPECT_CALL(factory, Call).WillOnce([&reopen2_p](Request const&) {
      return reopen2_p.get_future();
    });
    EXPECT_CALL(factory, Call).WillOnce([&open3_p](Request const&) {
      return open3_p.get_future();
    });
  }

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, nullptr, nullptr, &stream1_writes)),
      options);
  tested->Start(Response{});

  // stream1: draining with 2 active ranges.
  std::unique_ptr<storage::AsyncReaderConnection> s1_cancelled =
      tested->Read({0, 10});
  std::unique_ptr<storage::AsyncReaderConnection> s1_r1 =
      tested->Read({10, 10});
  std::unique_ptr<storage::AsyncReaderConnection> s1_r2 =
      tested->Read({20, 10});
  s1_cancelled->Cancel();
  // stream2: reconnecting with 1 active range (less busy than stream1).
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> s2_r1 =
      tested->Read({100, 10});
  reads2.Cancel();
  finish2_p.set_value(TransientError());
  ASSERT_EQ(stream1_writes.size(), 3U);

  // Park reader on opening placeholder P3, then fail P3.
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> failover_reader =
      tested->Read({300, 10});
  open3_p.set_value(StatusOr<OpenStreamResult>(PermanentError()));

  ASSERT_EQ(stream1_writes.size(), 4U);
  EXPECT_EQ(stream1_writes.back().read_ranges(0).read_offset(), 300);

  tested->Cancel();
  reads1.Cancel();
  reopen2_p.set_value(StatusOr<OpenStreamResult>(PermanentError()));
}

/// @test A failed opening placeholder prefers a busier reconnecting stream over
/// a less-busy finishing sibling.
TEST(ObjectDescriptorImpl,
     SubsequentStreamFailurePrefersReconnectingOverFinishingEvenWhenBusier) {
  ParkedReads reads1;
  promise<Status> finish1_p;
  std::vector<Request> stream1_writes;
  ParkedReads reads2;
  promise<Status> finish2_p;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, &finish2_p, nullptr, nullptr);
  ParkedReads reads_reopened;
  std::vector<Request> reopened_writes;
  std::unique_ptr<MockStream> stream_reopened =
      MakeParkedMockStream(reads_reopened, nullptr, nullptr, &reopened_writes);

  promise<StatusOr<OpenStreamResult>> reopen2_p;
  promise<StatusOr<OpenStreamResult>> open3_p;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&stream2](Request const&) {
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(std::move(stream2)), Response{}}));
    });
    EXPECT_CALL(factory, Call).WillOnce([&reopen2_p](Request const&) {
      return reopen2_p.get_future();
    });
    EXPECT_CALL(factory, Call).WillOnce([&open3_p](Request const&) {
      return open3_p.get_future();
    });
  }

  class TransientOnlyResumePolicy : public storage::ResumePolicy {
   public:
    std::unique_ptr<storage::ResumePolicy> clone() const override {
      return std::make_unique<TransientOnlyResumePolicy>();
    }
    void OnStartSuccess() override {}
    Action OnFinish(Status const& status) override {
      return status.code() == TransientError().code() ? Action::kContinue
                                                      : Action::kStop;
    }
  };

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), std::make_unique<TransientOnlyResumePolicy>(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, &stream1_writes)),
      options);
  tested->Start(Response{});

  // stream1: finishing with 0 active ranges.
  reads1.Cancel();
  // stream2: reconnecting with 1 active range (busier than stream1).
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> s2_r1 =
      tested->Read({100, 10});
  reads2.Cancel();
  finish2_p.set_value(TransientError());

  // Park reader on opening placeholder P3, then fail P3.
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> failover_reader =
      tested->Read({300, 10});
  open3_p.set_value(StatusOr<OpenStreamResult>(PermanentError()));
  EXPECT_THAT(stream1_writes, IsEmpty());

  // Failing finishing stream1 permanently must not fail failover_reader.
  finish1_p.set_value(PermanentError());
  EXPECT_EQ(tested->StreamSize(), 1U);
  EXPECT_TRUE(tested->IsOpen());

  reopen2_p.set_value(OpenStreamResult{
      std::make_shared<OpenStream>(std::move(stream_reopened)), Response{}});
  ASSERT_EQ(reopened_writes.size(), 1U);
  ASSERT_EQ(reopened_writes[0].read_ranges_size(), 1);
  EXPECT_EQ(reopened_writes[0].read_ranges(0).read_offset(), 300);

  tested->Cancel();
  reads_reopened.Cancel();
}

/// @test A failed opening placeholder prefers a busier opening placeholder over
/// a less-busy finishing established stream.
TEST(ObjectDescriptorImpl,
     SubsequentStreamFailurePrefersOpeningOverFinishingEvenWhenBusier) {
  ParkedReads reads1;
  ParkedReads reads2;
  promise<Status> finish1_p;
  std::vector<Request> writes1;
  std::vector<Request> writes2;
  std::unique_ptr<MockStream> stream2 =
      MakeParkedMockStream(reads2, nullptr, nullptr, &writes2);
  promise<StatusOr<OpenStreamResult>> open2_p;
  promise<StatusOr<OpenStreamResult>> open3_p;
  MockFactory factory;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
      return open2_p.get_future();
    });
    EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
      return open3_p.get_future();
    });
  }
  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, &writes1)),
      options);
  tested->Start(Response{});
  reads1.Cancel();  // stream1: finishing with 0 active ranges.
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> p2_r1 =
      tested->Read({100, 10});  // P2: opening with 1 active range.
  tested->MakeSubsequentStream();
  std::unique_ptr<storage::AsyncReaderConnection> failover_reader =
      tested->Read({300, 10});  // P3: unclaimed opening placeholder.
  open3_p.set_value(StatusOr<OpenStreamResult>(PermanentError()));
  EXPECT_THAT(writes1, IsEmpty());
  finish1_p.set_value(PermanentError());
  EXPECT_EQ(tested->StreamSize(), 0U);
  EXPECT_TRUE(tested->IsOpen());
  open2_p.set_value(OpenStreamResult{
      std::make_shared<OpenStream>(std::move(stream2)), Response{}});
  ASSERT_EQ(writes2.size(), 1U);
  ASSERT_EQ(writes2[0].read_ranges_size(), 2);
  EXPECT_EQ(writes2[0].read_ranges(0).read_offset(), 100);
  EXPECT_EQ(writes2[0].read_ranges(1).read_offset(), 300);
  tested->Cancel();
  reads2.Cancel();
}

/// @test A failed subsequent stream fails over its parked range onto another
/// `opening` placeholder when no established or resuming streams remain.
TEST(ObjectDescriptorImpl,
     SubsequentStreamFailureFailsOverToOpeningPlaceholder) {
  AsyncSequencer<bool> sequencer;
  AsyncSequencer<bool> factory_sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce([&sequencer] {
    return sequencer.PushBack("Finish[1]").then([](future<bool>) {
      return PermanentError();
    });
  });
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream3 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream3, Write)
      .WillOnce([](Request const& request, grpc::WriteOptions) {
        EXPECT_EQ(request.read_ranges_size(), 1);
        EXPECT_EQ(request.read_ranges(0).read_offset(), 100);
        EXPECT_EQ(request.read_ranges(0).read_length(), 200);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream3, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[3]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream3, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream3, Cancel).Times(AtMost(1));

  int factory_calls = 0;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([&](Request const&) {
    int const call = ++factory_calls;
    char const* name = call == 1 ? "Factory[2]" : "Factory[3]";
    return factory_sequencer.PushBack(name).then(
        [&stream3, call](future<bool> f) -> StatusOr<OpenStreamResult> {
          if (call == 2 && f.get()) {
            return make_status_or(OpenStreamResult{
                std::make_shared<OpenStream>(std::move(stream3)), Response{}});
          }
          return PermanentError();
        });
  });

  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  // Keep stream1 busy, create placeholder P2, attach reader2 to P2, then create
  // placeholder P3 (avoiding any P2/P3 tie when reader2 is placed).
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  auto open2 = factory_sequencer.PopFrontWithName();
  EXPECT_EQ(open2.second, "Factory[2]");
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({100, 200});
  tested->MakeSubsequentStream();
  auto open3 = factory_sequencer.PopFrontWithName();
  EXPECT_EQ(open3.second, "Factory[3]");

  // Remove stream1 permanently so only placeholders P2 and P3 remain.
  read1.first.set_value(false);
  auto finish1 = sequencer.PopFrontWithName();
  EXPECT_EQ(finish1.second, "Finish[1]");
  finish1.first.set_value(true);
  EXPECT_THAT(reader1->Read().get(), VariantWith<Status>(Not(IsOk())));

  // Fail P2: SelectStreamForFailover() falls through to P3, and once P3 opens
  // as stream3, reader2's range is written to stream3.
  open2.first.set_value(false);
  open3.first.set_value(true);
  auto read3 = sequencer.PopFrontWithName();
  EXPECT_EQ(read3.second, "Read[3]");

  tested->Cancel();
  read3.first.set_value(false);
}

/// @test Failing over a parked range onto an idle established stream re-arms
/// the failover target's download stall timer.
TEST(ObjectDescriptorImpl,
     SubsequentStreamFailureArmsStallTimerOnFailoverTarget) {
  FakeTimers timers;
  ParkedReads reads;
  AsyncSequencer<bool> factory_sequencer;

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return factory_sequencer.PushBack("Factory[2]")
        .then([](future<bool>) -> StatusOr<OpenStreamResult> {
          return PermanentError();
        });
  });

  Options options = StallTimeoutOptions();
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), NoResume(), factory.AsStdFunction(),
      google::storage::v2::BidiReadObjectSpec{},
      OpenWithStallTimeout(timers.MakeQueue(), reads), options);
  tested->Start(Response{});
  EXPECT_EQ(timers.pending(), std::size_t{0});

  // Make stream1 busy, open placeholder P2, and park reader2 on P2.
  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 4});
  EXPECT_EQ(timers.pending(), std::size_t{1});
  tested->MakeSubsequentStream();
  auto open2 = factory_sequencer.PopFrontWithName();
  EXPECT_EQ(open2.second, "Factory[2]");
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      tested->Read({4, 4});

  // Complete reader1 so stream1 becomes idle with no armed stall timer.
  reads.Complete(RangeData(1));
  EXPECT_THAT(reader1->Read().get(), VariantWith<storage::ReadPayload>(_));
  EXPECT_THAT(reader1->Read().get(), VariantWith<Status>(IsOk()));
  EXPECT_EQ(timers.pending(), std::size_t{0});

  // Failing P2 moves reader2 onto idle stream1, which must re-arm stream1's
  // stall timer. Expiring that timer cancels the stalled read.
  open2.first.set_value(false);
  EXPECT_EQ(timers.pending(), std::size_t{1});

  timers.ExpireAll();
  EXPECT_THAT(reader2->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));
  tested.reset();
}

/// @test MakeSubsequentStream() keeps `*this` alive across the unlocked factory
/// call even if the caller drops the last external `shared_ptr` during it.
TEST(ObjectDescriptorImpl,
     MakeSubsequentStreamSurvivesLastOwnerDropDuringFactoryCall) {
  AsyncSequencer<bool> sequencer;
  AsyncSequencer<bool> factory_sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory factory;
  std::shared_ptr<ObjectDescriptorImpl> tested =
      MakeTested(NoResume(), factory.AsStdFunction(),
                 google::storage::v2::BidiReadObjectSpec{},
                 std::make_shared<OpenStream>(std::move(stream1)));
  std::weak_ptr<ObjectDescriptorImpl> weak = tested;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    // Drop the last external owner while `mu_` is unlocked; the local `self`
    // guard in MakeSubsequentStream() must be the sole remaining strong ref.
    tested.reset();
    EXPECT_EQ(weak.use_count(), 1);
    return factory_sequencer.PushBack("Factory").then(
        [](future<bool>) -> StatusOr<OpenStreamResult> {
          return PermanentError();
        });
  });

  tested->Start(Response{});
  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();

  // `MakeSubsequentStream()` completed safely and dropped `self`; finish any
  // parked futures and verify the descriptor is destroyed.
  auto factory_call = factory_sequencer.PopFrontWithName();
  EXPECT_EQ(factory_call.second, "Factory");
  factory_call.first.set_value(false);
  read1.first.set_value(false);
  EXPECT_TRUE(weak.expired());
}

TEST(ObjectDescriptorImpl,
     SubsequentStreamTransientFailureResumesWithStoredRetryToken) {
  using MockResumeFactory =
      ::testing::MockFunction<future<StatusOr<OpenStreamResult>>(
          Request, std::string, bool)>;
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write).WillOnce([](Request const&, grpc::WriteOptions) {
    return make_ready_future(true);
  });
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish)
      .WillOnce(Return(make_ready_future(TransientError())));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory make_stream;
  EXPECT_CALL(make_stream, Call).Times(0);
  MockFactory make_subsequent;
  EXPECT_CALL(make_subsequent, Call).WillOnce([&](Request const&) {
    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                         Response{}, "subseq-tok"}));
  });
  MockResumeFactory make_resume;
  EXPECT_CALL(make_resume, Call(_, Eq("subseq-tok"), true))
      .WillOnce([](Request const&, std::string const&, bool) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });

  OpenStreamFactories factories;
  factories.make_stream = make_stream.AsStdFunction();
  factories.make_subsequent_stream = make_subsequent.AsStdFunction();
  factories.make_resume_stream = make_resume.AsStdFunction();

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(true);
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), std::move(options),
      [] { return true; }, "init-tok");
  tested->Start(Response{});
  std::pair<promise<bool>, std::string> read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      tested->Read({0, 100});
  tested->MakeSubsequentStream();
  std::pair<promise<bool>, std::string> read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");

  read2.first.set_value(false);
  tested->Cancel();
  read1.first.set_value(false);
}

TEST(ObjectDescriptorImpl, ChainedTransientResumesPropagateReturnedRetryToken) {
  using MockResumeFactory =
      ::testing::MockFunction<future<StatusOr<OpenStreamResult>>(
          Request, std::string, bool)>;
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish)
      .WillOnce(Return(make_ready_future(TransientError())));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  auto stream2 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream2, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[2]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream2, Finish)
      .WillOnce(Return(make_ready_future(TransientError())));
  EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));

  MockFactory make_stream;
  EXPECT_CALL(make_stream, Call).Times(0);
  MockResumeFactory make_resume;
  EXPECT_CALL(make_resume, Call(_, Eq("init-tok"), true))
      .WillOnce([&](Request const&, std::string const&, bool) {
        return make_ready_future(make_status_or(
            OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                             Response{}, "resumed-tok"}));
      });
  EXPECT_CALL(make_resume, Call(_, Eq("resumed-tok"), true))
      .WillOnce([](Request const&, std::string const&, bool) {
        return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
      });

  OpenStreamFactories factories;
  factories.make_stream = make_stream.AsStdFunction();
  factories.make_resume_stream = make_resume.AsStdFunction();

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(2)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), Options{},
      [] { return true; }, "init-tok");
  tested->Start(Response{});
  std::pair<promise<bool>, std::string> read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(false);

  std::pair<promise<bool>, std::string> read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");
  read2.first.set_value(false);
}

TEST(ObjectDescriptorImpl, FailedCleanReopenRetainsNewRetryTokenOnRetry) {
  using MockResumeFactory =
      ::testing::MockFunction<future<StatusOr<OpenStreamResult>>(
          Request, std::string, bool)>;
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory make_stream;
  EXPECT_CALL(make_stream, Call).Times(0);
  MockFactory make_clean_resume;
  EXPECT_CALL(make_clean_resume, Call).Times(0);
  ::testing::MockFunction<std::string()> make_retry_token;
  EXPECT_CALL(make_retry_token, Call).WillOnce(Return("reopen-tok"));
  MockResumeFactory make_resume;
  {
    ::testing::InSequence seq;
    EXPECT_CALL(make_resume, Call(_, Eq("reopen-tok"), false))
        .WillOnce([](Request const&, std::string const&, bool) {
          return make_ready_future(
              StatusOr<OpenStreamResult>(TransientError()));
        });
    EXPECT_CALL(make_resume, Call(_, Eq("reopen-tok"), true))
        .WillOnce([](Request const&, std::string const&, bool) {
          return make_ready_future(
              StatusOr<OpenStreamResult>(PermanentError()));
        });
  }

  OpenStreamFactories factories;
  factories.make_stream = make_stream.AsStdFunction();
  factories.make_clean_resume_stream = make_clean_resume.AsStdFunction();
  factories.make_resume_stream = make_resume.AsStdFunction();
  factories.make_retry_token = make_retry_token.AsStdFunction();

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), Options{},
      [] { return true; }, "init-tok");
  tested->Start(Response{});
  std::pair<promise<bool>, std::string> read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(false);
}

TEST(ObjectDescriptorImpl, FailedCleanReopenDoesNotReuseStaleRetryToken) {
  using MockResumeFactory =
      ::testing::MockFunction<future<StatusOr<OpenStreamResult>>(
          Request, std::string, bool)>;
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory make_clean_resume;
  EXPECT_CALL(make_clean_resume, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });
  MockResumeFactory make_resume;
  EXPECT_CALL(make_resume, Call).Times(0);
  MockFactory make_stream;
  EXPECT_CALL(make_stream, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  OpenStreamFactories factories;
  factories.make_stream = make_stream.AsStdFunction();
  factories.make_clean_resume_stream = make_clean_resume.AsStdFunction();
  factories.make_resume_stream = make_resume.AsStdFunction();

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), Options{},
      [] { return true; }, "init-tok");
  tested->Start(Response{});
  std::pair<promise<bool>, std::string> read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(false);
}

TEST(ObjectDescriptorImpl, EmptyResumeStreamFactoryFallsBackToMakeStream) {
  AsyncSequencer<bool> sequencer;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&sequencer] {
    return sequencer.PushBack("Read[1]").then(
        [](future<bool>) { return std::optional<Response>{}; });
  });
  EXPECT_CALL(*stream1, Finish)
      .WillOnce(Return(make_ready_future(TransientError())));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  MockFactory make_stream;
  EXPECT_CALL(make_stream, Call).WillOnce([](Request const&) {
    return make_ready_future(StatusOr<OpenStreamResult>(PermanentError()));
  });

  OpenStreamFactories factories;
  factories.make_stream = make_stream.AsStdFunction();

  auto tested = std::make_shared<ObjectDescriptorImpl>(
      IdleCompletionQueue(), storage::LimitedErrorCountResumePolicy(1)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), Options{},
      [] { return true; }, "init-tok");
  tested->Start(Response{});
  std::pair<promise<bool>, std::string> read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(false);
}

Options BoundedOptions(std::size_t max_streams = 4,
                       std::size_t range_threshold = 4,
                       std::int64_t bytes_threshold = 16 * 1024 * 1024L) {
  return Options{}
      .set<storage::EnableMultiStreamOptimizationOption>(true)
      .set<storage_experimental::MaxStreamsPerDescriptorOption>(max_streams)
      .set<MultiStreamScaleOutRangeThresholdOption>(range_threshold)
      .set<MultiStreamScaleOutBytesThresholdOption>(bytes_threshold);
}

std::shared_ptr<ObjectDescriptorImpl> MakeBoundedDescriptor(
    OpenStreamFactory make_stream, std::unique_ptr<MockStream> primary,
    Options options, std::shared_ptr<BidiStreamBudget> budget,
    std::unique_ptr<storage::ResumePolicy> resume_policy = NoResume(),
    google::storage::v2::BidiReadObjectSpec spec = {},
    std::shared_ptr<internal::SteadyClock> clock =
        std::make_shared<internal::SteadyClock>(),
    CompletionQueue cq = IdleCompletionQueue()) {
  OpenStreamFactories factories;
  factories.make_stream = std::move(make_stream);
  return std::make_shared<ObjectDescriptorImpl>(
      std::move(cq), std::move(resume_policy), std::move(factories),
      std::move(spec), std::make_shared<OpenStream>(std::move(primary)),
      std::move(options), std::function<bool()>{}, std::move(budget),
      std::move(clock));
}

Response RangeEndChunk(std::int64_t read_id, std::int64_t read_offset,
                       std::string_view content, bool range_end = true) {
  Response resp;
  auto* d = resp.add_object_data_ranges();
  d->mutable_read_range()->set_read_id(read_id);
  d->mutable_read_range()->set_read_offset(read_offset);
  d->mutable_read_range()->set_read_length(
      static_cast<std::int64_t>(content.size()));
  d->mutable_checksummed_data()->set_content(std::string(content));
  d->set_range_end(range_end);
  return resp;
}

TEST(ObjectDescriptorImpl, BoundedScaleOutOnRangeCountPiggybacksInitialRange) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::vector<Request> writes1;
  std::vector<Request> writes2;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    // 5th read must be piggybacked in initial_request (1-RTT scale-out).
    EXPECT_EQ(req.read_ranges_size(), 1);
    EXPECT_EQ(req.read_ranges(0).read_offset(), 400);
    EXPECT_EQ(req.read_ranges(0).read_length(), 100);
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(MakeParkedMockStream(
                             reads2, nullptr, nullptr, &writes2)),
                         RangeEndChunk(piggybacked_id, 400, "hello")}));
  });

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(),
      MakeParkedMockStream(reads1, nullptr, nullptr, &writes1),
      BoundedOptions(4, 4), budget);
  tested->Start(Response{});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  // First 4 reads stay on stream1.
  std::vector<std::unique_ptr<storage::AsyncReaderConnection>> readers;
  readers.reserve(4);
  for (int i = 0; i < 4; ++i) readers.push_back(tested->Read({i * 100, 100}));
  EXPECT_EQ(writes1.size(), std::size_t{4});
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  // 5th read sees stream1 saturated (4 >= 4) and scales out via 1-RTT open.
  std::unique_ptr<storage::AsyncReaderConnection> r5 = tested->Read({400, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(budget->in_use(), std::size_t{2});
  // Piggybacked range must NOT be sent a second time via Write().
  EXPECT_THAT(writes2, IsEmpty());

  auto chunk = r5->Read().get();
  ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));
  EXPECT_THAT(std::get<storage::ReadPayload>(chunk).contents(),
              ElementsAre("hello"));
  EXPECT_THAT(r5->Read().get(), VariantWith<Status>(IsOk()));

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl, BoundedScaleOutOnUnreadByteBacklog) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    EXPECT_EQ(req.read_ranges_size(), 1);
    EXPECT_EQ(req.read_ranges(0).read_offset(), 0);
    EXPECT_EQ(req.read_ranges(0).read_length(), 1024);
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
        Response{}}));
  });

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(), MakeParkedMockStream(reads1),
      BoundedOptions(4, 4, 16 * 1024 * 1024L), budget);
  tested->Start(Response{});

  // Single 16 MiB read saturates stream1 by unread bytes (1 < 4 ranges).
  auto r1 = tested->Read({0, 16 * 1024 * 1024L});
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  // Second small read immediately scales out to stream2.
  auto r2 = tested->Read({0, 1024});
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl, ConnectionBudgetCapsSecondaryStreamsAcrossHandles) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);

  MockFactory factory1;
  EXPECT_CALL(factory1, Call).Times(0);
  MockFactory factory2;
  EXPECT_CALL(factory2, Call).Times(0);

  auto desc1 = MakeBoundedDescriptor(factory1.AsStdFunction(),
                                     MakeParkedMockStream(reads1),
                                     BoundedOptions(4, 2), budget);
  desc1->Start(Response{});

  auto desc2 = MakeBoundedDescriptor(factory2.AsStdFunction(),
                                     MakeParkedMockStream(reads2),
                                     BoundedOptions(4, 2), budget);
  desc2->Start(Response{});
  EXPECT_EQ(budget->in_use(), std::size_t{2});
  EXPECT_TRUE(budget->IsUnderPressure());

  auto r1 = desc1->Read({0, 100});
  auto r2 = desc1->Read({100, 100});
  auto r3 = desc1->Read({200, 100});
  desc1->MakeSubsequentStream();
  EXPECT_EQ(desc1->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  desc1->Cancel();
  desc2->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  desc1.reset();
  desc2.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl, PermanentFinishReleasesBudgetLeaseBeforeNotifying) {
  ParkedReads reads1;
  ParkedReads reads2;
  ParkedReads reads_secondary;
  promise<Status> finish2_p;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);

  MockFactory factory1;
  EXPECT_CALL(factory1, Call).WillOnce([&](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads_secondary)),
        Response{}}));
  });
  MockFactory factory2;
  EXPECT_CALL(factory2, Call).Times(0);

  auto desc1 = MakeBoundedDescriptor(factory1.AsStdFunction(),
                                     MakeParkedMockStream(reads1),
                                     BoundedOptions(4, 1), budget);
  desc1->Start(Response{});

  auto desc2 = MakeBoundedDescriptor(
      factory2.AsStdFunction(),
      MakeParkedMockStream(reads2, &finish2_p, nullptr, nullptr),
      BoundedOptions(4, 1), budget);
  desc2->Start(Response{});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  auto r1 = desc1->Read({0, 100});
  auto r2 = desc2->Read({0, 100});

  bool callback_ran = false;
  std::unique_ptr<storage::AsyncReaderConnection> r1_second;
  auto r2_done = r2->Read().then([&](auto f) {
    callback_ran = true;
    EXPECT_THAT(f.get(), VariantWith<Status>(PermanentError()));
    // Budget lease must already be released under `mu_` before range callbacks.
    EXPECT_EQ(budget->in_use(), std::size_t{1});
    // desc1 can immediately claim the freed slot for a secondary stream.
    r1_second = desc1->Read({100, 100});
    EXPECT_EQ(desc1->StreamSize(), std::size_t{2});
    EXPECT_EQ(budget->in_use(), std::size_t{2});
  });

  reads2.Cancel();
  finish2_p.set_value(PermanentError());
  r2_done.get();
  EXPECT_TRUE(callback_ran);

  // Destroying desc2 must not double-decrement the already-released lease.
  desc2.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  desc1->Cancel();
  reads1.Cancel();
  reads_secondary.Cancel();
  desc1.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl, PiggybackedScaleOutFailoverAndBackoff) {
  ParkedReads reads1;
  std::vector<Request> writes1;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([](Request const& req) {
    EXPECT_EQ(req.read_ranges_size(), 1);
    return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
  });

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(),
      MakeParkedMockStream(reads1, nullptr, nullptr, &writes1),
      BoundedOptions(4, 2), budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});
  // Backoff suppresses an immediate retry on the 4th read.
  auto r4 = tested->Read({300, 100});

  std::vector<std::int64_t> written_ids;
  for (auto const& req : writes1) {
    for (auto const& rr : req.read_ranges()) {
      written_ids.push_back(rr.read_id());
    }
  }
  EXPECT_THAT(written_ids, ElementsAre(1, 2, 3, 4));

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     PiggybackedScaleOutFailoverUpdatesTargetUnreadBytesForNextRead) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::vector<Request> writes1;
  std::vector<Request> writes2;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      // 1st scale-out succeeds -> stream2 carries 1000 unread bytes.
      .WillOnce([&](Request const&) {
        return make_ready_future(make_status_or(
            OpenStreamResult{std::make_shared<OpenStream>(MakeParkedMockStream(
                                 reads2, nullptr, nullptr, &writes2)),
                             Response{}}));
      })
      // 2nd scale-out fails -> 900-byte r3 fails over to stream1 (lighter than
      // stream2's 1000 bytes), pushing stream1 to 1400 > stream2's 1000.
      .WillOnce([](Request const&) {
        return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
      });

  // Thresholds: 1 range OR 5000 bytes.
  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(),
      MakeParkedMockStream(reads1, nullptr, nullptr, &writes1),
      BoundedOptions(4, 1, 5000), budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 500});     // stream1: 500 bytes
  auto r2 = tested->Read({500, 1000});  // stream2 (piggybacked): 1000 bytes
  auto r3 =
      tested->Read({1500, 900});  // scale-out fails -> stream1: 1400 bytes
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  ASSERT_EQ(writes1.size(), std::size_t{2});
  std::int64_t const r3_id = writes1[1].read_ranges(0).read_id();

  // Backoff suppresses another scale-out; fallback routing must see stream1's
  // updated 1400 unread bytes > stream2's 1000 and route r4 to stream2.
  auto r4 = tested->Read({2400, 100});
  ASSERT_EQ(writes2.size(), std::size_t{1});
  EXPECT_EQ(writes2[0].read_ranges(0).read_offset(), 2400);

  // Confirm failed-over r3 receives its data on stream1.
  reads1.Complete(RangeEndChunk(r3_id, 1500, "failover-ok"));
  auto chunk = r3->Read().get();
  ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));
  EXPECT_THAT(std::get<storage::ReadPayload>(chunk).contents(),
              ElementsAre("failover-ok"));

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl,
     PiggybackedScaleOutRangeErrorFailsMatchedRangeWithoutBackoff) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::vector<Request> writes1;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce([](Request const& req) {
        EXPECT_EQ(req.read_ranges_size(), 1);
        return make_ready_future(StatusOr<OpenStreamResult>(
            PartialFailure(req.read_ranges(0).read_id())));
      })
      // Because the failure was a per-range error, backoff must NOT be armed so
      // the next read can scale out immediately.
      .WillOnce([&](Request const& req) {
        EXPECT_EQ(req.read_ranges_size(), 1);
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
            Response{}}));
      });

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(),
      MakeParkedMockStream(reads1, nullptr, nullptr, &writes1),
      BoundedOptions(4, 1), budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({999999, 100});  // triggers range-error open failure
  EXPECT_THAT(r2->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  // r2 must NOT have been replayed onto stream1, and stream1 stays healthy.
  EXPECT_EQ(writes1.size(), std::size_t{1});
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  // Next read scales out immediately (no backoff was armed).
  auto r3 = tested->Read({100, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  // Verify healthy sibling r1 still delivers data.
  reads1.Complete(RangeEndChunk(1, 0, "ok"));
  auto chunk = r1->Read().get();
  ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl,
     ScaleOutBackoffUsesClockDoublesToCapAndResetsOnSuccess) {
  ParkedReads reads1;
  ParkedReads reads2;
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(FakeSteadyClock::time_point{std::chrono::seconds{1000}});
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  int open_attempts = 0;
  bool fail_opens = true;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillRepeatedly([&](Request const&) {
    ++open_attempts;
    if (fail_opens) {
      return make_ready_future(StatusOr<OpenStreamResult>(TransientError()));
    }
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
        Response{}}));
  });

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(), MakeParkedMockStream(reads1),
      BoundedOptions(4, 1), budget, NoResume(), {}, clock);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  // Expected backoff sequence after each failure: 1, 2, 4, 8, 16, 32, 60, 60.
  std::vector<int> const expected_backoffs = {1, 2, 4, 8, 16, 32, 60, 60};
  std::vector<std::unique_ptr<storage::AsyncReaderConnection>> readers;
  readers.reserve(expected_backoffs.size() * 2 + 3);
  for (std::size_t i = 0; i < expected_backoffs.size(); ++i) {
    int const before = open_attempts;
    readers.push_back(
        tested->Read({static_cast<std::int64_t>(i + 1) * 100, 100}));
    EXPECT_EQ(open_attempts, before + 1);

    int const wait_sec = expected_backoffs[i];
    // 1ms before deadline: suppressed.
    clock->AdvanceTime(std::chrono::seconds(wait_sec) -
                       std::chrono::milliseconds(1));
    readers.push_back(tested->Read({10000 + static_cast<std::int64_t>(i), 10}));
    EXPECT_EQ(open_attempts, before + 1);

    // At deadline: next attempt allowed.
    clock->AdvanceTime(std::chrono::milliseconds(1));
  }

  // Now let the next open succeed; backoff resets to 0.
  fail_opens = false;
  readers.push_back(tested->Read({20000, 100}));
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  // Next failure after reset should arm 1s (not 60s).
  fail_opens = true;
  int const after_success = open_attempts;
  readers.push_back(tested->Read({20100, 100}));  // fails, arms 1s
  EXPECT_EQ(open_attempts, after_success + 1);
  clock->AdvanceTime(std::chrono::seconds(1));
  readers.push_back(tested->Read({20200, 100}));  // allowed at +1s
  EXPECT_EQ(open_attempts, after_success + 2);

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl, CancelPiggybackedRangeWhileOpeningClosesSecondary) {
  ParkedReads reads1;
  ParkedReads reads2;
  promise<StatusOr<OpenStreamResult>> open2_p;
  promise<Status> finish2_p;
  int stream2_cancels = 0;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    EXPECT_EQ(req.read_ranges_size(), 1);
    return open2_p.get_future();
  });

  // Use a retryable resume policy to verify kClosing does NOT trigger Resume().
  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(), MakeParkedMockStream(reads1),
      BoundedOptions(2, 2), budget,
      storage::LimitedErrorCountResumePolicy(3)());
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  // Cancel reader 3 before the piggybacked secondary open finishes.
  r3->Cancel();
  open2_p.set_value(
      OpenStreamResult{std::make_shared<OpenStream>(MakeParkedMockStream(
                           reads2, &finish2_p, &stream2_cancels, nullptr)),
                       Response{}});

  // stream2 enters kClosing: StreamSize() excludes it, but budget and
  // MaxStreamsPerDescriptorOption(2) still count it until Finish() completes.
  EXPECT_EQ(stream2_cancels, 1);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  // A 4th read must NOT open a 3rd stream while kClosing stream2 is parked.
  auto r4 = tested->Read({300, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  // Resolving Finish() removes stream2 without Resume() and frees the slot.
  finish2_p.set_value(
      Status(StatusCode::kCancelled, "closed unused secondary"));
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     QueuedRangeOnOpeningPlaceholderPreventsBandwidthGuardClose) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::vector<Request> writes2;
  promise<StatusOr<OpenStreamResult>> open2_p;
  int stream2_cancels = 0;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return open2_p.get_future();
  });

  // Budget = 2 so after stream2 starts opening, r3 cannot open a 3rd stream;
  // it routes to the unsaturated opening placeholder (stream2).
  auto tested = MakeBoundedDescriptor(factory.AsStdFunction(),
                                      MakeParkedMockStream(reads1),
                                      BoundedOptions(4, 2), budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});  // piggybacked on stream2
  auto r4 = tested->Read({300, 100});  // queued in stream2->next_request
  r3->Cancel();

  open2_p.set_value(
      OpenStreamResult{std::make_shared<OpenStream>(MakeParkedMockStream(
                           reads2, nullptr, &stream2_cancels, &writes2)),
                       Response{}});

  // stream2 still has active range r4, so it must stay open and flush r4.
  EXPECT_EQ(stream2_cancels, 0);
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  ASSERT_EQ(writes2.size(), std::size_t{1});
  EXPECT_EQ(writes2[0].read_ranges(0).read_offset(), 300);

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl,
     OnSubsequentStreamKeepsSecondaryWhenOnlySiblingIsNotLive) {
  enum class SiblingState { kFinishPending, kResuming, kOpening };
  for (SiblingState const state :
       {SiblingState::kFinishPending, SiblingState::kResuming,
        SiblingState::kOpening}) {
    ParkedReads reads1;
    ParkedReads reads2;
    ParkedReads reads3;
    promise<Status> finish1_p;
    promise<StatusOr<OpenStreamResult>> open2_p;
    promise<StatusOr<OpenStreamResult>> open3_p;
    promise<StatusOr<OpenStreamResult>> resume1_p;
    int stream2_cancels = 0;
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

    MockFactory factory;
    if (state == SiblingState::kFinishPending) {
      EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
        return open2_p.get_future();
      });
    } else if (state == SiblingState::kResuming) {
      EXPECT_CALL(factory, Call)
          .WillOnce([&](Request const&) { return open2_p.get_future(); })
          .WillOnce([&](Request const&) { return resume1_p.get_future(); });
    } else {
      EXPECT_CALL(factory, Call)
          .WillOnce([&](Request const&) { return open2_p.get_future(); })
          .WillOnce([&](Request const&) { return open3_p.get_future(); });
    }

    auto resume = state == SiblingState::kResuming
                      ? storage::LimitedErrorCountResumePolicy(1)()
                      : NoResume();
    auto tested = MakeBoundedDescriptor(
        factory.AsStdFunction(),
        MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr),
        BoundedOptions(4, 1), budget, std::move(resume));
    tested->Start(Response{});

    auto r1 = tested->Read({0, 100});
    auto r2 = tested->Read({100, 100});  // opens stream2 (parked)
    std::unique_ptr<storage::AsyncReaderConnection> r3;
    if (state == SiblingState::kOpening) {
      r3 = tested->Read({200, 100});  // opens stream3 (parked)
      reads1.Cancel();
      finish1_p.set_value(PermanentError());  // removes stream1
    } else if (state == SiblingState::kFinishPending) {
      reads1.Cancel();  // stream1 is now finish_pending
    } else {
      reads1.Cancel();
      finish1_p.set_value(TransientError());  // stream1 is now resuming
    }

    // Cancel r2 before open2 completes: no live sibling exists, so stream2
    // must NOT be closed by the unused-secondary guard. Complete r2 in the
    // first response so it is not draining after activation.
    r2->Cancel();
    open2_p.set_value(
        OpenStreamResult{std::make_shared<OpenStream>(MakeParkedMockStream(
                             reads2, nullptr, &stream2_cancels, nullptr)),
                         RangeEndChunk(2, 100, "done", true)});

    EXPECT_EQ(stream2_cancels, 0);
    // StreamSize() counts established non-closing streams: in kOpening, stream1
    // was removed and stream3 is still kOpening so only stream2 is established.
    EXPECT_EQ(tested->StreamSize(), state == SiblingState::kOpening
                                        ? std::size_t{1}
                                        : std::size_t{2});

    tested->Cancel();
    if (state == SiblingState::kFinishPending) {
      finish1_p.set_value(Status(StatusCode::kCancelled, "done"));
    } else if (state == SiblingState::kResuming) {
      resume1_p.set_value(
          StatusOr<OpenStreamResult>(Status(StatusCode::kCancelled, "done")));
    } else {
      open3_p.set_value(
          StatusOr<OpenStreamResult>(Status(StatusCode::kCancelled, "done")));
    }
    reads2.Cancel();
    tested.reset();
  }
}

TEST(ObjectDescriptorImpl,
     ReadDoesNotScaleOutWhenOnlySaturatedStreamIsResumingOrFinishing) {
  for (bool const resuming_case : {false, true}) {
    ParkedReads reads1;
    promise<Status> finish1_p;
    promise<StatusOr<OpenStreamResult>> resume_p;
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

    MockFactory factory;
    if (resuming_case) {
      // Only the Resume() call is expected; Read() must NOT trigger scale-out.
      EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
        return resume_p.get_future();
      });
    } else {
      EXPECT_CALL(factory, Call).Times(0);
    }

    auto resume = resuming_case ? storage::LimitedErrorCountResumePolicy(1)()
                                : NoResume();
    auto tested = MakeBoundedDescriptor(
        factory.AsStdFunction(),
        MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr),
        BoundedOptions(4, 1), budget, std::move(resume));
    tested->Start(Response{});

    auto r1 = tested->Read({0, 100});  // saturates stream1
    reads1.Cancel();                   // stream1 is now finish_pending
    if (resuming_case) {
      finish1_p.set_value(TransientError());  // stream1 is now resuming
    }

    // Stream1 is saturated, but because it is finishing/resuming, Read() must
    // NOT launch a secondary stream.
    auto r2 = tested->Read({100, 100});
    EXPECT_EQ(tested->StreamSize(), std::size_t{1});

    tested->Cancel();
    if (resuming_case) {
      resume_p.set_value(
          StatusOr<OpenStreamResult>(Status(StatusCode::kCancelled, "done")));
    } else {
      finish1_p.set_value(Status(StatusCode::kCancelled, "done"));
    }
    tested.reset();
  }
}

TEST(ObjectDescriptorImpl, MaxStreamsCapBlocksThirdStreamWhileSecondIsOpening) {
  ParkedReads reads1;
  promise<StatusOr<OpenStreamResult>> open2_p;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(8);

  MockFactory factory;
  // Cap = 2 with spare budget (8): only 1 secondary open is allowed.
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return open2_p.get_future();
  });

  auto tested = MakeBoundedDescriptor(factory.AsStdFunction(),
                                      MakeParkedMockStream(reads1),
                                      BoundedOptions(2, 1), budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});    // saturates stream1
  auto r2 = tested->Read({100, 100});  // opens stream2 (kOpening, saturated)
  // StreamSize() counts established streams only; budget tracks stream1 +
  // opening placeholder stream2.
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{2});
  // Saturate again while stream2 is still kOpening: must NOT open a 3rd stream.
  auto r3 = tested->Read({200, 100});
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  tested->Cancel();
  reads1.Cancel();
  open2_p.set_value(
      StatusOr<OpenStreamResult>(Status(StatusCode::kCancelled, "done")));
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     TrackPendingOpenReleasesPlaceholderAndBudgetBeforeFutureDestroys) {
  ParkedReads reads1;
  promise<StatusOr<OpenStreamResult>> open2_p;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return open2_p.get_future();
  });

  auto tested = MakeBoundedDescriptor(factory.AsStdFunction(),
                                      MakeParkedMockStream(reads1),
                                      BoundedOptions(4, 1), budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});  // parks open2_p with placeholder lease
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  // Destroy descriptor before open2_p resolves; only open2_p's continuation
  // still holds `on_open` (and therefore `placeholder` + its budget lease).
  std::weak_ptr<ObjectDescriptorImpl> weak = tested;
  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  ASSERT_TRUE(weak.expired());
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  // Resolving open2_p must clear `on_open` before returning, releasing the
  // lease even while `open2_p` (and its shared state) remains alive in scope.
  open2_p.set_value(StatusOr<OpenStreamResult>(TransientError()));
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl, CancelDoesNotDeadlockOnInlineReadCompletion) {
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, RunAsync).WillRepeatedly([](auto) {});

  promise<std::optional<Response>> read_promise;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillOnce([&] {
    return read_promise.get_future();
  });
  EXPECT_CALL(*stream1, Cancel).WillOnce([&] {
    read_promise.set_value(std::nullopt);
  });
  EXPECT_CALL(*stream1, Finish)
      .WillOnce(Return(
          make_ready_future(Status(StatusCode::kCancelled, "inline cancel"))));

  MockFactory factory;
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      CompletionQueue(mock_cq), storage::LimitedErrorCountResumePolicy(3)(),
      factory.AsStdFunction(), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)));
  tested->Start(Response{});
  tested->Cancel();
  EXPECT_FALSE(tested->IsOpen());
}

TEST(ObjectDescriptorImpl, MaxStreamsCapAndDisableOptionsSuppressScaleOut) {
  for (bool const disable_flag : {false, true}) {
    ParkedReads reads1;
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(8);

    MockFactory factory;
    EXPECT_CALL(factory, Call).Times(0);

    Options options =
        BoundedOptions(disable_flag ? 4 : 0, 2, 1024)
            .set<storage::EnableMultiStreamOptimizationOption>(!disable_flag);
    auto tested = MakeBoundedDescriptor(
        factory.AsStdFunction(), MakeParkedMockStream(reads1), options, budget);
    tested->Start(Response{});

    auto r1 = tested->Read({0, 4096});
    auto r2 = tested->Read({4096, 4096});
    auto r3 = tested->Read({8192, 4096});
    tested->MakeSubsequentStream();
    EXPECT_EQ(tested->StreamSize(), std::size_t{1});
    EXPECT_EQ(budget->in_use(), std::size_t{1});

    tested->Cancel();
    reads1.Cancel();
    tested.reset();
    EXPECT_EQ(budget->in_use(), std::size_t{0});
  }
}

TEST(ObjectDescriptorImpl, ZeroBudgetAllowsPrimaryAndBlocksSecondary) {
  ParkedReads reads1;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(0);

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  auto tested = MakeBoundedDescriptor(factory.AsStdFunction(),
                                      MakeParkedMockStream(reads1),
                                      BoundedOptions(4, 1, 1024), budget);
  tested->Start(Response{});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  auto r1 = tested->Read({0, 4096});
  auto r2 = tested->Read({4096, 4096});
  tested->MakeSubsequentStream();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl, MaximumRangeSizeOptionClampsScaleOutThreshold) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
        Response{}}));
  });

  // MaximumRangeSizeOption (1000) clamps ScaleOutBytesThreshold down to 1000.
  Options options = BoundedOptions(4, 4, 16 * 1024 * 1024L)
                        .set<storage::MaximumRangeSizeOption>(1000);
  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(), MakeParkedMockStream(reads1), options, budget);
  tested->Start(Response{});

  // Before any chunk arrives, 1000 unread bytes saturates stream1 -> r2 scales
  // out even though range count is 1 < 4 and configured byte threshold is 16M.
  auto r1 = tested->Read({0, 1000});
  auto r2 = tested->Read({1000, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl,
     DrainingAndCancellingRangeAvoidsScaleOutWithActiveSibling) {
  enum class DrainMode {
    kCancel,
    kPartialDrain,
    kShortRangeEnd,
    kFullLengthWithoutRangeEnd,
  };
  for (DrainMode const mode :
       {DrainMode::kCancel, DrainMode::kPartialDrain, DrainMode::kShortRangeEnd,
        DrainMode::kFullLengthWithoutRangeEnd}) {
    ParkedReads reads1;
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

    MockFactory factory;
    EXPECT_CALL(factory, Call).Times(0);

    // For kFullLengthWithoutRangeEnd, saturate by range count (threshold 2)
    // with a large byte threshold so ONLY RecordAndCleanupDoneRanges()'s
    // EraseRange() drops stream1 below saturation (range_end=false bypasses
    // DeliverRangeData()'s pre-Notify() erase).
    Options options = mode == DrainMode::kFullLengthWithoutRangeEnd
                          ? BoundedOptions(4, 2, 16 * 1024 * 1024L)
                          : BoundedOptions(4, 4, 1000);
    auto tested = MakeBoundedDescriptor(
        factory.AsStdFunction(), MakeParkedMockStream(reads1), options, budget);
    tested->Start(Response{});

    // Small sibling stays active so stream1 is NOT idle when r2 finishes.
    auto r1 = tested->Read({0, 100});
    auto r2 = tested->Read({100, 1000});  // pushes total_unread_bytes to 1100
    if (mode == DrainMode::kCancel) {
      r2->Cancel();  // EraseRange drops total_unread_bytes to 100 (< 1000)
    } else if (mode == DrainMode::kPartialDrain) {
      // Partial drain drops total_unread_bytes to 600 via RecordBytesReceived.
      reads1.Complete(RangeEndChunk(2, 100, std::string(500, 'a'), false));
      auto chunk = r2->Read().get();
      ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));
    } else if (mode == DrainMode::kShortRangeEnd) {
      // 50-byte range_end=true leaves 1050 unread after RecordBytesReceived;
      // only EraseRange() (in DeliverRangeData) drops stream1 below 1000.
      reads1.Complete(RangeEndChunk(2, 100, std::string(50, 'a'), true));
      auto chunk = r2->Read().get();
      ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));
      EXPECT_THAT(r2->Read().get(), VariantWith<Status>(IsOk()));
    } else {
      // 1000-byte range_end=false satisfies r2 by length so EraseRange() in
      // RecordAndCleanupDoneRanges() drops active_ranges from 2 to 1.
      reads1.Complete(RangeEndChunk(2, 100, std::string(1000, 'a'), false));
      auto chunk = r2->Read().get();
      ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));
      EXPECT_THAT(r2->Read().get(), VariantWith<Status>(IsOk()));
    }

    // Stream1 is unsaturated -> reuses stream1 without opening a secondary.
    auto r3 = tested->Read({1100, 100});
    EXPECT_EQ(tested->StreamSize(), std::size_t{1});
    EXPECT_EQ(budget->in_use(), std::size_t{1});

    tested->Cancel();
    reads1.Cancel();
    tested.reset();
    EXPECT_EQ(budget->in_use(), std::size_t{0});
  }
}

TEST(ObjectDescriptorImpl, ReadRoutesToLowestUnreadBytesUnsaturatedStream) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::vector<Request> writes1;
  std::vector<Request> writes2;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(MakeParkedMockStream(
                             reads2, nullptr, nullptr, &writes2)),
                         Response{}}));
  });

  // Thresholds: 4 ranges OR 1000 bytes.
  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(),
      MakeParkedMockStream(reads1, nullptr, nullptr, &writes1),
      BoundedOptions(4, 4, 1000), budget);
  tested->Start(Response{});

  // Saturate stream1 (1000 bytes), scale out stream2 with 100 bytes.
  auto r1 = tested->Read({0, 1000});
  auto r2 = tested->Read({1000, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  // Drain 500 bytes from stream1 -> stream1 has 1 range / 500 unread bytes;
  // route 1 more small range to stream2 -> stream2 has 2 ranges / 200 bytes.
  reads1.Complete(RangeEndChunk(1, 0, std::string(500, 'a'), false));
  auto r3 = tested->Read({1100, 100});  // routes to stream2 (100 < 500)
  EXPECT_EQ(writes2.size(), std::size_t{1});

  // Both streams are unsaturated: stream1 has 1 range / 500 bytes, stream2 has
  // 2 ranges / 200 bytes. Next read must prefer stream2 (lower unread bytes).
  auto r4 = tested->Read({1200, 100});
  EXPECT_EQ(writes2.size(), std::size_t{2});
  EXPECT_EQ(writes1.size(), std::size_t{1});

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl, ResumePreservesBudgetLeaseCount) {
  ParkedReads reads1;
  ParkedReads reads2;
  promise<Status> finish1_p;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
        Response{}}));
  });

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(),
      MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr), Options{},
      budget, storage::LimitedErrorCountResumePolicy(3)());
  tested->Start(Response{});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  reads1.Cancel();
  finish1_p.set_value(TransientError());
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  tested->Cancel();
  reads2.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

struct InitialUnreadBytesCase {
  std::string name;
  bool has_metadata;
  bool finalized;
  std::int64_t object_size;
  std::int64_t start;
  std::int64_t length;
  std::int64_t expected;
};

class ComputeInitialUnreadBytesTest
    : public ::testing::TestWithParam<InitialUnreadBytesCase> {};

TEST_P(ComputeInitialUnreadBytesTest, ComputesExpectedUnreadBytes) {
  auto const& tc = GetParam();
  ParkedReads reads1;
  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(), MakeParkedMockStream(reads1),
      BoundedOptions(4, 4, 16 * 1024 * 1024L), nullptr);

  Response first;
  if (tc.has_metadata) {
    first.mutable_metadata()->set_size(tc.object_size);
    if (tc.finalized) {
      first.mutable_metadata()->mutable_finalize_time()->set_seconds(100);
    }
  }
  tested->Start(std::move(first));

  EXPECT_EQ(ObjectDescriptorImplTestPeer::ComputeInitialUnreadBytes(
                *tested, tc.start, tc.length),
            tc.expected);

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
}

INSTANTIATE_TEST_SUITE_P(
    InitialUnreadBytes, ComputeInitialUnreadBytesTest,
    ::testing::Values(
        InitialUnreadBytesCase{"NegativeLength", true, true, 1000, 0, -5, 0},
        InitialUnreadBytesCase{"TailReadNoMetadata", false, false, 0, -100, 0,
                               100},
        InitialUnreadBytesCase{"TailReadWithLength", false, false, 0, -100, 50,
                               50},
        InitialUnreadBytesCase{"TailReadClampedToFinalizedSize", true, true, 40,
                               -100, 0, 40},
        InitialUnreadBytesCase{"TailReadUnfinalizedNotClamped", true, false, 40,
                               -100, 0, 100},
        InitialUnreadBytesCase{"TailReadInt64MinClampedToFinalized", true, true,
                               40, (std::numeric_limits<std::int64_t>::min)(),
                               0, 40},
        InitialUnreadBytesCase{"TailReadInt64MinNoMetadata", false, false, 0,
                               (std::numeric_limits<std::int64_t>::min)(), 0,
                               (std::numeric_limits<std::int64_t>::max)()},
        InitialUnreadBytesCase{"BoundedFinalizedClamped", true, true, 1000, 800,
                               500, 200},
        InitialUnreadBytesCase{"BoundedStartPastFinalizedSize", true, true,
                               1000, 1200, 500, 0},
        InitialUnreadBytesCase{"BoundedUnfinalizedNotClamped", true, false,
                               1000, 800, 500, 500},
        InitialUnreadBytesCase{"UnboundedFinalized", true, true, 1000, 250, 0,
                               750},
        InitialUnreadBytesCase{"UnboundedStartPastFinalized", true, true, 1000,
                               1500, 0, 0},
        InitialUnreadBytesCase{"UnboundedUnfinalizedUsesThreshold", true, false,
                               1000, 250, 0, 16 * 1024 * 1024L}),
    [](auto const& info) { return info.param.name; });

TEST(ObjectDescriptorImpl,
     PrewarmedRangesUpdateUnreadBytesWhenFinalizedMetadataArrives) {
  ParkedReads reads1;
  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  // Pre-warm two unbounded reads: one from offset 0 on a 64 MiB finalized
  // object and one 1-byte tail read at offset 64 MiB - 1.
  std::int64_t constexpr kObjSize = 64 * 1024 * 1024L;
  Options options = BoundedOptions(4, 4, 16 * 1024 * 1024L)
                        .set<ReadRangesOption>({{0, 0}, {kObjSize - 1, 0}});
  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(), MakeParkedMockStream(reads1), options, nullptr);

  // Before Start(), metadata is unknown so each unbounded range was charged the
  // 16 MiB threshold (total = 32 MiB).
  EXPECT_EQ(ObjectDescriptorImplTestPeer::FirstStreamUnreadBytes(*tested),
            32 * 1024 * 1024L);

  // First response brings finalized metadata AND a 1024-byte chunk for range 1.
  // Unread bytes must update to (64 MiB + 1) BEFORE deducting the 1024 bytes.
  Response first = RangeEndChunk(1, 0, std::string(1024, 'x'), false);
  first.mutable_metadata()->set_size(kObjSize);
  first.mutable_metadata()->mutable_finalize_time()->set_seconds(100);
  tested->Start(std::move(first));

  EXPECT_EQ(ObjectDescriptorImplTestPeer::FirstStreamUnreadBytes(*tested),
            kObjSize + 1 - 1024);

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl,
     ScaleOutInReadSurvivesSynchronousReleaseOfLastExternalOwner) {
  ParkedReads reads1;
  promise<StatusOr<OpenStreamResult>> open2_p;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);
  std::shared_ptr<ObjectDescriptorImpl> tested;

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    // Drop the last external reference synchronously during Read() scale-out.
    tested.reset();
    return open2_p.get_future();
  });

  tested = MakeBoundedDescriptor(factory.AsStdFunction(),
                                 MakeParkedMockStream(reads1),
                                 BoundedOptions(4, 1), budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  std::weak_ptr<ObjectDescriptorImpl> weak = tested;
  // Must keep `self` alive until MakeReader() finishes (ASan verifies no UAF).
  auto r2 = tested->Read({100, 100});
  EXPECT_THAT(r2, NotNull());
  EXPECT_FALSE(tested);

  if (auto alive = weak.lock()) alive->Cancel();
  reads1.Cancel();
  open2_p.set_value(
      StatusOr<OpenStreamResult>(Status(StatusCode::kCancelled, "done")));
  r1.reset();
  r2.reset();
  EXPECT_TRUE(weak.expired());
}

TEST(ObjectDescriptorImpl,
     GenerationPinnedFromPrimaryMetadataPropagatesToSubsequentAndResume) {
  for (std::int64_t const initial_gen : {std::int64_t{0}, std::int64_t{99}}) {
    ParkedReads reads1;
    ParkedReads reads2;
    ParkedReads reads_resumed;
    promise<Status> finish1_p;
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

    std::int64_t const expected_gen = initial_gen == 0 ? 42 : 99;
    std::vector<std::int64_t> observed_generations;
    MockFactory factory;
    EXPECT_CALL(factory, Call)
        .WillOnce([&](Request const& req) {
          observed_generations.push_back(req.read_object_spec().generation());
          return make_ready_future(make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
              Response{}}));
        })
        .WillOnce([&](Request const& req) {
          observed_generations.push_back(req.read_object_spec().generation());
          return make_ready_future(make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(MakeParkedMockStream(reads_resumed)),
              Response{}}));
        });

    google::storage::v2::BidiReadObjectSpec spec;
    spec.set_generation(initial_gen);
    auto tested = MakeBoundedDescriptor(
        factory.AsStdFunction(),
        MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr),
        BoundedOptions(4, 1), budget,
        storage::LimitedErrorCountResumePolicy(1)(), spec);

    // Primary metadata carries generation=42 with NO read_handle.
    Response first;
    first.mutable_metadata()->set_generation(42);
    tested->Start(std::move(first));

    auto r1 = tested->Read({0, 100});
    auto r2 = tested->Read({100, 100});  // subsequent stream open
    reads1.Cancel();
    finish1_p.set_value(TransientError());  // triggers Resume()

    EXPECT_THAT(observed_generations, ElementsAre(expected_gen, expected_gen));

    tested->Cancel();
    reads2.Cancel();
    reads_resumed.Cancel();
    tested.reset();
  }
}

TEST(ObjectDescriptorImpl, CancelQueuedRangeClearsUnreadBytesWithoutSending) {
  ParkedReads reads1;
  promise<bool> write1_p;
  std::vector<Request> subsequent_writes;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillRepeatedly([&] { return reads1.Park(); });
  EXPECT_CALL(*stream1, Write)
      .WillOnce([&](Request const&, grpc::WriteOptions) {
        return write1_p.get_future();
      })
      .WillRepeatedly([&](Request const& req, grpc::WriteOptions) {
        subsequent_writes.push_back(req);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Finish).WillRepeatedly([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*stream1, Cancel).Times(AnyNumber());

  MockFactory factory;
  EXPECT_CALL(factory, Call).Times(0);

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(), std::move(stream1),
      BoundedOptions(4, 4, 16 * 1024 * 1024L), BidiStreamBudget::Create(4));
  tested->Start(Response{});

  // r1 starts Write[1] (write_pending=true); r2 queues 16 MiB in next_request.
  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 16 * 1024 * 1024L});
  // Cancel queued r2 BEFORE Write[1] completes: unread bytes drop immediately
  // and r2 is physically removed from next_request.
  r2->Cancel();
  EXPECT_EQ(ObjectDescriptorImplTestPeer::FirstStreamUnreadBytes(*tested), 100);

  // Next small read sees stream1 unsaturated and reuses it without scaling out.
  auto r3 = tested->Read({200, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});

  write1_p.set_value(true);
  ASSERT_EQ(subsequent_writes.size(), std::size_t{1});
  ASSERT_EQ(subsequent_writes[0].read_ranges_size(), 1);
  EXPECT_EQ(subsequent_writes[0].read_ranges(0).read_id(), 3);

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl,
     FlushAndResumeBatchMoreThan100RangesIntoSeparateRequests) {
  ParkedReads reads1;
  ParkedReads reads2;
  promise<bool> write1_p;
  promise<Status> finish1_p;
  std::vector<Request> writes1;
  std::vector<Request> writes2;

  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Read).WillRepeatedly([&] { return reads1.Park(); });
  EXPECT_CALL(*stream1, Write)
      .WillOnce([&](Request const& req, grpc::WriteOptions) {
        writes1.push_back(req);
        return write1_p.get_future();
      })
      .WillRepeatedly([&](Request const& req, grpc::WriteOptions) {
        writes1.push_back(req);
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Finish).WillOnce([&] {
    return finish1_p.get_future();
  });
  EXPECT_CALL(*stream1, Cancel).WillRepeatedly([&] { reads1.Cancel(); });

  Request resume_open_req;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    resume_open_req = req;
    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(MakeParkedMockStream(
                             reads2, nullptr, nullptr, &writes2)),
                         Response{}}));
  });

  // MaxStreams = 1 so all 106 ranges stay on stream1.
  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(), std::move(stream1), BoundedOptions(1, 4),
      BidiStreamBudget::Create(4), storage::LimitedErrorCountResumePolicy(1)());
  tested->Start(Response{});

  std::vector<std::unique_ptr<storage::AsyncReaderConnection>> readers;
  readers.reserve(106);
  for (int i = 0; i < 106; ++i) {
    readers.push_back(tested->Read({i * 100, 100}));
  }
  // r0 sent in Write[0] (1 range); 105 ranges queued behind write1_p.
  write1_p.set_value(true);
  ASSERT_EQ(writes1.size(), std::size_t{3});
  EXPECT_EQ(writes1[0].read_ranges_size(), 1);
  EXPECT_EQ(writes1[1].read_ranges_size(), 100);
  EXPECT_EQ(writes1[2].read_ranges_size(), 5);

  std::set<std::int64_t> flushed_ids;
  for (auto const& req : writes1) {
    for (auto const& rr : req.read_ranges()) {
      EXPECT_TRUE(flushed_ids.insert(rr.read_id()).second);
    }
  }
  EXPECT_EQ(flushed_ids.size(), std::size_t{106});

  // Trigger Resume() with all 106 ranges active: initial open carries 100, and
  // post-resume Flush() carries the remaining 6.
  reads1.Cancel();
  finish1_p.set_value(TransientError());
  EXPECT_EQ(resume_open_req.read_ranges_size(), 100);
  ASSERT_EQ(writes2.size(), std::size_t{1});
  EXPECT_EQ(writes2[0].read_ranges_size(), 6);

  std::set<std::int64_t> resumed_ids;
  for (auto const& rr : resume_open_req.read_ranges()) {
    EXPECT_TRUE(resumed_ids.insert(rr.read_id()).second);
  }
  for (auto const& rr : writes2[0].read_ranges()) {
    EXPECT_TRUE(resumed_ids.insert(rr.read_id()).second);
  }
  EXPECT_EQ(resumed_ids.size(), std::size_t{106});

  tested->Cancel();
  reads2.Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl,
     SubsequentOpenRangeErrorReleasesBudgetBeforeNotifyAndFailsOverSibling) {
  ParkedReads reads1;
  std::vector<Request> writes1;
  promise<StatusOr<OpenStreamResult>> open2_p;
  std::int64_t bad_id = 0;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    EXPECT_EQ(req.read_ranges_size(), 1);
    bad_id = req.read_ranges(0).read_id();
    return open2_p.get_future();
  });

  // Budget = 2 so after stream2 starts opening, r3 routes onto stream2's
  // opening placeholder instead of opening a 3rd stream.
  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(),
      MakeParkedMockStream(reads1, nullptr, nullptr, &writes1),
      BoundedOptions(4, 2), budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});        // saturates stream1
  auto r_bad = tested->Read({999999, 100});  // piggybacked on parked stream2
  auto r_sib = tested->Read({200, 100});     // queued on stream2->next_request
  EXPECT_EQ(budget->in_use(), std::size_t{2});
  ASSERT_EQ(writes1.size(), std::size_t{2});

  bool bad_notified = false;
  std::size_t in_use_during_notify = 99;
  auto bad_done = r_bad->Read().then([&](auto f) {
    bad_notified = true;
    in_use_during_notify = budget->in_use();
    return f.get();
  });

  open2_p.set_value(StatusOr<OpenStreamResult>(PartialFailure(bad_id)));

  EXPECT_TRUE(bad_notified);
  EXPECT_EQ(in_use_during_notify, std::size_t{1});
  EXPECT_THAT(bad_done.get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));

  // Primary stream1 must receive ONLY r_sib (not r_bad).
  ASSERT_EQ(writes1.size(), std::size_t{3});
  ASSERT_EQ(writes1[2].read_ranges_size(), 1);
  EXPECT_EQ(writes1[2].read_ranges(0).read_offset(), 200);
  std::int64_t const sib_id = writes1[2].read_ranges(0).read_id();

  reads1.Complete(RangeEndChunk(sib_id, 200, "sib-ok"));
  auto chunk = r_sib->Read().get();
  ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));
  EXPECT_THAT(r_sib->Read().get(), VariantWith<Status>(IsOk()));

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     SubsequentOpenRangeErrorReopensSoleStreamForUnsentSiblingViaMakeStream) {
  ParkedReads reads1;
  ParkedReads reads_reopened;
  promise<Status> finish1_p;
  promise<StatusOr<OpenStreamResult>> open2_p;
  std::int64_t bad_id = 0;
  Request reopen_req;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);

  MockFactory primary_factory;
  MockFactory subsequent_factory;
  EXPECT_CALL(subsequent_factory, Call).WillOnce([&](Request const& req) {
    EXPECT_EQ(req.read_ranges_size(), 1);
    bad_id = req.read_ranges(0).read_id();
    return open2_p.get_future();
  });
  // When no other non-closing stream exists, reopening for surviving unsent
  // reads must use `make_stream_` (full user retry policy), not
  // `make_subsequent_stream_`.
  EXPECT_CALL(primary_factory, Call).WillOnce([&](Request const& req) {
    reopen_req = req;
    EXPECT_EQ(budget->in_use(), std::size_t{1});
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads_reopened)),
        Response{}}));
  });

  OpenStreamFactories factories;
  factories.make_stream = primary_factory.AsStdFunction();
  factories.make_subsequent_stream = subsequent_factory.AsStdFunction();
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, RunAsync).WillRepeatedly([](auto fn) { fn->exec(); });
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      CompletionQueue(mock_cq), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      BoundedOptions(4, 2), nullptr, budget,
      std::make_shared<FakeSteadyClock>());
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});        // saturates stream1
  auto r_bad = tested->Read({999999, 100});  // piggybacked on parked stream2
  auto r_good = tested->Read({200, 100});    // queued unsent on stream2
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  // Primary stream1 fails permanently while stream2 is still opening.
  reads1.Cancel();
  finish1_p.set_value(PermanentError());
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  // Stream2 fails with a per-range error for r_bad only: r_good must NOT fail
  // with r_bad's error; instead, a sole stream reopens carrying only r_good.
  open2_p.set_value(StatusOr<OpenStreamResult>(PartialFailure(bad_id)));

  EXPECT_THAT(r_bad->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kInvalidArgument)));
  ASSERT_EQ(reopen_req.read_ranges_size(), 1);
  EXPECT_EQ(reopen_req.read_ranges(0).read_offset(), 200);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  std::int64_t const good_id = reopen_req.read_ranges(0).read_id();
  reads_reopened.Complete(RangeEndChunk(good_id, 200, "good-ok"));
  auto chunk = r_good->Read().get();
  ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));
  EXPECT_THAT(r_good->Read().get(), VariantWith<Status>(IsOk()));

  tested->Cancel();
  reads_reopened.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     FirstResponseDeliversCompleteRangeEvenWhenQueuedWriteFailsInline) {
  for (bool const resume_path : {false, true}) {
    ParkedReads reads1;
    ParkedReads reads_replacement;
    promise<Status> finish1_p;
    promise<StatusOr<OpenStreamResult>> open_p;
    std::vector<Request> replacement_writes;
    int new_stream_writes = 0;
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);

    auto make_inline_write_fail_stream = [&] {
      auto s = std::make_unique<MockStream>();
      EXPECT_CALL(*s, Write).WillOnce([&](Request const&, grpc::WriteOptions) {
        ++new_stream_writes;
        return make_ready_future(false);
      });
      EXPECT_CALL(*s, Finish).WillOnce([] {
        return make_ready_future(TransientError());
      });
      EXPECT_CALL(*s, Read).Times(0);
      EXPECT_CALL(*s, Cancel).Times(AnyNumber());
      return s;
    };

    Request replacement_open_req;
    MockFactory factory;
    EXPECT_CALL(factory, Call)
        .WillOnce([&](Request const&) { return open_p.get_future(); })
        .WillOnce([&](Request const& req) {
          replacement_open_req = req;
          return make_ready_future(make_status_or(OpenStreamResult{
              std::make_shared<OpenStream>(MakeParkedMockStream(
                  reads_replacement, nullptr, nullptr, &replacement_writes)),
              Response{}}));
        });

    auto tested = MakeBoundedDescriptor(
        factory.AsStdFunction(),
        MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr),
        resume_path ? BoundedOptions(1, 4) : BoundedOptions(4, 2), budget,
        storage::LimitedErrorCountResumePolicy(2)());
    tested->Start(Response{});

    std::unique_ptr<storage::AsyncReaderConnection> r_p1;
    std::unique_ptr<storage::AsyncReaderConnection> r_p2;
    std::unique_ptr<storage::AsyncReaderConnection> r_first;
    std::unique_ptr<storage::AsyncReaderConnection> r_queued;
    std::unique_ptr<storage::AsyncReaderConnection> r_reentrant;
    std::int64_t first_id = 0;
    if (resume_path) {
      r_first = tested->Read({0, 100});
      first_id = 1;
      reads1.Cancel();
      finish1_p.set_value(TransientError());  // parks Resume() in open_p
      r_queued = tested->Read({100, 100});    // queued in next_request
    } else {
      r_p1 = tested->Read({0, 100});
      r_p2 = tested->Read({100, 100});     // saturates stream1 (2 ranges)
      r_first = tested->Read({200, 100});  // piggybacked on parked stream2
      first_id = 3;
      r_queued = tested->Read({300, 100});  // unsaturated stream2->next_request
    }

    // Reentrant Read() during first_response notification must also wait for
    // first_response delivery before Flush() runs.
    auto first_future = r_first->Read().then([&](auto f) {
      EXPECT_EQ(new_stream_writes, 0);
      r_reentrant = tested->Read({400, 100});
      return f.get();
    });

    open_p.set_value(OpenStreamResult{
        std::make_shared<OpenStream>(make_inline_write_fail_stream()),
        RangeEndChunk(first_id, resume_path ? 0 : 200, "first-ok", true)});

    // Even though Write() failed inline, r_first must still deliver its payload
    // and OK status from first_response, and queued reads must resume cleanly.
    auto first_chunk = first_future.get();
    ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(first_chunk));
    EXPECT_THAT(r_first->Read().get(), VariantWith<Status>(IsOk()));
    EXPECT_EQ(new_stream_writes, 1);

    // Replacement open carries the queued range(s) that were not yet sent.
    EXPECT_GE(replacement_open_req.read_ranges_size(), 1);
    for (auto const& rr : replacement_open_req.read_ranges()) {
      EXPECT_NE(rr.read_id(), first_id);
    }

    tested->Cancel();
    reads1.Cancel();
    if (!resume_path) {
      finish1_p.set_value(Status(StatusCode::kCancelled, "done"));
    }
    reads_replacement.Cancel();
    tested.reset();
    EXPECT_EQ(budget->in_use(), std::size_t{0});
  }
}

TEST(ObjectDescriptorImpl,
     GenerationPinnedEvenAfterTokenOnlyRedirectAndWithReadHandle) {
  for (bool const token_only_redirect : {true, false}) {
    ParkedReads reads1;
    ParkedReads reads2;
    promise<Status> finish1_p;
    Request resumed_req;
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

    MockFactory factory;
    EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
      resumed_req = req;
      return make_ready_future(make_status_or(OpenStreamResult{
          std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
          Response{}}));
    });

    // Caller omits generation (0).
    google::storage::v2::BidiReadObjectSpec spec;
    auto tested = MakeBoundedDescriptor(
        factory.AsStdFunction(),
        MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr),
        BoundedOptions(1, 4), budget,
        storage::LimitedErrorCountResumePolicy(1)(), spec);

    Response first;
    first.mutable_metadata()->set_generation(42);
    if (!token_only_redirect) {
      first.mutable_read_handle()->set_handle("srv-handle-1");
    }
    tested->Start(std::move(first));
    auto r1 = tested->Read({0, 100});

    reads1.Cancel();
    if (token_only_redirect) {
      // Token-only BidiReadObjectRedirectedError (no read_handle field set).
      google::storage::v2::BidiReadObjectRedirectedError redirected;
      redirected.set_routing_token("tok-only");
      google::rpc::Status details_proto;
      details_proto.set_code(grpc::StatusCode::UNAVAILABLE);
      details_proto.set_message("redirect");
      (void)details_proto.add_details()->PackFrom(redirected);
      std::string serialized;
      (void)details_proto.SerializeToString(&serialized);
      finish1_p.set_value(google::cloud::MakeStatusFromRpcError(grpc::Status(
          grpc::StatusCode::UNAVAILABLE, "redirect", std::move(serialized))));

      EXPECT_EQ(resumed_req.read_object_spec().routing_token(), "tok-only");
      EXPECT_EQ(resumed_req.read_object_spec().generation(), 42);
      EXPECT_FALSE(resumed_req.read_object_spec().has_read_handle());
    } else {
      finish1_p.set_value(TransientError());
      EXPECT_EQ(resumed_req.read_object_spec().read_handle().handle(),
                "srv-handle-1");
      EXPECT_EQ(resumed_req.read_object_spec().generation(), 42);
    }

    tested->Cancel();
    reads2.Cancel();
    tested.reset();
    EXPECT_EQ(budget->in_use(), std::size_t{0});
  }
}

TEST(ObjectDescriptorImpl,
     ReentrantReadFromRangeEndCallbackDoesNotScaleOutOnStaleSaturation) {
  for (bool const bytes_saturation : {false, true}) {
    ParkedReads reads1;
    std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

    MockFactory factory;
    EXPECT_CALL(factory, Call).Times(0);

    Options options = bytes_saturation
                          ? BoundedOptions(4, 4, 1000)
                          : BoundedOptions(4, 4, 16 * 1024 * 1024L);
    auto tested = MakeBoundedDescriptor(
        factory.AsStdFunction(), MakeParkedMockStream(reads1), options, budget);
    tested->Start(Response{});

    std::vector<std::unique_ptr<storage::AsyncReaderConnection>> readers;
    if (bytes_saturation) {
      // Unbounded read on unfinalized object charges full 1000-byte threshold.
      readers.push_back(tested->Read({0, 0}));
    } else {
      // Four small reads saturate stream1 by range count (threshold = 4).
      for (int i = 0; i < 4; ++i) {
        readers.push_back(tested->Read({i * 100, 100}));
      }
    }

    std::unique_ptr<storage::AsyncReaderConnection> reentrant_reader;
    auto r0_done = readers[0]->Read().then([&](auto f) {
      reentrant_reader = tested->Read({5000, 100});
      return f.get();
    });

    // Completing range 1 with range_end=true must remove it from active_ranges
    // before Notify(), so reentrant_reader reuses stream1 without scaling out.
    reads1.Complete(RangeEndChunk(1, 0, "short", true));
    auto chunk = r0_done.get();
    ASSERT_TRUE(std::holds_alternative<storage::ReadPayload>(chunk));
    EXPECT_THAT(reentrant_reader, NotNull());
    EXPECT_EQ(tested->StreamSize(), std::size_t{1});
    EXPECT_EQ(budget->in_use(), std::size_t{1});

    tested->Cancel();
    reads1.Cancel();
    tested.reset();
    EXPECT_EQ(budget->in_use(), std::size_t{0});
  }
}

TEST(ObjectDescriptorImpl,
     ClosingSecondaryOnlyMarksDescriptorClosedAndRejectsNewReads) {
  ParkedReads reads1;
  ParkedReads reads2;
  promise<Status> finish1_p;
  promise<StatusOr<OpenStreamResult>> open2_p;
  promise<Status> finish2_p;
  int stream2_cancels = 0;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return open2_p.get_future();
  });

  auto tested = MakeBoundedDescriptor(
      factory.AsStdFunction(),
      MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr),
      BoundedOptions(2, 1), budget, NoResume());
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});  // opens parked secondary stream2
  r2->Cancel();
  // Activate stream2 with all piggybacked ranges cancelled -> enters kClosing
  // with Finish() parked.
  open2_p.set_value(
      OpenStreamResult{std::make_shared<OpenStream>(MakeParkedMockStream(
                           reads2, &finish2_p, &stream2_cancels, nullptr)),
                       Response{}});
  EXPECT_EQ(stream2_cancels, 1);
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  // Fail primary permanently: only kClosing stream2 remains in stream_manager_.
  reads1.Cancel();
  finish1_p.set_value(PermanentError());
  EXPECT_EQ(budget->in_use(), std::size_t{1});
  EXPECT_FALSE(tested->IsOpen());

  auto rejected = tested->Read({200, 100});
  EXPECT_THAT(rejected->Read().get(),
              VariantWith<Status>(StatusIs(StatusCode::kFailedPrecondition)));

  // Finishing stream2 releases the last budget lease cleanly.
  finish2_p.set_value(Status(StatusCode::kCancelled, "drained"));
  EXPECT_EQ(tested->StreamSize(), std::size_t{0});
  EXPECT_EQ(budget->in_use(), std::size_t{0});

  tested->Cancel();
  tested.reset();
}

TEST(ObjectDescriptorImpl,
     IdleSecondaryStreamPrunedAfterTimeoutReleasesBudget) {
  ParkedReads reads1;
  FakeTimers timers;
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(FakeSteadyClock::time_point{std::chrono::seconds{1000}});
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  bool stream2_cancelled = false;
  promise<std::optional<Response>> stream2_read_promise;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    auto stream2 = std::make_unique<MockStream>();
    EXPECT_CALL(*stream2, Read).WillOnce([&] {
      return stream2_read_promise.get_future();
    });
    EXPECT_CALL(*stream2, Cancel).WillOnce([&] {
      stream2_cancelled = true;
      stream2_read_promise.set_value(std::nullopt);
    });
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "idle secondary pruned"))));

    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                         RangeEndChunk(piggybacked_id, 200, "data", true)}));
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(15));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads1)), options,
      std::function<bool()>{}, budget, clock);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(budget->in_use(), std::size_t{2});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // 1ms before timeout: stream2 must stay open and re-arm the sweep timer.
  clock->AdvanceTime(std::chrono::seconds(15) - std::chrono::milliseconds(1));
  timers.ExpireAll();
  EXPECT_FALSE(stream2_cancelled);
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // At timeout: stream2 is pruned and releases its budget lease.
  clock->AdvanceTime(std::chrono::milliseconds(1));
  timers.ExpireAll();

  EXPECT_TRUE(stream2_cancelled);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});
  EXPECT_TRUE(tested->IsOpen());

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl, IdleSecondaryStreamReusedBeforeSweepStaysOpen) {
  ParkedReads reads1;
  ParkedReads reads2;
  FakeTimers timers;
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(FakeSteadyClock::time_point{std::chrono::seconds{1000}});
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
        RangeEndChunk(piggybacked_id, 200, "data", true)}));
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(15));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads1)), options,
      std::function<bool()>{}, budget, clock);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  auto r4 = tested->Read({300, 100});
  clock->AdvanceTime(std::chrono::seconds(30));
  timers.ExpireAll();

  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     IdleSecondaryStreamPrunedOnBudgetPressureAfterOneSecondHysteresis) {
  ParkedReads reads1;
  FakeTimers timers;
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(FakeSteadyClock::time_point{std::chrono::seconds{1000}});
  // Budget = 2: primary + secondary fills capacity (IsUnderPressure() == true).
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(2);

  bool stream2_cancelled = false;
  promise<std::optional<Response>> stream2_read_promise;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    auto stream2 = std::make_unique<MockStream>();
    EXPECT_CALL(*stream2, Read).WillOnce([&] {
      return stream2_read_promise.get_future();
    });
    EXPECT_CALL(*stream2, Cancel).WillOnce([&] {
      stream2_cancelled = true;
      stream2_read_promise.set_value(std::nullopt);
    });
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "pressure pruned"))));
    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                         RangeEndChunk(piggybacked_id, 200, "data", true)}));
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(15));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads1)), options,
      std::function<bool()>{}, budget, clock);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_TRUE(budget->IsUnderPressure());
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // 999ms idle under budget pressure: 1s hysteresis keeps stream2 open.
  clock->AdvanceTime(std::chrono::milliseconds(999));
  timers.ExpireAll();
  EXPECT_FALSE(stream2_cancelled);
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // At 1000ms idle under budget pressure: stream2 is pruned well before 15s.
  clock->AdvanceTime(std::chrono::milliseconds(1));
  timers.ExpireAll();
  EXPECT_TRUE(stream2_cancelled);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     ZeroIdleTimeoutDisablesTimeoutPruningButKeepsBudgetPressurePruning) {
  ParkedReads reads1;
  FakeTimers timers;
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(FakeSteadyClock::time_point{std::chrono::seconds{1000}});
  // Budget = 3 so 2 streams are NOT under pressure until a 3rd lease is taken.
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(3);

  bool stream2_cancelled = false;
  promise<std::optional<Response>> stream2_read_promise;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    auto stream2 = std::make_unique<MockStream>();
    EXPECT_CALL(*stream2, Read).WillOnce([&] {
      return stream2_read_promise.get_future();
    });
    EXPECT_CALL(*stream2, Cancel).WillOnce([&] {
      stream2_cancelled = true;
      stream2_read_promise.set_value(std::nullopt);
    });
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(make_ready_future(
            Status(StatusCode::kCancelled, "pressure pruned"))));
    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                         RangeEndChunk(piggybacked_id, 200, "data", true)}));
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::milliseconds(0));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads1)), options,
      std::function<bool()>{}, budget, clock);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_FALSE(budget->IsUnderPressure());

  // Even after 1 hour idle, timeout=0 disables timeout-based pruning.
  clock->AdvanceTime(std::chrono::hours(1));
  timers.ExpireAll();
  EXPECT_FALSE(stream2_cancelled);
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // Once another descriptor fills the budget, pressure pruning reclaims it.
  BidiStreamBudgetLease external_lease = budget->AcquirePrimary();
  EXPECT_TRUE(budget->IsUnderPressure());
  timers.ExpireAll();
  EXPECT_TRUE(stream2_cancelled);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{2});  // stream1 + external_lease

  external_lease.Release();
  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     ServerClosedIdleSecondaryDoesNotResumeAndReleasesBudget) {
  ParkedReads reads1;
  FakeTimers timers;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  promise<std::optional<Response>> stream2_read_promise;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    auto stream2 = std::make_unique<MockStream>();
    EXPECT_CALL(*stream2, Read).WillOnce([&] {
      return stream2_read_promise.get_future();
    });
    EXPECT_CALL(*stream2, Finish).WillOnce(Return(make_ready_future(Status{})));
    EXPECT_CALL(*stream2, Cancel).Times(AtMost(1));
    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                         RangeEndChunk(piggybacked_id, 200, "data", true)}));
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(60));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), storage::LimitedErrorCountResumePolicy(3)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads1)), options,
      std::function<bool()>{}, budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  stream2_read_promise.set_value(std::nullopt);
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     ServerClosedIdleStreamResumesWhenOnlySiblingIsSelfCancelled) {
  ParkedReads reads1;
  ParkedReads reads2;
  ParkedReads reads_resumed;
  promise<Status> finish1_p;
  promise<StatusOr<OpenStreamResult>> resume1_p;
  FakeTimers timers;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call)
      // 1st call: secondary stream2 opens with piggybacked r3 that completes
      // inline -> stream2 transitions to kIdle.
      .WillOnce([&](Request const& req) {
        std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
            RangeEndChunk(piggybacked_id, 200, "data", true)}));
      })
      // 2nd call: server closes idle stream2 while stream1 is self_cancelled
      // (draining). OnFinish must NOT drop stream2 as an idle secondary; it
      // must resume stream2 so the descriptor never drops to 0 streams.
      .WillOnce([&](Request const&) {
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(MakeParkedMockStream(reads_resumed)),
            Response{}}));
      })
      // 3rd call (if stream1 finishes): parked resume for stream1.
      .WillRepeatedly([&](Request const&) { return resume1_p.get_future(); });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(60));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), storage::LimitedErrorCountResumePolicy(3)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(
          MakeParkedMockStream(reads1, &finish1_p, nullptr, nullptr)),
      options, std::function<bool()>{}, budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  // Cancel both ranges on stream1 so stream1 self-cancels (self_cancelled=true,
  // resuming=true, finish_pending=true once its Read() completes).
  r1->Cancel();
  r2->Cancel();
  reads1.Cancel();

  // Now server closes idle stream2: stream1 is NOT an established live sibling,
  // so stream2 must resume cleanly.
  reads2.Cancel();
  finish1_p.set_value(PermanentError());

  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_TRUE(tested->IsOpen());

  tested->Cancel();
  reads_resumed.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl, IdleSecondaryStreamPrunedWhenOnReadBeatsOnWrite) {
  ParkedReads reads1;
  FakeTimers timers;
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(FakeSteadyClock::time_point{std::chrono::seconds{1000}});
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  promise<bool> stream2_write_promise;
  promise<std::optional<Response>> stream2_read1_promise;
  promise<std::optional<Response>> stream2_read2_promise;
  std::int64_t r4_id = 0;

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    auto stream2 = std::make_unique<MockStream>();
    EXPECT_CALL(*stream2, Write)
        .WillOnce([&](Request const& wreq, grpc::WriteOptions) {
          r4_id = wreq.read_ranges(0).read_id();
          return stream2_write_promise.get_future();
        });
    EXPECT_CALL(*stream2, Read)
        .WillOnce([&] { return stream2_read1_promise.get_future(); })
        .WillOnce([&] { return stream2_read2_promise.get_future(); });
    EXPECT_CALL(*stream2, Cancel).WillOnce([&] {
      stream2_read2_promise.set_value(std::nullopt);
    });
    EXPECT_CALL(*stream2, Finish)
        .WillOnce(Return(
            make_ready_future(Status(StatusCode::kCancelled, "pruned"))));

    return make_ready_future(make_status_or(
        OpenStreamResult{std::make_shared<OpenStream>(std::move(stream2)),
                         RangeEndChunk(piggybacked_id, 200, "data", true)}));
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(15));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), storage::LimitedErrorCountResumePolicy(3)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads1)), options,
      std::function<bool()>{}, budget, clock);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});  // opens stream2 and finishes inline
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  // Send r4 onto stream2 while keeping stream2's Write() pending.
  auto r4 = tested->Read({300, 100});
  ASSERT_NE(r4_id, 0);

  // Server delivers r4's complete response BEFORE OnWrite() fires.
  stream2_read1_promise.set_value(RangeEndChunk(r4_id, 300, "done", true));

  // Now resolve Write() -> OnWrite() must transition stream2 to kIdle and arm
  // the idle sweep timer so stream2 gets pruned after timeout.
  stream2_write_promise.set_value(true);
  clock->AdvanceTime(std::chrono::seconds(15));
  timers.ExpireAll();

  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});

  tested->Cancel();
  reads1.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     IdleSweepTimerCompletingSynchronouslyDoesNotRecurse) {
  ParkedReads reads1;
  ParkedReads reads2;
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  int timer_calls = 0;
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillRepeatedly([&timer_calls] {
    ++timer_calls;
    return make_ready_future(StatusOr<std::chrono::system_clock::time_point>(
        std::chrono::system_clock::now()));
  });
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
        RangeEndChunk(piggybacked_id, 200, "data", true)}));
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(60));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      CompletionQueue(mock_cq), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads1)), options,
      std::function<bool()>{}, budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  EXPECT_EQ(timer_calls, 1);
  EXPECT_EQ(tested->StreamSize(), std::size_t{2});

  tested->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     ArmIdleSweepTimerSurvivesSynchronousReleaseOfLastExternalOwner) {
  ParkedReads reads1;
  ParkedReads reads2;
  std::shared_ptr<ObjectDescriptorImpl> tested;
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, RunAsync).WillRepeatedly([](auto fn) { fn->exec(); });
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillOnce([&] {
    // Drop the last external reference synchronously while ArmIdleSweepTimer()
    // is in flight (ASan verifies no use-after-free on relock).
    tested.reset();
    return make_ready_future(StatusOr<std::chrono::system_clock::time_point>(
        std::chrono::system_clock::now()));
  });
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const& req) {
    std::int64_t const piggybacked_id = req.read_ranges(0).read_id();
    return make_ready_future(make_status_or(OpenStreamResult{
        std::make_shared<OpenStream>(MakeParkedMockStream(reads2)),
        RangeEndChunk(piggybacked_id, 200, "data", true)}));
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(60));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  tested = std::make_shared<ObjectDescriptorImpl>(
      CompletionQueue(mock_cq), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(MakeParkedMockStream(reads1)), options,
      std::function<bool()>{}, budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  std::weak_ptr<ObjectDescriptorImpl> weak = tested;
  auto r3 = tested->Read({200, 100});
  EXPECT_THAT(r3, NotNull());
  EXPECT_FALSE(tested);

  if (auto alive = weak.lock()) alive->Cancel();
  reads1.Cancel();
  reads2.Cancel();
  r1.reset();
  r2.reset();
  r3.reset();
  EXPECT_TRUE(weak.expired());
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

Response MakeCompletedRangesResponse(
    std::vector<std::int64_t> const& sent_ids) {
  Response done_resp;
  for (std::size_t i = 0; i < sent_ids.size(); ++i) {
    auto* d = done_resp.add_object_data_ranges();
    d->mutable_read_range()->set_read_id(sent_ids[i]);
    d->mutable_read_range()->set_read_offset(static_cast<std::int64_t>(i) *
                                             100);
    d->mutable_read_range()->set_read_length(4);
    SetContent(*d->mutable_checksummed_data(), absl::Cord("abcd"));
    d->set_range_end(true);
  }
  return done_resp;
}

TEST(ObjectDescriptorImpl,
     IdleSecondarySweepDoesNotPruneWhileSubsequentStreamIsOpening) {
  FakeTimers timers;
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(FakeSteadyClock::time_point{std::chrono::seconds{1000}});
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  std::vector<std::int64_t> sent_ids;
  promise<std::optional<Response>> stream1_read1_promise;
  promise<std::optional<Response>> stream1_read2_promise;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write)
      .Times(2)
      .WillRepeatedly([&](Request const& req, grpc::WriteOptions) {
        for (auto const& rr : req.read_ranges()) {
          sent_ids.push_back(rr.read_id());
        }
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&] { return stream1_read1_promise.get_future(); })
      .WillOnce([&] { return stream1_read2_promise.get_future(); });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).WillOnce([&] {
    stream1_read2_promise.set_value(std::nullopt);
  });

  promise<StatusOr<OpenStreamResult>> stream2_open_promise;
  MockFactory factory;
  EXPECT_CALL(factory, Call).WillOnce([&](Request const&) {
    return stream2_open_promise.get_future();
  });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(15));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), NoResume(), std::move(factories),
      google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options,
      std::function<bool()>{}, budget, clock);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  // Saturates stream1 and launches stream2 as an unresolved kOpening stream.
  auto r3 = tested->Read({200, 100});
  ASSERT_EQ(sent_ids.size(), std::size_t{2});
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{2});

  // Drain r1 and r2 on stream1 so stream1 becomes kIdle while stream2 is
  // still kOpening.
  stream1_read1_promise.set_value(MakeCompletedRangesResponse(sent_ids));
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // Fire the idle sweep while stream2 is still opening: stream1 must NOT be
  // pruned, and the sweep timer should re-arm.
  clock->AdvanceTime(std::chrono::seconds(30));
  timers.ExpireAll();
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{2});
  EXPECT_EQ(timers.pending(), std::size_t{1});

  // Now fail stream2's open: stream1 must remain open and keep its lease.
  r3->Cancel();
  stream2_open_promise.set_value(TransientError());
  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});
  EXPECT_TRUE(tested->IsOpen());

  tested->Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

TEST(ObjectDescriptorImpl,
     ServerClosedIdleStreamResumesWhileSubsequentStreamIsOpening) {
  FakeTimers timers;
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(4);

  std::vector<std::int64_t> sent_ids;
  promise<std::optional<Response>> stream1_read1_promise;
  promise<std::optional<Response>> stream1_read2_promise;
  auto stream1 = std::make_unique<MockStream>();
  EXPECT_CALL(*stream1, Write)
      .Times(2)
      .WillRepeatedly([&](Request const& req, grpc::WriteOptions) {
        for (auto const& rr : req.read_ranges()) {
          sent_ids.push_back(rr.read_id());
        }
        return make_ready_future(true);
      });
  EXPECT_CALL(*stream1, Read)
      .WillOnce([&] { return stream1_read1_promise.get_future(); })
      .WillOnce([&] { return stream1_read2_promise.get_future(); });
  EXPECT_CALL(*stream1, Finish).WillOnce(Return(make_ready_future(Status{})));
  EXPECT_CALL(*stream1, Cancel).Times(AtMost(1));

  promise<StatusOr<OpenStreamResult>> stream2_open_promise;
  promise<std::optional<Response>> resumed_read_promise;
  MockFactory factory;
  EXPECT_CALL(factory, Call)
      .WillOnce(
          [&](Request const&) { return stream2_open_promise.get_future(); })
      .WillOnce([&](Request const&) {
        auto resumed = std::make_unique<MockStream>();
        EXPECT_CALL(*resumed, Read).WillOnce([&] {
          return resumed_read_promise.get_future();
        });
        EXPECT_CALL(*resumed, Finish)
            .WillOnce(Return(make_ready_future(Status{})));
        EXPECT_CALL(*resumed, Cancel).WillOnce([&] {
          resumed_read_promise.set_value(std::nullopt);
        });
        return make_ready_future(make_status_or(OpenStreamResult{
            std::make_shared<OpenStream>(std::move(resumed)), Response{}}));
      });

  Options options =
      BoundedOptions(4, 2, 16 * 1024 * 1024L)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(60));
  OpenStreamFactories factories;
  factories.make_stream = factory.AsStdFunction();
  auto tested = std::make_shared<ObjectDescriptorImpl>(
      timers.MakeQueue(), storage::LimitedErrorCountResumePolicy(3)(),
      std::move(factories), google::storage::v2::BidiReadObjectSpec{},
      std::make_shared<OpenStream>(std::move(stream1)), options,
      std::function<bool()>{}, budget);
  tested->Start(Response{});

  auto r1 = tested->Read({0, 100});
  auto r2 = tested->Read({100, 100});
  auto r3 = tested->Read({200, 100});
  ASSERT_EQ(sent_ids.size(), std::size_t{2});

  stream1_read1_promise.set_value(MakeCompletedRangesResponse(sent_ids));

  // Server closes idle stream1 while stream2 is still kOpening; stream1 must
  // resume rather than dropping to zero streams if stream2 fails to open.
  r3->Cancel();
  stream1_read2_promise.set_value(std::nullopt);
  stream2_open_promise.set_value(TransientError());

  EXPECT_EQ(tested->StreamSize(), std::size_t{1});
  EXPECT_EQ(budget->in_use(), std::size_t{1});
  EXPECT_TRUE(tested->IsOpen());

  tested->Cancel();
  tested.reset();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

// Self-contained thread-safe fake streaming RPC used for multi-threaded TSAN
// stress testing of bounded multi-stream scale-out, failover, cancellation,
// budget contention, and coalesced idle pruning.
class StressFakeRpc
    : public google::cloud::AsyncStreamingReadWriteRpc<Request, Response> {
 public:
  explicit StressFakeRpc(CompletionQueue cq) : cq_(std::move(cq)) {}

  void Cancel() override {
    std::unique_lock<std::mutex> lk(mu_);
    if (cancelled_) return;
    cancelled_ = true;
    auto p = std::move(read_waiter_);
    read_waiter_.reset();
    lk.unlock();
    if (p) p->set_value(std::nullopt);
  }

  future<bool> Start() override { return make_ready_future(true); }
  future<bool> StartWithCorkedInitialMetadata() override {
    return make_ready_future(true);
  }

  future<std::optional<Response>> Read() override {
    std::unique_lock<std::mutex> lk(mu_);
    if (cancelled_) return make_ready_future(std::optional<Response>{});
    if (!responses_.empty()) {
      Response r = std::move(responses_.front());
      responses_.pop_front();
      return make_ready_future(std::make_optional(std::move(r)));
    }
    promise<std::optional<Response>> p;
    future<std::optional<Response>> f = p.get_future();
    read_waiter_ = std::move(p);
    return f;
  }

  future<bool> Write(Request const& req, grpc::WriteOptions) override {
    std::unique_lock<std::mutex> lk(mu_);
    if (cancelled_) return make_ready_future(false);
    for (auto const& rr : req.read_ranges()) {
      Response resp;
      auto* d = resp.add_object_data_ranges();
      d->mutable_read_range()->set_read_id(rr.read_id());
      d->mutable_read_range()->set_read_offset(rr.read_offset());
      d->mutable_read_range()->set_read_length(4);
      d->mutable_checksummed_data()->set_content("abcd");
      d->set_range_end(true);
      responses_.push_back(std::move(resp));
    }
    if (read_waiter_ && !responses_.empty()) {
      Response r = std::move(responses_.front());
      responses_.pop_front();
      auto p = std::move(*read_waiter_);
      read_waiter_.reset();
      lk.unlock();
      cq_.RunAsync([p = std::move(p), r = std::move(r)]() mutable {
        p.set_value(std::make_optional(std::move(r)));
      });
    }
    return make_ready_future(true);
  }

  future<bool> WritesDone() override { return make_ready_future(true); }
  future<Status> Finish() override {
    std::scoped_lock<std::mutex> lk(mu_);
    return make_ready_future(
        cancelled_ ? Status(StatusCode::kCancelled, "cancelled") : Status{});
  }
  RpcMetadata GetRequestMetadata() const override { return {}; }

 private:
  CompletionQueue cq_;
  std::mutex mu_;
  bool cancelled_ = false;
  std::deque<Response> responses_;
  std::optional<promise<std::optional<Response>>> read_waiter_;
};

OpenStreamFactory MakeStressOpenStreamFactory(CompletionQueue cq,
                                              std::atomic<int>& open_attempts) {
  return [cq = std::move(cq), &open_attempts](Request const& req) mutable {
    int const n = open_attempts.fetch_add(1, std::memory_order_relaxed);
    // Inject periodic transient open failures to exercise failover & backoff.
    if (n % 5 == 2) {
      return cq.MakeRelativeTimer(std::chrono::milliseconds(1))
          .then([](auto) -> StatusOr<OpenStreamResult> {
            return TransientError();
          });
    }
    Response first_resp;
    for (auto const& rr : req.read_ranges()) {
      auto* d = first_resp.add_object_data_ranges();
      d->mutable_read_range()->set_read_id(rr.read_id());
      d->mutable_read_range()->set_read_offset(rr.read_offset());
      d->mutable_read_range()->set_read_length(4);
      d->mutable_checksummed_data()->set_content("abcd");
      d->set_range_end(true);
    }
    auto rpc = std::make_unique<StressFakeRpc>(cq);
    auto open_stream = std::make_shared<OpenStream>(std::move(rpc));
    return cq.MakeRelativeTimer(std::chrono::milliseconds(1))
        .then([open_stream = std::move(open_stream),
               first_resp = std::move(first_resp)](
                  auto) mutable -> StatusOr<OpenStreamResult> {
          return OpenStreamResult{std::move(open_stream),
                                  std::move(first_resp)};
        });
  };
}

void RunStressWorker(
    std::vector<std::shared_ptr<ObjectDescriptorImpl>> const& descriptors,
    int worker_index, std::atomic<int>& completed_reads) {
  for (int iter = 0; iter < 40; ++iter) {
    auto const& desc = descriptors[(worker_index + iter) % descriptors.size()];
    std::int64_t const len = (iter % 3 == 0) ? 8192 : 64;
    auto reader = desc->Read({iter * 64, len});
    if ((worker_index + iter) % 7 == 0) {
      reader->Cancel();
    } else {
      for (;;) {
        auto r = reader->Read().get();
        if (std::holds_alternative<Status>(r)) {
          EXPECT_THAT(std::get<Status>(r), IsOk());
          break;
        }
      }
      completed_reads.fetch_add(1, std::memory_order_relaxed);
    }
    if (iter % 10 == 9) {
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
  }
}

TEST(ObjectDescriptorImpl, MultiThreadedBoundedScaleOutAndIdlePruningStress) {
  internal::AutomaticallyCreatedBackgroundThreads pool(8);
  CompletionQueue cq = pool.cq();
  std::shared_ptr<BidiStreamBudget> budget = BidiStreamBudget::Create(6);
  std::atomic<int> open_attempts{0};
  std::atomic<int> completed_reads{0};
  OpenStreamFactory make_open_stream =
      MakeStressOpenStreamFactory(cq, open_attempts);

  Options options =
      BoundedOptions(4, 2, 4096)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::milliseconds(10));

  // Create 4 descriptors sharing one tight budget (cap 6 -> 4 primaries + at
  // most 2 concurrent secondaries across all 4 descriptors).
  std::vector<std::shared_ptr<ObjectDescriptorImpl>> descriptors;
  descriptors.reserve(4);
  for (int d = 0; d < 4; ++d) {
    OpenStreamFactories factories;
    factories.make_stream = make_open_stream;
    factories.make_subsequent_stream = make_open_stream;
    factories.make_clean_resume_stream = make_open_stream;
    auto primary =
        std::make_shared<OpenStream>(std::make_unique<StressFakeRpc>(cq));
    // `LimitedErrorCountResumePolicy` counts cumulative errors across the
    // stream's lifetime, so give it headroom for 20% injected transient
    // failures across concurrent workers.
    auto desc = std::make_shared<ObjectDescriptorImpl>(
        cq, storage::LimitedErrorCountResumePolicy(1000)(),
        std::move(factories), google::storage::v2::BidiReadObjectSpec{},
        std::move(primary), options, std::function<bool()>{}, budget);
    desc->Start(Response{});
    descriptors.push_back(std::move(desc));
  }
  EXPECT_EQ(budget->in_use(), std::size_t{4});

  // 12 concurrent worker threads hammer all 4 descriptors with mixed sizes,
  // random cancellations, and brief idle pauses to trigger pruning & reuse.
  std::vector<std::thread> workers;
  workers.reserve(12);
  for (int t = 0; t < 12; ++t) {
    workers.emplace_back([&descriptors, t, &completed_reads] {
      RunStressWorker(descriptors, t, completed_reads);
    });
  }
  for (std::thread& w : workers) w.join();

  EXPECT_GT(completed_reads.load(), 0);
  // Allow idle secondary streams to prune back to 1 per descriptor.
  auto const all_pruned = [&] {
    return budget->in_use() == descriptors.size() &&
           std::all_of(descriptors.begin(), descriptors.end(),
                       [](std::shared_ptr<ObjectDescriptorImpl> const& desc) {
                         return desc->StreamSize() == std::size_t{1};
                       });
  };
  auto const deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline && !all_pruned()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  for (auto const& desc : descriptors) {
    EXPECT_EQ(desc->StreamSize(), std::size_t{1});
  }
  EXPECT_EQ(budget->in_use(), descriptors.size());
  // Tear down all descriptors concurrently and verify zero leaked leases.
  for (auto& desc : descriptors) {
    desc->Cancel();
    desc.reset();
  }
  pool.Shutdown();
  EXPECT_EQ(budget->in_use(), std::size_t{0});
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"
#include <string_view>

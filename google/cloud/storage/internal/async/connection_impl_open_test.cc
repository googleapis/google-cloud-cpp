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

#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/internal/async/connection_impl.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/async/options.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/internal/tracked_features.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_resume_policy.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/options.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "absl/strings/match.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <opentelemetry/metrics/provider.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::MockCompletionQueueImpl;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::ScopedLog;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::google::protobuf::TextFormat;
using ::testing::_;
using ::testing::AllOf;
using ::testing::AtLeast;
using ::testing::ByMove;
using ::testing::Contains;
using ::testing::Each;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::HasSubstr;
using ::testing::InvokeWithoutArgs;
using ::testing::IsEmpty;
using ::testing::IsNull;
using ::testing::Key;
using ::testing::NiceMock;
using ::testing::Not;
using ::testing::NotNull;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::Return;
using ::testing::SizeIs;
using ::testing::VariantWith;

using BidiReadStream = google::cloud::AsyncStreamingReadWriteRpc<
    google::storage::v2::BidiReadObjectRequest,
    google::storage::v2::BidiReadObjectResponse>;
using MockStream = google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
    google::storage::v2::BidiReadObjectRequest,
    google::storage::v2::BidiReadObjectResponse>;

auto constexpr kAuthority = "storage.googleapis.com";
auto constexpr kRetryAttempts = 2;

// The `[gcs-retry]` records, in order. Everything else the library logs is
// noise for these tests.
std::vector<std::string> RetryRecords(ScopedLog& log) {
  std::vector<std::string> records;
  for (auto const& line : log.ExtractLines()) {
    if (absl::StrContains(line, "[gcs-retry]")) records.push_back(line);
  }
  return records;
}

std::unique_ptr<BidiReadStream> MakeParkedStream(
    AsyncSequencer<bool>& sequencer, std::string read_name = "Read",
    Status finish_status = Status{}) {
  auto stream = std::make_unique<NiceMock<MockStream>>();
  ON_CALL(*stream, Start).WillByDefault([] { return make_ready_future(true); });
  ON_CALL(*stream, Write).WillByDefault([](auto const&, auto) {
    return make_ready_future(true);
  });
  ON_CALL(*stream, Read)
      .WillByDefault(
          [&sequencer, read_name = std::move(read_name), n = 0]() mutable {
            using Response = google::storage::v2::BidiReadObjectResponse;
            if (n++ == 0) {
              return make_ready_future(std::optional<Response>(Response{}));
            }
            return sequencer.PushBack(read_name).then(
                [](auto) { return std::optional<Response>(); });
          });
  ON_CALL(*stream, Finish)
      .WillByDefault([finish_status = std::move(finish_status)] {
        return make_ready_future(finish_status);
      });
  return stream;
}

std::unique_ptr<BidiReadStream> MakeFailingStream(
    Status status = TransientError()) {
  auto stream = std::make_unique<NiceMock<MockStream>>();
  ON_CALL(*stream, Start).WillByDefault([] {
    return make_ready_future(false);
  });
  ON_CALL(*stream, Finish).WillByDefault([status = std::move(status)] {
    return make_ready_future(status);
  });
  return stream;
}

auto TestOptions(Options options = {}) {
  using ms = std::chrono::milliseconds;
  options = internal::MergeOptions(
      std::move(options),
      Options{}
          .set<GrpcNumChannelsOption>(1)
          // By default, disable timeouts, most tests are simpler without them.
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(0))
          // By default, disable resumes, most tests are simpler without them.
          .set<storage::ResumePolicyOption>(
              storage::LimitedErrorCountResumePolicy(0))
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(kRetryAttempts)
                  .clone())
          .set<storage::BackoffPolicyOption>(
              storage::ExponentialBackoffPolicy(ms(1), ms(2), 2.0).clone()));
  return DefaultOptionsAsync(std::move(options));
}

std::unique_ptr<BidiReadStream> MakeErrorStream(AsyncSequencer<void>& sequencer,
                                                Status const& status) {
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Start).WillOnce([&] {
    return sequencer.PushBack("Start").then([](auto) { return false; });
  });
  EXPECT_CALL(*stream, Finish).WillOnce([&, status] {
    return sequencer.PushBack("Finish").then([status](auto) { return status; });
  });
  EXPECT_CALL(*stream, Cancel).WillRepeatedly([] {});
  return std::unique_ptr<BidiReadStream>(std::move(stream));
}

Status RedirectError(std::string_view handle, std::string_view token) {
  auto make_details = [&] {
    auto redirected = google::storage::v2::BidiReadObjectRedirectedError{};
    redirected.mutable_read_handle()->set_handle(std::string(handle));
    redirected.set_routing_token(std::string(token));
    auto details_proto = google::rpc::Status{};
    details_proto.set_code(grpc::StatusCode::ABORTED);
    details_proto.set_message("redirect");
    (void)details_proto.add_details()->PackFrom(redirected);

    std::string details;
    (void)details_proto.SerializeToString(&details);
    return details;
  };

  return google::cloud::MakeStatusFromRpcError(
      grpc::Status(grpc::StatusCode::ABORTED, "redirect", make_details()));
}

// Verify we can open a stream, without retries, timeouts, or any other
// difficulties. This test does not read any data.
TEST(AsyncConnectionImplTest, OpenSimple) {
  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 42
    if_metageneration_match: 7
  )pb";
  auto constexpr kMetadataText = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    name: "test-object"
    generation: 42
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const& options) {
        // Verify at least one option is initialized with the correct value.
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);

        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&sequencer]() {
          return sequencer.PushBack("Start").then(
              [](auto f) { return f.get(); });
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [=, &sequencer](
                    google::storage::v2::BidiReadObjectRequest const& request,
                    grpc::WriteOptions) {
                  auto expected = google::storage::v2::BidiReadObjectRequest{};
                  EXPECT_TRUE(TextFormat::ParseFromString(
                      kExpectedRequest, expected.mutable_read_object_spec()));
                  EXPECT_THAT(request, IsProtoEqual(expected));
                  return sequencer.PushBack("Write").then(
                      [](auto f) { return f.get(); });
                });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&]() {
              return sequencer.PushBack("Read").then(
                  [=](auto f) -> std::optional<
                                  google::storage::v2::BidiReadObjectResponse> {
                    if (!f.get()) return std::nullopt;
                    auto constexpr kHandleText = R"pb(
                      handle: "handle-12345"
                    )pb";
                    auto response =
                        google::storage::v2::BidiReadObjectResponse{};
                    EXPECT_TRUE(TextFormat::ParseFromString(
                        kMetadataText, response.mutable_metadata()));
                    EXPECT_TRUE(TextFormat::ParseFromString(
                        kHandleText, response.mutable_read_handle()));
                    return response;
                  });
            })
            .WillOnce([&sequencer]() {
              return sequencer.PushBack("Read[N]").then(
                  [](auto f) -> std::optional<
                                 google::storage::v2::BidiReadObjectResponse> {
                    if (!f.get()) return std::nullopt;
                    return google::storage::v2::BidiReadObjectResponse{};
                  });
            });
        EXPECT_CALL(*stream, Cancel).WillOnce([&sequencer]() {
          (void)sequencer.PushBack("Cancel");
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status{}; });
        });

        return std::unique_ptr<BidiReadStream>(std::move(stream));
      })
      .WillRepeatedly([](CompletionQueue const&,
                         std::shared_ptr<grpc::ClientContext> const&,
                         google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<NiceMock<MockStream>>();
        ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([] {
          return make_ready_future(false);
        }));
        ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
          return make_ready_future(Status{});
        }));
        ON_CALL(*stream, Cancel).WillByDefault([] {});
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([](std::chrono::nanoseconds) {
        return make_ready_future(
            StatusOr<std::chrono::system_clock::time_point>(
                std::chrono::system_clock::now()));
      });
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions());

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending = connection->Open({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(true);

  auto p = pending.get();
  ASSERT_THAT(p, IsOkAndHolds(NotNull()));
  auto descriptor = *std::move(p);

  auto expected_metadata = google::storage::v2::Object{};
  EXPECT_TRUE(TextFormat::ParseFromString(kMetadataText, &expected_metadata));
  EXPECT_THAT(descriptor->metadata(),
              Optional(IsProtoEqual(expected_metadata)));

  // Deleting the descriptor should cancel the stream, and start the background
  // operations to call `Finish()`.
  descriptor.reset();

  auto last_read = sequencer.PopFrontWithName();
  EXPECT_EQ(last_read.second, "Read[N]");
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Cancel");
  next.first.set_value(true);
  last_read.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

TEST(AsyncConnectionImplTest, HandleRedirectErrors) {
  auto constexpr kExpectedRequest0 = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 24
    if_generation_match: 42
  )pb";
  auto constexpr kExpectedRequestN = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 24
    if_generation_match: 42
    read_handle { handle: "test-read-handle" }
    routing_token: "test-routing-token"
  )pb";

  AsyncSequencer<void> sequencer;
  auto make_redirect_stream = [&sequencer](char const* expected_text) {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Start).WillOnce([&] {
      return sequencer.PushBack("Start").then([](auto) { return true; });
    });
    EXPECT_CALL(*stream, Write)
        .WillOnce([&sequencer, expected_text](
                      google::storage::v2::BidiReadObjectRequest const& r,
                      grpc::WriteOptions) {
          auto expected = google::storage::v2::BidiReadObjectSpec{};
          EXPECT_TRUE(TextFormat::ParseFromString(expected_text, &expected));
          EXPECT_THAT(r.read_object_spec(), IsProtoEqual(expected));
          return sequencer.PushBack("Write").then([](auto) { return true; });
        });
    EXPECT_CALL(*stream, Read).WillOnce([&] {
      return sequencer.PushBack("Read").then([](auto) {
        return std::optional<google::storage::v2::BidiReadObjectResponse>();
      });
    });
    EXPECT_CALL(*stream, Finish).WillOnce([&] {
      return sequencer.PushBack("Finish").then([](auto) {
        return RedirectError("test-read-handle", "test-routing-token");
      });
    });
    EXPECT_CALL(*stream, Cancel).WillRepeatedly([] {});
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  };

  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&] { return make_redirect_stream(kExpectedRequest0); })
      .WillOnce([&] { return make_redirect_stream(kExpectedRequestN); })
      .WillOnce([&] { return make_redirect_stream(kExpectedRequestN); });

  // Easier to just use a real CQ vs. mock its behavior.
  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<AsyncConnectionImpl>(
      pool.cq(), std::shared_ptr<GrpcChannelRefresh>(), mock, TestOptions());

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest0, &request));
  auto pending = connection->Open({std::move(request), connection->options()});

  for (int i = 0; i != kRetryAttempts + 1; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Start");
    next.first.set_value();

    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Write");
    next.first.set_value();

    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Read");
    next.first.set_value();

    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Finish");
    next.first.set_value();
  }

  ASSERT_THAT(pending.get(), StatusIs(StatusCode::kAborted));
}

TEST(AsyncConnectionImplTest, StopOnPermanentError) {
  ScopedLog log;

  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 24
    if_generation_match: 42
  )pb";

  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject).WillOnce([&]() {
    return MakeErrorStream(sequencer, PermanentError());
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions());

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending = connection->Open({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value();

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value();

  auto response = pending.get();
  ASSERT_THAT(response, StatusIs(PermanentError().code()));

  // A permanent error is never retried, so there is nothing to report.
  EXPECT_THAT(log.ExtractLines(), Not(Contains(HasSubstr("[gcs-retry]"))));
}

// Opens a stream with @p options and returns the metadata the connection set
// on the `grpc::ClientContext`. The stream fails with a permanent error, so a
// single `AsyncBidiReadObject()` call is all the test needs to observe.
std::multimap<std::string, std::string> OpenAndCaptureMetadata(
    Options options) {
  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
  )pb";

  ValidateMetadataFixture fixture;
  std::multimap<std::string, std::string> metadata;
  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const&) {
        metadata = fixture.GetMetadata(*context);
        return MakeErrorStream(sequencer, PermanentError());
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions(std::move(options)));

  auto request = google::storage::v2::BidiReadObjectSpec{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending = connection->Open({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value();

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value();

  EXPECT_THAT(pending.get(), StatusIs(PermanentError().code()));
  return metadata;
}

TEST(AsyncConnectionImplTest, OpenFeatureHeaderWithMultiStream) {
  std::string const expected =
      EncodeFeatureMask(FeatureBit(TrackedFeature::kMultistreamInMrd));
  EXPECT_THAT(
      OpenAndCaptureMetadata(
          Options{}.set<storage::EnableMultiStreamOptimizationOption>(true)),
      Contains(Pair(kFeaturesHeader, expected)));
}

TEST(AsyncConnectionImplTest, OpenFeatureHeaderWithoutMultiStream) {
  EXPECT_THAT(
      OpenAndCaptureMetadata(
          Options{}.set<storage::EnableMultiStreamOptimizationOption>(false)),
      Not(Contains(Key(kFeaturesHeader))));
}

// The header is not something only the first stream carries. With the
// multi-stream optimization on, the descriptor opens subsequent streams on
// demand via `MakeSubsequentStream()`, and later re-opens streams on resume.
// All of them go through the same factory, so this test opens a descriptor,
// triggers a subsequent stream, and checks every `AsyncBidiReadObject()` call.
TEST(AsyncConnectionImplTest, OpenFeatureHeaderOnEveryDescriptorStream) {
  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
  )pb";
  std::string const expected =
      EncodeFeatureMask(FeatureBit(TrackedFeature::kMultistreamInMrd));

  ValidateMetadataFixture fixture;
  std::vector<std::multimap<std::string, std::string>> metadata;
  AsyncSequencer<bool> sequencer;

  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      // `AtLeast(2)` matters: with a single stream the test would pass
      // without exercising the descriptor's own opens at all.
      .Times(AtLeast(2))
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const&) {
        metadata.push_back(fixture.GetMetadata(*context));
        return MakeParkedStream(sequencer);
      })
      .WillRepeatedly([&](CompletionQueue const&,
                          std::shared_ptr<grpc::ClientContext> const& context,
                          google::cloud::internal::ImmutableOptions const&) {
        metadata.push_back(fixture.GetMetadata(*context));
        return MakeFailingStream();
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([](std::chrono::nanoseconds) {
        return make_ready_future(
            StatusOr<std::chrono::system_clock::time_point>(
                std::chrono::system_clock::now()));
      });
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions(
          Options{}.set<storage::EnableMultiStreamOptimizationOption>(true)));

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto p = connection->Open({std::move(request), connection->options()}).get();
  ASSERT_THAT(p, IsOkAndHolds(NotNull()));
  auto descriptor = *std::move(p);
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      descriptor->Read({0, 100});
  descriptor->MakeSubsequentStream();
  descriptor.reset();

  // Release the parked read so the stream can wind down.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(false);

  ASSERT_THAT(metadata, SizeIs(Ge(2)));
  EXPECT_THAT(metadata, Each(Contains(Pair(kFeaturesHeader, expected))));
}

TEST(AsyncConnectionImplTest, TooManyTransientErrors) {
  ScopedLog log;

  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 24
    if_generation_match: 42
  )pb";

  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .Times(kRetryAttempts + 1)
      .WillRepeatedly(
          [&]() { return MakeErrorStream(sequencer, TransientError()); });

  // Easier to just use a real CQ vs. mock its behavior.
  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<AsyncConnectionImpl>(
      pool.cq(), std::shared_ptr<GrpcChannelRefresh>(), mock, TestOptions());

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending = connection->Open({std::move(request), connection->options()});

  for (int i = 0; i != kRetryAttempts + 1; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Start");
    next.first.set_value();

    next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "Finish");
    next.first.set_value();
  }

  ASSERT_THAT(pending.get(), StatusIs(TransientError().code()));

  // `kRetryAttempts` retries are granted, so the first two failures are
  // reported and the third -- the attempt on which the loop gives up -- is
  // not. That last failure reaches the caller as the returned `Status`.
  auto const matches = [](int attempt) {
    return AllOf(HasSubstr("[gcs-retry]"), HasSubstr("Open"),
                 HasSubstr("test-only-invalid/test-object"),
                 HasSubstr("attempt " + std::to_string(attempt)));
  };
  EXPECT_THAT(RetryRecords(log), ElementsAre(matches(1), matches(2)));
}

// A download that succeeds must say nothing, including while the descriptor
// winds down.
//
// When a stream ends cleanly the descriptor re-opens it anyway, because
// `ResumePolicy::OnFinish()` returns `kContinue` for an OK status. That
// re-open routinely loses a race with teardown and fails with an internal
// "stream closed successfully" error, which this retry policy counts as
// transient and retries. Reporting it would put a warning on a read that in
// fact succeeded, so the factory handed to the descriptor does not log.
//
// This is a regression test for real behaviour: against the storage-testbench
// this fired on roughly a third of healthy reads, and on every descriptor
// opened without a range.
//
// Note the resume itself is a different matter. A resume that *fails* is
// still reported, by `ObjectDescriptorImpl::Resume()`; that is covered in
// `object_descriptor_impl_test.cc`. Here every resume ultimately succeeds, so
// there is nothing legitimate to report.
void VerifyResumeReopenIsSilent(Options extra_options,
                                bool expect_retry_token) {
  testing_util::ScopedEnvironment env("GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS",
                                      std::nullopt);
  ScopedLog log;
  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
  )pb";
  std::string const expected_features =
      EncodeFeatureMask(FeatureBit(TrackedFeature::kMultistreamInMrd));

  ValidateMetadataFixture fixture;
  std::vector<std::multimap<std::string, std::string>> metadata;
  std::vector<std::string> tokens;
  AsyncSequencer<bool> sequencer;

  // The stream the caller opens on. It serves one response, then ends
  // cleanly, which is what prompts the descriptor to resume.
  auto closing_stream = [] {
    auto stream = std::make_unique<NiceMock<MockStream>>();
    ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(true);
    }));
    ON_CALL(*stream, Write).WillByDefault([](auto const&, auto) {
      return make_ready_future(true);
    });
    ON_CALL(*stream, Read).WillByDefault(InvokeWithoutArgs([n = 0]() mutable {
      using Response = google::storage::v2::BidiReadObjectResponse;
      // The first read satisfies the open; the stream then ends.
      if (n++ == 0) {
        return make_ready_future(std::optional<Response>(Response{}));
      }
      return make_ready_future(std::optional<Response>());
    }));
    ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(Status{});
    }));
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  };

  // A stream shaped like the one teardown produces: it never starts, and
  // finishing it reports success. `OpenObject` turns that into a transient
  // `kInternal` error, which the retry policy retries.
  auto teardown_stream = [] {
    auto stream = std::make_unique<NiceMock<MockStream>>();
    ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(false);
    }));
    ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(Status{});
    }));
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  };

  // The stream the resume settles on must not end cleanly:
  // `LimitedErrorCountResumePolicy` only counts failures, so an OK finish
  // always answers `kContinue` and a stream that keeps closing cleanly would
  // be resumed forever. `MakeParkedStream()` leaves the descriptor in the
  // state a healthy session is normally in.
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      // `AtLeast(3)` matters: without it the test would pass simply because
      // no resume ever happened, which is the bug it is meant to catch.
      .Times(AtLeast(3))
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        metadata.push_back(fixture.GetMetadata(*context));
        tokens.push_back(options->get<GrpcAttemptIdempotencyTokenOption>());
        return closing_stream();
      })
      // The first re-open loses the race with teardown and fails transiently.
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        metadata.push_back(fixture.GetMetadata(*context));
        tokens.push_back(options->get<GrpcAttemptIdempotencyTokenOption>());
        return teardown_stream();
      })
      // Its retry succeeds, so the resume completes and nothing has gone
      // wrong from the caller's point of view.
      .WillRepeatedly(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const& context,
              google::cloud::internal::ImmutableOptions const& options) {
            metadata.push_back(fixture.GetMetadata(*context));
            tokens.push_back(options->get<GrpcAttemptIdempotencyTokenOption>());
            return MakeParkedStream(sequencer);
          });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([](std::chrono::nanoseconds) {
        return make_ready_future(
            StatusOr<std::chrono::system_clock::time_point>(
                std::chrono::system_clock::now()));
      });
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      // Allow a resume, which the default test options switch off.
      TestOptions(
          std::move(extra_options)
              .set<storage::ResumePolicyOption>(
                  storage::LimitedErrorCountResumePolicy(1))
              .set<storage::EnableMultiStreamOptimizationOption>(true)));

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto p = connection->Open({std::move(request), connection->options()}).get();
  ASSERT_THAT(p, IsOkAndHolds(NotNull()));
  auto descriptor = *std::move(p);
  descriptor.reset();

  // Release the parked read so the stream can wind down.
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(false);

  ASSERT_THAT(metadata, SizeIs(Ge(3)));
  EXPECT_THAT(metadata,
              Each(Contains(Pair(kFeaturesHeader, expected_features))));
  EXPECT_THAT(RetryRecords(log), IsEmpty());
  ASSERT_THAT(tokens, SizeIs(Ge(3)));
  if (expect_retry_token) {
    EXPECT_THAT(tokens[0], Not(IsEmpty()));
    EXPECT_THAT(tokens[1], Not(IsEmpty()));
    EXPECT_NE(tokens[0], tokens[1]);
    EXPECT_EQ(tokens[1], tokens[2]);
  } else {
    EXPECT_THAT(tokens, Each(IsEmpty()));
  }
}

TEST(AsyncConnectionImplTest, ResumeReopenIsSilent) {
  VerifyResumeReopenIsSilent(Options{}, /*expect_retry_token=*/false);
}

TEST(AsyncConnectionImplTest, ResumeReopenIsSilentWithOTelMetrics) {
  VerifyResumeReopenIsSilent(
      Options{}.set<storage_experimental::EnableOTelMetricsOption>(true),
      /*expect_retry_token=*/true);
}

TEST(AsyncConnectionImplTest, OpenWithReadRanges) {
  auto constexpr kExpectedRequestSpec = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
    generation: 42
    if_metageneration_match: 7
  )pb";
  auto constexpr kExpectedRequest = R"pb(
    read_object_spec {
      bucket: "test-only-invalid"
      object: "test-object"
      generation: 42
      if_metageneration_match: 7
    }
    read_ranges { read_offset: 0 read_length: 1024 read_id: 1 }
    read_ranges { read_offset: 2048 read_length: 4096 read_id: 2 }
  )pb";
  auto constexpr kMetadataText = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    name: "test-object"
    generation: 42
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const& options) {
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);

        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&sequencer]() {
          return sequencer.PushBack("Start").then(
              [](auto f) { return f.get(); });
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [=, &sequencer](
                    google::storage::v2::BidiReadObjectRequest const& request,
                    grpc::WriteOptions) {
                  auto expected = google::storage::v2::BidiReadObjectRequest{};
                  EXPECT_TRUE(
                      TextFormat::ParseFromString(kExpectedRequest, &expected));
                  EXPECT_THAT(request, IsProtoEqual(expected));
                  return sequencer.PushBack("Write").then(
                      [](auto f) { return f.get(); });
                });
        EXPECT_CALL(*stream, Read)
            .WillOnce([&]() {
              return sequencer.PushBack("Read").then(
                  [=](auto f) -> std::optional<
                                  google::storage::v2::BidiReadObjectResponse> {
                    if (!f.get()) return std::nullopt;
                    auto constexpr kHandleText = R"pb(
                      handle: "handle-12345"
                    )pb";
                    auto response =
                        google::storage::v2::BidiReadObjectResponse{};
                    EXPECT_TRUE(TextFormat::ParseFromString(
                        kMetadataText, response.mutable_metadata()));
                    EXPECT_TRUE(TextFormat::ParseFromString(
                        kHandleText, response.mutable_read_handle()));
                    return response;
                  });
            })
            .WillOnce([&sequencer]() {
              return sequencer.PushBack("Read[N]").then(
                  [](auto f) -> std::optional<
                                 google::storage::v2::BidiReadObjectResponse> {
                    if (!f.get()) return std::nullopt;
                    return google::storage::v2::BidiReadObjectResponse{};
                  });
            });
        EXPECT_CALL(*stream, Cancel).WillOnce([&sequencer]() {
          (void)sequencer.PushBack("Cancel");
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&sequencer]() {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status{}; });
        });

        return std::unique_ptr<BidiReadStream>(std::move(stream));
      })
      .WillRepeatedly([](CompletionQueue const&,
                         std::shared_ptr<grpc::ClientContext> const&,
                         google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<NiceMock<MockStream>>();
        ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([] {
          return make_ready_future(false);
        }));
        ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
          return make_ready_future(Status{});
        }));
        ON_CALL(*stream, Cancel).WillByDefault([] {});
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([](std::chrono::nanoseconds) {
        return make_ready_future(
            StatusOr<std::chrono::system_clock::time_point>(
                std::chrono::system_clock::now()));
      });
  // Destroying the descriptor cancels its two pre-warmed ranges, which no
  // reader has claimed.
  EXPECT_CALL(*mock_cq, RunAsyncOrInline)
      .WillOnce([](std::unique_ptr<google::cloud::internal::RunAsyncBase> f) {
        f->exec();
      });
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions());

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequestSpec, &request));
  auto options =
      connection->options().set<ReadRangesOption>({{0, 1024}, {2048, 4096}});
  auto pending = connection->Open({std::move(request), std::move(options)});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Write");
  next.first.set_value(true);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(true);

  auto p = pending.get();
  ASSERT_THAT(p, IsOkAndHolds(NotNull()));
  auto descriptor = *std::move(p);

  descriptor.reset();

  auto last_read = sequencer.PopFrontWithName();
  EXPECT_EQ(last_read.second, "Read[N]");
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Cancel");
  next.first.set_value(true);
  last_read.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);
}

/// @test Verify that `AsyncConnectionImpl::Open()` passes its completion queue
/// to the `ObjectDescriptorImpl` it creates, so destroying the descriptor
/// schedules cancellation of active range reads on that queue.
TEST(AsyncConnectionImplTest, OpenPassesCompletionQueueToDescriptor) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&sequencer](CompletionQueue const&,
                             std::shared_ptr<grpc::ClientContext> const&,
                             google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<NiceMock<MockStream>>();
        ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([] {
          return make_ready_future(true);
        }));
        ON_CALL(*stream, Write).WillByDefault([](auto const&, auto) {
          return make_ready_future(true);
        });
        ON_CALL(*stream, Read)
            .WillByDefault(InvokeWithoutArgs([&sequencer,
                                              read_count = 0]() mutable {
              using Response = google::storage::v2::BidiReadObjectResponse;
              // The first read satisfies Open(); the second stays parked
              // until the descriptor is destroyed.
              if (read_count++ == 0) {
                return make_ready_future(std::optional<Response>(Response{}));
              }
              return sequencer.PushBack("Read").then(
                  [](auto) { return std::optional<Response>(); });
            }));
        ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
          return make_ready_future(Status{});
        }));
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  std::unique_ptr<google::cloud::internal::RunAsyncBase> scheduled;
  EXPECT_CALL(*mock_cq, RunAsyncOrInline)
      .WillOnce([&scheduled](
                    std::unique_ptr<google::cloud::internal::RunAsyncBase> f) {
        scheduled = std::move(f);
      });

  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions(
          Options{}.set<storage::EnableMultiStreamOptimizationOption>(false)));

  google::storage::v2::BidiReadObjectSpec request;
  request.set_bucket("test-only-invalid");
  request.set_object("test-object");
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> opened =
      connection->Open({std::move(request), connection->options()}).get();
  ASSERT_THAT(opened, IsOkAndHolds(NotNull()));
  std::shared_ptr<storage::ObjectDescriptorConnection> descriptor =
      *std::move(opened);

  std::unique_ptr<storage::AsyncReaderConnection> reader =
      descriptor->Read({/*start=*/0, /*length=*/1024});
  future<storage::AsyncReaderConnection::ReadResponse> pending_read =
      reader->Read();
  ASSERT_FALSE(pending_read.is_ready());
  ASSERT_THAT(scheduled, IsNull());

  descriptor.reset();
  ASSERT_THAT(scheduled, NotNull());
  // Cancellation waits for the connection's completion queue rather than
  // running inline on the destroying thread.
  EXPECT_FALSE(pending_read.is_ready());

  scheduled->exec();
  ASSERT_TRUE(pending_read.is_ready());
  EXPECT_THAT(pending_read.get(),
              VariantWith<Status>(StatusIs(StatusCode::kCancelled)));

  // Release the parked read so the stream winds down before mocks are
  // destroyed.
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(false);
}

/// @test Subsequent multi-stream opens are bounded by a small retry cap even
/// when the user's retry policy allows many retries, so a parked range fails
/// over to an existing established stream promptly.
TEST(AsyncConnectionImplTest, SubsequentOpenRetriesBoundedByCapAndFailsOver) {
  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
  )pb";

  AsyncSequencer<bool> sequencer;
  int stream1_writes = 0;

  auto parked_stream = [&sequencer, &stream1_writes] {
    auto stream = std::make_unique<NiceMock<MockStream>>();
    ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(true);
    }));
    ON_CALL(*stream, Write)
        .WillByDefault(
            [&stream1_writes](
                google::storage::v2::BidiReadObjectRequest const& req,
                grpc::WriteOptions) {
              if (!req.read_ranges().empty()) ++stream1_writes;
              return make_ready_future(true);
            });
    ON_CALL(*stream, Read)
        .WillByDefault(InvokeWithoutArgs([&sequencer, n = 0]() mutable {
          using Response = google::storage::v2::BidiReadObjectResponse;
          if (n++ == 0) {
            return make_ready_future(std::optional<Response>(Response{}));
          }
          return sequencer.PushBack("Read").then(
              [](auto) { return std::optional<Response>(); });
        }));
    ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(Status{});
    }));
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  };

  auto gated_failing_stream = [&sequencer] {
    auto stream = std::make_unique<NiceMock<MockStream>>();
    ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([&sequencer] {
      return sequencer.PushBack("Retry[3]");
    }));
    ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(TransientError());
    }));
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  };

  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  // 1 initial open + 3 subsequent attempts (1 initial + 2 capped retries) even
  // though the configured user retry policy allows 10 retries.
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .Times(4)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return parked_stream();
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return MakeFailingStream();
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return MakeFailingStream();
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return gated_failing_stream();
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([](std::chrono::nanoseconds) {
        return make_ready_future(
            StatusOr<std::chrono::system_clock::time_point>(
                std::chrono::system_clock::now()));
      });
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions(
          Options{}
              .set<storage::EnableMultiStreamOptimizationOption>(true)
              .set<storage::AsyncRetryPolicyOption>(
                  storage::LimitedErrorCountAsyncRetryPolicy(10).clone())));

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> p =
      connection->Open({std::move(request), connection->options()}).get();
  ASSERT_THAT(p, IsOkAndHolds(NotNull()));
  std::shared_ptr<storage::ObjectDescriptorConnection> descriptor =
      *std::move(p);

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      descriptor->Read({0, 100});
  EXPECT_EQ(stream1_writes, 1);

  descriptor->MakeSubsequentStream();
  auto read_op = sequencer.PopFrontWithName();
  EXPECT_EQ(read_op.second, "Read");
  auto retry3 = sequencer.PopFrontWithName();
  EXPECT_EQ(retry3.second, "Retry[3]");

  // Park reader2 on the opening placeholder while the final attempt is active.
  std::unique_ptr<storage::AsyncReaderConnection> reader2 =
      descriptor->Read({100, 200});
  EXPECT_EQ(stream1_writes, 1);

  // Exhausting the cap fails the placeholder and fails reader2 over to stream1.
  retry3.first.set_value(false);
  EXPECT_EQ(stream1_writes, 2);

  descriptor.reset();
  read_op.first.set_value(false);
}

/// @test Subsequent multi-stream opens still respect a stricter user-configured
/// retry policy (e.g. 0 retries).
TEST(AsyncConnectionImplTest, SubsequentOpenRespectsStricterUserRetryPolicy) {
  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
  )pb";

  AsyncSequencer<bool> sequencer;

  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  // 1 initial open + 1 subsequent attempt (0 retries).
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .Times(2)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream(sequencer);
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return MakeFailingStream();
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions(
          Options{}
              .set<storage::EnableMultiStreamOptimizationOption>(true)
              .set<storage::AsyncRetryPolicyOption>(
                  storage::LimitedErrorCountAsyncRetryPolicy(0).clone())));

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> p =
      connection->Open({std::move(request), connection->options()}).get();
  ASSERT_THAT(p, IsOkAndHolds(NotNull()));
  std::shared_ptr<storage::ObjectDescriptorConnection> descriptor =
      *std::move(p);

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      descriptor->Read({0, 100});
  descriptor->MakeSubsequentStream();
  descriptor.reset();

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Read");
  next.first.set_value(false);
}

/// @test Subsequent multi-stream opens still follow a
/// `BidiReadObjectRedirectedError` redirect and apply the routing token.
TEST(AsyncConnectionImplTest, SubsequentOpenFollowsRedirect) {
  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
  )pb";

  AsyncSequencer<bool> sequencer;
  std::string observed_routing_token;

  auto redirect_stream = [] {
    auto stream = std::make_unique<NiceMock<MockStream>>();
    ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(true);
    }));
    ON_CALL(*stream, Write).WillByDefault([](auto const&, auto) {
      return make_ready_future(true);
    });
    ON_CALL(*stream, Read).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(
          std::optional<google::storage::v2::BidiReadObjectResponse>());
    }));
    ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(
          RedirectError("redirect-handle", "redirect-token"));
    }));
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  };

  auto redirected_ok_stream = [&sequencer, &observed_routing_token] {
    auto stream = std::make_unique<NiceMock<MockStream>>();
    ON_CALL(*stream, Start).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(true);
    }));
    ON_CALL(*stream, Write)
        .WillByDefault(
            [&observed_routing_token](
                google::storage::v2::BidiReadObjectRequest const& req,
                grpc::WriteOptions) {
              if (req.has_read_object_spec()) {
                observed_routing_token = req.read_object_spec().routing_token();
              }
              return make_ready_future(true);
            });
    ON_CALL(*stream, Read)
        .WillByDefault(InvokeWithoutArgs([&sequencer, n = 0]() mutable {
          using Response = google::storage::v2::BidiReadObjectResponse;
          if (n++ == 0) {
            return make_ready_future(std::optional<Response>(Response{}));
          }
          return sequencer.PushBack("Read[2]").then(
              [](auto) { return std::optional<Response>(); });
        }));
    ON_CALL(*stream, Finish).WillByDefault(InvokeWithoutArgs([] {
      return make_ready_future(Status{});
    }));
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  };

  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .Times(3)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return MakeParkedStream(sequencer, "Read[1]");
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return redirect_stream();
      })
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        return redirected_ok_stream();
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillRepeatedly([](std::chrono::nanoseconds) {
        return make_ready_future(
            StatusOr<std::chrono::system_clock::time_point>(
                std::chrono::system_clock::now()));
      });
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions(
          Options{}.set<storage::EnableMultiStreamOptimizationOption>(true)));

  auto request = google::storage::v2::BidiReadObjectSpec{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> p =
      connection->Open({std::move(request), connection->options()}).get();
  ASSERT_THAT(p, IsOkAndHolds(NotNull()));
  std::shared_ptr<storage::ObjectDescriptorConnection> descriptor =
      *std::move(p);

  std::unique_ptr<storage::AsyncReaderConnection> reader1 =
      descriptor->Read({0, 100});
  descriptor->MakeSubsequentStream();
  EXPECT_EQ(observed_routing_token, "redirect-token");
  descriptor.reset();

  auto read1 = sequencer.PopFrontWithName();
  EXPECT_EQ(read1.second, "Read[1]");
  read1.first.set_value(false);
  auto read2 = sequencer.PopFrontWithName();
  EXPECT_EQ(read2.second, "Read[2]");
  read2.first.set_value(false);
}

/// @test Subsequent multi-stream opens honor a custom `AsyncRetryPolicy` that
/// retries a status code outside the default storage transient codes, both
/// recovering within the cap and reporting exhaustion (not permanent error)
/// when the cap is reached.
TEST(AsyncConnectionImplTest, SubsequentOpenHonorsCustomRetryableCode) {
  class CustomCodeRetryPolicy : public storage::AsyncRetryPolicy {
   public:
    explicit CustomCodeRetryPolicy(int max_failures)
        : max_failures_(max_failures) {}

    bool OnFailure(Status const& status) override {
      if (IsPermanentFailure(status)) return false;
      ++failures_;
      return !IsExhausted();
    }

    bool IsExhausted() const override { return failures_ > max_failures_; }

    bool IsPermanentFailure(Status const& status) const override {
      return status.code() != StatusCode::kFailedPrecondition;
    }

    std::unique_ptr<storage::AsyncRetryPolicy> clone() const override {
      return std::make_unique<CustomCodeRetryPolicy>(max_failures_);
    }

   private:
    int max_failures_;
    int failures_ = 0;
  };

  auto constexpr kExpectedRequest = R"pb(
    bucket: "test-only-invalid"
    object: "test-object"
  )pb";
  Status const custom_error(StatusCode::kFailedPrecondition,
                            "custom-retryable");

  // Case 1: two custom-code failures then success -> succeeds within the cap.
  {
    AsyncSequencer<bool> sequencer;
    auto mock = std::make_shared<storage::testing::MockStorageStub>();
    EXPECT_CALL(*mock, AsyncBidiReadObject)
        .Times(4)
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeParkedStream(sequencer, "Read[1]");
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeFailingStream(custom_error);
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeFailingStream(custom_error);
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeParkedStream(sequencer, "Read[2]");
        });

    auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
    EXPECT_CALL(*mock_cq, MakeRelativeTimer)
        .WillRepeatedly([](std::chrono::nanoseconds) {
          return make_ready_future(
              StatusOr<std::chrono::system_clock::time_point>(
                  std::chrono::system_clock::now()));
        });
    auto connection = std::make_shared<AsyncConnectionImpl>(
        CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
        TestOptions(Options{}
                        .set<storage::EnableMultiStreamOptimizationOption>(true)
                        .set<storage::AsyncRetryPolicyOption>(
                            std::make_shared<CustomCodeRetryPolicy>(10))));

    auto request = google::storage::v2::BidiReadObjectSpec{};
    ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> p =
        connection->Open({std::move(request), connection->options()}).get();
    ASSERT_THAT(p, IsOkAndHolds(NotNull()));
    std::shared_ptr<storage::ObjectDescriptorConnection> descriptor =
        *std::move(p);

    std::unique_ptr<storage::AsyncReaderConnection> reader1 =
        descriptor->Read({0, 100});
    descriptor->MakeSubsequentStream();
    descriptor.reset();

    auto read1 = sequencer.PopFrontWithName();
    EXPECT_EQ(read1.second, "Read[1]");
    read1.first.set_value(false);
    auto read2 = sequencer.PopFrontWithName();
    EXPECT_EQ(read2.second, "Read[2]");
    read2.first.set_value(false);
  }

  // Case 2: three custom-code failures -> exhausts the 2-retry cap and reports
  // retry-policy exhaustion rather than a permanent error.
  {
    AsyncSequencer<bool> sequencer;
    auto gated_failing_stream = [&sequencer, custom_error] {
      auto stream = std::make_unique<NiceMock<MockStream>>();
      ON_CALL(*stream, Start).WillByDefault([&sequencer] {
        return sequencer.PushBack("Retry[3]");
      });
      ON_CALL(*stream, Finish).WillByDefault([custom_error] {
        return make_ready_future(custom_error);
      });
      return std::unique_ptr<BidiReadStream>(std::move(stream));
    };

    auto mock = std::make_shared<storage::testing::MockStorageStub>();
    // 1 initial open + 3 subsequent attempts (initial + 2 retries).
    EXPECT_CALL(*mock, AsyncBidiReadObject)
        .Times(4)
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeParkedStream(sequencer, "Read[1]", PermanentError());
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeFailingStream(custom_error);
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return MakeFailingStream(custom_error);
        })
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const&,
                      google::cloud::internal::ImmutableOptions const&) {
          return gated_failing_stream();
        });

    auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
    EXPECT_CALL(*mock_cq, MakeRelativeTimer)
        .WillRepeatedly([](std::chrono::nanoseconds) {
          return make_ready_future(
              StatusOr<std::chrono::system_clock::time_point>(
                  std::chrono::system_clock::now()));
        });
    auto connection = std::make_shared<AsyncConnectionImpl>(
        CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
        TestOptions(Options{}
                        .set<storage::EnableMultiStreamOptimizationOption>(true)
                        .set<storage::ResumePolicyOption>([] {
                          return storage::LimitedErrorCountResumePolicy(0)();
                        })
                        .set<storage::AsyncRetryPolicyOption>(
                            std::make_shared<CustomCodeRetryPolicy>(10))));

    auto request = google::storage::v2::BidiReadObjectSpec{};
    ASSERT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> p =
        connection->Open({std::move(request), connection->options()}).get();
    ASSERT_THAT(p, IsOkAndHolds(NotNull()));
    std::shared_ptr<storage::ObjectDescriptorConnection> descriptor =
        *std::move(p);

    std::unique_ptr<storage::AsyncReaderConnection> reader1 =
        descriptor->Read({0, 100});
    descriptor->MakeSubsequentStream();
    std::unique_ptr<storage::AsyncReaderConnection> reader2 =
        descriptor->Read({100, 100});

    auto read1 = sequencer.PopFrontWithName();
    EXPECT_EQ(read1.second, "Read[1]");
    auto retry3 = sequencer.PopFrontWithName();
    EXPECT_EQ(retry3.second, "Retry[3]");

    // Drop stream1 permanently so reader2 receives the subsequent open's
    // final status directly instead of failing over to stream1.
    read1.first.set_value(false);
    retry3.first.set_value(false);

    EXPECT_THAT(
        reader2->Read().get(),
        VariantWith<Status>(StatusIs(StatusCode::kFailedPrecondition,
                                     HasSubstr("Retry policy exhausted"))));
    descriptor.reset();
  }
}

// Installs a global meter provider for the lifetime of this object, and
// restores the previous one when it goes out of scope.
class ScopedMeterProvider {
 public:
  explicit ScopedMeterProvider(
      opentelemetry::nostd::shared_ptr<
          opentelemetry::metrics::MeterProvider> const& provider)
      : previous_(opentelemetry::metrics::Provider::GetMeterProvider()) {
    opentelemetry::metrics::Provider::SetMeterProvider(provider);
  }
  ~ScopedMeterProvider() {
    opentelemetry::metrics::Provider::SetMeterProvider(previous_);
  }

 private:
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      previous_;
};

struct ParkedReadState {
  using Response = google::storage::v2::BidiReadObjectResponse;
  std::mutex mu;
  bool cancelled = false;
  bool waiting = false;
  promise<std::optional<Response>> pending;

  future<std::optional<Response>> Park() {
    std::lock_guard<std::mutex> lock(mu);
    if (cancelled || waiting) {
      return make_ready_future(std::optional<Response>());
    }
    waiting = true;
    return pending.get_future();
  }

  void Release() {
    bool wake = false;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (std::exchange(cancelled, true)) return;
      wake = waiting;
    }
    if (wake) pending.set_value(std::nullopt);
  }
};

void ExpectStreamStart(MockStream& stream,
                       std::function<future<bool>()> on_start) {
  EXPECT_CALL(stream, Start).WillOnce(std::move(on_start));
}

std::unique_ptr<BidiReadStream> MakeOpenStream(
    std::function<future<bool>()> on_start,
    std::function<
        future<std::optional<google::storage::v2::BidiReadObjectResponse>>()>
        after_first_read,
    std::function<void()> on_cancel, std::int64_t generation,
    Status finish_status = Status{}) {
  using Response = google::storage::v2::BidiReadObjectResponse;
  auto stream = std::make_unique<NiceMock<MockStream>>();
  ExpectStreamStart(*stream, std::move(on_start));
  ON_CALL(*stream, Write)
      .WillByDefault(
          [](google::storage::v2::BidiReadObjectRequest const&,
             grpc::WriteOptions) { return make_ready_future(true); });
  ON_CALL(*stream, Read)
      .WillByDefault(
          [generation, after = std::move(after_first_read), n = 0]() mutable {
            if (n++ == 0) {
              Response response;
              response.mutable_metadata()->set_bucket(
                  "projects/_/buckets/test-bucket");
              response.mutable_metadata()->set_name("test-object");
              response.mutable_metadata()->set_generation(generation);
              response.mutable_read_handle()->set_handle("handle-123");
              return make_ready_future(
                  std::optional<Response>(std::move(response)));
            }
            return after();
          });
  ON_CALL(*stream, Cancel).WillByDefault(std::move(on_cancel));
  ON_CALL(*stream, Finish)
      .WillByDefault([finish_status = std::move(finish_status)] {
        return make_ready_future(finish_status);
      });
  return std::unique_ptr<BidiReadStream>(std::move(stream));
}

std::unique_ptr<BidiReadStream> MakeParkedStreamWithStart(
    std::function<future<bool>()> on_start, std::int64_t generation) {
  auto parked = std::make_shared<ParkedReadState>();
  return MakeOpenStream(
      std::move(on_start), [parked] { return parked->Park(); },
      [parked] { parked->Release(); }, generation);
}

google::storage::v2::BidiReadObjectSpec MakeTestReadSpec() {
  google::storage::v2::BidiReadObjectSpec spec;
  spec.set_bucket("projects/_/buckets/test-bucket");
  spec.set_object("test-object");
  spec.set_generation(42);
  return spec;
}

class OpenHedgingWiringTest : public ::testing::Test {
 protected:
  using OpenResult =
      StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>;
  using OpenFuture = future<OpenResult>;
  using TimerFuture = future<StatusOr<std::chrono::system_clock::time_point>>;

  void ExpectNoHedgeTimers() {
    EXPECT_CALL(*mock_cq_, MakeRelativeTimer).Times(0);
  }

  void ExpectHedgeTimers(std::vector<std::string> names,
                         std::chrono::milliseconds expected_delay) {
    int const count = static_cast<int>(names.size());
    EXPECT_CALL(*mock_cq_, MakeRelativeTimer)
        .Times(count)
        .WillRepeatedly([this, names = std::move(names),
                         expected_delay](std::chrono::nanoseconds d) {
          EXPECT_THAT(d, Eq(expected_delay));
          std::size_t const idx = timer_count_++;
          std::string const name =
              idx < names.size() ? names[idx] : std::string("ExtraTimer");
          future<bool> step = sequencer_.PushBack(name);
          auto timer_promise = std::make_shared<
              promise<StatusOr<std::chrono::system_clock::time_point>>>(
              [this] { ++cancelled_timers_; });
          TimerFuture timer_future = timer_promise->get_future();
          step.then([timer_promise](future<bool> f) mutable {
            if (!f.get()) {
              return timer_promise->set_value(internal::CancelledError(
                  "timer cancelled", GCP_ERROR_INFO()));
            }
            timer_promise->set_value(std::chrono::system_clock::now());
          });
          return timer_future;
        });
  }

  promise<bool> PopStep(char const* expected) {
    auto [p, name] = sequencer_.PopFrontWithName();
    EXPECT_THAT(name, Eq(expected));
    return std::move(p);
  }

  static std::unique_ptr<BidiReadStream> MakeImmediateStream(
      std::int64_t generation) {
    return MakeParkedStreamWithStart([] { return make_ready_future(true); },
                                     generation);
  }

  std::unique_ptr<BidiReadStream> MakeSequencedStream(std::string step,
                                                      std::int64_t generation) {
    return MakeParkedStreamWithStart(
        [this, s = std::move(step)] { return sequencer_.PushBack(s); },
        generation);
  }

  std::unique_ptr<BidiReadStream> MakeStalledStream(
      std::string start_step, std::string finish_step,
      std::atomic<int>* cancel_count) {
    auto stream = std::make_unique<NiceMock<MockStream>>();
    ExpectStreamStart(*stream, [this, s = std::move(start_step)] {
      return sequencer_.PushBack(s);
    });
    ON_CALL(*stream, Cancel).WillByDefault([cancel_count] {
      if (cancel_count != nullptr) ++(*cancel_count);
    });
    EXPECT_CALL(*stream, Finish).WillOnce([this, f = std::move(finish_step)] {
      return sequencer_.PushBack(f).then([](future<bool>) { return Status{}; });
    });
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  }

  std::shared_ptr<AsyncConnectionImpl> MakeConnection(Options opts) {
    opts = internal::MergeOptions(
        std::move(opts),
        Options{}.set<storage::EnableMultiStreamOptimizationOption>(false));
    return std::make_shared<AsyncConnectionImpl>(
        CompletionQueue(mock_cq_), std::shared_ptr<GrpcChannelRefresh>(),
        mock_stub_, TestOptions(std::move(opts)));
  }

  static OpenFuture Open(std::shared_ptr<AsyncConnectionImpl> const& conn,
                         Options opts) {
    return conn->Open({MakeTestReadSpec(), std::move(opts)});
  }

  static OpenFuture Open(std::shared_ptr<AsyncConnectionImpl> const& conn) {
    return Open(conn, conn->options());
  }

  AsyncSequencer<bool> sequencer_;
  std::size_t timer_count_ = 0;
  std::atomic<int> cancelled_timers_{0};
  std::shared_ptr<storage::testing::MockStorageStub> mock_stub_ =
      std::make_shared<storage::testing::MockStorageStub>();
  std::shared_ptr<MockCompletionQueueImpl> mock_cq_ =
      std::make_shared<MockCompletionQueueImpl>();
};

/// @test Verifies client-level gating and per-call opt-out for hedged `Open()`.
TEST_F(OpenHedgingWiringTest, GatingAndPerCallOverrides) {
  ExpectNoHedgeTimers();

  ValidateMetadataFixture fixture;
  std::vector<std::multimap<std::string, std::string>> metadata;
  auto const capture_sequenced = [&](std::string step) {
    return [this, &fixture, &metadata, s = std::move(step)](
               CompletionQueue const&,
               std::shared_ptr<grpc::ClientContext> const& context,
               google::cloud::internal::ImmutableOptions const&) {
      metadata.push_back(fixture.GetMetadata(*context));
      return MakeSequencedStream(s, 42);
    };
  };

  // Use `MakeSequencedStream()` so each primary stays pending while
  // `ExpectNoHedgeTimers()` verifies `HedgedOpenStream` is never entered.
  // 1. Disabled by default.
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce(capture_sequenced("Start1"));
  std::shared_ptr<AsyncConnectionImpl> disabled_conn =
      MakeConnection(Options{});
  OpenFuture call1 = Open(disabled_conn);
  PopStep("Start1").set_value(true);
  OpenResult res1 = call1.get();
  ASSERT_THAT(res1, IsOkAndHolds(NotNull()));
  res1->reset();

  // 2. Per-call opt-in without client-level opt-in is a no-op because
  // `hedge_limiter_` is allocated only at connection creation.
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce(capture_sequenced("Start2"));
  Options per_call_enable = disabled_conn->options();
  per_call_enable.set<storage_experimental::EnableReadHedgingOption>(true);
  OpenFuture call2 = Open(disabled_conn, std::move(per_call_enable));
  PopStep("Start2").set_value(true);
  OpenResult res2 = call2.get();
  ASSERT_THAT(res2, IsOkAndHolds(NotNull()));
  res2->reset();

  // 3. Client enabled, suppressed per-call by setting
  // `EnableReadHedgingOption` to `false`.
  std::shared_ptr<AsyncConnectionImpl> enabled_conn = MakeConnection(
      Options{}.set<storage_experimental::EnableReadHedgingOption>(true));
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce(capture_sequenced("Start3"));
  Options disable_flag = enabled_conn->options();
  disable_flag.set<storage_experimental::EnableReadHedgingOption>(false);
  OpenFuture call3 = Open(enabled_conn, std::move(disable_flag));
  PopStep("Start3").set_value(true);
  OpenResult res3 = call3.get();
  ASSERT_THAT(res3, IsOkAndHolds(NotNull()));
  res3->reset();

  // 4. Client enabled, suppressed per-call by setting `MaxReadHedgesOption`
  // to `0`.
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce(capture_sequenced("Start4"));
  Options disable_zero = enabled_conn->options();
  disable_zero.set<storage_experimental::MaxReadHedgesOption>(0);
  OpenFuture call4 = Open(enabled_conn, std::move(disable_zero));
  PopStep("Start4").set_value(true);
  OpenResult res4 = call4.get();
  ASSERT_THAT(res4, IsOkAndHolds(NotNull()));
  res4->reset();

  ASSERT_THAT(metadata, SizeIs(4));
  EXPECT_THAT(metadata, Each(Not(Contains(Key(kFeaturesHeader)))));
}

/// @test Verifies `kReadHedging` is sent only on hedged `Open()` attempts and
/// omitted on MSO standby streams and once `MaxTotalHedgesOption` is spent.
TEST_F(OpenHedgingWiringTest, FeatureHeaderSetOnlyOnHedgedOpenAttempts) {
  std::string const both_features =
      EncodeFeatureMask(FeatureBit(TrackedFeature::kMultistreamInMrd) |
                        FeatureBit(TrackedFeature::kReadHedging));
  std::string const mso_only =
      EncodeFeatureMask(FeatureBit(TrackedFeature::kMultistreamInMrd));

  ValidateMetadataFixture fixture;
  std::vector<std::multimap<std::string, std::string>> metadata;
  std::atomic<int> primary_cancel_count{0};
  auto const capture_metadata_then = [&](auto make_stream) {
    return [&, make = std::move(make_stream)](
               CompletionQueue const&,
               std::shared_ptr<grpc::ClientContext> const& context,
               google::cloud::internal::ImmutableOptions const&) mutable {
      metadata.push_back(fixture.GetMetadata(*context));
      return make();
    };
  };

  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce(capture_metadata_then([this, &primary_cancel_count] {
        return MakeStalledStream("PrimaryStart", "PrimaryFinish",
                                 &primary_cancel_count);
      }))
      .WillOnce(capture_metadata_then(
          [this] { return MakeSequencedStream("HedgeStart", 701); }))
      // MSO standby stream — unhedged descriptor stream (MSO bit only).
      .WillOnce(capture_metadata_then([] { return MakeImmediateStream(701); }))
      // Call 2 after `MaxTotalHedgesOption(1)` is exhausted (MSO false).
      .WillOnce(capture_metadata_then([] { return MakeImmediateStream(702); }));
  ExpectHedgeTimers({"HedgeTimer1"}, std::chrono::milliseconds(500));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage::EnableMultiStreamOptimizationOption>(true)
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::MaxReadHedgesOption>(2)
          .set<storage_experimental::MaxTotalHedgesOption>(1));

  OpenFuture call1 = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  PopStep("HedgeTimer1").set_value(true);
  PopStep("HedgeStart").set_value(true);

  OpenResult res1 = call1.get();
  ASSERT_THAT(res1, IsOkAndHolds(NotNull()));
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));
  primary_start.set_value(true);
  PopStep("PrimaryFinish").set_value(true);
  std::unique_ptr<storage::AsyncReaderConnection> reader =
      (*res1)->Read({0, 100});
  (*res1)->MakeSubsequentStream();
  res1->reset();

  Options no_mso = conn->options();
  no_mso.set<storage::EnableMultiStreamOptimizationOption>(false);
  OpenResult res2 = Open(conn, std::move(no_mso)).get();
  ASSERT_THAT(res2, IsOkAndHolds(NotNull()));
  res2->reset();

  // `metadata[2]` is the lazy subsequent MSO stream opened by
  // `MakeSubsequentStream()` while stream 1 has an active read.
  ASSERT_THAT(metadata, SizeIs(4));
  EXPECT_THAT(metadata[0], Contains(Pair(kFeaturesHeader, both_features)));
  EXPECT_THAT(metadata[1], Contains(Pair(kFeaturesHeader, both_features)));
  EXPECT_THAT(metadata[2], Contains(Pair(kFeaturesHeader, mso_only)));
  EXPECT_THAT(metadata[3], Not(Contains(Key(kFeaturesHeader))));
}

/// @test Verifies a hedge wins against a stalled primary, cancels the loser
/// silently, and leaves subsequent descriptor resumes unhedged.
TEST_F(OpenHedgingWiringTest, SlowPrimaryHedgeWinsAndResumeIsUnhedged) {
  using Response = google::storage::v2::BidiReadObjectResponse;
  ScopedLog log;
  ValidateMetadataFixture fixture;
  std::multimap<std::string, std::string> resume_metadata;
  std::atomic<int> primary_cancel_count{0};

  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &primary_cancel_count] {
        return MakeStalledStream("PrimaryStart", "PrimaryFinish",
                                 &primary_cancel_count);
      })
      .WillOnce([this] {
        return MakeOpenStream(
            [this] { return sequencer_.PushBack("HedgeStart"); },
            [this] {
              return sequencer_.PushBack("HedgeStreamEnd")
                  .then([](future<bool>) { return std::optional<Response>(); });
            },
            [] {}, 202);
      })
      .WillOnce([this, &fixture, &resume_metadata](
                    CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const&) {
        resume_metadata = fixture.GetMetadata(*context);
        return MakeSequencedStream("ResumeStart", 202);
      });
  // Only 2 timers for `max_hedges = 2`; background resume must not arm any.
  ExpectHedgeTimers({"HedgeTimer1", "HedgeTimer2"},
                    std::chrono::milliseconds(100));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage::ResumePolicyOption>(
              storage::LimitedErrorCountResumePolicy(1))
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(100))
          .set<storage_experimental::MaxReadHedgesOption>(2));

  OpenFuture pending = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  PopStep("HedgeTimer1").set_value(true);
  promise<bool> hedge_start = PopStep("HedgeStart");
  promise<bool> timer2 = PopStep("HedgeTimer2");

  hedge_start.set_value(true);
  promise<bool> hedge_stream_end = PopStep("HedgeStreamEnd");

  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(202));
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));
  EXPECT_THAT(cancelled_timers_.load(), Eq(1));
  timer2.set_value(false);

  // Cancelled losing primary winds down silently without `[gcs-retry]` logs.
  primary_start.set_value(true);
  PopStep("PrimaryFinish").set_value(true);

  hedge_stream_end.set_value(true);
  PopStep("ResumeStart").set_value(true);

  result->reset();
  EXPECT_THAT(resume_metadata, Not(Contains(Key(kFeaturesHeader))));
  EXPECT_THAT(RetryRecords(log), IsEmpty());
}

/// @test Verifies an error resume after a hedged open (selecting `make_stream_`
/// rather than `make_clean_resume_stream_`) omits `kReadHedging` and arms no
/// hedge timer.
TEST_F(OpenHedgingWiringTest, HedgeWinsAndErrorResumeIsUnhedged) {
  using Response = google::storage::v2::BidiReadObjectResponse;
  ValidateMetadataFixture fixture;
  std::multimap<std::string, std::string> resume_metadata;
  std::atomic<int> primary_cancel_count{0};

  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &primary_cancel_count] {
        return MakeStalledStream("PrimaryStart", "PrimaryFinish",
                                 &primary_cancel_count);
      })
      .WillOnce([this] {
        return MakeOpenStream(
            [this] { return sequencer_.PushBack("HedgeStart"); },
            [this] {
              return sequencer_.PushBack("HedgeStreamEnd")
                  .then([](future<bool>) { return std::optional<Response>(); });
            },
            [] {}, 203, TransientError());
      })
      .WillOnce([this, &fixture, &resume_metadata](
                    CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const&) {
        resume_metadata = fixture.GetMetadata(*context);
        return MakeSequencedStream("ResumeStart", 203);
      });
  // Only 2 timers for `max_hedges = 2`; error resume must not arm any.
  ExpectHedgeTimers({"HedgeTimer1", "HedgeTimer2"},
                    std::chrono::milliseconds(100));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage::ResumePolicyOption>(
              storage::LimitedErrorCountResumePolicy(1))
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(100))
          .set<storage_experimental::MaxReadHedgesOption>(2));

  OpenFuture pending = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  PopStep("HedgeTimer1").set_value(true);
  promise<bool> hedge_start = PopStep("HedgeStart");
  promise<bool> timer2 = PopStep("HedgeTimer2");

  hedge_start.set_value(true);
  promise<bool> hedge_stream_end = PopStep("HedgeStreamEnd");

  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(203));
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));
  EXPECT_THAT(cancelled_timers_.load(), Eq(1));
  timer2.set_value(false);

  primary_start.set_value(true);
  PopStep("PrimaryFinish").set_value(true);

  hedge_stream_end.set_value(true);
  PopStep("ResumeStart").set_value(true);

  result->reset();
  EXPECT_THAT(resume_metadata, Not(Contains(Key(kFeaturesHeader))));
}

/// @test Verifies unrepresentable `ReadHedgeDelayOption` values (such as
/// `milliseconds::max()`) skip hedging so `MakeRelativeTimer()` cannot overflow
/// signed 64-bit arithmetic, omitting `kReadHedging` and arming no timer.
TEST_F(OpenHedgingWiringTest, UnrepresentableHedgeDelaySkipsHedging) {
  ValidateMetadataFixture fixture;
  std::multimap<std::string, std::string> captured_metadata;
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &fixture, &captured_metadata](
                    CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const&) {
        captured_metadata = fixture.GetMetadata(*context);
        return MakeSequencedStream("PrimaryStart", 204);
      });
  ExpectNoHedgeTimers();

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds::max())
          .set<storage_experimental::MaxReadHedgesOption>(1));

  OpenFuture pending = Open(conn);
  PopStep("PrimaryStart").set_value(true);

  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(204));
  EXPECT_THAT(captured_metadata, Not(Contains(Key(kFeaturesHeader))));
  result->reset();
}

/// @test Verifies a delay representable in `nanoseconds` whose
/// `system_clock::now() + delay` deadline still overflows a 64-bit nanosecond
/// `system_clock` skips hedging, omitting `kReadHedging` and arming no timer.
TEST_F(OpenHedgingWiringTest, DeadlineOverflowHedgeDelaySkipsHedging) {
  using std::chrono::system_clock;
  int constexpr kNanosecondsDigits =
      std::numeric_limits<std::chrono::nanoseconds::rep>::digits;
  bool constexpr kIs64BitNanosecondClock =
      std::ratio_equal<system_clock::period, std::nano>::value &&
      std::numeric_limits<system_clock::rep>::is_integer &&
      std::numeric_limits<system_clock::rep>::digits <= kNanosecondsDigits;
  if constexpr (!kIs64BitNanosecondClock) {
    GTEST_SKIP() << "Requires a 64-bit nanosecond system_clock";
  } else {
    ValidateMetadataFixture fixture;
    std::multimap<std::string, std::string> captured_metadata;
    EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
        .WillOnce([this, &fixture, &captured_metadata](
                      CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const& context,
                      google::cloud::internal::ImmutableOptions const&) {
          captured_metadata = fixture.GetMetadata(*context);
          return MakeSequencedStream("PrimaryStart", 205);
        });
    ExpectNoHedgeTimers();

    auto const delay = std::chrono::duration_cast<std::chrono::milliseconds>(
        (std::chrono::nanoseconds::max)());
    std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
        Options{}
            .set<storage_experimental::EnableReadHedgingOption>(true)
            .set<storage_experimental::ReadHedgeDelayOption>(delay)
            .set<storage_experimental::MaxReadHedgesOption>(1));

    OpenFuture pending = Open(conn);
    PopStep("PrimaryStart").set_value(true);

    OpenResult result = pending.get();
    ASSERT_THAT(result, IsOkAndHolds(NotNull()));
    EXPECT_THAT((*result)->metadata()->generation(), Eq(205));
    EXPECT_THAT(captured_metadata, Not(Contains(Key(kFeaturesHeader))));
    result->reset();
  }
}

/// @test Verifies `milliseconds::min()` passes `CanFormHedgeDeadline()`
/// without overflow, includes `kReadHedging`, and arms a `0ms` hedge timer.
TEST_F(OpenHedgingWiringTest, MinHedgeDelayClampsToZeroAndArmsTimer) {
  ValidateMetadataFixture fixture;
  std::multimap<std::string, std::string> captured_metadata;
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &fixture, &captured_metadata](
                    CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const&) {
        captured_metadata = fixture.GetMetadata(*context);
        return MakeSequencedStream("PrimaryStart", 206);
      });
  ExpectHedgeTimers({"HedgeTimer"}, std::chrono::milliseconds(0));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              (std::chrono::milliseconds::min)())
          .set<storage_experimental::MaxReadHedgesOption>(1));

  OpenFuture pending = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  promise<bool> timer = PopStep("HedgeTimer");

  primary_start.set_value(true);
  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(206));
  EXPECT_THAT(cancelled_timers_.load(), Eq(1));
  timer.set_value(false);
  EXPECT_THAT(
      captured_metadata,
      Contains(Pair(kFeaturesHeader, EncodeFeatureMask(FeatureBit(
                                         TrackedFeature::kReadHedging)))));
  result->reset();
}

/// @test Verifies per-call `ReadHedgeDelayOption` and `MaxReadHedgesOption`
/// overrides and `ReadRangesOption` propagation across hedged open attempts.
TEST_F(OpenHedgingWiringTest, PerCallOverridesAndInitialReadRanges) {
  using Request = google::storage::v2::BidiReadObjectRequest;
  using Response = google::storage::v2::BidiReadObjectResponse;

  std::vector<Request> captured_requests;
  std::atomic<int> primary_cancel_count{0};

  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &captured_requests, &primary_cancel_count] {
        auto stream = std::make_unique<NiceMock<MockStream>>();
        ExpectStreamStart(*stream, [] { return make_ready_future(true); });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [&captured_requests](Request const& req, grpc::WriteOptions) {
                  captured_requests.push_back(req);
                  return make_ready_future(true);
                });
        // Stall primary on its first Read after Write so we capture its
        // initial request before the hedge fires and cancels it.
        EXPECT_CALL(*stream, Read).WillOnce([this] {
          return sequencer_.PushBack("PrimaryRead").then([](future<bool>) {
            return std::optional<Response>();
          });
        });
        ON_CALL(*stream, Cancel).WillByDefault([&primary_cancel_count] {
          ++primary_cancel_count;
        });
        EXPECT_CALL(*stream, Finish).WillOnce([this] {
          return sequencer_.PushBack("PrimaryFinish").then([](future<bool>) {
            return Status{};
          });
        });
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      })
      .WillOnce([this, &captured_requests] {
        auto parked = std::make_shared<ParkedReadState>();
        auto stream = std::make_unique<NiceMock<MockStream>>();
        ExpectStreamStart(*stream,
                          [this] { return sequencer_.PushBack("HedgeStart"); });
        EXPECT_CALL(*stream, Write)
            .WillOnce(
                [&captured_requests](Request const& req, grpc::WriteOptions) {
                  captured_requests.push_back(req);
                  return make_ready_future(true);
                });
        ON_CALL(*stream, Read).WillByDefault([parked, n = 0]() mutable {
          if (n++ == 0) {
            Response response;
            response.mutable_metadata()->set_bucket(
                "projects/_/buckets/test-bucket");
            response.mutable_metadata()->set_name("test-object");
            response.mutable_metadata()->set_generation(303);
            response.mutable_read_handle()->set_handle("handle-123");
            return make_ready_future(
                std::optional<Response>(std::move(response)));
          }
          return parked->Park();
        });
        ON_CALL(*stream, Cancel).WillByDefault([parked] { parked->Release(); });
        ON_CALL(*stream, Finish).WillByDefault([] {
          return make_ready_future(Status{});
        });
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      });
  // Per-call overrides: delay 75ms (vs client 500ms) and max_hedges 2 (vs
  // client 1), so firing HedgeTimer1 arms HedgeTimer2 at 75ms.
  ExpectHedgeTimers({"HedgeTimer1", "HedgeTimer2"},
                    std::chrono::milliseconds(75));
  // Destroying the descriptor cancels its two pre-warmed ranges, which no
  // reader has claimed.
  EXPECT_CALL(*mock_cq_, RunAsyncOrInline)
      .WillOnce([](std::unique_ptr<google::cloud::internal::RunAsyncBase> f) {
        f->exec();
      });

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(500))
          .set<storage_experimental::MaxReadHedgesOption>(1));

  Options call_opts = conn->options();
  call_opts
      .set<storage_experimental::ReadHedgeDelayOption>(
          std::chrono::milliseconds(75))
      .set<storage_experimental::MaxReadHedgesOption>(2)
      .set<ReadRangesOption>({{0, 1024}, {2048, 4096}});

  OpenFuture pending = Open(conn, std::move(call_opts));
  promise<bool> primary_read = PopStep("PrimaryRead");
  PopStep("HedgeTimer1").set_value(true);
  promise<bool> hedge_start = PopStep("HedgeStart");
  promise<bool> timer2 = PopStep("HedgeTimer2");

  hedge_start.set_value(true);
  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(303));
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));
  EXPECT_THAT(cancelled_timers_.load(), Eq(1));

  timer2.set_value(false);
  primary_read.set_value(false);
  PopStep("PrimaryFinish").set_value(true);
  result->reset();

  Request expected_request;
  *expected_request.mutable_read_object_spec() = MakeTestReadSpec();
  auto* range1 = expected_request.add_read_ranges();
  range1->set_read_offset(0);
  range1->set_read_length(1024);
  range1->set_read_id(1);
  auto* range2 = expected_request.add_read_ranges();
  range2->set_read_offset(2048);
  range2->set_read_length(4096);
  range2->set_read_id(2);

  ASSERT_THAT(captured_requests, SizeIs(2));
  EXPECT_THAT(captured_requests[0], IsProtoEqual(expected_request));
  EXPECT_THAT(captured_requests[1], IsProtoEqual(expected_request));
}

/// @test Verifies caller cancellation on `AsyncConnectionImpl::Open()` cancels
/// the in-flight primary stream and armed hedge timer, resolving `kCancelled`.
TEST_F(OpenHedgingWiringTest, CallerCancelPropagatesToPrimaryAndTimer) {
  std::atomic<int> primary_cancel_count{0};
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &primary_cancel_count] {
        return MakeStalledStream("PrimaryStart", "PrimaryFinish",
                                 &primary_cancel_count);
      });
  ExpectHedgeTimers({"HedgeTimer1"}, std::chrono::milliseconds(100));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(100))
          .set<storage_experimental::MaxReadHedgesOption>(2));

  OpenFuture pending = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  promise<bool> timer1 = PopStep("HedgeTimer1");

  pending.cancel();
  EXPECT_FALSE(pending.is_ready());
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));
  EXPECT_THAT(cancelled_timers_.load(), Eq(1));

  timer1.set_value(false);
  primary_start.set_value(true);
  PopStep("PrimaryFinish").set_value(true);

  EXPECT_TRUE(pending.is_ready());
  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
}

/// @test Verifies hedged `Open()` records `hedges_dispatched` and `hedge_won`
/// counters through the global OpenTelemetry meter provider installed before
/// connection creation.
TEST_F(OpenHedgingWiringTest, HedgedOpenRecordsMetricsOnGlobalMeterProvider) {
  auto dispatched = std::make_unique<MockCounter<std::uint64_t>>();
  auto won = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*dispatched, Add(std::uint64_t{1})).Times(1);
  EXPECT_CALL(*won, Add(std::uint64_t{1})).Times(1);

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter(
                          Eq("storage.read_hedging.hedges_dispatched"), _, _))
      .WillOnce(Return(ByMove(opentelemetry::nostd::unique_ptr<
                              opentelemetry::metrics::Counter<std::uint64_t>>(
          dispatched.release()))));
  EXPECT_CALL(*meter,
              CreateUInt64Counter(Eq("storage.read_hedging.hedge_won"), _, _))
      .WillOnce(Return(ByMove(
          opentelemetry::nostd::unique_ptr<
              opentelemetry::metrics::Counter<std::uint64_t>>(won.release()))));
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter).WillOnce(Return(meter));
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      global_provider{
          std::shared_ptr<opentelemetry::metrics::MeterProvider>(provider)};

  std::atomic<int> primary_cancel_count{0};
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &primary_cancel_count] {
        return MakeStalledStream("PrimaryStart", "PrimaryFinish",
                                 &primary_cancel_count);
      })
      .WillOnce([this] { return MakeSequencedStream("HedgeStart", 404); });
  ExpectHedgeTimers({"HedgeTimer1"}, std::chrono::milliseconds(100));

  // Scope `ScopedMeterProvider` strictly around connection creation so `Open()`
  // runs after the global provider is restored, verifying
  // `hedged_read_metrics_` is initialized in `AsyncConnectionImpl`'s
  // constructor.
  std::shared_ptr<AsyncConnectionImpl> conn = [&] {
    ScopedMeterProvider const scoped_provider{global_provider};
    return MakeConnection(
        Options{}
            .set<storage_experimental::EnableReadHedgingOption>(true)
            .set<storage_experimental::ReadHedgeDelayOption>(
                std::chrono::milliseconds(100))
            .set<storage_experimental::MaxReadHedgesOption>(1));
  }();

  OpenFuture pending = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  PopStep("HedgeTimer1").set_value(true);
  PopStep("HedgeStart").set_value(true);

  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(404));
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));

  primary_start.set_value(true);
  PopStep("PrimaryFinish").set_value(true);
  result->reset();
}

/// @test Verifies `ReadHedgeRateLimitOption` is wired into `hedge_limiter_`.
TEST_F(OpenHedgingWiringTest, RateLimitOptionWiredToHedgeLimiter) {
  std::atomic<int> primary_cancel_count{0};
  // Only 2 RPCs (primary + 1st hedge); the 2nd hedge is denied by rate limit.
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &primary_cancel_count] {
        return MakeStalledStream("PrimaryStart", "PrimaryFinish",
                                 &primary_cancel_count);
      })
      .WillOnce([this] { return MakeSequencedStream("Hedge1Start", 501); });
  // Timer1 spawns Hedge1 (spending the 1-token initial burst); Timer2 is
  // denied by the 0.001/s rate limit and re-arms Timer2Retry instead of
  // dispatching a 2nd hedge.
  ExpectHedgeTimers({"HedgeTimer1", "HedgeTimer2", "HedgeTimer2Retry"},
                    std::chrono::milliseconds(100));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(100))
          .set<storage_experimental::MaxReadHedgesOption>(2)
          .set<storage_experimental::ReadHedgeRateLimitOption>(0.001)
          .set<storage_experimental::MaxConcurrentHedgesOption>(0)
          .set<storage_experimental::MaxTotalHedgesOption>(0));

  OpenFuture pending = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  PopStep("HedgeTimer1").set_value(true);
  promise<bool> hedge1_start = PopStep("Hedge1Start");
  PopStep("HedgeTimer2").set_value(true);
  promise<bool> retry_timer = PopStep("HedgeTimer2Retry");

  hedge1_start.set_value(true);
  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(501));
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));
  EXPECT_THAT(cancelled_timers_.load(), Eq(1));

  retry_timer.set_value(false);
  primary_start.set_value(true);
  PopStep("PrimaryFinish").set_value(true);
  result->reset();
}

/// @test Verifies `ReadHedgeRateLimitOption` also configures `hedge_limiter_`
/// burst capacity (allowing a 1-second burst without retry timers).
TEST_F(OpenHedgingWiringTest, RateLimitBurstCapacityWiredToHedgeLimiter) {
  std::atomic<int> primary_cancel_count{0};
  std::atomic<int> hedge1_cancel_count{0};
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &primary_cancel_count] {
        return MakeStalledStream("PrimaryStart", "PrimaryFinish",
                                 &primary_cancel_count);
      })
      .WillOnce([this, &hedge1_cancel_count] {
        return MakeStalledStream("Hedge1Start", "Hedge1Finish",
                                 &hedge1_cancel_count);
      })
      .WillOnce([this] { return MakeSequencedStream("Hedge2Start", 502); });
  // With burst capacity 2.0, both Timer1 and Timer2 dispatch hedges directly
  // without arming any rate-limit retry timer.
  ExpectHedgeTimers({"HedgeTimer1", "HedgeTimer2"},
                    std::chrono::milliseconds(100));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(100))
          .set<storage_experimental::MaxReadHedgesOption>(2)
          .set<storage_experimental::ReadHedgeRateLimitOption>(2.0)
          .set<storage_experimental::MaxConcurrentHedgesOption>(0)
          .set<storage_experimental::MaxTotalHedgesOption>(0));

  OpenFuture pending = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  PopStep("HedgeTimer1").set_value(true);
  promise<bool> hedge1_start = PopStep("Hedge1Start");
  PopStep("HedgeTimer2").set_value(true);
  PopStep("Hedge2Start").set_value(true);

  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(502));
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));
  EXPECT_THAT(hedge1_cancel_count.load(), Eq(1));
  EXPECT_THAT(cancelled_timers_.load(), Eq(0));

  primary_start.set_value(true);
  PopStep("PrimaryFinish").set_value(true);
  hedge1_start.set_value(true);
  PopStep("Hedge1Finish").set_value(true);
  result->reset();
}

/// @test Verifies `MaxConcurrentHedgesOption` is wired into `hedge_limiter_`.
TEST_F(OpenHedgingWiringTest, MaxConcurrentHedgesOptionWiredToHedgeLimiter) {
  std::atomic<int> primary1_cancel_count{0};
  std::atomic<int> primary2_cancel_count{0};
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &primary1_cancel_count] {
        return MakeStalledStream("Primary1Start", "Primary1Finish",
                                 &primary1_cancel_count);
      })
      .WillOnce([this, &primary2_cancel_count] {
        return MakeStalledStream("Primary2Start", "Primary2Finish",
                                 &primary2_cancel_count);
      })
      .WillOnce([this] { return MakeSequencedStream("Hedge1Start", 601); })
      .WillOnce([this] { return MakeSequencedStream("Hedge2Start", 602); });
  // Call 1 takes the single concurrency slot on Timer1; Call 2's Timer2 is
  // denied while Hedge1 is active and re-arms Timer2Retry, which succeeds once
  // Hedge1 finishes and releases the slot.
  ExpectHedgeTimers({"Timer1", "Timer2", "Timer2Retry"},
                    std::chrono::milliseconds(100));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(100))
          .set<storage_experimental::MaxReadHedgesOption>(1)
          .set<storage_experimental::MaxConcurrentHedgesOption>(1)
          .set<storage_experimental::ReadHedgeRateLimitOption>(0.0)
          .set<storage_experimental::MaxTotalHedgesOption>(0));

  OpenFuture call1 = Open(conn);
  promise<bool> primary1_start = PopStep("Primary1Start");
  promise<bool> timer1 = PopStep("Timer1");

  OpenFuture call2 = Open(conn);
  promise<bool> primary2_start = PopStep("Primary2Start");
  promise<bool> timer2 = PopStep("Timer2");

  // Call 1 acquires the only concurrent hedge slot.
  timer1.set_value(true);
  promise<bool> hedge1_start = PopStep("Hedge1Start");

  // Call 2's timer fires while Hedge1 is in-flight: denied, re-arms retry.
  timer2.set_value(true);
  promise<bool> timer2_retry = PopStep("Timer2Retry");

  // Complete Call 1 via Hedge1, releasing the concurrency slot.
  hedge1_start.set_value(true);
  OpenResult res1 = call1.get();
  ASSERT_THAT(res1, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*res1)->metadata()->generation(), Eq(601));
  EXPECT_THAT(primary1_cancel_count.load(), Eq(1));
  primary1_start.set_value(true);
  PopStep("Primary1Finish").set_value(true);
  res1->reset();

  // Retry timer now acquires the released slot and dispatches Hedge2.
  timer2_retry.set_value(true);
  PopStep("Hedge2Start").set_value(true);
  OpenResult res2 = call2.get();
  ASSERT_THAT(res2, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*res2)->metadata()->generation(), Eq(602));
  EXPECT_THAT(primary2_cancel_count.load(), Eq(1));
  primary2_start.set_value(true);
  PopStep("Primary2Finish").set_value(true);
  res2->reset();
}

/// @test Verifies a permanent failure on the primary aborts in-flight hedges
/// immediately (confirming the retry policy is wired into `HedgedOpenStream`).
TEST_F(OpenHedgingWiringTest, PrimaryPermanentFailureAbortsInFlightHedge) {
  std::atomic<int> hedge_cancel_count{0};
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this] {
        auto stream = std::make_unique<NiceMock<MockStream>>();
        ExpectStreamStart(
            *stream, [this] { return sequencer_.PushBack("PrimaryStart"); });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(PermanentError());
        });
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      })
      .WillOnce([this, &hedge_cancel_count] {
        return MakeStalledStream("HedgeStart", "HedgeFinish",
                                 &hedge_cancel_count);
      });
  ExpectHedgeTimers({"HedgeTimer1"}, std::chrono::milliseconds(100));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(100))
          .set<storage_experimental::MaxReadHedgesOption>(1));

  OpenFuture pending = Open(conn);
  promise<bool> primary_start = PopStep("PrimaryStart");
  PopStep("HedgeTimer1").set_value(true);
  promise<bool> hedge_start = PopStep("HedgeStart");

  // Primary fails permanently -> aborts in-flight hedge without waiting for it.
  primary_start.set_value(false);
  ASSERT_TRUE(pending.is_ready());
  OpenResult result = pending.get();
  EXPECT_THAT(result, StatusIs(PermanentError().code()));
  EXPECT_THAT(hedge_cancel_count.load(), Eq(1));

  hedge_start.set_value(true);
  PopStep("HedgeFinish").set_value(true);
}

/// @test Verifies transient failures on the hedged open factory emit
/// `[gcs-retry]` log records (confirming `OpenLogging::kEnabled`).
TEST_F(OpenHedgingWiringTest, HedgedPrimaryTransientErrorLogsRetry) {
  ScopedLog log;
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this] {
        auto stream = std::make_unique<NiceMock<MockStream>>();
        ExpectStreamStart(*stream, [this] {
          return sequencer_.PushBack("PrimaryAttempt1Start");
        });
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(TransientError());
        });
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      })
      .WillOnce(
          [this] { return MakeSequencedStream("PrimaryAttempt2Start", 801); });

  // First timer is the 500ms hedge timer; second timer is the retry backoff
  // timer after PrimaryAttempt1 fails transiently.
  int timer_calls = 0;
  EXPECT_CALL(*mock_cq_, MakeRelativeTimer)
      .Times(2)
      .WillRepeatedly([this, &timer_calls](std::chrono::nanoseconds d) {
        int const n = ++timer_calls;
        if (n == 1) {
          EXPECT_THAT(d, Eq(std::chrono::milliseconds(500)));
        }
        std::string const name = (n == 1) ? "HedgeTimer1" : "RetryBackoff";
        future<bool> step = sequencer_.PushBack(name);
        auto timer_promise = std::make_shared<
            promise<StatusOr<std::chrono::system_clock::time_point>>>(
            [this] { ++cancelled_timers_; });
        TimerFuture timer_future = timer_promise->get_future();
        step.then([timer_promise](future<bool> f) mutable {
          if (!f.get()) {
            return timer_promise->set_value(
                internal::CancelledError("timer cancelled", GCP_ERROR_INFO()));
          }
          timer_promise->set_value(std::chrono::system_clock::now());
        });
        return timer_future;
      });

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(500))
          .set<storage_experimental::MaxReadHedgesOption>(1));

  OpenFuture pending = Open(conn);
  promise<bool> attempt1 = PopStep("PrimaryAttempt1Start");
  promise<bool> hedge_timer = PopStep("HedgeTimer1");

  attempt1.set_value(false);
  PopStep("RetryBackoff").set_value(true);
  PopStep("PrimaryAttempt2Start").set_value(true);

  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(801));
  EXPECT_THAT(cancelled_timers_.load(), Eq(1));
  hedge_timer.set_value(false);
  result->reset();

  EXPECT_THAT(RetryRecords(log), Not(IsEmpty()));
}

/// @test Verifies `AsyncConnectionImpl::Open()` passes `current` to
/// `HedgedOpenStream()`, so a continuation on the returned future observes the
/// call options even when resolved under a different `OptionsSpan`.
TEST_F(OpenHedgingWiringTest, HedgedOpenRestoresCallerOptionsInContinuation) {
  struct TestContextOption {
    using Type = std::string;
  };

  std::atomic<int> primary_cancel_count{0};
  EXPECT_CALL(*mock_stub_, AsyncBidiReadObject)
      .WillOnce([this, &primary_cancel_count] {
        return MakeStalledStream("PrimaryStart", "PrimaryFinish",
                                 &primary_cancel_count);
      })
      .WillOnce([this] { return MakeSequencedStream("HedgeStart", 901); });
  ExpectHedgeTimers({"HedgeTimer1"}, std::chrono::milliseconds(100));

  std::shared_ptr<AsyncConnectionImpl> conn = MakeConnection(
      Options{}
          .set<storage_experimental::EnableReadHedgingOption>(true)
          .set<storage_experimental::ReadHedgeDelayOption>(
              std::chrono::milliseconds(100))
          .set<storage_experimental::MaxReadHedgesOption>(1));

  Options call_opts = conn->options();
  call_opts.set<TestContextOption>("call-context");

  bool continuation_ran = false;
  std::string observed_context;
  OpenFuture pending =
      Open(conn, std::move(call_opts)).then([&](OpenFuture f) -> OpenResult {
        continuation_ran = true;
        observed_context = internal::CurrentOptions().get<TestContextOption>();
        return f.get();
      });

  promise<bool> primary_start = PopStep("PrimaryStart");
  PopStep("HedgeTimer1").set_value(true);
  promise<bool> hedge_start = PopStep("HedgeStart");

  {
    internal::OptionsSpan decoy(
        Options{}.set<TestContextOption>("decoy-context"));
    EXPECT_THAT(internal::CurrentOptions().get<TestContextOption>(),
                Eq("decoy-context"));
    hedge_start.set_value(true);
    EXPECT_THAT(internal::CurrentOptions().get<TestContextOption>(),
                Eq("decoy-context"));
  }

  EXPECT_TRUE(continuation_ran);
  EXPECT_THAT(observed_context, Eq("call-context"));

  OpenResult result = pending.get();
  ASSERT_THAT(result, IsOkAndHolds(NotNull()));
  EXPECT_THAT((*result)->metadata()->generation(), Eq(901));
  EXPECT_THAT(primary_cancel_count.load(), Eq(1));

  primary_start.set_value(true);
  PopStep("PrimaryFinish").set_value(true);
  result->reset();
}

TEST(AsyncConnectionImplTest, WarmUpNotFound) {
  ScopedLog log;
  constexpr char const kExpectedRequest[] = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    object: "__gcs_sdk_warmup_nonexistent_object__"
    generation: 1
  )pb";

  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const& options) {
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);

        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start").then([](auto) { return true; });
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&](google::storage::v2::BidiReadObjectRequest const& r,
                          grpc::WriteOptions) {
              google::storage::v2::BidiReadObjectSpec expected;
              EXPECT_TRUE(
                  TextFormat::ParseFromString(kExpectedRequest, &expected));
              EXPECT_THAT(r.read_object_spec(), IsProtoEqual(expected));
              return sequencer.PushBack("Write").then(
                  [](auto) { return true; });
            });
        EXPECT_CALL(*stream, Read).WillOnce([&] {
          return sequencer.PushBack("Read").then([](auto) {
            return std::optional<google::storage::v2::BidiReadObjectResponse>();
          });
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status(StatusCode::kNotFound, "not found"); });
        });
        EXPECT_CALL(*stream, Cancel).WillRepeatedly([] {});
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions());

  future<Status> pending = connection->WarmUp(
      {storage::BucketName("test-bucket"), "", connection->options()});

  for (char const* step : {"Start", "Write", "Read", "Finish"}) {
    std::pair<promise<void>, std::string> next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value();
  }

  EXPECT_THAT(pending.get(), IsOk());
  EXPECT_THAT(RetryRecords(log), IsEmpty());
}

TEST(AsyncConnectionImplTest, WarmUpObjectPrefixAndSingleProbe) {
  ScopedLog log;
  constexpr char const kExpectedRequest[] = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    object: "tenant-a/__gcs_sdk_warmup_nonexistent_object__"
    generation: 1
  )pb";

  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .Times(1)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start").then([](auto) { return true; });
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&](google::storage::v2::BidiReadObjectRequest const& r,
                          grpc::WriteOptions) {
              google::storage::v2::BidiReadObjectSpec expected;
              EXPECT_TRUE(
                  TextFormat::ParseFromString(kExpectedRequest, &expected));
              EXPECT_THAT(r.read_object_spec(), IsProtoEqual(expected));
              return sequencer.PushBack("Write").then(
                  [](auto) { return true; });
            });
        EXPECT_CALL(*stream, Read).WillOnce([&] {
          return sequencer.PushBack("Read").then([](auto) {
            return std::optional<google::storage::v2::BidiReadObjectResponse>();
          });
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status(StatusCode::kNotFound, "not found"); });
        });
        EXPECT_CALL(*stream, Cancel).WillRepeatedly([] {});
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions(Options{}.set<GrpcNumChannelsOption>(4)));

  future<Status> pending = connection->WarmUp(
      {storage::BucketName("test-bucket"), "tenant-a/", connection->options()});

  for (char const* step : {"Start", "Write", "Read", "Finish"}) {
    std::pair<promise<void>, std::string> next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value();
  }

  EXPECT_THAT(pending.get(), IsOk());
  EXPECT_THAT(RetryRecords(log), IsEmpty());
}

TEST(AsyncConnectionImplTest, WarmUpOkCancelsStream) {
  ScopedLog log;
  constexpr char const kExpectedRequest[] = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    object: "__gcs_sdk_warmup_nonexistent_object__"
    generation: 1
  )pb";

  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start").then([](auto) { return true; });
        });
        EXPECT_CALL(*stream, Write)
            .WillOnce([&](google::storage::v2::BidiReadObjectRequest const& r,
                          grpc::WriteOptions) {
              google::storage::v2::BidiReadObjectSpec expected;
              EXPECT_TRUE(
                  TextFormat::ParseFromString(kExpectedRequest, &expected));
              EXPECT_THAT(r.read_object_spec(), IsProtoEqual(expected));
              return sequencer.PushBack("Write").then(
                  [](auto) { return true; });
            });
        EXPECT_CALL(*stream, Read).WillOnce([&] {
          return sequencer.PushBack("Read").then([](auto) {
            return std::make_optional(
                google::storage::v2::BidiReadObjectResponse{});
          });
        });
        EXPECT_CALL(*stream, Cancel).WillOnce([&] {
          (void)sequencer.PushBack("Cancel");
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status(StatusCode::kCancelled, "cancelled"); });
        });
        return std::unique_ptr<BidiReadStream>(std::move(stream));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions());

  future<Status> pending = connection->WarmUp(
      {storage::BucketName("test-bucket"), "", connection->options()});

  for (char const* step : {"Start", "Write", "Read", "Cancel", "Finish"}) {
    std::pair<promise<void>, std::string> next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value();
  }

  EXPECT_THAT(pending.get(), IsOk());
  EXPECT_THAT(RetryRecords(log), IsEmpty());
}

TEST(AsyncConnectionImplTest, WarmUpRedirectAndRetry) {
  ScopedLog log;
  constexpr char const kExpectedRequest0[] = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    object: "__gcs_sdk_warmup_nonexistent_object__"
    generation: 1
  )pb";
  constexpr char const kExpectedRequest1[] = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    object: "__gcs_sdk_warmup_nonexistent_object__"
    generation: 1
    read_handle { handle: "test-read-handle" }
    routing_token: "test-routing-token"
  )pb";

  AsyncSequencer<void> sequencer;
  auto make_stream = [&sequencer](char const* expected_text, Status finish_st) {
    auto stream = std::make_unique<MockStream>();
    EXPECT_CALL(*stream, Start).WillOnce([&sequencer] {
      return sequencer.PushBack("Start").then([](auto) { return true; });
    });
    EXPECT_CALL(*stream, Write)
        .WillOnce([&sequencer, expected_text](
                      google::storage::v2::BidiReadObjectRequest const& r,
                      grpc::WriteOptions) {
          google::storage::v2::BidiReadObjectSpec expected;
          EXPECT_TRUE(TextFormat::ParseFromString(expected_text, &expected));
          EXPECT_THAT(r.read_object_spec(), IsProtoEqual(expected));
          return sequencer.PushBack("Write").then([](auto) { return true; });
        });
    EXPECT_CALL(*stream, Read).WillOnce([&sequencer] {
      return sequencer.PushBack("Read").then([](auto) {
        return std::optional<google::storage::v2::BidiReadObjectResponse>();
      });
    });
    EXPECT_CALL(*stream, Finish)
        .WillOnce([&sequencer, st = std::move(finish_st)] {
          return sequencer.PushBack("Finish").then([st](auto) { return st; });
        });
    EXPECT_CALL(*stream, Cancel).WillRepeatedly([] {});
    return std::unique_ptr<BidiReadStream>(std::move(stream));
  };

  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&] {
        return make_stream(
            kExpectedRequest0,
            RedirectError("test-read-handle", "test-routing-token"));
      })
      .WillOnce([&] {
        return make_stream(kExpectedRequest1,
                           Status(StatusCode::kNotFound, "not found"));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<AsyncConnectionImpl>(
      pool.cq(), std::shared_ptr<GrpcChannelRefresh>(), mock, TestOptions());

  future<Status> pending = connection->WarmUp(
      {storage::BucketName("test-bucket"), "", connection->options()});

  for (int attempt = 0; attempt < 2; ++attempt) {
    for (char const* step : {"Start", "Write", "Read", "Finish"}) {
      std::pair<promise<void>, std::string> next = sequencer.PopFrontWithName();
      EXPECT_EQ(next.second, step);
      next.first.set_value();
    }
  }

  EXPECT_THAT(pending.get(), IsOk());
  EXPECT_THAT(RetryRecords(log),
              ElementsAre(AllOf(HasSubstr("[gcs-retry]"), HasSubstr("WarmUp"),
                                HasSubstr("attempt 1"))));
}

TEST(AsyncConnectionImplTest, WarmUpPermanentError) {
  ScopedLog log;
  Status const perm_error(StatusCode::kPermissionDenied, "uh-oh");
  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject).WillOnce([&] {
    return MakeErrorStream(sequencer, perm_error);
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions());

  future<Status> pending = connection->WarmUp(
      {storage::BucketName("test-bucket"), "", connection->options()});

  for (char const* step : {"Start", "Finish"}) {
    std::pair<promise<void>, std::string> next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value();
  }

  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kPermissionDenied));
  EXPECT_THAT(RetryRecords(log), IsEmpty());
}

TEST(AsyncConnectionImplTest, WarmUpTooManyTransients) {
  ScopedLog log;
  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .Times(kRetryAttempts + 1)
      .WillRepeatedly(
          [&] { return MakeErrorStream(sequencer, TransientError()); });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<AsyncConnectionImpl>(
      pool.cq(), std::shared_ptr<GrpcChannelRefresh>(), mock, TestOptions());

  future<Status> pending = connection->WarmUp(
      {storage::BucketName("test-bucket"), "", connection->options()});

  for (int i = 0; i != kRetryAttempts + 1; ++i) {
    for (char const* step : {"Start", "Finish"}) {
      std::pair<promise<void>, std::string> next = sequencer.PopFrontWithName();
      EXPECT_EQ(next.second, step);
      next.first.set_value();
    }
  }

  EXPECT_THAT(pending.get(), StatusIs(TransientError().code()));
  auto const matches = [](int attempt) {
    return AllOf(HasSubstr("[gcs-retry]"), HasSubstr("WarmUp"),
                 HasSubstr("attempt " + std::to_string(attempt)));
  };
  EXPECT_THAT(RetryRecords(log), ElementsAre(matches(1), matches(2)));
}

TEST(AsyncConnectionImplTest, WarmUpCancel) {
  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject).WillOnce([&] {
    return MakeErrorStream(sequencer, TransientError());
  });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions());

  future<Status> pending = connection->WarmUp(
      {storage::BucketName("test-bucket"), "", connection->options()});

  std::pair<promise<void>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value();

  EXPECT_TRUE(pending.cancel());

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value();

  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
}

// The multi-stream optimization only applies to object descriptors. `WarmUp()`
// opens and discards a single probe stream without creating an object
// descriptor, so it must not report `kMultistreamInMrd` even when the option is
// enabled.
TEST(AsyncConnectionImplTest, WarmUpDoesNotSendFeaturesHeader) {
  ValidateMetadataFixture fixture;
  std::multimap<std::string, std::string> metadata;
  AsyncSequencer<void> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options) {
        EXPECT_TRUE(
            options->get<storage::EnableMultiStreamOptimizationOption>());
        metadata = fixture.GetMetadata(*context);
        return MakeErrorStream(sequencer, PermanentError());
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  auto connection = std::make_shared<AsyncConnectionImpl>(
      CompletionQueue(mock_cq), std::shared_ptr<GrpcChannelRefresh>(), mock,
      TestOptions(
          Options{}.set<storage::EnableMultiStreamOptimizationOption>(true)));

  future<Status> pending = connection->WarmUp(
      {storage::BucketName("test-bucket"), "", connection->options()});

  for (char const* step : {"Start", "Finish"}) {
    std::pair<promise<void>, std::string> next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, step);
    next.first.set_value();
  }

  EXPECT_THAT(pending.get(), IsOk());
  EXPECT_THAT(metadata, Not(Contains(Key(kFeaturesHeader))));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

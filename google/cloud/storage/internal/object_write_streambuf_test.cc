// Copyright 2019 Google LLC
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

#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/storage/internal/object_write_streambuf.h"
#include "google/cloud/storage/internal/connection_impl.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/object_metadata.h"
#include "google/cloud/storage/object_write_stream.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_client.h"
#include "google/cloud/storage/testing/mock_generic_stub.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/version.h"
#include <gmock/gmock.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::ByMove;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::InvokeWithoutArgs;
using ::testing::Pair;
using ::testing::Return;
using ::testing::StrictMock;
using ::testing::UnorderedElementsAre;

using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;
using DoubleHistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;
using UInt64HistPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Histogram<std::uint64_t>>;

struct RecordedUploadOperation {
  std::map<std::string, std::string> op_attrs;
  std::map<std::string, std::string> dur_attrs;
  std::int64_t op_marker = 0;
  std::int64_t dur_marker = 0;
  double duration_seconds = -1.0;
};

struct RecordedUploadPayload {
  std::uint64_t bytes = 0;
  std::map<std::string, std::string> attrs;
  std::int64_t marker = 0;
};

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
MakeProviderForMeter(opentelemetry::nostd::shared_ptr<MockMeter> meter) {
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              std::move(meter))));
  return opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::MeterProvider>(std::move(provider));
}

std::shared_ptr<storage_internal::OperationMetrics> MakeOperationMetrics(
    RecordedUploadOperation& recorded) {
  auto op_counter = std::make_unique<StrictMock<MockCounter<std::uint64_t>>>();
  EXPECT_CALL(*op_counter, Add(std::uint64_t{1}, _, _))
      .WillOnce([&](std::uint64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        recorded.op_attrs = ExtractStringMetricAttrs(kv);
        recorded.op_marker = ExtractMarker(ctx);
      });
  auto dur_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*dur_hist, Record(Ge(0.0), _, _))
      .WillOnce([&](double value,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        recorded.duration_seconds = value;
        recorded.dur_attrs = ExtractStringMetricAttrs(kv);
        recorded.dur_marker = ExtractMarker(ctx);
      });
  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter,
              CreateUInt64Counter(Eq("gcp.storage.client.operations"), _, _))
      .WillOnce(Return(ByMove(CounterPtr(op_counter.release()))));
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(Eq("gcp.client.request.duration"), _, _))
      .WillOnce(Return(ByMove(DoubleHistPtr(dur_hist.release()))));
  return std::make_shared<storage_internal::OperationMetrics>(
      MakeProviderForMeter(std::move(meter)), "storage.googleapis.com", "http");
}

std::shared_ptr<storage_internal::PayloadMetrics> MakePayloadMetrics(
    int expected_calls, RecordedUploadPayload& recorded) {
  auto req_hist = std::make_unique<StrictMock<MockHistogram<std::uint64_t>>>();
  if (expected_calls > 0) {
    EXPECT_CALL(*req_hist, Record(_, _, _))
        .Times(expected_calls)
        .WillRepeatedly([&](std::uint64_t value,
                            opentelemetry::common::KeyValueIterable const& kv,
                            opentelemetry::context::Context const& ctx) {
          recorded.bytes = value;
          recorded.attrs = ExtractStringMetricAttrs(kv);
          recorded.marker = ExtractMarker(ctx);
        });
  }
  auto resp_hist = std::make_unique<StrictMock<MockHistogram<std::uint64_t>>>();
  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Histogram(
                          Eq("gcp.storage.client.request.body.size"), _, _))
      .WillOnce(Return(ByMove(UInt64HistPtr(req_hist.release()))));
  EXPECT_CALL(*meter, CreateUInt64Histogram(
                          Eq("gcp.storage.client.response.body.size"), _, _))
      .WillOnce(Return(ByMove(UInt64HistPtr(resp_hist.release()))));
  return std::make_shared<storage_internal::PayloadMetrics>(
      MakeProviderForMeter(std::move(meter)), "storage.googleapis.com", "http");
}

/// @test Verify that uploading an empty stream creates a single chunk.
TEST(ObjectWriteStreambufTest, EmptyStream) {
  auto mock = std::make_unique<testing::MockClient>();

  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_EQ(0, r.payload_size());
    EXPECT_EQ(0, r.offset());
    EXPECT_TRUE(r.last_chunk());
    return QueryResumableUploadResponse{std::nullopt, ObjectMetadata()};
  });

  ObjectWriteStream stream(std::make_unique<ObjectWriteStreambuf>(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/0,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled));
  stream.Close();
  EXPECT_STATUS_OK(stream.last_status());
}

/// @test Verify that streams auto-finalize if enabled.
TEST(ObjectWriteStreambufTest, AutoFinalizeEnabled) {
  auto mock = std::make_unique<testing::MockClient>();

  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_EQ(0, r.payload_size());
    EXPECT_EQ(0, r.offset());
    EXPECT_TRUE(r.last_chunk());
    return QueryResumableUploadResponse{std::nullopt, ObjectMetadata()};
  });

  {
    ObjectWriteStream stream(std::make_unique<ObjectWriteStreambuf>(
        std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
        /*committed_size=*/0, std::nullopt,
        /*max_buffer_size=*/0, CreateNullHashFunction(), HashValues{},
        CreateNullHashValidator(), AutoFinalizeConfig::kEnabled));
  }
}

/// @test Verify that streams do not auto-finalize if so configured.
TEST(ObjectWriteStreambufTest, AutoFinalizeDisabled) {
  auto mock = std::make_unique<testing::MockClient>();

  EXPECT_CALL(*mock, UploadChunk).Times(0);

  {
    ObjectWriteStream stream(std::make_unique<ObjectWriteStreambuf>(
        std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
        /*committed_size=*/0, std::nullopt,
        /*max_buffer_size=*/0, CreateNullHashFunction(), HashValues{},
        CreateNullHashValidator(), AutoFinalizeConfig::kDisabled));
  }
}

/// @test Verify that uploading a small stream creates a single chunk.
TEST(ObjectWriteStreambufTest, SmallStream) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload = "small test payload";
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{payload}));
    EXPECT_TRUE(r.last_chunk());
    EXPECT_EQ(r.upload_size().value_or(0), payload.size());
    return QueryResumableUploadResponse{std::nullopt, ObjectMetadata()};
  });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  streambuf.sputn(payload.data(), payload.size());
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test Verify that uploading a stream which ends on an upload chunk quantum
/// works as expected.
TEST(ObjectWriteStreambufTest, EmptyTrailer) {
  auto mock = std::make_unique<testing::MockClient>();

  auto quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(quantum, '*');

  ::testing::InSequence sequence;
  std::uint64_t committed_size = 0;
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{payload}));
        EXPECT_FALSE(r.last_chunk());
        committed_size += r.payload_size();
        return QueryResumableUploadResponse{committed_size, std::nullopt};
      })
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{}));
        EXPECT_TRUE(r.last_chunk());
        committed_size += r.payload_size();
        return QueryResumableUploadResponse{committed_size, ObjectMetadata()};
      });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  streambuf.sputn(payload.data(), payload.size());
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test Verify that a stream sends a single message for large payloads.
TEST(ObjectWriteStreambufTest, FlushAfterLargePayload) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const p0(3 * quantum, '*');
  std::string const p1("trailer");

  ::testing::InSequence seq;
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_FALSE(r.last_chunk());
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{p0}));
        return QueryResumableUploadResponse{p0.size(), std::nullopt};
      })
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_TRUE(r.last_chunk());
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{p1}));
        return QueryResumableUploadResponse{r.offset() + r.payload_size(),
                                            ObjectMetadata()};
      });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/3 * quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  streambuf.sputn(p0.data(), p0.size());
  streambuf.sputn(p1.data(), p1.size());
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test Verify that a stream flushes when a full quantum is available.
TEST(ObjectWriteStreambufTest, FlushAfterFullQuantum) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const p0("header");
  std::string const p1(quantum, '*');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](UploadChunkRequest const& r) {
        auto const trailer = p1.substr(0, quantum - p0.size());
        EXPECT_THAT(r.payload(),
                    ElementsAre(ConstBuffer{p0}, ConstBuffer{trailer}));
        EXPECT_FALSE(r.last_chunk());
        return QueryResumableUploadResponse{r.offset() + r.payload_size(),
                                            std::nullopt};
      })
      .WillOnce([&](UploadChunkRequest const& r) {
        auto const expected = p1.substr(p1.size() - p0.size());
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{expected}));
        EXPECT_TRUE(r.last_chunk());
        EXPECT_EQ(r.upload_size().value_or(0), p0.size() + p1.size());
        return QueryResumableUploadResponse{r.offset() + r.payload_size(),
                                            ObjectMetadata()};
      });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  streambuf.sputn(p0.data(), p0.size());
  streambuf.sputn(p1.data(), p1.size());
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test Verify that a stream flushes when adding one character at a time.
TEST(ObjectWriteStreambufTest, OverflowFlushAtFullQuantum) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const payload = std::string(quantum, '*');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_FALSE(r.last_chunk());
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{payload}));
    return QueryResumableUploadResponse{quantum, std::nullopt};
  });
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    std::string expected = " ";
    EXPECT_TRUE(r.last_chunk());
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{expected}));
    return QueryResumableUploadResponse{quantum + 1, ObjectMetadata()};
  });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  for (auto const& c : payload) {
    EXPECT_EQ(c, streambuf.sputc(c));
  }
  EXPECT_EQ(' ', streambuf.sputc(' '));
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
  EXPECT_EQ(ObjectWriteStreambuf::traits_type::eof(), streambuf.sputc(' '));
}

/// @test verify that bytes not accepted by GCS will be re-uploaded next Flush.
TEST(ObjectWriteStreambufTest, SomeBytesNotAccepted) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload = std::string(quantum - 2, '*') + "abcde";

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    auto expected = payload.substr(0, quantum);
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{expected}));
    return QueryResumableUploadResponse{quantum, std::nullopt};
  });
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    auto const expected = payload.substr(quantum);
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{expected}));
    return QueryResumableUploadResponse{quantum + expected.size(),
                                        ObjectMetadata()};
  });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  std::ostream output(&streambuf);
  output << payload;
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test verify that the upload stream transitions to a bad state if the
/// committed size jumps ahead.
TEST(ObjectWriteStreambufTest, CommittedSizeJumpsAhead) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload = std::string(quantum * 2, '*');

  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    auto expected = payload.substr(0, 2 * quantum);
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{expected}));
    // Simulate a condition where the server reports more bytes committed
    // than expected
    return QueryResumableUploadResponse{3 * quantum, std::nullopt};
  });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);
  std::ostream output(&streambuf);
  output << payload;
  EXPECT_FALSE(output.good());
  EXPECT_THAT(streambuf.last_status(), StatusIs(StatusCode::kAborted));
}

/// @test verify that the upload stream transitions to a bad state if the next
/// expected byte decreases.
TEST(ObjectWriteStreambufTest, CommittedSizeDecreases) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload = std::string(quantum * 2, '*');

  auto const initial_committed_size = 2 * quantum;
  EXPECT_CALL(*mock, UploadChunk).WillOnce(InvokeWithoutArgs([&]() {
    return QueryResumableUploadResponse{quantum, std::nullopt};
  }));

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/initial_committed_size, std::nullopt,
      /*max_buffer_size=*/quantum, CreateNullHashFunction(), HashValues{},
      CreateNullHashValidator(), AutoFinalizeConfig::kEnabled);
  std::ostream output(&streambuf);
  output << payload;
  EXPECT_FALSE(output.good());
  EXPECT_THAT(streambuf.last_status(), StatusIs(StatusCode::kAborted));
}

/// @test verify that the upload stream transitions to a bad state on a partial
/// write.
TEST(ObjectWriteStreambufTest, PartialUploadChunk) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload = std::string(quantum * 4, '*');

  EXPECT_CALL(*mock, UploadChunk).WillOnce(InvokeWithoutArgs([&]() {
    return QueryResumableUploadResponse{2 * quantum, std::nullopt};
  }));

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);
  std::ostream output(&streambuf);
  output.write(payload.data(), payload.size());
  EXPECT_FALSE(output.good());
  EXPECT_THAT(streambuf.last_status(), StatusIs(StatusCode::kAborted));
}

/// @test Verify that a stream flushes when mixing operations that add one
/// character at a time and operations that add buffers.
TEST(ObjectWriteStreambufTest, MixPutcPutn) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload_1("header");
  std::string const payload_2(quantum, '*');

  ::testing::InSequence sequence;
  std::uint64_t committed_size = 0;
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_FALSE(r.last_chunk());
    auto expected = payload_2.substr(0, quantum - payload_1.size());
    EXPECT_THAT(r.payload(),
                ElementsAre(ConstBuffer{payload_1}, ConstBuffer{expected}));
    committed_size += r.payload_size();
    return QueryResumableUploadResponse{committed_size, std::nullopt};
  });
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_TRUE(r.last_chunk());
    auto expected = payload_2.substr(payload_2.size() - payload_1.size());
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{expected}));
    return QueryResumableUploadResponse{payload_1.size() + payload_2.size(),
                                        ObjectMetadata{}};
  });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  for (auto const& c : payload_1) {
    streambuf.sputc(c);
  }
  streambuf.sputn(payload_2.data(), payload_2.size());
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test Verify that a stream created for a finished upload starts out as
/// closed.
TEST(ObjectWriteStreambufTest, CreatedForFinalizedUpload) {
  auto mock = std::make_unique<testing::MockClient>();

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id", 0,
      ObjectMetadata(),
      /*max_buffer_size=*/0, CreateNullHashFunction(), HashValues{},
      CreateNullHashValidator(), AutoFinalizeConfig::kEnabled);
  EXPECT_EQ(streambuf.IsOpen(), false);
  auto close_result = streambuf.Close();
  ASSERT_STATUS_OK(close_result);
}

/// @test A regression test for #8868.
///    https://github.com/googleapis/google-cloud-cpp/issues/8868
TEST(ObjectWriteStreambufTest, Regression8868) {
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const payload = std::string(quantum, '0');
  using ::testing::Return;

  auto mock = std::make_unique<testing::MockGenericStub>();
  ::testing::InSequence sequence;
  // Simulate an upload chunk that has some kind of transient error.
  EXPECT_CALL(*mock, options);  // Called from StorageConnectionImpl::Create()
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "try-again")));
  // This should trigger a `QueryResumableUpload()`, simulate the case where
  // all the data is reported as "committed", but the payload is not reported
  // back.
  EXPECT_CALL(*mock, QueryResumableUpload)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(QueryResumableUploadResponse{quantum, ObjectMetadata()}));

  using us = std::chrono::microseconds;
  auto retry = StorageConnectionImpl::Create(std::move(mock));
  google::cloud::internal::OptionsSpan const span(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(3).clone())
          .set<BackoffPolicyOption>(
              ExponentialBackoffPolicy(us(1), us(2), 2).clone())
          .set<IdempotencyPolicyOption>(
              AlwaysRetryIdempotencyPolicy{}.clone()));
  ObjectWriteStreambuf streambuf(
      std::move(retry), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0,
      /*metadata=*/std::nullopt,
      /*max_buffer_size=*/2 * quantum, CreateNullHashFunction(), HashValues{},
      CreateNullHashValidator(), AutoFinalizeConfig::kEnabled);
  EXPECT_TRUE(streambuf.IsOpen());
  streambuf.sputn(payload.data(), payload.size());
  auto close = streambuf.Close();
  ASSERT_STATUS_OK(close);
  EXPECT_FALSE(streambuf.IsOpen());
  EXPECT_EQ(close->committed_size.value_or(0), quantum);
  EXPECT_TRUE(close->payload.has_value());

  // Before the fixes for #8868 this second call (which is legal, though maybe
  // a bit silly) would crash.  Basically the class assumed that the final
  // UploadChunk() would always return an error or a full payload.  That is now
  // guaranteed by the StorageConnectionImpl.
  close = streambuf.Close();
  ASSERT_STATUS_OK(close);
  EXPECT_FALSE(streambuf.IsOpen());
  EXPECT_EQ(close->committed_size.value_or(0), quantum);
  EXPECT_TRUE(close->payload.has_value());
}

/// @test Verify that last error status is accessible for small payload.
TEST(ObjectWriteStreambufTest, ErrorInSmallPayload) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload = "small test payload";

  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{payload}));
    return Status(StatusCode::kInvalidArgument, "Invalid Argument");
  });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  streambuf.sputn(payload.data(), payload.size());
  auto response = streambuf.Close();
  EXPECT_THAT(response, StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(streambuf.last_status(), StatusIs(StatusCode::kInvalidArgument));
}

/// @test Verify that last error status is accessible for large payloads.
TEST(ObjectWriteStreambufTest, ErrorInLargePayload) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload_1(3 * quantum, '*');
  std::string const payload_2("trailer");

  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const&) {
    return Status(StatusCode::kInvalidArgument, "Invalid Argument");
  });
  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  streambuf.sputn(payload_1.data(), payload_1.size());
  EXPECT_THAT(streambuf.last_status(), StatusIs(StatusCode::kInvalidArgument));
  EXPECT_EQ(streambuf.resumable_session_id(), "test-only-upload-id");

  streambuf.sputn(payload_2.data(), payload_2.size());
  EXPECT_THAT(streambuf.last_status(), StatusIs(StatusCode::kInvalidArgument));

  auto response = streambuf.Close();
  EXPECT_THAT(response, StatusIs(StatusCode::kInvalidArgument));
}

/// @test Verify that uploads of known size work.
TEST(ObjectWriteStreambufTest, KnownSizeUpload) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload(2 * quantum, '*');

  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{payload}));
        return QueryResumableUploadResponse{2 * quantum, std::nullopt};
      })
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{payload}));
        return QueryResumableUploadResponse{4 * quantum, std::nullopt};
      })
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_THAT(r.payload(),
                    ElementsAre(ConstBuffer{payload.data(), quantum}));
        // When using X-Upload-Content-Length GCS finalizes the upload when
        // enough data is sent, regardless of whether the client marks a chunk
        // as the final chunk. Furthermore, the response does not have a
        // committed size.
        return QueryResumableUploadResponse{std::nullopt, ObjectMetadata()};
      });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  streambuf.sputn(payload.data(), 2 * quantum);
  streambuf.sputn(payload.data(), 2 * quantum);
  streambuf.sputn(payload.data(), quantum);
  EXPECT_EQ(5 * quantum, streambuf.next_expected_byte());
  EXPECT_FALSE(streambuf.IsOpen());
  EXPECT_STATUS_OK(streambuf.last_status());
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test Verify flushing partially full buffers works.
TEST(ObjectWriteStreambufTest, Pubsync) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const payload = std::string(quantum, '*');

  ::testing::InSequence sequence;
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{payload}));
    EXPECT_FALSE(r.last_chunk());
    return QueryResumableUploadResponse{quantum, std::nullopt};
  });
  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{payload}));
    EXPECT_TRUE(r.last_chunk());
    return QueryResumableUploadResponse{2 * quantum, ObjectMetadata()};
  });

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/2 * quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kEnabled);

  EXPECT_EQ(quantum, streambuf.sputn(payload.data(), quantum));
  EXPECT_EQ(0, streambuf.pubsync());
  EXPECT_EQ(quantum, streambuf.sputn(payload.data(), quantum));
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test Verify flushing too small a buffer does nothing.
TEST(ObjectWriteStreambufTest, PubsyncTooSmall) {
  auto mock = std::make_unique<testing::MockClient>();

  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto const half = quantum / 2;
  std::string const p0(half, '0');

  // Write some data and flush it.  This should result in no calls to
  // UploadChunk(), as the buffer is too small to fill a chunk and "auto
  // finalize" is disabled.
  EXPECT_CALL(*mock, UploadChunk).Times(0);

  ObjectWriteStreambuf streambuf(
      std::move(mock), ResumableUploadRequest(), "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/2 * quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kDisabled);

  EXPECT_EQ(half, streambuf.sputn(p0.data(), half));
  EXPECT_EQ(0, streambuf.pubsync());
}

/// @test Verify custom headers are passed to UploadChunk()
TEST(ObjectWriteStreambufTest, WriteObjectWithCustomHeader) {
  auto mock = std::make_unique<testing::MockClient>();
  auto const quantum = internal::UploadChunkRequest::kChunkSizeQuantum;
  auto const p0 = std::string(quantum, '0');
  auto const p1 = std::string(quantum, '1');

  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](internal::UploadChunkRequest const& r) {
        EXPECT_FALSE(r.last_chunk());
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{p0}));
        EXPECT_EQ("header-value", r.GetOption<CustomHeader>().value_or(""));
        return internal::QueryResumableUploadResponse{r.payload_size(),
                                                      std::nullopt};
      })
      .WillOnce([&](internal::UploadChunkRequest const& r) {
        EXPECT_FALSE(r.last_chunk());
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{p1}));
        EXPECT_EQ("header-value", r.GetOption<CustomHeader>().value_or(""));
        return internal::QueryResumableUploadResponse{
            r.offset() + r.payload_size(), std::nullopt};
      })
      .WillOnce([&](internal::UploadChunkRequest const& r) {
        EXPECT_TRUE(r.last_chunk());
        EXPECT_THAT(r.payload(), ElementsAre(ConstBuffer{}));
        EXPECT_EQ("header-value", r.GetOption<CustomHeader>().value_or(""));
        return internal::QueryResumableUploadResponse{std::nullopt,
                                                      ObjectMetadata()};
      });

  ObjectWriteStreambuf streambuf(
      std::move(mock),
      ResumableUploadRequest().set_option(
          CustomHeader("x-test-custom-header", "header-value")),
      "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      AutoFinalizeConfig::kDisabled);

  EXPECT_EQ(p0.size(), streambuf.sputn(p0.data(), p0.size()));
  EXPECT_EQ(0, streambuf.pubsync());
  EXPECT_EQ(p1.size(), streambuf.sputn(p1.data(), p1.size()));
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

/// @test Verify that hashes are computed and passed in FlushFinal.
TEST(ObjectWriteStreambufTest, FlushFinalWithHashes) {
  auto mock = std::make_unique<testing::MockClient>();
  auto const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const payload = "small test payload";

  EXPECT_CALL(*mock, UploadChunk).WillOnce([&](UploadChunkRequest const& r) {
    EXPECT_EQ(payload.size(), r.payload_size());
    EXPECT_EQ(0, r.offset());
    EXPECT_TRUE(r.last_chunk());
    EXPECT_EQ(r.hash_function_ptr(), nullptr);
    EXPECT_EQ(r.known_object_hashes().crc32c, ComputeCrc32cChecksum(payload));
    EXPECT_EQ(r.known_object_hashes().md5, ComputeMD5Hash(payload));
    return QueryResumableUploadResponse{payload.size(), ObjectMetadata()};
  });

  ResumableUploadRequest request;
  request.set_option(DisableCrc32cChecksum(false));
  request.set_option(DisableMD5Hash(false));
  ObjectWriteStreambuf streambuf(
      std::move(mock), request, "test-only-upload-id",
      /*committed_size=*/0, std::nullopt, /*max_buffer_size=*/quantum,
      CreateHashFunction(Crc32cChecksumValue(), DisableCrc32cChecksum(false),
                         MD5HashValue(), DisableMD5Hash(false)),
      HashValues{}, CreateHashValidator(request), AutoFinalizeConfig::kEnabled);

  streambuf.sputn(payload.data(), payload.size());
  auto response = streambuf.Close();
  EXPECT_STATUS_OK(response);
}

std::unique_ptr<ObjectWriteStreambuf> MakeMetricsStreambuf(
    std::unique_ptr<StorageConnection> mock, UploadMetricsConfig config,
    std::uint64_t committed_size, std::optional<ObjectMetadata> metadata,
    AutoFinalizeConfig auto_finalize) {
  return std::make_unique<ObjectWriteStreambuf>(
      std::move(mock), ResumableUploadRequest(), "upload-id", committed_size,
      std::move(metadata), UploadChunkRequest::kChunkSizeQuantum,
      CreateNullHashFunction(), HashValues{}, CreateNullHashValidator(),
      auto_finalize, std::move(config));
}

std::unique_ptr<ObjectWriteStreambuf> MakeMetricsStreambuf(
    std::unique_ptr<StorageConnection> mock, UploadMetricsConfig config,
    std::uint64_t committed_size) {
  return MakeMetricsStreambuf(std::move(mock), std::move(config),
                              committed_size, std::nullopt,
                              AutoFinalizeConfig::kEnabled);
}

std::unique_ptr<ObjectWriteStreambuf> MakeMetricsStreambuf(
    std::unique_ptr<StorageConnection> mock, UploadMetricsConfig config) {
  return MakeMetricsStreambuf(std::move(mock), std::move(config),
                              /*committed_size=*/0);
}

TEST(ObjectWriteStreambufTest, MetricsMultiChunkUploadRecordsTotalBytesAndCtx) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::uint64_t const initial_committed = 1024;
  auto mock = std::make_unique<testing::MockClient>();
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), initial_committed);
        EXPECT_EQ(r.payload_size(), quantum);
        return QueryResumableUploadResponse{initial_committed + quantum,
                                            std::nullopt};
      })
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), initial_committed + quantum);
        EXPECT_EQ(r.payload_size(), quantum);
        return QueryResumableUploadResponse{initial_committed + 2 * quantum,
                                            std::nullopt};
      })
      .WillOnce([&](UploadChunkRequest const& r) {
        EXPECT_EQ(r.offset(), initial_committed + 2 * quantum);
        EXPECT_EQ(r.payload_size(), 100);
        EXPECT_TRUE(r.last_chunk());
        // Finalization responses often omit committed_size; metrics must still
        // record the exact delta bytes uploaded in this stream.
        return QueryResumableUploadResponse{std::nullopt, ObjectMetadata()};
      });

  RecordedUploadOperation op;
  RecordedUploadPayload payload;
  UploadMetricsConfig config{
      MakeOperationMetrics(op), MakePayloadMetrics(1, payload),
      "Client::WriteObject",
      std::chrono::steady_clock::now() - std::chrono::milliseconds(50)};

  std::unique_ptr<ObjectWriteStreambuf> streambuf;
  {
    opentelemetry::context::Context const ctx =
        opentelemetry::context::RuntimeContext::GetCurrent().SetValue(
            "trace_marker", std::int64_t{77});
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(ctx);
    streambuf = MakeMetricsStreambuf(std::move(mock), std::move(config),
                                     initial_committed);
  }

  std::string const chunk(quantum, 'a');
  std::string const tail(100, 'a');
  streambuf->sputn(chunk.data(), static_cast<std::streamsize>(chunk.size()));
  streambuf->sputn(chunk.data(), static_cast<std::streamsize>(chunk.size()));
  streambuf->sputn(tail.data(), static_cast<std::streamsize>(tail.size()));
  EXPECT_STATUS_OK(streambuf->Close());
  EXPECT_STATUS_OK(streambuf->Close());
  streambuf.reset();

  std::string const ver = std::to_string(google::cloud::version_major()) + "." +
                          std::to_string(google::cloud::version_minor()) + "." +
                          std::to_string(google::cloud::version_patch());
  EXPECT_EQ(op.op_marker, 77);
  EXPECT_EQ(op.dur_marker, 77);
  EXPECT_GE(op.duration_seconds, 0.05);
  EXPECT_THAT(op.op_attrs, UnorderedElementsAre(
                               Pair("gcp.client.version", ver),
                               Pair("gcp.client.artifact", "google-cloud-cpp"),
                               Pair("gcp.client.service", "storage"),
                               Pair("server.address", "storage.googleapis.com"),
                               Pair("rpc.system.name", "http"),
                               Pair("gcp.storage.operation", "WriteObject"),
                               Pair("gcp.client.method", "Client::WriteObject"),
                               Pair("error.type", "OK")));
  EXPECT_THAT(op.dur_attrs,
              UnorderedElementsAre(
                  Pair("gcp.client.version", ver),
                  Pair("gcp.client.artifact", "google-cloud-cpp"),
                  Pair("gcp.client.service", "storage"),
                  Pair("server.address", "storage.googleapis.com"),
                  Pair("rpc.system.name", "http"),
                  Pair("gcp.storage.operation", "WriteObject"),
                  Pair("gcp.client.method", "Client::WriteObject"),
                  Pair("rpc.method", "google.storage.v2.Storage/WriteObject"),
                  Pair("error.type", "OK")));
  EXPECT_EQ(payload.bytes, static_cast<std::uint64_t>(2 * quantum + 100));
  EXPECT_EQ(payload.marker, 77);
  EXPECT_THAT(
      payload.attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ver),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "storage.googleapis.com"),
                           Pair("rpc.system.name", "http"),
                           Pair("gcp.storage.operation", "WriteObject"),
                           Pair("gcp.client.method", "Client::WriteObject")));
}

TEST(ObjectWriteStreambufTest, MetricsEmptySuccessfulUploadRecordsZeroBytes) {
  auto mock = std::make_unique<testing::MockClient>();
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(QueryResumableUploadResponse{std::nullopt, ObjectMetadata()}));

  RecordedUploadOperation op;
  RecordedUploadPayload payload;
  auto const before = std::chrono::steady_clock::now();
  auto streambuf = MakeMetricsStreambuf(
      std::move(mock), UploadMetricsConfig{MakeOperationMetrics(op),
                                           MakePayloadMetrics(1, payload),
                                           "Client::UploadFile", std::nullopt});
  EXPECT_STATUS_OK(streambuf->Close());
  double const max_elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - before)
          .count();
  EXPECT_LE(op.duration_seconds, max_elapsed + 1e-6);
  EXPECT_EQ(op.op_attrs["error.type"], "OK");
  EXPECT_EQ(op.op_attrs["gcp.client.method"], "Client::UploadFile");
  EXPECT_EQ(payload.attrs["gcp.client.method"], "Client::UploadFile");
  EXPECT_EQ(payload.bytes, std::uint64_t{0});
}

TEST(ObjectWriteStreambufTest, MetricsFailedZeroByteUploadOmitsPayloadSize) {
  auto mock = std::make_unique<testing::MockClient>();
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(
          Return(Status(StatusCode::kUnavailable, "rate limited",
                        ErrorInfo("rateLimitExceeded", "storage.googleapis.com",
                                  {{"http_status_code", "429"}}))));

  RecordedUploadOperation op;
  RecordedUploadPayload payload;
  auto streambuf = MakeMetricsStreambuf(
      std::move(mock), UploadMetricsConfig{MakeOperationMetrics(op),
                                           MakePayloadMetrics(0, payload),
                                           "Client::WriteObject"});
  EXPECT_THAT(streambuf->Close(), StatusIs(StatusCode::kUnavailable));
  EXPECT_EQ(op.op_attrs["error.type"], "RESOURCE_EXHAUSTED");
}

TEST(ObjectWriteStreambufTest, MetricsFailedAfterPartialChunkRecordsBytes) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto mock = std::make_unique<testing::MockClient>();
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "reset")));

  RecordedUploadOperation op;
  RecordedUploadPayload payload;
  auto streambuf = MakeMetricsStreambuf(
      std::move(mock),
      UploadMetricsConfig{MakeOperationMetrics(op),
                          MakePayloadMetrics(1, payload), "Client::WriteObject",
                          std::nullopt});
  std::string const data(quantum + 16, 'b');
  streambuf->sputn(data.data(), static_cast<std::streamsize>(data.size()));
  EXPECT_THAT(streambuf->Close(), StatusIs(StatusCode::kUnavailable));
  EXPECT_EQ(op.op_attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(payload.bytes, static_cast<std::uint64_t>(quantum));
}

TEST(ObjectWriteStreambufTest, MetricsFlushRoundChunkErrorRecordsImmediately) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto mock = std::make_unique<testing::MockClient>();
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "chunk failed")));

  RecordedUploadOperation op;
  RecordedUploadPayload payload;
  auto streambuf = MakeMetricsStreambuf(
      std::move(mock),
      UploadMetricsConfig{MakeOperationMetrics(op),
                          MakePayloadMetrics(0, payload), "Client::WriteObject",
                          std::nullopt});
  std::string const data(quantum, 'f');
  streambuf->sputn(data.data(), static_cast<std::streamsize>(data.size()));
  // Recorded immediately during FlushRoundChunk, before Close() or destruction.
  EXPECT_EQ(op.op_attrs["error.type"], "UNAVAILABLE");
  EXPECT_THAT(streambuf->Close(), StatusIs(StatusCode::kUnavailable));
}

TEST(ObjectWriteStreambufTest, MetricsAbandonedStreamRecordsCancelled) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  {
    auto mock = std::make_unique<testing::MockClient>();
    EXPECT_CALL(*mock, UploadChunk)
        .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}));

    RecordedUploadOperation op;
    RecordedUploadPayload payload;
    UploadMetricsConfig config{MakeOperationMetrics(op),
                               MakePayloadMetrics(1, payload),
                               "Client::WriteObject"};
    std::unique_ptr<ObjectWriteStreambuf> streambuf;
    {
      opentelemetry::context::Context const ctx =
          opentelemetry::context::RuntimeContext::GetCurrent().SetValue(
              "trace_marker", std::int64_t{91});
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(ctx);
      streambuf = MakeMetricsStreambuf(std::move(mock), std::move(config),
                                       /*committed_size=*/0, std::nullopt,
                                       AutoFinalizeConfig::kDisabled);
    }
    std::string const data(quantum, 'c');
    streambuf->sputn(data.data(), static_cast<std::streamsize>(data.size()));
    streambuf.reset();

    EXPECT_EQ(op.op_marker, 91);
    EXPECT_EQ(op.op_attrs["error.type"], "CANCELLED");
    EXPECT_EQ(payload.marker, 91);
    EXPECT_EQ(payload.bytes, static_cast<std::uint64_t>(quantum));
  }
  {
    auto mock = std::make_unique<testing::MockClient>();
    RecordedUploadOperation op;
    RecordedUploadPayload payload;
    {
      auto streambuf = MakeMetricsStreambuf(
          std::move(mock),
          UploadMetricsConfig{MakeOperationMetrics(op),
                              MakePayloadMetrics(0, payload),
                              "Client::WriteObject"},
          /*committed_size=*/0, std::nullopt, AutoFinalizeConfig::kDisabled);
    }
    EXPECT_EQ(op.op_attrs["error.type"], "CANCELLED");
  }
}

TEST(ObjectWriteStreambufTest, MetricsKnownSizeImplicitFinalization) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  auto mock = std::make_unique<testing::MockClient>();
  EXPECT_CALL(*mock, UploadChunk)
      .WillOnce(Return(QueryResumableUploadResponse{quantum, std::nullopt}))
      .WillOnce(
          Return(QueryResumableUploadResponse{std::nullopt, ObjectMetadata()}));

  RecordedUploadOperation op;
  RecordedUploadPayload payload;
  auto streambuf = MakeMetricsStreambuf(
      std::move(mock),
      UploadMetricsConfig{MakeOperationMetrics(op),
                          MakePayloadMetrics(1, payload), "Client::WriteObject",
                          std::nullopt});
  std::string const data(quantum, 'd');
  streambuf->sputn(data.data(), static_cast<std::streamsize>(data.size()));
  streambuf->sputn(data.data(), static_cast<std::streamsize>(data.size()));
  EXPECT_EQ(op.op_attrs["error.type"], "OK");
  EXPECT_EQ(payload.bytes, static_cast<std::uint64_t>(2 * quantum));
  EXPECT_STATUS_OK(streambuf->Close());
}

TEST(ObjectWriteStreambufTest, MetricsCommittedSizeMismatchRecordsAborted) {
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  struct MismatchCase {
    char const* name;
    std::uint64_t initial_committed;
    bool flush_prior_chunk;
    std::uint64_t reported_committed;
    int expected_payload_calls;
    std::uint64_t expected_bytes;
  };
  MismatchCase const cases[] = {
      // Partial advance after a prior chunk verifies delta accumulation.
      {"partial_advance", 4096, true, 4096 + quantum + 1024, 1, quantum + 1024},
      // Jumped ahead: delta is clamped to the chunk size and added to prior.
      {"jumped_ahead", 0, true, quantum * 3, 1, quantum * 2},
      // Decreased committed_size preserves prior-chunk bytes without underflow.
      {"decreased_with_prior_chunk", 4096, true, 1024, 1, quantum},
      // Decreased committed_size with 0 prior bytes omits payload.
      {"decreased_zero_bytes", 4096, false, 1024, 0, 0},
  };
  for (MismatchCase const& tc : cases) {
    SCOPED_TRACE(tc.name);
    auto mock = std::make_unique<testing::MockClient>();
    if (tc.flush_prior_chunk) {
      EXPECT_CALL(*mock, UploadChunk)
          .WillOnce(Return(QueryResumableUploadResponse{
              tc.initial_committed + quantum, std::nullopt}))
          .WillOnce(Return(QueryResumableUploadResponse{tc.reported_committed,
                                                        std::nullopt}));
    } else {
      EXPECT_CALL(*mock, UploadChunk)
          .WillOnce(Return(QueryResumableUploadResponse{tc.reported_committed,
                                                        std::nullopt}));
    }

    RecordedUploadOperation op;
    RecordedUploadPayload payload;
    auto streambuf = MakeMetricsStreambuf(
        std::move(mock),
        UploadMetricsConfig{
            MakeOperationMetrics(op),
            MakePayloadMetrics(tc.expected_payload_calls, payload),
            "Client::WriteObject", std::nullopt},
        tc.initial_committed);
    std::string const data(quantum, 'e');
    if (tc.flush_prior_chunk) {
      streambuf->sputn(data.data(), static_cast<std::streamsize>(data.size()));
    }
    streambuf->sputn(data.data(), static_cast<std::streamsize>(data.size()));
    EXPECT_EQ(op.op_attrs["error.type"], "ABORTED");
    if (tc.expected_payload_calls > 0) {
      EXPECT_EQ(payload.bytes, tc.expected_bytes);
    }
  }
}

TEST(ObjectWriteStreambufTest, MetricsAlreadyFinalizedResumedUploadRecordsOk) {
  // Closing an already-finalized stream records OK immediately.
  {
    auto mock = std::make_unique<testing::MockClient>();
    RecordedUploadOperation op;
    RecordedUploadPayload payload;
    auto streambuf =
        MakeMetricsStreambuf(std::move(mock),
                             UploadMetricsConfig{MakeOperationMetrics(op),
                                                 MakePayloadMetrics(1, payload),
                                                 "Client::WriteObject"},
                             /*committed_size=*/4096, ObjectMetadata{},
                             AutoFinalizeConfig::kDisabled);
    EXPECT_STATUS_OK(streambuf->Close());
    EXPECT_EQ(op.op_attrs["error.type"], "OK");
    EXPECT_EQ(payload.bytes, std::uint64_t{0});
  }
  // Destroying an already-finalized stream without Close() also records OK
  // rather than CANCELLED.
  {
    auto mock = std::make_unique<testing::MockClient>();
    RecordedUploadOperation op;
    RecordedUploadPayload payload;
    {
      auto streambuf = MakeMetricsStreambuf(
          std::move(mock),
          UploadMetricsConfig{MakeOperationMetrics(op),
                              MakePayloadMetrics(1, payload),
                              "Client::WriteObject"},
          /*committed_size=*/4096, ObjectMetadata{},
          AutoFinalizeConfig::kDisabled);
    }
    EXPECT_EQ(op.op_attrs["error.type"], "OK");
    EXPECT_EQ(payload.bytes, std::uint64_t{0});
  }
}

TEST(ObjectWriteStreambufTest, MetricsHandlesPartialNullRecorders) {
  {
    auto mock = std::make_unique<testing::MockClient>();
    EXPECT_CALL(*mock, UploadChunk)
        .WillOnce(Return(
            QueryResumableUploadResponse{std::nullopt, ObjectMetadata()}));
    RecordedUploadOperation op;
    auto streambuf = MakeMetricsStreambuf(
        std::move(mock), UploadMetricsConfig{MakeOperationMetrics(op), nullptr,
                                             "Client::WriteObject"});
    EXPECT_STATUS_OK(streambuf->Close());
    EXPECT_EQ(op.op_attrs["error.type"], "OK");
  }
  {
    auto mock = std::make_unique<testing::MockClient>();
    EXPECT_CALL(*mock, UploadChunk)
        .WillOnce(Return(
            QueryResumableUploadResponse{std::nullopt, ObjectMetadata()}));
    RecordedUploadPayload payload;
    auto streambuf = MakeMetricsStreambuf(
        std::move(mock),
        UploadMetricsConfig{nullptr, MakePayloadMetrics(1, payload),
                            "Client::WriteObject"});
    EXPECT_STATUS_OK(streambuf->Close());
    EXPECT_EQ(payload.bytes, std::uint64_t{0});
  }
}

TEST(ObjectWriteStreambufTest, MetricsObjectWriteStreamAutoFinalizeAndSuspend) {
  // AutoFinalizeEnabled records OK on stream destruction via AutoFlushFinal.
  {
    auto mock = std::make_unique<testing::MockClient>();
    EXPECT_CALL(*mock, UploadChunk)
        .WillOnce(Return(
            QueryResumableUploadResponse{std::nullopt, ObjectMetadata()}));
    RecordedUploadOperation op;
    RecordedUploadPayload payload;
    {
      ObjectWriteStream stream(MakeMetricsStreambuf(
          std::move(mock),
          UploadMetricsConfig{MakeOperationMetrics(op),
                              MakePayloadMetrics(1, payload),
                              "Client::WriteObject", std::nullopt}));
      stream << "hello";
    }
    EXPECT_EQ(op.op_attrs["error.type"], "OK");
    EXPECT_EQ(payload.bytes, std::uint64_t{5});
  }
  // Suspend() destroys the open stream without finalizing -> CANCELLED.
  {
    auto mock = std::make_unique<testing::MockClient>();
    RecordedUploadOperation op;
    RecordedUploadPayload payload;
    {
      ObjectWriteStream stream(MakeMetricsStreambuf(
          std::move(mock),
          UploadMetricsConfig{MakeOperationMetrics(op),
                              MakePayloadMetrics(0, payload),
                              "Client::WriteObject", std::nullopt}));
      std::move(stream).Suspend();
    }
    EXPECT_EQ(op.op_attrs["error.type"], "CANCELLED");
  }
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

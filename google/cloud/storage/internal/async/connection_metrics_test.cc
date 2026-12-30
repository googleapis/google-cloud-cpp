// Copyright 2026 Google LLC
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

#include "google/cloud/storage/internal/async/connection_metrics.h"
#include "google/cloud/mocks/mock_async_streaming_read_write_rpc.h"
#include "google/cloud/storage/async/bucket_name.h"
#include "google/cloud/storage/async/client.h"
#include "google/cloud/storage/async/connection.h"
#include "google/cloud/storage/async/object_descriptor_connection.h"
#include "google/cloud/storage/async/object_responses.h"
#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/async/rewriter.h"
#include "google/cloud/storage/async/rewriter_connection.h"
#include "google/cloud/storage/async/token.h"
#include "google/cloud/storage/async/write_payload.h"
#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/internal/async/writer_connection_impl.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/metrics_connection.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/mocks/mock_async_connection.h"
#include "google/cloud/storage/mocks/mock_async_object_descriptor_connection.h"
#include "google/cloud/storage/mocks/mock_async_reader_connection.h"
#include "google/cloud/storage/mocks/mock_async_rewriter_connection.h"
#include "google/cloud/storage/mocks/mock_async_writer_connection.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/common_options.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/rpc_metadata.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/storage/v2/storage.pb.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::storage_mocks::MockAsyncConnection;
using ::google::cloud::storage_mocks::MockAsyncObjectDescriptorConnection;
using ::google::cloud::storage_mocks::MockAsyncReaderConnection;
using ::google::cloud::storage_mocks::MockAsyncRewriterConnection;
using ::google::cloud::storage_mocks::MockAsyncWriterConnection;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::ByMove;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Ge;
using ::testing::Pair;
using ::testing::Return;

using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;
using HistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;
using UInt64HistPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Histogram<std::uint64_t>>;

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

struct RecordedOp {
  std::map<std::string, std::string> op_attrs;
  std::map<std::string, std::string> dur_attrs;
  std::int64_t op_ctx_marker = 0;
  std::int64_t dur_ctx_marker = 0;
};

struct RecordedPayload {
  std::uint64_t bytes = 0;
  std::map<std::string, std::string> attrs;
  std::int64_t ctx_marker = 0;
};

struct MetricsHarness {
  std::shared_ptr<OperationMetrics> metrics;
  std::shared_ptr<PayloadMetrics> payload_metrics;
  std::vector<RecordedOp> ops;
  std::vector<RecordedPayload> req_payloads;
  std::vector<RecordedPayload> response_payloads;
};

std::unique_ptr<MetricsHarness> MakeHarness() {
  auto harness = std::make_unique<MetricsHarness>();
  MetricsHarness* h = harness.get();

  auto ops_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([h](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        h->ops.push_back(
            {ExtractStringMetricAttrs(kv), {}, ExtractMarker(ctx), 0});
      });

  auto dur_hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*dur_hist, Record(Ge(0.0), _, _))
      .WillRepeatedly([h](double,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        ASSERT_FALSE(h->ops.empty());
        h->ops.back().dur_attrs = ExtractStringMetricAttrs(kv);
        h->ops.back().dur_ctx_marker = ExtractMarker(ctx);
      });

  auto req_body_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*req_body_hist, Record(_, _, _))
      .WillRepeatedly([h](std::uint64_t bytes,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        h->req_payloads.push_back(
            {bytes, ExtractStringMetricAttrs(kv), ExtractMarker(ctx)});
      });

  auto resp_body_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*resp_body_hist, Record(_, _, _))
      .WillRepeatedly([h](std::uint64_t bytes,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        h->response_payloads.push_back(
            {bytes, ExtractStringMetricAttrs(kv), ExtractMarker(ctx)});
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter(Eq("gcp.storage.client.operations"),
                                          _, Eq("{operation}")))
      .WillOnce(Return(ByMove(CounterPtr(ops_counter.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram(Eq("gcp.client.request.duration"),
                                            _, Eq("s")))
      .WillOnce(Return(ByMove(HistPtr(dur_hist.release()))));
  EXPECT_CALL(*meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.request.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(UInt64HistPtr(req_body_hist.release()))));
  EXPECT_CALL(*meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.response.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(UInt64HistPtr(resp_body_hist.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));

  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      provider_ptr(provider);
  harness->metrics = std::make_shared<OperationMetrics>(
      provider_ptr, "storage.googleapis.com", "grpc");
  harness->payload_metrics = std::make_shared<PayloadMetrics>(
      provider_ptr, "storage.googleapis.com", "grpc");
  return harness;
}

auto ReturnWriter(std::unique_ptr<storage::AsyncWriterConnection> writer) {
  return Return(ByMove(make_ready_future(make_status_or(std::move(writer)))));
}

TEST(AsyncMetricsConnectionTest, RecordsUnaryAsyncOperationsAndContext) {
  struct TestOption {
    using Type = int;
  };
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  promise<StatusOr<google::storage::v2::Bucket>> get_bucket_promise;
  EXPECT_CALL(*mock, options).WillOnce(Return(Options{}.set<TestOption>(9)));
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce(Return(ByMove(get_bucket_promise.get_future())));
  EXPECT_CALL(*mock, InsertObject)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(google::storage::v2::Object{})))));
  EXPECT_CALL(*mock, ReadObjectRange)
      .WillOnce(Return(ByMove(make_ready_future(StatusOr<storage::ReadPayload>(
          Status(StatusCode::kNotFound, "missing"))))));
  EXPECT_CALL(*mock, ComposeObject)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(google::storage::v2::Object{})))));
  EXPECT_CALL(*mock, DeleteObject)
      .WillOnce(Return(ByMove(make_ready_future(Status{}))))
      .WillOnce(Return(ByMove(
          make_ready_future(Status(StatusCode::kPermissionDenied, "denied")))));

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, harness->metrics);
  EXPECT_EQ(conn->options().get<TestOption>(), 9);

  // Start GetBucket with active context, detach, then resolve promise later.
  future<StatusOr<google::storage::v2::Bucket>> bucket_future;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{42}));
    bucket_future = conn->GetBucket({});
  }
  EXPECT_TRUE(harness->ops.empty());
  get_bucket_promise.set_value(google::storage::v2::Bucket{});
  ASSERT_STATUS_OK(bucket_future.get());

  ASSERT_STATUS_OK(conn->InsertObject({}).get());
  EXPECT_THAT(conn->ReadObjectRange({}).get(), StatusIs(StatusCode::kNotFound));
  ASSERT_STATUS_OK(conn->ComposeObject({}).get());
  ASSERT_STATUS_OK(conn->DeleteObject({}).get());
  EXPECT_THAT(conn->DeleteObject({}).get(),
              StatusIs(StatusCode::kPermissionDenied));

  ASSERT_EQ(harness->ops.size(), 6U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "GetBucket");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::GetBucket");
  EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/GetBucket");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 42);
  EXPECT_EQ(harness->ops[0].dur_ctx_marker, 42);

  EXPECT_EQ(harness->ops[1].op_attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(harness->ops[1].op_attrs["gcp.client.method"],
            "AsyncClient::InsertObject");
  EXPECT_EQ(harness->ops[1].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/WriteObject");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");

  EXPECT_EQ(harness->ops[2].op_attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(harness->ops[2].op_attrs["gcp.client.method"],
            "AsyncClient::ReadObjectRange");
  EXPECT_EQ(harness->ops[2].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/ReadObject");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "NOT_FOUND");

  EXPECT_EQ(harness->ops[3].op_attrs["gcp.storage.operation"], "ComposeObject");
  EXPECT_EQ(harness->ops[3].op_attrs["gcp.client.method"],
            "AsyncClient::ComposeObject");
  EXPECT_EQ(harness->ops[3].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/ComposeObject");
  EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "OK");

  EXPECT_EQ(harness->ops[4].op_attrs["gcp.storage.operation"], "DeleteObject");
  EXPECT_EQ(harness->ops[4].op_attrs["gcp.client.method"],
            "AsyncClient::DeleteObject");
  EXPECT_EQ(harness->ops[4].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/DeleteObject");
  EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "OK");

  EXPECT_EQ(harness->ops[5].op_attrs["gcp.storage.operation"], "DeleteObject");
  EXPECT_EQ(harness->ops[5].op_attrs["error.type"], "PERMISSION_DENIED");
}

TEST(AsyncMetricsConnectionTest,
     StartAndResumeAppendableUploadsForwardParamsAndRecordMetrics) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  // 1. StartAppendableObjectUpload: forwards request + options, captures call
  // context even when the open resolves asynchronously after token detach,
  // wraps open appendable Object in PersistedState(), and counts Write + Flush
  // + Close delta bytes.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    promise<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
        open_promise;
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(
            [&](storage::AsyncConnection::AppendableUploadParams const& p) {
              EXPECT_EQ(p.request.write_object_spec().resource().name(),
                        "start-obj");
              EXPECT_EQ(p.options.get<UserProjectOption>(), "start-proj");
              return open_promise.get_future();
            });

    google::storage::v2::BidiWriteObjectRequest req;
    req.mutable_write_object_spec()->mutable_resource()->set_name("start-obj");
    future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker",
                                              std::int64_t{71}));
      pending = conn->StartAppendableObjectUpload(
          {std::move(req), Options{}.set<UserProjectOption>("start-proj")});
    }

    auto start_writer = std::make_unique<MockAsyncWriterConnection>();
    google::storage::v2::Object open_obj;
    open_obj.set_name("start-obj");
    open_obj.set_size(0);
    EXPECT_CALL(*start_writer, PersistedState).WillRepeatedly(Return(open_obj));
    EXPECT_CALL(*start_writer, Write)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*start_writer, Flush)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*start_writer, Close)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    open_promise.set_value(std::unique_ptr<storage::AsyncWriterConnection>(
        std::move(start_writer)));

    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        pending.get();
    ASSERT_STATUS_OK(writer);
    EXPECT_TRUE(std::holds_alternative<google::storage::v2::Object>(
        (*writer)->PersistedState()));
    EXPECT_TRUE(harness->ops.empty());
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("abc")).get());
    ASSERT_STATUS_OK((*writer)->Flush(storage::WritePayload("de")).get());
    ASSERT_STATUS_OK((*writer)->Close(storage::WritePayload("f")).get());

    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "WriteObject");
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
              "AsyncClient::StartAppendableObjectUpload");
    EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
              "google.storage.v2.Storage/BidiWriteObject");
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    EXPECT_EQ(harness->ops[0].op_ctx_marker, 71);
    EXPECT_EQ(harness->ops[0].dur_ctx_marker, 71);
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 6U);
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.storage.operation"],
              "WriteObject");
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
              "AsyncClient::StartAppendableObjectUpload");
    EXPECT_EQ(harness->req_payloads[0].ctx_marker, 71);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // 2. ResumeAppendableObjectUpload: forwards request + options, wraps open
  // appendable object with prior size 100, and counts only delta bytes.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto resume_writer = std::make_unique<MockAsyncWriterConnection>();
    google::storage::v2::Object resumed_obj;
    resumed_obj.set_name("resume-obj");
    resumed_obj.set_size(100);
    EXPECT_CALL(*resume_writer, PersistedState)
        .WillRepeatedly(Return(resumed_obj));
    EXPECT_CALL(*resume_writer, Write)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*resume_writer, Finalize)
        .WillOnce(Return(ByMove(
            make_ready_future(make_status_or(google::storage::v2::Object{})))));
    EXPECT_CALL(*mock, ResumeAppendableObjectUpload)
        .WillOnce([w = std::move(resume_writer)](
                      storage::AsyncConnection::AppendableUploadParams const&
                          p) mutable {
          EXPECT_EQ(p.request.append_object_spec().object(), "resume-obj");
          EXPECT_EQ(p.options.get<UserProjectOption>(), "resume-proj");
          return make_ready_future(make_status_or(
              std::unique_ptr<storage::AsyncWriterConnection>(std::move(w))));
        });

    google::storage::v2::BidiWriteObjectRequest req;
    req.mutable_append_object_spec()->set_object("resume-obj");
    future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker",
                                              std::int64_t{72}));
      pending = conn->ResumeAppendableObjectUpload(
          {std::move(req), Options{}.set<UserProjectOption>("resume-proj")});
    }
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        pending.get();
    ASSERT_STATUS_OK(writer);
    EXPECT_TRUE(harness->ops.empty());
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("xy")).get());
    ASSERT_STATUS_OK((*writer)->Finalize(storage::WritePayload("z")).get());

    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "WriteObject");
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
              "AsyncClient::ResumeAppendableObjectUpload");
    EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
              "google.storage.v2.Storage/BidiWriteObject");
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    EXPECT_EQ(harness->ops[0].op_ctx_marker, 72);
    EXPECT_EQ(harness->ops[0].dur_ctx_marker, 72);
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 3U);
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
              "AsyncClient::ResumeAppendableObjectUpload");
    EXPECT_EQ(harness->req_payloads[0].ctx_marker, 72);
    EXPECT_TRUE(harness->response_payloads.empty());
  }
}

TEST(AsyncMetricsConnectionTest,
     AppendableUploadsCountOpeningPayloadAndHandleFinalizedOpens) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();

  // 1. Opening payload in `checksummed_data` followed by empty `Close()`
  // records the opening bytes.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto open_writer = std::make_unique<MockAsyncWriterConnection>();
    google::storage::v2::Object open_obj;
    open_obj.set_name("with-open-data");
    EXPECT_CALL(*open_writer, PersistedState).WillRepeatedly(Return(open_obj));
    EXPECT_CALL(*open_writer, Close)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(open_writer)));

    google::storage::v2::BidiWriteObjectRequest req;
    SetMutableContent(*req.mutable_checksummed_data(), ContentType("hello"));
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartAppendableObjectUpload({std::move(req), {}}).get();
    ASSERT_STATUS_OK(writer);
    EXPECT_TRUE(harness->ops.empty());
    ASSERT_STATUS_OK((*writer)->Close({}).get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 5U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // 2. Open with `finish_write = true` records OK + opening payload and returns
  // the underlying writer unwrapped so dropping it does not record CANCELLED.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto finalized_writer = std::make_unique<MockAsyncWriterConnection>();
    MockAsyncWriterConnection* raw_ptr = finalized_writer.get();
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(finalized_writer)));

    google::storage::v2::BidiWriteObjectRequest req;
    SetMutableContent(*req.mutable_checksummed_data(), ContentType("done!"));
    req.set_finish_write(true);
    {
      StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
          conn->StartAppendableObjectUpload({std::move(req), {}}).get();
      ASSERT_STATUS_OK(writer);
      EXPECT_EQ(writer->get(), raw_ptr);
    }
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 5U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // 2b. `StartAppendableObjectUpload` whose `PersistedState()` already has
  // `finalize_time` records OK + opening payload and returns unwrapped.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto finalized_writer = std::make_unique<MockAsyncWriterConnection>();
    MockAsyncWriterConnection* raw_ptr = finalized_writer.get();
    google::storage::v2::Object finalized_obj;
    finalized_obj.set_name("started-finalized");
    finalized_obj.mutable_finalize_time()->set_seconds(123456);
    EXPECT_CALL(*finalized_writer, PersistedState)
        .WillRepeatedly(Return(finalized_obj));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(finalized_writer)));

    google::storage::v2::BidiWriteObjectRequest req;
    SetMutableContent(*req.mutable_checksummed_data(), ContentType("fin"));
    {
      StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
          conn->StartAppendableObjectUpload({std::move(req), {}}).get();
      ASSERT_STATUS_OK(writer);
      EXPECT_EQ(writer->get(), raw_ptr);
    }
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 3U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // 3. Resuming an already-finalized appendable object (`has_finalize_time()`)
  // records OK + 0 bytes and returns the underlying writer unwrapped.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto finalized_writer = std::make_unique<MockAsyncWriterConnection>();
    MockAsyncWriterConnection* raw_ptr = finalized_writer.get();
    google::storage::v2::Object finalized_obj;
    finalized_obj.set_name("already-finalized");
    finalized_obj.mutable_finalize_time()->set_seconds(123456);
    EXPECT_CALL(*finalized_writer, PersistedState)
        .WillRepeatedly(Return(finalized_obj));
    EXPECT_CALL(*mock, ResumeAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(finalized_writer)));

    {
      StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
          conn->ResumeAppendableObjectUpload({}).get();
      ASSERT_STATUS_OK(writer);
      EXPECT_EQ(writer->get(), raw_ptr);
    }
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 0U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // 4. `ResumeAppendableObjectUpload` with opening `checksummed_data` records
  // opening bytes on `Close()` and on `finish_write = true` (unwrapped).
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto open_writer = std::make_unique<MockAsyncWriterConnection>();
    google::storage::v2::Object open_obj;
    open_obj.set_name("resumed-with-open-data");
    EXPECT_CALL(*open_writer, PersistedState).WillRepeatedly(Return(open_obj));
    EXPECT_CALL(*open_writer, Close)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*mock, ResumeAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(open_writer)));

    google::storage::v2::BidiWriteObjectRequest req;
    SetMutableContent(*req.mutable_checksummed_data(), ContentType("abcde"));
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->ResumeAppendableObjectUpload({std::move(req), {}}).get();
    ASSERT_STATUS_OK(writer);
    EXPECT_TRUE(harness->ops.empty());
    ASSERT_STATUS_OK((*writer)->Close({}).get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
              "AsyncClient::ResumeAppendableObjectUpload");
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 5U);
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
              "AsyncClient::ResumeAppendableObjectUpload");
    harness->ops.clear();
    harness->req_payloads.clear();
  }
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto finalized_writer = std::make_unique<MockAsyncWriterConnection>();
    MockAsyncWriterConnection* raw_ptr = finalized_writer.get();
    EXPECT_CALL(*mock, ResumeAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(finalized_writer)));

    google::storage::v2::BidiWriteObjectRequest finish_req;
    SetMutableContent(*finish_req.mutable_checksummed_data(),
                      ContentType("xyz!"));
    finish_req.set_finish_write(true);
    {
      StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> fin_writer =
          conn->ResumeAppendableObjectUpload({std::move(finish_req), {}}).get();
      ASSERT_STATUS_OK(fin_writer);
      EXPECT_EQ(fin_writer->get(), raw_ptr);
    }
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
              "AsyncClient::ResumeAppendableObjectUpload");
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 4U);
  }
}

TEST(AsyncMetricsConnectionTest,
     AppendableUploadsDeferPayloadUntilInFlightFlushesSettle) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  google::storage::v2::Object open_obj;
  open_obj.set_name("shared-ack-obj");

  // Two nonempty flushes share one server acknowledgement; the first callback
  // completes Close() inline before the second flush continuation runs.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto raw_writer = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*raw_writer, PersistedState).WillRepeatedly(Return(open_obj));
    promise<Status> flush1_promise;
    promise<Status> flush2_promise;
    EXPECT_CALL(*raw_writer, Flush)
        .WillOnce(Return(ByMove(flush1_promise.get_future())))
        .WillOnce(Return(ByMove(flush2_promise.get_future())));
    EXPECT_CALL(*raw_writer, Close)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(raw_writer)));

    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartAppendableObjectUpload({}).get();
    ASSERT_STATUS_OK(writer);

    future<Status> f1 = (*writer)->Flush(storage::WritePayload("abc"));
    future<Status> f2 = (*writer)->Flush(storage::WritePayload("defg"));
    future<Status> close_chained = f1.then([&writer](future<Status> f) {
      EXPECT_STATUS_OK(f.get());
      return (*writer)->Close(storage::WritePayload("h"));
    });

    flush1_promise.set_value(Status{});
    ASSERT_STATUS_OK(close_chained.get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    // Payload recording waits for the second in-flight flush to settle.
    EXPECT_TRUE(harness->req_payloads.empty());

    flush2_promise.set_value(Status{});
    ASSERT_STATUS_OK(f2.get());
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 8U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // Finalize() completes while both Write() and Flush() are still pending:
  // payload stays withheld after the first settles and records one combined
  // size after the second settles.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto raw_writer = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*raw_writer, PersistedState).WillRepeatedly(Return(open_obj));
    promise<Status> write_promise;
    promise<Status> flush_promise;
    EXPECT_CALL(*raw_writer, Write)
        .WillOnce(Return(ByMove(write_promise.get_future())));
    EXPECT_CALL(*raw_writer, Flush)
        .WillOnce(Return(ByMove(flush_promise.get_future())));
    google::storage::v2::Object finalized_obj;
    finalized_obj.set_name("finalized-obj");
    EXPECT_CALL(*raw_writer, Finalize)
        .WillOnce(Return(ByMove(
            make_ready_future(make_status_or(std::move(finalized_obj))))));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(raw_writer)));

    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartAppendableObjectUpload({}).get();
    ASSERT_STATUS_OK(writer);

    future<Status> pending_write =
        (*writer)->Write(storage::WritePayload("ab"));
    future<Status> pending_flush =
        (*writer)->Flush(storage::WritePayload("cde"));
    ASSERT_STATUS_OK((*writer)->Finalize(storage::WritePayload("fghi")).get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    EXPECT_TRUE(harness->req_payloads.empty());

    write_promise.set_value(Status{});
    ASSERT_STATUS_OK(pending_write.get());
    EXPECT_TRUE(harness->req_payloads.empty());

    flush_promise.set_value(Status{});
    ASSERT_STATUS_OK(pending_flush.get());
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 9U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // Write() and Flush() started while Close() is already in flight do not
  // acquire an in-flight write token and do not add post-terminal bytes.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto post_term_writer = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*post_term_writer, PersistedState)
        .WillRepeatedly(Return(open_obj));
    promise<Status> close_promise;
    EXPECT_CALL(*post_term_writer, Close)
        .WillOnce(Return(ByMove(close_promise.get_future())));
    EXPECT_CALL(*post_term_writer, Write)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*post_term_writer, Flush)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(post_term_writer)));

    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> term_writer =
        conn->StartAppendableObjectUpload({}).get();
    ASSERT_STATUS_OK(term_writer);

    future<Status> close_future =
        (*term_writer)->Close(storage::WritePayload("ab"));
    ASSERT_STATUS_OK((*term_writer)->Write(storage::WritePayload("ccc")).get());
    ASSERT_STATUS_OK(
        (*term_writer)->Flush(storage::WritePayload("dddd")).get());
    EXPECT_TRUE(harness->ops.empty());
    EXPECT_TRUE(harness->req_payloads.empty());

    close_promise.set_value(Status{});
    ASSERT_STATUS_OK(close_future.get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 2U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // A pre-Close() Write() failing while Close() is pending does not latch the
  // operation error over the in-flight Close().
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto race_writer = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*race_writer, PersistedState).WillRepeatedly(Return(open_obj));
    promise<Status> write_promise;
    promise<Status> close_promise;
    EXPECT_CALL(*race_writer, Write)
        .WillOnce(Return(ByMove(write_promise.get_future())));
    EXPECT_CALL(*race_writer, Close)
        .WillOnce(Return(ByMove(close_promise.get_future())));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(race_writer)));

    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartAppendableObjectUpload({}).get();
    ASSERT_STATUS_OK(writer);

    future<Status> write_future =
        (*writer)->Write(storage::WritePayload("abc"));
    future<Status> close_future = (*writer)->Close(storage::WritePayload("de"));

    write_promise.set_value(Status(StatusCode::kUnavailable, "write failed"));
    EXPECT_THAT(write_future.get(), StatusIs(StatusCode::kUnavailable));
    EXPECT_TRUE(harness->ops.empty());
    EXPECT_TRUE(harness->req_payloads.empty());

    close_promise.set_value(Status{});
    ASSERT_STATUS_OK(close_future.get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 2U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // A failing Close() with a pending Flush() records the failure and prior
  // bytes immediately rather than waiting for the pending Flush() to settle.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto fail_close_writer = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*fail_close_writer, PersistedState)
        .WillRepeatedly(Return(open_obj));
    promise<Status> flush_promise;
    EXPECT_CALL(*fail_close_writer, Write)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*fail_close_writer, Flush)
        .WillOnce(Return(ByMove(flush_promise.get_future())));
    EXPECT_CALL(*fail_close_writer, Close)
        .WillOnce(Return(ByMove(
            make_ready_future(Status(StatusCode::kInternal, "close failed")))));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(fail_close_writer)));

    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartAppendableObjectUpload({}).get();
    ASSERT_STATUS_OK(writer);
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("ab")).get());
    future<Status> pending_flush =
        (*writer)->Flush(storage::WritePayload("cdef"));
    EXPECT_THAT((*writer)->Close(storage::WritePayload("g")).get(),
                StatusIs(StatusCode::kInternal));

    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "INTERNAL");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 2U);

    // Late resolution of the pending Flush() does not emit a second payload.
    flush_promise.set_value(Status{});
    ASSERT_STATUS_OK(pending_flush.get());
    EXPECT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }
}

TEST(AsyncMetricsConnectionTest,
     AppendableUploadsHandleErrorsAbandonmentAndPayloadOnlyMode) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  google::storage::v2::Object open_obj;
  open_obj.set_name("open-obj");

  // 1. Open failures record errors and omit request.body.size even when the
  // opening request carries `checksummed_data`.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(Return(ByMove(make_ready_future(
            StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
                Status(StatusCode::kFailedPrecondition, "exists"))))));
    EXPECT_CALL(*mock, ResumeAppendableObjectUpload)
        .WillOnce(Return(ByMove(make_ready_future(
            StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
                Status(StatusCode::kNotFound, "missing"))))));
    google::storage::v2::BidiWriteObjectRequest start_req;
    SetMutableContent(*start_req.mutable_checksummed_data(),
                      ContentType("dropped"));
    EXPECT_THAT(
        conn->StartAppendableObjectUpload({std::move(start_req), {}}).get(),
        StatusIs(StatusCode::kFailedPrecondition));
    EXPECT_THAT(conn->ResumeAppendableObjectUpload({}).get(),
                StatusIs(StatusCode::kNotFound));
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
              "AsyncClient::StartAppendableObjectUpload");
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "FAILED_PRECONDITION");
    EXPECT_EQ(harness->ops[1].op_attrs["gcp.client.method"],
              "AsyncClient::ResumeAppendableObjectUpload");
    EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "NOT_FOUND");
    EXPECT_TRUE(harness->req_payloads.empty());
    harness->ops.clear();
  }

  // 2. Null writer records OK + opening payload bytes.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(nullptr));
    google::storage::v2::BidiWriteObjectRequest req;
    SetMutableContent(*req.mutable_checksummed_data(), ContentType("init"));
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> null_writer =
        conn->StartAppendableObjectUpload({std::move(req), {}}).get();
    ASSERT_STATUS_OK(null_writer);
    EXPECT_EQ(*null_writer, nullptr);
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 4U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // 3. Abandoned open writers record CANCELLED (+ partial bytes only).
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
        mock, harness->metrics, harness->payload_metrics);
    auto partial_writer = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*partial_writer, PersistedState)
        .WillRepeatedly(Return(open_obj));
    EXPECT_CALL(*partial_writer, Write)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(partial_writer)));
    auto empty_abandoned = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*empty_abandoned, PersistedState)
        .WillRepeatedly(Return(open_obj));
    EXPECT_CALL(*mock, ResumeAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(empty_abandoned)));
    {
      StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
          conn->StartAppendableObjectUpload({}).get();
      ASSERT_STATUS_OK(writer);
      ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("1234")).get());
    }
    {
      StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
          conn->ResumeAppendableObjectUpload({}).get();
      ASSERT_STATUS_OK(writer);
    }
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
    EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "CANCELLED");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 4U);
    harness->ops.clear();
    harness->req_payloads.clear();
  }

  // 4. Payload-only mode records request.body.size without operation metrics.
  {
    auto mock = std::make_shared<MockAsyncConnection>();
    auto payload_only_writer = std::make_unique<MockAsyncWriterConnection>();
    EXPECT_CALL(*payload_only_writer, PersistedState)
        .WillRepeatedly(Return(open_obj));
    EXPECT_CALL(*payload_only_writer, Close)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*mock, StartAppendableObjectUpload)
        .WillOnce(ReturnWriter(std::move(payload_only_writer)));
    std::shared_ptr<storage::AsyncConnection> payload_only_conn =
        MakeMetricsAsyncConnection(mock, nullptr, harness->payload_metrics);
    {
      StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
          payload_only_conn->StartAppendableObjectUpload({}).get();
      ASSERT_STATUS_OK(writer);
      ASSERT_STATUS_OK((*writer)->Close(storage::WritePayload("hi")).get());
    }
    EXPECT_TRUE(harness->ops.empty());
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 2U);
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
              "AsyncClient::StartAppendableObjectUpload");
  }
}

TEST(AsyncMetricsConnectionTest, RewriteObjectRecordsSingleOperationPerHandle) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  auto resume_rewriter = std::make_shared<MockAsyncRewriterConnection>();
  promise<StatusOr<google::storage::v2::RewriteResponse>> iter1_promise;
  EXPECT_CALL(*resume_rewriter, Iterate)
      .WillOnce(Return(ByMove(iter1_promise.get_future())))
      .WillOnce([] {
        google::storage::v2::RewriteResponse done;
        done.mutable_resource()->set_name("dst-obj");
        return make_ready_future(make_status_or(std::move(done)));
      });

  auto failing_rewriter = std::make_shared<MockAsyncRewriterConnection>();
  EXPECT_CALL(*failing_rewriter, Iterate)
      .WillOnce([] {
        google::storage::v2::RewriteResponse partial;
        partial.set_rewrite_token("tok-fail");
        return make_ready_future(make_status_or(std::move(partial)));
      })
      .WillOnce([] {
        return make_ready_future(StatusOr<google::storage::v2::RewriteResponse>(
            Status(StatusCode::kPermissionDenied, "denied")));
      });

  auto abandoned_rewriter = std::make_shared<MockAsyncRewriterConnection>();
  EXPECT_CALL(*abandoned_rewriter, Iterate).WillOnce([] {
    google::storage::v2::RewriteResponse partial;
    partial.set_rewrite_token("tok-abandoned");
    return make_ready_future(make_status_or(std::move(partial)));
  });

  auto dropped_rewriter = std::make_shared<MockAsyncRewriterConnection>();
  promise<StatusOr<google::storage::v2::RewriteResponse>> dropped_promise;
  EXPECT_CALL(*dropped_rewriter, Iterate)
      .WillOnce(Return(ByMove(dropped_promise.get_future())));

  auto unused_rewriter = std::make_shared<MockAsyncRewriterConnection>();
  auto payload_only_rewriter = std::make_shared<MockAsyncRewriterConnection>();

  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce([resume_rewriter](
                    storage::AsyncConnection::RewriteObjectParams const& p) {
        EXPECT_EQ(p.request.rewrite_token(), "resume-tok");
        EXPECT_EQ(p.options.get<UserProjectOption>(), "rewrite-proj");
        return resume_rewriter;
      })
      .WillOnce(Return(failing_rewriter))
      .WillOnce(Return(abandoned_rewriter))
      .WillOnce(Return(dropped_rewriter))
      .WillOnce(Return(unused_rewriter))
      .WillOnce(Return(nullptr))
      .WillOnce(Return(payload_only_rewriter));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  // 1. Multi-step ResumeRewrite records a single OK op using step 1's context.
  google::storage::v2::RewriteObjectRequest rewrite_req;
  rewrite_req.set_rewrite_token("resume-tok");
  std::shared_ptr<storage::AsyncRewriterConnection> rewriter =
      conn->RewriteObject({std::move(rewrite_req),
                           Options{}.set<UserProjectOption>("rewrite-proj")});
  ASSERT_NE(rewriter, nullptr);
  EXPECT_TRUE(harness->ops.empty());

  future<StatusOr<google::storage::v2::RewriteResponse>> f1;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{61}));
    f1 = rewriter->Iterate();
  }
  EXPECT_TRUE(harness->ops.empty());
  google::storage::v2::RewriteResponse partial;
  partial.set_rewrite_token("tok-1");
  iter1_promise.set_value(std::move(partial));
  StatusOr<google::storage::v2::RewriteResponse> iter1_result = f1.get();
  ASSERT_STATUS_OK(iter1_result);
  EXPECT_EQ(iter1_result->rewrite_token(), "tok-1");
  // Intermediate step must not record an operation yet.
  EXPECT_TRUE(harness->ops.empty());

  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{62}));
    StatusOr<google::storage::v2::RewriteResponse> iter2_result =
        rewriter->Iterate().get();
    ASSERT_STATUS_OK(iter2_result);
    EXPECT_EQ(iter2_result->resource().name(), "dst-obj");
  }
  // Completion records eagerly on `has_resource()`, before handle destruction.
  ASSERT_EQ(harness->ops.size(), 1U);
  rewriter.reset();
  ASSERT_EQ(harness->ops.size(), 1U);

  // 2. Multi-step StartRewrite failing on step 2 records one failed operation.
  {
    std::shared_ptr<storage::AsyncRewriterConnection> failing =
        conn->RewriteObject({});
    ASSERT_STATUS_OK(failing->Iterate().get());
    EXPECT_EQ(harness->ops.size(), 1U);
    EXPECT_THAT(failing->Iterate().get(),
                StatusIs(StatusCode::kPermissionDenied));
    ASSERT_EQ(harness->ops.size(), 2U);
  }
  ASSERT_EQ(harness->ops.size(), 2U);

  // 3. Rewriter abandoned after a partial step records one CANCELLED op.
  {
    std::shared_ptr<storage::AsyncRewriterConnection> abandoned =
        conn->RewriteObject({});
    ASSERT_STATUS_OK(abandoned->Iterate().get());
    EXPECT_EQ(harness->ops.size(), 2U);
  }
  ASSERT_EQ(harness->ops.size(), 3U);

  // 4. Dropped Iterate() future still records after the rewriter is destroyed.
  {
    std::shared_ptr<storage::AsyncRewriterConnection> dropped =
        conn->RewriteObject({});
    (void)dropped->Iterate();
  }
  EXPECT_EQ(harness->ops.size(), 3U);
  dropped_promise.set_value(Status(StatusCode::kUnavailable, "try again"));
  ASSERT_EQ(harness->ops.size(), 4U);

  // 5. Unused rewriter records nothing on destruction.
  {
    std::shared_ptr<storage::AsyncRewriterConnection> unused =
        conn->RewriteObject({});
    EXPECT_NE(unused, nullptr);
  }

  // 6. Null rewriter returns nullptr cleanly.
  EXPECT_EQ(conn->RewriteObject({}), nullptr);

  // 7. Payload-only mode returns the underlying rewriter unwrapped.
  std::shared_ptr<storage::AsyncConnection> payload_only_conn =
      MakeMetricsAsyncConnection(mock, nullptr, harness->payload_metrics);
  EXPECT_EQ(payload_only_conn->RewriteObject({}), payload_only_rewriter);

  ASSERT_EQ(harness->ops.size(), 4U);
  std::size_t idx = 0;
  for (RecordedOp const& op : harness->ops) {
    SCOPED_TRACE(idx++);
    EXPECT_EQ(op.op_attrs.at("gcp.storage.operation"), "RewriteObject");
    EXPECT_EQ(op.dur_attrs.at("rpc.method"),
              "google.storage.v2.Storage/RewriteObject");
  }
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::ResumeRewrite");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 61);
  EXPECT_EQ(harness->ops[0].dur_ctx_marker, 61);
  EXPECT_EQ(harness->ops[1].op_attrs["gcp.client.method"],
            "AsyncClient::StartRewrite");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "PERMISSION_DENIED");
  EXPECT_EQ(harness->ops[2].op_attrs["gcp.client.method"],
            "AsyncClient::StartRewrite");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->ops[3].op_attrs["gcp.client.method"],
            "AsyncClient::StartRewrite");
  EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "UNAVAILABLE");
  EXPECT_TRUE(harness->req_payloads.empty());
  EXPECT_TRUE(harness->response_payloads.empty());
}

TEST(AsyncMetricsConnectionTest,
     AsyncClientRewriteMethodLabelsEmptyTokenCalls) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, options).WillRepeatedly(Return(Options{}));
  EXPECT_CALL(*mock, RewriteObject).Times(4).WillRepeatedly([] {
    auto rewriter = std::make_shared<MockAsyncRewriterConnection>();
    EXPECT_CALL(*rewriter, Iterate).WillOnce([] {
      google::storage::v2::RewriteResponse done;
      done.mutable_resource()->set_name("dst-obj");
      return make_ready_future(make_status_or(std::move(done)));
    });
    return rewriter;
  });

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  storage::AsyncClient client(std::move(conn));

  // 1. StartRewrite (named-arg overload) with empty token.
  {
    auto [rewriter, token] =
        client.StartRewrite(storage::BucketName("src-bucket"), "src-obj",
                            storage::BucketName("dst-bucket"), "dst-obj");
    ASSERT_STATUS_OK(rewriter.Iterate(std::move(token)).get());
  }
  // 2. StartRewrite (request overload) clears any pre-populated token and
  // still labels as StartRewrite.
  {
    google::storage::v2::RewriteObjectRequest req;
    req.set_rewrite_token("cleared-by-start");
    auto [rewriter, token] = client.StartRewrite(std::move(req));
    ASSERT_STATUS_OK(rewriter.Iterate(std::move(token)).get());
  }
  // 3. ResumeRewrite (named-arg overload) with empty token.
  {
    auto [rewriter, token] = client.ResumeRewrite(
        storage::BucketName("src-bucket"), "src-obj",
        storage::BucketName("dst-bucket"), "dst-obj", /*rewrite_token=*/"");
    ASSERT_STATUS_OK(rewriter.Iterate(std::move(token)).get());
  }
  // 4. ResumeRewrite (request overload) with empty token.
  {
    google::storage::v2::RewriteObjectRequest req;
    auto [rewriter, token] = client.ResumeRewrite(std::move(req));
    ASSERT_STATUS_OK(rewriter.Iterate(std::move(token)).get());
  }

  ASSERT_EQ(harness->ops.size(), 4U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::StartRewrite");
  EXPECT_EQ(harness->ops[1].op_attrs["gcp.client.method"],
            "AsyncClient::StartRewrite");
  EXPECT_EQ(harness->ops[2].op_attrs["gcp.client.method"],
            "AsyncClient::ResumeRewrite");
  EXPECT_EQ(harness->ops[3].op_attrs["gcp.client.method"],
            "AsyncClient::ResumeRewrite");
}

TEST(AsyncMetricsConnectionTest,
     RewriteObjectSurvivesConnectionAndRewriterDestruction) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto rewriter_mock = std::make_shared<MockAsyncRewriterConnection>();
  std::shared_ptr<storage::AsyncConnection> conn_holder;
  std::shared_ptr<storage::AsyncRewriterConnection> rewriter_holder;
  promise<StatusOr<google::storage::v2::RewriteResponse>> iterate_promise;

  std::weak_ptr<OperationMetrics> const weak_metrics = harness->metrics;
  EXPECT_CALL(*mock, RewriteObject).WillOnce([&] {
    conn_holder.reset();
    EXPECT_FALSE(weak_metrics.expired());
    return rewriter_mock;
  });
  EXPECT_CALL(*rewriter_mock, Iterate).WillOnce([&] {
    rewriter_holder.reset();
    EXPECT_FALSE(weak_metrics.expired());
    return iterate_promise.get_future();
  });

  conn_holder = MakeMetricsAsyncConnection(mock, std::move(harness->metrics),
                                           std::move(harness->payload_metrics));
  rewriter_holder = conn_holder->RewriteObject({});
  EXPECT_EQ(conn_holder, nullptr);
  ASSERT_NE(rewriter_holder, nullptr);
  EXPECT_FALSE(weak_metrics.expired());

  future<StatusOr<google::storage::v2::RewriteResponse>> pending =
      rewriter_holder->Iterate();
  EXPECT_EQ(rewriter_holder, nullptr);
  EXPECT_FALSE(weak_metrics.expired());
  EXPECT_TRUE(harness->ops.empty());

  google::storage::v2::RewriteResponse resp;
  resp.mutable_resource()->set_name("survived-obj");
  iterate_promise.set_value(std::move(resp));
  StatusOr<google::storage::v2::RewriteResponse> result = pending.get();
  ASSERT_STATUS_OK(result);
  EXPECT_EQ(result->resource().name(), "survived-obj");
  EXPECT_TRUE(weak_metrics.expired());

  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "RewriteObject");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::StartRewrite");
  EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/RewriteObject");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
}

TEST(AsyncMetricsConnectionTest, RewriteObjectDestroyedBeforeTeardownMetrics) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  bool impl_destroyed_before_metric = false;
  bool impl_destroyed = false;

  class TrackingRewriter : public storage::AsyncRewriterConnection {
   public:
    TrackingRewriter(bool& destroyed, bool& destroyed_before_metric,
                     std::vector<RecordedOp> const& ops)
        : destroyed_(destroyed),
          destroyed_before_metric_(destroyed_before_metric),
          ops_(ops) {}
    ~TrackingRewriter() override {
      destroyed_ = true;
      destroyed_before_metric_ = ops_.empty();
    }
    future<StatusOr<google::storage::v2::RewriteResponse>> Iterate() override {
      google::storage::v2::RewriteResponse partial;
      partial.set_rewrite_token("tok");
      return make_ready_future(make_status_or(std::move(partial)));
    }

   private:
    bool& destroyed_;
    bool& destroyed_before_metric_;
    std::vector<RecordedOp> const& ops_;
  };

  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, RewriteObject).WillOnce([&] {
    return std::make_shared<TrackingRewriter>(
        impl_destroyed, impl_destroyed_before_metric, harness->ops);
  });

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, harness->metrics);
  {
    std::shared_ptr<storage::AsyncRewriterConnection> rewriter =
        conn->RewriteObject({});
    ASSERT_NE(rewriter, nullptr);
    ASSERT_STATUS_OK(rewriter->Iterate().get());
    EXPECT_TRUE(harness->ops.empty());
  }
  EXPECT_TRUE(impl_destroyed);
  EXPECT_TRUE(impl_destroyed_before_metric);
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
}

TEST(AsyncMetricsConnectionTest, NullMetricsReturnsImplUnchanged) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_EQ(MakeMetricsAsyncConnection(nullptr, harness->metrics), nullptr);
  EXPECT_EQ(
      MakeMetricsAsyncConnection(nullptr, nullptr, harness->payload_metrics),
      nullptr);
  EXPECT_EQ(MakeMetricsAsyncConnection(mock, nullptr), mock);
  EXPECT_EQ(MakeMetricsAsyncConnection(mock, nullptr, nullptr), mock);
  EXPECT_NE(MakeMetricsAsyncConnection(mock, nullptr, harness->payload_metrics),
            mock);
}

TEST(AsyncMetricsConnectionTest,
     DroppedFutureRecordsStatusWhenPromiseResolves) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  promise<StatusOr<google::storage::v2::Bucket>> get_bucket_promise;
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce(Return(ByMove(get_bucket_promise.get_future())));

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, harness->metrics);
  (void)conn->GetBucket({});
  EXPECT_TRUE(harness->ops.empty());

  get_bucket_promise.set_value(Status(StatusCode::kUnavailable, "try again"));
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "GetBucket");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "UNAVAILABLE");
}

#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
TEST(AsyncMetricsConnectionTest,
     BrokenPromiseRecordsCancelledBeforeDownstreamContinuation) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto get_bucket_promise =
      std::make_unique<promise<StatusOr<google::storage::v2::Bucket>>>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce(Return(ByMove(get_bucket_promise->get_future())));

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, harness->metrics);

  bool downstream_ran = false;
  std::size_t recorded_ops_at_downstream = 0;
  std::string recorded_error_at_downstream;
  future<void> done = conn->GetBucket({}).then(
      [&](future<StatusOr<google::storage::v2::Bucket>> f) {
        downstream_ran = true;
        recorded_ops_at_downstream = harness->ops.size();
        if (!harness->ops.empty()) {
          recorded_error_at_downstream = harness->ops[0].op_attrs["error.type"];
        }
        EXPECT_THROW((void)f.get(), std::future_error);
      });

  get_bucket_promise.reset();
  done.get();

  EXPECT_TRUE(downstream_ran);
  EXPECT_EQ(recorded_ops_at_downstream, 1U);
  EXPECT_EQ(recorded_error_at_downstream, "CANCELLED");
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "GetBucket");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
}
#endif  // GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS

google::storage::v2::Object MakeNamedObject(std::string name) {
  google::storage::v2::Object obj;
  obj.set_name(std::move(name));
  return obj;
}

TEST(AsyncMetricsConnectionTest, InsertObjectRecordsRequestBodySize) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  promise<StatusOr<google::storage::v2::Object>> insert_promise;
  EXPECT_CALL(*mock, InsertObject)
      .WillOnce(Return(ByMove(insert_promise.get_future())))
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(MakeNamedObject("empty-obj"))))))
      .WillOnce(
          Return(ByMove(make_ready_future(StatusOr<google::storage::v2::Object>(
              Status(StatusCode::kUnavailable, "try again"))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  future<StatusOr<google::storage::v2::Object>> pending_insert;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{77}));
    storage::AsyncConnection::InsertObjectParams params;
    params.payload = storage::WritePayload("hello world");
    pending_insert = conn->InsertObject(std::move(params));
  }
  EXPECT_TRUE(harness->ops.empty());
  EXPECT_TRUE(harness->req_payloads.empty());
  insert_promise.set_value(MakeNamedObject("inserted-obj"));
  StatusOr<google::storage::v2::Object> inserted = pending_insert.get();
  ASSERT_STATUS_OK(inserted);
  EXPECT_EQ(inserted->name(), "inserted-obj");

  // Empty successful insert records 0 bytes.
  StatusOr<google::storage::v2::Object> empty_inserted =
      conn->InsertObject({}).get();
  ASSERT_STATUS_OK(empty_inserted);
  EXPECT_EQ(empty_inserted->name(), "empty-obj");

  // Failed insert omits request.body.size even with non-empty payload.
  {
    storage::AsyncConnection::InsertObjectParams params;
    params.payload = storage::WritePayload("dropped");
    EXPECT_THAT(conn->InsertObject(std::move(params)).get(),
                StatusIs(StatusCode::kUnavailable));
  }

  ASSERT_EQ(harness->ops.size(), 3U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "UNAVAILABLE");

  ASSERT_EQ(harness->req_payloads.size(), 2U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 11U);
  EXPECT_EQ(harness->req_payloads[0].attrs["gcp.storage.operation"],
            "WriteObject");
  EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
            "AsyncClient::InsertObject");
  EXPECT_EQ(harness->req_payloads[0].ctx_marker, 77);

  EXPECT_EQ(harness->req_payloads[1].bytes, 0U);
  EXPECT_EQ(harness->req_payloads[1].attrs["gcp.client.method"],
            "AsyncClient::InsertObject");
}

TEST(AsyncMetricsConnectionTest,
     AllFourWriterEntrypointsRecordOperationMetricsAndBytes) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  auto make_writer = [](bool expect_persisted_check, std::string obj_name)
      -> std::unique_ptr<storage::AsyncWriterConnection> {
    auto w = std::make_unique<MockAsyncWriterConnection>();
    if (expect_persisted_check) {
      EXPECT_CALL(*w, PersistedState)
          .WillOnce(Return(
              std::variant<std::int64_t, google::storage::v2::Object>{0}));
    } else {
      EXPECT_CALL(*w, PersistedState).Times(0);
    }
    EXPECT_CALL(*w, Write)
        .WillOnce(Return(ByMove(make_ready_future(Status{}))))
        .WillOnce(Return(ByMove(make_ready_future(Status{}))));
    EXPECT_CALL(*w, Finalize)
        .WillOnce(Return(ByMove(make_ready_future(
            make_status_or(MakeNamedObject(std::move(obj_name)))))));
    return w;
  };

  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(make_writer(false, "obj-1")));
  EXPECT_CALL(*mock, StartBufferedUpload)
      .WillOnce(ReturnWriter(make_writer(false, "obj-2")));
  EXPECT_CALL(*mock, ResumeUnbufferedUpload)
      .WillOnce(ReturnWriter(make_writer(true, "obj-3")));
  EXPECT_CALL(*mock, ResumeBufferedUpload)
      .WillOnce(ReturnWriter(make_writer(true, "obj-4")));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  auto exercise_writer = [&](auto start_fn, std::int64_t expected_marker,
                             std::string const& expected_method,
                             std::string const& expected_name) {
    future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker", expected_marker));
      pending = start_fn();
    }
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        pending.get();
    ASSERT_STATUS_OK(writer);
    EXPECT_TRUE(harness->ops.empty());
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("ab")).get());
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("cde")).get());
    EXPECT_TRUE(harness->ops.empty());
    StatusOr<google::storage::v2::Object> finalized =
        (*writer)->Finalize(storage::WritePayload("fghi")).get();
    ASSERT_STATUS_OK(finalized);
    EXPECT_EQ(finalized->name(), expected_name);
    // Recorded immediately upon Finalize(), before writer is destroyed.
    ASSERT_EQ(harness->ops.size(), 1U);
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    writer->reset();

    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "WriteObject");
    EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"], expected_method);
    EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
              "google.storage.v2.Storage/BidiWriteObject");
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    EXPECT_EQ(harness->ops[0].op_ctx_marker, expected_marker);
    EXPECT_EQ(harness->ops[0].dur_ctx_marker, expected_marker);

    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 9U);
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.storage.operation"],
              "WriteObject");
    EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
              expected_method);
    EXPECT_EQ(harness->req_payloads[0].ctx_marker, expected_marker);

    harness->ops.clear();
    harness->req_payloads.clear();
  };

  exercise_writer([&] { return conn->StartUnbufferedUpload({}); }, 101,
                  "AsyncClient::StartUnbufferedUpload", "obj-1");
  exercise_writer([&] { return conn->StartBufferedUpload({}); }, 102,
                  "AsyncClient::StartBufferedUpload", "obj-2");
  exercise_writer([&] { return conn->ResumeUnbufferedUpload({}); }, 103,
                  "AsyncClient::ResumeUnbufferedUpload", "obj-3");
  exercise_writer([&] { return conn->ResumeBufferedUpload({}); }, 104,
                  "AsyncClient::ResumeBufferedUpload", "obj-4");
}

TEST(AsyncMetricsConnectionTest,
     WriterEmptyFinalizeRecordsZeroRequestBodySize) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto mock_writer = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock_writer, Finalize)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(google::storage::v2::Object{})))));
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(mock_writer)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
      conn->StartUnbufferedUpload({}).get();
  ASSERT_STATUS_OK(writer);
  ASSERT_STATUS_OK((*writer)->Finalize(storage::WritePayload{}).get());
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  ASSERT_EQ(harness->req_payloads.size(), 1U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 0U);
  writer->reset();
  EXPECT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->req_payloads.size(), 1U);
}

TEST(AsyncMetricsConnectionTest,
     WriterWriteFailureAfterPartialWriteRecordsWrittenBytesOnce) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto mock_writer = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock_writer, Write)
      .WillOnce(Return(ByMove(make_ready_future(Status{}))))
      .WillOnce(Return(ByMove(
          make_ready_future(Status(StatusCode::kUnavailable, "reset")))));
  EXPECT_CALL(*mock, StartBufferedUpload)
      .WillOnce(ReturnWriter(std::move(mock_writer)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
      conn->StartBufferedUpload({}).get();
  ASSERT_STATUS_OK(writer);
  ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("1234")).get());
  EXPECT_THAT((*writer)->Write(storage::WritePayload("567890")).get(),
              StatusIs(StatusCode::kUnavailable));
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "UNAVAILABLE");
  ASSERT_EQ(harness->req_payloads.size(), 1U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 4U);
  writer->reset();
  EXPECT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->req_payloads.size(), 1U);
}

TEST(AsyncMetricsConnectionTest,
     WriterFirstWriteFailureOmitsZeroRequestBodySize) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto mock_writer = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock_writer, Write)
      .WillOnce(Return(ByMove(
          make_ready_future(Status(StatusCode::kPermissionDenied, "denied")))));
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(mock_writer)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
      conn->StartUnbufferedUpload({}).get();
  ASSERT_STATUS_OK(writer);
  EXPECT_THAT((*writer)->Write(storage::WritePayload("abcd")).get(),
              StatusIs(StatusCode::kPermissionDenied));
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "PERMISSION_DENIED");
  EXPECT_TRUE(harness->req_payloads.empty());
  writer->reset();
  EXPECT_EQ(harness->ops.size(), 1U);
  EXPECT_TRUE(harness->req_payloads.empty());
}

TEST(AsyncMetricsConnectionTest, WriterFinalizeErrorRecordsOnlyPriorBytes) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  auto w1 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w1, Write).WillOnce(Return(ByMove(make_ready_future(Status{}))));
  EXPECT_CALL(*w1, Finalize)
      .WillOnce(
          Return(ByMove(make_ready_future(StatusOr<google::storage::v2::Object>(
              Status(StatusCode::kInternal, "boom"))))));

  auto w2 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w2, Finalize)
      .WillOnce(
          Return(ByMove(make_ready_future(StatusOr<google::storage::v2::Object>(
              Status(StatusCode::kInternal, "boom"))))));

  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(w1)))
      .WillOnce(ReturnWriter(std::move(w2)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  // Partial write then failed Finalize -> records only prior 3 bytes.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("abc")).get());
    EXPECT_THAT((*writer)->Finalize(storage::WritePayload("defg")).get(),
                StatusIs(StatusCode::kInternal));
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "INTERNAL");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 3U);
    writer->reset();
    EXPECT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }

  // Zero prior writes then failed Finalize -> omits request.body.size.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    EXPECT_THAT((*writer)->Finalize(storage::WritePayload("defg")).get(),
                StatusIs(StatusCode::kInternal));
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "INTERNAL");
    EXPECT_EQ(harness->req_payloads.size(), 1U);
    writer->reset();
    EXPECT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }
}

TEST(AsyncMetricsConnectionTest,
     WriterDestroyedWhileOpenRecordsCancelledAndPartialBytes) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  auto w1 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w1, Write).WillOnce(Return(ByMove(make_ready_future(Status{}))));
  auto w2 = std::make_unique<MockAsyncWriterConnection>();

  EXPECT_CALL(*mock, StartBufferedUpload)
      .WillOnce(ReturnWriter(std::move(w1)))
      .WillOnce(ReturnWriter(std::move(w2)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  // Destroyed after writing 5 bytes -> CANCELLED + 5 bytes with captured ctx.
  {
    future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> pending;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker",
                                              std::int64_t{55}));
      pending = conn->StartBufferedUpload({});
    }
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        pending.get();
    ASSERT_STATUS_OK(writer);
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("12345")).get());
  }

  // Destroyed with 0 bytes written -> CANCELLED, omits request.body.size.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartBufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
  }

  ASSERT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 55);
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "CANCELLED");

  ASSERT_EQ(harness->req_payloads.size(), 1U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 5U);
  EXPECT_EQ(harness->req_payloads[0].ctx_marker, 55);
}

TEST(AsyncMetricsConnectionTest,
     WriterOpenFailureRecordsErrorAndOmitsRequestBodySize) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, ResumeUnbufferedUpload)
      .WillOnce(Return(ByMove(make_ready_future(
          StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
              Status(StatusCode::kNotFound, "session expired"))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  EXPECT_THAT(conn->ResumeUnbufferedUpload({}).get(),
              StatusIs(StatusCode::kNotFound));

  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::ResumeUnbufferedUpload");
  EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/BidiWriteObject");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "NOT_FOUND");
  EXPECT_TRUE(harness->req_payloads.empty());
}

TEST(AsyncMetricsConnectionTest, WriterFlushCloseQueryAndForwarding) {
  class ChecksumsMockWriter : public MockAsyncWriterConnection {
   public:
    std::optional<google::storage::v2::ObjectChecksums> PersistedChecksums()
        const override {
      google::storage::v2::ObjectChecksums checksums;
      checksums.set_crc32c(12345U);
      return checksums;
    }
  };

  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  google::storage::v2::BidiWriteHandle expected_handle;
  expected_handle.set_handle("handle-1");
  auto w1 = std::make_unique<ChecksumsMockWriter>();
  EXPECT_CALL(*w1, UploadId).WillOnce(Return("upload-id-1"));
  EXPECT_CALL(*w1, PersistedState)
      .WillOnce(
          Return(std::variant<std::int64_t, google::storage::v2::Object>{0}))
      .WillOnce(
          Return(std::variant<std::int64_t, google::storage::v2::Object>{42}));
  EXPECT_CALL(*w1, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"x-test", "1"}}, {}}));
  EXPECT_CALL(*w1, WriteHandle).WillOnce(Return(expected_handle));
  EXPECT_CALL(*w1, Flush).WillOnce(Return(ByMove(make_ready_future(Status{}))));
  EXPECT_CALL(*w1, Query)
      .WillOnce(
          Return(ByMove(make_ready_future(make_status_or(std::int64_t{3})))));
  EXPECT_CALL(*w1, Close).WillOnce(Return(ByMove(make_ready_future(Status{}))));

  auto w2 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w2, PersistedState)
      .WillOnce(
          Return(std::variant<std::int64_t, google::storage::v2::Object>{0}));
  EXPECT_CALL(*w2, Flush).WillOnce(Return(ByMove(make_ready_future(Status{}))));
  EXPECT_CALL(*w2, Query)
      .WillOnce(Return(ByMove(make_ready_future(
          StatusOr<std::int64_t>(Status(StatusCode::kAborted, "lost"))))));

  auto w3 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w3, PersistedState)
      .WillOnce(
          Return(std::variant<std::int64_t, google::storage::v2::Object>{0}));
  EXPECT_CALL(*w3, Cancel).Times(1);
  EXPECT_CALL(*w3, Write)
      .WillOnce(Return(ByMove(
          make_ready_future(Status(StatusCode::kCancelled, "cancelled")))));

  EXPECT_CALL(*mock, ResumeBufferedUpload)
      .WillOnce(ReturnWriter(std::move(w1)))
      .WillOnce(ReturnWriter(std::move(w2)))
      .WillOnce(ReturnWriter(std::move(w3)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  // Forwarding + Flush + Query + Close succeeds and records before reset.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->ResumeBufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    EXPECT_EQ((*writer)->UploadId(), "upload-id-1");
    EXPECT_EQ(std::get<std::int64_t>((*writer)->PersistedState()), 42);
    RpcMetadata const metadata = (*writer)->GetRequestMetadata();
    EXPECT_THAT(metadata.headers,
                ::testing::Contains(::testing::Pair("x-test", "1")));
    std::optional<google::storage::v2::BidiWriteHandle> const handle =
        (*writer)->WriteHandle();
    ASSERT_TRUE(handle.has_value());
    EXPECT_EQ(handle->handle(), "handle-1");
    std::optional<google::storage::v2::ObjectChecksums> const checksums =
        (*writer)->PersistedChecksums();
    ASSERT_TRUE(checksums.has_value());
    EXPECT_EQ(checksums->crc32c(), 12345U);
    ASSERT_STATUS_OK((*writer)->Flush(storage::WritePayload("abc")).get());
    StatusOr<std::int64_t> queried = (*writer)->Query().get();
    ASSERT_STATUS_OK(queried);
    EXPECT_EQ(*queried, 3);
    EXPECT_TRUE(harness->ops.empty());
    ASSERT_STATUS_OK((*writer)->Close(storage::WritePayload("de")).get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 5U);
    writer->reset();
    EXPECT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }

  // Flush succeeds (2 bytes) then Query fails -> records ABORTED + 2 bytes.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->ResumeBufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    ASSERT_STATUS_OK((*writer)->Flush(storage::WritePayload("xy")).get());
    EXPECT_THAT((*writer)->Query().get(), StatusIs(StatusCode::kAborted));
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "ABORTED");
    ASSERT_EQ(harness->req_payloads.size(), 2U);
    EXPECT_EQ(harness->req_payloads[1].bytes, 2U);
    writer->reset();
    EXPECT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->req_payloads.size(), 2U);
  }

  // Cancel() forwards and the subsequent cancelled Write() records CANCELLED.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->ResumeBufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    (*writer)->Cancel();
    EXPECT_THAT((*writer)->Write(storage::WritePayload("z")).get(),
                StatusIs(StatusCode::kCancelled));
    ASSERT_EQ(harness->ops.size(), 3U);
    EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "CANCELLED");
    EXPECT_EQ(harness->req_payloads.size(), 2U);
    writer->reset();
    EXPECT_EQ(harness->ops.size(), 3U);
  }
}

TEST(AsyncMetricsConnectionTest,
     WriterResumedAlreadyFinalizedRecordsOkWithoutCancelled) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  auto make_finalized =
      []() -> std::unique_ptr<storage::AsyncWriterConnection> {
    auto w = std::make_unique<MockAsyncWriterConnection>();
    google::storage::v2::Object finalized;
    finalized.set_name("done-object");
    EXPECT_CALL(*w, PersistedState)
        .WillRepeatedly(
            Return(std::variant<std::int64_t, google::storage::v2::Object>{
                finalized}));
    return w;
  };

  std::unique_ptr<storage::AsyncWriterConnection> f1 = make_finalized();
  storage::AsyncWriterConnection const* const f1_ptr = f1.get();
  std::unique_ptr<storage::AsyncWriterConnection> f2 = make_finalized();
  storage::AsyncWriterConnection const* const f2_ptr = f2.get();

  EXPECT_CALL(*mock, ResumeUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(f1)));
  EXPECT_CALL(*mock, ResumeBufferedUpload)
      .WillOnce(ReturnWriter(std::move(f2)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->ResumeUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    EXPECT_EQ(writer->get(), f1_ptr);
    EXPECT_TRUE(std::holds_alternative<google::storage::v2::Object>(
        (*writer)->PersistedState()));
  }
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->ResumeBufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    EXPECT_EQ(writer->get(), f2_ptr);
    EXPECT_TRUE(std::holds_alternative<google::storage::v2::Object>(
        (*writer)->PersistedState()));
  }

  ASSERT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
  ASSERT_EQ(harness->req_payloads.size(), 2U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 0U);
  EXPECT_EQ(harness->req_payloads[1].bytes, 0U);
}

TEST(AsyncMetricsConnectionTest,
     WriterFlushAndCloseErrorsRecordStatusWithoutFailedBytes) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  auto w1 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w1, Write).WillOnce(Return(ByMove(make_ready_future(Status{}))));
  EXPECT_CALL(*w1, Flush)
      .WillOnce(Return(ByMove(make_ready_future(
          Status(StatusCode::kUnavailable, "flush failed")))));

  auto w2 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w2, Write).WillOnce(Return(ByMove(make_ready_future(Status{}))));
  EXPECT_CALL(*w2, Close)
      .WillOnce(Return(ByMove(
          make_ready_future(Status(StatusCode::kInternal, "close failed")))));

  auto w3 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w3, Close)
      .WillOnce(Return(ByMove(
          make_ready_future(Status(StatusCode::kAborted, "close aborted")))));

  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(w1)))
      .WillOnce(ReturnWriter(std::move(w2)))
      .WillOnce(ReturnWriter(std::move(w3)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  // Write (3 bytes) then Flush error (4 bytes ignored) -> UNAVAILABLE + 3
  // bytes, recorded before writer reset.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("abc")).get());
    EXPECT_THAT((*writer)->Flush(storage::WritePayload("defg")).get(),
                StatusIs(StatusCode::kUnavailable));
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "UNAVAILABLE");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 3U);
    writer->reset();
    EXPECT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->req_payloads.size(), 1U);
  }

  // Write (2 bytes) then Close error (5 bytes ignored) -> INTERNAL + 2 bytes.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    ASSERT_STATUS_OK((*writer)->Write(storage::WritePayload("hi")).get());
    EXPECT_THAT((*writer)->Close(storage::WritePayload("world")).get(),
                StatusIs(StatusCode::kInternal));
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "INTERNAL");
    ASSERT_EQ(harness->req_payloads.size(), 2U);
    EXPECT_EQ(harness->req_payloads[1].bytes, 2U);
    writer->reset();
    EXPECT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->req_payloads.size(), 2U);
  }

  // Zero prior writes then Close error -> ABORTED, omits request.body.size.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    EXPECT_THAT((*writer)->Close(storage::WritePayload("ignored")).get(),
                StatusIs(StatusCode::kAborted));
    ASSERT_EQ(harness->ops.size(), 3U);
    EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "ABORTED");
    EXPECT_EQ(harness->req_payloads.size(), 2U);
    writer->reset();
    EXPECT_EQ(harness->ops.size(), 3U);
    EXPECT_EQ(harness->req_payloads.size(), 2U);
  }
}

#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
TEST(AsyncMetricsConnectionTest,
     BrokenPromiseOnInsertAndWriterOpenRecordsCancelledWithoutPayload) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto insert_promise =
      std::make_unique<promise<StatusOr<google::storage::v2::Object>>>();
  auto writer_promise = std::make_unique<
      promise<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>>();
  EXPECT_CALL(*mock, InsertObject)
      .WillOnce(Return(ByMove(insert_promise->get_future())));
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(Return(ByMove(writer_promise->get_future())));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  storage::AsyncConnection::InsertObjectParams insert_params;
  insert_params.payload = storage::WritePayload("never sent");
  std::size_t insert_ops_at_downstream = 0;
  std::string insert_err_at_downstream;
  future<void> insert_done =
      conn->InsertObject(std::move(insert_params))
          .then([&](future<StatusOr<google::storage::v2::Object>> f) {
            insert_ops_at_downstream = harness->ops.size();
            if (!harness->ops.empty()) {
              insert_err_at_downstream =
                  harness->ops.back().op_attrs["error.type"];
            }
            EXPECT_THROW((void)f.get(), std::future_error);
          });

  std::size_t writer_ops_at_downstream = 0;
  std::string writer_err_at_downstream;
  future<void> writer_done = conn->StartUnbufferedUpload({}).then(
      [&](future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> f) {
        writer_ops_at_downstream = harness->ops.size();
        if (!harness->ops.empty()) {
          writer_err_at_downstream = harness->ops.back().op_attrs["error.type"];
        }
        EXPECT_THROW((void)f.get(), std::future_error);
      });

  insert_promise.reset();
  insert_done.get();
  EXPECT_EQ(insert_ops_at_downstream, 1U);
  EXPECT_EQ(insert_err_at_downstream, "CANCELLED");

  writer_promise.reset();
  writer_done.get();
  EXPECT_EQ(writer_ops_at_downstream, 2U);
  EXPECT_EQ(writer_err_at_downstream, "CANCELLED");

  ASSERT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::InsertObject");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->ops[1].op_attrs["gcp.client.method"],
            "AsyncClient::StartUnbufferedUpload");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "CANCELLED");
  EXPECT_TRUE(harness->req_payloads.empty());
}
#endif  // GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS

TEST(AsyncMetricsConnectionTest, SuppressOperationMetricsOptionSkipsGetBucket) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, GetBucket).Times(3).WillRepeatedly([] {
    return make_ready_future(make_status_or(google::storage::v2::Bucket{}));
  });
  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, harness->metrics);

  ASSERT_STATUS_OK(
      conn->GetBucket({{}, Options{}.set<SuppressOperationMetricsOption>(true)})
          .get());
  EXPECT_TRUE(harness->ops.empty());

  ASSERT_STATUS_OK(conn->GetBucket({{}, Options{}}).get());
  EXPECT_EQ(harness->ops.size(), 1U);

  ASSERT_STATUS_OK(
      conn->GetBucket(
              {{}, Options{}.set<SuppressOperationMetricsOption>(false)})
          .get());
  EXPECT_EQ(harness->ops.size(), 2U);
}

TEST(AsyncMetricsConnectionTest,
     PayloadOnlyWithoutOperationMetricsRecordsBodySize) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(google::storage::v2::Bucket{})))));
  EXPECT_CALL(*mock, InsertObject)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(google::storage::v2::Object{})))));

  auto mock_writer = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock_writer, Finalize)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(google::storage::v2::Object{})))));
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(mock_writer)));

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, nullptr, harness->payload_metrics);

  ASSERT_STATUS_OK(conn->GetBucket({}).get());

  storage::AsyncConnection::InsertObjectParams params;
  params.payload = storage::WritePayload("123456");
  ASSERT_STATUS_OK(conn->InsertObject(std::move(params)).get());

  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
      conn->StartUnbufferedUpload({}).get();
  ASSERT_STATUS_OK(writer);
  ASSERT_STATUS_OK((*writer)->Finalize(storage::WritePayload("789")).get());

  EXPECT_TRUE(harness->ops.empty());
  ASSERT_EQ(harness->req_payloads.size(), 2U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 6U);
  EXPECT_EQ(harness->req_payloads[0].attrs["gcp.client.method"],
            "AsyncClient::InsertObject");
  EXPECT_EQ(harness->req_payloads[1].bytes, 3U);
  EXPECT_EQ(harness->req_payloads[1].attrs["gcp.client.method"],
            "AsyncClient::StartUnbufferedUpload");
}

TEST(AsyncMetricsConnectionTest,
     WriterWithTwoArgOverloadAndNullPayloadMetricsRecordsOperationOnly) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto mock_writer = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock_writer, Finalize)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(google::storage::v2::Object{})))));
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(mock_writer)));

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, harness->metrics);
  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
      conn->StartUnbufferedUpload({}).get();
  ASSERT_STATUS_OK(writer);
  ASSERT_STATUS_OK((*writer)->Finalize(storage::WritePayload("abc")).get());

  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::StartUnbufferedUpload");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_TRUE(harness->req_payloads.empty());
}

TEST(AsyncMetricsConnectionTest,
     WriterOpenReturnsOkNullptrRecordsOkWithZeroBytes) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, StartUnbufferedUpload).WillOnce(ReturnWriter(nullptr));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
      conn->StartUnbufferedUpload({}).get();
  ASSERT_STATUS_OK(writer);
  EXPECT_EQ(*writer, nullptr);
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  ASSERT_EQ(harness->req_payloads.size(), 1U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 0U);
}

TEST(AsyncMetricsConnectionTest,
     DestroyingWriterDestroysImplBeforeRecordingMetrics) {
  class OrderCheckingWriter : public MockAsyncWriterConnection {
   public:
    OrderCheckingWriter(MetricsHarness const* harness, bool* destroyed_before)
        : harness_(harness), destroyed_before_(destroyed_before) {}
    ~OrderCheckingWriter() override {
      *destroyed_before_ = harness_->ops.empty();
    }

   private:
    MetricsHarness const* harness_;
    bool* destroyed_before_;
  };

  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  bool destroyed_before = false;
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::make_unique<OrderCheckingWriter>(
          harness.get(), &destroyed_before)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
  }
  EXPECT_TRUE(destroyed_before);
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
}

TEST(AsyncMetricsConnectionTest,
     WriterConcurrentRejectedTerminalOpDoesNotLatchError) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  promise<StatusOr<google::storage::v2::Object>> finalize_promise;
  auto w1 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w1, Finalize)
      .WillOnce(Return(ByMove(finalize_promise.get_future())))
      .WillOnce(
          Return(ByMove(make_ready_future(StatusOr<google::storage::v2::Object>(
              Status(StatusCode::kFailedPrecondition, "in flight"))))));
  EXPECT_CALL(*w1, Close)
      .WillOnce(Return(ByMove(make_ready_future(
          Status(StatusCode::kFailedPrecondition, "in flight")))));

  promise<Status> close_promise;
  auto w2 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w2, Close).WillOnce(Return(ByMove(close_promise.get_future())));
  EXPECT_CALL(*w2, Write)
      .WillOnce(Return(ByMove(make_ready_future(
          Status(StatusCode::kFailedPrecondition, "closing")))));
  EXPECT_CALL(*w2, Flush)
      .WillOnce(Return(ByMove(make_ready_future(
          Status(StatusCode::kFailedPrecondition, "closing")))));
  EXPECT_CALL(*w2, Query)
      .WillOnce(Return(ByMove(make_ready_future(StatusOr<std::int64_t>(
          Status(StatusCode::kFailedPrecondition, "closing"))))));

  promise<Status> in_flight_write;
  promise<Status> in_flight_flush;
  promise<StatusOr<google::storage::v2::Object>> w3_finalize;
  auto w3 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w3, Write)
      .WillOnce(Return(ByMove(in_flight_write.get_future())));
  EXPECT_CALL(*w3, Flush)
      .WillOnce(Return(ByMove(in_flight_flush.get_future())));
  EXPECT_CALL(*w3, Finalize).WillOnce(Return(ByMove(w3_finalize.get_future())));

  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(w1)))
      .WillOnce(ReturnWriter(std::move(w2)))
      .WillOnce(ReturnWriter(std::move(w3)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    future<StatusOr<google::storage::v2::Object>> pending_finalize =
        (*writer)->Finalize(storage::WritePayload("fg"));
    EXPECT_THAT((*writer)->Close(storage::WritePayload("no")).get(),
                StatusIs(StatusCode::kFailedPrecondition));
    EXPECT_THAT((*writer)->Finalize(storage::WritePayload("no2")).get(),
                StatusIs(StatusCode::kFailedPrecondition));
    EXPECT_TRUE(harness->ops.empty());
    finalize_promise.set_value(MakeNamedObject("finalized"));
    ASSERT_STATUS_OK(pending_finalize.get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 2U);
  }

  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    future<Status> pending_close =
        (*writer)->Close(storage::WritePayload("xy"));
    EXPECT_THAT((*writer)->Write(storage::WritePayload("no")).get(),
                StatusIs(StatusCode::kFailedPrecondition));
    EXPECT_THAT((*writer)->Flush(storage::WritePayload("no")).get(),
                StatusIs(StatusCode::kFailedPrecondition));
    EXPECT_THAT((*writer)->Query().get(),
                StatusIs(StatusCode::kFailedPrecondition));
    EXPECT_EQ(harness->ops.size(), 1U);
    close_promise.set_value(Status{});
    ASSERT_STATUS_OK(pending_close.get());
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 2U);
    EXPECT_EQ(harness->req_payloads[1].bytes, 2U);
  }

  // In-flight Write()/Flush() resolving OK during Finalize() still count.
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(writer);
    future<Status> pending_w = (*writer)->Write(storage::WritePayload("ab"));
    future<Status> pending_f = (*writer)->Flush(storage::WritePayload("cde"));
    future<StatusOr<google::storage::v2::Object>> pending_fin =
        (*writer)->Finalize(storage::WritePayload("fg"));
    in_flight_write.set_value(Status{});
    in_flight_flush.set_value(Status{});
    ASSERT_STATUS_OK(pending_w.get());
    ASSERT_STATUS_OK(pending_f.get());
    EXPECT_EQ(harness->ops.size(), 2U);
    w3_finalize.set_value(MakeNamedObject("ok"));
    ASSERT_STATUS_OK(pending_fin.get());
    ASSERT_EQ(harness->ops.size(), 3U);
    EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 3U);
    EXPECT_EQ(harness->req_payloads[2].bytes, 7U);
  }
}

TEST(AsyncMetricsConnectionTest, WriterPendingOpsSurviveWrapperDestruction) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  promise<Status> write_p;
  promise<Status> flush_p;
  promise<StatusOr<std::int64_t>> query_p;
  promise<StatusOr<google::storage::v2::Object>> finalize_p;
  promise<Status> close_p;

  class SelfDestroyingWriter : public MockAsyncWriterConnection {
   public:
    SelfDestroyingWriter(
        std::unique_ptr<storage::AsyncWriterConnection>* holder,
        future<Status> status_result,
        future<StatusOr<std::int64_t>> query_result,
        future<StatusOr<google::storage::v2::Object>> finalize_result)
        : holder_(holder),
          status_result_(std::move(status_result)),
          query_result_(std::move(query_result)),
          finalize_result_(std::move(finalize_result)) {}
    future<Status> Write(storage::WritePayload) override {
      future<Status> r = std::move(status_result_);
      holder_->reset();
      return r;
    }
    future<Status> Flush(storage::WritePayload) override {
      future<Status> r = std::move(status_result_);
      holder_->reset();
      return r;
    }
    future<Status> Close(storage::WritePayload) override {
      future<Status> r = std::move(status_result_);
      holder_->reset();
      return r;
    }
    future<StatusOr<std::int64_t>> Query() override {
      future<StatusOr<std::int64_t>> r = std::move(query_result_);
      holder_->reset();
      return r;
    }
    future<StatusOr<google::storage::v2::Object>> Finalize(
        storage::WritePayload) override {
      future<StatusOr<google::storage::v2::Object>> r =
          std::move(finalize_result_);
      holder_->reset();
      return r;
    }

   private:
    std::unique_ptr<storage::AsyncWriterConnection>* holder_;
    future<Status> status_result_;
    future<StatusOr<std::int64_t>> query_result_;
    future<StatusOr<google::storage::v2::Object>> finalize_result_;
  };

  std::unique_ptr<storage::AsyncWriterConnection> holder;
  auto w_write = std::make_unique<SelfDestroyingWriter>(
      &holder, write_p.get_future(), future<StatusOr<std::int64_t>>{},
      future<StatusOr<google::storage::v2::Object>>{});
  auto w_flush = std::make_unique<SelfDestroyingWriter>(
      &holder, flush_p.get_future(), future<StatusOr<std::int64_t>>{},
      future<StatusOr<google::storage::v2::Object>>{});
  auto w_query = std::make_unique<SelfDestroyingWriter>(
      &holder, future<Status>{}, query_p.get_future(),
      future<StatusOr<google::storage::v2::Object>>{});
  auto w_finalize = std::make_unique<SelfDestroyingWriter>(
      &holder, future<Status>{}, future<StatusOr<std::int64_t>>{},
      finalize_p.get_future());
  auto w_close = std::make_unique<SelfDestroyingWriter>(
      &holder, close_p.get_future(), future<StatusOr<std::int64_t>>{},
      future<StatusOr<google::storage::v2::Object>>{});

  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(w_write)))
      .WillOnce(ReturnWriter(std::move(w_flush)))
      .WillOnce(ReturnWriter(std::move(w_query)))
      .WillOnce(ReturnWriter(std::move(w_finalize)))
      .WillOnce(ReturnWriter(std::move(w_close)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> w =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(w);
    holder = *std::move(w);
    future<Status> f = holder->Write(storage::WritePayload("ab"));
    EXPECT_EQ(holder, nullptr);
    EXPECT_TRUE(harness->ops.empty());
    write_p.set_value(Status{});
    ASSERT_STATUS_OK(f.get());
    ASSERT_EQ(harness->ops.size(), 1U);
    EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
    ASSERT_EQ(harness->req_payloads.size(), 1U);
    EXPECT_EQ(harness->req_payloads[0].bytes, 2U);
  }
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> w =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(w);
    holder = *std::move(w);
    future<Status> f = holder->Flush(storage::WritePayload("cde"));
    EXPECT_EQ(holder, nullptr);
    flush_p.set_value(Status(StatusCode::kUnavailable, "flush fail"));
    EXPECT_THAT(f.get(), StatusIs(StatusCode::kUnavailable));
    ASSERT_EQ(harness->ops.size(), 2U);
    EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "UNAVAILABLE");
  }
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> w =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(w);
    holder = *std::move(w);
    future<StatusOr<std::int64_t>> f = holder->Query();
    EXPECT_EQ(holder, nullptr);
    query_p.set_value(Status(StatusCode::kAborted, "query fail"));
    EXPECT_THAT(f.get(), StatusIs(StatusCode::kAborted));
    ASSERT_EQ(harness->ops.size(), 3U);
    EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "ABORTED");
  }
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> w =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(w);
    holder = *std::move(w);
    future<StatusOr<google::storage::v2::Object>> f =
        holder->Finalize(storage::WritePayload("fghi"));
    EXPECT_EQ(holder, nullptr);
    finalize_p.set_value(MakeNamedObject("late"));
    ASSERT_STATUS_OK(f.get());
    ASSERT_EQ(harness->ops.size(), 4U);
    EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 2U);
    EXPECT_EQ(harness->req_payloads[1].bytes, 4U);
  }
  {
    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> w =
        conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(w);
    holder = *std::move(w);
    future<Status> f = holder->Close(storage::WritePayload("jkl"));
    EXPECT_EQ(holder, nullptr);
    close_p.set_value(Status{});
    ASSERT_STATUS_OK(f.get());
    ASSERT_EQ(harness->ops.size(), 5U);
    EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "OK");
    ASSERT_EQ(harness->req_payloads.size(), 3U);
    EXPECT_EQ(harness->req_payloads[2].bytes, 3U);
  }
}

TEST(AsyncMetricsConnectionTest, InsertObjectSurvivesConnectionDestruction) {
  class SelfDestroyingConnection : public MockAsyncConnection {
   public:
    SelfDestroyingConnection(
        std::shared_ptr<storage::AsyncConnection>* holder,
        future<StatusOr<google::storage::v2::Object>> result)
        : holder_(holder), result_(std::move(result)) {}
    future<StatusOr<google::storage::v2::Object>> InsertObject(
        InsertObjectParams) override {
      auto* holder = holder_;
      future<StatusOr<google::storage::v2::Object>> r = std::move(result_);
      holder->reset();
      return r;
    }

   private:
    std::shared_ptr<storage::AsyncConnection>* holder_;
    future<StatusOr<google::storage::v2::Object>> result_;
  };

  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  promise<StatusOr<google::storage::v2::Object>> insert_p;
  std::shared_ptr<storage::AsyncConnection> conn_holder;
  auto mock = std::make_shared<SelfDestroyingConnection>(&conn_holder,
                                                         insert_p.get_future());
  conn_holder = MakeMetricsAsyncConnection(std::move(mock), harness->metrics,
                                           harness->payload_metrics);

  storage::AsyncConnection::InsertObjectParams params;
  params.payload = storage::WritePayload("hello");
  future<StatusOr<google::storage::v2::Object>> f =
      conn_holder->InsertObject(std::move(params));
  EXPECT_EQ(conn_holder, nullptr);
  insert_p.set_value(MakeNamedObject("ok"));
  ASSERT_STATUS_OK(f.get());
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  ASSERT_EQ(harness->req_payloads.size(), 1U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 5U);
}

std::unique_ptr<storage::AsyncReaderConnection> MakeReaderMock(
    std::vector<storage::AsyncReaderConnection::ReadResponse> responses) {
  auto reader = std::make_unique<MockAsyncReaderConnection>();
  if (responses.empty()) return reader;
  auto& exp = EXPECT_CALL(*reader, Read);
  for (auto& r : responses) {
    exp.WillOnce(Return(ByMove(make_ready_future(std::move(r)))));
  }
  return reader;
}

TEST(AsyncMetricsConnectionTest, PayloadMetricsOnlyStillRecordsResponseBytes) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          MakeReaderMock({storage::ReadPayload("hello"), Status{}}))))));

  auto desc_mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*desc_mock, Read)
      .WillOnce(Return(
          ByMove(MakeReaderMock({storage::ReadPayload("abc"), Status{}}))));
  EXPECT_CALL(*mock, GetBucket)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(google::storage::v2::Bucket{})))));
  EXPECT_CALL(*mock, ReadObjectRange)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(storage::ReadPayload("xy"))))));
  EXPECT_CALL(*mock, Open)
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(desc_mock))))));

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, nullptr, harness->payload_metrics);
  ASSERT_STATUS_OK(conn->GetBucket({}).get());
  StatusOr<storage::ReadPayload> range_resp = conn->ReadObjectRange({}).get();
  ASSERT_STATUS_OK(range_resp);
  EXPECT_THAT(range_resp->contents(), ElementsAre("xy"));
  StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
      conn->ReadObject({}).get();
  ASSERT_STATUS_OK(reader);
  EXPECT_THAT(
      std::get<storage::ReadPayload>((*reader)->Read().get()).contents(),
      ElementsAre("hello"));
  EXPECT_STATUS_OK(std::get<Status>((*reader)->Read().get()));

  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc =
        conn->Open({}).get();
    ASSERT_STATUS_OK(desc);
    std::unique_ptr<storage::AsyncReaderConnection> range =
        (*desc)->Read({0, 3});
    EXPECT_THAT(std::get<storage::ReadPayload>(range->Read().get()).contents(),
                ElementsAre("abc"));
    EXPECT_STATUS_OK(std::get<Status>(range->Read().get()));
  }

  EXPECT_TRUE(harness->ops.empty());
  ASSERT_EQ(harness->response_payloads.size(), 3U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 2U);
  EXPECT_EQ(harness->response_payloads[0].attrs["gcp.client.method"],
            "AsyncClient::ReadObjectRange");
  EXPECT_EQ(harness->response_payloads[1].bytes, 5U);
  EXPECT_EQ(harness->response_payloads[1].attrs["gcp.client.method"],
            "AsyncClient::ReadObject");
  EXPECT_EQ(harness->response_payloads[2].bytes, 3U);
  EXPECT_EQ(harness->response_payloads[2].attrs["gcp.client.method"],
            "AsyncClient::Open");
}

TEST(AsyncMetricsConnectionTest,
     NullPayloadMetricsStillRecordsReadObjectAndOpenOperations) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  EXPECT_CALL(*mock, ReadObjectRange)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(storage::ReadPayload("xy"))))));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          MakeReaderMock({storage::ReadPayload("hello"), Status{}}))))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(MakeReaderMock({storage::ReadPayload("part")}))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::unique_ptr<storage::AsyncReaderConnection>(nullptr))))));

  auto desc_mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*desc_mock, Read)
      .WillOnce(Return(
          ByMove(MakeReaderMock({storage::ReadPayload("abc"), Status{}}))));
  EXPECT_CALL(*mock, Open)
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(desc_mock))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(nullptr))))));

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, harness->metrics);
  ASSERT_STATUS_OK(conn->ReadObjectRange({}).get());
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(reader);
    (void)(*reader)->Read().get();
    EXPECT_STATUS_OK(std::get<Status>((*reader)->Read().get()));
  }
  // Partial ReadObject teardown with null payload_metrics preserves attrs/ctx.
  {
    future<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>> pending;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          token = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker",
                                              std::int64_t{88}));
      pending = conn->ReadObject({});
    }
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        pending.get();
    ASSERT_STATUS_OK(reader);
    (void)(*reader)->Read().get();
  }
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc =
        conn->Open({}).get();
    ASSERT_STATUS_OK(desc);
    std::unique_ptr<storage::AsyncReaderConnection> range =
        (*desc)->Read({0, 3});
    (void)range->Read().get();
    EXPECT_STATUS_OK(std::get<Status>(range->Read().get()));
  }
  // OK nullptr results with null payload_metrics record OK and skip payloads.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> r =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(*r, nullptr);
  }
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> d =
        conn->Open({}).get();
    ASSERT_STATUS_OK(d);
    EXPECT_EQ(*d, nullptr);
  }

  ASSERT_EQ(harness->ops.size(), 6U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::ReadObjectRange");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[2].op_attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(harness->ops[2].op_attrs["gcp.client.method"],
            "AsyncClient::ReadObject");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[2].op_ctx_marker, 88);
  EXPECT_EQ(harness->ops[3].op_attrs["gcp.client.method"], "AsyncClient::Open");
  EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[5].op_attrs["error.type"], "OK");
  EXPECT_TRUE(harness->response_payloads.empty());
}

TEST(AsyncMetricsConnectionTest,
     ReadObjectRangeRecordsResponseBodySizeOnSuccessOnly) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  promise<StatusOr<storage::ReadPayload>> range_promise;
  EXPECT_CALL(*mock, ReadObjectRange)
      .WillOnce(Return(ByMove(range_promise.get_future())))
      .WillOnce(Return(
          ByMove(make_ready_future(make_status_or(storage::ReadPayload{})))))
      .WillOnce(Return(ByMove(make_ready_future(StatusOr<storage::ReadPayload>(
          Status(StatusCode::kNotFound, "missing"))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  future<StatusOr<storage::ReadPayload>> range_future;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{55}));
    range_future = conn->ReadObjectRange({});
  }
  range_promise.set_value(storage::ReadPayload("range-data"));
  StatusOr<storage::ReadPayload> first = range_future.get();
  ASSERT_STATUS_OK(first);
  EXPECT_THAT(first->contents(), ElementsAre("range-data"));
  StatusOr<storage::ReadPayload> empty = conn->ReadObjectRange({}).get();
  ASSERT_STATUS_OK(empty);
  EXPECT_EQ(empty->size(), 0U);
  EXPECT_THAT(conn->ReadObjectRange({}).get(), StatusIs(StatusCode::kNotFound));

  ASSERT_EQ(harness->ops.size(), 3U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 55);
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "NOT_FOUND");

  ASSERT_EQ(harness->response_payloads.size(), 2U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 10U);
  EXPECT_EQ(harness->response_payloads[0].attrs["gcp.client.method"],
            "AsyncClient::ReadObjectRange");
  EXPECT_EQ(harness->response_payloads[0].ctx_marker, 55);
  EXPECT_EQ(harness->response_payloads[1].bytes, 0U);
}

TEST(AsyncMetricsConnectionTest, ReadObjectRecordsSuccessBytesAndContext) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto reader_mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*reader_mock, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"k", "v"}}, {}}));
  EXPECT_CALL(*reader_mock, Read)
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload("hello"))))))
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload(" world"))))))
      .WillOnce(Return(ByMove(make_ready_future(
          storage::AsyncReaderConnection::ReadResponse(Status{})))));
  promise<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>>
      open_promise;
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(open_promise.get_future())));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  future<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>>
      reader_future;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{77}));
    reader_future = conn->ReadObject({});
  }
  open_promise.set_value(
      std::unique_ptr<storage::AsyncReaderConnection>(std::move(reader_mock)));
  StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
      reader_future.get();
  ASSERT_STATUS_OK(reader);
  EXPECT_THAT((*reader)->GetRequestMetadata().headers,
              ElementsAre(Pair("k", "v")));
  EXPECT_THAT(
      std::get<storage::ReadPayload>((*reader)->Read().get()).contents(),
      ElementsAre("hello"));
  EXPECT_THAT(
      std::get<storage::ReadPayload>((*reader)->Read().get()).contents(),
      ElementsAre(" world"));
  EXPECT_STATUS_OK(std::get<Status>((*reader)->Read().get()));
  ASSERT_EQ(harness->ops.size(), 1U);
  reader->reset();

  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::ReadObject");
  EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/ReadObject");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 77);
  ASSERT_EQ(harness->response_payloads.size(), 1U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 11U);
  EXPECT_EQ(harness->response_payloads[0].ctx_marker, 77);
}

TEST(AsyncMetricsConnectionTest,
     ReadObjectEmptyOpenFailureNullptrAndStreamErrors) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(
          make_ready_future(make_status_or(MakeReaderMock({Status{}}))))))
      .WillOnce(Return(ByMove(make_ready_future(
          StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>(
              Status(StatusCode::kNotFound, "missing"))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::unique_ptr<storage::AsyncReaderConnection>(nullptr))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          MakeReaderMock({storage::ReadPayload("abc"),
                          Status(StatusCode::kUnavailable, "reset")}))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          MakeReaderMock({Status(StatusCode::kPermissionDenied, "denied")}))))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(MakeReaderMock({storage::ReadPayload("abcd")}))))))
      .WillOnce(Return(
          ByMove(make_ready_future(make_status_or(MakeReaderMock({}))))));
  EXPECT_CALL(*mock, Open)
      .WillOnce(Return(ByMove(make_ready_future(
          StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>(
              Status(StatusCode::kNotFound, "missing"))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(nullptr))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  // Empty OK reader -> OK + 0 bytes.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> r =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(r);
    EXPECT_STATUS_OK(std::get<Status>((*r)->Read().get()));
  }
  // Open failure -> NOT_FOUND, no payload.
  EXPECT_THAT(conn->ReadObject({}).get(), StatusIs(StatusCode::kNotFound));
  // OK nullptr -> OK + 0 bytes (matches WrapWriter).
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{101}));
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> r =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(*r, nullptr);
  }
  // Partial read + error -> UNAVAILABLE + 3 bytes.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> r =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(r);
    (void)(*r)->Read().get();
    EXPECT_THAT(std::get<Status>((*r)->Read().get()),
                StatusIs(StatusCode::kUnavailable));
  }
  // Zero-byte error -> PERMISSION_DENIED, no payload.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> r =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(r);
    EXPECT_THAT(std::get<Status>((*r)->Read().get()),
                StatusIs(StatusCode::kPermissionDenied));
  }
  // Closed early with 4 bytes -> OK + 4 bytes.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> r =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(r);
    (void)(*r)->Read().get();
  }
  // Closed early with 0 bytes -> OK + 0 bytes.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> r =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(r);
  }
  // Open failure & Open OK nullptr.
  EXPECT_THAT(conn->Open({}).get(), StatusIs(StatusCode::kNotFound));
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{102}));
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> d =
        conn->Open({}).get();
    ASSERT_STATUS_OK(d);
    EXPECT_EQ(*d, nullptr);
  }

  ASSERT_EQ(harness->ops.size(), 9U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "NOT_FOUND");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "PERMISSION_DENIED");
  EXPECT_EQ(harness->ops[5].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[6].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[7].op_attrs["error.type"], "NOT_FOUND");
  EXPECT_EQ(harness->ops[8].op_attrs["error.type"], "OK");

  ASSERT_EQ(harness->response_payloads.size(), 6U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 0U);
  EXPECT_EQ(harness->response_payloads[1].bytes, 0U);
  EXPECT_EQ(harness->response_payloads[1].attrs["gcp.storage.operation"],
            "ReadObject");
  EXPECT_EQ(harness->response_payloads[1].attrs["gcp.client.method"],
            "AsyncClient::ReadObject");
  EXPECT_EQ(harness->response_payloads[1].ctx_marker, 101);
  EXPECT_EQ(harness->response_payloads[2].bytes, 3U);
  EXPECT_EQ(harness->response_payloads[3].bytes, 4U);
  EXPECT_EQ(harness->response_payloads[4].bytes, 0U);
  EXPECT_EQ(harness->response_payloads[5].bytes, 0U);
  EXPECT_EQ(harness->response_payloads[5].attrs["gcp.storage.operation"],
            "ReadObject");
  EXPECT_EQ(harness->response_payloads[5].attrs["gcp.client.method"],
            "AsyncClient::Open");
  EXPECT_EQ(harness->response_payloads[5].ctx_marker, 102);
}

TEST(AsyncMetricsConnectionTest,
     OpenRecordsAggregatedBytesAndContextAcrossRangeReads) {
  struct TestOption {
    using Type = int;
  };
  using ReadParams = storage::ObjectDescriptorConnection::ReadParams;
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto desc_mock = std::make_shared<MockAsyncObjectDescriptorConnection>();

  EXPECT_CALL(*desc_mock, options)
      .WillOnce(Return(Options{}.set<TestOption>(3)));
  EXPECT_CALL(*desc_mock, metadata)
      .WillOnce(Return(MakeNamedObject("test-object")));
  EXPECT_CALL(*desc_mock, MakeSubsequentStream).Times(1);
  EXPECT_CALL(*desc_mock, IsOpen).WillOnce(Return(true));

  auto range1 = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*range1, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"h", "1"}}, {}}));
  EXPECT_CALL(*range1, Read)
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload("12345"))))))
      .WillOnce(Return(ByMove(make_ready_future(
          storage::AsyncReaderConnection::ReadResponse(Status{})))));

  EXPECT_CALL(*desc_mock, Read(AllOf(Field(&ReadParams::start, 0),
                                     Field(&ReadParams::length, 5))))
      .WillOnce(Return(ByMove(std::move(range1))));
  EXPECT_CALL(*desc_mock, Read(AllOf(Field(&ReadParams::start, 5),
                                     Field(&ReadParams::length, 5))))
      .WillOnce(Return(
          ByMove(MakeReaderMock({storage::ReadPayload("67"),
                                 storage::ReadPayload("890"), Status{}}))));
  EXPECT_CALL(*desc_mock, Read(AllOf(Field(&ReadParams::start, 10),
                                     Field(&ReadParams::length, 5))))
      .WillOnce(Return(
          ByMove(std::unique_ptr<storage::AsyncReaderConnection>(nullptr))));

  promise<StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>>
      open_promise;
  EXPECT_CALL(*mock, Open).WillOnce(Return(ByMove(open_promise.get_future())));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  future<StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>>
      open_future;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{99}));
    open_future = conn->Open({});
  }
  open_promise.set_value(
      std::shared_ptr<storage::ObjectDescriptorConnection>(desc_mock));
  StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc =
      open_future.get();
  ASSERT_STATUS_OK(desc);
  EXPECT_EQ((*desc)->options().get<TestOption>(), 3);
  EXPECT_EQ((*desc)->metadata()->name(), "test-object");
  (*desc)->MakeSubsequentStream();
  EXPECT_TRUE((*desc)->IsOpen());

  std::unique_ptr<storage::AsyncReaderConnection> r1 = (*desc)->Read({0, 5});
  std::unique_ptr<storage::AsyncReaderConnection> r2 = (*desc)->Read({5, 5});
  EXPECT_EQ((*desc)->Read({10, 5}), nullptr);

  EXPECT_THAT(r1->GetRequestMetadata().headers, ElementsAre(Pair("h", "1")));
  EXPECT_THAT(std::get<storage::ReadPayload>(r1->Read().get()).contents(),
              ElementsAre("12345"));
  EXPECT_STATUS_OK(std::get<Status>(r1->Read().get()));
  r1.reset();

  // Drop descriptor before finishing r2: metrics wait until r2 completes.
  desc->reset();
  EXPECT_TRUE(harness->ops.empty());

  EXPECT_THAT(std::get<storage::ReadPayload>(r2->Read().get()).contents(),
              ElementsAre("67"));
  EXPECT_THAT(std::get<storage::ReadPayload>(r2->Read().get()).contents(),
              ElementsAre("890"));
  EXPECT_STATUS_OK(std::get<Status>(r2->Read().get()));
  r2.reset();

  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"], "AsyncClient::Open");
  EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/BidiReadObject");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 99);
  EXPECT_EQ(harness->ops[0].dur_ctx_marker, 99);
  ASSERT_EQ(harness->response_payloads.size(), 1U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 10U);
  EXPECT_EQ(harness->response_payloads[0].attrs["gcp.storage.operation"],
            "ReadObject");
  EXPECT_EQ(harness->response_payloads[0].ctx_marker, 99);
}

TEST(AsyncMetricsConnectionTest,
     OpenHealthyEmptyAndRangeErrorsAndAbandonedRanges) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  // 1. Healthy teardown with no reads -> OK + 0 bytes.
  auto desc_empty = std::make_shared<MockAsyncObjectDescriptorConnection>();
  // 2. Empty range read -> OK + 0 bytes.
  auto desc_zero = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*desc_zero, Read)
      .WillOnce(Return(ByMove(MakeReaderMock({Status{}}))));
  // 3. Range errors -> UNAVAILABLE (first error), not emitted until teardown.
  auto desc_err = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*desc_err, Read)
      .WillOnce(Return(
          ByMove(MakeReaderMock({storage::ReadPayload("hello"), Status{}}))))
      .WillOnce(Return(
          ByMove(MakeReaderMock({Status(StatusCode::kUnavailable, "first")}))))
      .WillOnce(Return(
          ByMove(MakeReaderMock({Status(StatusCode::kInternal, "second")}))));
  // 4. Single range fails with 0 bytes -> omits response.body.size.
  auto desc_err0 = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*desc_err0, Read)
      .WillOnce(Return(ByMove(
          MakeReaderMock({Status(StatusCode::kPermissionDenied, "denied")}))));
  // 5. Range reader closed early after partial read -> OK + 3 bytes.
  auto desc_abandoned = std::make_shared<MockAsyncObjectDescriptorConnection>();
  EXPECT_CALL(*desc_abandoned, Read)
      .WillOnce(Return(ByMove(MakeReaderMock({storage::ReadPayload("abc")}))));

  EXPECT_CALL(*mock, Open)
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(desc_empty))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(desc_zero))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(desc_err))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(desc_err0))))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::shared_ptr<storage::ObjectDescriptorConnection>(
              desc_abandoned))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> d =
        conn->Open({}).get();
    ASSERT_STATUS_OK(d);
  }
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> d =
        conn->Open({}).get();
    ASSERT_STATUS_OK(d);
    EXPECT_STATUS_OK(std::get<Status>((*d)->Read({0, 0})->Read().get()));
  }
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> d =
        conn->Open({}).get();
    ASSERT_STATUS_OK(d);
    std::unique_ptr<storage::AsyncReaderConnection> r1 = (*d)->Read({0, 5});
    (void)r1->Read().get();
    EXPECT_STATUS_OK(std::get<Status>(r1->Read().get()));
    std::unique_ptr<storage::AsyncReaderConnection> r2 = (*d)->Read({5, 5});
    EXPECT_THAT(std::get<Status>(r2->Read().get()),
                StatusIs(StatusCode::kUnavailable));
    // Must not emit Open metrics before teardown.
    EXPECT_EQ(harness->ops.size(), 2U);
    std::unique_ptr<storage::AsyncReaderConnection> r3 = (*d)->Read({10, 5});
    EXPECT_THAT(std::get<Status>(r3->Read().get()),
                StatusIs(StatusCode::kInternal));
  }
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> d =
        conn->Open({}).get();
    ASSERT_STATUS_OK(d);
    EXPECT_THAT(std::get<Status>((*d)->Read({0, 5})->Read().get()),
                StatusIs(StatusCode::kPermissionDenied));
  }
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> d =
        conn->Open({}).get();
    ASSERT_STATUS_OK(d);
    std::unique_ptr<storage::AsyncReaderConnection> r = (*d)->Read({0, 5});
    (void)r->Read().get();
    // Closed early without reading terminal Status -> OK on teardown.
  }

  ASSERT_EQ(harness->ops.size(), 5U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "PERMISSION_DENIED");
  EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "OK");

  ASSERT_EQ(harness->response_payloads.size(), 4U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 0U);
  EXPECT_EQ(harness->response_payloads[1].bytes, 0U);
  EXPECT_EQ(harness->response_payloads[2].bytes, 5U);
  EXPECT_EQ(harness->response_payloads[3].bytes, 3U);
}

TEST(AsyncMetricsConnectionTest,
     CancelDrainedChunksDoNotInflateResponseBodySize) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();

  // ReadObject: pre-cancel in-flight read counts; post-cancel drain excluded;
  // buffered Status{} after Cancel() records OK.
  promise<storage::AsyncReaderConnection::ReadResponse> in_flight_read;
  auto reader_mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*reader_mock, Cancel).Times(1);
  EXPECT_CALL(*reader_mock, Read)
      .WillOnce(Return(ByMove(in_flight_read.get_future())))
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload("drained-after-cancel"))))))
      .WillOnce(Return(ByMove(make_ready_future(
          storage::AsyncReaderConnection::ReadResponse(Status{})))));
  auto empty_cancel_mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*empty_cancel_mock, Cancel).Times(1);
  EXPECT_CALL(*empty_cancel_mock, Read)
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload(""))))))
      .WillOnce(Return(ByMove(make_ready_future(
          storage::AsyncReaderConnection::ReadResponse(Status{})))));
  auto err_cancel_mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*err_cancel_mock, Cancel).Times(1);
  EXPECT_CALL(*err_cancel_mock, Read)
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload("hi"))))))
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload("drained"))))))
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              Status(StatusCode::kUnavailable, "reset"))))));
  promise<storage::AsyncReaderConnection::ReadResponse> in_flight_cancel;
  auto in_flight_cancel_mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*in_flight_cancel_mock, Cancel).Times(1);
  EXPECT_CALL(*in_flight_cancel_mock, Read)
      .WillOnce(Return(ByMove(in_flight_cancel.get_future())));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
              std::move(reader_mock)))))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
              std::move(empty_cancel_mock)))))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
              std::move(err_cancel_mock)))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(MakeReaderMock(
          {Status(StatusCode::kCancelled, "external cancel")}))))))
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
              std::move(in_flight_cancel_mock)))))));

  // Open: one cancelled range + one uncancelled sibling range.
  auto desc_mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  auto range_mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*range_mock, Cancel).Times(1);
  EXPECT_CALL(*range_mock, Read)
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload("ab"))))))
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload("drained-range-chunk"))))))
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              Status(StatusCode::kCancelled, "cancelled"))))));
  EXPECT_CALL(*desc_mock, Read)
      .WillOnce(Return(ByMove(std::move(range_mock))))
      .WillOnce(Return(
          ByMove(MakeReaderMock({storage::ReadPayload("xyz"), Status{}}))));
  EXPECT_CALL(*mock, Open)
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(desc_mock))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(reader);
    future<storage::AsyncReaderConnection::ReadResponse> pending =
        (*reader)->Read();
    (*reader)->Cancel();
    in_flight_read.set_value(storage::ReadPayload("1234"));
    EXPECT_THAT(std::get<storage::ReadPayload>(pending.get()).contents(),
                ElementsAre("1234"));
    (void)(*reader)->Read().get();
    // Underlying returns buffered OK; user-initiated early close records OK.
    EXPECT_STATUS_OK(std::get<Status>((*reader)->Read().get()));
  }
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc =
        conn->Open({}).get();
    ASSERT_STATUS_OK(desc);
    std::unique_ptr<storage::AsyncReaderConnection> range =
        (*desc)->Read({0, 5});
    std::unique_ptr<storage::AsyncReaderConnection> sibling =
        (*desc)->Read({5, 3});
    (void)range->Read().get();
    range->Cancel();
    (void)range->Read().get();
    EXPECT_THAT(std::get<Status>(range->Read().get()),
                StatusIs(StatusCode::kCancelled));
    EXPECT_THAT(
        std::get<storage::ReadPayload>(sibling->Read().get()).contents(),
        ElementsAre("xyz"));
    EXPECT_STATUS_OK(std::get<Status>(sibling->Read().get()));
  }
  // Cancel + empty drained chunk + Status{} stays OK.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(reader);
    (*reader)->Cancel();
    (void)(*reader)->Read().get();
    EXPECT_STATUS_OK(std::get<Status>((*reader)->Read().get()));
  }
  // Cancel + non-empty drained chunk + non-OK status preserves UNAVAILABLE.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(reader);
    (void)(*reader)->Read().get();
    (*reader)->Cancel();
    (void)(*reader)->Read().get();
    EXPECT_THAT(std::get<Status>((*reader)->Read().get()),
                StatusIs(StatusCode::kUnavailable));
  }

  // Uncancelled stream returning kCancelled preserves CANCELLED.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(reader);
    EXPECT_THAT(std::get<Status>((*reader)->Read().get()),
                StatusIs(StatusCode::kCancelled));
  }

  // In-flight Read() completed with kCancelled after Cancel() records OK.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(reader);
    future<storage::AsyncReaderConnection::ReadResponse> pending =
        (*reader)->Read();
    (*reader)->Cancel();
    in_flight_cancel.set_value(
        Status(StatusCode::kCancelled, "cancelled in flight"));
    EXPECT_THAT(std::get<Status>(pending.get()),
                StatusIs(StatusCode::kCancelled));
  }

  ASSERT_EQ(harness->ops.size(), 6U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->ops[4].op_attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->ops[5].op_attrs["error.type"], "OK");
  ASSERT_EQ(harness->response_payloads.size(), 5U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 4U);
  EXPECT_EQ(harness->response_payloads[1].bytes, 5U);
  EXPECT_EQ(harness->response_payloads[2].bytes, 0U);
  EXPECT_EQ(harness->response_payloads[3].bytes, 2U);
  EXPECT_EQ(harness->response_payloads[4].bytes, 0U);
}

TEST(AsyncMetricsConnectionTest,
     ReadObjectDestroyedWithPendingReadRecordsWhenReadCompletes) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto reader_mock = std::make_unique<MockAsyncReaderConnection>();
  promise<storage::AsyncReaderConnection::ReadResponse> read_promise;
  EXPECT_CALL(*reader_mock, Read)
      .WillOnce(Return(ByMove(read_promise.get_future())));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
              std::move(reader_mock)))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
      conn->ReadObject({}).get();
  ASSERT_STATUS_OK(reader);
  future<storage::AsyncReaderConnection::ReadResponse> pending =
      (*reader)->Read();
  reader->reset();
  EXPECT_TRUE(harness->ops.empty());

  read_promise.set_value(Status{});
  EXPECT_STATUS_OK(std::get<Status>(pending.get()));
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  ASSERT_EQ(harness->response_payloads.size(), 1U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 0U);
}

TEST(AsyncMetricsConnectionTest,
     ReadObjectDuplicateTerminalStatusAndTeardownOrder) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  std::vector<std::string> events;
  class OrderingReader : public MockAsyncReaderConnection {
   public:
    OrderingReader(std::vector<std::string>* events,
                   MetricsHarness const* harness)
        : events_(events), harness_(harness) {}
    ~OrderingReader() override {
      if (harness_->ops.empty() && harness_->response_payloads.empty()) {
        events_->emplace_back("impl_destroyed_before_metrics");
      }
    }

   private:
    std::vector<std::string>* events_;
    MetricsHarness const* harness_;
  };
  auto ordering_reader =
      std::make_unique<OrderingReader>(&events, harness.get());
  EXPECT_CALL(*ordering_reader, Read)
      .WillOnce(Return(
          ByMove(make_ready_future(storage::AsyncReaderConnection::ReadResponse(
              storage::ReadPayload("xy"))))));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
              std::move(ordering_reader)))))))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(MakeReaderMock(
          {storage::ReadPayload("abc"), Status{}, Status{}}))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  // 1. Destroying reader destroys impl_ before control_ records teardown.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(reader);
    (void)(*reader)->Read().get();
  }
  EXPECT_THAT(events, ElementsAre("impl_destroyed_before_metrics"));
  // 2. Calling Read() again after a terminal Status records payload only once.
  {
    StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> reader =
        conn->ReadObject({}).get();
    ASSERT_STATUS_OK(reader);
    (void)(*reader)->Read().get();
    EXPECT_STATUS_OK(std::get<Status>((*reader)->Read().get()));
    EXPECT_STATUS_OK(std::get<Status>((*reader)->Read().get()));
  }
  ASSERT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");
  ASSERT_EQ(harness->response_payloads.size(), 2U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 2U);
  EXPECT_EQ(harness->response_payloads[1].bytes, 3U);
}

TEST(AsyncMetricsConnectionTest, OpenDescriptorDestroyedBeforeTeardownMetrics) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  std::vector<std::string> events;
  class OrderingDescriptor : public MockAsyncObjectDescriptorConnection {
   public:
    OrderingDescriptor(std::vector<std::string>* events,
                       MetricsHarness const* harness)
        : events_(events), harness_(harness) {}
    ~OrderingDescriptor() override {
      if (harness_->ops.empty() && harness_->response_payloads.empty()) {
        events_->emplace_back("impl_destroyed_before_metrics");
      }
    }

   private:
    std::vector<std::string>* events_;
    MetricsHarness const* harness_;
  };
  auto ordering_desc =
      std::make_shared<OrderingDescriptor>(&events, harness.get());
  EXPECT_CALL(*ordering_desc, Read)
      .WillOnce(Return(
          ByMove(MakeReaderMock({storage::ReadPayload("ab"), Status{}}))));
  EXPECT_CALL(*mock, Open)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::shared_ptr<storage::ObjectDescriptorConnection>(
              std::move(ordering_desc)))))));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc =
        conn->Open({}).get();
    ASSERT_STATUS_OK(desc);
    std::unique_ptr<storage::AsyncReaderConnection> range = (*desc)->Read({});
    (void)range->Read().get();
    EXPECT_STATUS_OK(std::get<Status>(range->Read().get()));
  }
  EXPECT_THAT(events, ElementsAre("impl_destroyed_before_metrics"));
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
  ASSERT_EQ(harness->response_payloads.size(), 1U);
  EXPECT_EQ(harness->response_payloads[0].bytes, 2U);
}

#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
TEST(AsyncMetricsConnectionTest,
     BrokenTerminalOpPromiseWhileInFlightRecordsCancelled) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto finalize_p =
      std::make_unique<promise<StatusOr<google::storage::v2::Object>>>();
  auto close_p = std::make_unique<promise<Status>>();
  auto w1 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w1, Finalize).WillOnce(Return(ByMove(finalize_p->get_future())));
  auto w2 = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*w2, Close).WillOnce(Return(ByMove(close_p->get_future())));
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(w1)))
      .WillOnce(ReturnWriter(std::move(w2)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  {
    auto w = conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(w);
    std::string observed;
    future<void> done =
        (*w)->Finalize(storage::WritePayload("ab"))
            .then([&](future<StatusOr<google::storage::v2::Object>> f) {
              if (harness->ops.size() == 1U) {
                observed = harness->ops[0].op_attrs["error.type"];
              }
              EXPECT_THROW((void)f.get(), std::future_error);
            });
    w->reset();
    finalize_p.reset();
    done.get();
    EXPECT_EQ(observed, "CANCELLED");
  }
  {
    auto w = conn->StartUnbufferedUpload({}).get();
    ASSERT_STATUS_OK(w);
    std::string observed;
    future<void> done =
        (*w)->Close(storage::WritePayload("cd")).then([&](future<Status> f) {
          if (harness->ops.size() == 2U) {
            observed = harness->ops[1].op_attrs["error.type"];
          }
          EXPECT_THROW((void)f.get(), std::future_error);
        });
    w->reset();
    close_p.reset();
    done.get();
    EXPECT_EQ(observed, "CANCELLED");
  }
  ASSERT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "CANCELLED");
  EXPECT_TRUE(harness->req_payloads.empty());
}

TEST(AsyncMetricsConnectionTest,
     ReadObjectOpenAndRangeBrokenPromisesRecordCancelledBeforeDownstream) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto read_p = std::make_unique<
      promise<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>>>();
  auto open_p = std::make_unique<promise<
      StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>>>();
  auto range_p = std::make_unique<promise<StatusOr<storage::ReadPayload>>>();
  auto desc_mock = std::make_shared<MockAsyncObjectDescriptorConnection>();
  auto range_read_p =
      std::make_unique<promise<storage::AsyncReaderConnection::ReadResponse>>();
  auto range_mock = std::make_unique<MockAsyncReaderConnection>();
  EXPECT_CALL(*range_mock, Read)
      .WillOnce(Return(ByMove(range_read_p->get_future())));
  EXPECT_CALL(*desc_mock, Read).WillOnce(Return(ByMove(std::move(range_mock))));

  EXPECT_CALL(*mock, ReadObject).WillOnce(Return(ByMove(read_p->get_future())));
  EXPECT_CALL(*mock, Open)
      .WillOnce(Return(ByMove(open_p->get_future())))
      .WillOnce(Return(ByMove(make_ready_future(make_status_or(
          std::shared_ptr<storage::ObjectDescriptorConnection>(desc_mock))))));
  EXPECT_CALL(*mock, ReadObjectRange)
      .WillOnce(Return(ByMove(range_p->get_future())));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  future<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>> read_fut =
      conn->ReadObject({});
  future<StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>>
      open_fut = conn->Open({});
  std::size_t range_ops_at_downstream = 0;
  future<void> range_done = conn->ReadObjectRange({}).then(
      [&](future<StatusOr<storage::ReadPayload>> f) {
        range_ops_at_downstream = harness->ops.size();
        EXPECT_THROW((void)f.get(), std::future_error);
      });

  read_p.reset();
  open_p.reset();
  EXPECT_THROW((void)read_fut.get(), std::future_error);
  EXPECT_THROW((void)open_fut.get(), std::future_error);
  range_p.reset();
  range_done.get();
  EXPECT_EQ(range_ops_at_downstream, 3U);

  // Broken Read() promise on a descriptor range reader records CANCELLED.
  {
    StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>> desc =
        conn->Open({}).get();
    ASSERT_STATUS_OK(desc);
    std::unique_ptr<storage::AsyncReaderConnection> r = (*desc)->Read({0, 5});
    future<storage::AsyncReaderConnection::ReadResponse> rf = r->Read();
    range_read_p.reset();
    EXPECT_THROW((void)rf.get(), std::future_error);
  }

  ASSERT_EQ(harness->ops.size(), 4U);
  for (std::size_t i = 0; i < 4U; ++i) {
    EXPECT_EQ(harness->ops[i].op_attrs["error.type"], "CANCELLED");
  }
  EXPECT_TRUE(harness->response_payloads.empty());
}

TEST(AsyncMetricsConnectionTest,
     AppendableUploadAndRewriteBrokenPromisesRecordCancelledBeforeDownstream) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto start_p = std::make_unique<
      promise<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>>();
  auto resume_p = std::make_unique<
      promise<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>>();
  auto iterate_p = std::make_unique<
      promise<StatusOr<google::storage::v2::RewriteResponse>>>();
  auto rewriter_mock = std::make_shared<MockAsyncRewriterConnection>();
  EXPECT_CALL(*rewriter_mock, Iterate)
      .WillOnce(Return(ByMove(iterate_p->get_future())));
  EXPECT_CALL(*mock, StartAppendableObjectUpload)
      .WillOnce(Return(ByMove(start_p->get_future())));
  EXPECT_CALL(*mock, ResumeAppendableObjectUpload)
      .WillOnce(Return(ByMove(resume_p->get_future())));
  EXPECT_CALL(*mock, RewriteObject).WillOnce(Return(rewriter_mock));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);

  google::storage::v2::BidiWriteObjectRequest start_req;
  SetMutableContent(*start_req.mutable_checksummed_data(), ContentType("lost"));
  std::size_t start_ops_at_downstream = 0;
  future<void> start_done =
      conn->StartAppendableObjectUpload({std::move(start_req), {}})
          .then([&](future<
                    StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
                        f) {
            start_ops_at_downstream = harness->ops.size();
            EXPECT_THROW((void)f.get(), std::future_error);
          });
  start_p.reset();
  start_done.get();
  EXPECT_EQ(start_ops_at_downstream, 1U);

  std::size_t resume_ops_at_downstream = 0;
  future<void> resume_done = conn->ResumeAppendableObjectUpload({}).then(
      [&](future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>> f) {
        resume_ops_at_downstream = harness->ops.size();
        EXPECT_THROW((void)f.get(), std::future_error);
      });
  resume_p.reset();
  resume_done.get();
  EXPECT_EQ(resume_ops_at_downstream, 2U);

  std::shared_ptr<storage::AsyncRewriterConnection> rewriter =
      conn->RewriteObject({});
  ASSERT_NE(rewriter, nullptr);
  std::size_t iterate_ops_at_downstream = 0;
  future<void> iterate_done = rewriter->Iterate().then(
      [&](future<StatusOr<google::storage::v2::RewriteResponse>> f) {
        iterate_ops_at_downstream = harness->ops.size();
        EXPECT_THROW((void)f.get(), std::future_error);
      });
  iterate_p.reset();
  iterate_done.get();
  EXPECT_EQ(iterate_ops_at_downstream, 3U);

  ASSERT_EQ(harness->ops.size(), 3U);
  std::size_t idx = 0;
  for (RecordedOp const& op : harness->ops) {
    SCOPED_TRACE(idx++);
    EXPECT_EQ(op.op_attrs.at("error.type"), "CANCELLED");
  }
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::StartAppendableObjectUpload");
  EXPECT_EQ(harness->ops[1].op_attrs["gcp.client.method"],
            "AsyncClient::ResumeAppendableObjectUpload");
  EXPECT_EQ(harness->ops[2].op_attrs["gcp.client.method"],
            "AsyncClient::StartRewrite");
  EXPECT_TRUE(harness->req_payloads.empty());
  EXPECT_TRUE(harness->response_payloads.empty());
}

TEST(AsyncMetricsConnectionTest,
     BrokenPendingFlushPromiseCancelsInFlightTokenBeforeDownstream) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  auto raw_writer = std::make_unique<MockAsyncWriterConnection>();
  google::storage::v2::Object open_obj;
  open_obj.set_name("broken-flush-obj");
  EXPECT_CALL(*raw_writer, PersistedState).WillRepeatedly(Return(open_obj));
  auto flush_p = std::make_unique<promise<Status>>();
  EXPECT_CALL(*raw_writer, Flush)
      .WillOnce(Return(ByMove(flush_p->get_future())));
  EXPECT_CALL(*raw_writer, Close)
      .WillOnce(Return(ByMove(make_ready_future(Status{}))));
  EXPECT_CALL(*mock, StartAppendableObjectUpload)
      .WillOnce(ReturnWriter(std::move(raw_writer)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
      conn->StartAppendableObjectUpload({}).get();
  ASSERT_STATUS_OK(writer);

  future<Status> pending_flush =
      (*writer)->Flush(storage::WritePayload("dropped"));
  ASSERT_STATUS_OK((*writer)->Close(storage::WritePayload("ok")).get());
  EXPECT_TRUE(harness->req_payloads.empty());

  std::size_t payloads_at_downstream = 0;
  future<void> downstream = pending_flush.then([&](future<Status> f) {
    payloads_at_downstream = harness->req_payloads.size();
    EXPECT_THROW((void)f.get(), std::future_error);
  });
  flush_p.reset();
  downstream.get();

  EXPECT_EQ(payloads_at_downstream, 1U);
  ASSERT_EQ(harness->req_payloads.size(), 1U);
  EXPECT_EQ(harness->req_payloads[0].bytes, 2U);
}
#endif  // GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS

/// @test Characterizes `AsyncMetricsWriterConnection` over a real
/// `AsyncWriterConnectionImpl` when a caller triggers a locally rejected
/// overlapping `Flush()` during an in-flight `Write()` and then recovers with a
/// second `Write()` and `Finalize()`. `AsyncMetricsWriterConnection::Flush()`
/// calls `EndInFlightWrite(status, ...)` on any non-OK status, so the rejection
/// latches `FAILED_PRECONDITION` and later writes record no payload size.
TEST(AsyncMetricsConnectionTest,
     UnbufferedOverlapFlushRejectionLatchesMetricsAndDropsLaterBytes) {
  using MockStream = ::google::cloud::mocks::MockAsyncStreamingReadWriteRpc<
      google::storage::v2::BidiWriteObjectRequest,
      google::storage::v2::BidiWriteObjectResponse>;

  google::cloud::testing_util::AsyncSequencer<bool> sequencer;
  auto stream = std::make_unique<MockStream>();
  EXPECT_CALL(*stream, Cancel).Times(1);
  EXPECT_CALL(*stream, Write)
      .WillOnce(
          [&](google::storage::v2::BidiWriteObjectRequest const&,
              grpc::WriteOptions) { return sequencer.PushBack("Write1"); })
      .WillOnce(
          [&](google::storage::v2::BidiWriteObjectRequest const&,
              grpc::WriteOptions) { return sequencer.PushBack("Write2"); })
      .WillOnce(
          [&](google::storage::v2::BidiWriteObjectRequest const&,
              grpc::WriteOptions) { return sequencer.PushBack("Write3"); });
  EXPECT_CALL(*stream, Read)
      .WillOnce([&] {
        return sequencer.PushBack("Read1").then([](future<bool> f) {
          f.get();
          google::storage::v2::BidiWriteObjectResponse response;
          response.mutable_resource()->set_bucket(
              "projects/_/buckets/test-bucket");
          response.mutable_resource()->set_name("test-object");
          response.mutable_resource()->set_size(9);
          return std::make_optional(std::move(response));
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("Read2").then([](future<bool> f) {
          f.get();
          return std::optional<google::storage::v2::BidiWriteObjectResponse>();
        });
      });
  EXPECT_CALL(*stream, Finish).WillOnce([&] {
    return sequencer.PushBack("Finish").then([](future<bool> f) {
      return f.get() ? Status{} : Status(StatusCode::kInternal, "fail");
    });
  });

  google::storage::v2::BidiWriteObjectRequest request;
  request.set_upload_id("test-upload-id");
  auto impl = std::make_unique<AsyncWriterConnectionImpl>(
      google::cloud::internal::MakeImmutableOptions(Options{}),
      std::move(request), std::move(stream),
      std::shared_ptr<storage::internal::HashFunction>(
          storage::internal::CreateNullHashFunction()),
      /*persisted_size=*/0);

  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(ReturnWriter(std::move(impl)));

  std::shared_ptr<storage::AsyncConnection> conn = MakeMetricsAsyncConnection(
      mock, harness->metrics, harness->payload_metrics);
  StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> writer =
      conn->StartUnbufferedUpload({}).get();
  ASSERT_STATUS_OK(writer);

  future<Status> write1 = (*writer)->Write(storage::WritePayload("aaaa"));
  ASSERT_FALSE(sequencer.empty()) << "Missing RPC: Write1";
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write1");

  future<Status> overlap_flush = (*writer)->Flush(storage::WritePayload{});
  ASSERT_TRUE(overlap_flush.is_ready());
  EXPECT_THAT(overlap_flush.get(), StatusIs(StatusCode::kFailedPrecondition));

  next.first.set_value(true);
  ASSERT_TRUE(write1.is_ready());
  EXPECT_STATUS_OK(write1.get());

  future<Status> write2 = (*writer)->Write(storage::WritePayload("bbb"));
  ASSERT_FALSE(sequencer.empty()) << "Missing RPC: Write2";
  next = sequencer.PopFrontWithName();
  ASSERT_EQ(next.second, "Write2");
  next.first.set_value(true);
  ASSERT_TRUE(write2.is_ready());
  EXPECT_STATUS_OK(write2.get());

  future<StatusOr<google::storage::v2::Object>> finalized =
      (*writer)->Finalize(storage::WritePayload("cc"));
  for (std::string_view const step : {"Write3", "Read1", "Read2", "Finish"}) {
    ASSERT_FALSE(sequencer.empty()) << "Missing RPC: " << step;
    next = sequencer.PopFrontWithName();
    ASSERT_EQ(next.second, step);
    next.first.set_value(true);
  }
  ASSERT_TRUE(finalized.is_ready());
  EXPECT_STATUS_OK(finalized.get());

  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "FAILED_PRECONDITION");
  // `EndInFlightWrite(FAILED_PRECONDITION, ...)` ran before `write1`,
  // `write2`, or `Finalize()` added bytes, so no request payload size is
  // recorded.
  EXPECT_TRUE(harness->req_payloads.empty());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

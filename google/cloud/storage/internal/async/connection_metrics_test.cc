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
#include "google/cloud/storage/async/connection.h"
#include "google/cloud/storage/async/object_descriptor_connection.h"
#include "google/cloud/storage/async/object_responses.h"
#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/async/rewriter_connection.h"
#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/internal/async/operation_metrics_state.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/mocks/mock_async_connection.h"
#include "google/cloud/storage/mocks/mock_async_object_descriptor_connection.h"
#include "google/cloud/storage/mocks/mock_async_reader_connection.h"
#include "google/cloud/storage/mocks/mock_async_rewriter_connection.h"
#include "google/cloud/storage/mocks/mock_async_writer_connection.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/storage/v2/storage.pb.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/attribute_value.h>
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
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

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
using ::testing::ByMove;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::Return;

using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;
using HistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

std::map<std::string, std::string> ExtractStringAttrs(
    opentelemetry::common::KeyValueIterable const& iterable) {
  std::map<std::string, std::string> result;
  iterable.ForEachKeyValue(
      [&](opentelemetry::nostd::string_view key,
          opentelemetry::common::AttributeValue value) noexcept {
        if (auto const* sv =
                opentelemetry::nostd::get_if<opentelemetry::nostd::string_view>(
                    &value)) {
          result.emplace(std::string(key.data(), key.size()),
                         std::string(sv->data(), sv->size()));
        }
        return true;
      });
  return result;
}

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

struct MetricsHarness {
  std::shared_ptr<OperationMetrics> metrics;
  std::vector<RecordedOp> ops;
};

std::unique_ptr<MetricsHarness> MakeHarness() {
  auto harness = std::make_unique<MetricsHarness>();
  MetricsHarness* h = harness.get();

  auto ops_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, _, _))
      .WillRepeatedly([h](std::uint64_t,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        h->ops.push_back({ExtractStringAttrs(kv), {}, ExtractMarker(ctx), 0});
      });

  auto dur_hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*dur_hist, Record(Ge(0.0), _, _))
      .WillRepeatedly([h](double,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        ASSERT_FALSE(h->ops.empty());
        h->ops.back().dur_attrs = ExtractStringAttrs(kv);
        h->ops.back().dur_ctx_marker = ExtractMarker(ctx);
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateUInt64Counter(Eq("gcp.storage.client.operations"),
                                          _, Eq("{operation}")))
      .WillOnce(Return(ByMove(CounterPtr(ops_counter.release()))));
  EXPECT_CALL(*meter, CreateDoubleHistogram(Eq("gcp.client.request.duration"),
                                            _, Eq("s")))
      .WillOnce(Return(ByMove(HistPtr(dur_hist.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));

  harness->metrics = std::make_shared<OperationMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "storage.googleapis.com", "grpc");
  return harness;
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

TEST(AsyncMetricsConnectionTest, AsyncOperationStateLifecycle) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();

  // 1. Abandoned state without SetTeardownOk records CANCELLED.
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{11}));
    AsyncOperationState state(harness->metrics, "GetBucket",
                              "AsyncClient::GetBucket",
                              "google.storage.v2.Storage/GetBucket");
    (void)state;
  }
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 11);
  EXPECT_EQ(harness->ops[0].dur_ctx_marker, 11);

  // 2. SetTeardownOk + ObserveError(OK) records OK on destruction.
  {
    AsyncOperationState state(harness->metrics, "ReadObject",
                              "AsyncClient::Open",
                              "google.storage.v2.Storage/BidiReadObject");
    state.SetTeardownOk();
    state.ObserveError(Status{});
  }
  ASSERT_EQ(harness->ops.size(), 2U);
  EXPECT_EQ(harness->ops[1].op_attrs["error.type"], "OK");

  // 3. SetTeardownOk + ObserveError records the first non-OK error on teardown.
  {
    AsyncOperationState state(harness->metrics, "ReadObject",
                              "AsyncClient::Open",
                              "google.storage.v2.Storage/BidiReadObject");
    state.SetTeardownOk();
    state.ObserveError(Status(StatusCode::kUnavailable, "first"));
    state.ObserveError(Status(StatusCode::kInternal, "second"));
  }
  ASSERT_EQ(harness->ops.size(), 3U);
  EXPECT_EQ(harness->ops[2].op_attrs["error.type"], "UNAVAILABLE");

  // 4. RecordOnce is idempotent and suppresses destructor fallback.
  {
    AsyncOperationState state(harness->metrics, "WriteObject",
                              "AsyncClient::InsertObject",
                              "google.storage.v2.Storage/WriteObject");
    state.RecordOnce(Status(StatusCode::kAborted, "first"));
    state.RecordOnce(Status{});
  }
  ASSERT_EQ(harness->ops.size(), 4U);
  EXPECT_EQ(harness->ops[3].op_attrs["error.type"], "ABORTED");
}

TEST(AsyncMetricsConnectionTest, ForwardsStreamingMethodsUnchangedForNow) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_CALL(*mock, Open)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::shared_ptr<storage::ObjectDescriptorConnection>(
              std::make_shared<MockAsyncObjectDescriptorConnection>()))))));
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncReaderConnection>(
              std::make_unique<MockAsyncReaderConnection>()))))));
  EXPECT_CALL(*mock, StartAppendableObjectUpload)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
              std::make_unique<MockAsyncWriterConnection>()))))));
  EXPECT_CALL(*mock, ResumeAppendableObjectUpload)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
              std::make_unique<MockAsyncWriterConnection>()))))));
  EXPECT_CALL(*mock, StartUnbufferedUpload)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
              std::make_unique<MockAsyncWriterConnection>()))))));
  EXPECT_CALL(*mock, StartBufferedUpload)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
              std::make_unique<MockAsyncWriterConnection>()))))));
  EXPECT_CALL(*mock, ResumeUnbufferedUpload)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
              std::make_unique<MockAsyncWriterConnection>()))))));
  EXPECT_CALL(*mock, ResumeBufferedUpload)
      .WillOnce(Return(ByMove(make_ready_future(
          make_status_or(std::unique_ptr<storage::AsyncWriterConnection>(
              std::make_unique<MockAsyncWriterConnection>()))))));
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce(Return(std::make_shared<MockAsyncRewriterConnection>()));

  std::shared_ptr<storage::AsyncConnection> conn =
      MakeMetricsAsyncConnection(mock, harness->metrics);
  ASSERT_STATUS_OK(conn->Open({}).get());
  ASSERT_STATUS_OK(conn->ReadObject({}).get());
  ASSERT_STATUS_OK(conn->StartAppendableObjectUpload({}).get());
  ASSERT_STATUS_OK(conn->ResumeAppendableObjectUpload({}).get());
  ASSERT_STATUS_OK(conn->StartUnbufferedUpload({}).get());
  ASSERT_STATUS_OK(conn->StartBufferedUpload({}).get());
  ASSERT_STATUS_OK(conn->ResumeUnbufferedUpload({}).get());
  ASSERT_STATUS_OK(conn->ResumeBufferedUpload({}).get());
  EXPECT_NE(conn->RewriteObject({}), nullptr);
  EXPECT_TRUE(harness->ops.empty());
}

TEST(AsyncMetricsConnectionTest, NullMetricsReturnsImplUnchanged) {
  auto mock = std::make_shared<MockAsyncConnection>();
  EXPECT_EQ(MakeMetricsAsyncConnection(mock, nullptr), mock);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

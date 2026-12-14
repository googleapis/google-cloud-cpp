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

#include "google/cloud/storage/internal/async/operation_metrics_state.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::testing::_;
using ::testing::ByMove;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::Return;

using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;
using HistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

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

TEST(AsyncOperationStateTest, AbandonedRecordsCancelledWithCapturedContext) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  std::unique_ptr<AsyncOperationState> state;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{11}));
    std::string op = "GetBucket";
    std::string client_method = "AsyncClient::GetBucket";
    std::string rpc_method = "google.storage.v2.Storage/GetBucket";
    state = std::make_unique<AsyncOperationState>(harness->metrics, op,
                                                  client_method, rpc_method);
    // Overwrite source strings to verify AsyncOperationState owns its copies.
    op.assign(op.size(), 'x');
    client_method.assign(client_method.size(), 'x');
    rpc_method.assign(rpc_method.size(), 'x');
  }
  state.reset();
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.storage.operation"], "GetBucket");
  EXPECT_EQ(harness->ops[0].op_attrs["gcp.client.method"],
            "AsyncClient::GetBucket");
  EXPECT_EQ(harness->ops[0].dur_attrs["rpc.method"],
            "google.storage.v2.Storage/GetBucket");
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->ops[0].op_ctx_marker, 11);
  EXPECT_EQ(harness->ops[0].dur_ctx_marker, 11);
}

TEST(AsyncOperationStateTest, SetTeardownOkWithOkObserveErrorRecordsOk) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  {
    AsyncOperationState state(harness->metrics, "ReadObject",
                              "AsyncClient::Open",
                              "google.storage.v2.Storage/BidiReadObject");
    state.SetTeardownOk();
    state.ObserveError(Status{});
  }
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "OK");
}

TEST(AsyncOperationStateTest, ObserveErrorRecordsFirstNonOkStatusOnTeardown) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  {
    AsyncOperationState state(harness->metrics, "ReadObject",
                              "AsyncClient::Open",
                              "google.storage.v2.Storage/BidiReadObject");
    state.SetTeardownOk();
    state.ObserveError(Status(StatusCode::kUnavailable, "first"));
    state.ObserveError(Status(StatusCode::kInternal, "second"));
  }
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "UNAVAILABLE");
}

TEST(AsyncOperationStateTest, ObserveErrorBeforeSetTeardownOkRecordsError) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  {
    AsyncOperationState state(harness->metrics, "ReadObject",
                              "AsyncClient::Open",
                              "google.storage.v2.Storage/BidiReadObject");
    state.ObserveError(Status(StatusCode::kUnavailable, "first"));
    state.SetTeardownOk();
    state.ObserveError(Status(StatusCode::kInternal, "second"));
  }
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "UNAVAILABLE");
}

TEST(AsyncOperationStateTest, RecordOnceIsIdempotentAndSuppressesTeardown) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  {
    AsyncOperationState state(harness->metrics, "WriteObject",
                              "AsyncClient::InsertObject",
                              "google.storage.v2.Storage/WriteObject");
    state.RecordOnce(Status(StatusCode::kAborted, "first"));
    state.RecordOnce(Status{});
  }
  ASSERT_EQ(harness->ops.size(), 1U);
  EXPECT_EQ(harness->ops[0].op_attrs["error.type"], "ABORTED");
}

TEST(AsyncOperationStateTest, NullMetricsIsNoOp) {
  {
    AsyncOperationState state(nullptr, "GetBucket", "AsyncClient::GetBucket",
                              "google.storage.v2.Storage/GetBucket");
    state.SetTeardownOk();
    state.ObserveError(Status(StatusCode::kInternal, "ignored"));
    state.RecordOnce(Status{});
  }
  {
    AsyncOperationState abandoned(nullptr, "GetBucket",
                                  "AsyncClient::GetBucket",
                                  "google.storage.v2.Storage/GetBucket");
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

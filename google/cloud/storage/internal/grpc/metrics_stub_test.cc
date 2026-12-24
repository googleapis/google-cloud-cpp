// Copyright 2026 Google LLC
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

#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/internal/attempt_metrics.h"
#include "google/cloud/storage/internal/attempt_timing_metrics.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/server_unreached_metrics.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/rpc_metadata.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <grpcpp/generic/async_generic_service.h>
#include <grpcpp/generic/generic_stub.h>
#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Must be included last.
#include "google/cloud/ports_def.inc"

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::storage::testing::MockAsyncBidiReadObjectStream;
using ::google::cloud::storage::testing::MockAsyncBidiWriteObjectStream;
using ::google::cloud::storage::testing::MockAsyncInsertStream;
using ::google::cloud::storage::testing::MockAsyncObjectMediaStream;
using ::google::cloud::storage::testing::MockInsertStream;
using ::google::cloud::storage::testing::MockObjectMediaStream;
using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::ByMove;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::IsEmpty;
using ::testing::Return;
using ::testing::SizeIs;

using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;
using HistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

struct CountingSteadyClock : google::cloud::internal::SteadyClock {
  mutable std::atomic<int> calls{0};
  std::chrono::steady_clock::time_point Now() const override {
    ++calls;
    return std::chrono::steady_clock::now();
  }
};

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

struct RecordedMetric {
  std::map<std::string, std::string> attrs;
  double value = 0.0;
  std::int64_t ctx_marker = 0;
};

struct MetricsHarness {
  GrpcAttemptMetricsConfig config;
  std::shared_ptr<testing_util::FakeSteadyClock> clock =
      std::make_shared<testing_util::FakeSteadyClock>();
  std::vector<RecordedMetric> attempts;
  std::vector<RecordedMetric> errors;
  std::vector<RecordedMetric> retries;
  std::vector<RecordedMetric> ttfb;
  std::vector<RecordedMetric> rpc_call_duration;
  std::vector<RecordedMetric> server_unreached;
};

std::unique_ptr<MetricsHarness> MakeHarness() {
  auto harness = std::make_unique<MetricsHarness>();
  MetricsHarness* h = harness.get();
  h->config.clock = h->clock;

  auto make_counter = [](std::vector<RecordedMetric>* out) {
    auto counter = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*counter, Add(std::uint64_t{1}, _, _))
        .WillRepeatedly([out](std::uint64_t v,
                              opentelemetry::common::KeyValueIterable const& kv,
                              opentelemetry::context::Context const& ctx) {
          out->push_back({ExtractStringMetricAttrs(kv), static_cast<double>(v),
                          ExtractMarker(ctx)});
        });
    return CounterPtr(counter.release());
  };

  auto make_hist = [](std::vector<RecordedMetric>* out) {
    auto hist = std::make_unique<MockHistogram<double>>();
    EXPECT_CALL(*hist, Record(Ge(0.0), _, _))
        .WillRepeatedly([out](double v,
                              opentelemetry::common::KeyValueIterable const& kv,
                              opentelemetry::context::Context const& ctx) {
          out->push_back({ExtractStringMetricAttrs(kv), v, ExtractMarker(ctx)});
        });
    return HistPtr(hist.release());
  };

  // AttemptMetrics provider
  auto attempt_meter = std::make_shared<MockMeter>();
  EXPECT_CALL(*attempt_meter,
              CreateUInt64Counter(Eq("gcp.storage.client.attempts"), _,
                                  Eq("{attempt}")))
      .WillOnce(Return(ByMove(make_counter(&h->attempts))));
  EXPECT_CALL(
      *attempt_meter,
      CreateUInt64Counter(Eq("gcp.storage.client.errors"), _, Eq("{error}")))
      .WillOnce(Return(ByMove(make_counter(&h->errors))));
  EXPECT_CALL(
      *attempt_meter,
      CreateUInt64Counter(Eq("gcp.storage.client.retries"), _, Eq("{retry}")))
      .WillOnce(Return(ByMove(make_counter(&h->retries))));
  auto attempt_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*attempt_provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              attempt_meter)));
  h->config.attempt_metrics = std::make_shared<AttemptMetrics>(
      attempt_provider, "storage.googleapis.com");

  // AttemptTimingMetrics provider
  auto timing_meter = std::make_shared<MockMeter>();
  EXPECT_CALL(*timing_meter,
              CreateDoubleHistogram(Eq("gcp.storage.client.ttfb"), _, Eq("s")))
      .WillOnce(Return(ByMove(make_hist(&h->ttfb))));
  EXPECT_CALL(*timing_meter,
              CreateDoubleHistogram(Eq("rpc.client.call.duration"), _, Eq("s")))
      .WillOnce(Return(ByMove(make_hist(&h->rpc_call_duration))));
  auto timing_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*timing_provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              timing_meter)));
  h->config.attempt_timing_metrics = std::make_shared<AttemptTimingMetrics>(
      timing_provider, "storage.googleapis.com");

  // ServerUnreachedMetrics provider
  auto unreached_meter = std::make_shared<MockMeter>();
  EXPECT_CALL(*unreached_meter,
              CreateUInt64Counter(Eq("gcp.storage.client.server.unreached"), _,
                                  Eq("{request}")))
      .WillOnce(Return(ByMove(make_counter(&h->server_unreached))));
  auto unreached_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*unreached_provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              unreached_meter)));
  h->config.server_unreached_metrics = std::make_shared<ServerUnreachedMetrics>(
      unreached_provider, "storage.googleapis.com");

  return harness;
}

class GrpcMetricsStubTest : public ::testing::Test {
 protected:
  GrpcMetricsStubTest() {
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                             &port_);
    builder.RegisterAsyncGenericService(&generic_service_);
    srv_cq_ = builder.AddCompletionQueue();
    server_ = builder.BuildAndStart();
    channel_ = grpc::CreateChannel("127.0.0.1:" + std::to_string(port_),
                                   grpc::InsecureChannelCredentials());
  }

  ~GrpcMetricsStubTest() override {
    server_->Shutdown(std::chrono::system_clock::now());
    srv_cq_->Shutdown();
    cli_cq_.Shutdown();
    void* tag = nullptr;
    bool ok = false;
    while (srv_cq_->Next(&tag, &ok)) continue;
    while (cli_cq_.Next(&tag, &ok)) continue;
  }

  // Runs a minimal loopback RPC on @p context so that `context.peer()` is a
  // real IPv4 loopback address (`"cloudpath"`) and server initial/trailing
  // metadata are populated via real gRPC transport.
  void SetServerMetadata(grpc::ClientContext& context,
                         RpcMetadata const& metadata = {}) {
    grpc::GenericStub generic_stub(channel_);
    auto cli_stream =
        generic_stub.PrepareCall(&context, "/test.Service/Method", &cli_cq_);
    int call_tag = 0;
    cli_stream->StartCall(&call_tag);

    grpc::GenericServerContext server_context;
    for (auto const& kv : metadata.headers) {
      server_context.AddInitialMetadata(kv.first, kv.second);
    }
    for (auto const& kv : metadata.trailers) {
      server_context.AddTrailingMetadata(kv.first, kv.second);
    }
    grpc::GenericServerAsyncReaderWriter reader_writer(&server_context);
    int request_tag = 0;
    generic_service_.RequestCall(&server_context, &reader_writer, srv_cq_.get(),
                                 srv_cq_.get(), &request_tag);

    void* tag = nullptr;
    bool ok = false;
    ASSERT_TRUE(cli_cq_.Next(&tag, &ok) && ok && tag == &call_tag);
    ASSERT_TRUE(srv_cq_->Next(&tag, &ok) && ok && tag == &request_tag);

    int send_md_tag = 0;
    reader_writer.SendInitialMetadata(&send_md_tag);
    ASSERT_TRUE(srv_cq_->Next(&tag, &ok) && ok && tag == &send_md_tag);

    int srv_finish_tag = 0;
    reader_writer.Finish(grpc::Status::OK, &srv_finish_tag);
    ASSERT_TRUE(srv_cq_->Next(&tag, &ok) && ok && tag == &srv_finish_tag);

    int cli_init_tag = 0;
    cli_stream->ReadInitialMetadata(&cli_init_tag);
    ASSERT_TRUE(cli_cq_.Next(&tag, &ok) && ok && tag == &cli_init_tag);

    grpc::Status status;
    int cli_finish_tag = 0;
    cli_stream->Finish(&status, &cli_finish_tag);
    ASSERT_TRUE(cli_cq_.Next(&tag, &ok) && ok && tag == &cli_finish_tag);
  }

 private:
  int port_ = 0;
  grpc::AsyncGenericService generic_service_;
  std::unique_ptr<grpc::ServerCompletionQueue> srv_cq_;
  grpc::CompletionQueue cli_cq_;
  std::unique_ptr<grpc::Server> server_;
  std::shared_ptr<grpc::Channel> channel_;
};

TEST_F(GrpcMetricsStubTest, FactoryNullGuards) {
  auto harness = MakeHarness();
  EXPECT_EQ(MakeStorageMetricsStub(nullptr, harness->config), nullptr);

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_EQ(MakeStorageMetricsStub(mock, GrpcAttemptMetricsConfig{}), mock);
}

TEST_F(GrpcMetricsStubTest, PartialConfigOnlyAttemptMetrics) {
  {
    auto harness = MakeHarness();
    auto mock = std::make_shared<MockStorageStub>();
    EXPECT_CALL(*mock, GetObject)
        .WillOnce(Return(StatusOr<google::storage::v2::Object>(
            google::storage::v2::Object{})));

    GrpcAttemptMetricsConfig partial;
    partial.attempt_metrics = harness->config.attempt_metrics;
    auto stub = MakeStorageMetricsStub(mock, std::move(partial));

    grpc::ClientContext ctx;
    auto res = stub->GetObject(ctx, Options{}, {});
    ASSERT_STATUS_OK(res);
    EXPECT_THAT(harness->attempts, SizeIs(1));
    EXPECT_THAT(harness->ttfb, IsEmpty());
    EXPECT_THAT(harness->rpc_call_duration, IsEmpty());
    EXPECT_THAT(harness->server_unreached, IsEmpty());
  }
  // Timing-only config with a streaming read.
  {
    auto harness = MakeHarness();
    auto mock = std::make_shared<MockStorageStub>();
    EXPECT_CALL(*mock, AsyncReadObject)
        .WillOnce([](CompletionQueue const&,
                     std::shared_ptr<grpc::ClientContext> const&,
                     google::cloud::internal::ImmutableOptions const&,
                     google::storage::v2::ReadObjectRequest const&) {
          auto stream = std::make_unique<MockAsyncObjectMediaStream>();
          EXPECT_CALL(*stream, Start)
              .WillOnce(Return(ByMove(make_ready_future(true))));
          EXPECT_CALL(*stream, Read)
              .WillOnce(Return(ByMove(make_ready_future(std::make_optional(
                  google::storage::v2::ReadObjectResponse{})))))
              .WillOnce(Return(ByMove(make_ready_future(
                  std::optional<google::storage::v2::ReadObjectResponse>{}))));
          EXPECT_CALL(*stream, Finish)
              .WillOnce(Return(ByMove(make_ready_future(Status{}))));
          return stream;
        });

    GrpcAttemptMetricsConfig partial;
    partial.attempt_timing_metrics = harness->config.attempt_timing_metrics;
    auto stub = MakeStorageMetricsStub(mock, std::move(partial));
    CompletionQueue cq;
    auto opts = google::cloud::internal::MakeImmutableOptions(Options{});
    auto stream = stub->AsyncReadObject(
        cq, std::make_shared<grpc::ClientContext>(), opts, {});
    ASSERT_NE(stream, nullptr);
    EXPECT_TRUE(stream->Start().get());
    EXPECT_TRUE(stream->Read().get().has_value());
    EXPECT_FALSE(stream->Read().get().has_value());
    EXPECT_THAT(stream->Finish().get(), IsOk());
    EXPECT_THAT(harness->ttfb, SizeIs(1));
    EXPECT_THAT(harness->rpc_call_duration, SizeIs(1));
    EXPECT_THAT(harness->attempts, IsEmpty());
    EXPECT_THAT(harness->server_unreached, IsEmpty());
  }
  // Unreached-only config with a no-peer failure.
  {
    auto harness = MakeHarness();
    auto mock = std::make_shared<MockStorageStub>();
    EXPECT_CALL(*mock, GetObject)
        .WillOnce(Return(Status(StatusCode::kUnavailable, "no peer")));

    GrpcAttemptMetricsConfig partial;
    partial.server_unreached_metrics = harness->config.server_unreached_metrics;
    auto stub = MakeStorageMetricsStub(mock, std::move(partial));
    grpc::ClientContext ctx;
    EXPECT_THAT(stub->GetObject(ctx, Options{}, {}),
                StatusIs(StatusCode::kUnavailable));
    EXPECT_THAT(harness->server_unreached, SizeIs(1));
    EXPECT_THAT(harness->attempts, IsEmpty());
    EXPECT_THAT(harness->ttfb, IsEmpty());
    EXPECT_THAT(harness->rpc_call_duration, IsEmpty());
  }
}

TEST_F(GrpcMetricsStubTest, UnarySuccessRecordsMetricsAndContext) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this, &harness](grpc::ClientContext& ctx, Options const&,
                                 google::storage::v2::GetObjectRequest const&) {
        harness->clock->AdvanceTime(std::chrono::milliseconds(125));
        SetServerMetadata(ctx, {{{"x-guploader-uploadid", "up-1"}}, {}});
        return google::storage::v2::Object{};
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  auto otel_ctx = opentelemetry::context::RuntimeContext::GetCurrent().SetValue(
      "trace_marker", std::int64_t{77});
  auto token = opentelemetry::context::RuntimeContext::Attach(otel_ctx);

  grpc::ClientContext ctx;
  auto res = stub->GetObject(ctx, Options{}, {});
  ASSERT_STATUS_OK(res);

  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["rpc.system.name"], "grpc");
  EXPECT_EQ(harness->attempts[0].attrs["gcp.storage.operation"], "GetObject");
  EXPECT_EQ(harness->attempts[0].attrs["error.type"], "OK");
  EXPECT_EQ(harness->attempts[0].attrs["rpc.response.status_code"], "OK");
  EXPECT_EQ(harness->attempts[0].attrs["network.path"], "cloudpath");
  EXPECT_EQ(harness->attempts[0].ctx_marker, 77);

  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/GetObject");
  EXPECT_THAT(harness->rpc_call_duration[0].value,
              ::testing::DoubleNear(0.125, 1e-9));
  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_THAT(harness->ttfb[0].value, ::testing::DoubleNear(0.125, 1e-9));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.response.status_code"],
            "OK");
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["error.type"], "OK");
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["network.path"], "cloudpath");
  EXPECT_EQ(harness->rpc_call_duration[0].ctx_marker, 77);

  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_EQ(harness->ttfb[0].attrs["gcp.storage.operation"], "GetObject");
  EXPECT_EQ(harness->ttfb[0].attrs["network.path"], "cloudpath");
  EXPECT_EQ(harness->ttfb[0].ctx_marker, 77);

  EXPECT_THAT(harness->errors, IsEmpty());
  EXPECT_THAT(harness->retries, IsEmpty());
  EXPECT_THAT(harness->server_unreached, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, UnaryFailureWithServerMetadataNotUnreached) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       google::storage::v2::GetObjectRequest const&) {
        SetServerMetadata(ctx, {{}, {{"x-guploader-uploadid", "up-err"}}});
        return Status(StatusCode::kNotFound, "missing");
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  grpc::ClientContext ctx;
  EXPECT_THAT(stub->GetObject(ctx, Options{}, {}),
              StatusIs(StatusCode::kNotFound));

  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["error.type"], "NOT_FOUND");
  EXPECT_EQ(harness->attempts[0].attrs["rpc.response.status_code"],
            "NOT_FOUND");
  EXPECT_EQ(harness->attempts[0].attrs["network.path"], "cloudpath");
  ASSERT_THAT(harness->errors, SizeIs(1));
  EXPECT_EQ(harness->errors[0].attrs["error.type"], "NOT_FOUND");
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["error.type"], "NOT_FOUND");
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.response.status_code"],
            "NOT_FOUND");
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["network.path"], "cloudpath");
  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_THAT(harness->server_unreached, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, UnaryPreResponseFailureNoPeerRecordsUnreached) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, DeleteBucket)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "connect failed")));

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  grpc::ClientContext ctx;
  EXPECT_THAT(stub->DeleteBucket(ctx, Options{}, {}),
              StatusIs(StatusCode::kUnavailable));

  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["gcp.storage.operation"],
            "DeleteBucket");
  EXPECT_EQ(harness->attempts[0].attrs["network.path"], "unknown");
  ASSERT_THAT(harness->errors, SizeIs(1));
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.response.status_code"],
            "UNAVAILABLE");
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["network.path"], "unknown");
  EXPECT_THAT(harness->ttfb, IsEmpty());
  ASSERT_THAT(harness->server_unreached, SizeIs(1));
  EXPECT_EQ(harness->server_unreached[0].attrs["gcp.storage.operation"],
            "DeleteBucket");
  EXPECT_EQ(harness->server_unreached[0].attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->server_unreached[0].attrs["network.path"], "unknown");
}

TEST_F(GrpcMetricsStubTest,
       UnaryAmbiguousClientAbortWithPeerSelectedSkipsUnreached) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       google::storage::v2::GetObjectRequest const&) {
        SetServerMetadata(ctx, {});
        return Status(StatusCode::kCancelled, "client cancelled");
      })
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       google::storage::v2::GetObjectRequest const&) {
        SetServerMetadata(ctx, {});
        return Status(StatusCode::kDeadlineExceeded, "deadline exceeded");
      })
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       google::storage::v2::GetObjectRequest const&) {
        SetServerMetadata(ctx, {});
        return Status(StatusCode::kDeadlineExceeded,
                      "timeout [10s] while waiting for server");
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  for (int i = 0; i < 3; ++i) {
    grpc::ClientContext ctx;
    EXPECT_FALSE(stub->GetObject(ctx, Options{}, {}).ok());
  }
  EXPECT_THAT(harness->attempts, SizeIs(3));
  EXPECT_EQ(harness->attempts[0].attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->attempts[0].attrs["rpc.response.status_code"],
            "CANCELLED");
  EXPECT_EQ(harness->attempts[1].attrs["error.type"], "DEADLINE_EXCEEDED");
  EXPECT_EQ(harness->attempts[1].attrs["rpc.response.status_code"],
            "DEADLINE_EXCEEDED");
  EXPECT_EQ(harness->attempts[2].attrs["error.type"], "TIMEOUT");
  EXPECT_EQ(harness->attempts[2].attrs["rpc.response.status_code"],
            "DEADLINE_EXCEEDED");
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(3));
  EXPECT_EQ(harness->rpc_call_duration[2].attrs["error.type"], "TIMEOUT");
  EXPECT_EQ(harness->rpc_call_duration[2].attrs["rpc.response.status_code"],
            "DEADLINE_EXCEEDED");
  EXPECT_THAT(harness->errors, SizeIs(3));
  EXPECT_THAT(harness->retries, IsEmpty());
  EXPECT_THAT(harness->ttfb, IsEmpty());
  EXPECT_THAT(harness->server_unreached, IsEmpty());
}

TEST_F(GrpcMetricsStubTest,
       ClientOriginFailureSkipsServerMetadataAndUnreached) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       google::storage::v2::GetObjectRequest const&) {
        SetServerMetadata(ctx, {{{"x-guploader-uploadid", "up-1"}}, {}});
        return Status(StatusCode::kCancelled, "client-originated cancel",
                      ErrorInfo("", "", {{"gl-cpp.error.origin", "client"}}));
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  grpc::ClientContext ctx;
  EXPECT_THAT(stub->GetObject(ctx, Options{}, {}),
              StatusIs(StatusCode::kCancelled));

  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->attempts[0].attrs["network.path"], "cloudpath");
  EXPECT_THAT(harness->ttfb, IsEmpty());
  EXPECT_THAT(harness->server_unreached, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, ServerUnreachedMetadataAndNoPeerRules) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      // 1. No peer + CANCELLED -> must NOT count as unreached.
      .WillOnce(Return(Status(StatusCode::kCancelled, "cancelled pre-peer")))
      // 2. No peer + DEADLINE_EXCEEDED -> must NOT count as unreached.
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "deadline")))
      // 3. No peer + client TIMEOUT -> must NOT count as unreached.
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded,
                              "timeout [10s] while waiting for server")))
      // 4. No peer + UNAVAILABLE -> counts as unreached.
      .WillOnce(Return(Status(StatusCode::kUnavailable, "no peer")))
      // 5. Peer selected + kInternal with empty metadata -> must NOT count as
      // unreached.
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       google::storage::v2::GetObjectRequest const&) {
        SetServerMetadata(ctx, {});
        return Status(StatusCode::kInternal, "internal without metadata");
      })
      // 6. Peer selected + initial-only x-guploader-uploadid -> server reached
      // (records TTFB, not unreached).
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       google::storage::v2::GetObjectRequest const&) {
        SetServerMetadata(ctx, {{{"x-guploader-uploadid", "init-only"}}, {}});
        return Status(StatusCode::kUnavailable, "backend unavailable");
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  for (int i = 0; i < 6; ++i) {
    grpc::ClientContext ctx;
    EXPECT_FALSE(stub->GetObject(ctx, Options{}, {}).ok());
  }

  ASSERT_THAT(harness->server_unreached, SizeIs(1));
  EXPECT_EQ(harness->server_unreached[0].attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->server_unreached[0].attrs["network.path"], "unknown");
  // Case 6 proved server reached via initial-only metadata -> TTFB recorded.
  EXPECT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_THAT(harness->retries, IsEmpty());

  // Direct metadata checks for `grpc-server-stats-bin` and DirectPath peers
  // (which cannot be injected over a loopback `127.0.0.1` GenericServer).
  using MdMap = std::multimap<grpc::string_ref, grpc::string_ref>;
  EXPECT_TRUE(HasStorageGrpcResponseMetadata(
      MdMap{}, MdMap{{"grpc-server-stats-bin", "stats"}}, "cloudpath"));
  EXPECT_TRUE(HasStorageGrpcResponseMetadata(
      MdMap{{"x-guploader-uploadid", "id"}}, MdMap{}, "cloudpath"));
  EXPECT_FALSE(HasStorageGrpcResponseMetadata(MdMap{{"x-other-header", "v"}},
                                              MdMap{}, "cloudpath"));
  EXPECT_TRUE(HasStorageGrpcResponseMetadata(MdMap{{"x-other-header", "v"}},
                                             MdMap{}, "directpath"));
  EXPECT_TRUE(HasStorageGrpcResponseMetadata(
      MdMap{}, MdMap{{"x-other-header", "v"}}, "directpath"));
  EXPECT_FALSE(HasStorageGrpcResponseMetadata(MdMap{}, MdMap{}, "directpath"));
}

TEST_F(GrpcMetricsStubTest, RetryTrackerRecordsPriorFailureAndClearsOnSuccess) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "transient")))
      .WillOnce(Return(Status(StatusCode::kResourceExhausted, "throttled")))
      .WillOnce([this](grpc::ClientContext& ctx, Options const&,
                       google::storage::v2::GetObjectRequest const&) {
        SetServerMetadata(ctx, {{{"x-guploader-uploadid", "up-2"}}, {}});
        return google::storage::v2::Object{};
      })
      .WillOnce(Return(google::storage::v2::Object{}));

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  Options const opts =
      Options{}.set<GrpcAttemptIdempotencyTokenOption>("tok-retry-1");

  {
    grpc::ClientContext ctx;
    EXPECT_THAT(stub->GetObject(ctx, opts, {}),
                StatusIs(StatusCode::kUnavailable));
  }
  EXPECT_THAT(harness->retries, IsEmpty());

  // Second attempt fails with a different retryable error -> emits retry for
  // UNAVAILABLE and stores RESOURCE_EXHAUSTED for the next attempt.
  {
    grpc::ClientContext ctx;
    EXPECT_THAT(stub->GetObject(ctx, opts, {}),
                StatusIs(StatusCode::kResourceExhausted));
  }
  ASSERT_THAT(harness->retries, SizeIs(1));
  EXPECT_EQ(harness->retries[0].attrs["gcp.storage.operation"], "GetObject");
  EXPECT_EQ(harness->retries[0].attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->retries[0].attrs["network.path"], "unknown");

  {
    grpc::ClientContext ctx;
    ASSERT_STATUS_OK(stub->GetObject(ctx, opts, {}));
  }
  ASSERT_THAT(harness->retries, SizeIs(2));
  EXPECT_EQ(harness->retries[1].attrs["error.type"], "RESOURCE_EXHAUSTED");
  EXPECT_EQ(harness->retries[1].attrs["network.path"], "cloudpath");

  // Token was cleared on success; a fourth call must not emit a retry.
  {
    grpc::ClientContext ctx;
    ASSERT_STATUS_OK(stub->GetObject(ctx, opts, {}));
  }
  EXPECT_THAT(harness->retries, SizeIs(2));
}

TEST_F(GrpcMetricsStubTest, RetryTrackerSkipsPermanentFailures) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, GetObject)
      .WillOnce(Return(Status(StatusCode::kNotFound, "permanent")))
      .WillOnce(Return(google::storage::v2::Object{}))
      .WillOnce(Return(Status(StatusCode::kAborted, "sync aborted")))
      .WillOnce(Return(google::storage::v2::Object{}));

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  Options const opts =
      Options{}.set<GrpcAttemptIdempotencyTokenOption>("tok-perm");

  grpc::ClientContext ctx1;
  EXPECT_THAT(stub->GetObject(ctx1, opts, {}), StatusIs(StatusCode::kNotFound));
  grpc::ClientContext ctx2;
  ASSERT_STATUS_OK(stub->GetObject(ctx2, opts, {}));

  // Sync StatusTraits treats kAborted as permanent (unlike AsyncStatusTraits).
  grpc::ClientContext ctx3;
  EXPECT_THAT(stub->GetObject(ctx3, opts, {}), StatusIs(StatusCode::kAborted));
  grpc::ClientContext ctx4;
  ASSERT_STATUS_OK(stub->GetObject(ctx4, opts, {}));

  EXPECT_THAT(harness->retries, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, RetryTrackerConcurrentTokenReplacesPriorFailure) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  promise<StatusOr<google::storage::v2::Bucket>> p1;
  promise<StatusOr<google::storage::v2::Bucket>> p2;
  EXPECT_CALL(*mock, AsyncGetBucket)
      .WillOnce(Return(ByMove(p1.get_future())))
      .WillOnce(Return(ByMove(p2.get_future())))
      .WillOnce(
          Return(ByMove(make_ready_future(StatusOr<google::storage::v2::Bucket>(
              google::storage::v2::Bucket{})))))
      .WillOnce(
          Return(ByMove(make_ready_future(StatusOr<google::storage::v2::Bucket>(
              google::storage::v2::Bucket{})))));

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(
      Options{}.set<GrpcAttemptIdempotencyTokenOption>("tok-concurrent"));

  // Start two attempts concurrently with the same token before either finishes.
  future<StatusOr<google::storage::v2::Bucket>> f1 = stub->AsyncGetBucket(
      cq, std::make_shared<grpc::ClientContext>(), opts, {});
  future<StatusOr<google::storage::v2::Bucket>> f2 = stub->AsyncGetBucket(
      cq, std::make_shared<grpc::ClientContext>(), opts, {});
  p1.set_value(Status(StatusCode::kUnavailable, "first"));
  EXPECT_THAT(f1.get(), StatusIs(StatusCode::kUnavailable));
  p2.set_value(Status(StatusCode::kResourceExhausted, "second"));
  EXPECT_THAT(f2.get(), StatusIs(StatusCode::kResourceExhausted));
  EXPECT_THAT(harness->retries, IsEmpty());

  // The second failure replaces the first without duplicating entries.
  ASSERT_STATUS_OK(stub->AsyncGetBucket(cq,
                                        std::make_shared<grpc::ClientContext>(),
                                        opts, {})
                       .get());
  ASSERT_THAT(harness->retries, SizeIs(1));
  EXPECT_EQ(harness->retries[0].attrs["error.type"], "RESOURCE_EXHAUSTED");

  ASSERT_STATUS_OK(stub->AsyncGetBucket(cq,
                                        std::make_shared<grpc::ClientContext>(),
                                        opts, {})
                       .get());
  EXPECT_THAT(harness->retries, SizeIs(1));
}

TEST_F(GrpcMetricsStubTest, RetryTrackerBoundedFifoEviction) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, DeleteObject)
      .WillRepeatedly(Return(Status(StatusCode::kUnavailable, "transient")));

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  for (int i = 0; i < 1025; ++i) {
    grpc::ClientContext ctx;
    Options const opts = Options{}.set<GrpcAttemptIdempotencyTokenOption>(
        "tok-" + std::to_string(i));
    (void)stub->DeleteObject(ctx, opts, {});
  }
  EXPECT_THAT(harness->retries, IsEmpty());

  // tok-0 was evicted (FIFO cap 1024), so re-sending it must not emit a retry.
  EXPECT_CALL(*mock, DeleteObject).WillRepeatedly(Return(Status{}));
  {
    grpc::ClientContext ctx;
    Options const opts =
        Options{}.set<GrpcAttemptIdempotencyTokenOption>("tok-0");
    (void)stub->DeleteObject(ctx, opts, {});
  }
  EXPECT_THAT(harness->retries, IsEmpty());

  // tok-1 is still retained.
  {
    grpc::ClientContext ctx;
    Options const opts =
        Options{}.set<GrpcAttemptIdempotencyTokenOption>("tok-1");
    (void)stub->DeleteObject(ctx, opts, {});
  }
  ASSERT_THAT(harness->retries, SizeIs(1));
  EXPECT_EQ(harness->retries[0].attrs["error.type"], "UNAVAILABLE");
}

TEST_F(GrpcMetricsStubTest, AllSyncUnaryMethodsEmitExpectedOperationNames) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, DeleteBucket).WillOnce(Return(Status{}));
  EXPECT_CALL(*mock, GetBucket).WillOnce(Return(google::storage::v2::Bucket{}));
  EXPECT_CALL(*mock, CreateBucket)
      .WillOnce(Return(google::storage::v2::Bucket{}));
  EXPECT_CALL(*mock, ListBuckets)
      .WillOnce(Return(google::storage::v2::ListBucketsResponse{}));
  EXPECT_CALL(*mock, LockBucketRetentionPolicy)
      .WillOnce(Return(google::storage::v2::Bucket{}));
  EXPECT_CALL(*mock, GetIamPolicy).WillOnce(Return(google::iam::v1::Policy{}));
  EXPECT_CALL(*mock, SetIamPolicy).WillOnce(Return(google::iam::v1::Policy{}));
  EXPECT_CALL(*mock, TestIamPermissions)
      .WillOnce(Return(google::iam::v1::TestIamPermissionsResponse{}));
  EXPECT_CALL(*mock, UpdateBucket)
      .WillOnce(Return(google::storage::v2::Bucket{}));
  EXPECT_CALL(*mock, ComposeObject)
      .WillOnce(Return(google::storage::v2::Object{}));
  EXPECT_CALL(*mock, DeleteObject).WillOnce(Return(Status{}));
  EXPECT_CALL(*mock, RestoreObject)
      .WillOnce(Return(google::storage::v2::Object{}));
  EXPECT_CALL(*mock, CancelResumableWrite)
      .WillOnce(Return(google::storage::v2::CancelResumableWriteResponse{}));
  EXPECT_CALL(*mock, GetObject).WillOnce(Return(google::storage::v2::Object{}));
  EXPECT_CALL(*mock, UpdateObject)
      .WillOnce(Return(google::storage::v2::Object{}));
  EXPECT_CALL(*mock, ListObjects)
      .WillOnce(Return(google::storage::v2::ListObjectsResponse{}));
  EXPECT_CALL(*mock, RewriteObject)
      .WillOnce(Return(google::storage::v2::RewriteResponse{}));
  EXPECT_CALL(*mock, StartResumableWrite)
      .WillOnce(Return(google::storage::v2::StartResumableWriteResponse{}));
  EXPECT_CALL(*mock, QueryWriteStatus)
      .WillOnce(Return(google::storage::v2::QueryWriteStatusResponse{}));
  EXPECT_CALL(*mock, MoveObject)
      .WillOnce(Return(google::storage::v2::Object{}));

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  Options const opts;
  auto call = [&](auto fn) {
    grpc::ClientContext ctx;
    fn(ctx);
  };
  call([&](auto& c) { (void)stub->DeleteBucket(c, opts, {}); });
  call([&](auto& c) { (void)stub->GetBucket(c, opts, {}); });
  call([&](auto& c) { (void)stub->CreateBucket(c, opts, {}); });
  call([&](auto& c) { (void)stub->ListBuckets(c, opts, {}); });
  call([&](auto& c) { (void)stub->LockBucketRetentionPolicy(c, opts, {}); });
  call([&](auto& c) { (void)stub->GetIamPolicy(c, opts, {}); });
  call([&](auto& c) { (void)stub->SetIamPolicy(c, opts, {}); });
  call([&](auto& c) { (void)stub->TestIamPermissions(c, opts, {}); });
  call([&](auto& c) { (void)stub->UpdateBucket(c, opts, {}); });
  call([&](auto& c) { (void)stub->ComposeObject(c, opts, {}); });
  call([&](auto& c) { (void)stub->DeleteObject(c, opts, {}); });
  call([&](auto& c) { (void)stub->RestoreObject(c, opts, {}); });
  call([&](auto& c) { (void)stub->CancelResumableWrite(c, opts, {}); });
  call([&](auto& c) { (void)stub->GetObject(c, opts, {}); });
  call([&](auto& c) { (void)stub->UpdateObject(c, opts, {}); });
  call([&](auto& c) { (void)stub->ListObjects(c, opts, {}); });
  call([&](auto& c) { (void)stub->RewriteObject(c, opts, {}); });
  call([&](auto& c) { (void)stub->StartResumableWrite(c, opts, {}); });
  call([&](auto& c) { (void)stub->QueryWriteStatus(c, opts, {}); });
  call([&](auto& c) { (void)stub->MoveObject(c, opts, {}); });

  std::vector<std::string> const expected_ops = {
      "DeleteBucket",
      "GetBucket",
      "CreateBucket",
      "ListBuckets",
      "LockBucketRetentionPolicy",
      "GetIamPolicy",
      "SetIamPolicy",
      "TestIamPermissions",
      "UpdateBucket",
      "ComposeObject",
      "DeleteObject",
      "RestoreObject",
      "CancelResumableWrite",
      "GetObject",
      "UpdateObject",
      "ListObjects",
      "RewriteObject",
      "StartResumableWrite",
      "QueryWriteStatus",
      "MoveObject",
  };
  ASSERT_EQ(harness->attempts.size(), expected_ops.size());
  ASSERT_EQ(harness->rpc_call_duration.size(), expected_ops.size());
  for (std::size_t i = 0; i < expected_ops.size(); ++i) {
    EXPECT_EQ(harness->attempts[i].attrs["gcp.storage.operation"],
              expected_ops[i]);
    EXPECT_EQ(harness->rpc_call_duration[i].attrs["rpc.method"],
              "google.storage.v2.Storage/" + expected_ops[i]);
  }
}

TEST_F(GrpcMetricsStubTest, AsyncUnaryRecordsOnFutureCompletionWithContext) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  promise<StatusOr<google::storage::v2::Bucket>> bucket_promise;
  promise<Status> delete_promise;

  EXPECT_CALL(*mock, AsyncGetBucket)
      .WillOnce(Return(ByMove(bucket_promise.get_future())));
  EXPECT_CALL(*mock, AsyncDeleteObject)
      .WillOnce(Return(ByMove(delete_promise.get_future())));

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});

  future<StatusOr<google::storage::v2::Bucket>> f1;
  future<Status> f2;
  {
    auto otel_ctx =
        opentelemetry::context::RuntimeContext::GetCurrent().SetValue(
            "trace_marker", std::int64_t{99});
    auto token = opentelemetry::context::RuntimeContext::Attach(otel_ctx);
    f1 = stub->AsyncGetBucket(cq, std::make_shared<grpc::ClientContext>(), opts,
                              {});
    f2 = stub->AsyncDeleteObject(cq, std::make_shared<grpc::ClientContext>(),
                                 opts, {});
  }

  // Nothing recorded until futures resolve.
  EXPECT_THAT(harness->attempts, IsEmpty());
  EXPECT_THAT(harness->rpc_call_duration, IsEmpty());

  bucket_promise.set_value(google::storage::v2::Bucket{});
  ASSERT_STATUS_OK(f1.get());
  delete_promise.set_value(Status(StatusCode::kUnavailable, "down"));
  EXPECT_THAT(f2.get(), StatusIs(StatusCode::kUnavailable));

  ASSERT_THAT(harness->attempts, SizeIs(2));
  EXPECT_EQ(harness->attempts[0].attrs["gcp.storage.operation"], "GetBucket");
  EXPECT_EQ(harness->attempts[0].ctx_marker, 99);
  EXPECT_EQ(harness->attempts[1].attrs["gcp.storage.operation"],
            "DeleteObject");
  EXPECT_EQ(harness->attempts[1].attrs["error.type"], "UNAVAILABLE");
  EXPECT_EQ(harness->attempts[1].ctx_marker, 99);
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(2));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/GetBucket");
  EXPECT_EQ(harness->rpc_call_duration[1].attrs["rpc.method"],
            "google.storage.v2.Storage/DeleteObject");
  ASSERT_THAT(harness->ttfb, SizeIs(1));
  ASSERT_THAT(harness->server_unreached, SizeIs(1));
}

TEST_F(GrpcMetricsStubTest, RemainingAsyncUnaryMethodsEmitExpectedNames) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncComposeObject)
      .WillOnce(
          Return(ByMove(make_ready_future(StatusOr<google::storage::v2::Object>(
              google::storage::v2::Object{})))));
  EXPECT_CALL(*mock, AsyncRewriteObject)
      .WillOnce(Return(ByMove(
          make_ready_future(StatusOr<google::storage::v2::RewriteResponse>(
              google::storage::v2::RewriteResponse{})))));
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .WillOnce(Return(ByMove(make_ready_future(
          StatusOr<google::storage::v2::StartResumableWriteResponse>(
              google::storage::v2::StartResumableWriteResponse{})))));
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce(Return(ByMove(make_ready_future(
          StatusOr<google::storage::v2::QueryWriteStatusResponse>(
              google::storage::v2::QueryWriteStatusResponse{})))));

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});

  ASSERT_STATUS_OK(
      stub->AsyncComposeObject(cq, std::make_shared<grpc::ClientContext>(),
                               opts, {})
          .get());
  ASSERT_STATUS_OK(
      stub->AsyncRewriteObject(cq, std::make_shared<grpc::ClientContext>(),
                               opts, {})
          .get());
  ASSERT_STATUS_OK(
      stub->AsyncStartResumableWrite(
              cq, std::make_shared<grpc::ClientContext>(), opts, {})
          .get());
  ASSERT_STATUS_OK(
      stub->AsyncQueryWriteStatus(cq, std::make_shared<grpc::ClientContext>(),
                                  opts, {})
          .get());

  ASSERT_THAT(harness->attempts, SizeIs(4));
  EXPECT_EQ(harness->attempts[0].attrs["gcp.storage.operation"],
            "ComposeObject");
  EXPECT_EQ(harness->attempts[1].attrs["gcp.storage.operation"],
            "RewriteObject");
  EXPECT_EQ(harness->attempts[2].attrs["gcp.storage.operation"],
            "StartResumableWrite");
  EXPECT_EQ(harness->attempts[3].attrs["gcp.storage.operation"],
            "QueryWriteStatus");
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(4));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/ComposeObject");
  EXPECT_EQ(harness->rpc_call_duration[1].attrs["rpc.method"],
            "google.storage.v2.Storage/RewriteObject");
  EXPECT_EQ(harness->rpc_call_duration[2].attrs["rpc.method"],
            "google.storage.v2.Storage/StartResumableWrite");
  EXPECT_EQ(harness->rpc_call_duration[3].attrs["rpc.method"],
            "google.storage.v2.Storage/QueryWriteStatus");
}

TEST_F(GrpcMetricsStubTest, SyncReadObjectRecordsTtfbOnceAndCompletionOnEof) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([](std::shared_ptr<grpc::ClientContext> const&, Options const&,
                   google::storage::v2::ReadObjectRequest const&) {
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(std::nullopt))
            .WillOnce(Return(std::nullopt))
            .WillOnce(Return(Status{}));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  auto stream =
      stub->ReadObject(std::make_shared<grpc::ClientContext>(), Options{}, {});
  ASSERT_NE(stream, nullptr);

  google::storage::v2::ReadObjectResponse resp;
  EXPECT_FALSE(stream->Read(&resp).has_value());
  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_EQ(harness->ttfb[0].attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_THAT(harness->attempts, IsEmpty());

  // Second message must not duplicate TTFB.
  EXPECT_FALSE(stream->Read(&resp).has_value());
  EXPECT_THAT(harness->ttfb, SizeIs(1));

  // EOF completes the stream.
  std::optional<Status> eof = stream->Read(&resp);
  ASSERT_TRUE(eof.has_value());
  EXPECT_THAT(*eof, IsOk());
  ASSERT_THAT(harness->attempts, SizeIs(1));
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/ReadObject");
  EXPECT_THAT(harness->errors, IsEmpty());
  EXPECT_THAT(harness->server_unreached, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, SyncReadObjectDestroyedEarlyRecordsCancelled) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([](std::shared_ptr<grpc::ClientContext> const&, Options const&,
                   google::storage::v2::ReadObjectRequest const&) {
        return std::make_unique<MockObjectMediaStream>();
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  {
    auto stream = stub->ReadObject(std::make_shared<grpc::ClientContext>(),
                                   Options{}, {});
    ASSERT_NE(stream, nullptr);
  }
  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->attempts[0].attrs["rpc.response.status_code"],
            "CANCELLED");
  ASSERT_THAT(harness->errors, SizeIs(1));
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_THAT(harness->ttfb, IsEmpty());
  EXPECT_THAT(harness->server_unreached, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, ReadStreamFailureAfterMessageNotUnreached) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce([](std::shared_ptr<grpc::ClientContext> const&, Options const&,
                   google::storage::v2::ReadObjectRequest const&) {
        auto stream = std::make_unique<MockObjectMediaStream>();
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(std::nullopt))
            .WillOnce(Return(Status(StatusCode::kUnavailable, "reset")));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  auto stream =
      stub->ReadObject(std::make_shared<grpc::ClientContext>(), Options{}, {});
  ASSERT_NE(stream, nullptr);

  google::storage::v2::ReadObjectResponse resp;
  EXPECT_FALSE(stream->Read(&resp).has_value());
  std::optional<Status> err = stream->Read(&resp);
  ASSERT_TRUE(err.has_value());
  EXPECT_THAT(*err, StatusIs(StatusCode::kUnavailable));

  ASSERT_THAT(harness->ttfb, SizeIs(1));
  ASSERT_THAT(harness->attempts, SizeIs(1));
  ASSERT_THAT(harness->errors, SizeIs(1));
  // Server already sent a message, so server.unreached must not be emitted.
  EXPECT_THAT(harness->server_unreached, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, WriteFailureBeforeFlushSkipsTtfb) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject)
      .WillOnce([this](std::shared_ptr<grpc::ClientContext> const& ctx,
                       Options const&) {
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(false));
        EXPECT_CALL(*stream, Close).WillOnce([this, ctx] {
          SetServerMetadata(*ctx, {{{"x-guploader-uploadid", "up-fail"}}, {}});
          return Status(StatusCode::kAborted, "mid-upload error");
        });
        return stream;
      });
  EXPECT_CALL(*mock, AsyncWriteObject)
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const& ctx,
                       google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncInsertStream>();
        EXPECT_CALL(*stream, Start)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(false))));
        EXPECT_CALL(*stream, Finish).WillOnce([this, ctx] {
          SetServerMetadata(*ctx, {{{"x-guploader-uploadid", "up-fail2"}}, {}});
          return make_ready_future(
              StatusOr<google::storage::v2::WriteObjectResponse>(
                  Status(StatusCode::kAborted, "mid-upload error")));
        });
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  {
    auto stream =
        stub->WriteObject(std::make_shared<grpc::ClientContext>(), Options{});
    google::storage::v2::WriteObjectRequest req;
    EXPECT_FALSE(stream->Write(req, grpc::WriteOptions{}));
    EXPECT_THAT(stream->Close(), StatusIs(StatusCode::kAborted));
  }
  {
    CompletionQueue cq;
    auto opts = google::cloud::internal::MakeImmutableOptions(Options{});
    auto stream = stub->AsyncWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    EXPECT_TRUE(stream->Start().get());
    google::storage::v2::WriteObjectRequest req;
    EXPECT_FALSE(stream->Write(req, grpc::WriteOptions{}).get());
    EXPECT_THAT(stream->Finish().get(), StatusIs(StatusCode::kAborted));
  }

  EXPECT_THAT(harness->attempts, SizeIs(2));
  EXPECT_THAT(harness->errors, SizeIs(2));
  EXPECT_THAT(harness->ttfb, IsEmpty());
  EXPECT_THAT(harness->server_unreached, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, SyncWriteCancelBeforeCloseSkipsTtfb) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject)
      .WillOnce([this](std::shared_ptr<grpc::ClientContext> const& ctx,
                       Options const&) {
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillOnce(Return(true));
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, Close).WillOnce([this, ctx] {
          SetServerMetadata(*ctx,
                            {{{"x-guploader-uploadid", "up-cancel"}}, {}});
          return Status(StatusCode::kCancelled, "cancelled");
        });
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  auto stream =
      stub->WriteObject(std::make_shared<grpc::ClientContext>(), Options{});
  google::storage::v2::WriteObjectRequest req;
  EXPECT_TRUE(stream->Write(req, grpc::WriteOptions{}));
  stream->Cancel();
  EXPECT_THAT(stream->Close(), StatusIs(StatusCode::kCancelled));

  EXPECT_THAT(harness->attempts, SizeIs(1));
  EXPECT_THAT(harness->errors, SizeIs(1));
  EXPECT_THAT(harness->ttfb, IsEmpty());
}

TEST_F(GrpcMetricsStubTest, SyncWriteObjectRecordsTtfbFromFinishWriteToClose) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, WriteObject)
      .WillOnce([&harness](std::shared_ptr<grpc::ClientContext> const&,
                           Options const&) {
        auto stream = std::make_unique<MockInsertStream>();
        EXPECT_CALL(*stream, Write).WillRepeatedly(Return(true));
        EXPECT_CALL(*stream, Close).WillOnce([&harness] {
          harness->clock->AdvanceTime(std::chrono::milliseconds(25));
          return google::storage::v2::WriteObjectResponse{};
        });
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  auto stream =
      stub->WriteObject(std::make_shared<grpc::ClientContext>(), Options{});
  ASSERT_NE(stream, nullptr);

  google::storage::v2::WriteObjectRequest req1;
  harness->clock->AdvanceTime(std::chrono::milliseconds(40));
  EXPECT_TRUE(stream->Write(req1, grpc::WriteOptions{}));
  EXPECT_THAT(harness->ttfb, IsEmpty());

  google::storage::v2::WriteObjectRequest req2;
  req2.set_finish_write(true);
  EXPECT_TRUE(stream->Write(req2, grpc::WriteOptions{}.set_last_message()));
  EXPECT_THAT(harness->ttfb, IsEmpty());

  ASSERT_STATUS_OK(stream->Close());
  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_EQ(harness->ttfb[0].attrs["gcp.storage.operation"], "WriteObject");
  EXPECT_THAT(harness->ttfb[0].value, ::testing::DoubleNear(0.025, 1e-9));
  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["gcp.storage.operation"], "WriteObject");
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/WriteObject");
  EXPECT_THAT(harness->rpc_call_duration[0].value,
              ::testing::DoubleNear(0.065, 1e-9));
}

TEST_F(GrpcMetricsStubTest, AsyncReadObjectRecordsTtfbAndFinish) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncReadObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&,
                   google::storage::v2::ReadObjectRequest const&) {
        auto stream = std::make_unique<MockAsyncObjectMediaStream>();
        EXPECT_CALL(*stream, Start)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(ByMove(make_ready_future(std::make_optional(
                google::storage::v2::ReadObjectResponse{})))))
            .WillOnce(Return(ByMove(make_ready_future(
                std::optional<google::storage::v2::ReadObjectResponse>{}))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(make_ready_future(Status{}))));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});
  auto stream = stub->AsyncReadObject(
      cq, std::make_shared<grpc::ClientContext>(), opts, {});
  ASSERT_NE(stream, nullptr);

  EXPECT_TRUE(stream->Start().get());
  EXPECT_TRUE(stream->Read().get().has_value());
  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_FALSE(stream->Read().get().has_value());
  EXPECT_THAT(stream->Finish().get(), IsOk());
  ASSERT_THAT(harness->attempts, SizeIs(1));
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/ReadObject");
}

TEST_F(GrpcMetricsStubTest, AsyncWriteObjectRecordsTtfbAndFinish) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncWriteObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncInsertStream>();
        EXPECT_CALL(*stream, Start)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(make_ready_future(
                StatusOr<google::storage::v2::WriteObjectResponse>(
                    google::storage::v2::WriteObjectResponse{})))));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});
  auto stream =
      stub->AsyncWriteObject(cq, std::make_shared<grpc::ClientContext>(), opts);
  ASSERT_NE(stream, nullptr);

  EXPECT_TRUE(stream->Start().get());
  google::storage::v2::WriteObjectRequest req;
  req.set_finish_write(true);
  EXPECT_TRUE(stream->Write(req, grpc::WriteOptions{}).get());
  ASSERT_STATUS_OK(stream->Finish().get());

  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_EQ(harness->ttfb[0].attrs["gcp.storage.operation"], "WriteObject");
  ASSERT_THAT(harness->attempts, SizeIs(1));
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/WriteObject");
}

TEST_F(GrpcMetricsStubTest, AsyncWriteObjectWritesDoneAloneRecordsTtfb) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncWriteObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncInsertStream>();
        EXPECT_CALL(*stream, Start)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, WritesDone)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(make_ready_future(
                StatusOr<google::storage::v2::WriteObjectResponse>(
                    google::storage::v2::WriteObjectResponse{})))));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});
  auto stream =
      stub->AsyncWriteObject(cq, std::make_shared<grpc::ClientContext>(), opts);
  ASSERT_NE(stream, nullptr);

  EXPECT_TRUE(stream->Start().get());
  EXPECT_TRUE(stream->WritesDone().get());
  ASSERT_STATUS_OK(stream->Finish().get());

  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_EQ(harness->ttfb[0].attrs["gcp.storage.operation"], "WriteObject");
}

TEST_F(GrpcMetricsStubTest,
       AsyncBidiReadObjectNormalizesOperationAndRecordsTtfb) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, StartWithCorkedInitialMetadata)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(ByMove(make_ready_future(std::make_optional(
                google::storage::v2::BidiReadObjectResponse{})))))
            .WillOnce(Return(ByMove(make_ready_future(std::make_optional(
                google::storage::v2::BidiReadObjectResponse{})))))
            .WillOnce(Return(ByMove(make_ready_future(
                std::optional<
                    google::storage::v2::BidiReadObjectResponse>{}))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(make_ready_future(Status{}))));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});
  auto stream = stub->AsyncBidiReadObject(
      cq, std::make_shared<grpc::ClientContext>(), opts);
  ASSERT_NE(stream, nullptr);

  EXPECT_TRUE(stream->StartWithCorkedInitialMetadata().get());
  EXPECT_TRUE(
      stream->Write(google::storage::v2::BidiReadObjectRequest{}, {}).get());
  EXPECT_TRUE(stream->Read().get().has_value());
  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_EQ(harness->ttfb[0].attrs["gcp.storage.operation"], "ReadObject");
  EXPECT_TRUE(stream->Read().get().has_value());
  EXPECT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_FALSE(stream->Read().get().has_value());
  EXPECT_THAT(stream->Finish().get(), IsOk());

  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["gcp.storage.operation"], "ReadObject");
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/BidiReadObject");
}

TEST_F(GrpcMetricsStubTest, AsyncBidiWriteObjectRecordsTtfbOnceOnFirstRead) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Write)
            .WillRepeatedly(
                [](google::storage::v2::BidiWriteObjectRequest const&,
                   grpc::WriteOptions) { return make_ready_future(true); });
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(ByMove(make_ready_future(std::make_optional(
                google::storage::v2::BidiWriteObjectResponse{})))))
            .WillOnce(Return(ByMove(make_ready_future(std::make_optional(
                google::storage::v2::BidiWriteObjectResponse{})))));
        EXPECT_CALL(*stream, WritesDone)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(make_ready_future(Status{}))));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});
  auto stream = stub->AsyncBidiWriteObject(
      cq, std::make_shared<grpc::ClientContext>(), opts);
  ASSERT_NE(stream, nullptr);

  EXPECT_TRUE(stream->Start().get());
  google::storage::v2::BidiWriteObjectRequest flush_req;
  flush_req.set_flush(true);
  EXPECT_TRUE(stream->Write(flush_req, {}).get());
  EXPECT_TRUE(stream->Read().get().has_value());
  ASSERT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_EQ(harness->ttfb[0].attrs["gcp.storage.operation"], "WriteObject");

  google::storage::v2::BidiWriteObjectRequest final_req;
  final_req.set_finish_write(true);
  EXPECT_TRUE(stream->Write(final_req, {}).get());
  EXPECT_TRUE(stream->Read().get().has_value());
  EXPECT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_TRUE(stream->WritesDone().get());
  EXPECT_THAT(stream->Finish().get(), IsOk());

  // Finish must not duplicate TTFB.
  EXPECT_THAT(harness->ttfb, SizeIs(1));
  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["gcp.storage.operation"], "WriteObject");
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.method"],
            "google.storage.v2.Storage/BidiWriteObject");
}

TEST_F(GrpcMetricsStubTest, AsyncBidiWriteObjectFinishWithoutRead) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(make_ready_future(Status{}))));
        return stream;
      })
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const& ctx,
                       google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Finish).WillOnce([this, ctx] {
          SetServerMetadata(*ctx,
                            {{{"x-guploader-uploadid", "up-no-flush"}}, {}});
          return make_ready_future(Status(StatusCode::kAborted, "unflushed"));
        });
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});

  // Flushed write finishing without Read() records TTFB on Finish().
  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    google::storage::v2::BidiWriteObjectRequest req;
    req.set_flush(true);
    EXPECT_TRUE(stream->Write(req, {}).get());
    EXPECT_THAT(stream->Finish().get(), IsOk());
  }
  ASSERT_THAT(harness->ttfb, SizeIs(1));

  // Unflushed write failing on Finish() does not record TTFB.
  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    EXPECT_THAT(stream->Finish().get(), StatusIs(StatusCode::kAborted));
  }
  EXPECT_THAT(harness->ttfb, SizeIs(1));
  EXPECT_THAT(harness->attempts, SizeIs(2));
}

TEST_F(GrpcMetricsStubTest,
       AbandonedAsyncStreamRecordsCancelledAndForwardsControlMethods) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Cancel).Times(1);
        EXPECT_CALL(*stream, GetRequestMetadata)
            .WillOnce(Return(RpcMetadata{{{"k", "v"}}, {}}));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(
      Options{}.set<GrpcAttemptIdempotencyTokenOption>("tok-abandoned"));
  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    ASSERT_NE(stream, nullptr);
    stream->Cancel();
    RpcMetadata const md = stream->GetRequestMetadata();
    EXPECT_THAT(md.headers, ::testing::Contains(::testing::Pair("k", "v")));
  }

  ASSERT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(harness->attempts[0].attrs["error.type"], "CANCELLED");
  ASSERT_THAT(harness->errors, SizeIs(1));
  ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["error.type"], "CANCELLED");
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["rpc.response.status_code"],
            "CANCELLED");
  EXPECT_EQ(harness->rpc_call_duration[0].attrs["network.path"], "unknown");
  EXPECT_THAT(harness->ttfb, IsEmpty());
  EXPECT_THAT(harness->server_unreached, IsEmpty());

  // Abandoned stream must not poison the retry tracker for the same token.
  EXPECT_CALL(*mock, GetObject).WillOnce(Return(google::storage::v2::Object{}));
  grpc::ClientContext ctx;
  ASSERT_STATUS_OK(stub->GetObject(ctx, *opts, {}));
  EXPECT_THAT(harness->retries, IsEmpty());
}

TEST_F(GrpcMetricsStubTest,
       AsyncBidiWriteSkipsPreFlushReadTtfbAndTracksAbortedRetry) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&harness](CompletionQueue const&,
                           std::shared_ptr<grpc::ClientContext> const&,
                           google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Read)
            // First Read() is the appendable open reply (before any flush).
            .WillOnce([&harness] {
              harness->clock->AdvanceTime(std::chrono::milliseconds(50));
              return make_ready_future(std::make_optional(
                  google::storage::v2::BidiWriteObjectResponse{}));
            })
            // Second Read() arrives 30ms after flush.
            .WillOnce([&harness] {
              harness->clock->AdvanceTime(std::chrono::milliseconds(30));
              return make_ready_future(std::make_optional(
                  google::storage::v2::BidiWriteObjectResponse{}));
            });
        EXPECT_CALL(*stream, Finish).WillOnce([&harness] {
          harness->clock->AdvanceTime(std::chrono::milliseconds(20));
          return make_ready_future(Status(StatusCode::kAborted, "aborted"));
        });
        return stream;
      })
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(make_ready_future(Status{}))));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(
      Options{}.set<GrpcAttemptIdempotencyTokenOption>("tok-bidi-abort"));

  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    ASSERT_NE(stream, nullptr);
    // Open reply before any flush must NOT consume the TTFB slot.
    EXPECT_TRUE(stream->Read().get().has_value());
    EXPECT_THAT(harness->ttfb, IsEmpty());

    google::storage::v2::BidiWriteObjectRequest flush_req;
    flush_req.set_flush(true);
    EXPECT_TRUE(stream->Write(flush_req, {}).get());
    EXPECT_TRUE(stream->Read().get().has_value());
    ASSERT_THAT(harness->ttfb, SizeIs(1));
    EXPECT_THAT(harness->ttfb[0].value, ::testing::DoubleNear(0.030, 1e-9));

    EXPECT_THAT(stream->Finish().get(), StatusIs(StatusCode::kAborted));
    ASSERT_THAT(harness->rpc_call_duration, SizeIs(1));
    EXPECT_THAT(harness->rpc_call_duration[0].value,
                ::testing::DoubleNear(0.100, 1e-9));
  }

  // Second attempt with same token must emit retry with error.type=ABORTED
  // (AsyncStatusTraits treats kAborted as retryable). Also tests
  // is_last_message() flush trigger.
  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    ASSERT_NE(stream, nullptr);
    grpc::WriteOptions write_opts;
    write_opts.set_last_message();
    EXPECT_TRUE(
        stream->Write(google::storage::v2::BidiWriteObjectRequest{}, write_opts)
            .get());
    EXPECT_THAT(stream->Finish().get(), IsOk());
  }
  ASSERT_THAT(harness->retries, SizeIs(1));
  EXPECT_EQ(harness->retries[0].attrs["error.type"], "ABORTED");
  EXPECT_THAT(harness->ttfb, SizeIs(2));
}

TEST_F(GrpcMetricsStubTest,
       AsyncBidiWritePreFlushReadThenCancelledFlushSkipsTtfb) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([this](CompletionQueue const&,
                       std::shared_ptr<grpc::ClientContext> const& ctx,
                       google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(ByMove(make_ready_future(std::make_optional(
                google::storage::v2::BidiWriteObjectResponse{})))));
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish).WillOnce([this, ctx] {
          SetServerMetadata(*ctx,
                            {{{"x-guploader-uploadid", "up-open-reply"}}, {}});
          return make_ready_future(Status(StatusCode::kCancelled, "cancelled"));
        });
        return stream;
      })
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(ByMove(make_ready_future(std::make_optional(
                google::storage::v2::BidiWriteObjectResponse{})))));
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(make_ready_future(
                Status(StatusCode::kUnavailable, "reset after flush")))));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});
  google::storage::v2::BidiWriteObjectRequest flush_req;
  flush_req.set_flush(true);

  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    EXPECT_TRUE(stream->Read().get().has_value());
    EXPECT_TRUE(stream->Write(flush_req, {}).get());
    EXPECT_THAT(stream->Finish().get(), StatusIs(StatusCode::kCancelled));
  }
  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    EXPECT_TRUE(stream->Read().get().has_value());
    EXPECT_TRUE(stream->Write(flush_req, {}).get());
    EXPECT_THAT(stream->Finish().get(), StatusIs(StatusCode::kUnavailable));
  }

  EXPECT_THAT(harness->ttfb, IsEmpty());
  // The pre-flush Read() still proves the server was reached.
  EXPECT_THAT(harness->server_unreached, IsEmpty());
  EXPECT_THAT(harness->attempts, SizeIs(2));
}

TEST_F(GrpcMetricsStubTest,
       AsyncBidiWriteObjectFinishWriteAndWritesDoneFlushTriggers) {
  auto harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&harness](CompletionQueue const&,
                           std::shared_ptr<grpc::ClientContext> const&,
                           google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Write)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish).WillOnce([&harness] {
          harness->clock->AdvanceTime(std::chrono::milliseconds(15));
          return make_ready_future(Status{});
        });
        return stream;
      })
      .WillOnce([&harness](CompletionQueue const&,
                           std::shared_ptr<grpc::ClientContext> const&,
                           google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, WritesDone)
            .WillOnce(Return(ByMove(make_ready_future(true))));
        EXPECT_CALL(*stream, Finish).WillOnce([&harness] {
          harness->clock->AdvanceTime(std::chrono::milliseconds(20));
          return make_ready_future(Status{});
        });
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});

  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    harness->clock->AdvanceTime(std::chrono::milliseconds(50));
    google::storage::v2::BidiWriteObjectRequest req;
    req.set_finish_write(true);
    EXPECT_TRUE(stream->Write(req, {}).get());
    EXPECT_THAT(stream->Finish().get(), IsOk());
  }
  {
    auto stream = stub->AsyncBidiWriteObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    harness->clock->AdvanceTime(std::chrono::milliseconds(60));
    EXPECT_TRUE(stream->WritesDone().get());
    EXPECT_THAT(stream->Finish().get(), IsOk());
  }

  ASSERT_THAT(harness->ttfb, SizeIs(2));
  EXPECT_THAT(harness->ttfb[0].value, ::testing::DoubleNear(0.015, 1e-9));
  EXPECT_THAT(harness->ttfb[1].value, ::testing::DoubleNear(0.020, 1e-9));
}

TEST_F(GrpcMetricsStubTest,
       AsyncReadFirstNulloptPreResponseAndDeferredFinishAfterDestroy) {
  std::vector<storage::testing::ActiveRequestEvent> active_events;
  auto harness = MakeHarness();
  auto current_active = [&active_events] {
    return storage::testing::CurrentActiveRequests(active_events);
  };
  harness->config.debug_request_metrics =
      storage::testing::MakeActiveRequestDebugMetrics(&active_events,
                                                      "storage.googleapis.com");
  auto mock = std::make_shared<MockStorageStub>();
  promise<Status> deferred_bidi_finish;
  promise<Status> deferred_read_finish;

  EXPECT_CALL(*mock, AsyncReadObject)
      .WillOnce([](CompletionQueue const&,
                   std::shared_ptr<grpc::ClientContext> const&,
                   google::cloud::internal::ImmutableOptions const&,
                   google::storage::v2::ReadObjectRequest const&) {
        auto stream = std::make_unique<MockAsyncObjectMediaStream>();
        EXPECT_CALL(*stream, Read)
            .WillOnce(Return(ByMove(make_ready_future(
                std::optional<google::storage::v2::ReadObjectResponse>{}))));
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(
                make_ready_future(Status(StatusCode::kUnavailable, "nope")))));
        return stream;
      })
      .WillOnce([&deferred_read_finish](
                    CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&,
                    google::storage::v2::ReadObjectRequest const&) {
        auto stream = std::make_unique<MockAsyncObjectMediaStream>();
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(deferred_read_finish.get_future())));
        return stream;
      });
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce([&deferred_bidi_finish](
                    CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&) {
        auto stream = std::make_unique<MockAsyncBidiReadObjectStream>();
        EXPECT_CALL(*stream, Finish)
            .WillOnce(Return(ByMove(deferred_bidi_finish.get_future())));
        return stream;
      });

  auto stub = MakeStorageMetricsStub(mock, harness->config);
  CompletionQueue cq;
  auto opts = google::cloud::internal::MakeImmutableOptions(Options{});

  // 1. First Read() returns std::nullopt + pre-response error -> no TTFB,
  // emits server.unreached.
  {
    auto stream = stub->AsyncReadObject(
        cq, std::make_shared<grpc::ClientContext>(), opts, {});
    EXPECT_FALSE(stream->Read().get().has_value());
    EXPECT_THAT(stream->Finish().get(), StatusIs(StatusCode::kUnavailable));
  }
  EXPECT_THAT(harness->ttfb, IsEmpty());
  ASSERT_THAT(harness->server_unreached, SizeIs(1));
  EXPECT_EQ(harness->server_unreached[0].attrs["error.type"], "UNAVAILABLE");

  // 2. Finish() resolves after wrapper is destroyed -> does not record
  // abandoned CANCELLED; records the resolved status once.
  future<Status> pending_bidi_finish;
  {
    auto stream = stub->AsyncBidiReadObject(
        cq, std::make_shared<grpc::ClientContext>(), opts);
    pending_bidi_finish = stream->Finish();
  }
  EXPECT_THAT(harness->attempts, SizeIs(1));
  EXPECT_EQ(current_active(), 1);
  deferred_bidi_finish.set_value(Status{});
  EXPECT_THAT(pending_bidi_finish.get(), IsOk());
  EXPECT_EQ(current_active(), 0);
  ASSERT_THAT(harness->attempts, SizeIs(2));
  EXPECT_EQ(harness->attempts[1].attrs["error.type"], "OK");

  future<Status> pending_read_finish;
  {
    auto stream = stub->AsyncReadObject(
        cq, std::make_shared<grpc::ClientContext>(), opts, {});
    pending_read_finish = stream->Finish();
  }
  EXPECT_THAT(harness->attempts, SizeIs(2));
  EXPECT_EQ(current_active(), 1);
  deferred_read_finish.set_value(Status(StatusCode::kInternal, "late error"));
  EXPECT_THAT(pending_read_finish.get(), StatusIs(StatusCode::kInternal));
  EXPECT_EQ(current_active(), 0);
  ASSERT_THAT(harness->attempts, SizeIs(3));
  EXPECT_EQ(harness->attempts[2].attrs["error.type"], "INTERNAL");
}

TEST_F(GrpcMetricsStubTest, RecordsActiveRequestsAcrossLifecycleAndErrors) {
  std::vector<storage::testing::ActiveRequestEvent> events;
  auto current_active = [&events] {
    return storage::testing::CurrentActiveRequests(events);
  };

  auto counting_clock = std::make_shared<CountingSteadyClock>();

  // Debug-only config must not be skipped by MakeStorageMetricsStub.
  GrpcAttemptMetricsConfig debug_only;
  debug_only.clock = counting_clock;
  debug_only.debug_request_metrics =
      storage::testing::MakeActiveRequestDebugMetrics(&events,
                                                      "storage.googleapis.com");

  auto mock = std::make_shared<MockStorageStub>();
  std::int64_t active_during_unary = 0;
  EXPECT_CALL(*mock, GetObject)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    google::storage::v2::GetObjectRequest const&) {
        active_during_unary = current_active();
        return google::storage::v2::Object{};
      });

  promise<StatusOr<google::storage::v2::Object>> async_p;
#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  auto broken_p =
      std::make_unique<promise<StatusOr<google::storage::v2::Object>>>();
#endif
  auto& async_exp = EXPECT_CALL(*mock, AsyncComposeObject)
                        .WillOnce(Return(ByMove(async_p.get_future())));
#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  async_exp.WillOnce(Return(ByMove(broken_p->get_future())));
#else
  (void)async_exp;
#endif

  auto read_eof = std::make_unique<MockObjectMediaStream>();
  EXPECT_CALL(*read_eof, Read)
      .WillOnce(Return(std::optional<Status>{}))
      .WillOnce(Return(Status{}));
  auto read_err = std::make_unique<MockObjectMediaStream>();
  EXPECT_CALL(*read_err, Read)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "stream reset")));
  auto read_abandoned = std::make_unique<MockObjectMediaStream>();
  EXPECT_CALL(*mock, ReadObject)
      .WillOnce(Return(ByMove(std::move(read_eof))))
      .WillOnce(Return(ByMove(std::move(read_err))))
      .WillOnce(Return(ByMove(std::move(read_abandoned))))
      .WillOnce(Return(
          ByMove(std::unique_ptr<google::cloud::internal::StreamingReadRpc<
                     google::storage::v2::ReadObjectResponse>>(nullptr))));

#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  auto async_read_p = std::make_unique<promise<Status>>();
  auto async_read_stream = std::make_unique<MockAsyncObjectMediaStream>();
  EXPECT_CALL(*async_read_stream, Finish)
      .WillOnce(Return(ByMove(async_read_p->get_future())));
  EXPECT_CALL(*mock, AsyncReadObject)
      .WillOnce(Return(ByMove(std::move(async_read_stream))));

  auto async_write_p = std::make_unique<
      promise<StatusOr<google::storage::v2::WriteObjectResponse>>>();
  auto async_write_stream = std::make_unique<MockAsyncInsertStream>();
  EXPECT_CALL(*async_write_stream, Finish)
      .WillOnce(Return(ByMove(async_write_p->get_future())));
  EXPECT_CALL(*mock, AsyncWriteObject)
      .WillOnce(Return(ByMove(std::move(async_write_stream))));

  auto bidi_read_p = std::make_unique<promise<Status>>();
  auto bidi_read_stream = std::make_unique<MockAsyncBidiReadObjectStream>();
  EXPECT_CALL(*bidi_read_stream, Finish)
      .WillOnce(Return(ByMove(bidi_read_p->get_future())));
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce(Return(ByMove(std::move(bidi_read_stream))));

  auto bidi_write_p = std::make_unique<promise<Status>>();
  auto bidi_write_stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
  EXPECT_CALL(*bidi_write_stream, Finish)
      .WillOnce(Return(ByMove(bidi_write_p->get_future())));
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce(Return(ByMove(std::move(bidi_write_stream))));
#endif

  std::shared_ptr<StorageStub> stub = MakeStorageMetricsStub(mock, debug_only);
  ASSERT_NE(stub, mock);
  CompletionQueue cq;
  google::cloud::internal::ImmutableOptions const opts =
      google::cloud::internal::MakeImmutableOptions(Options{});

  // 1. Sync unary.
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{66}));
    grpc::ClientContext ctx;
    ASSERT_STATUS_OK(stub->GetObject(ctx, Options{}, {}));
  }
  auto check_pair = [&](std::size_t idx, std::string_view expected_op,
                        std::int64_t expected_marker) {
    SCOPED_TRACE(idx);
    ASSERT_GE(events.size(), idx + 2U);
    EXPECT_EQ(events[idx].delta, 1);
    EXPECT_EQ(events[idx + 1].delta, -1);
    EXPECT_EQ(events[idx].attrs["rpc.system.name"], "grpc");
    EXPECT_EQ(events[idx].attrs["gcp.storage.operation"], expected_op);
    EXPECT_EQ(events[idx].attrs.count("network.path"), 0U);
    EXPECT_EQ(events[idx + 1].attrs, events[idx].attrs);
    EXPECT_EQ(events[idx].marker, expected_marker);
    EXPECT_EQ(events[idx + 1].marker, expected_marker);
  };

  EXPECT_EQ(active_during_unary, 1);
  EXPECT_EQ(current_active(), 0);
  ASSERT_EQ(events.size(), 2U);
  check_pair(0U, "GetObject", 66);

  // 2. Async unary completion after detaching trace_marker pins captured ctx.
  future<StatusOr<google::storage::v2::Object>> af;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{77}));
    af = stub->AsyncComposeObject(cq, std::make_shared<grpc::ClientContext>(),
                                  opts, {});
  }
  EXPECT_EQ(current_active(), 1);
  async_p.set_value(google::storage::v2::Object{});
  ASSERT_STATUS_OK(af.get());
  EXPECT_EQ(current_active(), 0);
  ASSERT_EQ(events.size(), 4U);
  check_pair(2U, "ComposeObject", 77);

  // 3. Streaming read EOF, abandonment, and null stream.
  using ReadStreamPtr =
      std::unique_ptr<google::cloud::internal::StreamingReadRpc<
          google::storage::v2::ReadObjectResponse>>;
  {
    ReadStreamPtr s = stub->ReadObject(std::make_shared<grpc::ClientContext>(),
                                       Options{}, {});
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(current_active(), 1);
    google::storage::v2::ReadObjectResponse resp;
    EXPECT_FALSE(s->Read(&resp).has_value());
    EXPECT_EQ(current_active(), 1);
    EXPECT_TRUE(s->Read(&resp).has_value());
    EXPECT_EQ(current_active(), 0);
  }
  EXPECT_EQ(current_active(), 0);
  {
    ReadStreamPtr s = stub->ReadObject(std::make_shared<grpc::ClientContext>(),
                                       Options{}, {});
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(current_active(), 1);
    google::storage::v2::ReadObjectResponse resp;
    std::optional<Status> const status = s->Read(&resp);
    ASSERT_TRUE(status.has_value());
    EXPECT_THAT(*status, StatusIs(StatusCode::kUnavailable));
    EXPECT_EQ(current_active(), 0);
  }
  EXPECT_EQ(current_active(), 0);
  {
    ReadStreamPtr s = stub->ReadObject(std::make_shared<grpc::ClientContext>(),
                                       Options{}, {});
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(current_active(), 1);
  }
  EXPECT_EQ(current_active(), 0);
  EXPECT_EQ(
      stub->ReadObject(std::make_shared<grpc::ClientContext>(), Options{}, {}),
      nullptr);
  EXPECT_EQ(current_active(), 0);
  check_pair(4U, "ReadObject", 0);
  check_pair(6U, "ReadObject", 0);
  check_pair(8U, "ReadObject", 0);
  check_pair(10U, "ReadObject", 0);

#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  // 4. Broken async unary & streaming Finish() promises decrement before
  // downstream .then() runs, even while the stream wrapper stays alive.
  {
    std::int64_t active_at_downstream = -1;
    future<void> done =
        stub->AsyncComposeObject(cq, std::make_shared<grpc::ClientContext>(),
                                 opts, {})
            .then([&](future<StatusOr<google::storage::v2::Object>> f) {
              active_at_downstream = current_active();
              EXPECT_THROW((void)f.get(), std::future_error);
            });
    EXPECT_EQ(current_active(), 1);
    broken_p.reset();
    done.get();
    EXPECT_EQ(active_at_downstream, 0);
  }
  auto check_broken_finish = [&](char const* label, auto stream, auto& prom) {
    SCOPED_TRACE(label);
    ASSERT_NE(stream, nullptr);
    std::int64_t active_at_downstream = -1;
    future<void> done = stream->Finish().then([&](auto f) {
      active_at_downstream = current_active();
      EXPECT_THROW((void)f.get(), std::future_error);
    });
    EXPECT_EQ(current_active(), 1);
    prom.reset();
    done.get();
    EXPECT_EQ(active_at_downstream, 0);
  };
  check_broken_finish(
      "AsyncReadObject",
      stub->AsyncReadObject(cq, std::make_shared<grpc::ClientContext>(), opts,
                            {}),
      async_read_p);
  check_broken_finish(
      "AsyncWriteObject",
      stub->AsyncWriteObject(cq, std::make_shared<grpc::ClientContext>(), opts),
      async_write_p);
  check_broken_finish("AsyncBidiReadObject",
                      stub->AsyncBidiReadObject(
                          cq, std::make_shared<grpc::ClientContext>(), opts),
                      bidi_read_p);
  check_broken_finish("AsyncBidiWriteObject",
                      stub->AsyncBidiWriteObject(
                          cq, std::make_shared<grpc::ClientContext>(), opts),
                      bidi_write_p);
  EXPECT_EQ(events.size(), 22U);
  check_pair(12U, "ComposeObject", 0);
  check_pair(14U, "ReadObject", 0);
  check_pair(16U, "WriteObject", 0);
  check_pair(18U, "ReadObject", 0);
  check_pair(20U, "WriteObject", 0);
#else
  EXPECT_EQ(events.size(), 12U);
#endif

  // 5. Non-exception async stream normal Finish(), flush, and abandonment.
  {
    std::size_t const before = events.size();
    auto stream_mock = std::make_shared<MockStorageStub>();
    auto ok_stream = std::make_unique<MockAsyncObjectMediaStream>();
    promise<Status> ok_p;
    EXPECT_CALL(*ok_stream, Read).WillOnce([] {
      return make_ready_future(
          std::optional<google::storage::v2::ReadObjectResponse>{});
    });
    EXPECT_CALL(*ok_stream, Finish).WillOnce(Return(ByMove(ok_p.get_future())));
    auto abandoned_stream = std::make_unique<MockAsyncBidiReadObjectStream>();
    EXPECT_CALL(*abandoned_stream, Read).WillOnce([] {
      google::storage::v2::BidiReadObjectResponse resp;
      resp.mutable_metadata()->set_size(7);
      return make_ready_future(std::make_optional(std::move(resp)));
    });
    auto flush_stream = std::make_unique<MockAsyncBidiWriteObjectStream>();
    EXPECT_CALL(*flush_stream, WritesDone).WillOnce([] {
      return make_ready_future(true);
    });
    EXPECT_CALL(*flush_stream, Read).WillOnce([] {
      google::storage::v2::BidiWriteObjectResponse resp;
      resp.set_persisted_size(12);
      return make_ready_future(std::make_optional(std::move(resp)));
    });
    EXPECT_CALL(*stream_mock, AsyncReadObject)
        .WillOnce(Return(ByMove(std::move(ok_stream))));
    EXPECT_CALL(*stream_mock, AsyncBidiReadObject)
        .WillOnce(Return(ByMove(std::move(abandoned_stream))));
    EXPECT_CALL(*stream_mock, AsyncBidiWriteObject)
        .WillOnce(Return(ByMove(std::move(flush_stream))));
    std::shared_ptr<StorageStub> stream_stub =
        MakeStorageMetricsStub(stream_mock, debug_only);
    using AsyncReadStreamPtr =
        std::unique_ptr<google::cloud::internal::AsyncStreamingReadRpc<
            google::storage::v2::ReadObjectResponse>>;
    using AsyncBidiReadStreamPtr =
        std::unique_ptr<google::cloud::AsyncStreamingReadWriteRpc<
            google::storage::v2::BidiReadObjectRequest,
            google::storage::v2::BidiReadObjectResponse>>;
    using AsyncBidiWriteStreamPtr =
        std::unique_ptr<google::cloud::AsyncStreamingReadWriteRpc<
            google::storage::v2::BidiWriteObjectRequest,
            google::storage::v2::BidiWriteObjectResponse>>;
    {
      AsyncReadStreamPtr s = stream_stub->AsyncReadObject(
          cq, std::make_shared<grpc::ClientContext>(), opts, {});
      EXPECT_EQ(current_active(), 1);
      EXPECT_FALSE(s->Read().get().has_value());
      EXPECT_EQ(current_active(), 1);
      future<Status> f = s->Finish();
      ok_p.set_value(Status{});
      EXPECT_STATUS_OK(f.get());
      EXPECT_EQ(current_active(), 0);
    }
    {
      AsyncBidiReadStreamPtr s = stream_stub->AsyncBidiReadObject(
          cq, std::make_shared<grpc::ClientContext>(), opts);
      EXPECT_EQ(current_active(), 1);
      std::optional<google::storage::v2::BidiReadObjectResponse> msg =
          s->Read().get();
      ASSERT_TRUE(msg.has_value());
      EXPECT_EQ(msg->metadata().size(), 7);
      EXPECT_EQ(current_active(), 1);
    }
    {
      AsyncBidiWriteStreamPtr s = stream_stub->AsyncBidiWriteObject(
          cq, std::make_shared<grpc::ClientContext>(), opts);
      EXPECT_TRUE(s->WritesDone().get());
      EXPECT_EQ(current_active(), 1);
      std::optional<google::storage::v2::BidiWriteObjectResponse> msg =
          s->Read().get();
      ASSERT_TRUE(msg.has_value());
      EXPECT_EQ(msg->persisted_size(), 12);
      EXPECT_EQ(current_active(), 1);
    }
    EXPECT_EQ(current_active(), 0);
    check_pair(before, "ReadObject", 0);
    check_pair(before + 2U, "ReadObject", 0);
    check_pair(before + 4U, "WriteObject", 0);
    EXPECT_EQ(events.size(), before + 6U);
  }
  EXPECT_EQ(counting_clock->calls.load(), 0);

  // 6. Combined standard + debug config records both without interfering.
  {
    std::unique_ptr<MetricsHarness> h = MakeHarness();
    h->config.debug_request_metrics =
        storage::testing::MakeActiveRequestDebugMetrics(
            &events, "storage.googleapis.com");
    std::size_t const before = events.size();
    auto unary_mock = std::make_shared<MockStorageStub>();
    EXPECT_CALL(*unary_mock, GetObject)
        .WillOnce(Return(google::storage::v2::Object{}));
    std::shared_ptr<StorageStub> combined =
        MakeStorageMetricsStub(unary_mock, h->config);
    grpc::ClientContext ctx;
    ASSERT_STATUS_OK(combined->GetObject(ctx, Options{}, {}));
    EXPECT_THAT(h->attempts, SizeIs(1));
    EXPECT_EQ(events.size(), before + 2U);
    EXPECT_EQ(current_active(), 0);
    check_pair(before, "GetObject", 0);

    // Combined sync streaming read decrements on EOF while stream stays alive.
    std::size_t const read_before = events.size();
    auto combined_mock = std::make_shared<MockStorageStub>();
    auto combined_read = std::make_unique<MockObjectMediaStream>();
    EXPECT_CALL(*combined_read, Read)
        .WillOnce(Return(std::optional<Status>{}))
        .WillOnce(Return(Status{}));
    EXPECT_CALL(*combined_mock, ReadObject)
        .WillOnce(Return(ByMove(std::move(combined_read))));
    std::shared_ptr<StorageStub> combined_stream_stub =
        MakeStorageMetricsStub(combined_mock, h->config);
    {
      ReadStreamPtr s = combined_stream_stub->ReadObject(
          std::make_shared<grpc::ClientContext>(), Options{}, {});
      ASSERT_NE(s, nullptr);
      EXPECT_EQ(current_active(), 1);
      google::storage::v2::ReadObjectResponse resp;
      EXPECT_FALSE(s->Read(&resp).has_value());
      EXPECT_EQ(current_active(), 1);
      std::optional<Status> const eof = s->Read(&resp);
      ASSERT_TRUE(eof.has_value());
      EXPECT_STATUS_OK(*eof);
      EXPECT_EQ(current_active(), 0);
      ASSERT_THAT(h->attempts, SizeIs(2));
      EXPECT_EQ(h->attempts[1].attrs["gcp.storage.operation"], "ReadObject");
      EXPECT_EQ(h->attempts[1].attrs["error.type"], "OK");
      EXPECT_THAT(h->errors, IsEmpty());
    }
    EXPECT_EQ(events.size(), read_before + 2U);
    check_pair(read_before, "ReadObject", 0);
  }

  // 7. Concurrent sync WriteObject streams track 2 -> 1 -> 0 across Close()
  // while both wrappers stay alive.
  {
    std::size_t const before = events.size();
    auto write_mock = std::make_shared<MockStorageStub>();
    auto w1_inner = std::make_unique<MockInsertStream>();
    EXPECT_CALL(*w1_inner, Close)
        .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
    auto w2_inner = std::make_unique<MockInsertStream>();
    EXPECT_CALL(*w2_inner, Close)
        .WillOnce(Return(google::storage::v2::WriteObjectResponse{}));
    EXPECT_CALL(*write_mock, WriteObject)
        .WillOnce(Return(ByMove(std::move(w1_inner))))
        .WillOnce(Return(ByMove(std::move(w2_inner))));
    std::shared_ptr<StorageStub> write_stub =
        MakeStorageMetricsStub(write_mock, debug_only);
    using SyncWritePtr =
        std::unique_ptr<google::cloud::internal::StreamingWriteRpc<
            google::storage::v2::WriteObjectRequest,
            google::storage::v2::WriteObjectResponse>>;
    SyncWritePtr w1 = write_stub->WriteObject(
        std::make_shared<grpc::ClientContext>(), Options{});
    EXPECT_EQ(current_active(), 1);
    SyncWritePtr w2 = write_stub->WriteObject(
        std::make_shared<grpc::ClientContext>(), Options{});
    EXPECT_EQ(current_active(), 2);
    EXPECT_STATUS_OK(w1->Close());
    EXPECT_EQ(current_active(), 1);
    EXPECT_STATUS_OK(w2->Close());
    EXPECT_EQ(current_active(), 0);
    w1.reset();
    w2.reset();
    EXPECT_EQ(current_active(), 0);
    EXPECT_EQ(events.size(), before + 4U);
    EXPECT_EQ(events[before].delta, 1);
    EXPECT_EQ(events[before + 1U].delta, 1);
    EXPECT_EQ(events[before + 2U].delta, -1);
    EXPECT_EQ(events[before + 3U].delta, -1);
    for (std::size_t i = before; i < before + 4U; ++i) {
      EXPECT_EQ(events[i].attrs["gcp.storage.operation"], "WriteObject");
    }
  }
}

TEST_F(GrpcMetricsStubTest,
       AsyncReadTracksFirstMessageWithOnlyServerUnreached) {
  std::unique_ptr<MetricsHarness> harness = MakeHarness();
  auto mock = std::make_shared<MockStorageStub>();
  auto with_msg = std::make_unique<MockAsyncObjectMediaStream>();
  EXPECT_CALL(*with_msg, Read).WillOnce([] {
    return make_ready_future(
        std::make_optional(google::storage::v2::ReadObjectResponse{}));
  });
  EXPECT_CALL(*with_msg, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kUnavailable, "reset"));
  });
  auto without_msg = std::make_unique<MockAsyncObjectMediaStream>();
  EXPECT_CALL(*without_msg, Read).WillOnce([] {
    return make_ready_future(
        std::optional<google::storage::v2::ReadObjectResponse>{});
  });
  EXPECT_CALL(*without_msg, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kUnavailable, "reset"));
  });
  auto bidi_with_msg = std::make_unique<MockAsyncBidiReadObjectStream>();
  EXPECT_CALL(*bidi_with_msg, Read).WillOnce([] {
    return make_ready_future(
        std::make_optional(google::storage::v2::BidiReadObjectResponse{}));
  });
  EXPECT_CALL(*bidi_with_msg, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kUnavailable, "reset"));
  });
  auto bidi_without_msg = std::make_unique<MockAsyncBidiReadObjectStream>();
  EXPECT_CALL(*bidi_without_msg, Read).WillOnce([] {
    return make_ready_future(
        std::optional<google::storage::v2::BidiReadObjectResponse>{});
  });
  EXPECT_CALL(*bidi_without_msg, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kUnavailable, "reset"));
  });
  auto bidi_write_with_msg = std::make_unique<MockAsyncBidiWriteObjectStream>();
  EXPECT_CALL(*bidi_write_with_msg, Read).WillOnce([] {
    return make_ready_future(
        std::make_optional(google::storage::v2::BidiWriteObjectResponse{}));
  });
  EXPECT_CALL(*bidi_write_with_msg, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kUnavailable, "reset"));
  });
  auto bidi_write_without_msg =
      std::make_unique<MockAsyncBidiWriteObjectStream>();
  EXPECT_CALL(*bidi_write_without_msg, Read).WillOnce([] {
    return make_ready_future(
        std::optional<google::storage::v2::BidiWriteObjectResponse>{});
  });
  EXPECT_CALL(*bidi_write_without_msg, Finish).WillOnce([] {
    return make_ready_future(Status(StatusCode::kUnavailable, "reset"));
  });
  EXPECT_CALL(*mock, AsyncReadObject)
      .WillOnce(Return(ByMove(std::move(with_msg))))
      .WillOnce(Return(ByMove(std::move(without_msg))));
  EXPECT_CALL(*mock, AsyncBidiReadObject)
      .WillOnce(Return(ByMove(std::move(bidi_with_msg))))
      .WillOnce(Return(ByMove(std::move(bidi_without_msg))));
  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce(Return(ByMove(std::move(bidi_write_with_msg))))
      .WillOnce(Return(ByMove(std::move(bidi_write_without_msg))));

  auto counting_clock = std::make_shared<CountingSteadyClock>();
  GrpcAttemptMetricsConfig partial;
  partial.clock = counting_clock;
  partial.server_unreached_metrics = harness->config.server_unreached_metrics;
  std::shared_ptr<StorageStub> stub =
      MakeStorageMetricsStub(mock, std::move(partial));
  CompletionQueue cq;
  google::cloud::internal::ImmutableOptions const opts =
      google::cloud::internal::MakeImmutableOptions(Options{});
  std::unique_ptr<google::cloud::internal::AsyncStreamingReadRpc<
      google::storage::v2::ReadObjectResponse>>
      stream = stub->AsyncReadObject(
          cq, std::make_shared<grpc::ClientContext>(), opts, {});
  ASSERT_NE(stream, nullptr);
  EXPECT_TRUE(stream->Read().get().has_value());
  EXPECT_THAT(stream->Finish().get(), StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(harness->server_unreached, IsEmpty());

  stream = stub->AsyncReadObject(cq, std::make_shared<grpc::ClientContext>(),
                                 opts, {});
  ASSERT_NE(stream, nullptr);
  EXPECT_FALSE(stream->Read().get().has_value());
  EXPECT_THAT(stream->Finish().get(), StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(harness->server_unreached, SizeIs(1));

  using BidiReadStreamPtr =
      std::unique_ptr<google::cloud::AsyncStreamingReadWriteRpc<
          google::storage::v2::BidiReadObjectRequest,
          google::storage::v2::BidiReadObjectResponse>>;
  BidiReadStreamPtr bidi = stub->AsyncBidiReadObject(
      cq, std::make_shared<grpc::ClientContext>(), opts);
  ASSERT_NE(bidi, nullptr);
  EXPECT_TRUE(bidi->Read().get().has_value());
  EXPECT_THAT(bidi->Finish().get(), StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(harness->server_unreached, SizeIs(1));

  bidi = stub->AsyncBidiReadObject(cq, std::make_shared<grpc::ClientContext>(),
                                   opts);
  ASSERT_NE(bidi, nullptr);
  EXPECT_FALSE(bidi->Read().get().has_value());
  EXPECT_THAT(bidi->Finish().get(), StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(harness->server_unreached, SizeIs(2));

  using BidiWriteStreamPtr =
      std::unique_ptr<google::cloud::AsyncStreamingReadWriteRpc<
          google::storage::v2::BidiWriteObjectRequest,
          google::storage::v2::BidiWriteObjectResponse>>;
  BidiWriteStreamPtr bidi_write = stub->AsyncBidiWriteObject(
      cq, std::make_shared<grpc::ClientContext>(), opts);
  ASSERT_NE(bidi_write, nullptr);
  EXPECT_TRUE(bidi_write->Read().get().has_value());
  EXPECT_THAT(bidi_write->Finish().get(), StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(harness->server_unreached, SizeIs(2));

  bidi_write = stub->AsyncBidiWriteObject(
      cq, std::make_shared<grpc::ClientContext>(), opts);
  ASSERT_NE(bidi_write, nullptr);
  EXPECT_FALSE(bidi_write->Read().get().has_value());
  EXPECT_THAT(bidi_write->Finish().get(), StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(harness->server_unreached, SizeIs(3));
  EXPECT_EQ(counting_clock->calls.load(), 0);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#include "google/cloud/ports_undef.inc"

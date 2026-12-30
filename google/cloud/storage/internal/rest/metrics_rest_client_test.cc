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

#include "google/cloud/storage/internal/rest/metrics_rest_client.h"
#include "google/cloud/storage/internal/attempt_metrics.h"
#include "google/cloud/storage/internal/attempt_timing_metrics.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/http_attempt_timing_metrics.h"
#include "google/cloud/storage/internal/network_metrics.h"
#include "google/cloud/storage/internal/server_unreached_metrics.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/internal/http_payload.h"
#include "google/cloud/internal/rest_context.h"
#include "google/cloud/internal/rest_request.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/mock_http_payload.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/mock_rest_response.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/types/span.h"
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
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::rest_internal::HttpPayload;
using ::google::cloud::rest_internal::HttpStatusCode;
using ::google::cloud::rest_internal::RestClient;
using ::google::cloud::rest_internal::RestContext;
using ::google::cloud::rest_internal::RestRequest;
using ::google::cloud::rest_internal::RestResponse;
using ::google::cloud::storage::testing::CapturedMetricAttrs;
using ::google::cloud::storage::testing::ExtractMetricAttrs;
using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockHttpPayload;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::MockRestClient;
using ::google::cloud::testing_util::MockRestResponse;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::ByMove;
using ::testing::DoubleNear;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::Pair;
using ::testing::Return;
using ::testing::StrictMock;

using CounterPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Counter<std::uint64_t>>;
using DoubleHistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
MakeProvider(opentelemetry::nostd::shared_ptr<MockMeter> meter) {
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              std::move(meter))));
  return opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::MeterProvider>(std::move(provider));
}

std::unique_ptr<RestResponse> MakeMockResponse(
    HttpStatusCode code, std::multimap<std::string, std::string> headers,
    std::unique_ptr<HttpPayload> payload) {
  auto resp = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*resp, StatusCode).WillRepeatedly(Return(code));
  EXPECT_CALL(*resp, Headers).WillRepeatedly(Return(std::move(headers)));
  if (payload) {
    EXPECT_CALL(std::move(*resp), ExtractPayload)
        .WillOnce(Return(ByMove(std::move(payload))));
  }
  return resp;
}

std::unique_ptr<RestResponse> MakeMockResponse(
    HttpStatusCode code, std::multimap<std::string, std::string> headers) {
  return MakeMockResponse(code, std::move(headers), nullptr);
}

std::unique_ptr<RestResponse> MakeMockResponse(HttpStatusCode code) {
  return MakeMockResponse(code, {}, nullptr);
}

struct MetricsHarness {
  RestAttemptMetricsConfig config;
  std::vector<CapturedMetricAttrs> attempts;
  std::vector<std::map<std::string, std::string>> errors;
  std::vector<std::map<std::string, std::string>> retries;
  std::vector<std::map<std::string, std::string>> ttfbs;
  std::vector<CapturedMetricAttrs> http_durations;
  std::vector<std::map<std::string, std::string>> server_unreached;
  std::vector<std::int64_t> duration_markers;
};

std::unique_ptr<MetricsHarness> MakeHarness() {
  auto h = std::make_unique<MetricsHarness>();
  MetricsHarness* hp = h.get();

  {
    auto attempts = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*attempts, Add(std::uint64_t{1}, _, _))
        .WillRepeatedly([hp](std::uint64_t,
                             opentelemetry::common::KeyValueIterable const& kv,
                             opentelemetry::context::Context const&) {
          hp->attempts.push_back(ExtractMetricAttrs(kv));
        });
    auto errors = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*errors, Add(std::uint64_t{1}, _, _))
        .WillRepeatedly([hp](std::uint64_t,
                             opentelemetry::common::KeyValueIterable const& kv,
                             opentelemetry::context::Context const&) {
          hp->errors.push_back(ExtractStringMetricAttrs(kv));
        });
    auto retries = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*retries, Add(std::uint64_t{1}, _, _))
        .WillRepeatedly([hp](std::uint64_t,
                             opentelemetry::common::KeyValueIterable const& kv,
                             opentelemetry::context::Context const&) {
          hp->retries.push_back(ExtractStringMetricAttrs(kv));
        });
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter,
                CreateUInt64Counter(Eq("gcp.storage.client.attempts"), _, _))
        .WillOnce(Return(ByMove(CounterPtr(attempts.release()))));
    EXPECT_CALL(*meter,
                CreateUInt64Counter(Eq("gcp.storage.client.errors"), _, _))
        .WillOnce(Return(ByMove(CounterPtr(errors.release()))));
    EXPECT_CALL(*meter,
                CreateUInt64Counter(Eq("gcp.storage.client.retries"), _, _))
        .WillOnce(Return(ByMove(CounterPtr(retries.release()))));
    h->config.attempt_metrics = std::make_shared<AttemptMetrics>(
        MakeProvider(std::move(meter)), "storage.googleapis.com");
  }

  {
    auto ttfb = std::make_unique<MockHistogram<double>>();
    EXPECT_CALL(*ttfb, Record(Ge(0.0), _, _))
        .WillRepeatedly([hp](double,
                             opentelemetry::common::KeyValueIterable const& kv,
                             opentelemetry::context::Context const&) {
          hp->ttfbs.push_back(ExtractStringMetricAttrs(kv));
        });
    auto rpc_dur = std::make_unique<StrictMock<MockHistogram<double>>>();
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter,
                CreateDoubleHistogram(Eq("gcp.storage.client.ttfb"), _, _))
        .WillOnce(Return(ByMove(DoubleHistPtr(ttfb.release()))));
    EXPECT_CALL(*meter,
                CreateDoubleHistogram(Eq("rpc.client.call.duration"), _, _))
        .WillOnce(Return(ByMove(DoubleHistPtr(rpc_dur.release()))));
    h->config.attempt_timing_metrics = std::make_shared<AttemptTimingMetrics>(
        MakeProvider(std::move(meter)), "storage.googleapis.com");
  }

  {
    auto http_dur = std::make_unique<MockHistogram<double>>();
    EXPECT_CALL(*http_dur, Record(Ge(0.0), _, _))
        .WillRepeatedly([hp](double,
                             opentelemetry::common::KeyValueIterable const& kv,
                             opentelemetry::context::Context const& ctx) {
          hp->http_durations.push_back(ExtractMetricAttrs(kv));
          hp->duration_markers.push_back(ExtractMarker(ctx));
        });
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter,
                CreateDoubleHistogram(Eq("http.client.request.duration"), _, _))
        .WillOnce(Return(ByMove(DoubleHistPtr(http_dur.release()))));
    h->config.http_attempt_timing_metrics =
        std::make_shared<HttpAttemptTimingMetrics>(
            MakeProvider(std::move(meter)), "storage.googleapis.com");
  }

  {
    auto unreached = std::make_unique<MockCounter<std::uint64_t>>();
    EXPECT_CALL(*unreached, Add(std::uint64_t{1}, _, _))
        .WillRepeatedly([hp](std::uint64_t,
                             opentelemetry::common::KeyValueIterable const& kv,
                             opentelemetry::context::Context const&) {
          hp->server_unreached.push_back(ExtractStringMetricAttrs(kv));
        });
    opentelemetry::nostd::shared_ptr<MockMeter> meter =
        std::make_shared<MockMeter>();
    EXPECT_CALL(*meter, CreateUInt64Counter(
                            Eq("gcp.storage.client.server.unreached"), _, _))
        .WillOnce(Return(ByMove(CounterPtr(unreached.release()))));
    h->config.server_unreached_metrics =
        std::make_shared<ServerUnreachedMetrics>(MakeProvider(std::move(meter)),
                                                 "storage.googleapis.com");
  }

  return h;
}

TEST(MetricsRestClientTest, StreamingReadRecordsTtfbThenDurationOnEof) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  auto mock_client = std::make_shared<MockRestClient>();
  auto mock_payload = std::make_unique<MockHttpPayload>();
  EXPECT_CALL(*mock_payload, Read)
      .WillOnce([](absl::Span<char> buffer) {
        std::string_view constexpr kChunk = "hello";
        std::copy(kChunk.begin(), kChunk.end(), buffer.begin());
        return kChunk.size();
      })
      .WillOnce(Return(std::size_t{0}));
  EXPECT_CALL(*mock_payload, HasUnreadData)
      .WillOnce(Return(true))
      .WillOnce(Return(true))
      .WillOnce(Return(false));
  EXPECT_CALL(*mock_payload, DebugHeaders)
      .WillOnce(
          Return(std::multimap<std::string, std::string>{{"x-debug", "1"}}));

  auto mock_resp = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*mock_resp, StatusCode)
      .WillRepeatedly(Return(HttpStatusCode::kOk));
  EXPECT_CALL(*mock_resp, Headers)
      .WillRepeatedly(
          Return(std::multimap<std::string, std::string>{{"x-test", "v"}}));
  EXPECT_CALL(std::move(*mock_resp), ExtractPayload)
      .WillOnce(Return(
          ByMove(std::unique_ptr<HttpPayload>(std::move(mock_payload)))));
  EXPECT_CALL(*mock_client, Get)
      .WillOnce(
          Return(ByMove(std::unique_ptr<RestResponse>(std::move(mock_resp)))));

  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, h->config);
  RestContext ctx;
  RestRequest req("storage/v1/b/my-bucket/o/my-obj");
  req.AddQueryParameter("alt", "media");

  StatusOr<std::unique_ptr<RestResponse>> resp;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{77}));
    resp = client->Get(ctx, req);
  }
  ASSERT_STATUS_OK(resp);
  EXPECT_EQ((*resp)->StatusCode(), HttpStatusCode::kOk);
  EXPECT_THAT((*resp)->Headers(), ElementsAre(Pair("x-test", "v")));
  ASSERT_EQ(h->ttfbs.size(), 1U);
  EXPECT_EQ(h->ttfbs[0]["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(h->ttfbs[0]["network.path"], "cloudpath");
  EXPECT_TRUE(h->http_durations.empty());
  EXPECT_TRUE(h->attempts.empty());

  std::unique_ptr<HttpPayload> payload = std::move(**resp).ExtractPayload();
  char buf[64];
  StatusOr<std::size_t> const n1 = payload->Read(absl::MakeSpan(buf));
  ASSERT_STATUS_OK(n1);
  EXPECT_EQ(std::string_view(buf, *n1), "hello");
  EXPECT_TRUE(payload->HasUnreadData());
  EXPECT_THAT(payload->DebugHeaders(), ElementsAre(Pair("x-debug", "1")));
  EXPECT_TRUE(h->http_durations.empty());

  StatusOr<std::size_t> const n2 = payload->Read(absl::MakeSpan(buf));
  ASSERT_STATUS_OK(n2);
  EXPECT_EQ(*n2, 0U);
  EXPECT_FALSE(payload->HasUnreadData());
  ASSERT_EQ(h->http_durations.size(), 1U);
  EXPECT_EQ(h->duration_markers[0], 77);
  EXPECT_EQ(h->http_durations[0].strings["http.request.method"], "GET");
  EXPECT_EQ(h->http_durations[0].strings["url.template"],
            "/storage/v1/b/{bucket}/o/{object}");
  EXPECT_EQ(h->http_durations[0].strings["error.type"], "OK");
  EXPECT_EQ(h->http_durations[0].ints["http.response.status_code"], 200);

  ASSERT_EQ(h->attempts.size(), 1U);
  EXPECT_EQ(h->attempts[0].strings["gcp.storage.operation"], "ReadObject");
  EXPECT_EQ(h->attempts[0].strings["error.type"], "OK");
  EXPECT_EQ(h->attempts[0].ints["http.response.status_code"], 200);
  EXPECT_TRUE(h->errors.empty());
  EXPECT_TRUE(h->server_unreached.empty());

  payload.reset();
  resp->reset();
  EXPECT_EQ(h->http_durations.size(), 1U);
  EXPECT_EQ(h->attempts.size(), 1U);
}

TEST(MetricsRestClientTest, StreamingPayloadErrorEarlyCloseAndNullPayload) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  auto mock_client = std::make_shared<MockRestClient>();

  // 1. Mid-stream Read error after 200 OK headers -> records error, no
  // server.unreached.
  auto err_payload = std::make_unique<MockHttpPayload>();
  EXPECT_CALL(*err_payload, Read)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "reset")));
  auto resp_read_err = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*resp_read_err, StatusCode)
      .WillRepeatedly(Return(HttpStatusCode::kOk));
  EXPECT_CALL(*resp_read_err, Headers)
      .WillRepeatedly(Return(std::multimap<std::string, std::string>{}));
  EXPECT_CALL(std::move(*resp_read_err), ExtractPayload)
      .WillOnce(
          Return(ByMove(std::unique_ptr<HttpPayload>(std::move(err_payload)))));

  // 2. Final non-zero Read with HasUnreadData() == false records immediately.
  auto done_payload = std::make_unique<MockHttpPayload>();
  EXPECT_CALL(*done_payload, Read).WillOnce(Return(std::size_t{32}));
  EXPECT_CALL(*done_payload, HasUnreadData).WillOnce(Return(false));
  auto resp_done = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*resp_done, StatusCode)
      .WillRepeatedly(Return(HttpStatusCode::kOk));
  EXPECT_CALL(*resp_done, Headers)
      .WillRepeatedly(Return(std::multimap<std::string, std::string>{}));
  EXPECT_CALL(std::move(*resp_done), ExtractPayload)
      .WillOnce(Return(
          ByMove(std::unique_ptr<HttpPayload>(std::move(done_payload)))));

  // 3. Early payload destruction before EOF records once.
  auto early_payload = std::make_unique<MockHttpPayload>();
  auto resp_early = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*resp_early, StatusCode)
      .WillRepeatedly(Return(HttpStatusCode::kOk));
  EXPECT_CALL(*resp_early, Headers)
      .WillRepeatedly(Return(std::multimap<std::string, std::string>{}));
  EXPECT_CALL(std::move(*resp_early), ExtractPayload)
      .WillOnce(Return(
          ByMove(std::unique_ptr<HttpPayload>(std::move(early_payload)))));

  // 4. ExtractPayload returning nullptr records immediately without double
  // record on response destruction.
  auto resp_null_payload = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*resp_null_payload, StatusCode)
      .WillRepeatedly(Return(HttpStatusCode::kOk));
  EXPECT_CALL(*resp_null_payload, Headers)
      .WillRepeatedly(Return(std::multimap<std::string, std::string>{}));
  EXPECT_CALL(std::move(*resp_null_payload), ExtractPayload)
      .WillOnce(Return(ByMove(std::unique_ptr<HttpPayload>())));

  EXPECT_CALL(*mock_client, Get)
      .WillOnce(Return(
          ByMove(std::unique_ptr<RestResponse>(std::move(resp_read_err)))))
      .WillOnce(
          Return(ByMove(std::unique_ptr<RestResponse>(std::move(resp_done)))))
      .WillOnce(
          Return(ByMove(std::unique_ptr<RestResponse>(std::move(resp_early)))))
      .WillOnce(Return(
          ByMove(std::unique_ptr<RestResponse>(std::move(resp_null_payload)))));

  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, h->config);
  RestContext ctx;
  RestRequest req("download/storage/v1/b/b1/o/o1");
  char buf[32];

  {
    StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx, req);
    ASSERT_STATUS_OK(r);
    std::unique_ptr<HttpPayload> p = std::move(**r).ExtractPayload();
    EXPECT_THAT(p->Read(absl::MakeSpan(buf)),
                StatusIs(StatusCode::kUnavailable));
    ASSERT_EQ(h->errors.size(), 1U);
    EXPECT_EQ(h->attempts[0].strings["gcp.storage.operation"], "ReadObject");
    EXPECT_EQ(h->errors[0]["error.type"], "UNAVAILABLE");
    EXPECT_EQ(h->http_durations[0].ints["http.response.status_code"], 200);
    EXPECT_TRUE(h->server_unreached.empty());
  }
  EXPECT_EQ(h->attempts.size(), 1U);

  {
    StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx, req);
    ASSERT_STATUS_OK(r);
    std::unique_ptr<HttpPayload> p = std::move(**r).ExtractPayload();
    ASSERT_STATUS_OK(p->Read(absl::MakeSpan(buf)));
    EXPECT_EQ(h->attempts.size(), 2U);
  }
  EXPECT_EQ(h->attempts.size(), 2U);

  {
    StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx, req);
    ASSERT_STATUS_OK(r);
    std::unique_ptr<HttpPayload> p = std::move(**r).ExtractPayload();
    EXPECT_EQ(h->attempts.size(), 2U);
    p.reset();
    EXPECT_EQ(h->attempts.size(), 3U);
  }
  EXPECT_EQ(h->attempts.size(), 3U);

  {
    StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx, req);
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(std::move(**r).ExtractPayload(), nullptr);
    EXPECT_EQ(h->attempts.size(), 4U);
  }
  EXPECT_EQ(h->attempts.size(), 4U);
}

TEST(MetricsRestClientTest, Upload308Delete499AndUploadTtfbGating) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  auto mock_client = std::make_shared<MockRestClient>();

  // 1. PUT data chunk -> 308 OK, skips upload-data TTFB.
  // 2. PUT non-upload URL -> 308 is NOT treated as OK.
  // 3. PUT upload URL -> 499 is NOT treated as OK (only DELETE 499 is OK).
  EXPECT_CALL(*mock_client, Put)
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kResumeIncomplete))))
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kResumeIncomplete,
                                         {{"X-GUploader-UploadID", "u1"}}))))
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kClientClosedRequest,
                                         {{"X-GUploader-UploadID", "u2"}}))))
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kResumeIncomplete))));
  // 4. POST empty-span body -> 200 OK, records TTFB.
  // 5. POST metadata-bearing uploadType=resumable -> 200 OK, records TTFB.
  // 6. POST non-empty body uploadType=media -> 200 OK, skips upload-data TTFB.
  // 7. POST non-upload URL with body -> 200 OK, records TTFB.
  EXPECT_CALL(
      *mock_client,
      Post(_, _, testing::A<std::vector<absl::Span<char const>> const&>()))
      .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))))
      .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))))
      .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))))
      .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))));
  // 8. DELETE upload session -> 499 OK, CancelResumableWrite (relative & full
  // session URL).
  EXPECT_CALL(*mock_client, Delete)
      .WillOnce(Return(
          ByMove(MakeMockResponse(HttpStatusCode::kClientClosedRequest))))
      .WillOnce(Return(
          ByMove(MakeMockResponse(HttpStatusCode::kClientClosedRequest))));

  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, h->config);
  RestContext ctx;
  RestRequest upload_req("upload/storage/v1/b/my-bucket/o");
  std::string const body = "chunk-bytes";

  {
    ASSERT_STATUS_OK(client->Put(ctx, upload_req, {absl::MakeConstSpan(body)}));
  }
  EXPECT_TRUE(h->ttfbs.empty());
  ASSERT_EQ(h->attempts.size(), 1U);
  EXPECT_EQ(h->attempts[0].strings["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(h->attempts[0].strings["error.type"], "OK");
  EXPECT_EQ(h->attempts[0].ints["http.response.status_code"], 308);

  {
    ASSERT_STATUS_OK(client->Post(
        ctx, upload_req,
        std::vector<absl::Span<char const>>{absl::Span<char const>{}}));
  }
  EXPECT_EQ(h->ttfbs.size(), 1U);

  {
    RestRequest resumable_init_req("upload/storage/v1/b/my-bucket/o");
    resumable_init_req.AddQueryParameter("uploadType", "resumable");
    std::string const metadata = R"({"contentType":"text/plain"})";
    ASSERT_STATUS_OK(
        client->Post(ctx, resumable_init_req, {absl::MakeConstSpan(metadata)}));
  }
  EXPECT_EQ(h->ttfbs.size(), 2U);

  {
    RestRequest media_upload_req("upload/storage/v1/b/my-bucket/o");
    media_upload_req.AddQueryParameter("uploadType", "media");
    ASSERT_STATUS_OK(
        client->Post(ctx, media_upload_req, {absl::MakeConstSpan(body)}));
  }
  EXPECT_EQ(h->ttfbs.size(), 2U);

  {
    RestRequest create_bucket_req("storage/v1/b");
    std::string const bucket_json = R"({"name":"my-bucket"})";
    ASSERT_STATUS_OK(client->Post(ctx, create_bucket_req,
                                  {absl::MakeConstSpan(bucket_json)}));
  }
  EXPECT_EQ(h->ttfbs.size(), 3U);

  {
    ASSERT_STATUS_OK(client->Delete(ctx, upload_req));
  }
  ASSERT_EQ(h->attempts.size(), 6U);
  EXPECT_EQ(h->attempts[5].strings["gcp.storage.operation"],
            "CancelResumableWrite");
  EXPECT_EQ(h->attempts[5].strings["error.type"], "OK");
  EXPECT_EQ(h->attempts[5].ints["http.response.status_code"], 499);
  EXPECT_TRUE(h->errors.empty());

  RestRequest non_upload_req("storage/v1/b/my-bucket/o/my-obj");
  {
    ASSERT_STATUS_OK(client->Put(ctx, non_upload_req, {}));
  }
  ASSERT_EQ(h->errors.size(), 1U);
  EXPECT_EQ(h->errors[0]["error.type"], "FAILED_PRECONDITION");
  EXPECT_TRUE(h->server_unreached.empty());

  // 499 on upload PUT is an error (only DELETE 499 is treated as OK).
  {
    ASSERT_STATUS_OK(client->Put(ctx, upload_req, {}));
  }
  ASSERT_EQ(h->errors.size(), 2U);
  EXPECT_EQ(h->errors[1]["error.type"], "INVALID_ARGUMENT");
  EXPECT_TRUE(h->server_unreached.empty());

  // Full resumable upload session URL with upload_id query parameter.
  RestRequest session_req(
      "https://storage.googleapis.com/upload/storage/v1/b/my-bucket/o"
      "?uploadType=resumable&upload_id=abc123");
  std::size_t const ttfbs_before_session_put = h->ttfbs.size();
  {
    ASSERT_STATUS_OK(
        client->Put(ctx, session_req, {absl::MakeConstSpan(body)}));
  }
  EXPECT_EQ(h->ttfbs.size(), ttfbs_before_session_put);
  {
    ASSERT_STATUS_OK(client->Delete(ctx, session_req));
  }
  ASSERT_EQ(h->attempts.size(), 10U);
  EXPECT_EQ(h->attempts[8].strings["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(h->attempts[8].strings["error.type"], "OK");
  EXPECT_EQ(h->attempts[8].ints["http.response.status_code"], 308);
  EXPECT_EQ(h->attempts[9].strings["gcp.storage.operation"],
            "CancelResumableWrite");
  EXPECT_EQ(h->attempts[9].strings["error.type"], "OK");
  EXPECT_EQ(h->attempts[9].ints["http.response.status_code"], 499);
  EXPECT_EQ(h->errors.size(), 2U);
}

TEST(MetricsRestClientTest, ResumableSessionOptionAllowsRelativeSessionStatus) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  auto mock_client = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock_client, Delete)
      .WillOnce(Return(
          ByMove(MakeMockResponse(HttpStatusCode::kClientClosedRequest))))
      .WillOnce(Return(
          ByMove(MakeMockResponse(HttpStatusCode::kClientClosedRequest))));
  EXPECT_CALL(*mock_client, Put)
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kResumeIncomplete))))
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kResumeIncomplete))))
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kResumeIncomplete))));

  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, h->config);
  RestContext ctx;
  RestRequest relative_req("test-url");
  std::string const body = "chunk-bytes";

  {
    google::cloud::internal::OptionsSpan const span(
        Options{}.set<ResumableUploadSessionRequestOption>(true));
    ASSERT_STATUS_OK(client->Delete(ctx, relative_req));
  }
  {
    google::cloud::internal::OptionsSpan const span(
        Options{}.set<ResumableUploadSessionRequestOption>(true));
    ASSERT_STATUS_OK(
        client->Put(ctx, relative_req, {absl::MakeConstSpan(body)}));
  }
  {
    google::cloud::internal::OptionsSpan const span(
        Options{}.set<ResumableUploadSessionRequestOption>(true));
    ASSERT_STATUS_OK(client->Put(ctx, relative_req, {}));
  }
  {
    StatusOr<std::unique_ptr<RestResponse>> r =
        client->Delete(ctx, relative_req);
    ASSERT_STATUS_OK(r);
  }
  {
    StatusOr<std::unique_ptr<RestResponse>> r =
        client->Put(ctx, relative_req, {absl::MakeConstSpan(body)});
    ASSERT_STATUS_OK(r);
  }

  // Both DELETE requests, the flagged empty PUT, and the unflagged non-empty
  // PUT (not matching an upload template) record TTFB; only the flagged
  // non-empty chunk PUT skips upload TTFB.
  ASSERT_EQ(h->ttfbs.size(), 4U);
  EXPECT_EQ(h->ttfbs[0]["gcp.storage.operation"], "CancelResumableWrite");
  EXPECT_EQ(h->ttfbs[1]["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(h->ttfbs[2]["gcp.storage.operation"], "Unknown");
  EXPECT_EQ(h->ttfbs[3]["gcp.storage.operation"], "Unknown");
  ASSERT_EQ(h->attempts.size(), 5U);
  EXPECT_EQ(h->attempts[0].strings["gcp.storage.operation"],
            "CancelResumableWrite");
  EXPECT_EQ(h->attempts[0].strings["error.type"], "OK");
  EXPECT_EQ(h->attempts[1].strings["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(h->attempts[1].strings["error.type"], "OK");
  EXPECT_EQ(h->attempts[2].strings["gcp.storage.operation"], "WriteObject");
  EXPECT_EQ(h->attempts[2].strings["error.type"], "OK");
  EXPECT_EQ(h->attempts[3].strings["gcp.storage.operation"], "Unknown");
  EXPECT_EQ(h->attempts[3].strings["error.type"], "INVALID_ARGUMENT");
  EXPECT_EQ(h->attempts[4].strings["gcp.storage.operation"], "Unknown");
  EXPECT_EQ(h->attempts[4].strings["error.type"], "FAILED_PRECONDITION");
  EXPECT_EQ(h->errors.size(), 2U);
}

TEST(MetricsRestClientTest, HttpErrorClassificationAndServerUnreachedHeaders) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  auto mock_client = std::make_shared<MockRestClient>();

  // 429 with X-GUploader-UploadID -> RESOURCE_EXHAUSTED, server reached.
  // 500 with mixed-case X-Goog-Gfe-Service-Time -> INTERNAL, reached.
  // 504 without storage headers -> DEADLINE_EXCEEDED, server.unreached.
  // 408 without storage headers -> DEADLINE_EXCEEDED, server.unreached.
  // 503 with JSON body read to EOF -> UNAVAILABLE recorded once.
  // 400 with CRC32C mismatch body read to EOF -> CHECKSUM_MISMATCH recorded
  // once.
  EXPECT_CALL(*mock_client, Get)
      .WillOnce(Return(ByMove(MakeMockResponse(
          HttpStatusCode::kTooManyRequests, {{"X-GUploader-UploadID", "u1"}}))))
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kInternalServerError,
                                         {{"X-Goog-Gfe-Service-Time", "12"}}))))
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kGatewayTimeout))))
      .WillOnce(
          Return(ByMove(MakeMockResponse(HttpStatusCode::kRequestTimeout))))
      .WillOnce(Return(ByMove(MakeMockResponse(
          HttpStatusCode::kServiceUnavailable, {{"X-GUploader-UploadID", "u2"}},
          testing_util::MakeMockHttpPayloadSuccess(std::string(
              R"({"error":{"code":503,"message":"backend unavailable"}})"))))))
      .WillOnce(Return(ByMove(MakeMockResponse(
          HttpStatusCode::kBadRequest, {{"X-GUploader-UploadID", "u3"}},
          testing_util::MakeMockHttpPayloadSuccess(std::string(
              "Provided CRC32C doesn't match calculated CRC32C"))))))
      // 429 with HTML body past 512 bytes preserves RESOURCE_EXHAUSTED.
      .WillOnce(Return(ByMove(MakeMockResponse(
          HttpStatusCode::kTooManyRequests, {{"X-GUploader-UploadID", "u4"}},
          testing_util::MakeMockHttpPayloadSuccess(
              "<html>" + std::string(600, 'x') + "</html>")))))
      // 400 CRC32C mismatch split over two reads upgrades to CHECKSUM_MISMATCH.
      .WillOnce(Return(ByMove(MakeMockResponse(
          HttpStatusCode::kBadRequest, {{"X-GUploader-UploadID", "u5"}},
          [] {
            auto payload = std::make_unique<MockHttpPayload>();
            EXPECT_CALL(*payload, HasUnreadData)
                .WillOnce(Return(true))
                .WillRepeatedly(Return(false));
            EXPECT_CALL(*payload, Read)
                .WillOnce([](absl::Span<char> buf) -> StatusOr<std::size_t> {
                  std::string_view const part = "Provided CRC32C ";
                  std::copy(part.begin(), part.end(), buf.begin());
                  return part.size();
                })
                .WillOnce([](absl::Span<char> buf) -> StatusOr<std::size_t> {
                  std::string_view const part =
                      "doesn't match calculated CRC32C";
                  std::copy(part.begin(), part.end(), buf.begin());
                  return part.size();
                })
                .WillOnce(Return(std::size_t{0}));
            return payload;
          }()))))
      // 429 whose body Read() fails preserves RESOURCE_EXHAUSTED (not read
      // error) and stays retryable.
      .WillOnce(Return(ByMove(MakeMockResponse(
          HttpStatusCode::kTooManyRequests, {{"X-GUploader-UploadID", "u6"}},
          [] {
            auto payload = std::make_unique<MockHttpPayload>();
            EXPECT_CALL(*payload, Read)
                .WillOnce(Return(
                    Status(StatusCode::kInvalidArgument, "body read failed")));
            return payload;
          }()))))
      .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))));

  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, h->config);
  RestContext ctx;
  RestRequest req("storage/v1/b/my-bucket/o/my-obj");

  for (int i = 0; i < 4; ++i) {
    ASSERT_STATUS_OK(client->Get(ctx, req));
  }
  for (int i = 0; i < 4; ++i) {
    StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx, req);
    ASSERT_STATUS_OK(r);
    std::unique_ptr<HttpPayload> payload = std::move(**r).ExtractPayload();
    ASSERT_NE(payload, nullptr);
    ASSERT_STATUS_OK(rest_internal::ReadAll(std::move(payload)));
  }
  RestContext retry_ctx;
  retry_ctx.AddHeader("x-goog-gcs-idempotency-token", "tok-429-read-fail");
  {
    StatusOr<std::unique_ptr<RestResponse>> r = client->Get(retry_ctx, req);
    ASSERT_STATUS_OK(r);
    std::unique_ptr<HttpPayload> payload = std::move(**r).ExtractPayload();
    ASSERT_NE(payload, nullptr);
    std::array<char, 16> buf{};
    EXPECT_THAT(payload->Read(absl::MakeSpan(buf)),
                StatusIs(StatusCode::kInvalidArgument));
  }
  {
    ASSERT_STATUS_OK(client->Get(retry_ctx, req));
  }
  ASSERT_EQ(h->errors.size(), 9U);
  EXPECT_EQ(h->errors[0]["error.type"], "RESOURCE_EXHAUSTED");
  EXPECT_EQ(h->errors[1]["error.type"], "INTERNAL");
  EXPECT_EQ(h->errors[2]["error.type"], "DEADLINE_EXCEEDED");
  EXPECT_EQ(h->errors[3]["error.type"], "DEADLINE_EXCEEDED");
  EXPECT_EQ(h->errors[4]["error.type"], "UNAVAILABLE");
  EXPECT_EQ(h->errors[5]["error.type"], "CHECKSUM_MISMATCH");
  EXPECT_EQ(h->errors[6]["error.type"], "RESOURCE_EXHAUSTED");
  EXPECT_EQ(h->errors[7]["error.type"], "CHECKSUM_MISMATCH");
  EXPECT_EQ(h->errors[8]["error.type"], "RESOURCE_EXHAUSTED");

  ASSERT_EQ(h->retries.size(), 1U);
  EXPECT_EQ(h->retries[0]["error.type"], "RESOURCE_EXHAUSTED");

  ASSERT_EQ(h->server_unreached.size(), 2U);
  EXPECT_EQ(h->server_unreached[0]["gcp.storage.operation"], "GetObject");
  EXPECT_EQ(h->server_unreached[0]["error.type"], "DEADLINE_EXCEEDED");
  EXPECT_EQ(h->server_unreached[1]["error.type"], "DEADLINE_EXCEEDED");
}

TEST(MetricsRestClientTest, TransportFailureAndRetryTracking) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  auto mock_client = std::make_shared<MockRestClient>();

  EXPECT_CALL(*mock_client, Delete)
      .WillOnce(Return(Status(StatusCode::kUnavailable,
                              "CURL error [7]=Couldn't connect to server")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "timed out")))
      .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))))
      .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))))
      .WillOnce(Return(Status(StatusCode::kUnavailable,
                              "CURL error [6]=Could not resolve host")))
      .WillOnce(Return(Status(StatusCode::kUnavailable,
                              "CURL error [35]=SSL connect error")))
      .WillOnce(Return(Status(StatusCode::kUnavailable,
                              "CURL error [56]=Failure when receiving data")))
      .WillOnce(Return(Status(StatusCode::kCancelled, "user cancelled")))
      .WillOnce(Return(ByMove(std::unique_ptr<RestResponse>(nullptr))));

  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, h->config);
  RestRequest req("storage/v1/b/my-bucket/o/my-obj");

  RestContext ctx1;
  ctx1.AddHeader("x-goog-gcs-idempotency-token", "tok-1");
  EXPECT_THAT(client->Delete(ctx1, req), StatusIs(StatusCode::kUnavailable));
  EXPECT_TRUE(h->ttfbs.empty());
  EXPECT_TRUE(h->retries.empty());
  ASSERT_EQ(h->attempts.size(), 1U);
  ASSERT_EQ(h->errors.size(), 1U);
  EXPECT_EQ(h->errors[0]["error.type"], "CONNECTION_ERROR");
  ASSERT_EQ(h->server_unreached.size(), 1U);
  EXPECT_EQ(h->server_unreached[0]["error.type"], "CONNECTION_ERROR");
  EXPECT_EQ(h->http_durations[0].ints["http.response.status_code"], 0);

  RestContext ctx2;
  ctx2.AddHeader("x-goog-gcs-idempotency-token", "tok-1");
  EXPECT_THAT(client->Delete(ctx2, req),
              StatusIs(StatusCode::kDeadlineExceeded));
  ASSERT_EQ(h->retries.size(), 1U);
  EXPECT_EQ(h->retries[0]["gcp.storage.operation"], "DeleteObject");
  EXPECT_EQ(h->retries[0]["error.type"], "CONNECTION_ERROR");
  EXPECT_EQ(h->server_unreached.size(), 1U);

  RestContext ctx3;
  ctx3.AddHeader("x-goog-gcs-idempotency-token", "tok-1");
  {
    ASSERT_STATUS_OK(client->Delete(ctx3, req));
  }
  ASSERT_EQ(h->retries.size(), 2U);
  EXPECT_EQ(h->retries[1]["error.type"], "DEADLINE_EXCEEDED");

  // Subsequent call with same token after OK must not emit a spurious retry.
  RestContext ctx4;
  ctx4.AddHeader("x-goog-gcs-idempotency-token", "tok-1");
  {
    ASSERT_STATUS_OK(client->Delete(ctx4, req));
  }
  EXPECT_EQ(h->retries.size(), 2U);

  // Empty idempotency token: DNS_FAILURE and TLS_FAILURE emit server.unreached;
  // post-send curl error 56 (CONNECTION_ERROR) and CANCELLED do not; null
  // RestResponse still records an attempt.
  RestContext empty_ctx;
  EXPECT_THAT(client->Delete(empty_ctx, req),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(client->Delete(empty_ctx, req),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(client->Delete(empty_ctx, req),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(client->Delete(empty_ctx, req), StatusIs(StatusCode::kCancelled));
  StatusOr<std::unique_ptr<RestResponse>> null_resp =
      client->Delete(empty_ctx, req);
  ASSERT_STATUS_OK(null_resp);
  EXPECT_EQ(*null_resp, nullptr);
  EXPECT_EQ(h->retries.size(), 2U);
  ASSERT_EQ(h->server_unreached.size(), 3U);
  EXPECT_EQ(h->server_unreached[1]["error.type"], "DNS_FAILURE");
  EXPECT_EQ(h->server_unreached[2]["error.type"], "TLS_FAILURE");
  EXPECT_EQ(h->attempts.size(), 9U);
  EXPECT_EQ(h->attempts.back().strings["error.type"], "OK");
  EXPECT_EQ(h->attempts.back().ints["http.response.status_code"], 0);
}

TEST(MetricsRestClientTest, AllVerbsAndOperationInference) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  auto mock_client = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock_client, Get).WillRepeatedly([] {
    return MakeMockResponse(HttpStatusCode::kOk);
  });
  EXPECT_CALL(*mock_client, Patch).WillRepeatedly([] {
    return MakeMockResponse(HttpStatusCode::kOk);
  });
  EXPECT_CALL(
      *mock_client,
      Post(_, _, testing::A<std::vector<absl::Span<char const>> const&>()))
      .WillRepeatedly([] { return MakeMockResponse(HttpStatusCode::kOk); });
  EXPECT_CALL(
      *mock_client,
      Post(_, _,
           testing::A<
               std::vector<std::pair<std::string, std::string>> const&>()))
      .WillRepeatedly([] { return MakeMockResponse(HttpStatusCode::kOk); });
  EXPECT_CALL(*mock_client, Put).WillRepeatedly([] {
    return MakeMockResponse(HttpStatusCode::kOk);
  });
  EXPECT_CALL(*mock_client, Delete).WillRepeatedly([] {
    return MakeMockResponse(HttpStatusCode::kOk);
  });

  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, h->config);
  RestContext ctx;

  struct Case {
    std::string method;
    std::string path;
    std::string expected_op;
  };
  std::vector<Case> const cases = {
      {"GET", "storage/v1/b", "ListBuckets"},
      {"POST", "storage/v1/b", "CreateBucket"},
      {"GET", "storage/v1/b/b1", "GetBucket"},
      {"DELETE", "storage/v1/b/b1", "DeleteBucket"},
      {"PATCH", "storage/v1/b/b1", "UpdateBucket"},
      {"GET", "storage/v1/b/b1/iam", "GetIamPolicy"},
      {"PUT", "storage/v1/b/b1/iam", "SetIamPolicy"},
      {"GET", "storage/v1/b/b1/iam/testPermissions", "TestIamPermissions"},
      {"POST", "storage/v1/b/b1/lockRetentionPolicy",
       "LockBucketRetentionPolicy"},
      {"GET", "storage/v1/b/b1/o", "ListObjects"},
      {"PATCH", "storage/v1/b/b1/o/o1", "UpdateObject"},
      {"POST", "storage/v1/b/b1/o/o1/compose", "ComposeObject"},
      {"POST", "storage/v1/b/b1/o/o1/rewriteTo/b/b2/o/o2", "RewriteObject"},
      {"POST", "storage/v1/b/b1/o/o1/copyTo/b/b2/o/o2", "RewriteObject"},
      {"POST", "storage/v1/b/b1/o/o1/moveTo/o/o2", "MoveObject"},
      {"POST", "storage/v1/b/b1/o/o1/restore", "RestoreObject"},
      {"GET", "storage/v1/b/b1/acl", "ListBucketAcl"},
      {"POST", "storage/v1/b/b1/acl", "CreateBucketAcl"},
      {"GET", "storage/v1/b/b1/acl/e1", "GetBucketAcl"},
      {"DELETE", "storage/v1/b/b1/acl/e1", "DeleteBucketAcl"},
      {"PUT", "storage/v1/b/b1/acl/e1", "UpdateBucketAcl"},
      {"GET", "storage/v1/b/b1/defaultObjectAcl", "ListDefaultObjectAcl"},
      {"POST", "storage/v1/b/b1/defaultObjectAcl", "CreateDefaultObjectAcl"},
      {"GET", "storage/v1/b/b1/defaultObjectAcl/e1", "GetDefaultObjectAcl"},
      {"DELETE", "storage/v1/b/b1/defaultObjectAcl/e1",
       "DeleteDefaultObjectAcl"},
      {"PATCH", "storage/v1/b/b1/defaultObjectAcl/e1",
       "UpdateDefaultObjectAcl"},
      {"GET", "storage/v1/b/b1/o/o1/acl", "ListObjectAcl"},
      {"POST", "storage/v1/b/b1/o/o1/acl", "CreateObjectAcl"},
      {"GET", "storage/v1/b/b1/o/o1/acl/e1", "GetObjectAcl"},
      {"DELETE", "storage/v1/b/b1/o/o1/acl/e1", "DeleteObjectAcl"},
      {"PUT", "storage/v1/b/b1/o/o1/acl/e1", "UpdateObjectAcl"},
      {"GET", "storage/v1/b/b1/notificationConfigs", "ListNotifications"},
      {"POST", "storage/v1/b/b1/notificationConfigs", "CreateNotification"},
      {"GET", "storage/v1/b/b1/notificationConfigs/n1", "GetNotification"},
      {"DELETE", "storage/v1/b/b1/notificationConfigs/n1",
       "DeleteNotification"},
      {"GET", "storage/v1/projects/p1/hmacKeys", "ListHmacKeys"},
      {"POST", "storage/v1/projects/p1/hmacKeys", "CreateHmacKey"},
      {"GET", "storage/v1/projects/p1/hmacKeys/acc1", "GetHmacKey"},
      {"DELETE", "storage/v1/projects/p1/hmacKeys/acc1", "DeleteHmacKey"},
      {"PUT", "storage/v1/projects/p1/hmacKeys/acc1", "UpdateHmacKey"},
      {"GET", "storage/v1/projects/p1/serviceAccount", "GetServiceAccount"},
      {"GET", "storage/v1/unknown/path", "Unknown"},
  };

  for (Case const& tc : cases) {
    RestRequest req(tc.path);
    if (tc.method == "GET") {
      ASSERT_STATUS_OK(client->Get(ctx, req));
    } else if (tc.method == "POST") {
      ASSERT_STATUS_OK(
          client->Post(ctx, req, std::vector<absl::Span<char const>>{}));
    } else if (tc.method == "PATCH") {
      ASSERT_STATUS_OK(client->Patch(ctx, req, {}));
    } else if (tc.method == "PUT") {
      ASSERT_STATUS_OK(client->Put(ctx, req, {}));
    } else if (tc.method == "DELETE") {
      ASSERT_STATUS_OK(client->Delete(ctx, req));
    }
    EXPECT_EQ(h->attempts.back().strings["gcp.storage.operation"],
              tc.expected_op)
        << tc.method << " " << tc.path;
  }

  // Exercise form-data Post overload.
  {
    RestRequest req("storage/v1/b");
    ASSERT_STATUS_OK(client->Post(
        ctx, req,
        std::vector<std::pair<std::string, std::string>>{{"k", "v"}}));
  }
  EXPECT_EQ(h->attempts.back().strings["gcp.storage.operation"],
            "CreateBucket");
}

TEST(MetricsRestClientTest, RetryTrackerFifoEvictionAndPartialConfig) {
  {
    std::unique_ptr<MetricsHarness> h = MakeHarness();
    auto mock_client = std::make_shared<MockRestClient>();
    int call_num = 0;
    EXPECT_CALL(*mock_client, Get)
        .WillRepeatedly([&]() -> StatusOr<std::unique_ptr<RestResponse>> {
          int const idx = call_num++;
          if (idx < 1025) {
            return Status(StatusCode::kUnavailable, "err");
          }
          // Permanent 404 failures must not be tracked or evict real retries.
          if (idx < 1030) {
            return MakeMockResponse(HttpStatusCode::kNotFound);
          }
          // Probe tok-0 with 200 so it does not re-insert and evict tok-1.
          return MakeMockResponse(HttpStatusCode::kOk);
        });

    std::shared_ptr<RestClient> client =
        MakeMetricsRestClient(mock_client, h->config);
    RestRequest req("storage/v1/b/b1/o/o1");
    for (int i = 0; i < 1025; ++i) {
      RestContext ctx;
      ctx.AddHeader("x-goog-gcs-idempotency-token", "tok-" + std::to_string(i));
      EXPECT_THAT(client->Get(ctx, req), StatusIs(StatusCode::kUnavailable));
    }
    for (int i = 0; i < 5; ++i) {
      RestContext ctx;
      ctx.AddHeader("x-goog-gcs-idempotency-token",
                    "perm-" + std::to_string(i));
      ASSERT_STATUS_OK(client->Get(ctx, req));
    }
    EXPECT_TRUE(h->retries.empty());

    // tok-0 was evicted at the 1024 boundary -> no retry emitted.
    RestContext evicted_ctx;
    evicted_ctx.AddHeader("x-goog-gcs-idempotency-token", "tok-0");
    ASSERT_STATUS_OK(client->Get(evicted_ctx, req));
    EXPECT_TRUE(h->retries.empty());

    // tok-1 is the oldest remaining entry and was not evicted by 404s -> retry
    // emitted.
    RestContext oldest_retained_ctx;
    oldest_retained_ctx.AddHeader("x-goog-gcs-idempotency-token", "tok-1");
    ASSERT_STATUS_OK(client->Get(oldest_retained_ctx, req));
    ASSERT_EQ(h->retries.size(), 1U);
    EXPECT_EQ(h->retries[0]["error.type"], "UNAVAILABLE");
  }

  // Retryability pinning: retryable HTTP (429/503) and retryable Read() (curl
  // 56) record retries; permanent transport and permanent Read() errors do not.
  {
    std::unique_ptr<MetricsHarness> h = MakeHarness();
    auto mock_client = std::make_shared<MockRestClient>();
    EXPECT_CALL(*mock_client, Get)
        .WillOnce(
            Return(ByMove(MakeMockResponse(HttpStatusCode::kTooManyRequests,
                                           {{"X-GUploader-UploadID", "u"}}))))
        .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))))
        .WillOnce(Return(ByMove(MakeMockResponse(
            HttpStatusCode::kOk, {},
            [] {
              auto payload = std::make_unique<MockHttpPayload>();
              EXPECT_CALL(*payload, Read)
                  .WillOnce(Return(
                      Status(StatusCode::kUnavailable,
                             "CURL error [56]=Failure when receiving data")));
              return payload;
            }()))))
        .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))))
        .WillOnce(Return(Status(StatusCode::kPermissionDenied, "denied")))
        .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))))
        .WillOnce(Return(ByMove(MakeMockResponse(
            HttpStatusCode::kOk, {},
            [] {
              auto payload = std::make_unique<MockHttpPayload>();
              EXPECT_CALL(*payload, Read)
                  .WillOnce(Return(
                      Status(StatusCode::kInvalidArgument, "bad payload")));
              return payload;
            }()))))
        .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))));

    std::shared_ptr<RestClient> client =
        MakeMetricsRestClient(mock_client, h->config);
    RestRequest req("storage/v1/b/b1/o/o1");

    // 429 HTTP error -> tracked as retryable.
    RestContext ctx_429;
    ctx_429.AddHeader("x-goog-gcs-idempotency-token", "tok-429");
    ASSERT_STATUS_OK(client->Get(ctx_429, req));
    ASSERT_STATUS_OK(client->Get(ctx_429, req));
    ASSERT_EQ(h->retries.size(), 1U);
    EXPECT_EQ(h->retries[0]["error.type"], "RESOURCE_EXHAUSTED");

    // Curl 56 body Read() error -> tracked as retryable CONNECTION_ERROR.
    RestContext ctx_read_56;
    ctx_read_56.AddHeader("x-goog-gcs-idempotency-token", "tok-read-56");
    {
      StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx_read_56, req);
      ASSERT_STATUS_OK(r);
      std::array<char, 16> buf{};
      EXPECT_THAT(std::move(**r).ExtractPayload()->Read(absl::MakeSpan(buf)),
                  StatusIs(StatusCode::kUnavailable));
    }
    ASSERT_STATUS_OK(client->Get(ctx_read_56, req));
    ASSERT_EQ(h->retries.size(), 2U);
    EXPECT_EQ(h->retries[1]["error.type"], "CONNECTION_ERROR");

    // Permanent transport error -> NOT tracked.
    RestContext ctx_perm_transport;
    ctx_perm_transport.AddHeader("x-goog-gcs-idempotency-token", "tok-perm-tr");
    EXPECT_THAT(client->Get(ctx_perm_transport, req),
                StatusIs(StatusCode::kPermissionDenied));
    ASSERT_STATUS_OK(client->Get(ctx_perm_transport, req));
    EXPECT_EQ(h->retries.size(), 2U);

    // Permanent Read() error -> NOT tracked.
    RestContext ctx_perm_read;
    ctx_perm_read.AddHeader("x-goog-gcs-idempotency-token", "tok-perm-rd");
    {
      StatusOr<std::unique_ptr<RestResponse>> r =
          client->Get(ctx_perm_read, req);
      ASSERT_STATUS_OK(r);
      std::array<char, 16> buf{};
      EXPECT_THAT(std::move(**r).ExtractPayload()->Read(absl::MakeSpan(buf)),
                  StatusIs(StatusCode::kInvalidArgument));
    }
    ASSERT_STATUS_OK(client->Get(ctx_perm_read, req));
    EXPECT_EQ(h->retries.size(), 2U);
  }

  {
    std::unique_ptr<MetricsHarness> h = MakeHarness();
    RestAttemptMetricsConfig partial;
    partial.http_attempt_timing_metrics = h->config.http_attempt_timing_metrics;
    auto mock_client = std::make_shared<MockRestClient>();
    EXPECT_CALL(*mock_client, Get)
        .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))));

    std::shared_ptr<RestClient> client =
        MakeMetricsRestClient(mock_client, partial);
    RestContext ctx;
    ctx.AddHeader("x-goog-gcs-idempotency-token", "tok-partial");
    ctx.set_namelookup_time(std::chrono::microseconds(11));
    ctx.set_connect_time(std::chrono::microseconds(22));
    ctx.set_appconnect_time(std::chrono::microseconds(33));
    RestRequest req("storage/v1/b/b1/o/o1");
    {
      ASSERT_STATUS_OK(client->Get(ctx, req));
    }
    EXPECT_EQ(ctx.namelookup_time(), std::chrono::microseconds(11));
    EXPECT_EQ(ctx.connect_time(), std::chrono::microseconds(22));
    EXPECT_EQ(ctx.appconnect_time(), std::chrono::microseconds(33));
    EXPECT_EQ(h->http_durations.size(), 1U);
    EXPECT_TRUE(h->attempts.empty());
    EXPECT_TRUE(h->ttfbs.empty());
  }
}

TEST(MetricsRestClientTest, FactoryReturnsChildWhenDisabledOrNull) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  EXPECT_EQ(MakeMetricsRestClient(nullptr, h->config), nullptr);

  auto mock_client = std::make_shared<MockRestClient>();
  EXPECT_EQ(MakeMetricsRestClient(mock_client, RestAttemptMetricsConfig{}),
            mock_client);
}

struct TimingSample {
  double seconds;
  std::map<std::string, std::string> attrs;
  std::int64_t marker;
};

struct NetworkTimingCase {
  std::string name;
  std::optional<std::int64_t> dns_us;
  std::optional<std::int64_t> connect_us;
  std::optional<std::int64_t> appconnect_us;
  StatusCode status_code = StatusCode::kOk;
  std::string status_message;
  std::int64_t trace_marker = 0;
  std::optional<double> expected_dns_s;
  std::optional<double> expected_tcp_s;
  std::optional<double> expected_tls_s;
};

std::shared_ptr<NetworkMetrics> MakeRecordingNetworkMetrics(
    std::vector<TimingSample>* dns_samples,
    std::vector<TimingSample>* tcp_samples,
    std::vector<TimingSample>* tls_samples) {
  auto make_hist = [](std::vector<TimingSample>* out) {
    auto hist = std::make_unique<MockHistogram<double>>();
    EXPECT_CALL(*hist, Record(_, _, _))
        .WillRepeatedly([out](double v,
                              opentelemetry::common::KeyValueIterable const& kv,
                              opentelemetry::context::Context const& ctx) {
          out->push_back(TimingSample{v, ExtractStringMetricAttrs(kv),
                                      ExtractMarker(ctx)});
        });
    return DoubleHistPtr(hist.release());
  };
  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.network.dns.lookup.duration"),
                          _, Eq("s")))
      .WillOnce(Return(ByMove(make_hist(dns_samples))));
  EXPECT_CALL(*meter, CreateDoubleHistogram(
                          Eq("gcp.storage.client.network.tcp.connect.duration"),
                          _, Eq("s")))
      .WillOnce(Return(ByMove(make_hist(tcp_samples))));
  EXPECT_CALL(
      *meter,
      CreateDoubleHistogram(
          Eq("gcp.storage.client.network.tls.handshake.duration"), _, Eq("s")))
      .WillOnce(Return(ByMove(make_hist(tls_samples))));
  auto network_io = std::make_unique<StrictMock<MockCounter<std::uint64_t>>>();
  EXPECT_CALL(*meter, CreateUInt64Counter(Eq("gcp.storage.client.network.io"),
                                          _, Eq("By")))
      .WillOnce(Return(ByMove(CounterPtr(network_io.release()))));
  return std::make_shared<NetworkMetrics>(MakeProvider(std::move(meter)),
                                          "storage.googleapis.com");
}

class HttpNetworkTimingsTest
    : public ::testing::TestWithParam<NetworkTimingCase> {};

TEST_P(HttpNetworkTimingsTest, RecordsExpectedPhases) {
  NetworkTimingCase const& tc = GetParam();
  std::vector<TimingSample> dns_samples;
  std::vector<TimingSample> tcp_samples;
  std::vector<TimingSample> tls_samples;
  RestAttemptMetricsConfig net_only;
  net_only.network_metrics =
      MakeRecordingNetworkMetrics(&dns_samples, &tcp_samples, &tls_samples);
  auto mock_client = std::make_shared<MockRestClient>();
  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, net_only);
  ASSERT_NE(client, mock_client);

  using std::chrono::microseconds;
  RestResponse const* expected_response = nullptr;
  EXPECT_CALL(*mock_client, Get)
      .WillOnce([&tc, &expected_response](RestContext& c, RestRequest const&)
                    -> StatusOr<std::unique_ptr<RestResponse>> {
        if (tc.dns_us) c.set_namelookup_time(microseconds(*tc.dns_us));
        if (tc.connect_us) c.set_connect_time(microseconds(*tc.connect_us));
        if (tc.appconnect_us) {
          c.set_appconnect_time(microseconds(*tc.appconnect_us));
        }
        if (tc.status_code != StatusCode::kOk) {
          return Status(tc.status_code, tc.status_message);
        }
        std::unique_ptr<RestResponse> response =
            MakeMockResponse(HttpStatusCode::kOk);
        expected_response = response.get();
        return response;
      });

  RestContext ctx;
  RestRequest req("storage/v1/b/b1/o/o1");
  opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
      opentelemetry::context::RuntimeContext::Attach(
          opentelemetry::context::Context("trace_marker", tc.trace_marker));
  StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx, req);
  if (tc.status_code == StatusCode::kOk) {
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(r->get(), expected_response);
  } else {
    EXPECT_THAT(r, StatusIs(tc.status_code));
  }

  auto check = [&](std::vector<TimingSample> const& samples,
                   std::optional<double> expected, bool has_network_path) {
    if (!expected) {
      EXPECT_TRUE(samples.empty());
      return;
    }
    ASSERT_EQ(samples.size(), 1U);
    EXPECT_THAT(samples[0].seconds, DoubleNear(*expected, 1e-9));
    EXPECT_EQ(samples[0].attrs.at("rpc.system.name"), "http");
    EXPECT_EQ(samples[0].marker, tc.trace_marker);
    if (has_network_path) {
      EXPECT_EQ(samples[0].attrs.at("network.path"), "cloudpath");
    } else {
      EXPECT_EQ(samples[0].attrs.count("network.path"), 0U);
    }
  };
  check(dns_samples, tc.expected_dns_s, /*has_network_path=*/false);
  check(tcp_samples, tc.expected_tcp_s, /*has_network_path=*/true);
  check(tls_samples, tc.expected_tls_s, /*has_network_path=*/true);
}

INSTANTIATE_TEST_SUITE_P(
    MetricsRestClientTest, HttpNetworkTimingsTest,
    ::testing::Values(
        NetworkTimingCase{"NewHttps", 5000, 12000, 30000, StatusCode::kOk, "",
                          42, 0.005, 0.007, 0.018},
        NetworkTimingCase{"ReusedWithCachedDns", 50, 0, 0, StatusCode::kOk, "",
                          0, std::nullopt, std::nullopt, std::nullopt},
        NetworkTimingCase{"CachedDnsNewConnection", 0, 10000, 25000,
                          StatusCode::kOk, "", 0, std::nullopt, 0.010, 0.015},
        NetworkTimingCase{"ConnectOnlyUnsetDnsAndTls", std::nullopt, 11000,
                          std::nullopt, StatusCode::kOk, "", 0, std::nullopt,
                          0.011, std::nullopt},
        NetworkTimingCase{"PlainHttpZeroAppconnect", 3000, 9000, 0,
                          StatusCode::kOk, "", 0, 0.003, 0.006, std::nullopt},
        NetworkTimingCase{"ConnectUnsetWithDns", 4000, std::nullopt, 20000,
                          StatusCode::kOk, "", 0, 0.004, std::nullopt,
                          std::nullopt},
        NetworkTimingCase{"DnsFailureSkipsAll", 5000, 10000, std::nullopt,
                          StatusCode::kUnavailable,
                          "CURL error [6]=Could not resolve host", 0,
                          std::nullopt, std::nullopt, std::nullopt},
        NetworkTimingCase{"ConnectErrorZeroConnectRecordsDns", 6000, 0,
                          std::nullopt, StatusCode::kUnavailable,
                          "CURL error [7]=Couldn't connect to server", 0, 0.006,
                          std::nullopt, std::nullopt},
        NetworkTimingCase{"ConnectErrorPositiveConnectRecordsDns", 7000, 15000,
                          20000, StatusCode::kUnavailable,
                          "CURL error [7]=Couldn't connect to server", 0, 0.007,
                          std::nullopt, std::nullopt},
        NetworkTimingCase{"TlsFailureRecordsDnsAndTcp", 2000, 8000, 19000,
                          StatusCode::kUnavailable,
                          "CURL error [35]=SSL connect error", 0, 0.002, 0.006,
                          std::nullopt},
        NetworkTimingCase{"ReusedRecvErrorSkipsAll", 50, 0, std::nullopt,
                          StatusCode::kUnavailable,
                          "CURL error [56]=Failure when receiving data", 0,
                          std::nullopt, std::nullopt, std::nullopt},
        NetworkTimingCase{"ReusedTimeoutSkipsAll", 50, 0, std::nullopt,
                          StatusCode::kDeadlineExceeded,
                          "CURL error [28]=Timeout was reached", 0,
                          std::nullopt, std::nullopt, std::nullopt},
        NetworkTimingCase{"PostHandshakeRecvErrorFullTimings", 1000, 4000,
                          10000, StatusCode::kUnavailable,
                          "CURL error [56]=Failure when receiving data", 99,
                          0.001, 0.003, 0.006},
        NetworkTimingCase{"NegativeConnectSkipsAll", 1000, -1, 5000,
                          StatusCode::kOk, "", 0, std::nullopt, std::nullopt,
                          std::nullopt},
        NetworkTimingCase{"NegativeDnsDoesNotInflateTcp", -500, 4000, 9000,
                          StatusCode::kOk, "", 0, std::nullopt, 0.004, 0.005},
        NetworkTimingCase{"NegativeAppconnectSkipsTls", 1000, 4000, -1,
                          StatusCode::kOk, "", 0, 0.001, 0.003, std::nullopt},
        NetworkTimingCase{"InvertedTcpDeltaSkipped", 8000, 4000, 10000,
                          StatusCode::kOk, "", 0, 0.008, std::nullopt, 0.006},
        NetworkTimingCase{"InvertedTlsDeltaSkipped", 1000, 8000, 4000,
                          StatusCode::kOk, "", 0, 0.001, 0.007, std::nullopt},
        NetworkTimingCase{"EqualDnsAndConnectRecordsZeroTcp", 5000, 5000, 12000,
                          StatusCode::kOk, "", 0, 0.005, 0.0, 0.007},
        NetworkTimingCase{"EqualConnectAndAppconnectRecordsZeroTls", 2000, 8000,
                          8000, StatusCode::kOk, "", 0, 0.002, 0.006, 0.0}),
    [](::testing::TestParamInfo<NetworkTimingCase> const& info) {
      return info.param.name;
    });

TEST(MetricsRestClientTest, EarlyFailureClearsReusedRestContext) {
  std::vector<TimingSample> dns_samples;
  std::vector<TimingSample> tcp_samples;
  std::vector<TimingSample> tls_samples;
  RestAttemptMetricsConfig net_only;
  net_only.network_metrics =
      MakeRecordingNetworkMetrics(&dns_samples, &tcp_samples, &tls_samples);
  auto mock_client = std::make_shared<MockRestClient>();
  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, net_only);

  using std::chrono::microseconds;
  RestContext ctx;
  ctx.set_namelookup_time(microseconds(1000));
  ctx.set_connect_time(microseconds(4000));
  ctx.set_appconnect_time(microseconds(10000));
  EXPECT_CALL(*mock_client, Get)
      .WillOnce([](RestContext& c, RestRequest const&) {
        EXPECT_FALSE(c.namelookup_time().has_value());
        EXPECT_FALSE(c.connect_time().has_value());
        EXPECT_FALSE(c.appconnect_time().has_value());
        return Status(StatusCode::kUnauthenticated, "no token");
      });
  EXPECT_THAT(client->Get(ctx, RestRequest("storage/v1/b/b1/o/o1")),
              StatusIs(StatusCode::kUnauthenticated));
  EXPECT_FALSE(ctx.namelookup_time().has_value());
  EXPECT_FALSE(ctx.connect_time().has_value());
  EXPECT_FALSE(ctx.appconnect_time().has_value());
  EXPECT_TRUE(dns_samples.empty());
  EXPECT_TRUE(tcp_samples.empty());
  EXPECT_TRUE(tls_samples.empty());
}

TEST(MetricsRestClientTest,
     EarlyFailureClearsReusedRestContextWithStandardMetrics) {
  using ::testing::NiceMock;
  std::vector<TimingSample> dns_samples;
  std::vector<TimingSample> tcp_samples;
  std::vector<TimingSample> tls_samples;
  auto meter = std::make_shared<NiceMock<MockMeter>>();
  ON_CALL(*meter, CreateUInt64Counter)
      .WillByDefault([](opentelemetry::nostd::string_view,
                        opentelemetry::nostd::string_view,
                        opentelemetry::nostd::string_view) {
        return std::make_unique<NiceMock<MockCounter<std::uint64_t>>>();
      });
  auto provider = std::make_shared<NiceMock<MockMeterProvider>>();
  ON_CALL(*provider, GetMeter)
      .WillByDefault(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));

  RestAttemptMetricsConfig cfg;
  cfg.attempt_metrics = std::make_shared<AttemptMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "storage.googleapis.com");
  cfg.network_metrics =
      MakeRecordingNetworkMetrics(&dns_samples, &tcp_samples, &tls_samples);
  auto mock_client = std::make_shared<MockRestClient>();
  std::shared_ptr<RestClient> client = MakeMetricsRestClient(mock_client, cfg);

  using std::chrono::microseconds;
  RestContext ctx;
  ctx.set_namelookup_time(microseconds(1000));
  ctx.set_connect_time(microseconds(4000));
  ctx.set_appconnect_time(microseconds(10000));
  EXPECT_CALL(*mock_client, Get)
      .WillOnce([](RestContext& c, RestRequest const&) {
        EXPECT_FALSE(c.namelookup_time().has_value());
        EXPECT_FALSE(c.connect_time().has_value());
        EXPECT_FALSE(c.appconnect_time().has_value());
        return Status(StatusCode::kUnauthenticated, "no token");
      });
  EXPECT_THAT(client->Get(ctx, RestRequest("storage/v1/b/b1/o/o1")),
              StatusIs(StatusCode::kUnauthenticated));
  EXPECT_FALSE(ctx.namelookup_time().has_value());
  EXPECT_FALSE(ctx.connect_time().has_value());
  EXPECT_FALSE(ctx.appconnect_time().has_value());
  EXPECT_TRUE(dns_samples.empty());
  EXPECT_TRUE(tcp_samples.empty());
  EXPECT_TRUE(tls_samples.empty());
}

TEST(MetricsRestClientTest, OkNullptrResponseSkipsNetworkTimings) {
  std::vector<TimingSample> dns_samples;
  std::vector<TimingSample> tcp_samples;
  std::vector<TimingSample> tls_samples;
  RestAttemptMetricsConfig net_only;
  net_only.network_metrics =
      MakeRecordingNetworkMetrics(&dns_samples, &tcp_samples, &tls_samples);
  auto mock_client = std::make_shared<MockRestClient>();
  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, net_only);

  using std::chrono::microseconds;
  EXPECT_CALL(*mock_client, Get)
      .WillOnce([](RestContext& c, RestRequest const&) {
        c.set_namelookup_time(microseconds(5000));
        c.set_connect_time(microseconds(10000));
        c.set_appconnect_time(microseconds(20000));
        return StatusOr<std::unique_ptr<RestResponse>>(nullptr);
      });
  RestContext ctx;
  StatusOr<std::unique_ptr<RestResponse>> r =
      client->Get(ctx, RestRequest("storage/v1/b/b1/o/o1"));
  ASSERT_STATUS_OK(r);
  EXPECT_EQ(*r, nullptr);
  EXPECT_TRUE(dns_samples.empty());
  EXPECT_TRUE(tcp_samples.empty());
  EXPECT_TRUE(tls_samples.empty());
}

TEST(MetricsRestClientTest, Http503RecordsNetworkTimingsAndFailedAttempt) {
  std::unique_ptr<MetricsHarness> h = MakeHarness();
  std::vector<TimingSample> dns_samples;
  std::vector<TimingSample> tcp_samples;
  std::vector<TimingSample> tls_samples;
  RestAttemptMetricsConfig cfg;
  cfg.attempt_metrics = h->config.attempt_metrics;
  cfg.network_metrics =
      MakeRecordingNetworkMetrics(&dns_samples, &tcp_samples, &tls_samples);
  auto mock_client = std::make_shared<MockRestClient>();
  std::shared_ptr<RestClient> client = MakeMetricsRestClient(mock_client, cfg);

  using std::chrono::microseconds;
  EXPECT_CALL(*mock_client, Get)
      .WillOnce([](RestContext& c, RestRequest const&) {
        c.set_namelookup_time(microseconds(3000));
        c.set_connect_time(microseconds(8000));
        c.set_appconnect_time(microseconds(20000));
        auto mock_payload = std::make_unique<MockHttpPayload>();
        EXPECT_CALL(*mock_payload, Read)
            .WillOnce([](absl::Span<char> buffer) {
              std::string_view constexpr kBody = "unavailable";
              std::copy(kBody.begin(), kBody.end(), buffer.begin());
              return kBody.size();
            })
            .WillOnce(Return(std::size_t{0}));
        EXPECT_CALL(*mock_payload, HasUnreadData).WillOnce(Return(true));
        return MakeMockResponse(HttpStatusCode::kServiceUnavailable, {},
                                std::move(mock_payload));
      });

  RestContext ctx;
  StatusOr<std::unique_ptr<RestResponse>> r;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const tok =
        opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{55}));
    r = client->Get(ctx, RestRequest("storage/v1/b/b1/o/o1"));
  }
  ASSERT_STATUS_OK(r);
  EXPECT_EQ((*r)->StatusCode(), HttpStatusCode::kServiceUnavailable);
  EXPECT_TRUE(h->attempts.empty());

  std::unique_ptr<HttpPayload> payload = std::move(**r).ExtractPayload();
  std::array<char, 32> buf{};
  StatusOr<std::size_t> const n1 = payload->Read(absl::MakeSpan(buf));
  ASSERT_STATUS_OK(n1);
  EXPECT_EQ(*n1, 11U);
  StatusOr<std::size_t> const n2 = payload->Read(absl::MakeSpan(buf));
  ASSERT_STATUS_OK(n2);
  EXPECT_EQ(*n2, 0U);

  ASSERT_EQ(dns_samples.size(), 1U);
  EXPECT_THAT(dns_samples[0].seconds, DoubleNear(0.003, 1e-9));
  EXPECT_EQ(dns_samples[0].attrs.at("rpc.system.name"), "http");
  EXPECT_EQ(dns_samples[0].marker, 55);
  ASSERT_EQ(tcp_samples.size(), 1U);
  EXPECT_THAT(tcp_samples[0].seconds, DoubleNear(0.005, 1e-9));
  EXPECT_EQ(tcp_samples[0].attrs.at("network.path"), "cloudpath");
  EXPECT_EQ(tcp_samples[0].marker, 55);
  ASSERT_EQ(tls_samples.size(), 1U);
  EXPECT_THAT(tls_samples[0].seconds, DoubleNear(0.012, 1e-9));
  EXPECT_EQ(tls_samples[0].attrs.at("network.path"), "cloudpath");
  EXPECT_EQ(tls_samples[0].marker, 55);

  ASSERT_EQ(h->attempts.size(), 1U);
  EXPECT_EQ(h->attempts[0].strings["error.type"], "UNAVAILABLE");
  EXPECT_EQ(h->attempts[0].ints["http.response.status_code"], 503);
  ASSERT_EQ(h->errors.size(), 1U);
  EXPECT_EQ(h->errors[0].at("error.type"), "UNAVAILABLE");
  EXPECT_TRUE(h->server_unreached.empty());
}

TEST(MetricsRestClientTest, RecordsActiveRequestsAcrossLifecycleAndErrors) {
  std::vector<storage::testing::ActiveRequestEvent> events;

  // Debug-only config must not be skipped by MakeMetricsRestClient.
  RestAttemptMetricsConfig debug_only;
  debug_only.debug_request_metrics =
      storage::testing::MakeActiveRequestDebugMetrics(&events,
                                                      "storage.googleapis.com");

  auto mock_client = std::make_shared<MockRestClient>();
  std::int64_t active_during_get = 0;
  auto current_active = [&events] {
    return storage::testing::CurrentActiveRequests(events);
  };

  // 1. Streaming read: +1 before fn(), stays +1 across headers & first Read,
  // -1 once on EOF.
  auto stream_payload = std::make_unique<MockHttpPayload>();
  EXPECT_CALL(*stream_payload, Read)
      .WillOnce(Return(std::size_t{4}))
      .WillOnce(Return(std::size_t{0}));
  EXPECT_CALL(*stream_payload, HasUnreadData).WillOnce(Return(true));
  auto err_payload = std::make_unique<MockHttpPayload>();
  EXPECT_CALL(*err_payload, Read)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "body reset")));
  EXPECT_CALL(*err_payload, HasUnreadData).WillRepeatedly(Return(true));
  EXPECT_CALL(*mock_client, Get)
      .WillOnce([&](RestContext&, RestRequest const&) {
        active_during_get = current_active();
        return MakeMockResponse(HttpStatusCode::kOk, {},
                                std::move(stream_payload));
      })
      // 1b. In-stream payload Read() error -> -1 while payload is still alive.
      .WillOnce([p = std::move(err_payload)](RestContext&,
                                             RestRequest const&) mutable {
        return MakeMockResponse(HttpStatusCode::kOk, {}, std::move(p));
      })
      // 2. Transport error -> +1 then -1.
      .WillOnce(Return(Status(StatusCode::kUnavailable, "reset")))
      // 3. OK nullptr -> +1 then -1.
      .WillOnce(Return(ByMove(std::unique_ptr<RestResponse>(nullptr))))
      // 4. Abandoned response (destroyed without EOF) -> +1 then -1.
      .WillOnce(Return(ByMove(MakeMockResponse(HttpStatusCode::kOk))));
#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  std::int64_t active_during_delete = -1;
  EXPECT_CALL(*mock_client, Delete)
      .WillOnce(
          [&](RestContext&,
              RestRequest const&) -> StatusOr<std::unique_ptr<RestResponse>> {
            active_during_delete = current_active();
            throw std::runtime_error("boom");
          });
#endif

  std::shared_ptr<RestClient> client =
      MakeMetricsRestClient(mock_client, debug_only);
  ASSERT_NE(client, mock_client);
  RestContext ctx;
  RestRequest read_req("storage/v1/b/b1/o/o1");
  read_req.AddQueryParameter("alt", "media");

  {
    StatusOr<std::unique_ptr<RestResponse>> resp;
    {
      opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
          tok = opentelemetry::context::RuntimeContext::Attach(
              opentelemetry::context::Context("trace_marker",
                                              std::int64_t{55}));
      resp = client->Get(ctx, read_req);
    }
    ASSERT_STATUS_OK(resp);
    EXPECT_EQ(active_during_get, 1);
    EXPECT_EQ(current_active(), 1);
    std::unique_ptr<HttpPayload> payload = std::move(**resp).ExtractPayload();
    std::array<char, 8> buf{};
    ASSERT_STATUS_OK(payload->Read(absl::MakeSpan(buf)));
    EXPECT_EQ(current_active(), 1);
    ASSERT_STATUS_OK(payload->Read(absl::MakeSpan(buf)));
    EXPECT_EQ(current_active(), 0);
  }
  auto check_pair = [&](std::size_t idx, std::string_view expected_op,
                        std::int64_t expected_marker) {
    SCOPED_TRACE(idx);
    ASSERT_GE(events.size(), idx + 2U);
    EXPECT_EQ(events[idx].delta, 1);
    EXPECT_EQ(events[idx + 1].delta, -1);
    EXPECT_EQ(events[idx].attrs["rpc.system.name"], "http");
    EXPECT_EQ(events[idx].attrs["gcp.storage.operation"], expected_op);
    EXPECT_EQ(events[idx].attrs.count("network.path"), 0U);
    EXPECT_EQ(events[idx + 1].attrs, events[idx].attrs);
    EXPECT_EQ(events[idx].marker, expected_marker);
    EXPECT_EQ(events[idx + 1].marker, expected_marker);
  };

  EXPECT_EQ(current_active(), 0);
  ASSERT_EQ(events.size(), 2U);
  check_pair(0U, "ReadObject", 55);

  {
    StatusOr<std::unique_ptr<RestResponse>> resp = client->Get(ctx, read_req);
    ASSERT_STATUS_OK(resp);
    EXPECT_EQ(current_active(), 1);
    std::unique_ptr<HttpPayload> payload = std::move(**resp).ExtractPayload();
    EXPECT_TRUE(payload->HasUnreadData());
    EXPECT_EQ(current_active(), 1);
    std::array<char, 8> buf{};
    EXPECT_THAT(payload->Read(absl::MakeSpan(buf)),
                StatusIs(StatusCode::kUnavailable));
    EXPECT_EQ(current_active(), 0);
  }
  check_pair(2U, "ReadObject", 0);

  RestRequest get_req("storage/v1/b/b1/o/o1");
  EXPECT_THAT(client->Get(ctx, get_req), StatusIs(StatusCode::kUnavailable));
  EXPECT_EQ(current_active(), 0);
  check_pair(4U, "GetObject", 0);
  {
    StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx, get_req);
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(*r, nullptr);
  }
  EXPECT_EQ(current_active(), 0);
  check_pair(6U, "GetObject", 0);
  {
    StatusOr<std::unique_ptr<RestResponse>> r = client->Get(ctx, get_req);
    ASSERT_STATUS_OK(r);
    EXPECT_EQ(current_active(), 1);
  }
  EXPECT_EQ(current_active(), 0);
  check_pair(8U, "GetObject", 0);
#ifdef GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  EXPECT_THROW((void)client->Delete(ctx, get_req), std::runtime_error);
  EXPECT_EQ(active_during_delete, 1);
  EXPECT_EQ(current_active(), 0);
  check_pair(10U, "DeleteObject", 0);
  EXPECT_EQ(events.size(), 12U);
#else
  EXPECT_EQ(events.size(), 10U);
#endif

  // Debug-only mode skips StatusCode/Headers inspection on HTTP error
  // responses.
  {
    std::size_t const before = events.size();
    auto err_mock = std::make_shared<MockRestClient>();
    auto err_resp = std::make_unique<StrictMock<MockRestResponse>>();
    EXPECT_CALL(*err_resp, StatusCode).Times(0);
    EXPECT_CALL(*err_resp, Headers).Times(0);
    EXPECT_CALL(*err_mock, Get)
        .WillOnce(
            Return(ByMove(std::unique_ptr<RestResponse>(std::move(err_resp)))));
    std::shared_ptr<RestClient> err_client =
        MakeMetricsRestClient(err_mock, debug_only);
    {
      StatusOr<std::unique_ptr<RestResponse>> r = err_client->Get(ctx, get_req);
      ASSERT_STATUS_OK(r);
      EXPECT_EQ(current_active(), 1);
    }
    EXPECT_EQ(current_active(), 0);
    EXPECT_EQ(events.size(), before + 2U);
    check_pair(before, "GetObject", 0);
  }

  // Debug + network_metrics (with no standard recorders) still records network
  // timings on OK and transport errors, while skipping OK nullptr.
  {
    std::vector<TimingSample> dns_samples;
    std::vector<TimingSample> tcp_samples;
    std::vector<TimingSample> tls_samples;
    RestAttemptMetricsConfig debug_net;
    debug_net.debug_request_metrics = debug_only.debug_request_metrics;
    debug_net.network_metrics =
        MakeRecordingNetworkMetrics(&dns_samples, &tcp_samples, &tls_samples);
    auto net_mock = std::make_shared<MockRestClient>();
    using std::chrono::microseconds;
    EXPECT_CALL(*net_mock, Get)
        .WillOnce([](RestContext& c, RestRequest const&) {
          c.set_namelookup_time(microseconds(2000));
          c.set_connect_time(microseconds(6000));
          c.set_appconnect_time(microseconds(14000));
          return MakeMockResponse(HttpStatusCode::kOk);
        })
        .WillOnce([](RestContext& c, RestRequest const&) {
          c.set_namelookup_time(microseconds(2000));
          c.set_connect_time(microseconds(6000));
          return StatusOr<std::unique_ptr<RestResponse>>(nullptr);
        })
        .WillOnce([](RestContext& c, RestRequest const&) {
          c.set_namelookup_time(microseconds(3000));
          c.set_connect_time(microseconds(0));
          return Status(StatusCode::kUnavailable,
                        "CURL error [7]=Couldn't connect to server");
        });
    std::shared_ptr<RestClient> net_client =
        MakeMetricsRestClient(net_mock, debug_net);
    std::size_t const b = events.size();
    {
      StatusOr<std::unique_ptr<RestResponse>> r = net_client->Get(ctx, get_req);
      ASSERT_STATUS_OK(r);
      EXPECT_EQ(current_active(), 1);
      ASSERT_EQ(dns_samples.size(), 1U);
      ASSERT_EQ(tcp_samples.size(), 1U);
      ASSERT_EQ(tls_samples.size(), 1U);
    }
    {
      StatusOr<std::unique_ptr<RestResponse>> r = net_client->Get(ctx, get_req);
      ASSERT_STATUS_OK(r);
      EXPECT_EQ(*r, nullptr);
      EXPECT_EQ(dns_samples.size(), 1U);
    }
    EXPECT_THAT(net_client->Get(ctx, get_req),
                StatusIs(StatusCode::kUnavailable));
    EXPECT_EQ(dns_samples.size(), 2U);
    EXPECT_EQ(tcp_samples.size(), 1U);
    EXPECT_EQ(tls_samples.size(), 1U);
    EXPECT_EQ(current_active(), 0);
    EXPECT_EQ(events.size(), b + 6U);
    check_pair(b, "GetObject", 0);
    check_pair(b + 2U, "GetObject", 0);
    check_pair(b + 4U, "GetObject", 0);
  }

  // Combined standard + debug config records both without interfering.
  {
    std::unique_ptr<MetricsHarness> h = MakeHarness();
    h->config.debug_request_metrics =
        storage::testing::MakeActiveRequestDebugMetrics(
            &events, "storage.googleapis.com");
    std::size_t const before = events.size();
    auto combined_mock = std::make_shared<MockRestClient>();
    EXPECT_CALL(*combined_mock, Get).WillOnce([] {
      return MakeMockResponse(HttpStatusCode::kOk);
    });
    std::shared_ptr<rest_internal::RestClient> combined =
        MakeMetricsRestClient(combined_mock, h->config);
    ASSERT_STATUS_OK(combined->Get(ctx, get_req));
    EXPECT_EQ(h->attempts.size(), 1U);
    EXPECT_EQ(events.size(), before + 2U);
    EXPECT_EQ(current_active(), 0);
    check_pair(before, "GetObject", 0);

    // Combined streaming payload decrements on EOF while payload stays alive.
    std::size_t const stream_before = events.size();
    auto combined_stream_mock = std::make_shared<MockRestClient>();
    auto combined_payload = std::make_unique<MockHttpPayload>();
    EXPECT_CALL(*combined_payload, Read)
        .WillOnce(Return(std::size_t{4}))
        .WillOnce(Return(std::size_t{0}));
    EXPECT_CALL(*combined_payload, HasUnreadData).WillOnce(Return(true));
    EXPECT_CALL(*combined_stream_mock, Get)
        .WillOnce([p = std::move(combined_payload)](
                      RestContext&, RestRequest const&) mutable {
          return MakeMockResponse(HttpStatusCode::kOk, {}, std::move(p));
        });
    std::shared_ptr<rest_internal::RestClient> combined_stream =
        MakeMetricsRestClient(combined_stream_mock, h->config);
    {
      StatusOr<std::unique_ptr<RestResponse>> r =
          combined_stream->Get(ctx, read_req);
      ASSERT_STATUS_OK(r);
      EXPECT_EQ(current_active(), 1);
      std::unique_ptr<HttpPayload> payload = std::move(**r).ExtractPayload();
      EXPECT_EQ(current_active(), 1);
      std::array<char, 8> buf{};
      StatusOr<std::size_t> const n1 = payload->Read(absl::MakeSpan(buf));
      ASSERT_STATUS_OK(n1);
      EXPECT_EQ(*n1, 4U);
      EXPECT_EQ(current_active(), 1);
      StatusOr<std::size_t> const n2 = payload->Read(absl::MakeSpan(buf));
      ASSERT_STATUS_OK(n2);
      EXPECT_EQ(*n2, 0U);
      EXPECT_EQ(current_active(), 0);
      ASSERT_EQ(h->attempts.size(), 2U);
      EXPECT_EQ(h->attempts[1].strings["gcp.storage.operation"], "ReadObject");
      EXPECT_EQ(h->attempts[1].strings["error.type"], "OK");
      EXPECT_EQ(h->attempts[1].ints["http.response.status_code"], 200);
      EXPECT_EQ(h->http_durations.size(), 2U);
      EXPECT_TRUE(h->errors.empty());
    }
    EXPECT_EQ(events.size(), stream_before + 2U);
    check_pair(stream_before, "ReadObject", 0);
  }

  // Debug-only final non-zero Read() with `!HasUnreadData()` and abandoned
  // extracted HttpPayload.
  {
    auto extra_mock = std::make_shared<MockRestClient>();
    auto single_chunk = std::make_unique<MockHttpPayload>();
    EXPECT_CALL(*single_chunk, Read).WillOnce(Return(std::size_t{3}));
    EXPECT_CALL(*single_chunk, HasUnreadData).WillOnce(Return(false));
    auto abandoned_payload = std::make_unique<MockHttpPayload>();
    EXPECT_CALL(*extra_mock, Get)
        .WillOnce([p = std::move(single_chunk)](RestContext&,
                                                RestRequest const&) mutable {
          return MakeMockResponse(HttpStatusCode::kOk, {}, std::move(p));
        })
        .WillOnce([p = std::move(abandoned_payload)](
                      RestContext&, RestRequest const&) mutable {
          return MakeMockResponse(HttpStatusCode::kOk, {}, std::move(p));
        });
    std::shared_ptr<RestClient> extra_client =
        MakeMetricsRestClient(extra_mock, debug_only);
    std::size_t const b1 = events.size();
    {
      StatusOr<std::unique_ptr<RestResponse>> r =
          extra_client->Get(ctx, read_req);
      ASSERT_STATUS_OK(r);
      std::unique_ptr<HttpPayload> payload = std::move(**r).ExtractPayload();
      EXPECT_EQ(current_active(), 1);
      std::array<char, 8> buf{};
      ASSERT_STATUS_OK(payload->Read(absl::MakeSpan(buf)));
      EXPECT_EQ(current_active(), 0);
    }
    EXPECT_EQ(events.size(), b1 + 2U);
    check_pair(b1, "ReadObject", 0);

    std::size_t const b2 = events.size();
    {
      StatusOr<std::unique_ptr<RestResponse>> r =
          extra_client->Get(ctx, read_req);
      ASSERT_STATUS_OK(r);
      std::unique_ptr<HttpPayload> payload = std::move(**r).ExtractPayload();
      EXPECT_EQ(current_active(), 1);
    }
    EXPECT_EQ(current_active(), 0);
    EXPECT_EQ(events.size(), b2 + 2U);
    check_pair(b2, "ReadObject", 0);
  }

  // Each remaining standard recorder individually enables the standard path
  // alongside debug_request_metrics.
  {
    std::unique_ptr<MetricsHarness> h = MakeHarness();
    RestAttemptMetricsConfig c;
    c.debug_request_metrics = debug_only.debug_request_metrics;
    c.attempt_metrics = h->config.attempt_metrics;
    std::size_t const b = events.size();
    std::int64_t active_in_get = -1;
    auto m = std::make_shared<MockRestClient>();
    EXPECT_CALL(*m, Get).WillOnce([&](RestContext&, RestRequest const&) {
      active_in_get = current_active();
      return MakeMockResponse(HttpStatusCode::kOk);
    });
    ASSERT_STATUS_OK(MakeMetricsRestClient(m, c)->Get(ctx, get_req));
    EXPECT_EQ(active_in_get, 1);
    ASSERT_EQ(h->attempts.size(), 1U);
    EXPECT_EQ(h->attempts[0].strings["gcp.storage.operation"], "GetObject");
    EXPECT_EQ(h->attempts[0].strings["error.type"], "OK");
    EXPECT_EQ(current_active(), 0);
    EXPECT_EQ(events.size(), b + 2U);
    check_pair(b, "GetObject", 0);
  }
  {
    std::unique_ptr<MetricsHarness> h = MakeHarness();
    RestAttemptMetricsConfig c;
    c.debug_request_metrics = debug_only.debug_request_metrics;
    c.attempt_timing_metrics = h->config.attempt_timing_metrics;
    std::size_t const b = events.size();
    std::int64_t active_in_get = -1;
    auto m = std::make_shared<MockRestClient>();
    EXPECT_CALL(*m, Get).WillOnce([&](RestContext&, RestRequest const&) {
      active_in_get = current_active();
      return MakeMockResponse(HttpStatusCode::kOk);
    });
    ASSERT_STATUS_OK(MakeMetricsRestClient(m, c)->Get(ctx, get_req));
    EXPECT_EQ(active_in_get, 1);
    ASSERT_EQ(h->ttfbs.size(), 1U);
    EXPECT_EQ(h->ttfbs[0]["gcp.storage.operation"], "GetObject");
    EXPECT_EQ(h->ttfbs[0]["network.path"], "cloudpath");
    EXPECT_EQ(current_active(), 0);
    EXPECT_EQ(events.size(), b + 2U);
    check_pair(b, "GetObject", 0);
  }
  {
    std::unique_ptr<MetricsHarness> h = MakeHarness();
    RestAttemptMetricsConfig c;
    c.debug_request_metrics = debug_only.debug_request_metrics;
    c.server_unreached_metrics = h->config.server_unreached_metrics;
    std::size_t const b = events.size();
    std::int64_t active_in_get = -1;
    auto m = std::make_shared<MockRestClient>();
    EXPECT_CALL(*m, Get).WillOnce([&](RestContext&, RestRequest const&) {
      active_in_get = current_active();
      return Status(StatusCode::kUnavailable,
                    "CURL error [6]=Could not resolve host");
    });
    EXPECT_THAT(MakeMetricsRestClient(m, c)->Get(ctx, get_req),
                StatusIs(StatusCode::kUnavailable));
    EXPECT_EQ(active_in_get, 1);
    ASSERT_EQ(h->server_unreached.size(), 1U);
    EXPECT_EQ(h->server_unreached[0]["gcp.storage.operation"], "GetObject");
    EXPECT_EQ(h->server_unreached[0]["error.type"], "DNS_FAILURE");
    EXPECT_EQ(current_active(), 0);
    EXPECT_EQ(events.size(), b + 2U);
    check_pair(b, "GetObject", 0);
  }
  // Empty download: `HasUnreadData() == false` decrements once while payload is
  // still alive (before destruction), without requiring a `Read()` call.
  {
    std::size_t const b = events.size();
    auto empty_payload = std::make_unique<MockHttpPayload>();
    EXPECT_CALL(*empty_payload, HasUnreadData).WillRepeatedly(Return(false));
    auto empty_resp = std::make_unique<MockRestResponse>();
    EXPECT_CALL(*empty_resp, StatusCode)
        .WillRepeatedly(Return(HttpStatusCode::kOk));
    EXPECT_CALL(*empty_resp, Headers)
        .WillRepeatedly(Return(std::multimap<std::string, std::string>{}));
    EXPECT_CALL(std::move(*empty_resp), ExtractPayload)
        .WillOnce(Return(ByMove(std::move(empty_payload))));
    auto m = std::make_shared<MockRestClient>();
    EXPECT_CALL(*m, Get).WillOnce(Return(ByMove(
        StatusOr<std::unique_ptr<RestResponse>>(std::move(empty_resp)))));
    StatusOr<std::unique_ptr<RestResponse>> resp =
        MakeMetricsRestClient(m, debug_only)->Get(ctx, read_req);
    ASSERT_STATUS_OK(resp);
    EXPECT_EQ(current_active(), 1);
    std::unique_ptr<HttpPayload> payload = std::move(**resp).ExtractPayload();
    EXPECT_EQ(current_active(), 1);
    EXPECT_FALSE(payload->HasUnreadData());
    EXPECT_EQ(current_active(), 0);
    EXPECT_FALSE(payload->HasUnreadData());
    EXPECT_EQ(current_active(), 0);
    payload.reset();
    EXPECT_EQ(current_active(), 0);
    EXPECT_EQ(events.size(), b + 2U);
    check_pair(b, "ReadObject", 0);
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

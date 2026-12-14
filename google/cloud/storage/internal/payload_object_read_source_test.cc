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

#include "google/cloud/storage/internal/payload_object_read_source.h"
#include "google/cloud/storage/internal/http_response.h"
#include "google/cloud/storage/internal/object_read_source.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_client.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/version.h"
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
#include <cstddef>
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

using ::google::cloud::storage::internal::HttpResponse;
using ::google::cloud::storage::internal::HttpStatusCode;
using ::google::cloud::storage::internal::ObjectReadSource;
using ::google::cloud::storage::internal::ReadSourceResult;
using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::storage::testing::MockObjectReadSource;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::ByMove;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Pair;
using ::testing::Return;
using ::testing::StrictMock;
using ::testing::UnorderedElementsAre;

using UInt64HistPtr = opentelemetry::nostd::unique_ptr<
    opentelemetry::metrics::Histogram<std::uint64_t>>;

struct RecordedPayload {
  std::uint64_t bytes = 0;
  std::map<std::string, std::string> attrs;
  std::int64_t ctx_marker = 0;
};

struct PayloadHarness {
  std::shared_ptr<PayloadMetrics> metrics;
  std::vector<RecordedPayload> recorded;
};

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

std::unique_ptr<PayloadHarness> MakeHarness() {
  auto harness = std::make_unique<PayloadHarness>();
  PayloadHarness* h = harness.get();

  auto req_hist = std::make_unique<StrictMock<MockHistogram<std::uint64_t>>>();
  auto resp_hist = std::make_unique<MockHistogram<std::uint64_t>>();
  EXPECT_CALL(*resp_hist, Record(_, _, _))
      .WillRepeatedly([h](std::uint64_t value,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        h->recorded.push_back(
            {value, ExtractStringMetricAttrs(kv), ExtractMarker(ctx)});
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.request.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(UInt64HistPtr(req_hist.release()))));
  EXPECT_CALL(*meter,
              CreateUInt64Histogram(Eq("gcp.storage.client.response.body.size"),
                                    _, Eq("By")))
      .WillOnce(Return(ByMove(UInt64HistPtr(resp_hist.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));

  harness->metrics = std::make_shared<PayloadMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "storage.googleapis.com", "grpc");
  return harness;
}

std::string ExpectedVersion() {
  return std::to_string(google::cloud::version_major()) + "." +
         std::to_string(google::cloud::version_minor()) + "." +
         std::to_string(google::cloud::version_patch());
}

TEST(PayloadObjectReadSourceTest,
     MultiChunkReadRecordsTotalDeliveredBytesAndContext) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  char buf[16];
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read(buf, sizeof(buf)))
      .WillOnce(
          Return(ReadSourceResult{std::size_t{256}, HttpResponse{100, {}, {}}}))
      .WillOnce(Return(
          ReadSourceResult{std::size_t{512}, HttpResponse{200, {}, {}}}));
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(true)).WillOnce(Return(false));
  EXPECT_CALL(*child, Close).WillOnce(Return(HttpResponse{200, {}, {}}));

  std::unique_ptr<ObjectReadSource> source;
  {
    opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const
        token = opentelemetry::context::RuntimeContext::Attach(
            opentelemetry::context::Context("trace_marker", std::int64_t{77}));
    std::string client_method = "Client::ReadObject";
    source = MakePayloadObjectReadSource(std::move(child), harness->metrics,
                                         client_method);
    // Overwrite caller's string to verify PayloadObjectReadSource owns a copy.
    client_method.assign(client_method.size(), 'x');
  }

  EXPECT_THAT(source->Read(buf, sizeof(buf)),
              IsOkAndHolds(AllOf(
                  Field(&ReadSourceResult::bytes_received, std::size_t{256}),
                  Field(&ReadSourceResult::response,
                        Field(&HttpResponse::status_code,
                              HttpStatusCode::kContinue)))));
  EXPECT_TRUE(harness->recorded.empty());

  EXPECT_THAT(
      source->Read(buf, sizeof(buf)),
      IsOkAndHolds(AllOf(
          Field(&ReadSourceResult::bytes_received, std::size_t{512}),
          Field(&ReadSourceResult::response,
                Field(&HttpResponse::status_code, HttpStatusCode::kOk)))));
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 768U);
  EXPECT_EQ(harness->recorded[0].ctx_marker, 77);
  EXPECT_THAT(
      harness->recorded[0].attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ExpectedVersion()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "storage.googleapis.com"),
                           Pair("rpc.system.name", "grpc"),
                           Pair("gcp.storage.operation", "ReadObject"),
                           Pair("gcp.client.method", "Client::ReadObject")));

  // Subsequent Close() and destruction must not double-record.
  EXPECT_THAT(source->Close(), IsOkAndHolds(Field(&HttpResponse::status_code,
                                                  HttpStatusCode::kOk)));
  source.reset();
  EXPECT_EQ(harness->recorded.size(), 1U);
}

TEST(PayloadObjectReadSourceTest, EmptyObjectRecordsZeroBytes) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read)
      .WillOnce(
          Return(ReadSourceResult{std::size_t{0}, HttpResponse{200, {}, {}}}));
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(false));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  char buf[16];
  ASSERT_STATUS_OK(source->Read(buf, sizeof(buf)));
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 0U);
}

TEST(PayloadObjectReadSourceTest, EarlyCloseRecordsPartialBytesImmediately) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read)
      .WillOnce(Return(
          ReadSourceResult{std::size_t{128}, HttpResponse{100, {}, {}}}));
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(true));
  EXPECT_CALL(*child, Close)
      .WillOnce(Return(HttpResponse{200, {}, {}}))
      .WillOnce(Return(HttpResponse{200, {}, {}}));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  char buf[16];
  ASSERT_STATUS_OK(source->Read(buf, sizeof(buf)));
  EXPECT_TRUE(harness->recorded.empty());

  ASSERT_STATUS_OK(source->Close());
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 128U);

  ASSERT_STATUS_OK(source->Close());
  source.reset();
  EXPECT_EQ(harness->recorded.size(), 1U);
}

TEST(PayloadObjectReadSourceTest,
     CleanCloseWithZeroBytesRecordsZeroImmediately) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Close).WillOnce(Return(HttpResponse{200, {}, {}}));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  ASSERT_STATUS_OK(source->Close());
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 0U);

  source.reset();
  EXPECT_EQ(harness->recorded.size(), 1U);
}

TEST(PayloadObjectReadSourceTest, DestructorWithoutCloseRecordsDeliveredBytes) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read)
      .WillOnce(
          Return(ReadSourceResult{std::size_t{64}, HttpResponse{100, {}, {}}}));
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(true));

  {
    std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
        std::move(child), harness->metrics, "Client::DownloadToFile");
    char buf[16];
    ASSERT_STATUS_OK(source->Read(buf, sizeof(buf)));
    EXPECT_TRUE(harness->recorded.empty());
  }
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 64U);
  EXPECT_EQ(harness->recorded[0].attrs["gcp.client.method"],
            "Client::DownloadToFile");
}

TEST(PayloadObjectReadSourceTest, CleanDestructorWithZeroBytesRecordsZero) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  {
    std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
        std::move(child), harness->metrics, "Client::ReadObject");
    EXPECT_TRUE(harness->recorded.empty());
  }
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 0U);
}

TEST(PayloadObjectReadSourceTest, ErrorWithZeroBytesOmitsMetric) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read)
      .WillOnce(Return(Status(StatusCode::kNotFound, "missing")));
  // Return 200 from Close() (like RetryObjectReadSource /
  // HedgedObjectReadSource after a failed Read()) to pin sticky `failed_`
  // preservation.
  EXPECT_CALL(*child, Close)
      .WillOnce(Return(HttpResponse{HttpStatusCode::kOk, {}, {}}));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  char buf[16];
  EXPECT_THAT(source->Read(buf, sizeof(buf)), StatusIs(StatusCode::kNotFound));
  EXPECT_THAT(source->Close(), IsOkAndHolds(Field(&HttpResponse::status_code,
                                                  HttpStatusCode::kOk)));
  source.reset();
  EXPECT_TRUE(harness->recorded.empty());
}

TEST(PayloadObjectReadSourceTest, CloseErrorWithZeroBytesOmitsMetric) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Close)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "reset")));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  EXPECT_THAT(source->Close(), StatusIs(StatusCode::kUnavailable));
  source.reset();
  EXPECT_TRUE(harness->recorded.empty());
}

TEST(PayloadObjectReadSourceTest, HttpErrorStatusWithZeroBytesOmitsMetric) {
  for (long const code : {static_cast<long>(HttpStatusCode::kNotModified),
                          static_cast<long>(HttpStatusCode::kNotFound)}) {
    SCOPED_TRACE("Read HTTP status=" + std::to_string(code));
    std::unique_ptr<PayloadHarness> harness = MakeHarness();
    auto child = std::make_unique<MockObjectReadSource>();
    EXPECT_CALL(*child, Read)
        .WillOnce(Return(
            ReadSourceResult{std::size_t{0}, HttpResponse{code, {}, {}}}));
    EXPECT_CALL(*child, Close)
        .WillOnce(Return(HttpResponse{HttpStatusCode::kOk, {}, {}}));

    std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
        std::move(child), harness->metrics, "Client::ReadObject");
    char buf[16];
    EXPECT_THAT(source->Read(buf, sizeof(buf)),
                IsOkAndHolds(Field(&ReadSourceResult::response,
                                   Field(&HttpResponse::status_code, code))));
    EXPECT_THAT(source->Close(), IsOkAndHolds(Field(&HttpResponse::status_code,
                                                    HttpStatusCode::kOk)));
    source.reset();
    EXPECT_TRUE(harness->recorded.empty());
  }

  for (long const code :
       {static_cast<long>(HttpStatusCode::kNotModified),
        static_cast<long>(HttpStatusCode::kServiceUnavailable)}) {
    SCOPED_TRACE("Close HTTP status=" + std::to_string(code));
    std::unique_ptr<PayloadHarness> harness = MakeHarness();
    auto child = std::make_unique<MockObjectReadSource>();
    EXPECT_CALL(*child, Close).WillOnce(Return(HttpResponse{code, {}, {}}));

    std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
        std::move(child), harness->metrics, "Client::ReadObject");
    EXPECT_THAT(source->Close(),
                IsOkAndHolds(Field(&HttpResponse::status_code, code)));
    source.reset();
    EXPECT_TRUE(harness->recorded.empty());
  }
}

TEST(PayloadObjectReadSourceTest,
     ZeroByteEofAfterPriorZeroByteErrorOmitsMetric) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "error")))
      .WillOnce(
          Return(ReadSourceResult{std::size_t{0}, HttpResponse{200, {}, {}}}));
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(false));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  char buf[16];
  EXPECT_THAT(source->Read(buf, sizeof(buf)),
              StatusIs(StatusCode::kUnavailable));
  ASSERT_STATUS_OK(source->Read(buf, sizeof(buf)));
  source.reset();
  EXPECT_TRUE(harness->recorded.empty());
}

TEST(PayloadObjectReadSourceTest,
     ErrorAfterPartialReadRecordsDeliveredBytesOnce) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read)
      .WillOnce(
          Return(ReadSourceResult{std::size_t{256}, HttpResponse{100, {}, {}}}))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "mid-stream reset")));
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(true));
  EXPECT_CALL(*child, Close).WillOnce(Return(HttpResponse{503, {}, {}}));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  char buf[16];
  ASSERT_STATUS_OK(source->Read(buf, sizeof(buf)));
  EXPECT_THAT(source->Read(buf, sizeof(buf)),
              StatusIs(StatusCode::kUnavailable));
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 256U);

  ASSERT_STATUS_OK(source->Close());
  source.reset();
  EXPECT_EQ(harness->recorded.size(), 1U);
}

TEST(PayloadObjectReadSourceTest,
     HttpErrorAfterPartialReadRecordsDeliveredBytesImmediately) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read)
      .WillOnce(
          Return(ReadSourceResult{std::size_t{256}, HttpResponse{100, {}, {}}}))
      .WillOnce(
          Return(ReadSourceResult{std::size_t{0}, HttpResponse{503, {}, {}}}));
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(true));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  char buf[16];
  ASSERT_STATUS_OK(source->Read(buf, sizeof(buf)));
  ASSERT_STATUS_OK(source->Read(buf, sizeof(buf)));
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 256U);

  source.reset();
  EXPECT_EQ(harness->recorded.size(), 1U);
}

TEST(PayloadObjectReadSourceTest,
     CloseErrorAfterPartialReadRecordsDeliveredBytesImmediately) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, Read)
      .WillOnce(Return(
          ReadSourceResult{std::size_t{256}, HttpResponse{100, {}, {}}}));
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(true));
  EXPECT_CALL(*child, Close)
      .WillOnce(Return(Status(StatusCode::kUnavailable, "close failed")));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  char buf[16];
  ASSERT_STATUS_OK(source->Read(buf, sizeof(buf)));
  EXPECT_THAT(source->Close(), StatusIs(StatusCode::kUnavailable));
  ASSERT_EQ(harness->recorded.size(), 1U);
  EXPECT_EQ(harness->recorded[0].bytes, 256U);

  source.reset();
  EXPECT_EQ(harness->recorded.size(), 1U);
}

TEST(PayloadObjectReadSourceTest, FactoryHandlesNullChildAndNullMetrics) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  EXPECT_EQ(MakePayloadObjectReadSource(nullptr, harness->metrics,
                                        "Client::ReadObject"),
            nullptr);

  auto child = std::make_unique<MockObjectReadSource>();
  ObjectReadSource* raw = child.get();
  std::unique_ptr<ObjectReadSource> passthrough = MakePayloadObjectReadSource(
      std::move(child), nullptr, "Client::ReadObject");
  EXPECT_EQ(passthrough.get(), raw);
}

TEST(PayloadObjectReadSourceTest, DelegatesIsOpenToChild) {
  std::unique_ptr<PayloadHarness> harness = MakeHarness();
  auto child = std::make_unique<MockObjectReadSource>();
  EXPECT_CALL(*child, IsOpen).WillOnce(Return(true)).WillOnce(Return(false));

  std::unique_ptr<ObjectReadSource> source = MakePayloadObjectReadSource(
      std::move(child), harness->metrics, "Client::ReadObject");
  EXPECT_TRUE(source->IsOpen());
  EXPECT_FALSE(source->IsOpen());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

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

#include "google/cloud/storage/internal/http_attempt_timing_metrics.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/version.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/attribute_value.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/string_view.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <opentelemetry/version.h>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::testing::_;
using ::testing::ByMove;
using ::testing::DoubleEq;
using ::testing::Eq;
using ::testing::Pair;
using ::testing::Return;
using ::testing::UnorderedElementsAre;

using HistPtr =
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Histogram<double>>;

struct CapturedAttrs {
  std::map<std::string, std::string> strings;
  std::map<std::string, std::int64_t> ints;
};

CapturedAttrs ExtractAttrs(
    opentelemetry::common::KeyValueIterable const& iterable) {
  CapturedAttrs result;
  iterable.ForEachKeyValue(
      [&](opentelemetry::nostd::string_view key,
          opentelemetry::common::AttributeValue value) noexcept {
        std::string const k(key.data(), key.size());
        if (auto const* sv =
                opentelemetry::nostd::get_if<opentelemetry::nostd::string_view>(
                    &value)) {
          result.strings.emplace(k, std::string(sv->data(), sv->size()));
        } else if (auto const* i64 =
                       opentelemetry::nostd::get_if<std::int64_t>(&value)) {
          result.ints.emplace(k, *i64);
        } else {
          ADD_FAILURE() << "Unexpected attribute type for key: " << k;
        }
        return true;
      });
  return result;
}

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
MakeProvider(opentelemetry::nostd::shared_ptr<MockMeter> const& meter) {
  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              meter)));
  return opentelemetry::nostd::shared_ptr<
      opentelemetry::metrics::MeterProvider>(provider);
}

TEST(ComputeUrlTemplateTest, NormalizesJsonAndXmlPaths) {
  struct TestCase {
    char const* path;
    char const* host;
    char const* expected;
  } const cases[] = {
      {"", "storage.googleapis.com", "/"},
      {"/", "storage.googleapis.com", "/"},
      {"//", "storage.googleapis.com", "/"},
      {"/?prefix=foo", "storage.googleapis.com", "/"},
      // JSON API bucket & object operations (with and without leading '/')
      {"/storage/v1/b?project=my-proj", "storage.googleapis.com",
       "/storage/v1/b"},
      {"storage/v1/b/my-bucket", "storage.googleapis.com",
       "/storage/v1/b/{bucket}"},
      {"upload/storage/v1/b/my-bucket/o?uploadType=resumable",
       "storage.googleapis.com", "/upload/storage/v1/b/{bucket}/o"},
      {"https://storage.googleapis.com/upload/storage/v1/b/my-bucket/o"
       "?uploadType=resumable&upload_id=abc123",
       "", "/upload/storage/v1/b/{bucket}/o"},
      {"https://storage.googleapis.com", "", "/"},
      {"/storage/v1/b/my-bucket", "storage.googleapis.com",
       "/storage/v1/b/{bucket}"},
      {"/storage/v1/b/my-bucket/o?prefix=dir/", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/o"},
      {"/storage/v1/b/my-bucket/o#frag", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/o"},
      {"/storage/v1/b//o/secret-obj", "storage.googleapis.com",
       "/storage/v1/b/o/{object}"},
      {"/storage/v1/b/b/o/o", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/o/{object}"},
      {"/storage/v1/b/my-bucket/unlisted/raw-id", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/{segment}/{segment}"},
      {"/storage/v1/b/my-bucket/o/dir%2Ffile.txt?alt=media",
       "storage.googleapis.com", "/storage/v1/b/{bucket}/o/{object}"},
      {"/upload/storage/v1/b/my-bucket/o?uploadType=resumable",
       "storage.googleapis.com", "/upload/storage/v1/b/{bucket}/o"},
      {"/download/storage/v1/b/my-bucket/o/obj.bin?alt=media",
       "storage.googleapis.com", "/download/storage/v1/b/{bucket}/o/{object}"},
      {"/storage/v1/b/src-b/o/src-o/rewriteTo/b/dst-b/o/dst-o",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/o/{object}/rewriteTo/b/{bucket}/o/{object}"},
      {"/storage/v1/b/src-b/o/src-o/copyTo/b/dst-b/o/dst-o",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/o/{object}/copyTo/b/{bucket}/o/{object}"},
      {"/storage/v1/b/my-bucket/o/src-o/moveTo/o/dst-o",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/o/{object}/moveTo/o/{object}"},
      {"/storage/v1/b/my-bucket/o/obj/compose", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/o/{object}/compose"},
      {"/storage/v1/b/my-bucket/iam", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/iam"},
      {"/storage/v1/b/my-bucket/iam/testPermissions", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/iam/testPermissions"},
      {"/storage/v1/b/my-bucket/lockRetentionPolicy", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/lockRetentionPolicy"},
      {"/storage/v1/b/my-bucket/o/obj/restore", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/o/{object}/restore"},
      {"/storage/v1/b/my-bucket/folders/src/renameTo/folders/dst",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/folders/{folder}/renameTo/folders/{folder}"},
      {"/storage/v1/b/my-bucket/acl/allUsers", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/acl/{entity}"},
      {"/storage/v1/b/my-bucket/defaultObjectAcl/user-a@example.com",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/defaultObjectAcl/{entity}"},
      {"/storage/v1/b/my-bucket/notificationConfigs/42",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/notificationConfigs/{notification}"},
      {"/storage/v1/projects/my-proj/hmacKeys/GOOG1234",
       "storage.googleapis.com",
       "/storage/v1/projects/{project}/hmacKeys/{accessId}"},
      {"/storage/v1/projects/my-proj/serviceAccount", "storage.googleapis.com",
       "/storage/v1/projects/{project}/serviceAccount"},
      {"/storage/v1/b/my-bucket/folders/a%2Fb", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/folders/{folder}"},
      {"/storage/v1/b/my-bucket/managedFolders/a%2Fb", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/managedFolders/{folder}"},
      {"/storage/v1/b/my-bucket/anywhereCaches/cache-1",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/anywhereCaches/{anywhereCacheId}"},
      {"/storage/v1/b/my-bucket/anywhereCaches/cache-1/disable",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/anywhereCaches/{anywhereCacheId}/disable"},
      {"/storage/v1/b/my-bucket/anywhereCaches/cache-1/pause",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/anywhereCaches/{anywhereCacheId}/pause"},
      {"/storage/v1/b/my-bucket/anywhereCaches/cache-1/resume",
       "storage.googleapis.com",
       "/storage/v1/b/{bucket}/anywhereCaches/{anywhereCacheId}/resume"},
      {"/storage/v1/b/my-bucket/operations/op-123", "storage.googleapis.com",
       "/storage/v1/b/{bucket}/operations/{operation}"},
      // XML API path-style (with and without leading '/')
      {"/my-bucket", "storage.googleapis.com", "/{bucket}"},
      {"my-bucket/dir/file.txt", "storage.googleapis.com",
       "/{bucket}/{object}"},
      {"/my-bucket/", "storage.googleapis.com", "/{bucket}"},
      {"/my-bucket//", "storage.googleapis.com", "/{bucket}"},
      {"/my-bucket/http://example.com/obj", "storage.googleapis.com",
       "/{bucket}/{object}"},
      {"/my-bucket/dir/file.txt?generation=1", "storage.googleapis.com",
       "/{bucket}/{object}"},
      {"/my-bucket/dir/file.txt", ".storage.googleapis.com",
       "/{bucket}/{object}"},
      // XML API virtual-hosted style (case-insensitive)
      {"/dir/file.txt", "my-bucket.storage.googleapis.com", "/{object}"},
      {"/dir/file.txt", "my-bucket.STORAGE.GOOGLEAPIS.COM:443", "/{object}"},
      {"https://my-bucket.storage.googleapis.com/dir/file.txt", "",
       "/{object}"},
      {"https://my-bucket.storage.googleapis.com/dir/file.txt",
       "storage.googleapis.com", "/{bucket}/{object}"},
      {"/", "my-bucket.storage.googleapis.com", "/"},
  };
  for (TestCase const& c : cases) {
    EXPECT_EQ(ComputeUrlTemplate(c.path, c.host), c.expected)
        << "path=" << c.path << ", host=" << c.host;
  }
}

TEST(HttpAttemptTimingMetricsTest, RecordsHttpRequestDurationWithAttributes) {
  CapturedAttrs recorded;
  auto hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*hist, Record(DoubleEq(0.375), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        opentelemetry::context::ContextValue const val =
            ctx.GetValue("trace_marker");
        auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
        ASSERT_NE(marker, nullptr);
        EXPECT_EQ(*marker, 42);
        recorded = ExtractAttrs(kv);
      });

  CapturedAttrs no_response;
  EXPECT_CALL(*hist, Record(DoubleEq(0.1), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        opentelemetry::context::ContextValue const val =
            ctx.GetValue("trace_marker");
        auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
        ASSERT_NE(marker, nullptr);
        EXPECT_EQ(*marker, 42);
        no_response = ExtractAttrs(kv);
      });

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter, CreateDoubleHistogram(Eq("http.client.request.duration"),
                                            _, Eq("s")))
      .WillOnce(Return(ByMove(HistPtr(hist.release()))));

  auto provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) {
#endif
        EXPECT_EQ(scope, "gl-cpp");
        EXPECT_EQ(scope_version, google::cloud::version_string());
        return opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
            meter);
      });

  HttpAttemptTimingMetrics metrics(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          provider),
      "private.googleapis.com");

  opentelemetry::context::Context const ctx("trace_marker", std::int64_t{42});
  metrics.RecordHttpRequestDuration({"PUT", "/upload/storage/v1/b/{bucket}/o",
                                     503, "UNAVAILABLE", "cloudpath"},
                                    std::chrono::milliseconds(375), ctx);
  metrics.RecordHttpRequestDuration({"GET", "/storage/v1/b/{bucket}/o/{object}",
                                     0, "CONNECTION_ERROR", "cloudpath"},
                                    std::chrono::milliseconds(100), ctx);

  std::string const expected_version =
      std::to_string(google::cloud::version_major()) + "." +
      std::to_string(google::cloud::version_minor()) + "." +
      std::to_string(google::cloud::version_patch());

  EXPECT_THAT(
      recorded.strings,
      UnorderedElementsAre(
          Pair("gcp.client.version", expected_version),
          Pair("gcp.client.artifact", "google-cloud-cpp"),
          Pair("gcp.client.service", "storage"),
          Pair("server.address", "private.googleapis.com"),
          Pair("rpc.system.name", "http"), Pair("http.request.method", "PUT"),
          Pair("url.template", "/upload/storage/v1/b/{bucket}/o"),
          Pair("error.type", "UNAVAILABLE"),
          Pair("network.path", "cloudpath")));
  EXPECT_THAT(recorded.ints,
              UnorderedElementsAre(Pair("http.response.status_code", 503)));

  EXPECT_THAT(
      no_response.strings,
      UnorderedElementsAre(
          Pair("gcp.client.version", expected_version),
          Pair("gcp.client.artifact", "google-cloud-cpp"),
          Pair("gcp.client.service", "storage"),
          Pair("server.address", "private.googleapis.com"),
          Pair("rpc.system.name", "http"), Pair("http.request.method", "GET"),
          Pair("url.template", "/storage/v1/b/{bucket}/o/{object}"),
          Pair("error.type", "CONNECTION_ERROR"),
          Pair("network.path", "cloudpath")));
  EXPECT_THAT(no_response.ints,
              UnorderedElementsAre(Pair("http.response.status_code", 0)));
}

TEST(HttpAttemptTimingMetricsTest, ClampsNegativeAndRecordsZeroDurations) {
  auto hist = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(*hist, Record(DoubleEq(0.0), _, _)).Times(2);

  opentelemetry::nostd::shared_ptr<MockMeter> meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*meter,
              CreateDoubleHistogram(Eq("http.client.request.duration"), _, _))
      .WillOnce(Return(ByMove(HistPtr(hist.release()))));

  HttpAttemptTimingMetrics metrics(MakeProvider(meter),
                                   "storage.googleapis.com");
  opentelemetry::context::Context const ctx;
  metrics.RecordHttpRequestDuration(
      {"GET", "/storage/v1/b/{bucket}/o/{object}", 200, "OK", "cloudpath"},
      std::chrono::milliseconds(-5), ctx);
  metrics.RecordHttpRequestDuration(
      {"GET", "/storage/v1/b/{bucket}/o/{object}", 200, "OK", "cloudpath"},
      std::chrono::milliseconds(0), ctx);
}

TEST(HttpAttemptTimingMetricsTest,
     NullProviderNullMeterAndNullInstrumentAreNoOps) {
  opentelemetry::context::Context const ctx;
  HttpRequestDurationLabels const labels{
      "GET", "/storage/v1/b/{bucket}/o/{object}", 200, "OK", "cloudpath"};

  HttpAttemptTimingMetrics null_provider(nullptr, "storage.googleapis.com");
  null_provider.RecordHttpRequestDuration(labels, std::chrono::milliseconds(10),
                                          ctx);

  auto null_meter_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*null_meter_provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  HttpAttemptTimingMetrics null_meter(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>(
          null_meter_provider),
      "storage.googleapis.com");
  null_meter.RecordHttpRequestDuration(labels, std::chrono::milliseconds(10),
                                       ctx);

  opentelemetry::nostd::shared_ptr<MockMeter> empty_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*empty_meter, CreateDoubleHistogram)
      .WillOnce(Return(ByMove(HistPtr{})));
  HttpAttemptTimingMetrics null_instrument(MakeProvider(empty_meter),
                                           "storage.googleapis.com");
  null_instrument.RecordHttpRequestDuration(labels,
                                            std::chrono::milliseconds(10), ctx);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

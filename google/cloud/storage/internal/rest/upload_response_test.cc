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

#include "google/cloud/storage/client.h"
#include "google/cloud/storage/idempotency_policy.h"
#include "google/cloud/storage/internal/connection_impl.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/rest/stub.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/common_options.h"
#include "google/cloud/options.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/mock_http_payload.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/mock_rest_response.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include <gmock/gmock.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#ifndef _WIN32
#include "google/cloud/credentials.h"
#include "google/cloud/testing_util/loopback_http_server.h"
#include <array>
#include <functional>
#endif

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::rest_internal::HttpStatusCode;
using ::google::cloud::rest_internal::RestContext;
using ::google::cloud::rest_internal::RestRequest;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::MakeMockHttpPayloadSuccess;
using ::google::cloud::testing_util::MockHttpPayload;
using ::google::cloud::testing_util::MockRestClient;
using ::google::cloud::testing_util::MockRestResponse;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::An;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Matcher;
using ::testing::Not;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::UnorderedElementsAre;

Options TestOptions() {
  return Options{}
      .set<UserAgentProductsOption>({"p1/v1", "p2/v2"})
      .set<TargetApiVersionOption>("vTest");
}

RestContext TestContext() {
  return RestContext(TestOptions()).AddHeader("test-header", "test-value");
}

Matcher<RestContext&> ExpectedContext() {
  return AllOf(ResultOf(
                   "context includes UserAgentProductsOption",
                   [](RestContext& context) {
                     return context.options().get<UserAgentProductsOption>();
                   },
                   ElementsAre("p1/v1", "p2/v2")),
               ResultOf(
                   "context includes test-header",
                   [](RestContext& context) { return context.headers(); },
                   Contains(Pair("test-header", Contains("test-value")))));
}

Matcher<std::vector<absl::Span<char const>> const&> ExpectedPayload() {
  return An<std::vector<absl::Span<char const>> const&>();
}

struct UploadSessionUrlEnvScope {
  testing_util::ScopedEnvironment emulator_env{
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", std::nullopt};
  testing_util::ScopedEnvironment testbench_env{
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", std::nullopt};
};

Matcher<RestRequest const&> RequestHasPath(std::string const& expected_path) {
  return ResultOf(
      "request path", [](RestRequest const& r) { return r.path(); },
      Eq(expected_path));
}

constexpr std::string_view kUploadEndpoint = "https://storage.googleapis.com";
constexpr std::string_view kUploadSession =
    "https://storage.googleapis.com/upload/storage/v1/b/test-bucket/o"
    "?uploadType=resumable&upload_id=test-only-upload-id";

// The connection adds retry information to the HTTP status and metadata.
Matcher<Status const&> RejectedConnectionUploadResponse() {
  return AllOf(StatusIs(StatusCode::kFailedPrecondition,
                        HasSubstr("Received HTTP status code: 308")),
               ResultOf(
                   "error metadata",
                   [](Status const& s) { return s.error_info().metadata(); },
                   Contains(Pair("http_status_code", "308"))));
}

std::optional<std::uint64_t> CommittedSize(
    StatusOr<QueryResumableUploadResponse> const& response) {
  return response.ok() ? response->committed_size : std::nullopt;
}

Matcher<RestRequest const&> RequestHasContentRange(
    std::string const& expected) {
  return ResultOf(
      "request Content-Range", [](RestRequest const& r) { return r.headers(); },
      Contains(Pair("content-range", ElementsAre(expected))));
}

using Headers = std::multimap<std::string, std::string>;

std::unique_ptr<MockRestResponse> MakeResponseHeaders(HttpStatusCode code,
                                                      Headers const& headers) {
  auto response = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*response, StatusCode).WillRepeatedly(Return(code));
  EXPECT_CALL(*response, Headers).WillRepeatedly(Return(headers));
  return response;
}

std::unique_ptr<rest_internal::RestResponse> MakeUploadResponse(
    HttpStatusCode code, Headers const& headers, std::string const& body) {
  auto response = MakeResponseHeaders(code, headers);
  EXPECT_CALL(std::move(*response), ExtractPayload)
      .Times(::testing::AtMost(1))
      .WillRepeatedly([body] { return MakeMockHttpPayloadSuccess(body); });
  return response;
}

struct ExpectedReply {
  Matcher<Status const&> status;
  std::optional<std::uint64_t> committed_size;
  bool read_payload;
};

ExpectedReply Progress(std::optional<std::uint64_t> size) {
  return {IsOk(), size, true};
}

ExpectedReply InvalidRange() {
  return {StatusIs(StatusCode::kInternal,
                   ::testing::StartsWith("cannot parse Range header")),
          std::nullopt, false};
}

ExpectedReply RejectedUploadResponse(std::string const& message) {
  return {AllOf(StatusIs(StatusCode::kFailedPrecondition, message),
                ResultOf(
                    "error metadata",
                    [](Status const& s) { return s.error_info().metadata(); },
                    UnorderedElementsAre(Pair("http_status_code", "308")))),
          std::nullopt, false};
}

ExpectedReply RejectedUploadResponse() {
  return RejectedUploadResponse("Received HTTP status code: 308");
}

ExpectedReply OutsideChunk(std::uint64_t size) {
  return RejectedUploadResponse(
      absl::StrCat("Received HTTP status code: 308; committed size=", size,
                   ", offset=1000, payload size=100"));
}

// A read failure must not replace a rejection based on the headers alone.
std::unique_ptr<rest_internal::RestResponse> MakeProgressResponse(
    Headers const& headers, bool read_payload) {
  auto response =
      MakeResponseHeaders(HttpStatusCode::kResumeIncomplete, headers);
  if (read_payload) {
    EXPECT_CALL(std::move(*response), ExtractPayload).WillOnce([] {
      return MakeMockHttpPayloadSuccess(std::string{});
    });
    return response;
  }
  ON_CALL(std::move(*response), ExtractPayload).WillByDefault([] {
    auto payload = std::make_unique<MockHttpPayload>();
    EXPECT_CALL(*payload, Read).WillRepeatedly(Return(TransientError()));
    return payload;
  });
  EXPECT_CALL(std::move(*response), ExtractPayload).Times(0);
  return response;
}

struct UploadChunkResponseCase {
  std::string case_name;
  std::uint64_t offset;
  std::size_t payload_size;
  bool last_chunk;
  Headers headers;
  ExpectedReply expected;
};

class UploadChunkResponseTest
    : public ::testing::TestWithParam<UploadChunkResponseCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test Only a 308 consistent with the session and the bytes sent may be
/// read as progress. Location and empty finalization precede Range parsing.
TEST_P(UploadChunkResponseTest, ChecksReportedProgress) {
  UploadChunkResponseCase const& test = GetParam();
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).WillOnce([&] {
    return MakeProgressResponse(test.headers, test.expected.read_payload);
  });
  RestStub stub(Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)),
                mock, mock);
  RestContext context = TestContext();
  std::string const payload(test.payload_size, 'A');
  UploadChunkRequest const request =
      test.last_chunk
          ? UploadChunkRequest(std::string(kUploadSession), test.offset,
                               {{payload}}, CreateNullHashFunction(),
                               HashValues{})
          : UploadChunkRequest(std::string(kUploadSession), test.offset,
                               {{payload}}, CreateNullHashFunction());
  StatusOr<QueryResumableUploadResponse> response =
      stub.UploadChunk(context, TestOptions(), request);
  EXPECT_THAT(response.status(), test.expected.status);
  EXPECT_EQ(CommittedSize(response), test.expected.committed_size);
}

// A Range of bytes=0-N reports N + 1 committed bytes. The data requests send
// [1000, 1100), so only sizes 1001 through 1100 represent progress.
INSTANTIATE_TEST_SUITE_P(
    RestStubTest, UploadChunkResponseTest,
    ::testing::ValuesIn(std::vector<UploadChunkResponseCase>{
        {"NoRangeNoLocation", 1000, 100, false, {}, Progress(std::nullopt)},
        {"NoRangeWithLocation",
         1000,
         100,
         false,
         {{"location", std::string(kUploadSession)}},
         RejectedUploadResponse()},
        {"NoRangeWithEmptyLocation",
         1000,
         100,
         false,
         {{"location", ""}},
         RejectedUploadResponse()},
        {"DisallowedLocationWithMalformedRange",
         0,
         100,
         false,
         {{"location", "https://other.example/upload?marker=url-marker"},
          {"range", "bytes=0-not-a-number"}},
         RejectedUploadResponse()},
        {"RequestOffset",
         1000,
         100,
         false,
         {{"range", "bytes=0-999"}},
         OutsideChunk(1000)},
        {"RequestOffsetWithLocation",
         1000,
         100,
         false,
         {{"range", "bytes=0-999"}, {"location", std::string(kUploadSession)}},
         OutsideChunk(1000)},
        {"RequestOffsetOnLastChunk",
         1000,
         100,
         true,
         {{"range", "bytes=0-999"}},
         OutsideChunk(1000)},
        {"BeforeRequestOffset",
         1000,
         100,
         false,
         {{"range", "bytes=0-499"}},
         OutsideChunk(500)},
        {"OneByte",
         1000,
         100,
         false,
         {{"range", "bytes=0-1000"}},
         Progress(1001)},
        {"AllButOneByte",
         1000,
         100,
         false,
         {{"range", "bytes=0-1098"}},
         Progress(1099)},
        {"AllBytes",
         1000,
         100,
         false,
         {{"range", "bytes=0-1099"}},
         Progress(1100)},
        {"OnePastRequest",
         1000,
         100,
         false,
         {{"range", "bytes=0-1100"}},
         OutsideChunk(1101)},
        {"PastRequest",
         1000,
         100,
         false,
         {{"range", "bytes=0-1999"}},
         OutsideChunk(2000)},
        // strtoll clamps larger values to INT64_MAX before the parser converts
        // the inclusive last byte to a count.
        {"LargestSize",
         1000,
         100,
         false,
         {{"range", "bytes=0-9223372036854775806"}},
         OutsideChunk(9223372036854775807ULL)},
        {"RangeSignedMax",
         1000,
         100,
         false,
         {{"range", "bytes=0-9223372036854775807"}},
         OutsideChunk(9223372036854775808ULL)},
        {"RangeUnsignedMax",
         1000,
         100,
         false,
         {{"range", "bytes=0-18446744073709551615"}},
         OutsideChunk(9223372036854775808ULL)},
        {"RangeOversizedDecimal",
         1000,
         100,
         false,
         {{"range", "bytes=0-99999999999999999999999"}},
         OutsideChunk(9223372036854775808ULL)},
        {"LastChunkNoRange", 1000, 100, true, {}, RejectedUploadResponse()},
        {"LastChunkPartial",
         1000,
         100,
         true,
         {{"range", "bytes=0-1049"}},
         Progress(1050)},
        {"LastChunkAllBytes",
         1000,
         100,
         true,
         {{"range", "bytes=0-1099"}},
         Progress(1100)},
        {"LastChunkPastTotalSize",
         1000,
         100,
         true,
         {{"range", "bytes=0-1100"}},
         OutsideChunk(1101)},
        {"LastChunkRangeSignedMax",
         1000,
         100,
         true,
         {{"range", "bytes=0-9223372036854775807"}},
         OutsideChunk(9223372036854775808ULL)},
        {"FinalizeNoRange", 1000, 0, true, {}, RejectedUploadResponse()},
        {"FinalizeAllBytes",
         1000,
         0,
         true,
         {{"range", "bytes=0-999"}},
         RejectedUploadResponse()},
        {"FinalizeEmptyObject", 0, 0, true, {}, RejectedUploadResponse()},
        {"FinalizeInvalidRange",
         1000,
         0,
         true,
         {{"range", "bytes=0-abcd"}},
         RejectedUploadResponse()},
        {"RangeNotANumber",
         1000,
         100,
         false,
         {{"range", "bytes=0-abcd"}},
         InvalidRange()},
        {"RangeNegative",
         1000,
         100,
         false,
         {{"range", "bytes=0--7"}},
         InvalidRange()},
        {"RangeEmpty", 1000, 100, false, {{"range", ""}}, InvalidRange()},
        {"RangeWithoutUnits",
         1000,
         100,
         false,
         {{"range", "unknown"}},
         InvalidRange()},
        {"NoDataRequestOffset",
         1000,
         0,
         false,
         {{"range", "bytes=0-999"}},
         Progress(1000)},
        {"NoDataBeforeOffset",
         1000,
         0,
         false,
         {{"range", "bytes=0-998"}},
         RejectedUploadResponse(
             "Received HTTP status code: 308; committed size=999, offset=1000, "
             "payload size=0")},
        {"NoDataPastOffset",
         1000,
         0,
         false,
         {{"range", "bytes=0-1000"}},
         RejectedUploadResponse(
             "Received HTTP status code: 308; committed size=1001, "
             "offset=1000, payload size=0")},
    }),
    [](::testing::TestParamInfo<UploadChunkResponseCase> const& info) {
      return info.param.case_name;
    });

struct UploadStatusResponseCase {
  std::string case_name;
  Headers headers;
  ExpectedReply expected;
};

class UploadStatusResponseTest
    : public ::testing::TestWithParam<UploadStatusResponseCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test Status queries report progress without applying a chunk's bounds.
TEST_P(UploadStatusResponseTest, ReportsCommittedSize) {
  UploadStatusResponseCase const& test = GetParam();
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).WillOnce([&] {
    return MakeProgressResponse(test.headers, test.expected.read_payload);
  });
  RestStub stub(Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)),
                mock, mock);
  RestContext context = TestContext();
  StatusOr<QueryResumableUploadResponse> response = stub.QueryResumableUpload(
      context, TestOptions(),
      QueryResumableUploadRequest(std::string(kUploadSession)));
  EXPECT_THAT(response.status(), test.expected.status);
  EXPECT_EQ(CommittedSize(response), test.expected.committed_size);
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, UploadStatusResponseTest,
    ::testing::ValuesIn(std::vector<UploadStatusResponseCase>{
        {"NoRange", {}, Progress(std::nullopt)},
        {"Range", {{"range", "bytes=0-99"}}, Progress(100)},
        {"NoRangeWithLocation",
         {{"location", std::string(kUploadSession)}},
         Progress(std::nullopt)},
        {"DisallowedLocationOnStatusQuery",
         {{"location", "https://other.example/upload?marker=url-marker"}},
         RejectedUploadResponse()},
        {"RangeNotANumber", {{"range", "bytes=0-abcd"}}, InvalidRange()},
    }),
    [](::testing::TestParamInfo<UploadStatusResponseCase> const& info) {
      return info.param.case_name;
    });

struct DrainCase {
  std::string name;
  bool status_query;
  bool last_chunk;
  Headers headers;
  bool fail_read;
};

class UploadResponseAcceptedDrainsPayloadTest
    : public ::testing::TestWithParam<DrainCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test An accepted 308 drains through short reads until EOF or the first
/// read failure. Final and non-final data chunks can report the exact end.
TEST_P(UploadResponseAcceptedDrainsPayloadTest, ReadsUntilEofOrError) {
  DrainCase const& test = GetParam();
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce([&]() -> std::unique_ptr<rest_internal::RestResponse> {
        auto response = MakeResponseHeaders(HttpStatusCode::kResumeIncomplete,
                                            test.headers);
        EXPECT_CALL(std::move(*response), ExtractPayload).WillOnce([&] {
          auto body = std::make_unique<MockHttpPayload>();
          // Short reads need not fill the scratch buffer. Bound every request
          // to a small stack allocation, not the size of the response.
          auto read_byte = [](absl::Span<char> buffer) {
            EXPECT_THAT(buffer.size(), ::testing::Le(4096U));
            if (buffer.empty()) return std::size_t{0};
            buffer[0] = 'a';
            return std::size_t{1};
          };
          StatusOr<std::size_t> const end =
              test.fail_read ? StatusOr<std::size_t>(TransientError())
                             : StatusOr<std::size_t>(0);
          EXPECT_CALL(*body, Read)
              .WillOnce(read_byte)
              .WillOnce(read_byte)
              .WillOnce(Return(end));
          return body;
        });
        return response;
      });
  RestStub stub(Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)),
                mock, mock);
  RestContext context = TestContext();
  std::string const payload(100, 'A');
  UploadChunkRequest const request =
      test.last_chunk
          ? UploadChunkRequest(std::string(kUploadSession), 1000, {{payload}},
                               CreateNullHashFunction(), HashValues{})
          : UploadChunkRequest(std::string(kUploadSession), 1000, {{payload}},
                               CreateNullHashFunction());
  StatusOr<QueryResumableUploadResponse> response =
      test.status_query
          ? stub.QueryResumableUpload(
                context, TestOptions(),
                QueryResumableUploadRequest(std::string(kUploadSession)))
          : stub.UploadChunk(context, TestOptions(), request);
  if (test.fail_read) {
    EXPECT_THAT(response,
                StatusIs(TransientError().code(), TransientError().message()));
    return;
  }
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(response->committed_size, 1100);
}

INSTANTIATE_TEST_SUITE_P(
    RestStubUploadTest, UploadResponseAcceptedDrainsPayloadTest,
    ::testing::ValuesIn(std::vector<DrainCase>{
        {"ChunkAdvancingRange",
         false,
         false,
         {{"range", "bytes=0-1049"}},
         true},
        {"ChunkMissingRange", false, false, {}, true},
        {"StatusQuery", true, false, {{"range", "bytes=0-1049"}}, true},
        {"ChunkExactEnd", false, false, {{"range", "bytes=0-1099"}}, true},
        {"LastChunkExactEnd", false, true, {{"range", "bytes=0-1099"}}, true},
        {"MultipleReads", false, false, {{"range", "bytes=0-1099"}}, false},
    }),
    [](::testing::TestParamInfo<DrainCase> const& info) {
      return info.param.name;
    });

Options UploadTestPolicies(int maximum_failures) {
  using ms = std::chrono::milliseconds;
  return Options{}
      .set<RetryPolicyOption>(
          LimitedErrorCountRetryPolicy(maximum_failures).clone())
      .set<BackoffPolicyOption>(
          ExponentialBackoffPolicy(ms(1), ms(2), 2).clone())
      .set<IdempotencyPolicyOption>(AlwaysRetryIdempotencyPolicy{}.clone());
}

std::shared_ptr<StorageConnectionImpl> MakeUploadConnection(
    std::shared_ptr<MockRestClient> const& mock, int maximum_failures) {
  Options const options = DefaultOptions(
      UploadTestPolicies(maximum_failures)
          .set<RestEndpointOption>(std::string(kUploadEndpoint)));
  return StorageConnectionImpl::Create(
      std::make_unique<RestStub>(options, mock, mock), options);
}

class EmptyUploadResponseTest
    : public ::testing::TestWithParam<HttpStatusCode> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test An empty success response can confirm the current offset. The stub
/// reports that size, but the connection needs a retry to resend the chunk.
TEST_P(EmptyUploadResponseTest, RequestOffsetWithNoRetries) {
  auto mock = std::make_shared<MockRestClient>();
  // A second connection attempt must fail promptly even if it skips backoff.
  ON_CALL(*mock, Put).WillByDefault([] { return PermanentError(); });
  auto reply = [&] {
    return MakeUploadResponse(GetParam(), {{"range", "bytes=0-999"}}, {});
  };
  std::string const payload(100, 'A');
  UploadChunkRequest const request(std::string(kUploadSession), 1000,
                                   {{payload}}, CreateNullHashFunction());
  RestStub stub(Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)),
                mock, mock);
  RestContext context = TestContext();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).WillOnce(reply);
  StatusOr<QueryResumableUploadResponse> parsed =
      stub.UploadChunk(context, TestOptions(), request);
  ASSERT_THAT(parsed, IsOk());
  EXPECT_EQ(parsed->committed_size, 1000);
  EXPECT_FALSE(parsed->payload.has_value());

  EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 1000-1099/*"), _))
      .WillOnce(reply);
  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 0);
  google::cloud::internal::OptionsSpan const span(connection->options());
  EXPECT_THAT(connection->UploadChunk(request),
              StatusIs(StatusCode::kDeadlineExceeded,
                       HasSubstr("no forward progress")));
}

/// @test A Range that reaches the end of a non-final chunk needs no retry.
TEST_P(EmptyUploadResponseTest, AdvancesWithNoRetries) {
  auto mock = std::make_shared<MockRestClient>();
  ON_CALL(*mock, Put).WillByDefault([] { return PermanentError(); });
  EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 1000-1099/*"), _))
      .WillOnce([&] {
        return MakeUploadResponse(GetParam(), {{"range", "bytes=0-1099"}}, {});
      });
  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 0);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> result = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), 1000, {{payload}},
                         CreateNullHashFunction()));
  ASSERT_THAT(result, IsOk());
  EXPECT_EQ(result->committed_size, 1100);
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, EmptyUploadResponseTest,
    ::testing::Values(HttpStatusCode::kOk, HttpStatusCode::kCreated),
    [](::testing::TestParamInfo<HttpStatusCode> const& info) {
      return std::to_string(info.param);
    });

struct StatusQueryCase {
  std::string name;
  std::uint64_t offset;
  Headers headers;
  std::string body;
  std::optional<std::uint64_t> completed_size;
};

class MissingUploadRangeTest
    : public ::testing::TestWithParam<
          std::tuple<HttpStatusCode, StatusQueryCase>> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test A missing Range allows one query on the original session without a
/// retry. Metadata or progress completes the request; no progress stops it.
TEST_P(MissingUploadRangeTest, QueryWithNoRetries) {
  HttpStatusCode const code = std::get<0>(GetParam());
  StatusQueryCase const& query = std::get<1>(GetParam());
  std::string const range =
      absl::StrCat("bytes ", query.offset, "-", query.offset + 99, "/*");
  auto mock = std::make_shared<MockRestClient>();
  ON_CALL(*mock, Put).WillByDefault([] { return PermanentError(); });
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Put(_,
                           AllOf(RequestHasPath(std::string(kUploadSession)),
                                 RequestHasContentRange(range)),
                           _))
        .WillOnce([&] { return MakeUploadResponse(code, {}, {}); });
    EXPECT_CALL(*mock, Put(_,
                           AllOf(RequestHasPath(std::string(kUploadSession)),
                                 RequestHasContentRange("bytes */*")),
                           _))
        .WillOnce([&] {
          HttpStatusCode const query_code =
              query.body.empty() ? HttpStatusCode::kResumeIncomplete
                                 : HttpStatusCode::kOk;
          return MakeUploadResponse(query_code, query.headers, query.body);
        });
  }
  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 0);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> result = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), query.offset, {{payload}},
                         CreateNullHashFunction()));
  if (!query.body.empty()) {
    ASSERT_THAT(result, IsOk());
    ASSERT_TRUE(result->payload.has_value());
    EXPECT_EQ(result->payload->name(), "test-object");
    return;
  }
  if (query.completed_size.has_value()) {
    ASSERT_THAT(result, IsOk());
    EXPECT_EQ(result->committed_size, query.completed_size);
    return;
  }
  EXPECT_THAT(result, StatusIs(StatusCode::kDeadlineExceeded,
                               HasSubstr("performed 1 such queries")));
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, MissingUploadRangeTest,
    ::testing::Combine(
        ::testing::Values(HttpStatusCode::kOk, HttpStatusCode::kCreated,
                          HttpStatusCode::kResumeIncomplete),
        ::testing::Values(
            StatusQueryCase{"Metadata",
                            0,
                            {},
                            R"js({"name": "test-object"})js",
                            std::nullopt},
            StatusQueryCase{"Progress", 0, {{"range", "bytes=0-99"}}, {}, 100},
            StatusQueryCase{"NoRange", 0, {}, {}, std::nullopt},
            StatusQueryCase{"RequestOffset",
                            1000,
                            {{"range", "bytes=0-999"}},
                            {},
                            std::nullopt})),
    [](::testing::TestParamInfo<
        std::tuple<HttpStatusCode, StatusQueryCase>> const& info) {
      return std::get<1>(info.param).name +
             std::to_string(std::get<0>(info.param));
    });

/// @test A Location in an HTTP 308 does not change where the upload continues.
TEST(RestStubUploadTest, UploadContinuesOnSessionUrl) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Put(_,
                           AllOf(RequestHasPath(std::string(kUploadSession)),
                                 RequestHasContentRange("bytes 0-99/*")),
                           _))
        .WillOnce([] {
          return MakeUploadResponse(
              HttpStatusCode::kResumeIncomplete,
              {{"location", "https://storage.googleapis.com/upload/other"},
               {"range", "bytes=0-99"}},
              std::string{});
        });
    EXPECT_CALL(*mock, Put(_,
                           AllOf(RequestHasPath(std::string(kUploadSession)),
                                 RequestHasContentRange("bytes 100-199/200")),
                           _))
        .WillOnce([] {
          return MakeUploadResponse(HttpStatusCode::kOk, {},
                                    R"js({"name": "test-object"})js");
        });
  }

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 2);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> first = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), 0, {{payload}},
                         CreateNullHashFunction()));
  ASSERT_THAT(first, IsOk());
  EXPECT_EQ(CommittedSize(first), 100);
  StatusOr<QueryResumableUploadResponse> last = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), 100, {{payload}},
                         CreateNullHashFunction(), HashValues{}));
  ASSERT_THAT(last, IsOk());
  ASSERT_TRUE(last->payload.has_value());
  EXPECT_EQ(last->payload->name(), "test-object");
}

/// @test After a chunk reply with no Range, the upload queries the status once
/// and sends only the bytes that are not yet committed.
TEST(RestStubUploadTest, UploadResumesFromStatus) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 0-99/*"), _))
        .WillOnce([] {
          return MakeUploadResponse(HttpStatusCode::kResumeIncomplete, {},
                                    std::string{});
        });
    EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes */*"), _))
        .WillOnce([] {
          return MakeUploadResponse(HttpStatusCode::kResumeIncomplete,
                                    {{"range", "bytes=0-49"}}, std::string{});
        });
    EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 50-99/*"), _))
        .WillOnce([] {
          return MakeUploadResponse(HttpStatusCode::kResumeIncomplete,
                                    {{"range", "bytes=0-99"}}, std::string{});
        });
  }

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 2);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> response = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), 0, {{payload}},
                         CreateNullHashFunction()));
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(CommittedSize(response), 100);
}

/// @test When every byte is committed and the request that finalizes the
/// upload still receives an HTTP 308, the upload ends with that error.
TEST(RestStubUploadTest, FinalizeStopsOnResumeIncomplete) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 0-99/100"), _))
        .WillOnce([] {
          return MakeUploadResponse(HttpStatusCode::kResumeIncomplete,
                                    {{"range", "bytes=0-99"}}, std::string{});
        });
    EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes */100"), _))
        .WillOnce([] {
          return MakeUploadResponse(HttpStatusCode::kResumeIncomplete, {},
                                    std::string{});
        });
  }

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 2);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> response = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), 0, {{payload}},
                         CreateNullHashFunction(), HashValues{}));
  EXPECT_THAT(response, StatusIs(StatusCode::kFailedPrecondition,
                                 HasSubstr("Received HTTP status code: 308")));
  EXPECT_THAT(response.status().error_info().metadata(),
              Contains(Pair("http_status_code", "308")));
}

/// @test A standalone status query returning HTTP 200 with object metadata
/// completes the upload with that metadata.
TEST(RestStubUploadTest, StatusQueryCompletesWithMetadata) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).WillOnce([] {
    return MakeUploadResponse(HttpStatusCode::kOk, {},
                              R"js({"name": "test-object"})js");
  });
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)), mock,
      mock);
  RestContext context = TestContext();
  StatusOr<QueryResumableUploadResponse> response =
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(std::string(kUploadSession)));
  ASSERT_THAT(response, IsOk());
  ASSERT_TRUE(response->payload.has_value());
  EXPECT_EQ(response->payload->name(), "test-object");
}

struct PartialProgressStopCase {
  std::string case_name;
  std::string second_range;
};

class PartialProgressStopTest
    : public ::testing::TestWithParam<PartialProgressStopCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test After partial progress within a chunk, a follow-up HTTP 308 that does
/// not move past the new offset fails immediately without a status query.
TEST_P(PartialProgressStopTest, NonAdvancingRangeAfterPartialProgressFails) {
  auto mock = std::make_shared<MockRestClient>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 0-99/*"), _))
        .WillOnce([] {
          return MakeUploadResponse(HttpStatusCode::kResumeIncomplete,
                                    {{"range", "bytes=0-49"}}, std::string{});
        });
    EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 50-99/*"), _))
        .WillOnce([&] {
          return MakeUploadResponse(HttpStatusCode::kResumeIncomplete,
                                    {{"range", GetParam().second_range}},
                                    std::string{});
        });
  }

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 2);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> response = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), 0, {{payload}},
                         CreateNullHashFunction()));
  EXPECT_THAT(response.status(), RejectedConnectionUploadResponse());
}

INSTANTIATE_TEST_SUITE_P(
    RestStubUploadTest, PartialProgressStopTest,
    ::testing::Values(PartialProgressStopCase{"UnchangedOffset", "bytes=0-49"},
                      PartialProgressStopCase{"InChunkRollback", "bytes=0-24"}),
    [](::testing::TestParamInfo<PartialProgressStopCase> const& info) {
      return info.param.case_name;
    });

/// @test An HTTP 308 with a Range beyond the uploaded bytes fails in the
/// REST stub without retrying.
TEST(RestStubUploadTest, LargeRangeRejectedByRestStub) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 0-99/*"), _))
      .WillOnce([] {
        return MakeUploadResponse(HttpStatusCode::kResumeIncomplete,
                                  {{"range", "bytes=0-9223372036854775807"}},
                                  std::string{});
      });

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 2);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> response = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), 0, {{payload}},
                         CreateNullHashFunction()));
  EXPECT_THAT(response.status(), RejectedConnectionUploadResponse());
  EXPECT_THAT(response.status().message(), HasSubstr("9223372036854775808"));
  EXPECT_THAT(response.status().message(),
              Not(HasSubstr("test-only-upload-id")));
}

/// @test Writing through ObjectWriteStream propagates a rejected HTTP 308 from
/// the upload without sending a status query.
TEST(RestStubUploadTest, WriteObjectStreamPropagatesRejectedUploadResponse) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Post(_, _, ExpectedPayload())).WillOnce([] {
      return MakeUploadResponse(HttpStatusCode::kOk,
                                {{"location", std::string(kUploadSession)}},
                                std::string{});
    });
    EXPECT_CALL(*mock, Put(_, RequestHasPath(std::string(kUploadSession)), _))
        .WillOnce([] {
          return MakeUploadResponse(
              HttpStatusCode::kResumeIncomplete,
              {{"location", "https://other.example/upload"},
               {"range", "bytes=0-11"}},
              std::string{});
        });
  }

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 2);
  Client client = ClientImplDetails::CreateClient(connection);
  google::cloud::internal::OptionsSpan const span(connection->options());
  ObjectWriteStream stream = client.WriteObject("test-bucket", "test-object");
  stream << "test-payload";
  stream.Close();
  EXPECT_THAT(stream.last_status(), RejectedConnectionUploadResponse());
}

/// @test A multi-chunk ObjectWriteStream continues on the session URL returned
/// at creation even when an intermediate HTTP 308 carries another path on the
/// same endpoint, and closes with object metadata.
TEST(RestStubUploadTest, WriteObjectStreamContinuesOnSessionUrl) {
  UploadSessionUrlEnvScope env_scope;
  std::size_t const quantum = UploadChunkRequest::kChunkSizeQuantum;
  std::string const first_chunk(quantum, 'A');
  std::string const final_chunk = "final-tail";
  std::string const first_range = absl::StrCat("bytes 0-", quantum - 1, "/*");
  std::string const final_range =
      absl::StrCat("bytes ", quantum, "-", quantum + final_chunk.size() - 1,
                   "/", quantum + final_chunk.size());

  auto mock = std::make_shared<MockRestClient>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Post(_, _, ExpectedPayload())).WillOnce([] {
      return MakeUploadResponse(HttpStatusCode::kOk,
                                {{"location", std::string(kUploadSession)}},
                                std::string{});
    });
    EXPECT_CALL(*mock, Put(_,
                           AllOf(RequestHasPath(std::string(kUploadSession)),
                                 RequestHasContentRange(first_range)),
                           _))
        .WillOnce([&] {
          return MakeUploadResponse(
              HttpStatusCode::kResumeIncomplete,
              {{"location", "https://storage.googleapis.com/upload/other"},
               {"range", absl::StrCat("bytes=0-", quantum - 1)}},
              std::string{});
        });
    EXPECT_CALL(*mock, Put(_,
                           AllOf(RequestHasPath(std::string(kUploadSession)),
                                 RequestHasContentRange(final_range)),
                           _))
        .WillOnce([] {
          return MakeUploadResponse(HttpStatusCode::kOk, {},
                                    R"js({"name": "test-object"})js");
        });
  }

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock, 2);
  Client client = ClientImplDetails::CreateClient(connection);
  google::cloud::internal::OptionsSpan const span(connection->options());
  ObjectWriteStream stream = client.WriteObject("test-bucket", "test-object");
  stream << first_chunk << std::flush << final_chunk;
  stream.Close();
  ASSERT_THAT(stream.last_status(), IsOk());
  ASSERT_THAT(stream.metadata(), IsOk());
  EXPECT_EQ(stream.metadata()->name(), "test-object");
}

#ifndef _WIN32
using ::google::cloud::testing_util::LoopbackHttpServer;

// Keeps process settings from routing test requests away from the loopback
// servers. Create it before any server: the environment must not change while
// a server thread runs.
struct LoopbackEnvScope {
  UploadSessionUrlEnvScope endpoints;
  testing_util::ScopedEnvironment universe_domain{
      "GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt};
  testing_util::ScopedEnvironment http_proxy{"http_proxy", std::nullopt};
  testing_util::ScopedEnvironment http_proxy_upper{"HTTP_PROXY", std::nullopt};
  testing_util::ScopedEnvironment all_proxy{"all_proxy", std::nullopt};
  testing_util::ScopedEnvironment all_proxy_upper{"ALL_PROXY", std::nullopt};
};

// Stops after `maximum_failures` transient failures, like the count-based
// policy. It also stops at a deadline, so a test whose requests never end
// fails instead of hanging.
class CountWithDeadlineRetryPolicy : public RetryPolicy {
 public:
  CountWithDeadlineRetryPolicy(int maximum_failures,
                               std::chrono::steady_clock::time_point deadline)
      : maximum_failures_(maximum_failures), deadline_(deadline) {}

  std::unique_ptr<RetryPolicy> clone() const override {
    return std::make_unique<CountWithDeadlineRetryPolicy>(maximum_failures_,
                                                          deadline_);
  }
  bool OnFailure(Status const& status) override {
    if (IsPermanentFailure(status)) return false;
    ++failure_count_;
    return !IsExhausted();
  }
  bool IsExhausted() const override {
    return failure_count_ > maximum_failures_ ||
           std::chrono::steady_clock::now() >= deadline_;
  }
  bool IsPermanentFailure(Status const& status) const override {
    return StatusTraits::IsPermanentFailure(status);
  }

 private:
  int failure_count_ = 0;
  int maximum_failures_;
  std::chrono::steady_clock::time_point deadline_;
};

std::shared_ptr<StorageConnectionImpl> MakeLoopbackConnection(
    std::string const& endpoint, int maximum_failures) {
  using ms = std::chrono::milliseconds;
  Options options = DefaultOptionsWithCredentials(
      Options{}
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<RestEndpointOption>(endpoint)
          .set<RetryPolicyOption>(
              CountWithDeadlineRetryPolicy(
                  maximum_failures,
                  std::chrono::steady_clock::now() + std::chrono::seconds(10))
                  .clone())
          .set<BackoffPolicyOption>(
              ExponentialBackoffPolicy(ms(1), ms(2), 2).clone())
          .set<IdempotencyPolicyOption>(
              AlwaysRetryIdempotencyPolicy{}.clone()));
  return StorageConnectionImpl::Create(std::make_unique<RestStub>(options),
                                       options);
}

struct RedirectOperation {
  std::string name;
  // Extra headers for the redirect, each ending in CRLF.
  std::string response_headers;
  std::function<Status(StorageConnectionImpl&, std::string const& endpoint)>
      call;
};

std::vector<RedirectOperation> RedirectOperations() {
  auto read = [](StorageConnectionImpl& connection, std::string const&) {
    StatusOr<std::unique_ptr<ObjectReadSource>> source = connection.ReadObject(
        ReadObjectRangeRequest("test-bucket", "test-object"));
    if (!source) return source.status();
    std::array<char, 16> buffer;
    return (*source)->Read(buffer.data(), buffer.size()).status();
  };
  auto insert_simple = [](StorageConnectionImpl& connection,
                          std::string const&) {
    // Without checksums the object is sent as a simple upload.
    google::cloud::internal::OptionsSpan const span(
        connection.options().set<UploadChecksumValidationOption>(
            ChecksumAlgorithm::kNone));
    return connection
        .InsertObjectMedia(
            InsertObjectMediaRequest("test-bucket", "test-object", "contents"))
        .status();
  };
  auto insert_multipart = [](StorageConnectionImpl& connection,
                             std::string const&) {
    return connection
        .InsertObjectMedia(
            InsertObjectMediaRequest("test-bucket", "test-object", "contents"))
        .status();
  };
  auto start = [](StorageConnectionImpl& connection, std::string const&) {
    return connection
        .CreateResumableUpload(
            ResumableUploadRequest("test-bucket", "test-object"))
        .status();
  };
  auto chunk = [](StorageConnectionImpl& connection,
                  std::string const& endpoint) {
    std::string const payload(16, 'A');
    return connection
        .UploadChunk(
            UploadChunkRequest(endpoint + "/upload/test-only-upload-id", 0,
                               {{payload}}, CreateNullHashFunction()))
        .status();
  };
  auto query = [](StorageConnectionImpl& connection,
                  std::string const& endpoint) {
    return connection
        .QueryResumableUpload(QueryResumableUploadRequest(
            endpoint + "/upload/test-only-upload-id"))
        .status();
  };
  // `bytes=0-15` reports every byte of the 16-byte chunk as committed.
  return {
      {"Read", "", read},
      {"InsertSimple", "", insert_simple},
      {"InsertMultipart", "", insert_multipart},
      {"StartUpload", "", start},
      {"Chunk", "", chunk},
      {"ChunkWithRange", "Range: bytes=0-15\r\n", chunk},
      {"Status", "", query},
      {"StatusWithRange", "Range: bytes=0-15\r\n", query},
  };
}

class StorageRedirectResponseTest
    : public ::testing::TestWithParam<std::tuple<int, RedirectOperation>> {
 private:
  LoopbackEnvScope env_scope_;
};

/// @test A redirect from the configured endpoint ends the operation with a
/// permanent error after one request, and no request goes to its Location.
TEST_P(StorageRedirectResponseTest, EndsOperationWithoutFollowing) {
  int const http_code = std::get<0>(GetParam());
  RedirectOperation const& operation = std::get<1>(GetParam());
  // A request that reaches this server succeeds.
  LoopbackHttpServer target(
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: 2\r\n"
      "Connection: close\r\n\r\n"
      "{}");
  ASSERT_TRUE(target.is_valid());
  LoopbackHttpServer origin(absl::StrCat(
      "HTTP/1.1 ", http_code, " Redirect\r\n", "Location: ", target.endpoint(),
      "/redirected?marker=test-only-target\r\n", operation.response_headers,
      "Content-Length: 0\r\n"
      "Connection: close\r\n\r\n"));
  ASSERT_TRUE(origin.is_valid());

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeLoopbackConnection(origin.endpoint(), 2);
  google::cloud::internal::OptionsSpan const span(connection->options());
  Status const status = operation.call(*connection, origin.endpoint());
  EXPECT_THAT(status, Not(IsOk()));
  EXPECT_TRUE(StatusTraits::IsPermanentFailure(status)) << status;
  EXPECT_THAT(status.error_info().metadata(),
              Contains(Pair("http_status_code", std::to_string(http_code))));
  EXPECT_THAT(status.message(), Not(HasSubstr("test-only-target")));
  EXPECT_THAT(status.message(), Not(HasSubstr(target.endpoint())));
  EXPECT_EQ(origin.connection_count(), 1);
  EXPECT_EQ(target.connection_count(), 0);
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, StorageRedirectResponseTest,
    ::testing::Combine(::testing::Values(301, 302, 303, 307, 308),
                       ::testing::ValuesIn(RedirectOperations())),
    [](::testing::TestParamInfo<std::tuple<int, RedirectOperation>> const&
           info) {
      return std::get<1>(info.param).name +
             std::to_string(std::get<0>(info.param));
    });

class LoopbackUploadRetryTest : public ::testing::TestWithParam<int> {
 private:
  LoopbackEnvScope env_scope_;
};

/// @test Against an endpoint that never reports committed bytes, each attempt
/// sends one chunk and one status query, and the retry policy ends the upload.
TEST_P(LoopbackUploadRetryTest, UploadWithoutProgressUsesRetryBudget) {
  int const maximum_failures = GetParam();
  LoopbackHttpServer server(
      "HTTP/1.1 308 Resume Incomplete\r\n"
      "Content-Length: 0\r\n"
      "Connection: close\r\n\r\n");
  ASSERT_TRUE(server.is_valid());

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeLoopbackConnection(server.endpoint(), maximum_failures);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(16, 'A');
  StatusOr<QueryResumableUploadResponse> response = connection->UploadChunk(
      UploadChunkRequest(server.endpoint() + "/upload/test-only-upload-id", 0,
                         {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response, StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_EQ(server.connection_count(), 2 * (maximum_failures + 1));
}

INSTANTIATE_TEST_SUITE_P(RestStubTest, LoopbackUploadRetryTest,
                         ::testing::Values(0, 2));

/// @test A relative Location does not change the progress reported by Range.
TEST(LoopbackUploadTest, ProgressWithRelativeLocation) {
  LoopbackEnvScope env_scope;
  LoopbackHttpServer server(
      "HTTP/1.1 308 Resume Incomplete\r\n"
      "Location: /upload/test-only-upload-id\r\n"
      "Range: bytes=0-15\r\n"
      "Content-Length: 0\r\n"
      "Connection: close\r\n\r\n");
  ASSERT_TRUE(server.is_valid());

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeLoopbackConnection(server.endpoint(), 2);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(16, 'A');
  StatusOr<QueryResumableUploadResponse> response = connection->UploadChunk(
      UploadChunkRequest(server.endpoint() + "/upload/test-only-upload-id", 0,
                         {{payload}}, CreateNullHashFunction()));
  ASSERT_THAT(response, IsOk());
  EXPECT_EQ(CommittedSize(response), 16);
  EXPECT_EQ(server.connection_count(), 1);
}

/// @test Session creation rejects a Location outside the configured endpoint
/// without sending any upload request to it.
TEST(LoopbackUploadTest, StartUploadDisallowedLocationDoesNotContactTarget) {
  LoopbackEnvScope env_scope;
  LoopbackHttpServer target(
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: 2\r\n"
      "Connection: close\r\n\r\n"
      "{}");
  ASSERT_TRUE(target.is_valid());
  LoopbackHttpServer origin(
      absl::StrCat("HTTP/1.1 200 OK\r\n"
                   "Location: ",
                   target.endpoint(),
                   "/upload/session?marker=test-only-target\r\n"
                   "Content-Length: 0\r\n"
                   "Connection: close\r\n\r\n"));
  ASSERT_TRUE(origin.is_valid());

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeLoopbackConnection(origin.endpoint(), 2);
  Client client = ClientImplDetails::CreateClient(connection);
  google::cloud::internal::OptionsSpan const span(connection->options());
  ObjectWriteStream stream = client.WriteObject("test-bucket", "test-object");
  stream << "payload";
  stream.Close();
  EXPECT_THAT(stream.last_status(), StatusIs(StatusCode::kUnknown));
  EXPECT_THAT(stream.last_status().message(),
              Not(HasSubstr("test-only-target")));
  EXPECT_EQ(origin.connection_count(), 1);
  EXPECT_EQ(target.connection_count(), 0);
}

/// @test Session creation fails when HTTP 200 omits Location and succeeds when
/// Location is a relative path.
TEST(LoopbackUploadTest, StartUploadMissingAndRelativeLocation) {
  LoopbackEnvScope env_scope;
  LoopbackHttpServer missing_location(
      "HTTP/1.1 200 OK\r\n"
      "Content-Length: 0\r\n"
      "Connection: close\r\n\r\n");
  ASSERT_TRUE(missing_location.is_valid());

  std::shared_ptr<StorageConnectionImpl> missing_connection =
      MakeLoopbackConnection(missing_location.endpoint(), 0);
  google::cloud::internal::OptionsSpan const missing_span(
      missing_connection->options());
  StatusOr<CreateResumableUploadResponse> missing =
      missing_connection->CreateResumableUpload(
          ResumableUploadRequest("test-bucket", "test-object"));
  EXPECT_THAT(missing, StatusIs(StatusCode::kInternal,
                                HasSubstr("Missing location header")));
  EXPECT_EQ(missing_location.connection_count(), 1);

  LoopbackHttpServer matching_location(
      "HTTP/1.1 200 OK\r\n"
      "Location: /upload/test-only-session\r\n"
      "Content-Length: 0\r\n"
      "Connection: close\r\n\r\n");
  ASSERT_TRUE(matching_location.is_valid());

  std::shared_ptr<StorageConnectionImpl> matching_connection =
      MakeLoopbackConnection(matching_location.endpoint(), 0);
  google::cloud::internal::OptionsSpan const matching_span(
      matching_connection->options());
  StatusOr<CreateResumableUploadResponse> ok =
      matching_connection->CreateResumableUpload(
          ResumableUploadRequest("test-bucket", "test-object"));
  ASSERT_THAT(ok, IsOk());
  EXPECT_EQ(ok->upload_id, "/upload/test-only-session");
  EXPECT_EQ(matching_location.connection_count(), 1);
}

/// @test A rejected HTTP 308 does not include its Location or response body in
/// the returned error.
TEST(LoopbackUploadTest, Disallowed308DoesNotEchoBodyOrLocation) {
  LoopbackEnvScope env_scope;
  LoopbackHttpServer target(
      "HTTP/1.1 200 OK\r\n"
      "Content-Length: 2\r\n"
      "Connection: close\r\n\r\n"
      "{}");
  ASSERT_TRUE(target.is_valid());
  std::string const body = "response-body-marker";
  LoopbackHttpServer origin(
      absl::StrCat("HTTP/1.1 308 Permanent Redirect\r\n"
                   "Location: ",
                   target.endpoint(),
                   "/redirect?marker=url-marker\r\n"
                   "Range: bytes=0-15\r\n"
                   "Content-Length: ",
                   body.size(),
                   "\r\n"
                   "Connection: close\r\n\r\n",
                   body));
  ASSERT_TRUE(origin.is_valid());

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeLoopbackConnection(origin.endpoint(), 2);
  google::cloud::internal::OptionsSpan const span(connection->options());
  std::string const payload(16, 'A');
  StatusOr<QueryResumableUploadResponse> response = connection->UploadChunk(
      UploadChunkRequest(origin.endpoint() + "/upload/test-only-upload-id", 0,
                         {{payload}}, CreateNullHashFunction()));
  EXPECT_THAT(response.status(), RejectedConnectionUploadResponse());
  EXPECT_THAT(response.status().message(), Not(HasSubstr("url-marker")));
  EXPECT_THAT(response.status().message(), Not(HasSubstr(body)));
  EXPECT_EQ(origin.connection_count(), 1);
  EXPECT_EQ(target.connection_count(), 0);
}
#endif  // _WIN32

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

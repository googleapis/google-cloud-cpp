// Copyright 2022 Google LLC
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

#include "google/cloud/storage/internal/rest/stub.h"
#include "google/cloud/storage/client.h"
#include "google/cloud/storage/idempotency_policy.h"
#include "google/cloud/storage/internal/connection_impl.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/sign_blob_requests.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/api_client_header.h"
#include "google/cloud/internal/rest_options.h"
#include "google/cloud/options.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/mock_http_payload.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/mock_rest_client.h"
#include "google/cloud/testing_util/mock_rest_response.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/str_cat.h"
#include <gmock/gmock.h>
#include <nlohmann/json.hpp>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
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
#include "google/cloud/testing_util/loopback_http_server.h"
#endif

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::internal::HandCraftedLibClientHeader;
using ::google::cloud::rest_internal::HttpStatusCode;
using ::google::cloud::rest_internal::RestContext;
using ::google::cloud::rest_internal::RestRequest;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MakeMockHttpPayloadSuccess;
using ::google::cloud::testing_util::MockHttpPayload;
using ::google::cloud::testing_util::MockRestClient;
using ::google::cloud::testing_util::MockRestResponse;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::An;
using ::testing::AtMost;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Matcher;
using ::testing::Not;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::StrictMock;
using ::testing::UnorderedElementsAre;

class NoOpHashFunction : public HashFunction {
 public:
  std::string Name() const override { return "NoOp"; }
  void Update(std::string_view b) override { Cormorant(b); }
  Status Update(std::int64_t o, std::string_view b) override {
    Cormorant(o, b);
    return Status{};
  }
  Status Update(std::int64_t o, std::string_view b, std::uint32_t c) override {
    Cormorant(o, b, c);
    return Status{};
  }
  Status Update(std::int64_t o, absl::Cord const& b, std::uint32_t c) override {
    Cormorant(o, b, c);
    return Status{};
  }
  HashValues Finish() override { return {}; }

 private:
  template <typename... Args>
  void Cormorant(Args const&...) {}
};

TEST(RestStubTest, ResolveStorageAuthorityProdEndpoint) {
  auto options =
      Options{}.set<RestEndpointOption>("https://storage.googleapis.com");
  auto result_options = RestStub::ResolveStorageAuthority(options);
  EXPECT_THAT(result_options.get<AuthorityOption>(),
              Eq("storage.googleapis.com"));
}

TEST(RestStubTest, ResolveStorageAuthorityEapEndpoint) {
  auto options =
      Options{}.set<RestEndpointOption>("https://eap.googleapis.com");
  auto result_options = RestStub::ResolveStorageAuthority(options);
  EXPECT_THAT(result_options.get<AuthorityOption>(),
              Eq("storage.googleapis.com"));
}

TEST(RestStubTest, ResolveStorageAuthorityNonGoogleEndpoint) {
  auto options = Options{}.set<RestEndpointOption>("https://localhost");
  auto result_options = RestStub::ResolveStorageAuthority(options);
  EXPECT_FALSE(result_options.has<AuthorityOption>());
}

TEST(RestStubTest, ResolveStorageAuthorityOptionSpecified) {
  auto options = Options{}
                     .set<RestEndpointOption>("https://storage.googleapis.com")
                     .set<AuthorityOption>("auth_option_set");
  auto result_options = RestStub::ResolveStorageAuthority(options);
  EXPECT_THAT(result_options.get<AuthorityOption>(), Eq("auth_option_set"));
}

TEST(RestStubTest, ResolveIamAuthorityProdEndpoint) {
  auto options =
      Options{}.set<IamEndpointOption>("https://iamcredentials.googleapis.com");
  auto result_options = RestStub::ResolveIamAuthority(options);
  EXPECT_THAT(result_options.get<AuthorityOption>(),
              Eq("iamcredentials.googleapis.com"));
}

TEST(RestStubTest, ResolveIamAuthorityEapEndpoint) {
  auto options = Options{}.set<IamEndpointOption>("https://eap.googleapis.com");
  auto result_options = RestStub::ResolveIamAuthority(options);
  EXPECT_THAT(result_options.get<AuthorityOption>(),
              Eq("iamcredentials.googleapis.com"));
}

TEST(RestStubTest, ResolveIamAuthorityNonGoogleEndpoint) {
  auto options = Options{}.set<IamEndpointOption>("https://localhost");
  auto result_options = RestStub::ResolveIamAuthority(options);
  EXPECT_FALSE(result_options.has<AuthorityOption>());
}

TEST(RestStubTest, ResolveIamAuthorityOptionSpecified) {
  auto options =
      Options{}
          .set<IamEndpointOption>("https://iamcredentials.googleapis.com")
          .set<AuthorityOption>("auth_option_set");
  auto result_options = RestStub::ResolveIamAuthority(options);
  EXPECT_THAT(result_options.get<AuthorityOption>(), Eq("auth_option_set"));
}

TEST(RestStubTest, MakeIamRestClientOptionsPreservesOtherComponents) {
  Options const options =
      Options{}
          .set<IamEndpointOption>("https://iamcredentials.googleapis.com")
          .set<LoggingComponentsOption>({"http", "raw-client"});
  Options const result = RestStub::MakeIamRestClientOptions(options);
  EXPECT_THAT(result.get<AuthorityOption>(),
              Eq("iamcredentials.googleapis.com"));
  EXPECT_TRUE(result.has<LoggingComponentsOption>());
  EXPECT_THAT(result.get<LoggingComponentsOption>(), ElementsAre("raw-client"));
}

TEST(RestStubTest, MakeIamRestClientOptionsRetainsPresentEmptySet) {
  Options const options = Options{}.set<LoggingComponentsOption>({"http"});
  Options const result = RestStub::MakeIamRestClientOptions(options);
  EXPECT_TRUE(result.has<LoggingComponentsOption>());
  EXPECT_THAT(result.get<LoggingComponentsOption>(), IsEmpty());
}

TEST(RestStubTest, MakeIamRestClientOptionsLeavesUnsetLoggingComponentsAbsent) {
  Options const result = RestStub::MakeIamRestClientOptions(Options{});
  EXPECT_FALSE(result.has<LoggingComponentsOption>());
}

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

Matcher<RestRequest const&> ExpectedRequest() {
  return AllOf(ResultOf(
                   "request includes TargetApiVersionOption",
                   [](RestRequest const& r) { return r.path(); },
                   HasSubstr("storage/vTest/")),
               ResultOf(
                   "request includes x-goog-api-client header",
                   [](RestRequest const& r) { return r.headers(); },
                   Contains(Pair("x-goog-api-client",
                                 ElementsAre(HandCraftedLibClientHeader())))));
}

Matcher<std::vector<absl::Span<char const>> const&> ExpectedPayload() {
  return An<std::vector<absl::Span<char const>> const&>();
}

TEST(RestStubTest, GlobalCustomHeadersAppearInRequestTest) {
  google::cloud::Options global_opts;
  global_opts.set<google::cloud::CustomHeadersOption>(
      {{"custom-header-1", "value1"}, {"custom-header-2", "value2"}});
  auto mock_client = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock_client, Get(_, _))
      .WillOnce([](google::cloud::rest_internal::RestContext&,
                   google::cloud::rest_internal::RestRequest const& request) {
        auto const& headers = request.headers();
        EXPECT_THAT(headers,
                    Contains(Pair("custom-header-1", ElementsAre("value1"))));
        EXPECT_THAT(headers,
                    Contains(Pair("custom-header-2", ElementsAre("value2"))));
        return PermanentError();
      });
  auto stub = std::make_unique<RestStub>(global_opts, mock_client, mock_client);
  ListObjectsRequest list_req("test_bucket");
  RestContext context(global_opts);
  auto result = stub->ListObjects(context, global_opts, list_req);
  EXPECT_FALSE(result.ok());
}

TEST(RestStubTest, ListBuckets) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->ListBuckets(context, TestOptions(), ListBucketsRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, CreateBucket) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->CreateBucket(context, TestOptions(), CreateBucketRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ListBucketsIncludesPageTokenWhenPresentInRequest) {
  auto mock = std::make_shared<MockRestClient>();
  std::string expected_token = "test-page-token";
  ListBucketsRequest request("test-project-id");
  request.set_page_token(expected_token);

  EXPECT_CALL(*mock,
              Get(ExpectedContext(),
                  ResultOf(
                      "request parameters contain 'pageToken'",
                      [](RestRequest const& r) { return r.parameters(); },
                      Contains(Pair("pageToken", expected_token)))))
      .WillOnce(Return(PermanentError()));

  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  tested->ListBuckets(context, TestOptions(), request);
}

TEST(RestStubTest, ListBucketsOmitsPageTokenWhenEmptyInRequest) {
  auto mock = std::make_shared<MockRestClient>();
  ListBucketsRequest request("test-project-id");

  EXPECT_CALL(*mock,
              Get(ExpectedContext(),
                  ResultOf(
                      "request parameters do not contain 'pageToken'",
                      [](RestRequest const& r) { return r.parameters(); },
                      Not(Contains(Pair("pageToken", _))))))
      .WillOnce(Return(PermanentError()));

  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  tested->ListBuckets(context, TestOptions(), request);
}

TEST(RestStubTest, ListBucketsReturnPartialSuccess) {
  auto mock = std::make_shared<MockRestClient>();
  bool return_partial_success = true;
  ListBucketsRequest request("test-project-id");
  request.set_multiple_options(
      storage::ReturnPartialSuccess(return_partial_success));

  EXPECT_CALL(*mock,
              Get(ExpectedContext(),
                  ResultOf(
                      "request parameters contain 'returnPartialSuccess'",
                      [](RestRequest const& r) { return r.parameters(); },
                      Contains(Pair("returnPartialSuccess", "true")))))
      .WillOnce(Return(PermanentError()));

  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  tested->ListBuckets(context, TestOptions(), request);
}

TEST(RestStubTest, GetBucketMetadata) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->GetBucketMetadata(context, TestOptions(),
                                          GetBucketMetadataRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, DeleteBucket) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Delete(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->DeleteBucket(context, TestOptions(), DeleteBucketRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UpdateBucket) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->UpdateBucket(context, TestOptions(), UpdateBucketRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, PatchBucket) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Patch(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->PatchBucket(context, TestOptions(), PatchBucketRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, GetNativeBucketIamPolicy) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->GetNativeBucketIamPolicy(context, TestOptions(),
                                                 GetBucketIamPolicyRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, SetNativeBucketIamPolicy) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->SetNativeBucketIamPolicy(
      context, TestOptions(), SetNativeBucketIamPolicyRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, TestBucketIamPermissions) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->TestBucketIamPermissions(
      context, TestOptions(), TestBucketIamPermissionsRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, LockBucketRetentionPolicy) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->LockBucketRetentionPolicy(
      context, TestOptions(), LockBucketRetentionPolicyRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, InsertObjectMedia) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->InsertObjectMedia(context, TestOptions(),
                                          InsertObjectMediaRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

struct ContentTypeSiteCase {
  std::string name;
  std::function<Status(RestStub&, RestContext&, std::string const&)> invoke;
};

void PrintTo(ContentTypeSiteCase const& site, std::ostream* os) {
  *os << site.name;
}

std::vector<ContentTypeSiteCase> AllContentTypeSites() {
  return {
      {"MultipartContentTypeOption",
       [](RestStub& s, RestContext& c, std::string const& v) {
         // Default options keep checksum validation enabled, selecting
         // multipart upload.
         return s
             .InsertObjectMedia(
                 c, TestOptions(),
                 InsertObjectMediaRequest("test-bucket", "test-object",
                                          "test-payload")
                     .set_option(ContentType(v)))
             .status();
       }},
      {"MultipartMetadataContentType",
       [](RestStub& s, RestContext& c, std::string const& v) {
         return s
             .InsertObjectMedia(
                 c, TestOptions(),
                 InsertObjectMediaRequest("test-bucket", "test-object",
                                          "test-payload")
                     .set_option(WithObjectMetadata(
                         ObjectMetadata().set_content_type(v))))
             .status();
       }},
      {"SimpleContentTypeOption",
       [](RestStub& s, RestContext& c, std::string const& v) {
         // Disabling checksum validation with no metadata selects simple
         // upload.
         Options const simple_options =
             TestOptions().set<UploadChecksumValidationOption>(
                 ChecksumAlgorithm::kNone);
         return s
             .InsertObjectMedia(
                 c, simple_options,
                 InsertObjectMediaRequest("test-bucket", "test-object",
                                          "test-payload")
                     .set_option(ContentType(v)))
             .status();
       }},
  };
}

struct ContentTypeValueCase {
  std::string name;
  std::string value;
};

void PrintTo(ContentTypeValueCase const& value_case, std::ostream* os) {
  *os << value_case.name;
}

std::vector<ContentTypeValueCase> AllInvalidContentTypes() {
  return {
      {"CrLf", "text/plain\r\nexample"},
      {"Cr", "text/plain\rexample"},
      {"Lf", "text/plain\nexample"},
      {"Nul", std::string("text/plain\0example", 18)},
      {"Unit1f",
       "text/plain\x1f"
       "example"},
      {"Del",
       "text/plain\x7f"
       "example"},
  };
}

using ContentTypeRejectionParam =
    std::tuple<ContentTypeSiteCase, ContentTypeValueCase>;

std::string ContentTypeRejectionName(
    ::testing::TestParamInfo<ContentTypeRejectionParam> const& info) {
  return std::get<0>(info.param).name + "_" + std::get<1>(info.param).name;
}

class RestStubContentTypeTest
    : public ::testing::TestWithParam<ContentTypeRejectionParam> {};

/// @test Verify content-type values with ASCII control characters return
/// `kInvalidArgument` without issuing an HTTP request.
TEST_P(RestStubContentTypeTest, RejectsControlCharacters) {
  auto const& [site, value_case] = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  EXPECT_THAT(
      site.invoke(stub, context, value_case.value),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("Content-Type")));
}

INSTANTIATE_TEST_SUITE_P(
    RestStubContentTypeSites, RestStubContentTypeTest,
    ::testing::Combine(::testing::ValuesIn(AllContentTypeSites()),
                       ::testing::ValuesIn(AllInvalidContentTypes())),
    ContentTypeRejectionName);

struct ValidContentTypeCase {
  std::string name;
  std::optional<std::string> content_type;
  std::optional<ObjectMetadata> metadata;
  std::string expected_header;
};

void PrintTo(ValidContentTypeCase const& test_case, std::ostream* os) {
  *os << test_case.name;
}

std::vector<ValidContentTypeCase> AllValidMultipartContentTypes() {
  return {
      {"ContentTypeOption", "text/plain", std::nullopt,
       "\r\ncontent-type: text/plain\r\n\r\n"},
      {"MetadataContentType", std::nullopt,
       ObjectMetadata().set_content_type("application/json"),
       "\r\ncontent-type: application/json\r\n\r\n"},
      {"ContentTypeOverridesMetadata", "text/plain",
       ObjectMetadata().set_content_type("application/json"),
       "\r\ncontent-type: text/plain\r\n\r\n"},
      {"DefaultFallback", std::nullopt, std::nullopt,
       "\r\ncontent-type: application/octet-stream\r\n\r\n"},
      {"EmptyMetadataFallback", std::nullopt, ObjectMetadata(),
       "\r\ncontent-type: application/octet-stream\r\n\r\n"},
      {"EmptyContentTypeOption", "", std::nullopt,
       "\r\ncontent-type: \r\n\r\n"},
      {"HorizontalTab", "text/plain;\tcharset=utf-8", std::nullopt,
       "\r\ncontent-type: text/plain;\tcharset=utf-8\r\n\r\n"},
      {"NonAscii", "text/plain; name=\x80\xff", std::nullopt,
       "\r\ncontent-type: text/plain; name=\x80\xff\r\n\r\n"},
  };
}

class RestStubValidContentTypeTest
    : public ::testing::TestWithParam<ValidContentTypeCase> {};

TEST_P(RestStubValidContentTypeTest, MultipartFormatsValidContentType) {
  auto payload_has_content_type = [](std::string_view expected_header)
      -> Matcher<std::vector<absl::Span<char const>> const&> {
    return ResultOf(
        "multipart header span",
        [](std::vector<absl::Span<char const>> const& payload) {
          return payload.empty() ? std::string{}
                                 : std::string(payload.front().data(),
                                               payload.front().size());
        },
        HasSubstr(std::string(expected_header)));
  };

  ValidContentTypeCase const& test_case = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(*mock, Post(ExpectedContext(), ExpectedRequest(),
                          payload_has_content_type(test_case.expected_header)))
      .WillOnce(Return(PermanentError()));

  RestStub tested(Options{}, mock, mock);
  RestContext context = TestContext();
  InsertObjectMediaRequest request("test-bucket", "test-object",
                                   "test-payload");
  if (test_case.content_type.has_value()) {
    request.set_option(ContentType(*test_case.content_type));
  }
  if (test_case.metadata.has_value()) {
    request.set_option(WithObjectMetadata(*test_case.metadata));
  }
  // Default options keep checksum validation enabled, selecting multipart
  // upload.
  EXPECT_THAT(tested.InsertObjectMedia(context, TestOptions(), request),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

INSTANTIATE_TEST_SUITE_P(
    RestStubValidContentTypeCases, RestStubValidContentTypeTest,
    ::testing::ValuesIn(AllValidMultipartContentTypes()),
    [](::testing::TestParamInfo<ValidContentTypeCase> const& info) {
      return info.param.name;
    });

struct ValidSimpleContentTypeCase {
  std::string name;
  std::optional<std::string> content_type;
  std::string expected_header_value;
};

void PrintTo(ValidSimpleContentTypeCase const& test_case, std::ostream* os) {
  *os << test_case.name;
}

std::vector<ValidSimpleContentTypeCase> AllValidSimpleContentTypes() {
  return {
      {"ContentTypeOption", "text/plain", "text/plain"},
      {"DefaultFallback", std::nullopt, "application/octet-stream"},
      {"EmptyContentTypeOption", "", ""},
      {"HorizontalTab", "text/plain;\tcharset=utf-8",
       "text/plain;\tcharset=utf-8"},
      {"NonAscii", "text/plain; name=\x80\xff", "text/plain; name=\x80\xff"},
  };
}

std::string ValidSimpleContentTypeName(
    ::testing::TestParamInfo<ValidSimpleContentTypeCase> const& info) {
  return info.param.name;
}

class RestStubValidSimpleContentTypeTest
    : public ::testing::TestWithParam<ValidSimpleContentTypeCase> {};

/// @test Verify valid content-type values are forwarded on simple uploads.
TEST_P(RestStubValidSimpleContentTypeTest, SimpleFormatsValidContentType) {
  ValidSimpleContentTypeCase const& test_case = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(
      *mock,
      Post(ExpectedContext(),
           AllOf(ExpectedRequest(),
                 ResultOf(
                     "request parameters",
                     [](RestRequest const& r) { return r.parameters(); },
                     Contains(Pair("uploadType", "media"))),
                 ResultOf(
                     "request headers",
                     [](RestRequest const& r) { return r.headers(); },
                     Contains(
                         Pair("content-type",
                              ElementsAre(test_case.expected_header_value))))),
           ExpectedPayload()))
      .WillOnce(Return(PermanentError()));

  RestStub tested(Options{}, mock, mock);
  RestContext context = TestContext();
  InsertObjectMediaRequest request("test-bucket", "test-object",
                                   "test-payload");
  if (test_case.content_type.has_value()) {
    request.set_option(ContentType(*test_case.content_type));
  }
  // Disabling checksum validation with no metadata selects simple upload.
  Options const simple_options =
      TestOptions().set<UploadChecksumValidationOption>(
          ChecksumAlgorithm::kNone);
  EXPECT_THAT(tested.InsertObjectMedia(context, simple_options, request),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

INSTANTIATE_TEST_SUITE_P(RestStubValidSimpleContentTypeCases,
                         RestStubValidSimpleContentTypeTest,
                         ::testing::ValuesIn(AllValidSimpleContentTypes()),
                         ValidSimpleContentTypeName);

TEST(RestStubTest, GetObjectMetadata) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->GetObjectMetadata(context, TestOptions(),
                                          GetObjectMetadataRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ReadObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->ReadObject(context, TestOptions(), ReadObjectRangeRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ReadObjectReadLastConflictsWithReadFromOffset) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest())).Times(0);
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->ReadObject(context, TestOptions(),
                                   ReadObjectRangeRequest()
                                       .set_option(ReadLast(5))
                                       .set_option(ReadFromOffset(7)));
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument));
}

TEST(RestStubTest, ReadObjectReadLastConflictsWithReadRange) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest())).Times(0);
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->ReadObject(context, TestOptions(),
                                   ReadObjectRangeRequest()
                                       .set_option(ReadLast(5))
                                       .set_option(ReadRange(0, 7)));
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument));
}

TEST(RestStubTest, ReadObjectRejectsNonPositiveReadLast) {
  std::array<std::int64_t, 5> constexpr kInvalidValues = {
      0, -1, -512, (std::numeric_limits<std::int64_t>::min)() + 1,
      (std::numeric_limits<std::int64_t>::min)()};
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get).Times(0);
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  RestContext context = TestContext();
  for (std::int64_t const last : kInvalidValues) {
    SCOPED_TRACE("ReadLast(" + std::to_string(last) + ")");
    StatusOr<std::unique_ptr<ObjectReadSource>> status =
        tested->ReadObject(context, TestOptions(),
                           ReadObjectRangeRequest().set_option(ReadLast(last)));
    EXPECT_THAT(status,
                StatusIs(StatusCode::kOutOfRange,
                         HasSubstr("ReadLast(" + std::to_string(last) + ")")));
  }
}

TEST(RestStubTest, ReadObjectNonPositiveReadLastPrecedesRangeConflicts) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get).Times(0);
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  RestContext context = TestContext();
  for (std::int64_t const last : std::array<std::int64_t, 2>{0, -1}) {
    SCOPED_TRACE("ReadLast(" + std::to_string(last) + ")");
    StatusOr<std::unique_ptr<ObjectReadSource>> with_range =
        tested->ReadObject(context, TestOptions(),
                           ReadObjectRangeRequest()
                               .set_option(ReadLast(last))
                               .set_option(ReadRange(0, 7)));
    EXPECT_THAT(with_range,
                StatusIs(StatusCode::kOutOfRange,
                         HasSubstr("ReadLast(" + std::to_string(last) + ")")));

    StatusOr<std::unique_ptr<ObjectReadSource>> with_offset =
        tested->ReadObject(context, TestOptions(),
                           ReadObjectRangeRequest()
                               .set_option(ReadLast(last))
                               .set_option(ReadFromOffset(7)));
    EXPECT_THAT(with_offset,
                StatusIs(StatusCode::kOutOfRange,
                         HasSubstr("ReadLast(" + std::to_string(last) + ")")));
  }
}

TEST(RestStubTest, ReadObjectAcceptsPositiveReadLastBoundaries) {
  std::array<std::int64_t, 2> constexpr kPositiveValues = {
      1, (std::numeric_limits<std::int64_t>::max)()};
  for (std::int64_t const last : kPositiveValues) {
    SCOPED_TRACE("ReadLast(" + std::to_string(last) + ")");
    std::string const expected_range = "bytes=-" + std::to_string(last);
    auto mock = std::make_shared<MockRestClient>();
    EXPECT_CALL(
        *mock,
        Get(ExpectedContext(),
            AllOf(ExpectedRequest(),
                  ResultOf(
                      "request headers",
                      [](RestRequest const& r) { return r.headers(); },
                      Contains(Pair("range", ElementsAre(expected_range)))))))
        .WillOnce(Return(PermanentError()));
    auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
    RestContext context = TestContext();
    StatusOr<std::unique_ptr<ObjectReadSource>> status =
        tested->ReadObject(context, TestOptions(),
                           ReadObjectRangeRequest().set_option(ReadLast(last)));
    EXPECT_THAT(status,
                StatusIs(PermanentError().code(), PermanentError().message()));
  }
}

TEST(RestStubTest, ListObjects) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->ListObjects(context, TestOptions(), ListObjectsRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, DeleteObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Delete(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->DeleteObject(context, TestOptions(), DeleteObjectRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UpdateObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->UpdateObject(context, TestOptions(), UpdateObjectRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, MoveObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->MoveObject(context, TestOptions(), MoveObjectRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, PatchObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Patch(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->PatchObject(context, TestOptions(), PatchObjectRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ComposeObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->ComposeObject(context, TestOptions(), ComposeObjectRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, CreateResumableUpload) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->CreateResumableUpload(context, TestOptions(),
                                              ResumableUploadRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, QueryResumableUpload) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->QueryResumableUpload(context, TestOptions(),
                                             QueryResumableUploadRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, DeleteResumableUpload) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Delete(ExpectedContext(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->DeleteResumableUpload(context, TestOptions(),
                                              DeleteResumableUploadRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UploadChunk) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->UploadChunk(context, TestOptions(), UploadChunkRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ListBucketAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->ListBucketAcl(context, TestOptions(), ListBucketAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, CopyObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->CopyObject(context, TestOptions(), CopyObjectRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, CreateBucketAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->CreateBucketAcl(context, TestOptions(), CreateBucketAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, GetBucketAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->GetBucketAcl(context, TestOptions(), GetBucketAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, DeleteBucketAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Delete(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->DeleteBucketAcl(context, TestOptions(), DeleteBucketAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UpdateBucketAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->UpdateBucketAcl(context, TestOptions(), UpdateBucketAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, PatchBucketAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Patch(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->PatchBucketAcl(context, TestOptions(), PatchBucketAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ListObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->ListObjectAcl(context, TestOptions(), ListObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, CreateObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->CreateObjectAcl(context, TestOptions(), CreateObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, DeleteObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Delete(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->DeleteObjectAcl(context, TestOptions(), DeleteObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, GetObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->GetObjectAcl(context, TestOptions(), GetObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UpdateObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->UpdateObjectAcl(context, TestOptions(), UpdateObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, PatchObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Patch(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->PatchObjectAcl(context, TestOptions(), PatchObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, RewriteObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->RewriteObject(context, TestOptions(), RewriteObjectRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, RestoreObject) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->RestoreObject(context, TestOptions(), RestoreObjectRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ListDefaultObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->ListDefaultObjectAcl(context, TestOptions(),
                                             ListDefaultObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, CreateDefaultObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->CreateDefaultObjectAcl(context, TestOptions(),
                                               CreateDefaultObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, DeleteDefaultObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Delete(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->DeleteDefaultObjectAcl(context, TestOptions(),
                                               DeleteDefaultObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, GetDefaultObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->GetDefaultObjectAcl(context, TestOptions(),
                                            GetDefaultObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UpdateDefaultObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->UpdateDefaultObjectAcl(context, TestOptions(),
                                               UpdateDefaultObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, PatchDefaultObjectAcl) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Patch(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->PatchDefaultObjectAcl(context, TestOptions(),
                                              PatchDefaultObjectAclRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, GetServiceAccount) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->GetServiceAccount(context, TestOptions(),
                                          GetProjectServiceAccountRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ListHmacKeys) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->ListHmacKeys(context, TestOptions(), ListHmacKeysRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, CreateHmacKey) {
  auto mock = std::make_shared<MockRestClient>();
  auto expected_payload =
      An<std::vector<std::pair<std::string, std::string>> const&>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), expected_payload))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->CreateHmacKey(context, TestOptions(), CreateHmacKeyRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, DeleteHmacKey) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Delete(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->DeleteHmacKey(context, TestOptions(), DeleteHmacKeyRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, GetHmacKey) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->GetHmacKey(context, TestOptions(), GetHmacKeyRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UpdateHmacKey) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), ExpectedRequest(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->UpdateHmacKey(context, TestOptions(), UpdateHmacKeyRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, SignBlob) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(
      *mock,
      Post(AllOf(ExpectedContext(),
                 ResultOf(
                     "context leaves unset LoggingComponentsOption absent",
                     [](RestContext& context) {
                       return context.options().has<LoggingComponentsOption>();
                     },
                     Eq(false))),
           _, ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->SignBlob(context, TestOptions(), SignBlobRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, SignBlobFiltersLoggingComponents) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(
      *mock,
      Post(AllOf(ExpectedContext(),
                 ResultOf(
                     "context removes http from LoggingComponentsOption",
                     [](RestContext& context) {
                       return context.options().get<LoggingComponentsOption>();
                     },
                     ElementsAre("raw-client"))),
           _, ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  Options const options =
      TestOptions().set<LoggingComponentsOption>({"http", "raw-client"});
  RestContext context =
      RestContext(options).AddHeader("test-header", "test-value");
  StatusOr<SignBlobResponse> const response =
      tested->SignBlob(context, TestOptions(), SignBlobRequest());
  EXPECT_THAT(response,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, ListNotifications) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->ListNotifications(context, TestOptions(),
                                          ListNotificationsRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, CreateNotification) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock,
              Post(ExpectedContext(), ExpectedRequest(), ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->CreateNotification(context, TestOptions(),
                                           CreateNotificationRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, GetNotification) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Get(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status =
      tested->GetNotification(context, TestOptions(), GetNotificationRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, DeleteNotification) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Delete(ExpectedContext(), ExpectedRequest()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->DeleteNotification(context, TestOptions(),
                                           DeleteNotificationRequest());
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UploadChunkLastChunkWithCrc32c) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(
      *mock,
      Put(ExpectedContext(),
          ResultOf(
              "request headers contain x-goog-hash with crc32c",
              [](RestRequest const& r) { return r.headers(); },
              Contains(Pair("x-goog-hash", ElementsAre("crc32c=test-crc32c")))),
          ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest("test-url", 0, {},
                         std::make_shared<NoOpHashFunction>(),
                         {"test-crc32c", ""}));
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UploadChunkLastChunkWithMd5) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(
      *mock,
      Put(ExpectedContext(),
          ResultOf(
              "request headers contain x-goog-hash with md5",
              [](RestRequest const& r) { return r.headers(); },
              Contains(Pair("x-goog-hash", ElementsAre("md5=test-md5")))),
          ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest("test-url", 0, {},
                         std::make_shared<NoOpHashFunction>(),
                         {"", "test-md5"}));
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UploadChunkLastChunkWithBoth) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(
      *mock,
      Put(ExpectedContext(),
          ResultOf(
              "request headers contain x-goog-hash with crc32c and md5",
              [](RestRequest const& r) { return r.headers(); },
              Contains(Pair("x-goog-hash", ElementsAre("crc32c=test-crc32c",
                                                       "md5=test-md5")))),
          ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest("test-url", 0, {},
                         std::make_shared<NoOpHashFunction>(),
                         {"test-crc32c", "test-md5"}));
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubTest, UploadChunkIntermediate) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(),
                         ResultOf(
                             "request headers do not contain x-goog-hash",
                             [](RestRequest const& r) { return r.headers(); },
                             Not(Contains(Pair("x-goog-hash", _)))),
                         ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(Options{}, mock, mock);
  auto context = TestContext();
  auto status = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest("test-url", 0, {},
                         std::make_shared<NoOpHashFunction>()));
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

struct UploadSessionUrlEnvScope {
  testing_util::ScopedEnvironment emulator_env{
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", std::nullopt};
  testing_util::ScopedEnvironment testbench_env{
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", std::nullopt};
};

std::unique_ptr<rest_internal::RestResponse> MakeLocationResponse(
    std::string location) {
  auto mock_response = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*mock_response, StatusCode)
      .WillRepeatedly(Return(HttpStatusCode::kOk));
  EXPECT_CALL(*mock_response, Headers)
      .WillOnce(Return(std::multimap<std::string, std::string>{
          {"location", std::move(location)}}));
  EXPECT_CALL(std::move(*mock_response), ExtractPayload).WillOnce([] {
    return MakeMockHttpPayloadSuccess(std::string{});
  });
  return mock_response;
}

struct RejectSessionUrlCase {
  std::string case_name;
  Options options;
  std::string url;
  std::string expected_message;
};

class MismatchedSessionUrlOriginTest
    : public ::testing::TestWithParam<RejectSessionUrlCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

TEST_P(MismatchedSessionUrlOriginTest,
       ResumableUploadRejectsMismatchedSessionUrlOrigin) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put).Times(0);
  EXPECT_CALL(*mock, Delete).Times(0);
  auto tested = std::make_unique<RestStub>(GetParam().options, mock, mock);
  RestContext context = TestContext();
  EXPECT_THAT(
      tested->QueryResumableUpload(context, TestOptions(),
                                   QueryResumableUploadRequest(GetParam().url)),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr(GetParam().expected_message)));
  EXPECT_THAT(tested->UploadChunk(
                  context, TestOptions(),
                  UploadChunkRequest(GetParam().url, 0, {},
                                     std::make_shared<NoOpHashFunction>())),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr(GetParam().expected_message)));
  EXPECT_THAT(
      tested->DeleteResumableUpload(
          context, TestOptions(), DeleteResumableUploadRequest(GetParam().url)),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr(GetParam().expected_message)));
}

std::string MakeNulSessionUrl() {
  static constexpr char kNulUrl[] =
      "https://storage.googleapis.com/upload\0extra";
  return std::string(kNulUrl, sizeof(kNulUrl) - 1);
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, MismatchedSessionUrlOriginTest,
    ::testing::Values(
        RejectSessionUrlCase{
            "DifferentHost",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://other.example/upload/storage/v1/b/bucket/o?upload_id=abc",
            "does not match"},
        RejectSessionUrlCase{
            "HttpSchemeOnHttpsEndpoint",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "http://storage.googleapis.com/upload/storage/v1/b/bucket/"
            "o?upload_id=1",
            "does not match"},
        RejectSessionUrlCase{
            "UppercaseHttpScheme",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "HTTP://storage.googleapis.com/upload/storage/v1/b/bucket/"
            "o?upload_id=1",
            "does not match"},
        RejectSessionUrlCase{
            "HttpSchemeWithHttpsPort",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "http://storage.googleapis.com:443/upload", "does not match"},
        RejectSessionUrlCase{
            "DifferentPort",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com:8443/upload/storage/v1/b/bucket/o",
            "does not match"},
        RejectSessionUrlCase{
            "SubdomainPrefixHost",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com.other.example/upload",
            "does not match"},
        RejectSessionUrlCase{
            "PortZero",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com:0/upload", "malformed"},
        RejectSessionUrlCase{
            "Port65536",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com:65536/upload", "malformed"},
        RejectSessionUrlCase{
            "PortOutOfRange",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com:65979/upload", "malformed"},
        RejectSessionUrlCase{
            "PortOverflow",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com:99999999999999999999/upload",
            "malformed"},
        RejectSessionUrlCase{
            "NonNumericPort",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com:abc/upload", "malformed"},
        RejectSessionUrlCase{
            "EmptyPort",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com:/upload", "malformed"},
        RejectSessionUrlCase{
            "MissingHostWithPort",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://:443/upload", "malformed"},
        RejectSessionUrlCase{
            "EmptyAuthority",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https:///upload", "malformed"},
        RejectSessionUrlCase{
            "UserinfoAtSign",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com@other.example/upload", "malformed"},
        RejectSessionUrlCase{
            "BackslashWithoutAtSign",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            R"(https://storage.googleapis.com\other.example/upload)",
            "malformed"},
        RejectSessionUrlCase{
            "BackslashAndAtSign",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            R"(https://storage.googleapis.com\@other.example/upload)",
            "malformed"},
        RejectSessionUrlCase{
            "UnclosedIpv6Bracket",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://[::1:8080/upload", "malformed"},
        RejectSessionUrlCase{
            "DoubleOpenIpv6Bracket",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://[[::1]/upload", "malformed"},
        RejectSessionUrlCase{
            "TrailingCharsAfterIpv6Bracket",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://[::1]extra/upload", "malformed"},
        RejectSessionUrlCase{
            "InvalidIpv6Port",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://[::1]:abc/upload", "malformed"},
        RejectSessionUrlCase{
            "StrayCloseBracket",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com]/upload", "malformed"},
        RejectSessionUrlCase{
            "SpaceInAuthority",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com /upload", "malformed"},
        RejectSessionUrlCase{
            "DelCharInAuthority",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com\x7f/upload", "malformed"},
        RejectSessionUrlCase{
            "ProtocolRelativeAuthority",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "//other.example/upload", "protocol-relative"},
        RejectSessionUrlCase{
            "UnsupportedFtpScheme",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "ftp://other.example/upload", "unsupported scheme"},
        RejectSessionUrlCase{
            "LineBreakInPath",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com/upload\r\n", "line break"},
        RejectSessionUrlCase{
            "NulByteInPath",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            MakeNulSessionUrl(), "line break"},
        RejectSessionUrlCase{
            "UnconfiguredEndpoint", Options{},
            "https://storage.googleapis.com/upload/storage/v1/b/bucket/o",
            "without a valid REST endpoint"},
        RejectSessionUrlCase{
            "UnsupportedSchemeEndpoint",
            Options{}.set<RestEndpointOption>("ftp://localhost:9000"),
            "http://localhost:9000/upload/storage/v1/b/bucket/o",
            "without a valid REST endpoint"},
        RejectSessionUrlCase{
            "ProtocolRelativeEndpoint",
            Options{}.set<RestEndpointOption>("//localhost:9000"),
            "http://localhost:9000/upload/storage/v1/b/bucket/o",
            "without a valid REST endpoint"},
        RejectSessionUrlCase{"RestrictedEndpointHttpScheme",
                             Options{}.set<RestEndpointOption>(
                                 "https://restricted.googleapis.com"),
                             "http://storage.googleapis.com/upload",
                             "does not match"},
        RejectSessionUrlCase{"RestrictedEndpointDifferentHost",
                             Options{}.set<RestEndpointOption>(
                                 "https://restricted.googleapis.com"),
                             "https://other.example/upload", "does not match"},
        RejectSessionUrlCase{
            "ExplicitAuthorityHttpScheme",
            Options{}
                .set<RestEndpointOption>("https://proxy.example")
                .set<AuthorityOption>("storage.example"),
            "http://storage.example/upload", "does not match"},
        RejectSessionUrlCase{
            "HttpEndpointExplicitAuthorityHttpsScheme",
            Options{}
                .set<RestEndpointOption>("http://proxy.example")
                .set<AuthorityOption>("storage.example"),
            "https://storage.example/upload/storage/v1/b/bucket/o",
            "does not match"},
        RejectSessionUrlCase{
            "ExplicitAuthorityDifferentHost",
            Options{}
                .set<RestEndpointOption>("https://proxy.example")
                .set<AuthorityOption>("storage.example"),
            "https://other.example/upload", "does not match"},
        RejectSessionUrlCase{
            "SchemelessRestEndpointRejectsHttps",
            Options{}.set<RestEndpointOption>("localhost:9000"),
            "https://localhost:9000/upload/storage/v1/b/bucket/o",
            "does not match"},
        RejectSessionUrlCase{
            "SchemelessRestEndpointRejectsDifferentHost",
            Options{}.set<RestEndpointOption>("localhost:9000"),
            "http://other.example:9000/upload/storage/v1/b/bucket/o",
            "does not match"},
        RejectSessionUrlCase{
            "CustomEndpointWithoutAuthorityDifferentHost",
            Options{}.set<RestEndpointOption>("https://storage.my-ud.net"),
            "https://other.example/upload", "does not match"},
        RejectSessionUrlCase{
            "CustomEndpointRejectsDefaultStorageAuthority",
            Options{}.set<RestEndpointOption>("https://storage.my-ud.net"),
            "https://storage.googleapis.com/upload/storage/v1/b/bucket/o",
            "does not match"}),
    [](::testing::TestParamInfo<RejectSessionUrlCase> const& info) {
      return info.param.case_name;
    });

TEST(RestStubTest, CreateResumableUploadRejectsMismatchedSessionUrlOrigin) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Post(ExpectedContext(), _, ExpectedPayload()))
      .WillOnce([] {
        return MakeLocationResponse(
            "https://other.example/upload/storage/v1/b/bucket/o?upload_id=abc");
      })
      .WillOnce([] {
        return MakeLocationResponse(
            "http://storage.googleapis.com/upload/storage/v1/b/bucket/o");
      })
      .WillOnce([] { return MakeLocationResponse("https://:443/upload"); });
  Options const stub_options =
      Options{}.set<RestEndpointOption>("https://storage.googleapis.com");
  auto tested = std::make_unique<RestStub>(stub_options, mock, mock);
  RestContext context = TestContext();
  EXPECT_THAT(
      tested->CreateResumableUpload(context, TestOptions(),
                                    ResumableUploadRequest("bucket", "object")),
      StatusIs(StatusCode::kUnknown, AllOf(HasSubstr("Location header"),
                                           HasSubstr("does not match"))));
  EXPECT_THAT(
      tested->CreateResumableUpload(context, TestOptions(),
                                    ResumableUploadRequest("bucket", "object")),
      StatusIs(StatusCode::kUnknown, AllOf(HasSubstr("Location header"),
                                           HasSubstr("does not match"))));
  EXPECT_THAT(
      tested->CreateResumableUpload(context, TestOptions(),
                                    ResumableUploadRequest("bucket", "object")),
      StatusIs(StatusCode::kUnknown,
               AllOf(HasSubstr("Location header"), HasSubstr("malformed"))));
}

struct AcceptSessionUrlCase {
  std::string case_name;
  Options options;
  std::string session_url;
};

class MatchingSessionUrlOriginTest
    : public ::testing::TestWithParam<AcceptSessionUrlCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

TEST_P(MatchingSessionUrlOriginTest,
       ResumableUploadAcceptsMatchingSessionUrlOrigins) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Post(ExpectedContext(), _, ExpectedPayload()))
      .WillOnce([&] { return MakeLocationResponse(GetParam().session_url); });
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce(Return(PermanentError()))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Delete(ExpectedContext(), _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(GetParam().options, mock, mock);
  RestContext context = TestContext();
  EXPECT_THAT(
      tested->CreateResumableUpload(context, TestOptions(),
                                    ResumableUploadRequest("bucket", "object")),
      IsOkAndHolds(CreateResumableUploadResponse{GetParam().session_url}));
  EXPECT_THAT(tested->QueryResumableUpload(
                  context, TestOptions(),
                  QueryResumableUploadRequest(GetParam().session_url)),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(tested->UploadChunk(
                  context, TestOptions(),
                  UploadChunkRequest(GetParam().session_url, 0, {},
                                     std::make_shared<NoOpHashFunction>())),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(tested->DeleteResumableUpload(
                  context, TestOptions(),
                  DeleteResumableUploadRequest(GetParam().session_url)),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, MatchingSessionUrlOriginTest,
    ::testing::Values(
        AcceptSessionUrlCase{
            "ExactHttpsOrigin",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "UppercaseSchemeAndHost",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "HTTPS://STORAGE.GOOGLEAPIS.COM/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "ImplicitToExplicitHttpsPort",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "https://storage.googleapis.com:443/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "ExplicitToImplicitHttpsPort",
            Options{}.set<RestEndpointOption>(
                "https://storage.googleapis.com:443"),
            "https://storage.googleapis.com/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "HttpLocalhostWithPort",
            Options{}.set<RestEndpointOption>("http://localhost:8080"),
            "http://localhost:8080/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "ImplicitToExplicitHttpPort",
            Options{}.set<RestEndpointOption>("http://localhost"),
            "http://localhost:80/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "ExplicitToImplicitHttpPort",
            Options{}.set<RestEndpointOption>("http://localhost:80"),
            "http://localhost/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "Ipv6WithPort",
            Options{}.set<RestEndpointOption>("http://[::1]:8080"),
            "http://[::1]:8080/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "LowestPort",
            Options{}.set<RestEndpointOption>("http://localhost:1"),
            "http://localhost:1/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "HighestPort",
            Options{}.set<RestEndpointOption>("http://localhost:65535"),
            "http://localhost:65535/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{"Ipv6DefaultPort",
                             Options{}.set<RestEndpointOption>("http://[::1]"),
                             "http://[::1]/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "CustomNonGoogleEndpoint",
            Options{}.set<RestEndpointOption>("https://storage.my-ud.net"),
            "https://storage.my-ud.net/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "RestrictedEndpointAllowsResolvedAuthority",
            Options{}.set<RestEndpointOption>(
                "https://restricted.googleapis.com"),
            "https://storage.googleapis.com/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "ExplicitAuthorityOption",
            Options{}
                .set<RestEndpointOption>("https://proxy.example")
                .set<AuthorityOption>("storage.example"),
            "https://storage.example/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "EmptyAuthorityOption",
            Options{}
                .set<RestEndpointOption>("https://storage.googleapis.com")
                .set<AuthorityOption>(""),
            "https://storage.googleapis.com/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "HttpEndpointExplicitAuthorityOption",
            Options{}
                .set<RestEndpointOption>("http://proxy.example")
                .set<AuthorityOption>("storage.example"),
            "http://storage.example/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "SchemelessRestEndpointDefaultsToHttp",
            Options{}.set<RestEndpointOption>("localhost:9000"),
            "http://localhost:9000/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "RelativeRootPath",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "/upload/storage/v1/b/bucket/o"},
        AcceptSessionUrlCase{
            "RelativeSegmentPath",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "test-url"},
        AcceptSessionUrlCase{
            "EmptySessionUrl",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            ""},
        AcceptSessionUrlCase{
            "RelativeRootPathWithSchemeInQuery",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "/upload/storage/v1/b/bucket/o?next=https://other.example"},
        AcceptSessionUrlCase{
            "RelativeSegmentWithSchemeInQuery",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "upload?next=https://other.example"},
        AcceptSessionUrlCase{
            "RelativeSegmentWithSchemeInFragment",
            Options{}.set<RestEndpointOption>("https://storage.googleapis.com"),
            "upload#https://other.example"}),
    [](::testing::TestParamInfo<AcceptSessionUrlCase> const& info) {
      return info.param.case_name;
    });

TEST(RestStubTest, EmulatorEndpointOverridesRestEndpointForUploadValidation) {
  testing_util::ScopedEnvironment emulator_env(
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", "http://localhost:9000");
  testing_util::ScopedEnvironment testbench_env(
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", std::nullopt);
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce(Return(PermanentError()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>("https://storage.googleapis.com"), mock,
      mock);
  RestContext context = TestContext();
  EXPECT_THAT(tested->QueryResumableUpload(
                  context, TestOptions(),
                  QueryResumableUploadRequest(
                      "http://localhost:9000/upload/storage/v1/b/bucket/o")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(
              "https://storage.googleapis.com/upload/storage/v1/b/bucket/o")),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("does not match")));
  EXPECT_THAT(
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(
              "http://localhost:9001/upload/storage/v1/b/bucket/o")),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("does not match")));

  testing_util::ScopedEnvironment updated_emulator_env(
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", "http://localhost:9090");
  EXPECT_THAT(tested->QueryResumableUpload(
                  context, TestOptions(),
                  QueryResumableUploadRequest(
                      "http://localhost:9000/upload/storage/v1/b/bucket/o")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(
              "http://localhost:9090/upload/storage/v1/b/bucket/o")),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("does not match")));
}

TEST(RestStubTest, TestbenchEndpointOverridesRestEndpointForUploadValidation) {
  testing_util::ScopedEnvironment emulator_env(
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", std::nullopt);
  testing_util::ScopedEnvironment testbench_env(
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", "http://localhost:9100");
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce(Return(PermanentError()))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>("https://storage.googleapis.com"), mock,
      mock);
  RestContext context = TestContext();
  EXPECT_THAT(tested->QueryResumableUpload(
                  context, TestOptions(),
                  QueryResumableUploadRequest(
                      "http://localhost:9100/upload/storage/v1/b/bucket/o")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(
              "https://storage.googleapis.com/upload/storage/v1/b/bucket/o")),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("does not match")));

  testing_util::ScopedEnvironment cleared_testbench_env(
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", std::nullopt);
  EXPECT_THAT(tested->QueryResumableUpload(
                  context, TestOptions(),
                  QueryResumableUploadRequest(
                      "http://localhost:9100/upload/storage/v1/b/bucket/o")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(
              "https://storage.googleapis.com/upload/storage/v1/b/bucket/o")),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("does not match")));
}

TEST(RestStubTest, EmulatorTakesPrecedenceOverTestbenchForUploadValidation) {
  testing_util::ScopedEnvironment emulator_env(
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", "http://localhost:9000");
  testing_util::ScopedEnvironment testbench_env(
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", "http://localhost:9100");
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>("https://storage.googleapis.com"), mock,
      mock);
  RestContext context = TestContext();
  EXPECT_THAT(tested->QueryResumableUpload(
                  context, TestOptions(),
                  QueryResumableUploadRequest(
                      "http://localhost:9000/upload/storage/v1/b/bucket/o")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(
              "http://localhost:9100/upload/storage/v1/b/bucket/o")),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("does not match")));
}

TEST(RestStubTest,
     SchemelessEmulatorEndpointDefaultsToHttpForUploadValidation) {
  testing_util::ScopedEnvironment emulator_env(
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", "localhost:9000");
  testing_util::ScopedEnvironment testbench_env(
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", std::nullopt);
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce(Return(PermanentError()));
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>("https://storage.googleapis.com"), mock,
      mock);
  RestContext context = TestContext();
  EXPECT_THAT(tested->QueryResumableUpload(
                  context, TestOptions(),
                  QueryResumableUploadRequest(
                      "http://localhost:9000/upload/storage/v1/b/bucket/o")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(
              "https://localhost:9000/upload/storage/v1/b/bucket/o")),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("does not match")));
  EXPECT_THAT(
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(
              "http://other.example:9000/upload/storage/v1/b/bucket/o")),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("does not match")));
}

// `MockRestClient::Post` has separate span-payload and form-parameter
// overloads (`CreateHmacKey` uses the form overload).
enum class HttpVerb {
  kGet,
  kDelete,
  kPut,
  kPatch,
  kPostSpan,
  kPostForm,
};

// Base64-encoded "test" (`printf test | base64`).
constexpr std::string_view kSignBlobPayload = "dGVzdA==";

constexpr std::string_view kEncodeSlashesInput = "dir/a/../b?x=1#f%20";
// Percent-encoded form of `kEncodeSlashesInput`.
constexpr std::string_view kEncodeSlashesEncoded =
    "dir%2Fa%2F..%2Fb%3Fx%3D1%23f%2520";

Matcher<RestRequest const&> RequestHasPath(std::string const& expected_path) {
  return ResultOf(
      "request path", [](RestRequest const& r) { return r.path(); },
      Eq(expected_path));
}

void ExpectHttpCallWithPath(StrictMock<MockRestClient>& mock, HttpVerb verb,
                            std::string const& expected_path) {
  switch (verb) {
    case HttpVerb::kGet:
      EXPECT_CALL(mock, Get(_, RequestHasPath(expected_path)))
          .WillOnce(Return(PermanentError()));
      break;
    case HttpVerb::kDelete:
      EXPECT_CALL(mock, Delete(_, RequestHasPath(expected_path)))
          .WillOnce(Return(PermanentError()));
      break;
    case HttpVerb::kPut:
      EXPECT_CALL(mock, Put(_, RequestHasPath(expected_path), _))
          .WillOnce(Return(PermanentError()));
      break;
    case HttpVerb::kPatch:
      EXPECT_CALL(mock, Patch(_, RequestHasPath(expected_path), _))
          .WillOnce(Return(PermanentError()));
      break;
    case HttpVerb::kPostSpan:
      EXPECT_CALL(mock,
                  Post(_, RequestHasPath(expected_path), ExpectedPayload()))
          .WillOnce(Return(PermanentError()));
      break;
    case HttpVerb::kPostForm:
      EXPECT_CALL(
          mock,
          Post(_, RequestHasPath(expected_path),
               An<std::vector<std::pair<std::string, std::string>> const&>()))
          .WillOnce(Return(PermanentError()));
      break;
  }
}

constexpr std::string_view kUploadEndpoint = "https://storage.googleapis.com";
constexpr std::string_view kUploadSession =
    "https://storage.googleapis.com/upload/storage/v1/b/test-bucket/o"
    "?uploadType=resumable&upload_id=test-only-upload-id";
// A relative session path, valid for every endpoint in the session URL cases.
constexpr std::string_view kRelativeUploadSession =
    "upload/test-only-upload-id";

std::unique_ptr<rest_internal::RestResponse> MakeUploadResponse(
    HttpStatusCode code, std::multimap<std::string, std::string> headers,
    std::string payload) {
  auto mock_response = std::make_unique<MockRestResponse>();
  EXPECT_CALL(*mock_response, StatusCode).WillRepeatedly(Return(code));
  EXPECT_CALL(*mock_response, Headers)
      .WillRepeatedly(Return(std::move(headers)));
  // The payload is not read when the response headers are rejected.
  EXPECT_CALL(std::move(*mock_response), ExtractPayload)
      .Times(AtMost(1))
      .WillRepeatedly([payload = std::move(payload)] {
        return MakeMockHttpPayloadSuccess(payload);
      });
  return mock_response;
}

// The error for an HTTP 308 that is not accepted as upload progress. The
// message is fixed, so it has no text from the response.
Matcher<Status const&> RejectedUploadResponse() {
  return AllOf(StatusIs(StatusCode::kFailedPrecondition,
                        "Received HTTP status code: 308"),
               ResultOf(
                   "error metadata",
                   [](Status const& s) { return s.error_info().metadata(); },
                   UnorderedElementsAre(Pair("http_status_code", "308"))));
}

// Same error after `StorageConnectionImpl` wraps it with retry metadata.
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

/// @test An HTTP 308 whose Location is outside the configured endpoint is an
/// error for status queries and chunk uploads, even with a valid Range.
TEST_P(MismatchedSessionUrlOriginTest, UploadResponseRejectsLocation) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).Times(2).WillRepeatedly([&] {
    return MakeUploadResponse(
        HttpStatusCode::kResumeIncomplete,
        {{"location", GetParam().url}, {"range", "bytes=0-99"}}, std::string{});
  });
  auto tested = std::make_unique<RestStub>(GetParam().options, mock, mock);
  RestContext context = TestContext();
  StatusOr<QueryResumableUploadResponse> query = tested->QueryResumableUpload(
      context, TestOptions(),
      QueryResumableUploadRequest(std::string(kRelativeUploadSession)));
  EXPECT_THAT(query.status(), RejectedUploadResponse());

  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> upload = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest(std::string(kRelativeUploadSession), 0, {{payload}},
                         std::make_shared<NoOpHashFunction>()));
  EXPECT_THAT(upload.status(), RejectedUploadResponse());
}

/// @test An HTTP 308 whose Location is on the configured endpoint reports its
/// Range as upload progress.
TEST_P(MatchingSessionUrlOriginTest, UploadResponseAcceptsLocation) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).Times(2).WillRepeatedly([&] {
    return MakeUploadResponse(
        HttpStatusCode::kResumeIncomplete,
        {{"location", GetParam().session_url}, {"range", "bytes=0-99"}},
        std::string{});
  });
  auto tested = std::make_unique<RestStub>(GetParam().options, mock, mock);
  RestContext context = TestContext();
  StatusOr<QueryResumableUploadResponse> query = tested->QueryResumableUpload(
      context, TestOptions(),
      QueryResumableUploadRequest(std::string(kRelativeUploadSession)));
  ASSERT_THAT(query, IsOk());
  EXPECT_EQ(CommittedSize(query), 100);

  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> upload = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest(std::string(kRelativeUploadSession), 0, {{payload}},
                         std::make_shared<NoOpHashFunction>()));
  ASSERT_THAT(upload, IsOk());
  EXPECT_EQ(CommittedSize(upload), 100);
}

struct UploadEndpointEnvCase {
  std::string case_name;
  std::optional<std::string> emulator;
  std::optional<std::string> testbench;
  std::optional<std::string> accepted_location;
  std::string rejected_location;
};

class UploadResponseEndpointEnvTest
    : public ::testing::TestWithParam<UploadEndpointEnvCase> {};

/// @test The endpoint set through the environment decides which Location
/// values an HTTP 308 may carry, and the decision is fixed at construction.
TEST_P(UploadResponseEndpointEnvTest, EnvironmentEndpointDecidesLocation) {
  testing_util::ScopedEnvironment emulator_env(
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", GetParam().emulator);
  testing_util::ScopedEnvironment testbench_env(
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", GetParam().testbench);
  auto mock = std::make_shared<MockRestClient>();
  std::string const payload(100, 'A');
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)), mock,
      mock);
  // Changing the environment after construction must not alter validation.
  testing_util::ScopedEnvironment updated_emulator(
      "CLOUD_STORAGE_EMULATOR_ENDPOINT", "http://localhost:9999");
  testing_util::ScopedEnvironment updated_testbench(
      "CLOUD_STORAGE_TESTBENCH_ENDPOINT", std::nullopt);

  RestContext context = TestContext();
  if (GetParam().accepted_location.has_value()) {
    EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
        .Times(2)
        .WillRepeatedly([&] {
          return MakeUploadResponse(
              HttpStatusCode::kResumeIncomplete,
              {{"location", *GetParam().accepted_location},
               {"range", "bytes=0-99"}},
              std::string{});
        });
    StatusOr<QueryResumableUploadResponse> query = tested->QueryResumableUpload(
        context, TestOptions(),
        QueryResumableUploadRequest(std::string(kRelativeUploadSession)));
    ASSERT_THAT(query, IsOk());
    EXPECT_EQ(CommittedSize(query), 100);
    StatusOr<QueryResumableUploadResponse> upload = tested->UploadChunk(
        context, TestOptions(),
        UploadChunkRequest(std::string(kRelativeUploadSession), 0, {{payload}},
                           std::make_shared<NoOpHashFunction>()));
    ASSERT_THAT(upload, IsOk());
    EXPECT_EQ(CommittedSize(upload), 100);
  }

  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).Times(2).WillRepeatedly([&] {
    return MakeUploadResponse(
        HttpStatusCode::kResumeIncomplete,
        {{"location", GetParam().rejected_location}, {"range", "bytes=0-99"}},
        std::string{});
  });
  StatusOr<QueryResumableUploadResponse> query_rejected =
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(std::string(kRelativeUploadSession)));
  EXPECT_THAT(query_rejected.status(), RejectedUploadResponse());
  StatusOr<QueryResumableUploadResponse> upload_rejected = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest(std::string(kRelativeUploadSession), 0, {{payload}},
                         std::make_shared<NoOpHashFunction>()));
  EXPECT_THAT(upload_rejected.status(), RejectedUploadResponse());
}

std::vector<UploadEndpointEnvCase> MakeUploadEndpointEnvCases() {
  std::vector<UploadEndpointEnvCase> cases{
      {"Emulator", "http://localhost:9000", std::nullopt,
       "http://localhost:9000/upload", "https://storage.googleapis.com/upload"},
      {"SchemelessEmulator", "localhost:9000", std::nullopt,
       "http://localhost:9000/upload", "https://localhost:9000/upload"},
      {"Testbench", std::nullopt, "http://localhost:9100",
       "http://localhost:9100/upload", "https://storage.googleapis.com/upload"},
      {"EmulatorBeforeTestbench", "http://localhost:9000",
       "http://localhost:9100", "http://localhost:9000/upload",
       "http://localhost:9100/upload"},
  };
#ifndef _WIN32
  // Windows _putenv_s(name, "") unsets the variable instead of setting it to an
  // empty string.
  cases.push_back(
      UploadEndpointEnvCase{"EmptyEmulator", "", std::nullopt, std::nullopt,
                            "https://storage.googleapis.com/upload"});
#endif
  return cases;
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, UploadResponseEndpointEnvTest,
    ::testing::ValuesIn(MakeUploadEndpointEnvCases()),
    [](::testing::TestParamInfo<UploadEndpointEnvCase> const& info) {
      return info.param.case_name;
    });

struct UploadUniverseDomainCase {
  std::string case_name;
  std::optional<std::string> env_value;
  Options options;
  std::string accepted_location;
  std::string rejected_location;
};

class UploadResponseUniverseDomainTest
    : public ::testing::TestWithParam<UploadUniverseDomainCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test Universe domain options and environment variables resolve the
/// endpoint origin used to check HTTP 308 Location headers.
TEST_P(UploadResponseUniverseDomainTest, UniverseDomainDecidesLocation) {
  testing_util::ScopedEnvironment ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                         GetParam().env_value);
  Options const resolved = DefaultOptions(GetParam().options);
  auto mock = std::make_shared<MockRestClient>();
  std::string const payload(100, 'A');
  auto tested = std::make_unique<RestStub>(resolved, mock, mock);
  RestContext context = TestContext();

  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).Times(2).WillRepeatedly([&] {
    return MakeUploadResponse(
        HttpStatusCode::kResumeIncomplete,
        {{"location", GetParam().accepted_location}, {"range", "bytes=0-99"}},
        std::string{});
  });
  StatusOr<QueryResumableUploadResponse> query_ok =
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(std::string(kRelativeUploadSession)));
  ASSERT_THAT(query_ok, IsOk());
  EXPECT_EQ(CommittedSize(query_ok), 100);
  StatusOr<QueryResumableUploadResponse> upload_ok = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest(std::string(kRelativeUploadSession), 0, {{payload}},
                         std::make_shared<NoOpHashFunction>()));
  ASSERT_THAT(upload_ok, IsOk());
  EXPECT_EQ(CommittedSize(upload_ok), 100);

  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).Times(2).WillRepeatedly([&] {
    return MakeUploadResponse(
        HttpStatusCode::kResumeIncomplete,
        {{"location", GetParam().rejected_location}, {"range", "bytes=0-99"}},
        std::string{});
  });
  StatusOr<QueryResumableUploadResponse> query_rejected =
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(std::string(kRelativeUploadSession)));
  EXPECT_THAT(query_rejected.status(), RejectedUploadResponse());
  StatusOr<QueryResumableUploadResponse> upload_rejected = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest(std::string(kRelativeUploadSession), 0, {{payload}},
                         std::make_shared<NoOpHashFunction>()));
  EXPECT_THAT(upload_rejected.status(), RejectedUploadResponse());
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, UploadResponseUniverseDomainTest,
    ::testing::Values(
        UploadUniverseDomainCase{
            "OptionOnly", std::nullopt,
            Options{}.set<google::cloud::internal::UniverseDomainOption>(
                "my-ud.net"),
            "https://storage.my-ud.net/upload",
            "https://storage.googleapis.com/upload"},
        UploadUniverseDomainCase{"EnvUnsetDefault", std::nullopt, Options{},
                                 "https://storage.googleapis.com/upload",
                                 "https://storage.my-ud.net/upload"},
        UploadUniverseDomainCase{
            "EnvEmptyUsesOption", "",
            Options{}.set<google::cloud::internal::UniverseDomainOption>(
                "my-ud.net"),
            "https://storage.my-ud.net/upload",
            "https://storage.googleapis.com/upload"},
        UploadUniverseDomainCase{
            "EnvOverridesOption", "env-ud.net",
            Options{}.set<google::cloud::internal::UniverseDomainOption>(
                "opt-ud.net"),
            "https://storage.env-ud.net/upload",
            "https://storage.opt-ud.net/upload"},
        UploadUniverseDomainCase{
            "ExplicitEndpointOverridesEnv", "env-ud.net",
            Options{}.set<RestEndpointOption>("https://custom-storage.example"),
            "https://custom-storage.example/upload",
            "https://storage.env-ud.net/upload"}),
    [](::testing::TestParamInfo<UploadUniverseDomainCase> const& info) {
      return info.param.case_name;
    });

struct UploadResponseRejectedBeforePayloadCase {
  std::string case_name;
  bool status_query;
  std::uint64_t offset;
  std::size_t payload_size;
  bool last_chunk;
  std::multimap<std::string, std::string> headers;
};

class UploadResponseRejectedBeforePayloadTest
    : public ::testing::TestWithParam<UploadResponseRejectedBeforePayloadCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test An HTTP 308 rejected on its headers is turned into a permanent error
/// without reading the response payload.
TEST_P(UploadResponseRejectedBeforePayloadTest, RejectsWithoutReadingPayload) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce([&]() -> std::unique_ptr<rest_internal::RestResponse> {
        auto mock_response = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*mock_response, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kResumeIncomplete));
        EXPECT_CALL(*mock_response, Headers)
            .WillRepeatedly(Return(GetParam().headers));
        ON_CALL(std::move(*mock_response), ExtractPayload).WillByDefault([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, HasUnreadData).WillRepeatedly(Return(true));
          EXPECT_CALL(*payload, Read).WillRepeatedly(Return(TransientError()));
          return payload;
        });
        EXPECT_CALL(std::move(*mock_response), ExtractPayload).Times(0);
        return mock_response;
      });
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)), mock,
      mock);
  RestContext context = TestContext();
  if (GetParam().status_query) {
    StatusOr<QueryResumableUploadResponse> response =
        tested->QueryResumableUpload(
            context, TestOptions(),
            QueryResumableUploadRequest(std::string(kUploadSession)));
    EXPECT_THAT(response.status(), RejectedUploadResponse());
    return;
  }
  std::string const payload(GetParam().payload_size, 'A');
  UploadChunkRequest const request =
      GetParam().last_chunk
          ? UploadChunkRequest(
                std::string(kUploadSession), GetParam().offset, {{payload}},
                std::make_shared<NoOpHashFunction>(), HashValues{})
          : UploadChunkRequest(std::string(kUploadSession), GetParam().offset,
                               {{payload}},
                               std::make_shared<NoOpHashFunction>());
  StatusOr<QueryResumableUploadResponse> response =
      tested->UploadChunk(context, TestOptions(), request);
  EXPECT_THAT(response.status(), RejectedUploadResponse());
}

INSTANTIATE_TEST_SUITE_P(
    RestStubUploadTest, UploadResponseRejectedBeforePayloadTest,
    ::testing::Values(
        UploadResponseRejectedBeforePayloadCase{
            "DisallowedLocationWithMalformedRange",
            false,
            0,
            100,
            false,
            {{"location", "https://other.example/upload?marker=url-marker"},
             {"range", "bytes=0-not-a-number"}}},
        UploadResponseRejectedBeforePayloadCase{
            "DisallowedLocationOnStatusQuery",
            true,
            0,
            0,
            false,
            {{"location", "https://other.example/upload?marker=url-marker"}}},
        UploadResponseRejectedBeforePayloadCase{
            "EmptyFinalize", false, 1000, 0, true, {{"range", "bytes=0-999"}}},
        UploadResponseRejectedBeforePayloadCase{
            "LastChunkNoRange", false, 1000, 100, true, {}},
        UploadResponseRejectedBeforePayloadCase{
            "NoRangeWithLocation",
            false,
            1000,
            100,
            false,
            {{"location", std::string(kUploadSession)}}},
        UploadResponseRejectedBeforePayloadCase{"UnchangedOffset",
                                                false,
                                                1000,
                                                100,
                                                false,
                                                {{"range", "bytes=0-999"}}},
        UploadResponseRejectedBeforePayloadCase{"LastChunkPastTotalSize",
                                                false,
                                                1000,
                                                100,
                                                true,
                                                {{"range", "bytes=0-1100"}}}),
    [](::testing::TestParamInfo<UploadResponseRejectedBeforePayloadCase> const&
           info) { return info.param.case_name; });

struct UploadResponseAcceptedDrainsPayloadCase {
  std::string case_name;
  bool status_query;
  std::multimap<std::string, std::string> headers;
};

class UploadResponseAcceptedDrainsPayloadTest
    : public ::testing::TestWithParam<UploadResponseAcceptedDrainsPayloadCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test An accepted HTTP 308 drains its response payload and propagates a
/// payload read failure rather than returning progress.
TEST_P(UploadResponseAcceptedDrainsPayloadTest, PropagatesPayloadReadError) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _))
      .WillOnce([&]() -> std::unique_ptr<rest_internal::RestResponse> {
        auto mock_response = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*mock_response, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kResumeIncomplete));
        EXPECT_CALL(*mock_response, Headers)
            .WillRepeatedly(Return(GetParam().headers));
        EXPECT_CALL(std::move(*mock_response), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, HasUnreadData).WillRepeatedly(Return(true));
          EXPECT_CALL(*payload, Read).WillRepeatedly(Return(TransientError()));
          return payload;
        });
        return mock_response;
      });
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)), mock,
      mock);
  RestContext context = TestContext();
  if (GetParam().status_query) {
    StatusOr<QueryResumableUploadResponse> response =
        tested->QueryResumableUpload(
            context, TestOptions(),
            QueryResumableUploadRequest(std::string(kUploadSession)));
    EXPECT_THAT(response,
                StatusIs(TransientError().code(), TransientError().message()));
    return;
  }
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> response = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest(std::string(kUploadSession), 1000, {{payload}},
                         std::make_shared<NoOpHashFunction>()));
  EXPECT_THAT(response,
              StatusIs(TransientError().code(), TransientError().message()));
}

INSTANTIATE_TEST_SUITE_P(
    RestStubUploadTest, UploadResponseAcceptedDrainsPayloadTest,
    ::testing::Values(
        UploadResponseAcceptedDrainsPayloadCase{
            "ChunkAdvancingRange", false, {{"range", "bytes=0-1049"}}},
        UploadResponseAcceptedDrainsPayloadCase{"ChunkMissingRange", false, {}},
        UploadResponseAcceptedDrainsPayloadCase{
            "StatusQuery", true, {{"range", "bytes=0-1049"}}}),
    [](::testing::TestParamInfo<UploadResponseAcceptedDrainsPayloadCase> const&
           info) { return info.param.case_name; });

struct UploadResponseLocationsCase {
  std::string case_name;
  std::vector<std::string> locations;
  StatusCode code;
  std::optional<std::uint64_t> committed_size;
};

class UploadResponseLocationsTest
    : public ::testing::TestWithParam<UploadResponseLocationsCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test Every Location value in an HTTP 308 is checked, and a value on the
/// configured endpoint does not change the reported progress.
TEST_P(UploadResponseLocationsTest, ChecksEachLocation) {
  std::multimap<std::string, std::string> headers{{"range", "bytes=0-99"}};
  for (std::string const& location : GetParam().locations) {
    headers.emplace("location", location);
  }
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).Times(2).WillRepeatedly([&] {
    return MakeUploadResponse(HttpStatusCode::kResumeIncomplete, headers,
                              std::string{});
  });
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)), mock,
      mock);
  RestContext context = TestContext();
  StatusOr<QueryResumableUploadResponse> query = tested->QueryResumableUpload(
      context, TestOptions(),
      QueryResumableUploadRequest(std::string(kUploadSession)));
  EXPECT_THAT(query, StatusIs(GetParam().code));
  EXPECT_EQ(CommittedSize(query), GetParam().committed_size);

  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> upload = tested->UploadChunk(
      context, TestOptions(),
      UploadChunkRequest(std::string(kUploadSession), 0, {{payload}},
                         std::make_shared<NoOpHashFunction>()));
  EXPECT_THAT(upload, StatusIs(GetParam().code));
  EXPECT_EQ(CommittedSize(upload), GetParam().committed_size);
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, UploadResponseLocationsTest,
    ::testing::Values(
        UploadResponseLocationsCase{
            "SessionUrl", {std::string(kUploadSession)}, StatusCode::kOk, 100},
        UploadResponseLocationsCase{
            "SessionUrlTwice",
            {std::string(kUploadSession), std::string(kUploadSession)},
            StatusCode::kOk,
            100},
        UploadResponseLocationsCase{"OtherPathOnEndpoint",
                                    {"https://storage.googleapis.com/other"},
                                    StatusCode::kOk,
                                    100},
        UploadResponseLocationsCase{"Empty", {""}, StatusCode::kOk, 100},
        UploadResponseLocationsCase{
            "OnEndpointThenOffEndpoint",
            {std::string(kUploadSession), "https://other.example/upload"},
            StatusCode::kFailedPrecondition,
            std::nullopt},
        UploadResponseLocationsCase{
            "OffEndpointThenOnEndpoint",
            {"https://other.example/upload", std::string(kUploadSession)},
            StatusCode::kFailedPrecondition,
            std::nullopt}),
    [](::testing::TestParamInfo<UploadResponseLocationsCase> const& info) {
      return info.param.case_name;
    });

struct UploadChunkResponseCase {
  std::string case_name;
  HttpStatusCode http_code;
  std::uint64_t offset;
  std::size_t payload_size;
  bool last_chunk;
  std::multimap<std::string, std::string> headers;
  StatusCode code;
  std::optional<std::uint64_t> committed_size;
};

class UploadChunkResponseTest
    : public ::testing::TestWithParam<UploadChunkResponseCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test The reply to a chunk upload is accepted as progress only when it is
/// consistent with the bytes that the request sent.
TEST_P(UploadChunkResponseTest, ChecksReportedProgress) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).WillOnce([&] {
    return MakeUploadResponse(GetParam().http_code, GetParam().headers,
                              std::string{});
  });
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)), mock,
      mock);
  RestContext context = TestContext();
  std::string const payload(GetParam().payload_size, 'A');
  UploadChunkRequest const request =
      GetParam().last_chunk
          ? UploadChunkRequest(
                std::string(kUploadSession), GetParam().offset, {{payload}},
                std::make_shared<NoOpHashFunction>(), HashValues{})
          : UploadChunkRequest(std::string(kUploadSession), GetParam().offset,
                               {{payload}},
                               std::make_shared<NoOpHashFunction>());
  StatusOr<QueryResumableUploadResponse> response =
      tested->UploadChunk(context, TestOptions(), request);
  EXPECT_THAT(response, StatusIs(GetParam().code));
  EXPECT_EQ(CommittedSize(response), GetParam().committed_size);
}

// Unless noted, each case sends bytes [1000, 1100). A `Range` of `bytes=0-N`
// reports N + 1 committed bytes.
INSTANTIATE_TEST_SUITE_P(
    RestStubTest, UploadChunkResponseTest,
    ::testing::Values(
        UploadChunkResponseCase{"NoRangeNoLocation",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {},
                                StatusCode::kOk,
                                std::nullopt},
        UploadChunkResponseCase{"NoRangeWithLocation",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"location", std::string(kUploadSession)}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"NoRangeWithEmptyLocation",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"location", ""}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"RequestOffset",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-999"}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"RequestOffsetWithLocation",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-999"},
                                 {"location", std::string(kUploadSession)}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"RequestOffsetOnLastChunk",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                true,
                                {{"range", "bytes=0-999"}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"BeforeRequestOffset",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-499"}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"OneByte",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-1000"}},
                                StatusCode::kOk,
                                1001},
        UploadChunkResponseCase{"AllButOneByte",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-1098"}},
                                StatusCode::kOk,
                                1099},
        UploadChunkResponseCase{"AllBytes",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-1099"}},
                                StatusCode::kOk,
                                1100},
        // A size past the request is left to the upload loop's bounds check.
        UploadChunkResponseCase{"PastRequest",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-1999"}},
                                StatusCode::kOk,
                                2000},
        // `INT64_MAX - 1` as the last byte, the largest non-clamped value.
        UploadChunkResponseCase{"LargestSize",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-9223372036854775806"}},
                                StatusCode::kOk,
                                9223372036854775807ULL},
        // `INT64_MAX`, `UINT64_MAX`, and larger decimals clamp to `INT64_MAX`
        // in `std::strtoll`, yielding `INT64_MAX + 1` as `uint64_t` for the
        // upload loop's bounds check to reject.
        UploadChunkResponseCase{"RangeSignedMax",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-9223372036854775807"}},
                                StatusCode::kOk,
                                9223372036854775808ULL},
        UploadChunkResponseCase{"RangeUnsignedMax",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-18446744073709551615"}},
                                StatusCode::kOk,
                                9223372036854775808ULL},
        UploadChunkResponseCase{"RangeOversizedDecimal",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-99999999999999999999999"}},
                                StatusCode::kOk,
                                9223372036854775808ULL},
        UploadChunkResponseCase{"LastChunkNoRange",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                true,
                                {},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"LastChunkPartial",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                true,
                                {{"range", "bytes=0-1049"}},
                                StatusCode::kOk,
                                1050},
        UploadChunkResponseCase{"LastChunkAllBytes",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                true,
                                {{"range", "bytes=0-1099"}},
                                StatusCode::kOk,
                                1100},
        UploadChunkResponseCase{"LastChunkPastTotalSize",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                true,
                                {{"range", "bytes=0-1100"}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"FinalizeNoRange",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                0,
                                true,
                                {},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"FinalizeAllBytes",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                0,
                                true,
                                {{"range", "bytes=0-999"}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"FinalizeEmptyObject",
                                HttpStatusCode::kResumeIncomplete,
                                0,
                                0,
                                true,
                                {},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"FinalizeInvalidRange",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                0,
                                true,
                                {{"range", "bytes=0-abcd"}},
                                StatusCode::kFailedPrecondition,
                                std::nullopt},
        UploadChunkResponseCase{"RangeNotANumber",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-abcd"}},
                                StatusCode::kInternal,
                                std::nullopt},
        UploadChunkResponseCase{"RangeNegative",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0--7"}},
                                StatusCode::kInternal,
                                std::nullopt},
        UploadChunkResponseCase{"RangeEmpty",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", ""}},
                                StatusCode::kInternal,
                                std::nullopt},
        UploadChunkResponseCase{"RangeWithoutUnits",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                100,
                                false,
                                {{"range", "unknown"}},
                                StatusCode::kInternal,
                                std::nullopt},
        // Only an HTTP 308 is checked against the request.
        UploadChunkResponseCase{"OkStatusRequestOffset",
                                HttpStatusCode::kOk,
                                1000,
                                100,
                                false,
                                {{"range", "bytes=0-999"}},
                                StatusCode::kOk,
                                1000},
        // A request with no data cannot move the committed size.
        UploadChunkResponseCase{"NoDataRequestOffset",
                                HttpStatusCode::kResumeIncomplete,
                                1000,
                                0,
                                false,
                                {{"range", "bytes=0-999"}},
                                StatusCode::kOk,
                                1000}),
    [](::testing::TestParamInfo<UploadChunkResponseCase> const& info) {
      return info.param.case_name;
    });

struct UploadStatusResponseCase {
  std::string case_name;
  std::multimap<std::string, std::string> headers;
  StatusCode code;
  std::optional<std::uint64_t> committed_size;
};

class UploadStatusResponseTest
    : public ::testing::TestWithParam<UploadStatusResponseCase> {
 private:
  UploadSessionUrlEnvScope env_scope_;
};

/// @test An HTTP 308 reply to a status query reports the committed size from
/// its Range, with or without a Location on the configured endpoint.
TEST_P(UploadStatusResponseTest, ReportsCommittedSize) {
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(ExpectedContext(), _, _)).WillOnce([&] {
    return MakeUploadResponse(HttpStatusCode::kResumeIncomplete,
                              GetParam().headers, std::string{});
  });
  auto tested = std::make_unique<RestStub>(
      Options{}.set<RestEndpointOption>(std::string(kUploadEndpoint)), mock,
      mock);
  RestContext context = TestContext();
  StatusOr<QueryResumableUploadResponse> response =
      tested->QueryResumableUpload(
          context, TestOptions(),
          QueryResumableUploadRequest(std::string(kUploadSession)));
  EXPECT_THAT(response, StatusIs(GetParam().code));
  EXPECT_EQ(CommittedSize(response), GetParam().committed_size);
}

INSTANTIATE_TEST_SUITE_P(
    RestStubTest, UploadStatusResponseTest,
    ::testing::Values(
        UploadStatusResponseCase{"NoRange", {}, StatusCode::kOk, std::nullopt},
        UploadStatusResponseCase{
            "Range", {{"range", "bytes=0-99"}}, StatusCode::kOk, 100},
        UploadStatusResponseCase{"NoRangeWithLocation",
                                 {{"location", std::string(kUploadSession)}},
                                 StatusCode::kOk,
                                 std::nullopt},
        UploadStatusResponseCase{"RangeNotANumber",
                                 {{"range", "bytes=0-abcd"}},
                                 StatusCode::kInternal,
                                 std::nullopt}),
    [](::testing::TestParamInfo<UploadStatusResponseCase> const& info) {
      return info.param.case_name;
    });

Options UploadTestPolicies() {
  using ms = std::chrono::milliseconds;
  return Options{}
      .set<RetryPolicyOption>(LimitedErrorCountRetryPolicy(2).clone())
      .set<BackoffPolicyOption>(
          ExponentialBackoffPolicy(ms(1), ms(2), 2).clone())
      .set<IdempotencyPolicyOption>(AlwaysRetryIdempotencyPolicy{}.clone());
}

std::shared_ptr<StorageConnectionImpl> MakeUploadConnection(
    std::shared_ptr<MockRestClient> const& mock) {
  Options const options =
      DefaultOptions(UploadTestPolicies().set<RestEndpointOption>(
          std::string(kUploadEndpoint)));
  return StorageConnectionImpl::Create(
      std::make_unique<RestStub>(options, mock, mock), options);
}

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
      MakeUploadConnection(mock);
  google::cloud::internal::OptionsSpan const span(UploadTestPolicies());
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
      MakeUploadConnection(mock);
  google::cloud::internal::OptionsSpan const span(UploadTestPolicies());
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
      MakeUploadConnection(mock);
  google::cloud::internal::OptionsSpan const span(UploadTestPolicies());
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
      MakeUploadConnection(mock);
  google::cloud::internal::OptionsSpan const span(UploadTestPolicies());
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
/// upload loop's bounds check without retrying.
TEST(RestStubUploadTest, LargeRangeRejectedByBoundsCheck) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  EXPECT_CALL(*mock, Put(_, RequestHasContentRange("bytes 0-99/*"), _))
      .WillOnce([] {
        return MakeUploadResponse(HttpStatusCode::kResumeIncomplete,
                                  {{"range", "bytes=0-9223372036854775807"}},
                                  std::string{});
      });

  std::shared_ptr<StorageConnectionImpl> connection =
      MakeUploadConnection(mock);
  google::cloud::internal::OptionsSpan const span(UploadTestPolicies());
  std::string const payload(100, 'A');
  StatusOr<QueryResumableUploadResponse> response = connection->UploadChunk(
      UploadChunkRequest(std::string(kUploadSession), 0, {{payload}},
                         CreateNullHashFunction()));
  EXPECT_THAT(response,
              StatusIs(StatusCode::kInternal, HasSubstr("no more than")));
}

/// @test Writing through ObjectWriteStream propagates a rejected HTTP 308 from
/// the upload without sending a status query.
TEST(RestStubUploadTest, WriteObjectStreamPropagatesRejectedUploadResponse) {
  UploadSessionUrlEnvScope env_scope;
  auto mock = std::make_shared<MockRestClient>();
  {
    ::testing::InSequence sequence;
    EXPECT_CALL(*mock, Post(_, _, ExpectedPayload())).WillOnce([] {
      return MakeLocationResponse(std::string(kUploadSession));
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
      MakeUploadConnection(mock);
  Client client = ClientImplDetails::CreateClient(connection);
  google::cloud::internal::OptionsSpan const span(UploadTestPolicies());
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
      return MakeLocationResponse(std::string(kUploadSession));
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
      MakeUploadConnection(mock);
  Client client = ClientImplDetails::CreateClient(connection);
  google::cloud::internal::OptionsSpan const span(UploadTestPolicies());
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

/// @test An HTTP 308 with a Range and a Location on the configured endpoint is
/// accepted as upload progress.
TEST(LoopbackUploadTest, ProgressWithLocationOnEndpoint) {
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
/// Location matches the configured endpoint.
TEST(LoopbackUploadTest, StartUploadMissingAndMatchingLocation) {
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

struct SingleSegmentSiteCase {
  std::string name;
  HttpVerb verb;
  std::string standard_value;
  std::string expected_standard_path;
  std::function<Status(RestStub&, RestContext&, Options const&,
                       std::string const&)>
      invoke;
};

void PrintTo(SingleSegmentSiteCase const& site, std::ostream* os) {
  *os << site.name;
}

std::string SingleSegmentSiteName(
    ::testing::TestParamInfo<SingleSegmentSiteCase> const& info) {
  return info.param.name;
}

std::vector<SingleSegmentSiteCase> AllSingleSegmentSites() {
  return {
      {"ListBuckets_ApiVersion", HttpVerb::kGet, "vTest", "storage/vTest/b",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .ListBuckets(c, Options(o).set<TargetApiVersionOption>(v),
                          ListBucketsRequest("my-project"))
             .status();
       }},
      {"CreateBucket_ApiVersion", HttpVerb::kPostSpan, "vTest",
       "storage/vTest/b",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CreateBucket(c, Options(o).set<TargetApiVersionOption>(v),
                           CreateBucketRequest("my-project", BucketMetadata()))
             .status();
       }},
      {"GetBucketMetadata_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.GetBucketMetadata(c, o, GetBucketMetadataRequest(v)).status();
       }},
      {"DeleteBucket_Bucket", HttpVerb::kDelete, "my-bucket",
       "storage/vTest/b/my-bucket",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.DeleteBucket(c, o, DeleteBucketRequest(v)).status();
       }},
      {"UpdateBucket_MetadataName", HttpVerb::kPut, "my-bucket",
       "storage/vTest/b/my-bucket",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateBucket(c, o,
                           UpdateBucketRequest(BucketMetadata().set_name(v)))
             .status();
       }},
      {"PatchBucket_Bucket", HttpVerb::kPatch, "my-bucket",
       "storage/vTest/b/my-bucket",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchBucket(c, o,
                          PatchBucketRequest(v, BucketMetadataPatchBuilder()))
             .status();
       }},
      {"GetNativeBucketIamPolicy_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/iam",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.GetNativeBucketIamPolicy(c, o, GetBucketIamPolicyRequest(v))
             .status();
       }},
      {"SetNativeBucketIamPolicy_Bucket", HttpVerb::kPut, "my-bucket",
       "storage/vTest/b/my-bucket/iam",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .SetNativeBucketIamPolicy(
                 c, o,
                 SetNativeBucketIamPolicyRequest(
                     v, NativeIamPolicy(std::vector<NativeIamBinding>{})))
             .status();
       }},
      {"TestBucketIamPermissions_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/iam/testPermissions",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .TestBucketIamPermissions(
                 c, o,
                 TestBucketIamPermissionsRequest(v, {"storage.objects.get"}))
             .status();
       }},
      {"LockBucketRetentionPolicy_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "storage/vTest/b/my-bucket/lockRetentionPolicy",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .LockBucketRetentionPolicy(c, o,
                                        LockBucketRetentionPolicyRequest(v, 1))
             .status();
       }},
      {"InsertObjectMediaMultipart_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "upload/storage/vTest/b/my-bucket/o",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         InsertObjectMediaRequest request(v, "my-object", "payload");
         // Providing object metadata selects the multipart-upload path.
         request.set_option(WithObjectMetadata(ObjectMetadata()));
         return s.InsertObjectMedia(c, o, request).status();
       }},
      {"InsertObjectMediaSimple_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "upload/storage/vTest/b/my-bucket/o",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         InsertObjectMediaRequest request(v, "my-object", "payload");
         // Disabling checksum validation selects the simple-upload path.
         Options const simple_options =
             Options(o).set<UploadChecksumValidationOption>(
                 ChecksumAlgorithm::kNone);
         return s.InsertObjectMedia(c, simple_options, request).status();
       }},
      {"CopyObject_SourceBucket", HttpVerb::kPostSpan, "src-bucket",
       "storage/vTest/b/src-bucket/o/dir%2Fsrc.txt/copyTo/b/dst-bucket/o/"
       "dir%2Fdst.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CopyObject(c, o,
                         CopyObjectRequest(v, "dir/src.txt", "dst-bucket",
                                           "dir/dst.txt"))
             .status();
       }},
      {"CopyObject_DestinationBucket", HttpVerb::kPostSpan, "dst-bucket",
       "storage/vTest/b/src-bucket/o/dir%2Fsrc.txt/copyTo/b/dst-bucket/o/"
       "dir%2Fdst.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CopyObject(c, o,
                         CopyObjectRequest("src-bucket", "dir/src.txt", v,
                                           "dir/dst.txt"))
             .status();
       }},
      {"GetObjectMetadata_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .GetObjectMetadata(c, o,
                                GetObjectMetadataRequest(v, "dir/file.txt"))
             .status();
       }},
      {"ReadObject_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ReadObject(c, o, ReadObjectRangeRequest(v, "dir/file.txt"))
             .status();
       }},
      {"ListObjects_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/o",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ListObjects(c, o, ListObjectsRequest(v)).status();
       }},
      {"DeleteObject_Bucket", HttpVerb::kDelete, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.DeleteObject(c, o, DeleteObjectRequest(v, "dir/file.txt"))
             .status();
       }},
      {"UpdateObject_Bucket", HttpVerb::kPut, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateObject(
                 c, o, UpdateObjectRequest(v, "dir/file.txt", ObjectMetadata()))
             .status();
       }},
      {"MoveObject_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Fsrc.txt/moveTo/o/dir%2Fdst.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .MoveObject(c, o,
                         MoveObjectRequest(v, "dir/src.txt", "dir/dst.txt"))
             .status();
       }},
      {"PatchObject_Bucket", HttpVerb::kPatch, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchObject(c, o,
                          PatchObjectRequest(v, "dir/file.txt",
                                             ObjectMetadataPatchBuilder()))
             .status();
       }},
      {"ComposeObject_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/compose",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .ComposeObject(c, o, ComposeObjectRequest(v, {}, "dir/file.txt"))
             .status();
       }},
      {"RewriteObject_SourceBucket", HttpVerb::kPostSpan, "src-bucket",
       "storage/vTest/b/src-bucket/o/dir%2Fsrc.txt/rewriteTo/b/dst-bucket/o/"
       "dir%2Fdst.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .RewriteObject(c, o,
                            RewriteObjectRequest(v, "dir/src.txt", "dst-bucket",
                                                 "dir/dst.txt", ""))
             .status();
       }},
      {"RewriteObject_DestinationBucket", HttpVerb::kPostSpan, "dst-bucket",
       "storage/vTest/b/src-bucket/o/dir%2Fsrc.txt/rewriteTo/b/dst-bucket/o/"
       "dir%2Fdst.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .RewriteObject(c, o,
                            RewriteObjectRequest("src-bucket", "dir/src.txt", v,
                                                 "dir/dst.txt", ""))
             .status();
       }},
      {"RestoreObject_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/restore",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .RestoreObject(c, o, RestoreObjectRequest(v, "dir/file.txt", 42))
             .status();
       }},
      {"CreateResumableUpload_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "upload/storage/vTest/b/my-bucket/o",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CreateResumableUpload(c, o,
                                    ResumableUploadRequest(v, "dir/file.txt"))
             .status();
       }},
      {"ListBucketAcl_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/acl",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ListBucketAcl(c, o, ListBucketAclRequest(v)).status();
       }},
      {"GetBucketAcl_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/acl/user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .GetBucketAcl(c, o,
                           GetBucketAclRequest(v, "user-alice@example.com"))
             .status();
       }},
      {"CreateBucketAcl_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "storage/vTest/b/my-bucket/acl",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CreateBucketAcl(
                 c, o,
                 CreateBucketAclRequest(v, "user-alice@example.com", "READER"))
             .status();
       }},
      {"DeleteBucketAcl_Bucket", HttpVerb::kDelete, "my-bucket",
       "storage/vTest/b/my-bucket/acl/user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .DeleteBucketAcl(
                 c, o, DeleteBucketAclRequest(v, "user-alice@example.com"))
             .status();
       }},
      {"UpdateBucketAcl_Bucket", HttpVerb::kPut, "my-bucket",
       "storage/vTest/b/my-bucket/acl/user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateBucketAcl(
                 c, o,
                 UpdateBucketAclRequest(v, "user-alice@example.com", "READER"))
             .status();
       }},
      {"PatchBucketAcl_Bucket", HttpVerb::kPatch, "my-bucket",
       "storage/vTest/b/my-bucket/acl/user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchBucketAcl(
                 c, o,
                 PatchBucketAclRequest(v, "user-alice@example.com",
                                       BucketAccessControlPatchBuilder()))
             .status();
       }},
      {"ListObjectAcl_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/acl",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ListObjectAcl(c, o, ListObjectAclRequest(v, "dir/file.txt"))
             .status();
       }},
      {"CreateObjectAcl_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/acl",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CreateObjectAcl(
                 c, o,
                 CreateObjectAclRequest(v, "dir/file.txt",
                                        "user-alice@example.com", "READER"))
             .status();
       }},
      {"DeleteObjectAcl_Bucket", HttpVerb::kDelete, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/acl/"
       "user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .DeleteObjectAcl(c, o,
                              DeleteObjectAclRequest(v, "dir/file.txt",
                                                     "user-alice@example.com"))
             .status();
       }},
      {"GetObjectAcl_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/acl/"
       "user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .GetObjectAcl(c, o,
                           GetObjectAclRequest(v, "dir/file.txt",
                                               "user-alice@example.com"))
             .status();
       }},
      {"UpdateObjectAcl_Bucket", HttpVerb::kPut, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/acl/"
       "user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateObjectAcl(
                 c, o,
                 UpdateObjectAclRequest(v, "dir/file.txt",
                                        "user-alice@example.com", "READER"))
             .status();
       }},
      {"PatchObjectAcl_Bucket", HttpVerb::kPatch, "my-bucket",
       "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/acl/"
       "user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchObjectAcl(c, o,
                             PatchObjectAclRequest(
                                 v, "dir/file.txt", "user-alice@example.com",
                                 ObjectAccessControlPatchBuilder()))
             .status();
       }},
      {"ListDefaultObjectAcl_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/defaultObjectAcl",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ListDefaultObjectAcl(c, o, ListDefaultObjectAclRequest(v))
             .status();
       }},
      {"CreateDefaultObjectAcl_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "storage/vTest/b/my-bucket/defaultObjectAcl",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CreateDefaultObjectAcl(c, o,
                                     CreateDefaultObjectAclRequest(
                                         v, "user-alice@example.com", "READER"))
             .status();
       }},
      {"DeleteDefaultObjectAcl_Bucket", HttpVerb::kDelete, "my-bucket",
       "storage/vTest/b/my-bucket/defaultObjectAcl/user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .DeleteDefaultObjectAcl(
                 c, o,
                 DeleteDefaultObjectAclRequest(v, "user-alice@example.com"))
             .status();
       }},
      {"GetDefaultObjectAcl_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/defaultObjectAcl/user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .GetDefaultObjectAcl(
                 c, o, GetDefaultObjectAclRequest(v, "user-alice@example.com"))
             .status();
       }},
      {"UpdateDefaultObjectAcl_Bucket", HttpVerb::kPut, "my-bucket",
       "storage/vTest/b/my-bucket/defaultObjectAcl/user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateDefaultObjectAcl(c, o,
                                     UpdateDefaultObjectAclRequest(
                                         v, "user-alice@example.com", "READER"))
             .status();
       }},
      {"PatchDefaultObjectAcl_Bucket", HttpVerb::kPatch, "my-bucket",
       "storage/vTest/b/my-bucket/defaultObjectAcl/user-alice%40example.com",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchDefaultObjectAcl(c, o,
                                    PatchDefaultObjectAclRequest(
                                        v, "user-alice@example.com",
                                        ObjectAccessControlPatchBuilder()))
             .status();
       }},
      {"GetServiceAccount_ProjectId", HttpVerb::kGet, "my-project",
       "storage/vTest/projects/my-project/serviceAccount",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.GetServiceAccount(c, o, GetProjectServiceAccountRequest(v))
             .status();
       }},
      {"ListHmacKeys_ProjectId", HttpVerb::kGet, "my-project",
       "storage/vTest/projects/my-project/hmacKeys",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ListHmacKeys(c, o, ListHmacKeysRequest(v)).status();
       }},
      {"CreateHmacKey_ProjectId", HttpVerb::kPostForm, "my-project",
       "storage/vTest/projects/my-project/hmacKeys",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.CreateHmacKey(c, o, CreateHmacKeyRequest(v, "sa@example.com"))
             .status();
       }},
      {"DeleteHmacKey_ProjectId", HttpVerb::kDelete, "my-project",
       "storage/vTest/projects/my-project/hmacKeys/GOOG123",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.DeleteHmacKey(c, o, DeleteHmacKeyRequest(v, "GOOG123"))
             .status();
       }},
      {"DeleteHmacKey_AccessId", HttpVerb::kDelete, "GOOG123",
       "storage/vTest/projects/my-project/hmacKeys/GOOG123",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.DeleteHmacKey(c, o, DeleteHmacKeyRequest("my-project", v))
             .status();
       }},
      {"GetHmacKey_ProjectId", HttpVerb::kGet, "my-project",
       "storage/vTest/projects/my-project/hmacKeys/GOOG123",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.GetHmacKey(c, o, GetHmacKeyRequest(v, "GOOG123")).status();
       }},
      {"GetHmacKey_AccessId", HttpVerb::kGet, "GOOG123",
       "storage/vTest/projects/my-project/hmacKeys/GOOG123",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.GetHmacKey(c, o, GetHmacKeyRequest("my-project", v)).status();
       }},
      {"UpdateHmacKey_ProjectId", HttpVerb::kPut, "my-project",
       "storage/vTest/projects/my-project/hmacKeys/GOOG123",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateHmacKey(
                 c, o, UpdateHmacKeyRequest(v, "GOOG123", HmacKeyMetadata()))
             .status();
       }},
      {"UpdateHmacKey_AccessId", HttpVerb::kPut, "GOOG123",
       "storage/vTest/projects/my-project/hmacKeys/GOOG123",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateHmacKey(
                 c, o, UpdateHmacKeyRequest("my-project", v, HmacKeyMetadata()))
             .status();
       }},
      {"SignBlob_ServiceAccount", HttpVerb::kPostSpan,
       "sa@proj.iam.gserviceaccount.com",
       "projects/-/serviceAccounts/sa%40proj.iam.gserviceaccount.com:signBlob",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .SignBlob(c, o,
                       SignBlobRequest(v, std::string(kSignBlobPayload), {}))
             .status();
       }},
      {"ListNotifications_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/notificationConfigs",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ListNotifications(c, o, ListNotificationsRequest(v)).status();
       }},
      {"CreateNotification_Bucket", HttpVerb::kPostSpan, "my-bucket",
       "storage/vTest/b/my-bucket/notificationConfigs",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CreateNotification(
                 c, o, CreateNotificationRequest(v, NotificationMetadata()))
             .status();
       }},
      {"GetNotification_Bucket", HttpVerb::kGet, "my-bucket",
       "storage/vTest/b/my-bucket/notificationConfigs/notif-1",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.GetNotification(c, o, GetNotificationRequest(v, "notif-1"))
             .status();
       }},
      {"GetNotification_NotificationId", HttpVerb::kGet, "notif-1",
       "storage/vTest/b/my-bucket/notificationConfigs/notif-1",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.GetNotification(c, o, GetNotificationRequest("my-bucket", v))
             .status();
       }},
      {"DeleteNotification_Bucket", HttpVerb::kDelete, "my-bucket",
       "storage/vTest/b/my-bucket/notificationConfigs/notif-1",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .DeleteNotification(c, o, DeleteNotificationRequest(v, "notif-1"))
             .status();
       }},
      {"DeleteNotification_NotificationId", HttpVerb::kDelete, "notif-1",
       "storage/vTest/b/my-bucket/notificationConfigs/notif-1",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .DeleteNotification(c, o,
                                 DeleteNotificationRequest("my-bucket", v))
             .status();
       }},
  };
}

class RestStubSingleSegmentPathTest
    : public ::testing::TestWithParam<SingleSegmentSiteCase> {};

/// @test Verify standard inputs across all `RestStub` path sites produce
/// relative request paths without a leading slash.
TEST_P(RestStubSingleSegmentPathTest, StandardInputsProduceRelativePath) {
  SingleSegmentSiteCase const& site = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  ExpectHttpCallWithPath(*mock, site.verb, site.expected_standard_path);
  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Status status =
      site.invoke(stub, context, TestOptions(), site.standard_value);
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

/// @test Verify single-segment `RestStub` path parameters containing `/` return
/// `kInvalidArgument` without issuing an HTTP request.
TEST_P(RestStubSingleSegmentPathTest, RejectsSlashSegment) {
  SingleSegmentSiteCase const& site = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Status status = site.invoke(stub, context, TestOptions(), "segment/extra");
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument));
}

/// @test Verify single-segment `RestStub` path parameters equal to `.` return
/// `kInvalidArgument` without issuing an HTTP request.
TEST_P(RestStubSingleSegmentPathTest, RejectsSingleDotSegment) {
  SingleSegmentSiteCase const& site = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Status status = site.invoke(stub, context, TestOptions(), ".");
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument));
}

/// @test Verify single-segment `RestStub` path parameters equal to `..` return
/// `kInvalidArgument` without issuing an HTTP request.
TEST_P(RestStubSingleSegmentPathTest, RejectsDoubleDotSegment) {
  SingleSegmentSiteCase const& site = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Status status = site.invoke(stub, context, TestOptions(), "..");
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument));
}

INSTANTIATE_TEST_SUITE_P(RestStubPathSites, RestStubSingleSegmentPathTest,
                         ::testing::ValuesIn(AllSingleSegmentSites()),
                         SingleSegmentSiteName);

struct EncodeSlashesSiteCase {
  std::string name;
  HttpVerb verb;
  std::string expected_encoded_path;
  std::function<Status(RestStub&, RestContext&, Options const&,
                       std::string const&)>
      invoke;
};

void PrintTo(EncodeSlashesSiteCase const& site, std::ostream* os) {
  *os << site.name;
}

std::string EncodeSlashesSiteName(
    ::testing::TestParamInfo<EncodeSlashesSiteCase> const& info) {
  return info.param.name;
}

std::vector<EncodeSlashesSiteCase> AllEncodeSlashesSites() {
  std::string const encoded(kEncodeSlashesEncoded);
  return {
      {"CopyObject_SourceObject", HttpVerb::kPostSpan,
       "storage/vTest/b/src-bucket/o/" + encoded +
           "/copyTo/b/dst-bucket/o/dst.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CopyObject(
                 c, o,
                 CopyObjectRequest("src-bucket", v, "dst-bucket", "dst.txt"))
             .status();
       }},
      {"CopyObject_DestinationObject", HttpVerb::kPostSpan,
       "storage/vTest/b/src-bucket/o/src.txt/copyTo/b/dst-bucket/o/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CopyObject(
                 c, o,
                 CopyObjectRequest("src-bucket", "src.txt", "dst-bucket", v))
             .status();
       }},
      {"GetObjectMetadata_Object", HttpVerb::kGet,
       "storage/vTest/b/my-bucket/o/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .GetObjectMetadata(c, o, GetObjectMetadataRequest("my-bucket", v))
             .status();
       }},
      {"ReadObject_Object", HttpVerb::kGet,
       "storage/vTest/b/my-bucket/o/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ReadObject(c, o, ReadObjectRangeRequest("my-bucket", v))
             .status();
       }},
      {"DeleteObject_Object", HttpVerb::kDelete,
       "storage/vTest/b/my-bucket/o/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.DeleteObject(c, o, DeleteObjectRequest("my-bucket", v))
             .status();
       }},
      {"UpdateObject_Object", HttpVerb::kPut,
       "storage/vTest/b/my-bucket/o/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateObject(
                 c, o, UpdateObjectRequest("my-bucket", v, ObjectMetadata()))
             .status();
       }},
      {"MoveObject_SourceObject", HttpVerb::kPostSpan,
       "storage/vTest/b/my-bucket/o/" + encoded + "/moveTo/o/dst.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.MoveObject(c, o, MoveObjectRequest("my-bucket", v, "dst.txt"))
             .status();
       }},
      {"MoveObject_DestinationObject", HttpVerb::kPostSpan,
       "storage/vTest/b/my-bucket/o/src.txt/moveTo/o/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.MoveObject(c, o, MoveObjectRequest("my-bucket", "src.txt", v))
             .status();
       }},
      {"PatchObject_Object", HttpVerb::kPatch,
       "storage/vTest/b/my-bucket/o/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchObject(c, o,
                          PatchObjectRequest("my-bucket", v,
                                             ObjectMetadataPatchBuilder()))
             .status();
       }},
      {"ComposeObject_Object", HttpVerb::kPostSpan,
       "storage/vTest/b/my-bucket/o/" + encoded + "/compose",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ComposeObject(c, o, ComposeObjectRequest("my-bucket", {}, v))
             .status();
       }},
      {"RewriteObject_SourceObject", HttpVerb::kPostSpan,
       "storage/vTest/b/src-bucket/o/" + encoded +
           "/rewriteTo/b/dst-bucket/o/dst.txt",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .RewriteObject(c, o,
                            RewriteObjectRequest("src-bucket", v, "dst-bucket",
                                                 "dst.txt", ""))
             .status();
       }},
      {"RewriteObject_DestinationObject", HttpVerb::kPostSpan,
       "storage/vTest/b/src-bucket/o/src.txt/rewriteTo/b/dst-bucket/o/" +
           encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .RewriteObject(c, o,
                            RewriteObjectRequest("src-bucket", "src.txt",
                                                 "dst-bucket", v, ""))
             .status();
       }},
      {"RestoreObject_Object", HttpVerb::kPostSpan,
       "storage/vTest/b/my-bucket/o/" + encoded + "/restore",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.RestoreObject(c, o, RestoreObjectRequest("my-bucket", v, 42))
             .status();
       }},
      {"GetBucketAcl_Entity", HttpVerb::kGet,
       "storage/vTest/b/my-bucket/acl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.GetBucketAcl(c, o, GetBucketAclRequest("my-bucket", v))
             .status();
       }},
      {"DeleteBucketAcl_Entity", HttpVerb::kDelete,
       "storage/vTest/b/my-bucket/acl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.DeleteBucketAcl(c, o, DeleteBucketAclRequest("my-bucket", v))
             .status();
       }},
      {"UpdateBucketAcl_Entity", HttpVerb::kPut,
       "storage/vTest/b/my-bucket/acl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateBucketAcl(c, o,
                              UpdateBucketAclRequest("my-bucket", v, "READER"))
             .status();
       }},
      {"PatchBucketAcl_Entity", HttpVerb::kPatch,
       "storage/vTest/b/my-bucket/acl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchBucketAcl(
                 c, o,
                 PatchBucketAclRequest("my-bucket", v,
                                       BucketAccessControlPatchBuilder()))
             .status();
       }},
      {"ListObjectAcl_Object", HttpVerb::kGet,
       "storage/vTest/b/my-bucket/o/" + encoded + "/acl",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s.ListObjectAcl(c, o, ListObjectAclRequest("my-bucket", v))
             .status();
       }},
      {"CreateObjectAcl_Object", HttpVerb::kPostSpan,
       "storage/vTest/b/my-bucket/o/" + encoded + "/acl",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .CreateObjectAcl(
                 c, o,
                 CreateObjectAclRequest("my-bucket", v, "allUsers", "READER"))
             .status();
       }},
      {"DeleteObjectAcl_Object", HttpVerb::kDelete,
       "storage/vTest/b/my-bucket/o/" + encoded + "/acl/allUsers",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .DeleteObjectAcl(
                 c, o, DeleteObjectAclRequest("my-bucket", v, "allUsers"))
             .status();
       }},
      {"DeleteObjectAcl_Entity", HttpVerb::kDelete,
       "storage/vTest/b/my-bucket/o/my-object/acl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .DeleteObjectAcl(
                 c, o, DeleteObjectAclRequest("my-bucket", "my-object", v))
             .status();
       }},
      {"GetObjectAcl_Object", HttpVerb::kGet,
       "storage/vTest/b/my-bucket/o/" + encoded + "/acl/allUsers",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .GetObjectAcl(c, o,
                           GetObjectAclRequest("my-bucket", v, "allUsers"))
             .status();
       }},
      {"GetObjectAcl_Entity", HttpVerb::kGet,
       "storage/vTest/b/my-bucket/o/my-object/acl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .GetObjectAcl(c, o,
                           GetObjectAclRequest("my-bucket", "my-object", v))
             .status();
       }},
      {"UpdateObjectAcl_Object", HttpVerb::kPut,
       "storage/vTest/b/my-bucket/o/" + encoded + "/acl/allUsers",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateObjectAcl(
                 c, o,
                 UpdateObjectAclRequest("my-bucket", v, "allUsers", "READER"))
             .status();
       }},
      {"UpdateObjectAcl_Entity", HttpVerb::kPut,
       "storage/vTest/b/my-bucket/o/my-object/acl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateObjectAcl(
                 c, o,
                 UpdateObjectAclRequest("my-bucket", "my-object", v, "READER"))
             .status();
       }},
      {"PatchObjectAcl_Object", HttpVerb::kPatch,
       "storage/vTest/b/my-bucket/o/" + encoded + "/acl/allUsers",
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchObjectAcl(
                 c, o,
                 PatchObjectAclRequest("my-bucket", v, "allUsers",
                                       ObjectAccessControlPatchBuilder()))
             .status();
       }},
      {"PatchObjectAcl_Entity", HttpVerb::kPatch,
       "storage/vTest/b/my-bucket/o/my-object/acl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchObjectAcl(
                 c, o,
                 PatchObjectAclRequest("my-bucket", "my-object", v,
                                       ObjectAccessControlPatchBuilder()))
             .status();
       }},
      {"DeleteDefaultObjectAcl_Entity", HttpVerb::kDelete,
       "storage/vTest/b/my-bucket/defaultObjectAcl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .DeleteDefaultObjectAcl(
                 c, o, DeleteDefaultObjectAclRequest("my-bucket", v))
             .status();
       }},
      {"GetDefaultObjectAcl_Entity", HttpVerb::kGet,
       "storage/vTest/b/my-bucket/defaultObjectAcl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .GetDefaultObjectAcl(c, o,
                                  GetDefaultObjectAclRequest("my-bucket", v))
             .status();
       }},
      {"UpdateDefaultObjectAcl_Entity", HttpVerb::kPut,
       "storage/vTest/b/my-bucket/defaultObjectAcl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .UpdateDefaultObjectAcl(
                 c, o, UpdateDefaultObjectAclRequest("my-bucket", v, "READER"))
             .status();
       }},
      {"PatchDefaultObjectAcl_Entity", HttpVerb::kPatch,
       "storage/vTest/b/my-bucket/defaultObjectAcl/" + encoded,
       [](RestStub& s, RestContext& c, Options const& o, std::string const& v) {
         return s
             .PatchDefaultObjectAcl(
                 c, o,
                 PatchDefaultObjectAclRequest(
                     "my-bucket", v, ObjectAccessControlPatchBuilder()))
             .status();
       }},
  };
}

class RestStubEncodeSlashesPathTest
    : public ::testing::TestWithParam<EncodeSlashesSiteCase> {};

/// @test Verify object-name and ACL-entity `RestStub` parameters percent-encode
/// slashes and reserved characters as a single path segment.
TEST_P(RestStubEncodeSlashesPathTest, EncodesSlashesAndReservedCharacters) {
  EncodeSlashesSiteCase const& site = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  ExpectHttpCallWithPath(*mock, site.verb, site.expected_encoded_path);
  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Status status = site.invoke(stub, context, TestOptions(),
                              std::string(kEncodeSlashesInput));
  EXPECT_THAT(status,
              StatusIs(PermanentError().code(), PermanentError().message()));
}

/// @test Verify object-name and ACL-entity `RestStub` parameters equal to `.`
/// return `kInvalidArgument` without issuing an HTTP request.
TEST_P(RestStubEncodeSlashesPathTest, RejectsSingleDotSegment) {
  EncodeSlashesSiteCase const& site = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Status status = site.invoke(stub, context, TestOptions(), ".");
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument));
}

/// @test Verify object-name and ACL-entity `RestStub` parameters equal to `..`
/// return `kInvalidArgument` without issuing an HTTP request.
TEST_P(RestStubEncodeSlashesPathTest, RejectsDoubleDotSegment) {
  EncodeSlashesSiteCase const& site = GetParam();
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Status status = site.invoke(stub, context, TestOptions(), "..");
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument));
}

INSTANTIATE_TEST_SUITE_P(RestStubEncodeSlashesSites,
                         RestStubEncodeSlashesPathTest,
                         ::testing::ValuesIn(AllEncodeSlashesSites()),
                         EncodeSlashesSiteName);

/// @test Verify `RestStub` percent-encodes reserved characters, spaces,
/// percent signs, UTF-8 bytes, and NUL bytes in bucket names while preserving
/// dotted domain bucket names.
TEST(RestStubPathEncodingTest, EncodesReservedCharactersInBucketName) {
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(*mock, Get(_, RequestHasPath("storage/vTest/b/my.domain.bucket")))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Get(_, RequestHasPath("storage/vTest/b/b%3Fk%3Dv%23frag")))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Get(_, RequestHasPath("storage/vTest/b/b%20%2520%C3%A9")))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Get(_, RequestHasPath("storage/vTest/b/b%00tail")))
      .WillOnce(Return(PermanentError()));

  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  EXPECT_THAT(
      stub.GetBucketMetadata(context, TestOptions(),
                             GetBucketMetadataRequest("my.domain.bucket")),
      StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(stub.GetBucketMetadata(context, TestOptions(),
                                     GetBucketMetadataRequest("b?k=v#frag")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(stub.GetBucketMetadata(context, TestOptions(),
                                     GetBucketMetadataRequest("b %20\xC3\xA9")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(stub.GetBucketMetadata(
                  context, TestOptions(),
                  GetBucketMetadataRequest(std::string("b\0tail", 6))),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

/// @test Verify `RestStub` retains empty path segments when bucket or object
/// names are empty.
TEST(RestStubPathEncodingTest, RetainsEmptySegments) {
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(*mock, Get(_, RequestHasPath("storage/vTest/b/")))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Get(_, RequestHasPath("storage/vTest/b//o")))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Get(_, RequestHasPath("storage/vTest/b/my-bucket/o/")))
      .WillOnce(Return(PermanentError()));

  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  EXPECT_THAT(stub.GetBucketMetadata(context, TestOptions(),
                                     GetBucketMetadataRequest("")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(stub.ListObjects(context, TestOptions(), ListObjectsRequest("")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(stub.GetObjectMetadata(context, TestOptions(),
                                     GetObjectMetadataRequest("my-bucket", "")),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

/// @test Verify upload requests keep `object_name` out of the URI path so
/// `..` and reserved characters pass through query parameters or JSON metadata.
TEST(RestStubPathEncodingTest, UploadObjectNameStaysOutOfPath) {
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(
      *mock, Post(_,
                  AllOf(RequestHasPath("upload/storage/vTest/b/my-bucket/o"),
                        ResultOf(
                            "request parameters",
                            [](RestRequest const& r) { return r.parameters(); },
                            AllOf(Contains(Pair("uploadType", "media")),
                                  Contains(Pair("name", ".."))))),
                  ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(
      *mock, Post(_,
                  AllOf(RequestHasPath("upload/storage/vTest/b/my-bucket/o"),
                        ResultOf(
                            "request parameters",
                            [](RestRequest const& r) { return r.parameters(); },
                            AllOf(Contains(Pair("uploadType", "multipart")),
                                  Contains(Pair("name", "dir/file?a=b"))))),
                  ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(
      *mock, Post(_,
                  AllOf(RequestHasPath("upload/storage/vTest/b/my-bucket/o"),
                        ResultOf(
                            "request parameters",
                            [](RestRequest const& r) { return r.parameters(); },
                            AllOf(Contains(Pair("uploadType", "resumable")),
                                  Contains(Pair("name", ".."))))),
                  ExpectedPayload()))
      .WillOnce(Return(PermanentError()));
  Matcher<std::vector<absl::Span<char const>> const&> const
      resumable_json_name = ResultOf(
          "JSON payload name",
          [](std::vector<absl::Span<char const>> const& payload) {
            std::string body;
            for (absl::Span<char const> chunk : payload) {
              body.append(chunk.data(), chunk.size());
            }
            nlohmann::json const parsed = nlohmann::json::parse(
                body, nullptr, /*allow_exceptions=*/false);
            if (!parsed.is_object()) return std::string{};
            auto const it = parsed.find("name");
            if (it == parsed.end() || !it->is_string()) return std::string{};
            return it->get<std::string>();
          },
          Eq(".."));
  EXPECT_CALL(
      *mock, Post(_,
                  AllOf(RequestHasPath("upload/storage/vTest/b/my-bucket/o"),
                        ResultOf(
                            "request parameters",
                            [](RestRequest const& r) { return r.parameters(); },
                            AllOf(Contains(Pair("uploadType", "resumable")),
                                  Not(Contains(Pair("name", _)))))),
                  resumable_json_name))
      .WillOnce(Return(PermanentError()));

  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  InsertObjectMediaRequest simple("my-bucket", "..", "payload");
  // Disabling checksum validation selects the simple-upload path.
  Options const simple_options =
      TestOptions().set<UploadChecksumValidationOption>(
          ChecksumAlgorithm::kNone);
  EXPECT_THAT(stub.InsertObjectMedia(context, simple_options, simple),
              StatusIs(PermanentError().code(), PermanentError().message()));

  InsertObjectMediaRequest multipart("my-bucket", "dir/file?a=b", "payload");
  // Providing object metadata selects the multipart-upload path.
  multipart.set_option(WithObjectMetadata(ObjectMetadata()));
  EXPECT_THAT(stub.InsertObjectMedia(context, TestOptions(), multipart),
              StatusIs(PermanentError().code(), PermanentError().message()));

  EXPECT_THAT(
      stub.CreateResumableUpload(context, TestOptions(),
                                 ResumableUploadRequest("my-bucket", "..")),
      StatusIs(PermanentError().code(), PermanentError().message()));

  ResumableUploadRequest resumable_with_metadata("my-bucket", "..");
  // Non-empty metadata moves "name" from the query string into the JSON body.
  resumable_with_metadata.set_option(
      WithObjectMetadata(ObjectMetadata().set_content_type("text/plain")));
  EXPECT_THAT(stub.CreateResumableUpload(context, TestOptions(),
                                         resumable_with_metadata),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

/// @test Verify `RestoreObject` encodes path segments and passes `generation`
/// as a query parameter.
TEST(RestStubPathEncodingTest, RestoreObjectPassesGenerationAsQueryParameter) {
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(
      *mock,
      Post(_,
           AllOf(RequestHasPath(
                     "storage/vTest/b/my-bucket/o/dir%2Ffile.txt/restore"),
                 ResultOf(
                     "request parameters",
                     [](RestRequest const& r) { return r.parameters(); },
                     Contains(Pair("generation", "42")))),
           ExpectedPayload()))
      .WillOnce(Return(PermanentError()));

  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  EXPECT_THAT(
      stub.RestoreObject(context, TestOptions(),
                         RestoreObjectRequest("my-bucket", "dir/file.txt", 42)),
      StatusIs(PermanentError().code(), PermanentError().message()));
}

/// @test Verify `RestStub` percent-encodes reserved characters in project IDs,
/// HMAC access IDs, notification IDs, and `SignBlob` service accounts while
/// preserving the `:signBlob` custom verb.
TEST(RestStubPathEncodingTest,
     EncodesReservedCharactersInProjectHmacNotificationAndSignBlob) {
  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(*mock, Get(_, RequestHasPath(
                                "storage/vTest/projects/example.com%3Amy-proj/"
                                "serviceAccount")))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Get(_, RequestHasPath(
                                "storage/vTest/projects/p%3Fa%3D1%23f/hmacKeys/"
                                "id%3Fb%3D2%23g")))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Get(_, RequestHasPath(
                                "storage/vTest/b/my-bucket/notificationConfigs/"
                                "1%3Fa%3D1%23f")))
      .WillOnce(Return(PermanentError()));
  EXPECT_CALL(*mock, Post(_,
                          RequestHasPath("projects/-/serviceAccounts/"
                                         "sa%3Av1%23frag%3Fa%3D1:signBlob"),
                          ExpectedPayload()))
      .WillOnce(Return(PermanentError()));

  RestStub stub(Options{}, mock, mock);
  RestContext context = TestContext();
  EXPECT_THAT(stub.GetServiceAccount(
                  context, TestOptions(),
                  GetProjectServiceAccountRequest("example.com:my-proj")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(stub.GetHmacKey(context, TestOptions(),
                              GetHmacKeyRequest("p?a=1#f", "id?b=2#g")),
              StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(
      stub.GetNotification(context, TestOptions(),
                           GetNotificationRequest("my-bucket", "1?a=1#f")),
      StatusIs(PermanentError().code(), PermanentError().message()));
  EXPECT_THAT(stub.SignBlob(context, TestOptions(),
                            SignBlobRequest("sa:v1#frag?a=1",
                                            std::string(kSignBlobPayload), {})),
              StatusIs(PermanentError().code(), PermanentError().message()));
}

TEST(RestStubStallDurationTest,
     ReadObjectRecordsStallDurationOnGetAndPayloadTimeoutsOnly) {
  using ::google::cloud::rest_internal::HttpStatusCode;
  using ::google::cloud::storage::testing::ExtractContextMarker;
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockHttpPayload;
  using ::google::cloud::testing_util::MockRestResponse;
  using ::testing::DoubleNear;
  using ::testing::UnorderedElementsAre;

  std::map<std::string, std::string> get_attrs;
  std::map<std::string, std::string> read_attrs;
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(12.0, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{81});
        get_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{82});
        read_attrs = ExtractStringMetricAttrs(kv);
      });
  std::shared_ptr<storage_internal::DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "storage.googleapis.com");

  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(*mock, Get)
      // 1. Pre-header timeout -> records stall.duration.
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "curl timeout")))
      // 2. Mid-stream payload timeout -> records stall.duration with open ctx.
      .WillOnce([] {
        auto resp = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*resp, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kOk));
        EXPECT_CALL(*resp, Headers)
            .WillOnce(Return(std::multimap<std::string, std::string>{}));
        EXPECT_CALL(std::move(*resp), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, Read)
              .Times(2)
              .WillRepeatedly(
                  Return(Status(StatusCode::kDeadlineExceeded, "body stall")));
          return payload;
        });
        return std::unique_ptr<rest_internal::RestResponse>(std::move(resp));
      })
      // 3. Mid-stream non-deadline payload error -> must NOT record.
      .WillOnce([] {
        auto resp = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*resp, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kOk));
        EXPECT_CALL(*resp, Headers)
            .WillOnce(Return(std::multimap<std::string, std::string>{}));
        EXPECT_CALL(std::move(*resp), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, Read)
              .WillOnce(Return(Status(StatusCode::kUnavailable, "reset")));
          return payload;
        });
        return std::unique_ptr<rest_internal::RestResponse>(std::move(resp));
      })
      // 4. HTTP 408 server response -> must NOT record stall.duration.
      .WillOnce([] {
        auto resp = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*resp, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kRequestTimeout));
        EXPECT_CALL(std::move(*resp), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, Read).WillOnce(Return(std::size_t{0}));
          return payload;
        });
        return std::unique_ptr<rest_internal::RestResponse>(std::move(resp));
      })
      // 5. Normal EOF read -> must NOT record stall.duration.
      .WillOnce([] {
        auto resp = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*resp, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kOk));
        EXPECT_CALL(*resp, Headers)
            .WillOnce(Return(std::multimap<std::string, std::string>{}));
        EXPECT_CALL(std::move(*resp), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, Read).WillOnce(Return(std::size_t{0}));
          EXPECT_CALL(*payload, HasUnreadData).WillOnce(Return(false));
          return payload;
        });
        return std::unique_ptr<rest_internal::RestResponse>(std::move(resp));
      })
      // 6. Non-deadline transport error -> must NOT record stall.duration.
      .WillOnce(Return(Status(StatusCode::kUnavailable, "connection reset")))
      // 7. DownloadStallTimeoutOption(0s) -> must NOT record stall.duration.
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "zero timeout")))
      // 8. Mid-stream payload timeout with DownloadStallTimeoutOption(0s) ->
      // must NOT record stall.duration.
      .WillOnce([] {
        auto resp = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*resp, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kOk));
        EXPECT_CALL(*resp, Headers)
            .WillOnce(Return(std::multimap<std::string, std::string>{}));
        EXPECT_CALL(std::move(*resp), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, Read)
              .WillOnce(
                  Return(Status(StatusCode::kDeadlineExceeded, "body stall")));
          return payload;
        });
        return std::unique_ptr<rest_internal::RestResponse>(std::move(resp));
      })
      // 9. Unset DownloadStallTimeoutOption (only TransferStallTimeoutOption
      // set) -> must NOT record stall.duration.
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "unset timeout")))
      // 10. Negative timeout -> must NOT record stall.duration.
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "neg timeout")))
      // 11. Null debug_metrics -> safely ignored.
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "null metrics")))
      // 12. Mid-stream payload timeout with negative timeout -> must NOT
      // record.
      .WillOnce([] {
        auto resp = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*resp, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kOk));
        EXPECT_CALL(*resp, Headers)
            .WillOnce(Return(std::multimap<std::string, std::string>{}));
        EXPECT_CALL(std::move(*resp), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, Read)
              .WillOnce(
                  Return(Status(StatusCode::kDeadlineExceeded, "body stall")));
          return payload;
        });
        return std::unique_ptr<rest_internal::RestResponse>(std::move(resp));
      })
      // 13. Mid-stream payload timeout with null debug_metrics -> safely
      // ignored.
      .WillOnce([] {
        auto resp = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*resp, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kOk));
        EXPECT_CALL(*resp, Headers)
            .WillOnce(Return(std::multimap<std::string, std::string>{}));
        EXPECT_CALL(std::move(*resp), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, Read)
              .WillOnce(
                  Return(Status(StatusCode::kDeadlineExceeded, "body stall")));
          return payload;
        });
        return std::unique_ptr<rest_internal::RestResponse>(std::move(resp));
      });

  RestStub stub(Options{}, mock, mock, debug_metrics);
  RestStub null_stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Options const opts =
      TestOptions().set<rest_internal::DownloadStallTimeoutOption>(
          std::chrono::seconds(12));
  Options const opts_zero =
      TestOptions().set<rest_internal::DownloadStallTimeoutOption>(
          std::chrono::seconds(0));
  Options const opts_neg =
      TestOptions().set<rest_internal::DownloadStallTimeoutOption>(
          std::chrono::seconds(-1));
  Options const opts_transfer_only =
      TestOptions().set<rest_internal::TransferStallTimeoutOption>(
          std::chrono::seconds(12));

  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{81});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    EXPECT_THAT(
        stub.ReadObject(context, opts,
                        ReadObjectRangeRequest("my-bucket", "my-object")),
        StatusIs(StatusCode::kDeadlineExceeded));
  }

  StatusOr<std::unique_ptr<ObjectReadSource>> stalled_source;
  {
    opentelemetry::context::Context open_ctx("trace_marker", std::int64_t{82});
    auto token = opentelemetry::context::RuntimeContext::Attach(open_ctx);
    stalled_source = stub.ReadObject(
        context, opts, ReadObjectRangeRequest("my-bucket", "my-object"));
  }
  ASSERT_STATUS_OK(stalled_source);
  {
    opentelemetry::context::Context read_ctx("trace_marker", std::int64_t{99});
    auto token = opentelemetry::context::RuntimeContext::Attach(read_ctx);
    std::array<char, 64> buf{};
    EXPECT_THAT((*stalled_source)->Read(buf.data(), buf.size()),
                StatusIs(StatusCode::kDeadlineExceeded));
    // A second Read() on the same stalled source must not record a duplicate
    // stall.
    EXPECT_THAT((*stalled_source)->Read(buf.data(), buf.size()),
                StatusIs(StatusCode::kDeadlineExceeded));
  }

  // Mid-stream kUnavailable, HTTP 408, normal EOF, transport kUnavailable,
  // zero timeout, and unset DownloadStallTimeoutOption must not trigger
  // Record().
  StatusOr<std::unique_ptr<ObjectReadSource>> err_source = stub.ReadObject(
      context, opts, ReadObjectRangeRequest("my-bucket", "my-object"));
  ASSERT_STATUS_OK(err_source);
  std::array<char, 64> buf{};
  EXPECT_THAT((*err_source)->Read(buf.data(), buf.size()),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(stub.ReadObject(context, opts,
                              ReadObjectRangeRequest("my-bucket", "my-object")),
              StatusIs(StatusCode::kUnavailable));
  StatusOr<std::unique_ptr<ObjectReadSource>> ok_source = stub.ReadObject(
      context, opts, ReadObjectRangeRequest("my-bucket", "my-object"));
  ASSERT_STATUS_OK(ok_source);
  EXPECT_STATUS_OK((*ok_source)->Read(buf.data(), buf.size()));
  EXPECT_THAT(stub.ReadObject(context, opts,
                              ReadObjectRangeRequest("my-bucket", "my-object")),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(stub.ReadObject(context, opts_zero,
                              ReadObjectRangeRequest("my-bucket", "my-object")),
              StatusIs(StatusCode::kDeadlineExceeded));
  StatusOr<std::unique_ptr<ObjectReadSource>> zero_source = stub.ReadObject(
      context, opts_zero, ReadObjectRangeRequest("my-bucket", "my-object"));
  ASSERT_STATUS_OK(zero_source);
  EXPECT_THAT((*zero_source)->Read(buf.data(), buf.size()),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(stub.ReadObject(context, opts_transfer_only,
                              ReadObjectRangeRequest("my-bucket", "my-object")),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(stub.ReadObject(context, opts_neg,
                              ReadObjectRangeRequest("my-bucket", "my-object")),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(
      null_stub.ReadObject(context, opts,
                           ReadObjectRangeRequest("my-bucket", "my-object")),
      StatusIs(StatusCode::kDeadlineExceeded));
  StatusOr<std::unique_ptr<ObjectReadSource>> neg_source = stub.ReadObject(
      context, opts_neg, ReadObjectRangeRequest("my-bucket", "my-object"));
  ASSERT_STATUS_OK(neg_source);
  EXPECT_THAT((*neg_source)->Read(buf.data(), buf.size()),
              StatusIs(StatusCode::kDeadlineExceeded));
  StatusOr<std::unique_ptr<ObjectReadSource>> null_source =
      null_stub.ReadObject(context, opts,
                           ReadObjectRangeRequest("my-bucket", "my-object"));
  ASSERT_STATUS_OK(null_source);
  EXPECT_THAT((*null_source)->Read(buf.data(), buf.size()),
              StatusIs(StatusCode::kDeadlineExceeded));

  auto expected_attrs = UnorderedElementsAre(
      Pair("gcp.client.version", storage_internal::SemanticVersionString()),
      Pair("gcp.client.artifact", "google-cloud-cpp"),
      Pair("gcp.client.service", "storage"),
      Pair("server.address", "storage.googleapis.com"),
      Pair("rpc.system.name", "http"),
      Pair("gcp.storage.operation", "ReadObject"),
      Pair("rpc.method", "google.storage.v2.Storage/ReadObject"),
      Pair("network.path", "cloudpath"));
  EXPECT_THAT(get_attrs, expected_attrs);
  EXPECT_THAT(read_attrs, expected_attrs);
}

TEST(RestStubStallDurationTest,
     WriteOperationsRecordStallDurationOnTimeoutOnly) {
  using ::google::cloud::rest_internal::HttpStatusCode;
  using ::google::cloud::storage::testing::ExtractContextMarker;
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::testing_util::MockHistogram;
  using ::google::cloud::testing_util::MockHttpPayload;
  using ::google::cloud::testing_util::MockRestResponse;
  using ::testing::DoubleNear;
  using ::testing::UnorderedElementsAre;

  std::vector<std::map<std::string, std::string>> recorded;
  std::vector<std::int64_t> markers;
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(25.0, 1e-9), _, _))
      .Times(6)
      .WillRepeatedly([&](double,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const& ctx) {
        markers.push_back(ExtractContextMarker(ctx));
        recorded.push_back(ExtractStringMetricAttrs(kv));
      });
  std::shared_ptr<storage_internal::DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "storage.googleapis.com");

  auto mock = std::make_shared<StrictMock<MockRestClient>>();
  EXPECT_CALL(*mock,
              Post(_, _, An<std::vector<absl::Span<char const>> const&>()))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "simple stall")))
      .WillOnce(
          Return(Status(StatusCode::kDeadlineExceeded, "multipart stall")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "start stall")))
      // Mid-body response ReadAll() timeout after HTTP 200 headers.
      .WillOnce([] {
        auto resp = std::make_unique<MockRestResponse>();
        EXPECT_CALL(*resp, StatusCode)
            .WillRepeatedly(Return(HttpStatusCode::kOk));
        EXPECT_CALL(std::move(*resp), ExtractPayload).WillOnce([] {
          auto payload = std::make_unique<MockHttpPayload>();
          EXPECT_CALL(*payload, Read)
              .WillOnce(
                  Return(Status(StatusCode::kDeadlineExceeded, "body stall")));
          return payload;
        });
        return std::unique_ptr<rest_internal::RestResponse>(std::move(resp));
      })
      .WillOnce(Return(Status(StatusCode::kUnavailable, "non-stall")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "zero timeout")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "neg timeout")))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "multipart non-stall")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "multipart zero")))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "simple non-stall")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "simple zero")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "null metrics")));
  EXPECT_CALL(*mock,
              Put(_, _, An<std::vector<absl::Span<char const>> const&>()))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "chunk stall")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "query stall")))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "chunk non-stall")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "chunk zero")))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "query non-stall")))
      .WillOnce(Return(Status(StatusCode::kDeadlineExceeded, "query zero")));

  RestStub stub(Options{}, mock, mock, debug_metrics);
  RestStub null_stub(Options{}, mock, mock);
  RestContext context = TestContext();
  Options const opts_25s =
      TestOptions().set<rest_internal::TransferStallTimeoutOption>(
          std::chrono::seconds(25));
  Options const opts_0s =
      TestOptions().set<rest_internal::TransferStallTimeoutOption>(
          std::chrono::seconds(0));
  Options const opts_neg =
      TestOptions().set<rest_internal::TransferStallTimeoutOption>(
          std::chrono::seconds(-1));

  // 1. InsertObjectMediaSimple
  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{91});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    InsertObjectMediaRequest req("b", "o", "data");
    Options const simple_opts =
        Options(opts_25s).set<UploadChecksumValidationOption>(
            ChecksumAlgorithm::kNone);
    EXPECT_THAT(stub.InsertObjectMedia(context, simple_opts, req),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  // 2. InsertObjectMediaMultipart
  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{92});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    InsertObjectMediaRequest req("b", "o", "data");
    req.set_option(WithObjectMetadata(ObjectMetadata{}));
    EXPECT_THAT(stub.InsertObjectMedia(context, opts_25s, req),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  // 3. CreateResumableUpload
  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{93});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    EXPECT_THAT(stub.CreateResumableUpload(context, opts_25s,
                                           ResumableUploadRequest("b", "o")),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  // 4. InsertObjectMediaSimple mid-body response ReadAll() timeout.
  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{94});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    InsertObjectMediaRequest req("b", "o", "data");
    Options const simple_opts =
        Options(opts_25s).set<UploadChecksumValidationOption>(
            ChecksumAlgorithm::kNone);
    EXPECT_THAT(stub.InsertObjectMedia(context, simple_opts, req),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  // Non-stall error, zero/negative timeout, and null debug_metrics must NOT
  // record.
  EXPECT_THAT(stub.CreateResumableUpload(context, opts_25s,
                                         ResumableUploadRequest("b", "o")),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(stub.CreateResumableUpload(context, opts_0s,
                                         ResumableUploadRequest("b", "o")),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(stub.CreateResumableUpload(context, opts_neg,
                                         ResumableUploadRequest("b", "o")),
              StatusIs(StatusCode::kDeadlineExceeded));
  {
    InsertObjectMediaRequest req("b", "o", "data");
    req.set_option(WithObjectMetadata(ObjectMetadata{}));
    EXPECT_THAT(stub.InsertObjectMedia(context, opts_25s, req),
                StatusIs(StatusCode::kUnavailable));
    EXPECT_THAT(stub.InsertObjectMedia(context, opts_0s, req),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  {
    InsertObjectMediaRequest req("b", "o", "data");
    Options const simple_25s =
        Options(opts_25s).set<UploadChecksumValidationOption>(
            ChecksumAlgorithm::kNone);
    Options const simple_0s =
        Options(opts_0s).set<UploadChecksumValidationOption>(
            ChecksumAlgorithm::kNone);
    EXPECT_THAT(stub.InsertObjectMedia(context, simple_25s, req),
                StatusIs(StatusCode::kUnavailable));
    EXPECT_THAT(stub.InsertObjectMedia(context, simple_0s, req),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  EXPECT_THAT(null_stub.CreateResumableUpload(context, opts_25s,
                                              ResumableUploadRequest("b", "o")),
              StatusIs(StatusCode::kDeadlineExceeded));

  // 5. UploadChunk
  std::string const chunk(UploadChunkRequest::kChunkSizeQuantum, 'x');
  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{95});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    EXPECT_THAT(stub.UploadChunk(context, opts_25s,
                                 UploadChunkRequest("/upload/session", 0,
                                                    {ConstBuffer{chunk}},
                                                    CreateNullHashFunction())),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  // 6. QueryResumableUpload
  {
    opentelemetry::context::Context ctx("trace_marker", std::int64_t{96});
    auto token = opentelemetry::context::RuntimeContext::Attach(ctx);
    EXPECT_THAT(
        stub.QueryResumableUpload(
            context, opts_25s, QueryResumableUploadRequest("/upload/session")),
        StatusIs(StatusCode::kDeadlineExceeded));
  }
  EXPECT_THAT(stub.UploadChunk(
                  context, opts_25s,
                  UploadChunkRequest("/upload/session", 0, {ConstBuffer{chunk}},
                                     CreateNullHashFunction())),
              StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(stub.UploadChunk(
                  context, opts_0s,
                  UploadChunkRequest("/upload/session", 0, {ConstBuffer{chunk}},
                                     CreateNullHashFunction())),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(
      stub.QueryResumableUpload(context, opts_25s,
                                QueryResumableUploadRequest("/upload/session")),
      StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(
      stub.QueryResumableUpload(context, opts_0s,
                                QueryResumableUploadRequest("/upload/session")),
      StatusIs(StatusCode::kDeadlineExceeded));

  EXPECT_THAT(markers, ElementsAre(std::int64_t{91}, std::int64_t{92},
                                   std::int64_t{93}, std::int64_t{94},
                                   std::int64_t{95}, std::int64_t{96}));
  ASSERT_EQ(recorded.size(), std::size_t{6});

  auto check_attrs = [](std::map<std::string, std::string> const& attrs,
                        std::string const& rpc_method) {
    EXPECT_THAT(attrs, UnorderedElementsAre(
                           Pair("gcp.client.version",
                                storage_internal::SemanticVersionString()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("server.address", "storage.googleapis.com"),
                           Pair("rpc.system.name", "http"),
                           Pair("gcp.storage.operation", "WriteObject"),
                           Pair("rpc.method", rpc_method),
                           Pair("network.path", "cloudpath")));
  };
  check_attrs(recorded[0], "google.storage.v2.Storage/WriteObject");
  check_attrs(recorded[1], "google.storage.v2.Storage/WriteObject");
  check_attrs(recorded[2], "google.storage.v2.Storage/StartResumableWrite");
  check_attrs(recorded[3], "google.storage.v2.Storage/WriteObject");
  check_attrs(recorded[4], "google.storage.v2.Storage/WriteObject");
  check_attrs(recorded[5], "google.storage.v2.Storage/QueryWriteStatus");
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

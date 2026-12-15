// Copyright 2018 Google LLC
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

// TODO(#16404): Remove deprecation disable include.
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/storage/internal/signed_url_requests.h"
#include "google/cloud/internal/format_time_point.h"
#include "google/cloud/internal/parse_rfc3339.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::StatusIs;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::StartsWith;

TEST(V2SignedUrlRequests, Sign) {
  V2SignUrlRequest request("GET", "test-bucket", "test-object");
  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object", request.object_name());

  request.set_multiple_options(
      ExpirationTime(
          google::cloud::internal::ParseRfc3339("2018-12-03T12:00:00Z")
              .value()),
      MD5HashValue("rmYdCNHKFXam78uCt7xQLw=="), ContentType("text/plain"),
      AddExtensionHeader("x-goog-meta-foo", "bar"),
      AddExtensionHeader("x-goog-meta-foo", "baz"),
      AddExtensionHeader("x-goog-encryption-algorithm", "AES256"),
      AddExtensionHeader("x-goog-acl", "project-private"),
      WithUserProject("test-project"),
      SigningAccount("another-account@example.com"),
      SigningAccountDelegates({"test-delegate1", "test-delegate2"}));

  // Used this command to get the date in seconds:
  //   date +%s -u --date=2018-12-03T12:00:00Z
  std::string expected_blob = R"""(GET
rmYdCNHKFXam78uCt7xQLw==
text/plain
1543838400
x-goog-acl:project-private
x-goog-encryption-algorithm:AES256
x-goog-meta-foo:bar,baz
/test-bucket/test-object?userProject=test-project)""";

  EXPECT_EQ(expected_blob, request.StringToSign());
}

TEST(V2SignedUrlRequests, SigningAccount) {
  V2SignUrlRequest request("GET", "test-bucket", "test-object");
  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object", request.object_name());
  EXPECT_FALSE(request.signing_account().has_value());
  EXPECT_FALSE(request.signing_account_delegates().has_value());

  request.set_multiple_options(
      ExpirationTime(
          google::cloud::internal::ParseRfc3339("2018-12-03T12:00:00Z")
              .value()),
      MD5HashValue("rmYdCNHKFXam78uCt7xQLw=="), ContentType("text/plain"),
      AddExtensionHeader("x-goog-meta-foo", "bar"),
      AddExtensionHeader("x-goog-meta-foo", "baz"),
      AddExtensionHeader("x-goog-encryption-algorithm", "AES256"),
      AddExtensionHeader("x-goog-acl", "project-private"),
      WithUserProject("test-project"),
      SigningAccount("another-account@example.com"),
      SigningAccountDelegates({"test-delegate1", "test-delegate2"}));

  ASSERT_TRUE(request.signing_account().has_value());
  ASSERT_TRUE(request.signing_account_delegates().has_value());
  EXPECT_EQ("another-account@example.com", request.signing_account().value());
  EXPECT_THAT(request.signing_account_delegates().value(),
              ElementsAre("test-delegate1", "test-delegate2"));
}

TEST(V2SignedUrlRequests, SignEscaped) {
  V2SignUrlRequest request("GET", "test-bucket", "test- -?-+-/-:-&-object");
  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test- -?-+-/-:-&-object", request.object_name());

  request.set_multiple_options(
      ExpirationTime(
          google::cloud::internal::ParseRfc3339("2018-12-03T12:00:00Z")
              .value()),
      WithMarker("foo+bar"));

  // Used this command to get the date in seconds:
  //   date +%s -u --date=2018-12-03T12:00:00Z
  std::string expected_blob = R"""(GET


1543838400
/test-bucket/test-%20-%3F-%2B-%2F-%3A-%26-object?marker=foo%2Bbar)""";

  EXPECT_EQ(expected_blob, request.StringToSign());

  std::ostringstream os;
  os << request;
  EXPECT_THAT(os.str(), HasSubstr(expected_blob));
}

TEST(V2SignedUrlRequests, SubResource) {
  V2SignUrlRequest request("GET", "test-bucket", "test-object");
  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object", request.object_name());

  request.set_multiple_options(
      WithAcl(), ExpirationTime(google::cloud::internal::ParseRfc3339(
                                    "2019-02-26T13:14:15Z")
                                    .value()));

  EXPECT_EQ("acl", request.sub_resource());

  // The magic seconds where found using:
  //     date +%s -u --date=2019-02-26T13:14:15Z
  //
  std::string expected_blob = R"""(GET


1551186855
/test-bucket/test-object?acl)""";

  EXPECT_EQ(expected_blob, request.StringToSign());

  std::ostringstream os;
  os << request;
  EXPECT_THAT(os.str(), HasSubstr(expected_blob));
}

TEST(V2SignedUrlRequests, SubResourceMultiple) {
  V2SignUrlRequest request("GET", "test-bucket", "");
  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("", request.object_name());

  request.set_multiple_options(
      WithAcl(), WithBilling(),
      ExpirationTime(
          google::cloud::internal::ParseRfc3339("2019-02-26T13:14:15Z")
              .value()));

  EXPECT_EQ("billing", request.sub_resource());

  // The magic seconds where found using:
  //     date +%s -u --date=2019-02-26T13:14:15Z
  //
  std::string expected_blob = R"""(GET


1551186855
/test-bucket?billing)""";

  EXPECT_EQ(expected_blob, request.StringToSign());
}

TEST(V2SignedUrlRequests, RepeatedHeader) {
  V2SignUrlRequest request("PUT", "test-bucket", "test-object");
  EXPECT_EQ("PUT", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object", request.object_name());

  request.set_multiple_options(
      WithTagging(),
      ExpirationTime(
          google::cloud::internal::ParseRfc3339("2019-02-26T13:14:15Z")
              .value()),
      AddExtensionHeader("X-Goog-Meta-Reviewer", "test-meta-1"),
      AddExtensionHeader("x-goog-meta-reviewer", "not-encoded- -?-+-/-:-&-"));

  EXPECT_EQ("tagging", request.sub_resource());

  // The magic seconds where found using:
  //     date +%s -u --date=2019-02-26T13:14:15Z
  //
  std::string expected_blob = R"""(PUT


1551186855
x-goog-meta-reviewer:test-meta-1,not-encoded- -?-+-/-:-&-
/test-bucket/test-object?tagging)""";

  EXPECT_EQ(expected_blob, request.StringToSign());
}

TEST(V2SignedUrlRequests, EncodeQueryParameter) {
  V2SignUrlRequest request("GET", "test-bucket", "test-object.txt");
  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object.txt", request.object_name());

  request.set_multiple_options(
      ExpirationTime(
          google::cloud::internal::ParseRfc3339("2019-02-26T13:14:15Z")
              .value()),
      WithResponseContentType("text/html"));

  EXPECT_EQ("", request.sub_resource());

  // The magic seconds where found using:
  //     date +%s -u --date=2019-02-26T13:14:15Z
  //
  std::string expected_blob = R"""(GET


1551186855
/test-bucket/test-object.txt?response-content-type=text%2Fhtml)""";

  EXPECT_EQ(expected_blob, request.StringToSign());
}

TEST(V4SignUrlRequest, SigningAccount) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object", request.object_name());
  EXPECT_FALSE(request.signing_account().has_value());
  EXPECT_FALSE(request.signing_account_delegates().has_value());

  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for),
      SigningAccount("another-account@example.com"),
      SigningAccountDelegates({"test-delegate1", "test-delegate2"}));
  ASSERT_TRUE(request.signing_account().has_value());
  ASSERT_TRUE(request.signing_account_delegates().has_value());
  EXPECT_EQ("another-account@example.com", request.signing_account().value());
  EXPECT_THAT(request.signing_account_delegates().value(),
              ElementsAre("test-delegate1", "test-delegate2"));
}

TEST(V4SignedUrlRequests, CanonicalQueryStringBasic) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for));

  std::string expected =
      "X-Goog-Algorithm=GOOG4-RSA-SHA256"
      "&X-Goog-Credential=fake-client-id"
      "%2F20190201%2Fauto%2Fstorage%2Fgoog4_request"
      "&X-Goog-Date=20190201T090000Z"
      "&X-Goog-Expires=10&X-Goog-SignedHeaders=";
  std::string actual = request.CanonicalQueryString("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, CanonicalQueryStringSingleHeader) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for),
      AddExtensionHeader("host", "storage.googleapis.com"));

  std::string expected =
      "X-Goog-Algorithm=GOOG4-RSA-SHA256"
      "&X-Goog-Credential=fake-client-id"
      "%2F20190201%2Fauto%2Fstorage%2Fgoog4_request"
      "&X-Goog-Date=20190201T090000Z"
      "&X-Goog-Expires=10&X-Goog-SignedHeaders=host";
  std::string actual = request.CanonicalQueryString("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, CanonicalQueryStringMultiHeader) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), WithUserProject("test-project"),
      AddExtensionHeader("host", "storage.googleapis.com"), WithGeneration(7),
      AddExtensionHeader("Content-Type", "application/octet-stream"));

  std::string expected =
      "X-Goog-Algorithm=GOOG4-RSA-SHA256"
      "&X-Goog-Credential=fake-client-id"
      "%2F20190201%2Fauto%2Fstorage%2Fgoog4_request"
      "&X-Goog-Date=20190201T090000Z"
      "&X-Goog-Expires=10&X-Goog-SignedHeaders=content-type%3Bhost"
      "&generation=7&userProject=test-project";
  std::string actual = request.CanonicalQueryString("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, CanonicalRequestBasic) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for));

  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object", request.object_name());
  EXPECT_EQ("", request.sub_resource());
  EXPECT_EQ(
      "20190201T090000Z",
      google::cloud::internal::FormatV4SignedUrlTimestamp(request.timestamp()));
  EXPECT_EQ(valid_for, request.expires());

  std::string expected_canonical_request = R"""(GET
/test-bucket/test-object
X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date=20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=


UNSIGNED-PAYLOAD)""";

  EXPECT_EQ(expected_canonical_request,
            request.CanonicalRequest("fake-client-id"));

  // To obtain the magical SHA256 string below pipe the
  // `expected_canonical_request` string to `openssl sha256 -hex`. Do *NOT*
  // include a trailing newline in your command.
  std::string expected_string_to_sign = R"""(GOOG4-RSA-SHA256
20190201T090000Z
20190201/auto/storage/goog4_request
b4587b273770141b7b36c3a6b7c5bf7a3265ae0933d83785a6f78253fb0da70d)""";

  EXPECT_EQ(expected_string_to_sign, request.StringToSign("fake-client-id"));

  std::ostringstream os;
  os << request;
  EXPECT_THAT(os.str(), HasSubstr("/test-bucket/test-object"));
}

TEST(V4SignedUrlRequests, CanonicalRequestFull) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), WithUserProject("test-project"),
      WithGeneration(7),
      AddExtensionHeader("Content-Type", "application/octet-stream"),
      AddExtensionHeader("Cache-Control", "    no-cache,    max-age=3600   "),
      WithAcl());

  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object", request.object_name());
  EXPECT_EQ("acl", request.sub_resource());
  EXPECT_EQ(
      "20190201T090000Z",
      google::cloud::internal::FormatV4SignedUrlTimestamp(request.timestamp()));
  EXPECT_EQ(valid_for, request.expires());

  std::string expected_canonical_request = R"""(GET
/test-bucket/test-object?acl
X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date=20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=cache-control%3Bcontent-type&generation=7&userProject=test-project
cache-control:no-cache, max-age=3600
content-type:application/octet-stream

cache-control;content-type
UNSIGNED-PAYLOAD)""";

  EXPECT_EQ(expected_canonical_request,
            request.CanonicalRequest("fake-client-id"));

  // To obtain the magical SHA256 string below pipe the
  // `expected_canonical_request` string to `openssl sha256 -hex`. Do *NOT*
  // include a trailing newline in your command.
  std::string expected_string_to_sign = R"""(GOOG4-RSA-SHA256
20190201T090000Z
20190201/auto/storage/goog4_request
b6d09f3be351906e01e472adaad90398a37c1c69bfe82ad5cb9ba32d66dac850)""";

  EXPECT_EQ(expected_string_to_sign, request.StringToSign("fake-client-id"));

  std::ostringstream os;
  os << request;
  EXPECT_THAT(os.str(), HasSubstr("/test-bucket/test-object"));
}

TEST(V4SignedUrlRequests, CanonicalRequestFullWithSlashes) {
  V4SignUrlRequest request("GET", "test-bucket",
                           "test-object/path/to/object_?foo=&bar");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), WithUserProject("test-project"),
      WithGeneration(7),
      AddExtensionHeader("Content-Type", "application/octet-stream"),
      AddExtensionHeader("Cache-Control", "    no-cache,    max-age=3600   "),
      WithAcl());

  std::vector<std::string> object_name_parts = request.ObjectNameParts();

  EXPECT_EQ("GET", request.verb());
  EXPECT_EQ("test-bucket", request.bucket_name());
  EXPECT_EQ("test-object/path/to/object_?foo=&bar", request.object_name());
  EXPECT_EQ("acl", request.sub_resource());
  EXPECT_EQ(4U, object_name_parts.size());
  EXPECT_EQ(
      "20190201T090000Z",
      google::cloud::internal::FormatV4SignedUrlTimestamp(request.timestamp()));
  EXPECT_EQ(valid_for, request.expires());

  std::string expected_canonical_request = R"""(GET
/test-bucket/test-object/path/to/object_%3Ffoo%3D%26bar?acl
X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date=20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=cache-control%3Bcontent-type&generation=7&userProject=test-project
cache-control:no-cache, max-age=3600
content-type:application/octet-stream

cache-control;content-type
UNSIGNED-PAYLOAD)""";

  EXPECT_EQ(expected_canonical_request,
            request.CanonicalRequest("fake-client-id"));

  // To obtain the magical SHA256 string below pipe the
  // `expected_canonical_request` string to `openssl sha256 -hex`. Do *NOT*
  // include a trailing newline in your command.
  std::string expected_string_to_sign = R"""(GOOG4-RSA-SHA256
20190201T090000Z
20190201/auto/storage/goog4_request
7b0aed8cc3930353b6c5953ffd1c1db555891f26bc17bf0ddfa6d8de363600ea)""";

  EXPECT_EQ(expected_string_to_sign, request.StringToSign("fake-client-id"));

  std::ostringstream os;
  os << request;
  EXPECT_THAT(os.str(), HasSubstr("/test-bucket/test-object/path/to/object"));
}

TEST(V4SignedUrlRequests, VirtualHostnameFalse) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), VirtualHostname(false));
  ASSERT_STATUS_OK(request.Validate());
  request.AddMissingRequiredHeaders();
  ASSERT_STATUS_OK(request.Validate());

  std::string expected =
      "GET\n"
      "/test-bucket/test-object\n"
      "X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%"
      "2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date="
      "20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=host\n"
      "host:storage.googleapis.com\n"
      "\n"
      "host\n"
      "UNSIGNED-PAYLOAD";
  std::string actual = request.CanonicalRequest("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, VirtualHostname) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), VirtualHostname(true));
  ASSERT_STATUS_OK(request.Validate());
  request.AddMissingRequiredHeaders();
  ASSERT_STATUS_OK(request.Validate());

  std::string expected =
      "GET\n"
      "/test-object\n"
      "X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%"
      "2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date="
      "20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=host\n"
      "host:test-bucket.storage.googleapis.com\n"
      "\n"
      "host\n"
      "UNSIGNED-PAYLOAD";
  std::string actual = request.CanonicalRequest("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, VirtualHostnameWithManualHostname) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), VirtualHostname(true),
      AddExtensionHeader("host", "test-bucket.storage.googleapis.com"));
  ASSERT_STATUS_OK(request.Validate());
  request.AddMissingRequiredHeaders();
  ASSERT_STATUS_OK(request.Validate());

  std::string expected =
      "GET\n"
      "/test-object\n"
      "X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%"
      "2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date="
      "20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=host\n"
      "host:test-bucket.storage.googleapis.com\n"
      "\n"
      "host\n"
      "UNSIGNED-PAYLOAD";
  std::string actual = request.CanonicalRequest("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, VirtualHostnameWithBadHostname) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), VirtualHostname(true),
      AddExtensionHeader("host", "some-other-hostname"));
  auto status = request.Validate();
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("some-other-hostname")));
}

TEST(V4SignedUrlRequests, BucketBoundHostname) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), BucketBoundHostname("mydomain.tld"));
  ASSERT_STATUS_OK(request.Validate());
  request.AddMissingRequiredHeaders();
  ASSERT_STATUS_OK(request.Validate());

  std::string expected =
      "GET\n"
      "/test-object\n"
      "X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%"
      "2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date="
      "20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=host\n"
      "host:mydomain.tld\n"
      "\n"
      "host\n"
      "UNSIGNED-PAYLOAD";
  std::string actual = request.CanonicalRequest("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, BucketBoundHostnameWithManualHostname) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), BucketBoundHostname("mydomain.tld"),
      AddExtensionHeader("host", "mydomain.tld"));
  ASSERT_STATUS_OK(request.Validate());
  request.AddMissingRequiredHeaders();
  ASSERT_STATUS_OK(request.Validate());

  std::string expected =
      "GET\n"
      "/test-object\n"
      "X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%"
      "2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date="
      "20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=host\n"
      "host:mydomain.tld\n"
      "\n"
      "host\n"
      "UNSIGNED-PAYLOAD";
  std::string actual = request.CanonicalRequest("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, BucketBoundHostnameWithBadHostname) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), BucketBoundHostname("mydomain.tld"),
      AddExtensionHeader("host", "some-other-hostname"));
  auto status = request.Validate();
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("some-other-hostname")));
}

TEST(V4SignedUrlRequests, BucketBoundHostnameXORVirtualHostname) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), BucketBoundHostname("mydomain.tld"),
      VirtualHostname(true));
  auto status = request.Validate();
  EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument,
                               HasSubstr("simultaneously")));
}

TEST(V4SignedUrlRequests, BucketBoundHostnameReset) {
  V4SignUrlRequest request("GET", "test-bucket", "test-object");
  std::string const date = "2019-02-01T09:00:00Z";
  auto const valid_for = std::chrono::seconds(10);
  request.set_multiple_options(
      SignedUrlTimestamp(google::cloud::internal::ParseRfc3339(date).value()),
      SignedUrlDuration(valid_for), BucketBoundHostname("mydomain.tld"));
  request.set_multiple_options(BucketBoundHostname{});
  ASSERT_STATUS_OK(request.Validate());
  request.AddMissingRequiredHeaders();
  ASSERT_STATUS_OK(request.Validate());

  std::string expected =
      "GET\n"
      "/test-bucket/test-object\n"
      "X-Goog-Algorithm=GOOG4-RSA-SHA256&X-Goog-Credential=fake-client-id%"
      "2F20190201%2Fauto%2Fstorage%2Fgoog4_request&X-Goog-Date="
      "20190201T090000Z&X-Goog-Expires=10&X-Goog-SignedHeaders=host\n"
      "host:storage.googleapis.com\n"
      "\n"
      "host\n"
      "UNSIGNED-PAYLOAD";
  std::string actual = request.CanonicalRequest("fake-client-id");
  EXPECT_EQ(expected, actual);
}

TEST(V4SignedUrlRequests, CustomEndpoint) {
  auto const custom_endpoint_authority = std::string{"storage.mydomain.com"};
  V4SignUrlRequest request("GET", "test-bucket", "test-object",
                           custom_endpoint_authority);
  ASSERT_STATUS_OK(request.Validate());
  EXPECT_THAT(request.Hostname(), StartsWith(custom_endpoint_authority));
}

/// @test Verify `V4SignUrlRequest::Validate` allows an empty bucket only when
/// a non-empty `BucketBoundHostname` is set, and rejects invalid bucket names
/// and `.`/`..` object names.
TEST(V4SignedUrlRequests, ValidateBucketAndObjectNames) {
  V4SignUrlRequest empty_default("GET", "", "test-object");
  EXPECT_THAT(empty_default.Validate(), StatusIs(StatusCode::kInvalidArgument));

  V4SignUrlRequest empty_with_bound("GET", "", "test-object");
  empty_with_bound.set_multiple_options(BucketBoundHostname("mydomain.tld"));
  EXPECT_STATUS_OK(empty_with_bound.Validate());

  // Resetting `BucketBoundHostname` restores the non-empty bucket requirement.
  empty_with_bound.set_multiple_options(BucketBoundHostname{});
  EXPECT_THAT(empty_with_bound.Validate(),
              StatusIs(StatusCode::kInvalidArgument));

  V4SignUrlRequest empty_with_empty_bound("GET", "", "test-object");
  empty_with_empty_bound.set_multiple_options(BucketBoundHostname(""));
  EXPECT_THAT(empty_with_empty_bound.Validate(),
              StatusIs(StatusCode::kInvalidArgument));

  V4SignUrlRequest invalid_with_bound("GET", "b/c", "test-object");
  invalid_with_bound.set_multiple_options(BucketBoundHostname("mydomain.tld"));
  EXPECT_THAT(invalid_with_bound.Validate(),
              StatusIs(StatusCode::kInvalidArgument));

  V4SignUrlRequest single_dot_object("GET", "test-bucket", ".");
  EXPECT_THAT(single_dot_object.Validate(),
              StatusIs(StatusCode::kInvalidArgument));

  V4SignUrlRequest double_dot_object("GET", "test-bucket", "..");
  EXPECT_THAT(double_dot_object.Validate(),
              StatusIs(StatusCode::kInvalidArgument));

  V4SignUrlRequest empty_object("GET", "test-bucket", "");
  EXPECT_STATUS_OK(empty_object.Validate());

  V4SignUrlRequest nested_dots_object("GET", "test-bucket", "a/../b");
  EXPECT_STATUS_OK(nested_dots_object.Validate());
}

struct BucketValidationCase {
  std::string label;
  std::string bucket;
  bool allow_empty;
  StatusCode expected;
};

void PrintTo(BucketValidationCase const& test_case, std::ostream* os) {
  *os << test_case.label;
}

std::string BucketValidationCaseLabel(
    ::testing::TestParamInfo<BucketValidationCase> const& info) {
  return info.param.label;
}

class ValidateSigningBucketNameTest
    : public ::testing::TestWithParam<BucketValidationCase> {};

/// @test Verify `ValidateSigningBucketName` accepts `[A-Za-z0-9._-]` bucket
/// names (and empty names only when `allow_empty` is true) and rejects dot
/// segments and disallowed characters.
TEST_P(ValidateSigningBucketNameTest, ValidatesBucketName) {
  BucketValidationCase const& test_case = GetParam();
  EXPECT_THAT(
      ValidateSigningBucketName(test_case.bucket, test_case.allow_empty),
      StatusIs(test_case.expected));
}

INSTANTIATE_TEST_SUITE_P(
    SigningBucketNames, ValidateSigningBucketNameTest,
    ::testing::Values(
        BucketValidationCase{"SimpleLowercase", "test-bucket", false,
                             StatusCode::kOk},
        BucketValidationCase{"DotsUnderscoresUppercase", "My.Bucket_123", false,
                             StatusCode::kOk},
        BucketValidationCase{"EmptyAllowed", "", true, StatusCode::kOk},
        BucketValidationCase{"EmptyDisallowed", "", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"SingleDot", ".", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"DoubleDot", "..", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"SingleDotWithAllowEmpty", ".", true,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"DoubleDotWithAllowEmpty", "..", true,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"Slash", "b/c", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"QuestionMark", "b?c", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"HashSign", "b#c", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"AtSign", "b@c", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"Colon", "b:c", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"Backslash", "b\\c", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"Space", "b c", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"CrLf", "b\r\n", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"NonAscii", "b\x80", false,
                             StatusCode::kInvalidArgument},
        BucketValidationCase{"EmbeddedNul", std::string("b\0c", 3), false,
                             StatusCode::kInvalidArgument}),
    BucketValidationCaseLabel);

/// @test Verify `V2SignUrlRequest::Validate` rejects invalid bucket names and
/// exact `.`/`..` object names while allowing empty and multi-segment object
/// names.
TEST(V2SignedUrlRequests, ValidateBucketAndObjectNames) {
  EXPECT_STATUS_OK(
      V2SignUrlRequest("GET", "my.bucket_123", "dir/file.txt").Validate());
  EXPECT_STATUS_OK(V2SignUrlRequest("GET", "test-bucket", "").Validate());
  EXPECT_STATUS_OK(V2SignUrlRequest("GET", "test-bucket", "a/../b").Validate());
  EXPECT_STATUS_OK(V2SignUrlRequest("GET", "test-bucket", "..foo").Validate());

  EXPECT_THAT(V2SignUrlRequest("GET", "", "test-object").Validate(),
              StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(V2SignUrlRequest("GET", ".", "test-object").Validate(),
              StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(V2SignUrlRequest("GET", "..", "test-object").Validate(),
              StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(V2SignUrlRequest("GET", "b/c", "test-object").Validate(),
              StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(V2SignUrlRequest("GET", "test-bucket", ".").Validate(),
              StatusIs(StatusCode::kInvalidArgument));
  EXPECT_THAT(V2SignUrlRequest("GET", "test-bucket", "..").Validate(),
              StatusIs(StatusCode::kInvalidArgument));
}

TEST(DefaultCtorsWork, Trivial) {
  EXPECT_FALSE(ExpirationTime().has_value());
  EXPECT_FALSE(AddExtensionHeaderOption().has_value());
  EXPECT_FALSE(AddQueryParameterOption().has_value());
  EXPECT_FALSE(SubResourceOption().has_value());
  EXPECT_FALSE(SignedUrlTimestamp().has_value());
  EXPECT_FALSE(SignedUrlDuration().has_value());
  EXPECT_FALSE(SigningAccount().has_value());
  EXPECT_FALSE(SigningAccountDelegates().has_value());
  EXPECT_FALSE(VirtualHostname().has_value());
  EXPECT_FALSE(BucketBoundHostname().has_value());
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

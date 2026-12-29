// Copyright 2025 Google LLC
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

#include "google/cloud/internal/http_header.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/match.h"
#include <gmock/gmock.h>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AllOf;
using ::testing::HasSubstr;
using ::testing::Not;

// TODO(#16171): MSVC is a lot pickier about the conversion operators.
//   Skip for now.
#ifndef _WIN32

using ::testing::Eq;

TEST(HttpHeaderName, ConstructorsAndConversions) {
  auto constexpr kHeaderName = "header-name";
  std::string header(kHeaderName);
  std::string_view header_view(header);

  HttpHeaderName h1(header);
  HttpHeaderName h2(header_view);
  HttpHeaderName h3(kHeaderName);

  EXPECT_THAT(std::string(h2), Eq(header));
  EXPECT_THAT(std::string_view(h3), Eq(header));
  EXPECT_THAT(static_cast<char const*>(h1), Eq(header));
}

TEST(HttpHeaderName, Empty) {
  HttpHeaderName empty;
  EXPECT_TRUE(empty.empty());
  EXPECT_THAT(std::string(empty), Eq(""));

  HttpHeaderName not_empty("header-name");
  EXPECT_FALSE(not_empty.empty());
  EXPECT_THAT(std::string(not_empty), Eq("header-name"));
}

TEST(HttpHeaderName, LogicalOperators) {
  HttpHeaderName h1("aa");
  HttpHeaderName h2("bb");
  EXPECT_TRUE(h1 < h2);
  EXPECT_FALSE(h2 < h1);
  EXPECT_FALSE(h1 == h2);
  EXPECT_FALSE(h2 == h1);
  EXPECT_TRUE(h1 != h2);
  EXPECT_TRUE(h2 != h1);
  EXPECT_FALSE(h1 > h2);
  EXPECT_TRUE(h2 > h1);
  EXPECT_TRUE(h1 >= h1);
  EXPECT_TRUE(h2 >= h1);
  EXPECT_TRUE(h1 <= h2);
  EXPECT_TRUE(h1 <= h1);
  EXPECT_TRUE(h2 >= h1);
}

TEST(HttpHeader, ConstructionAndStringFormatting) {
  HttpHeader empty;
  EXPECT_THAT(std::string(empty), Eq(""));

  HttpHeader no_value("key");
  EXPECT_THAT(std::string(no_value), Eq("key:"));

  HttpHeader single_value("key", "value");
  EXPECT_THAT(std::string(single_value), Eq("key: value"));

  HttpHeader multi_value("key", std::vector<std::string>{"value1", "value2"});
  EXPECT_THAT(std::string(multi_value), Eq("key: value1,value2"));
  HttpHeader multi_literal_value("key", {"value1", "value2"});
  EXPECT_THAT(std::string(multi_literal_value), Eq("key: value1,value2"));
}

TEST(HttpHeader, Equality) {
  HttpHeader empty;
  // Key field tests
  EXPECT_TRUE(empty == empty);
  EXPECT_FALSE(empty != empty);
  EXPECT_FALSE(empty == HttpHeader("key"));
  EXPECT_FALSE(HttpHeader("key") == empty);
  EXPECT_TRUE(HttpHeader("Key") == HttpHeader("key"));
  EXPECT_TRUE(HttpHeader("key") == HttpHeader("Key"));
  EXPECT_TRUE(HttpHeader("Content-Length") == HttpHeader("content-length"));

  // Values field tests
  EXPECT_TRUE(HttpHeader("key", "value") == HttpHeader("key", "value"));
  EXPECT_FALSE(HttpHeader("key", "value") == HttpHeader("key", "Value"));
  EXPECT_FALSE(HttpHeader("key", {"v1", "v2"}) == HttpHeader("Key", "v1"));
  EXPECT_FALSE(HttpHeader("key", {"v1", "v2"}) == HttpHeader("Key", {"v1"}));
  EXPECT_FALSE(HttpHeader("key", {"v1", "v2"}) ==
               HttpHeader("Key", {"v1", "V2"}));
  EXPECT_FALSE(HttpHeader("key", {"V1", "v2"}) ==
               HttpHeader("Key", {"v1", "V2"}));
  EXPECT_TRUE(HttpHeader("key", {"v1", "v2"}) ==
              HttpHeader("Key", {"v1", "v2"}));
  EXPECT_FALSE(HttpHeader("key", {"v1", "v2"}) ==
               HttpHeader("Key", {"v2", "v1"}));
}

TEST(HttpHeader, LessThan) {
  EXPECT_TRUE(HttpHeader("hey") < HttpHeader("key"));
  EXPECT_FALSE(HttpHeader("key") < HttpHeader("key"));
  EXPECT_FALSE(HttpHeader("key") < HttpHeader("hey"));
  EXPECT_TRUE(HttpHeader("Hey") < HttpHeader("key"));
  EXPECT_FALSE(HttpHeader("key") < HttpHeader("Key"));
  EXPECT_FALSE(HttpHeader("key") < HttpHeader("Hey"));
}

TEST(HttpHeader, IsSameKey) {
  EXPECT_TRUE(HttpHeader("key").IsSameKey("key"));
  EXPECT_TRUE(HttpHeader("Key").IsSameKey("key"));
  EXPECT_TRUE(HttpHeader("Key").IsSameKey("Key"));
  EXPECT_FALSE(HttpHeader("Key").IsSameKey("ey"));

  EXPECT_TRUE(HttpHeader("key").IsSameKey(HttpHeader("key")));
  EXPECT_TRUE(HttpHeader("Key").IsSameKey(HttpHeader("key")));
  EXPECT_TRUE(HttpHeader("Key").IsSameKey(HttpHeader("Key")));
  EXPECT_FALSE(HttpHeader("Key").IsSameKey(HttpHeader("ey")));
}

TEST(HttpHeader, DebugString) {
  HttpHeader empty;
  EXPECT_THAT(empty.DebugString(), Eq(""));

  HttpHeader no_value("key");
  EXPECT_THAT(no_value.DebugString(), Eq("key:"));

  HttpHeader short_value("key", "short");
  EXPECT_THAT(short_value.DebugString(), Eq("key: short"));

  HttpHeader long_value("key", "valuelongerthantruncatelength");
  EXPECT_THAT(long_value.DebugString(), Eq("key: valuelonge"));
}

/// @test Verify DebugString formats encryption key header values as [censored]
/// while preserving headers with no values and sibling header truncation.
TEST(HttpHeader, DebugStringEncryptionKeyHeaders) {
  EXPECT_THAT(HttpHeader("x-goog-encryption-key",
                         "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=")
                  .DebugString(),
              Eq("x-goog-encryption-key: [censored]"));
  EXPECT_THAT(HttpHeader("X-Goog-Encryption-Key", "short").DebugString(),
              Eq("x-goog-encryption-key: [censored]"));
  EXPECT_THAT(HttpHeader("x-goog-copy-source-encryption-key",
                         "QUJDRDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg=")
                  .DebugString(),
              Eq("x-goog-copy-source-encryption-key: [censored]"));
  EXPECT_THAT(HttpHeader("X-Goog-Copy-Source-Encryption-Key", {"k1", "k2"})
                  .DebugString(),
              Eq("x-goog-copy-source-encryption-key: [censored]"));
  EXPECT_THAT(HttpHeader("x-goog-encryption-key", "").DebugString(),
              Eq("x-goog-encryption-key: [censored]"));
  EXPECT_THAT(HttpHeader("x-goog-encryption-key").DebugString(),
              Eq("x-goog-encryption-key:"));
  EXPECT_THAT(HttpHeader("x-goog-encryption-key-sha256",
                         "dGVzdC1zaGEyNTYtaGFzaC12YWx1ZS0wMTIzNDU2Nzg5")
                  .DebugString(),
              Eq("x-goog-encryption-key-sha256: dGVzdC1zaG"));
  EXPECT_THAT(HttpHeader("x-goog-copy-source-encryption-key-sha256",
                         "c291cmNlLXNoYTI1Ni1oYXNoLXZhbHVlLTAxMjM0NTY3")
                  .DebugString(),
              Eq("x-goog-copy-source-encryption-key-sha256: c291cmNlLX"));
  EXPECT_THAT(HttpHeader("x-goog-encryption-algorithm", "AES256").DebugString(),
              Eq("x-goog-encryption-algorithm: AES256"));
  EXPECT_THAT(HttpHeader("x-custom-x-goog-encryption-key", "customvalue123")
                  .DebugString(),
              Eq("x-custom-x-goog-encryption-key: customvalu"));
}

TEST(HttpHeader, MergeHeader) {
  HttpHeader k1_v1("k1", "k1-value1");
  HttpHeader k2_v1("k2", "k2-value1");
  EXPECT_THAT(k1_v1.MergeHeader(k2_v1), Eq(HttpHeader("k1", "k1-value1")));
  EXPECT_THAT(k1_v1.MergeHeader(std::move(k2_v1)),
              Eq(HttpHeader("k1", "k1-value1")));

  HttpHeader k1_v2("k1", "k1-value2");
  EXPECT_THAT(k1_v1.MergeHeader(k1_v2),
              Eq(HttpHeader("k1", {"k1-value1", "k1-value2"})));
  EXPECT_THAT(k1_v2, Eq(HttpHeader("k1", "k1-value2")));
  k1_v1 = HttpHeader("k1", "k1-value1");
  EXPECT_THAT(k1_v1.MergeHeader(std::move(k1_v2)),
              Eq(HttpHeader("k1", {"k1-value1", "k1-value2"})));

  HttpHeader k1_v3("k1", "k1-value3");
  k1_v1 = HttpHeader("k1", {"k1-value1"});
  EXPECT_THAT(k1_v3.MergeHeader(k1_v1),
              Eq(HttpHeader("k1", {"k1-value3", "k1-value1"})));
  k1_v3 = HttpHeader("k1", "k1-value3");
  EXPECT_THAT(k1_v3.MergeHeader(std::move(k1_v1)),
              Eq(HttpHeader("k1", {"k1-value3", "k1-value1"})));

  HttpHeader k3_v1("k3", "k3-value10");
  HttpHeader k3_v5("k3", "k3-value5");
  EXPECT_THAT(k3_v1.MergeHeader(HttpHeader("k3", {"k3-value2", "k3-value3"}))
                  .MergeHeader(k3_v5)
                  .MergeHeader((std::move(k3_v5))),
              Eq(HttpHeader("k3", {"k3-value10", "k3-value2", "k3-value3",
                                   "k3-value5", "k3-value5"})));
}
#endif

/// @test Verify RFC 9110 section 5.6.2 token validation across all byte values.
TEST(HttpHeaderValidation, IsValidHttpHeaderName) {
  EXPECT_FALSE(IsValidHttpHeaderName(""));
  EXPECT_TRUE(IsValidHttpHeaderName("Content-Type"));
  EXPECT_TRUE(IsValidHttpHeaderName("x-goog-user-project"));
  EXPECT_TRUE(IsValidHttpHeaderName("!#$%&'*+-.^_`|~09AZaz"));

  EXPECT_FALSE(IsValidHttpHeaderName("x-foo\r\nx-bar"));
  EXPECT_FALSE(IsValidHttpHeaderName("x-foo\nx-bar"));
  EXPECT_FALSE(IsValidHttpHeaderName("x-foo: bar"));
  EXPECT_FALSE(IsValidHttpHeaderName("x-foo;"));
  EXPECT_FALSE(IsValidHttpHeaderName("x foo"));
  EXPECT_FALSE(IsValidHttpHeaderName("x\tfoo"));
  EXPECT_FALSE(IsValidHttpHeaderName(std::string_view("x-foo\0bar", 9)));

  std::string_view constexpr kPunct = "!#$%&'*+-.^_`|~";
  for (int code = 0; code < 256; ++code) {
    auto const c = static_cast<char>(code);
    std::string const s(1, c);
    bool const expected =
        (code >= '0' && code <= '9') || (code >= 'A' && code <= 'Z') ||
        (code >= 'a' && code <= 'z') || absl::StrContains(kPunct, c);
    EXPECT_EQ(IsValidHttpHeaderName(s), expected) << "byte=" << code;
  }
}

/// @test Verify RFC 9110 section 5.5 header value validation across all bytes.
TEST(HttpHeaderValidation, IsValidHttpHeaderValue) {
  EXPECT_TRUE(IsValidHttpHeaderValue(""));
  EXPECT_TRUE(IsValidHttpHeaderValue("\"etag\""));
  EXPECT_TRUE(IsValidHttpHeaderValue("application/json; charset=UTF-8"));
  EXPECT_TRUE(IsValidHttpHeaderValue("tab\tseparated value"));
  EXPECT_TRUE(IsValidHttpHeaderValue("utf8-\xc3\xa9"));

  EXPECT_FALSE(
      IsValidHttpHeaderValue("\"etag\"\r\nx-goog-user-project: probe"));
  EXPECT_FALSE(IsValidHttpHeaderValue("\"etag\"\nx-goog-user-project: probe"));
  EXPECT_FALSE(IsValidHttpHeaderValue("value\r"));
  EXPECT_FALSE(
      IsValidHttpHeaderValue(std::string_view("text/plain\0x-probe: 1", 21)));

  for (int code = 0; code < 256; ++code) {
    auto const c = static_cast<char>(code);
    std::string const s(1, c);
    bool const expected = (code == '\t') || (code >= 0x20 && code != 0x7f);
    EXPECT_EQ(IsValidHttpHeaderValue(s), expected) << "byte=" << code;
  }
}

/// @test Verify ValidateHttpHeader accepts valid headers and rejects invalid
/// names and values without echoing raw control/secret values.
TEST(HttpHeaderValidation, ValidateHttpHeader) {
  EXPECT_THAT(ValidateHttpHeader(HttpHeader("Expect")), IsOk());
  EXPECT_THAT(ValidateHttpHeader(HttpHeader("Transfer-Encoding", "")), IsOk());
  EXPECT_THAT(ValidateHttpHeader(HttpHeader("If-None-Match", "\"etag\"")),
              IsOk());
  EXPECT_THAT(ValidateHttpHeader(
                  HttpHeader("X-Multi", {"val1", "val\t2", "obs-\xc3\xa9"})),
              IsOk());

  EXPECT_THAT(ValidateHttpHeader(HttpHeader{}),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Invalid HTTP header name")));
  EXPECT_THAT(ValidateHttpHeader(HttpHeader("", "value")),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Invalid HTTP header name")));
  EXPECT_THAT(ValidateHttpHeader(HttpHeader("bad:name", "value")),
              StatusIs(StatusCode::kInvalidArgument,
                       AllOf(HasSubstr("Invalid HTTP header name"),
                             Not(HasSubstr("bad:name")))));
  EXPECT_THAT(ValidateHttpHeader(HttpHeader("bad;name", "value")),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Invalid HTTP header name")));
  EXPECT_THAT(ValidateHttpHeader(HttpHeader("bad\r\nname", "value")),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Invalid HTTP header name")));

  EXPECT_THAT(
      ValidateHttpHeader(HttpHeader("If-None-Match",
                                    "\"etag\"\r\nx-goog-user-project: probe")),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Invalid HTTP header value for 'if-none-match'"),
                     Not(HasSubstr("probe")))));
  EXPECT_THAT(
      ValidateHttpHeader(
          HttpHeader("Authorization", "Bearer secret-token\nx-injected: 1")),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Invalid HTTP header value for 'authorization'"),
                     Not(HasSubstr("secret-token")))));
  EXPECT_THAT(
      ValidateHttpHeader(HttpHeader("Content-Type",
                                    std::string("text/plain\0x-probe: 1", 21))),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("Invalid HTTP header value for 'content-type'")));
  EXPECT_THAT(
      ValidateHttpHeader(HttpHeader("X-Multi", {"good", "bad\x7fvalue"})),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("Invalid HTTP header value for 'x-multi'")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

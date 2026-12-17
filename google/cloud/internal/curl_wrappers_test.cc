// Copyright 2021 Google LLC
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

#include "google/cloud/internal/curl_wrappers.h"
#include "google/cloud/internal/curl_options.h"
#include <gmock/gmock.h>
#include <ostream>
#include <string_view>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::testing::Eq;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

TEST(CurlWrappers, VersionToCurlCode) {
  struct Test {
    std::string version;
    std::int64_t expected;
  } cases[] = {
      {"", CURL_HTTP_VERSION_NONE},     {"default", CURL_HTTP_VERSION_NONE},
      {"1.0", CURL_HTTP_VERSION_1_0},   {"1.1", CURL_HTTP_VERSION_1_1},
#if CURL_AT_LEAST_VERSION(7, 33, 0)
      {"2.0", CURL_HTTP_VERSION_2_0},
#endif  // CURL >= 7.33.0
#if CURL_AT_LEAST_VERSION(7, 47, 0)
      {"2TLS", CURL_HTTP_VERSION_2TLS},
#endif  // CURL >= 7.47.0
#if CURL_AT_LEAST_VERSION(7, 66, 0)
      {"3", CURL_HTTP_VERSION_3},
#endif  // CURL >= 7.66.0
  };
  for (auto const& test : cases) {
    SCOPED_TRACE("Testing with <" + test.version + ">");
    EXPECT_EQ(test.expected, VersionToCurlCode(test.version));
  }
}

TEST(CurlWrappers, DebugSendHeader) {
  struct TestCasse {
    std::string input;
    std::string expected;
  } cases[] = {
      {R"""(header1: no-marker-no-nl)""",
       R"""(>> curl(Send Header): header1: no-marker-no-nl)"""},
      {R"""(header1: no-marker-w-nl
)""",
       R"""(>> curl(Send Header): header1: no-marker-w-nl
)"""},
      {R"""(header1: no-marker-w-nl-and-data
header2: value2
)""",
       R"""(>> curl(Send Header): header1: no-marker-w-nl-and-data
header2: value2
)"""},

      {R"""(header1: short-no-nl
authorization: Bearer 012345678901234567890123456789)""",
       R"""(>> curl(Send Header): header1: short-no-nl
authorization: Bearer 012345678901234567890123456789)"""},
      {R"""(header1: short-w-nl
authorization: Bearer 012345678901234567890123456789
)""",
       R"""(>> curl(Send Header): header1: short-w-nl
authorization: Bearer 012345678901234567890123456789
)"""},
      {R"""(header1: short-w-nl-and-data
authorization: Bearer 012345678901234567890123456789
header2: value2
)""",
       R"""(>> curl(Send Header): header1: short-w-nl-and-data
authorization: Bearer 012345678901234567890123456789
header2: value2
)"""},

      {R"""(header1: exact-no-nl
authorization: Bearer 01234567890123456789012345678912)""",
       R"""(>> curl(Send Header): header1: exact-no-nl
authorization: Bearer 01234567890123456789012345678912)"""},
      {R"""(header1: exact-w-nl
authorization: Bearer 01234567890123456789012345678912
)""",
       R"""(>> curl(Send Header): header1: exact-w-nl
authorization: Bearer 01234567890123456789012345678912
)"""},
      {R"""(header1: exact-w-nl-and-data
authorization: Bearer 01234567890123456789012345678912
header2: value2
)""",
       R"""(>> curl(Send Header): header1: exact-w-nl-and-data
authorization: Bearer 01234567890123456789012345678912
header2: value2
)"""},

      {R"""(header1: long-no-nl
authorization: Bearer 012345678901234567890123456789123456)""",
       R"""(>> curl(Send Header): header1: long-no-nl
authorization: Bearer 01234567890123456789012345678912...<truncated>...)"""},
      {R"""(header1: long-w-nl
authorization: Bearer 012345678901234567890123456789123456
)""",
       R"""(>> curl(Send Header): header1: long-w-nl
authorization: Bearer 01234567890123456789012345678912...<truncated>...
)"""},
      {R"""(header1: long-w-nl-and-data
authorization: Bearer 012345678901234567890123456789123456
header2: value2
)""",
       R"""(>> curl(Send Header): header1: long-w-nl-and-data
authorization: Bearer 01234567890123456789012345678912...<truncated>...
header2: value2
)"""},
  };

  for (auto const& test : cases) {
    EXPECT_EQ(test.expected,
              DebugSendHeader(test.input.data(), test.input.size()));
  }
}

TEST(CurlWrappers, DebugInfo) {
  struct TestCasse {
    std::string input;
    std::string expected;
  } cases[] = {
      {R"""(no-marker-no-nl)""", R"""(== curl(Info): no-marker-no-nl)"""},
      {R"""(no-marker-w-nl
)""",
       R"""(== curl(Info): no-marker-w-nl
)"""},

      {R"""([HTTP/2] [1] [authorization: Bearer 012345678901234567890123456789)""",
       R"""(== curl(Info): [HTTP/2] [1] [authorization: Bearer 012345678901234567890123456789)"""},
      {R"""([HTTP/2] [1] [authorization: Bearer 01234567890123456789012345678912)""",
       R"""(== curl(Info): [HTTP/2] [1] [authorization: Bearer 01234567890123456789012345678912)"""},

      {R"""([HTTP/2] [1] [authorization: Bearer 012345678901234567890123456789123456)""",
       R"""(== curl(Info): [HTTP/2] [1] [authorization: Bearer 01234567890123456789012345678912...<truncated>...)"""},
  };

  for (auto const& test : cases) {
    EXPECT_EQ(test.expected, DebugInfo(test.input.data(), test.input.size()));
  }
}

struct DebugHeaderCase {
  std::string name;
  std::string input;
  std::string expected;
};

void PrintTo(DebugHeaderCase const& c, std::ostream* os) { *os << c.name; }

class DebugSendHeaderEncryptionKeyHeadersTest
    : public ::testing::TestWithParam<DebugHeaderCase> {};

/// @test Verify DebugSendHeader formats encryption key header values as
/// [censored] while preserving line endings, sibling headers, and Bearer
/// truncation.
TEST_P(DebugSendHeaderEncryptionKeyHeadersTest, FormatsLine) {
  DebugHeaderCase const& test = GetParam();
  EXPECT_THAT(DebugSendHeader(test.input.data(), test.input.size()),
              Eq(test.expected));
}

INSTANTIATE_TEST_SUITE_P(
    CurlWrappers, DebugSendHeaderEncryptionKeyHeadersTest,
    ::testing::Values(
        DebugHeaderCase{
            "EncryptionKeyNoNewline",
            "x-goog-encryption-key: "
            "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=",
            ">> curl(Send Header): x-goog-encryption-key: [censored]"},
        DebugHeaderCase{
            "EncryptionKeyLf",
            "x-goog-encryption-key: "
            "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\n"},
        DebugHeaderCase{
            "EncryptionKeyCrLf",
            "x-goog-encryption-key: "
            "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=\r\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\r\n"},
        DebugHeaderCase{
            "CopySourceEncryptionKeyNoNewline",
            "x-goog-copy-source-encryption-key: "
            "QUJDRDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg=",
            ">> curl(Send Header): x-goog-copy-source-encryption-key: "
            "[censored]"},
        DebugHeaderCase{
            "CopySourceEncryptionKeyLf",
            "x-goog-copy-source-encryption-key: "
            "QUJDRDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg=\n",
            ">> curl(Send Header): x-goog-copy-source-encryption-key: "
            "[censored]\n"},
        DebugHeaderCase{
            "CopySourceEncryptionKeyCrLf",
            "x-goog-copy-source-encryption-key: "
            "QUJDRDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg=\r\n",
            ">> curl(Send Header): x-goog-copy-source-encryption-key: "
            "[censored]\r\n"},
        DebugHeaderCase{
            "MixedCaseHeaders",
            "X-Goog-Encryption-Key: value1\r\n"
            "X-Goog-Copy-Source-Encryption-Key: value2\r\n",
            ">> curl(Send Header): X-Goog-Encryption-Key: [censored]\r\n"
            "X-Goog-Copy-Source-Encryption-Key: [censored]\r\n"},
        DebugHeaderCase{
            "MultiLineWithBearerAndSiblings",
            "authorization: Bearer 012345678901234567890123456789123456\n"
            "x-goog-encryption-key: "
            "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=\n"
            "x-goog-encryption-key-sha256: key-hash\n"
            "x-goog-copy-source-encryption-key: "
            "QUJDRDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg=\n"
            "x-goog-copy-source-encryption-key-sha256: source-hash\n"
            "host: storage.googleapis.com\n",
            ">> curl(Send Header): authorization: Bearer "
            "01234567890123456789012345678912...<truncated>...\n"
            "x-goog-encryption-key: [censored]\n"
            "x-goog-encryption-key-sha256: key-hash\n"
            "x-goog-copy-source-encryption-key: [censored]\n"
            "x-goog-copy-source-encryption-key-sha256: source-hash\n"
            "host: storage.googleapis.com\n"},
        DebugHeaderCase{
            "DuplicateKeyLines",
            "x-goog-encryption-key: first\r\n"
            "x-goog-encryption-key: second\r\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\r\n"
            "x-goog-encryption-key: [censored]\r\n"},
        DebugHeaderCase{
            "NoSpaceAfterColon", "x-goog-encryption-key:value",
            ">> curl(Send Header): x-goog-encryption-key: [censored]"},
        DebugHeaderCase{
            "EmptyValueWithSpace", "x-goog-encryption-key: \r\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\r\n"},
        DebugHeaderCase{
            "EmptyValueNoSpace", "x-goog-encryption-key:\r\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\r\n"},
        DebugHeaderCase{
            "ValueStartingWithBearer",
            "x-goog-encryption-key: Bearer "
            "012345678901234567890123456789123456\r\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\r\n"},
        DebugHeaderCase{
            "ValueStartingWithBearerBeforeAuthorization",
            "x-goog-encryption-key: Bearer "
            "012345678901234567890123456789123456\n"
            "authorization: Bearer 012345678901234567890123456789123456\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\n"
            "authorization: Bearer "
            "01234567890123456789012345678912...<truncated>...\n"},
        DebugHeaderCase{
            "LeftmostHeaderWinsOnSameLine",
            "x-goog-copy-source-encryption-key: val1 x-goog-encryption-key: "
            "val2\r\n",
            ">> curl(Send Header): x-goog-copy-source-encryption-key: "
            "[censored]\r\n"},
        DebugHeaderCase{
            "TabPrecededHeader", "\tx-goog-encryption-key: value\r\n",
            ">> curl(Send Header): \tx-goog-encryption-key: [censored]\r\n"},
        DebugHeaderCase{
            "BlankLinesPreservedLf", "x-goog-encryption-key: value\n\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\n\n"},
        DebugHeaderCase{"BlankLinesPreservedCrLf",
                        "x-goog-encryption-key: value\r\n\r\n",
                        ">> curl(Send Header): x-goog-encryption-key: "
                        "[censored]\r\n\r\n"},
        DebugHeaderCase{
            "TrailingCarriageReturnOnly", "x-goog-encryption-key: value\r",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\r"},
        DebugHeaderCase{
            "UnbracketedValueEndingInClosingBracket",
            "x-goog-encryption-key: value]\r\n",
            ">> curl(Send Header): x-goog-encryption-key: [censored]\r\n"},
        DebugHeaderCase{"EmptyPayload", "", ">> curl(Send Header): "},
        DebugHeaderCase{
            "SiblingAndNearMissHeadersUnchanged",
            "x-goog-encryption-key-sha256: key-hash\r\n"
            "x-goog-copy-source-encryption-key-sha256: source-hash\r\n"
            "x-goog-encryption-algorithm: AES256\r\n"
            "my-x-goog-encryption-key: value\r\n",
            ">> curl(Send Header): x-goog-encryption-key-sha256: key-hash\r\n"
            "x-goog-copy-source-encryption-key-sha256: source-hash\r\n"
            "x-goog-encryption-algorithm: AES256\r\n"
            "my-x-goog-encryption-key: value\r\n"}),
    [](::testing::TestParamInfo<DebugHeaderCase> const& info) {
      return info.param.name;
    });

class DebugInfoEncryptionKeyHeadersTest
    : public ::testing::TestWithParam<DebugHeaderCase> {};

/// @test Verify DebugInfo formats bracketed HTTP/2 and HTTP/3 encryption key
/// header traces as [censored] while preserving non-matching headers.
TEST_P(DebugInfoEncryptionKeyHeadersTest, FormatsLine) {
  DebugHeaderCase const& test = GetParam();
  EXPECT_THAT(DebugInfo(test.input.data(), test.input.size()),
              Eq(test.expected));
}

INSTANTIATE_TEST_SUITE_P(
    CurlWrappers, DebugInfoEncryptionKeyHeadersTest,
    ::testing::Values(
        DebugHeaderCase{"Http2EncryptionKey",
                        "[HTTP/2] [1] [x-goog-encryption-key: "
                        "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=]\n",
                        "== curl(Info): [HTTP/2] [1] [x-goog-encryption-key: "
                        "[censored]]\n"},
        DebugHeaderCase{
            "Http2CopySourceEncryptionKey",
            "[HTTP/2] [1] [x-goog-copy-source-encryption-key: "
            "QUJDRDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg=]\n",
            "== curl(Info): [HTTP/2] [1] [x-goog-copy-source-encryption-key: "
            "[censored]]\n"},
        DebugHeaderCase{"Http3EncryptionKey",
                        "[HTTP/3] [0] [x-goog-encryption-key: "
                        "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=]\n",
                        "== curl(Info): [HTTP/3] [0] [x-goog-encryption-key: "
                        "[censored]]\n"},
        DebugHeaderCase{
            "H2H3EncryptionKey",
            "h2h3 [x-goog-encryption-key: "
            "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=]\n",
            "== curl(Info): h2h3 [x-goog-encryption-key: [censored]]\n"},
        DebugHeaderCase{
            "SpacePrecededTraceHeader",
            "[1] header: x-goog-encryption-key: "
            "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=\n",
            "== curl(Info): [1] header: x-goog-encryption-key: [censored]\n"},
        DebugHeaderCase{
            "UnclosedBracketEncryptionKey",
            "[HTTP/2] [1] [x-goog-encryption-key: "
            "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=",
            "== curl(Info): [HTTP/2] [1] [x-goog-encryption-key: [censored]"},
        DebugHeaderCase{"ValueContainingClosingBracket",
                        "[HTTP/2] [1] [x-goog-encryption-key: part1]part2]\n",
                        "== curl(Info): [HTTP/2] [1] [x-goog-encryption-key: "
                        "[censored]]\n"},
        DebugHeaderCase{
            "SiblingAndNearMissHeadersUnchanged",
            "[HTTP/2] [1] [x-goog-encryption-key-sha256: key-hash]\n"
            "[HTTP/2] [1] [my-x-goog-encryption-key: value]\n",
            "== curl(Info): [HTTP/2] [1] [x-goog-encryption-key-sha256: "
            "key-hash]\n"
            "[HTTP/2] [1] [my-x-goog-encryption-key: value]\n"}),
    [](::testing::TestParamInfo<DebugHeaderCase> const& info) {
      return info.param.name;
    });

TEST(CurlWrappers, CurlInitializeOptions) {
  auto defaults = CurlInitializeOptions({});
  EXPECT_TRUE(defaults.get<EnableCurlSslLockingOption>());
  EXPECT_TRUE(defaults.get<EnableCurlSigpipeHandlerOption>());

  auto override1 =
      CurlInitializeOptions(Options{}.set<EnableCurlSslLockingOption>(false));
  EXPECT_FALSE(override1.get<EnableCurlSslLockingOption>());
  EXPECT_TRUE(override1.get<EnableCurlSigpipeHandlerOption>());

  auto override2 = CurlInitializeOptions(
      Options{}.set<EnableCurlSigpipeHandlerOption>(false));
  EXPECT_TRUE(override2.get<EnableCurlSslLockingOption>());
  EXPECT_FALSE(override2.get<EnableCurlSigpipeHandlerOption>());
}

TEST(CurlWrappers, AppendHeaderData) {
  std::string_view inputs[] = {
      "HTTP/1.1 200 OK\r\n",
      "X-Test1: value1\r\n",
      "X-Test1: value2\r\n",
      "X-Test2: value",
      "X-Test2: a:b:c\r\n",
      "X-Test3:v3\r\n",
      "X-Test3:    v4\r\n",
      "",
      "\r",
      "\n",
  };
  CurlReceivedHeaders headers;
  for (auto v : inputs) CurlAppendHeaderData(headers, v.data(), v.size());
  EXPECT_THAT(headers,
              UnorderedElementsAre(
                  Pair("http/1.1 200 ok", ""), Pair("x-test1", "value1"),
                  Pair("x-test1", "value2"), Pair("x-test2", "a:b:c"),
                  Pair("x-test3", "v3"), Pair("x-test3", "v4")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

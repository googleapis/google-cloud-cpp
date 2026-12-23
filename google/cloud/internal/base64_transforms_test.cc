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

#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/type_traits.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::StatusIs;
using ::testing::ContainsRegex;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Not;

TEST(Base64, RoundTrip) {
  std::vector<std::pair<std::string, std::string>> test_cases = {
      {"abcd", "YWJjZA=="},
      {"abcde", "YWJjZGU="},
      {"abcdef", "YWJjZGVm"},
      {"abcdefg", "YWJjZGVmZw=="},
      {"abcdefgh", "YWJjZGVmZ2g="},
      {"abcdefghi", "YWJjZGVmZ2hp"},
      {"abcdefghij", "YWJjZGVmZ2hpag=="},
      {"abcdefghijk", "YWJjZGVmZ2hpams="},
      {"abcdefghijkl", "YWJjZGVmZ2hpamts"},
      {"abcdefghijklm", "YWJjZGVmZ2hpamtsbQ=="},
      {"abcdefghijklmn", "YWJjZGVmZ2hpamtsbW4="},
      {"abcdefghijklmno", "YWJjZGVmZ2hpamtsbW5v"},
      {"abcdefghijklmnop", "YWJjZGVmZ2hpamtsbW5vcA=="},
      {"abcdefghijklmnopq", "YWJjZGVmZ2hpamtsbW5vcHE="},
      {"abcdefghijklmnopqr", "YWJjZGVmZ2hpamtsbW5vcHFy"},
      {"abcdefghijklmnopqrs", "YWJjZGVmZ2hpamtsbW5vcHFycw=="},
      {"abcdefghijklmnopqrst", "YWJjZGVmZ2hpamtsbW5vcHFyc3Q="},
      {"abcdefghijklmnopqrstu", "YWJjZGVmZ2hpamtsbW5vcHFyc3R1"},
      {"abcdefghijklmnopqrstuv", "YWJjZGVmZ2hpamtsbW5vcHFyc3R1dg=="},
      {"abcdefghijklmnopqrstuvw", "YWJjZGVmZ2hpamtsbW5vcHFyc3R1dnc="},
      {"abcdefghijklmnopqrstuvwx", "YWJjZGVmZ2hpamtsbW5vcHFyc3R1dnd4"},
      {"abcdefghijklmnopqrstuvwxy", "YWJjZGVmZ2hpamtsbW5vcHFyc3R1dnd4eQ=="},
      {"abcdefghijklmnopqrstuvwxyz", "YWJjZGVmZ2hpamtsbW5vcHFyc3R1dnd4eXo="},
  };
  for (auto const& test_case : test_cases) {
    Base64Encoder enc;
    for (auto c : test_case.first) enc.PushBack(c);
    auto const encoded = std::move(enc).FlushAndPad();
    EXPECT_EQ(test_case.second, encoded);
    EXPECT_STATUS_OK(ValidateBase64String(encoded)) << test_case.first;
    Base64Decoder dec(encoded);
    auto const decoded = std::string{dec.begin(), dec.end()};
    EXPECT_EQ(test_case.first, decoded);
  }
}

TEST(Base64, RFC4648TestVectors) {
  // https://tools.ietf.org/html/rfc4648#section-10
  std::vector<std::pair<std::string, std::string>> test_cases = {
      {"", ""},
      {"a", "YQ=="},
      {"ab", "YWI="},
      {"abc", "YWJj"},
      {"abcd", "YWJjZA=="},
      {"abcde", "YWJjZGU="},
      {"abcdef", "YWJjZGVm"},
  };
  for (auto const& test_case : test_cases) {
    Base64Encoder enc;
    for (auto c : test_case.first) enc.PushBack(c);
    auto const encoded = std::move(enc).FlushAndPad();
    EXPECT_EQ(test_case.second, encoded);
    EXPECT_STATUS_OK(ValidateBase64String(encoded)) << test_case.first;
    Base64Decoder dec(encoded);
    auto const decoded = std::string{dec.begin(), dec.end()};
    EXPECT_EQ(test_case.first, decoded);
  }
}

TEST(Base64, WikiExample) {
  // https://en.wikipedia.org/wiki/Base64#Examples
  std::string const plain =
      "Man is distinguished, not only by his reason, but by this singular "
      "passion from other animals, which is a lust of the mind, that by a "
      "perseverance of delight in the continued and indefatigable generation "
      "of knowledge, exceeds the short vehemence of any carnal pleasure.";
  std::string const expected =
      "TWFuIGlzIGRpc3Rpbmd1aXNoZWQsIG5vdCBvbmx5IGJ5IGhpcyByZWFzb24sIGJ1dCBieSB0"
      "aGlzIHNpbmd1bGFyIHBhc3Npb24gZnJvbSBvdGhlciBhbmltYWxzLCB3aGljaCBpcyBhIGx1"
      "c3Qgb2YgdGhlIG1pbmQsIHRoYXQgYnkgYSBwZXJzZXZlcmFuY2Ugb2YgZGVsaWdodCBpbiB0"
      "aGUgY29udGludWVkIGFuZCBpbmRlZmF0aWdhYmxlIGdlbmVyYXRpb24gb2Yga25vd2xlZGdl"
      "LCBleGNlZWRzIHRoZSBzaG9ydCB2ZWhlbWVuY2Ugb2YgYW55IGNhcm5hbCBwbGVhc3VyZS4"
      "=";

  Base64Encoder enc;
  for (auto c : plain) enc.PushBack(c);
  auto const actual = std::move(enc).FlushAndPad();
  EXPECT_EQ(actual, expected);
  EXPECT_STATUS_OK(ValidateBase64String(actual));
  Base64Decoder dec(actual);
  auto const decoded = std::string{dec.begin(), dec.end()};
  EXPECT_EQ(plain, decoded);
}

TEST(Base64, ValidateBase64StringFailures) {
  // Bad lengths.
  for (std::string const base64 : {"x", "xx", "xxx"}) {
    auto status = ValidateBase64String(base64);
    EXPECT_THAT(status, StatusIs(Not(StatusCode::kOk),
                                 ContainsRegex("Invalid base64.*at offset 0")));
  }

  for (std::string const base64 : {"xxxxx", "xxxxxx", "xxxxxxx"}) {
    auto status = ValidateBase64String(base64);
    EXPECT_THAT(status, StatusIs(Not(StatusCode::kOk),
                                 ContainsRegex("Invalid base64.*at offset 4")));
  }

  // Chars outside base64 alphabet.
  for (std::string const base64 : {".xxx", "x.xx", "xx.x", "xxx.", "xx.="}) {
    auto status = ValidateBase64String(base64);
    EXPECT_THAT(status, StatusIs(Not(StatusCode::kOk),
                                 ContainsRegex("Invalid base64.*at offset 0")));
  }

  // Non-zero padding bits.
  for (std::string const base64 : {"xx==", "xxx="}) {
    auto status = ValidateBase64String(base64);
    EXPECT_THAT(status, StatusIs(Not(StatusCode::kOk),
                                 ContainsRegex("Invalid base64.*at offset 0")));
  }
}

TEST(Base64, UrlsafeBase64Encode) {
  // Produced input using:
  //     echo 'TG9yZ+W0gaXBz/dW1cMACg==' | openssl base64 -d | od -t x1
  std::vector<std::uint8_t> input{
      0x4c, 0x6f, 0x72, 0x67, 0xe5, 0xb4, 0x81, 0xa5,
      0xc1, 0xcf, 0xf7, 0x56, 0xd5, 0xc3, 0x00, 0x0a,
  };
  EXPECT_EQ("TG9yZ-W0gaXBz_dW1cMACg", UrlsafeBase64Encode(input));
}

TEST(Base64, UrlsafeBase64EncodeWithPadding) {
  std::vector<std::uint8_t> input{
      0x4c, 0x6f, 0x72, 0x67, 0xe5, 0xb4, 0x81, 0xa5,
      0xc1, 0xcf, 0xf7, 0x56, 0xd5, 0xc3, 0x00, 0x0a,
  };
  EXPECT_EQ("TG9yZ-W0gaXBz_dW1cMACg==", UrlsafeBase64EncodeWithPadding(input));
}

TEST(Base64, Base64Decode) {
  // Produced input using:
  //     echo 'TG9yZ+W0gaXBz/dW1cMACg==' | openssl base64 -d | od -t x1
  std::vector<std::uint8_t> expected{
      0x4c, 0x6f, 0x72, 0x67, 0xe5, 0xb4, 0x81, 0xa5,
      0xc1, 0xcf, 0xf7, 0x56, 0xd5, 0xc3, 0x00, 0x0a,
  };
  EXPECT_THAT(UrlsafeBase64Decode("TG9yZ-W0gaXBz_dW1cMACg").value(),
              ElementsAreArray(expected));
}

TEST(Base64, Base64DecodePadding) {
  // Produced input using:
  // cSpell:disable
  // $ echo -n 'A' | openssl base64 -e
  // QQ==
  // $ echo -n 'AB' | openssl base64 -e
  // QUI=
  // $ echo -n 'ABC' | openssl base64 -e
  // QUJD
  // $ echo -n 'ABCD' | openssl base64 -e
  // QUJDRAo=
  // cSpell:enable

  EXPECT_THAT(UrlsafeBase64Decode("QQ").value(), ElementsAre('A'));
  EXPECT_THAT(UrlsafeBase64Decode("QUI").value(), ElementsAre('A', 'B'));
  EXPECT_THAT(UrlsafeBase64Decode("QUJD").value(), ElementsAre('A', 'B', 'C'));
  EXPECT_THAT(UrlsafeBase64Decode("QUJDRA").value(),
              ElementsAre('A', 'B', 'C', 'D'));
}

TEST(Base64, StdByteRoundTrip) {
  std::vector<std::byte> const input = {
      std::byte{0x4c}, std::byte{0x6f}, std::byte{0x72}, std::byte{0x67},
      std::byte{0xe5}, std::byte{0xb4}, std::byte{0x81}, std::byte{0xa5},
      std::byte{0xc1}, std::byte{0xcf}, std::byte{0xf7}, std::byte{0x56},
      std::byte{0xd5}, std::byte{0xc3}, std::byte{0x00}, std::byte{0x0a},
  };
  Base64Encoder enc;
  for (std::byte b : input) enc.PushBack(b);
  std::string const encoded = std::move(enc).FlushAndPad();
  EXPECT_EQ("TG9yZ+W0gaXBz/dW1cMACg==", encoded);

  Base64Decoder dec(encoded);
  std::vector<std::byte> const decoded(dec.byte_begin(), dec.byte_end());
  EXPECT_THAT(decoded, ElementsAreArray(input));

  EXPECT_EQ("TG9yZ-W0gaXBz_dW1cMACg", UrlsafeBase64Encode(input));
  EXPECT_EQ("TG9yZ-W0gaXBz_dW1cMACg==", UrlsafeBase64EncodeWithPadding(input));

  // Verify post-increment on ByteIterator as well.
  auto it = dec.byte_begin();
  ASSERT_NE(it, dec.byte_end());
  std::byte const first = *it++;
  EXPECT_EQ(first, std::byte{0x4c});
  EXPECT_EQ(*it, std::byte{0x6f});
}

TEST(Base64, StdByteEmptyRoundTrip) {
  Base64Encoder enc;
  std::string const encoded = std::move(enc).FlushAndPad();
  EXPECT_EQ("", encoded);
  Base64Decoder dec(encoded);
  std::vector<std::byte> const decoded(dec.byte_begin(), dec.byte_end());
  EXPECT_TRUE(decoded.empty());
}

TEST(ByteTypeTraits, DetectionAndAsStringView) {
  static_assert(HasStdByteValueType<std::vector<std::byte>>::value);
  static_assert(HasStdByteValueType<std::vector<std::byte> const&>::value);
  static_assert(HasStdByteValueType<std::deque<std::byte>>::value);
  static_assert(HasStdByteValueType<std::list<std::byte>>::value);
  static_assert(!HasStdByteValueType<std::string>::value);
  static_assert(!HasStdByteValueType<std::vector<std::uint8_t>>::value);
  static_assert(!HasStdByteValueType<int>::value);

  static_assert(IsStdByteIterator<std::byte*>::value);
  static_assert(IsStdByteIterator<std::byte const*>::value);
  static_assert(IsStdByteIterator<std::byte* const>::value);
  static_assert(IsStdByteIterator<std::byte const* const&>::value);
  static_assert(IsStdByteIterator<std::vector<std::byte>::iterator>::value);
  static_assert(
      IsStdByteIterator<std::vector<std::byte>::iterator const&>::value);
  static_assert(IsStdByteIterator<std::list<std::byte>::const_iterator>::value);
  static_assert(!IsStdByteIterator<std::byte volatile*>::value);
  static_assert(!IsStdByteIterator<void*>::value);
  static_assert(!IsStdByteIterator<void const*>::value);
  static_assert(!IsStdByteIterator<char const*>::value);
  static_assert(!IsStdByteIterator<int>::value);

  static_assert(IsContiguousByteRange<std::vector<std::byte>>::value);
  static_assert(IsContiguousByteRange<std::vector<std::byte> const&>::value);
  static_assert(IsContiguousByteRange<std::array<std::byte, 4>>::value);
  static_assert(IsContiguousByteRange<std::array<std::byte, 0>>::value);
  static_assert(IsContiguousByteRange<std::byte[4]>::value);
  static_assert(IsContiguousByteRange<std::byte const(&)[4]>::value);
  struct MutableSpanLike {
    std::byte* ptr = nullptr;
    std::size_t n = 0;
    std::byte* data() const { return ptr; }
    std::size_t size() const { return n; }
  };
  struct ConstSpanLike {
    std::byte const* ptr = nullptr;
    std::size_t n = 0;
    std::byte const* data() const { return ptr; }
    std::size_t size() const { return n; }
  };
  struct VolatileSpanLike {
    std::byte volatile* ptr = nullptr;
    std::size_t n = 0;
    std::byte volatile* data() const { return ptr; }
    std::size_t size() const { return n; }
  };
  static_assert(IsContiguousByteRange<MutableSpanLike>::value);
  static_assert(IsContiguousByteRange<ConstSpanLike>::value);
  static_assert(!IsContiguousByteRange<VolatileSpanLike>::value);
  static_assert(!IsContiguousByteRange<std::list<std::byte>>::value);
  static_assert(!IsContiguousByteRange<std::deque<std::byte>>::value);
  static_assert(!IsContiguousByteRange<std::string>::value);
  static_assert(!IsContiguousByteRange<std::string_view>::value);
  static_assert(!IsContiguousByteRange<char const*>::value);
  static_assert(!IsContiguousByteRange<char[4]>::value);
  static_assert(!IsContiguousByteRange<std::vector<char>>::value);
  static_assert(!IsContiguousByteRange<std::vector<std::uint8_t>>::value);
  static_assert(!IsContiguousByteRange<std::byte const*>::value);
  static_assert(!IsContiguousByteRange<void>::value);

  std::vector<std::byte> const empty;
  EXPECT_EQ(AsStringView(empty), "");
  EXPECT_EQ(AsStringView(nullptr, 0), "");
  EXPECT_EQ(AsStringView(nullptr, 5), "");

  std::array<std::byte, 3> const bytes = {std::byte{'a'}, std::byte{0x00},
                                          std::byte{'z'}};
  EXPECT_EQ(AsStringView(bytes), std::string_view("a\0z", 3));
  EXPECT_EQ(AsStringView(bytes.data(), bytes.size()),
            std::string_view("a\0z", 3));
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

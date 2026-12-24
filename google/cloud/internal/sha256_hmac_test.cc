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

#include "google/cloud/internal/sha256_hmac.h"
#include "google/cloud/internal/sha256_hash.h"
#include "google/cloud/internal/type_traits.h"
#include <gmock/gmock.h>
#include <cstddef>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

TEST(Sha256Hmac, WikipediaString) {
  // https://en.wikipedia.org/wiki/HMAC lists these values, but you can also get
  // them using:
  //    echo -n "The quick brown fox jumps over the lazy dog" |
  //    openssl dgst -sha256 -hex -mac HMAC -macopt key:key
  auto data = std::string{"The quick brown fox jumps over the lazy dog"};
  // Compare against the HEX-encoded value just because they are easier to read.
  auto const expected = std::string{
      "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8"};
  EXPECT_EQ(expected, HexEncode(Sha256Hmac("key", data)));
  EXPECT_EQ(expected, HexEncode(Sha256Hmac("key", absl::Span<char>(data))));
  EXPECT_EQ(expected,
            HexEncode(Sha256Hmac("key", absl::Span<char const>(data))));
  std::vector<std::uint8_t> v(data.begin(), data.end());
  EXPECT_EQ(expected, HexEncode(Sha256Hmac("key", v)));
  EXPECT_EQ(expected,
            HexEncode(Sha256Hmac("key", absl::Span<std::uint8_t>(v))));
  EXPECT_EQ(expected,
            HexEncode(Sha256Hmac("key", absl::Span<std::uint8_t const>(v))));
}

TEST(Sha256Hmac, Rehash) {
  // echo -n "The quick brown fox jumps over the lazy dog" |
  //     openssl dgst -sha256 -mac HMAC -macopt ...
  //     hexkey:f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8
  // SHA2-256(stdin)=
  // f61f354e69e4e35dd936913f098993f4a07254ef9c156e26842f07e998d6e61e
  auto data = std::string{"The quick brown fox jumps over the lazy dog"};
  // Compare against the HEX-encoded value just because they are easier to read.
  auto const expected = std::string{
      "f61f354e69e4e35dd936913f098993f4a07254ef9c156e26842f07e998d6e61e"};
  auto key = Sha256Hmac("key", data);
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(key, data)));
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(key, absl::Span<char>(data))));
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(key, absl::Span<char const>(data))));
  std::vector<std::uint8_t> v(data.begin(), data.end());
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(key, v)));
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(key, absl::Span<std::uint8_t>(v))));
  EXPECT_EQ(expected,
            HexEncode(Sha256Hmac(key, absl::Span<std::uint8_t const>(v))));
}

TEST(Sha256Hmac, StdByte) {
  std::string const data = "The quick brown fox jumps over the lazy dog";
  std::vector<std::uint8_t> const u8_data(data.begin(), data.end());
  std::vector<std::byte> byte_data;
  byte_data.reserve(data.size());
  for (char c : data) {
    byte_data.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
  }
  std::string const key_str = "key";
  std::vector<std::byte> byte_key;
  byte_key.reserve(key_str.size());
  for (char c : key_str) {
    byte_key.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
  }

  std::string const expected =
      "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8";
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(key_str, byte_data)));
  EXPECT_EQ(expected,
            HexEncode(Sha256Hmac(key_str, absl::Span<std::byte>(byte_data))));
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(
                          key_str, absl::Span<std::byte const>(byte_data))));
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(byte_key, data)));
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(byte_key, u8_data)));
  EXPECT_EQ(expected, HexEncode(Sha256Hmac(byte_key, byte_data)));

  std::string const expected_rehash =
      "f61f354e69e4e35dd936913f098993f4a07254ef9c156e26842f07e998d6e61e";
  Sha256Type const key = Sha256Hmac(key_str, byte_data);
  EXPECT_EQ(expected_rehash, HexEncode(Sha256Hmac(key, byte_data)));

  // Empty std::byte key and data (including nullptr spans) match std::string{}.
  std::string const empty_str;
  std::vector<std::byte> const empty_bytes;
  absl::Span<std::byte const> const null_span(nullptr, 0);
  EXPECT_EQ("b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad",
            HexEncode(Sha256Hmac(empty_str, empty_str)));
  EXPECT_EQ(HexEncode(Sha256Hmac(empty_str, data)),
            HexEncode(Sha256Hmac(empty_bytes, data)));
  EXPECT_EQ(HexEncode(Sha256Hmac(empty_str, data)),
            HexEncode(Sha256Hmac(null_span, data)));
  EXPECT_EQ(HexEncode(Sha256Hmac(empty_str, data)),
            HexEncode(Sha256Hmac(null_span, u8_data)));
  EXPECT_EQ(HexEncode(Sha256Hmac(empty_str, data)),
            HexEncode(Sha256Hmac(null_span, byte_data)));
  EXPECT_EQ(HexEncode(Sha256Hmac(key_str, empty_str)),
            HexEncode(Sha256Hmac(key_str, empty_bytes)));
  EXPECT_EQ(HexEncode(Sha256Hmac(key_str, empty_str)),
            HexEncode(Sha256Hmac(key_str, null_span)));
  EXPECT_EQ(HexEncode(Sha256Hmac(empty_str, empty_str)),
            HexEncode(Sha256Hmac(null_span, null_span)));
  EXPECT_EQ(HexEncode(Sha256Hmac(key, empty_str)),
            HexEncode(Sha256Hmac(key, null_span)));

  // Verify IsContiguousByteRange accepts absl::Span directly.
  static_assert(IsContiguousByteRange<absl::Span<std::byte>>::value);
  static_assert(IsContiguousByteRange<absl::Span<std::byte const>>::value);
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

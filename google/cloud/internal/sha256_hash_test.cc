// Copyright 2019 Google LLC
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

#include "google/cloud/internal/sha256_hash.h"
#include <gmock/gmock.h>
#include <array>
#include <cstddef>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::testing::ElementsAre;

TEST(Sha256Hash, HexEncodeEmpty) {
  EXPECT_EQ("", HexEncode(std::vector<std::uint8_t>{}));
}

TEST(Sha256Hash, HexEncodeBasic) {
  EXPECT_EQ("0001ff7f10",
            HexEncode(std::vector<std::uint8_t>{0x00, 0x01, 0xFF, 0x7F, 0x10}));
}

TEST(Sha256Hash, HexDecodeEmpty) { EXPECT_TRUE(HexDecode({}).empty()); }

TEST(Sha256Hash, HexDecodeBasic) {
  EXPECT_THAT(HexDecode("0001ff7f10"),
              ElementsAre(0x00, 0x01, 0xFF, 0x7F, 0x10));
}

TEST(Sha256Hash, Empty) {
  // The magic string was obtained using:
  //    /bin/echo -n "" | openssl sha256 -hex
  std::string expected =
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  std::string actual = HexEncode(Sha256Hash(""));
  EXPECT_EQ(expected, actual);
}

TEST(Sha256Hash, Simple) {
  // The magic string was obtained using:
  //   /bin/echo -n 'The quick brown fox jumps over the lazy dog' |
  //       openssl sha256 -hex
  std::string expected =
      "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592";
  std::string actual =
      HexEncode(Sha256Hash("The quick brown fox jumps over the lazy dog"));
  EXPECT_EQ(expected, actual);
}

TEST(Sha256Hash, HexEncodeStdByte) {
  EXPECT_EQ("", HexEncode(std::vector<std::byte>{}));
  std::array<std::byte, 5> const input = {std::byte{0x00}, std::byte{0x01},
                                          std::byte{0xFF}, std::byte{0x7F},
                                          std::byte{0x10}};
  EXPECT_EQ("0001ff7f10", HexEncode(input));
}

TEST(Sha256Hash, StdByteEmptyAndSimple) {
  std::string const expected_empty =
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  EXPECT_EQ(expected_empty, HexEncode(Sha256Hash(std::vector<std::byte>{})));

  std::string const text = "The quick brown fox jumps over the lazy dog";
  std::vector<std::byte> bytes;
  bytes.reserve(text.size());
  for (char c : text) {
    bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
  }
  std::string const expected =
      "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592";
  EXPECT_EQ(expected, HexEncode(Sha256Hash(bytes)));
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

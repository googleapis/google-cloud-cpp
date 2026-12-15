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

#include "google/cloud/spanner/bytes.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <list>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace spanner {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

TEST(Bytes, RoundTrip) {
  char c = std::numeric_limits<char>::min();
  std::string chars(1, c);
  while (c != std::numeric_limits<char>::max()) {
    chars.push_back(++c);
  }

  // Empty string.
  std::string data;
  Bytes bytes(data);
  EXPECT_EQ("", spanner_internal::BytesToBase64(bytes));
  EXPECT_EQ(data, bytes.get<std::string>());

  // All 1-char strings.
  data.resize(1);
  for (auto c : chars) {
    data[0] = c;
    Bytes bytes(data);
    EXPECT_EQ(4, spanner_internal::BytesToBase64(bytes).size());
    EXPECT_EQ(data, bytes.get<std::string>());
  }

  // All 2-char strings.
  data.resize(2);
  for (auto c0 : chars) {
    data[0] = c0;
    for (auto c1 : chars) {
      data[1] = c1;
      Bytes bytes(data);
      EXPECT_EQ(4, spanner_internal::BytesToBase64(bytes).size());
      EXPECT_EQ(data, bytes.get<std::string>());
    }
  }

  // Some 3-char strings.
  data.resize(3);
  for (auto c0 : {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j'}) {
    data[0] = c0;
    for (auto c1 : chars) {
      data[1] = c1;
      for (auto c2 : chars) {
        data[2] = c2;
        Bytes bytes(data);
        EXPECT_EQ(4, spanner_internal::BytesToBase64(bytes).size());
        EXPECT_EQ(data, bytes.get<std::string>());
      }
    }
  }
}

TEST(Bytes, Conversions) {
  std::string const s_coded = "Zm9vYmFy";
  std::string const s_plain = "foobar";
  std::deque<char> const d_plain(s_plain.begin(), s_plain.end());
  std::vector<std::uint8_t> const v_plain(s_plain.begin(), s_plain.end());

  auto bytes = spanner_internal::BytesFromBase64(s_coded);
  ASSERT_STATUS_OK(bytes) << s_coded;
  EXPECT_EQ(s_coded, spanner_internal::BytesToBase64(*bytes));
  EXPECT_EQ(s_plain, bytes->get<std::string>());
  EXPECT_EQ(d_plain, bytes->get<std::deque<char>>());
  EXPECT_EQ(v_plain, bytes->get<std::vector<std::uint8_t>>());

  bytes = Bytes(s_plain);
  EXPECT_EQ(s_coded, spanner_internal::BytesToBase64(*bytes));
  EXPECT_EQ(s_plain, bytes->get<std::string>());
  EXPECT_EQ(d_plain, bytes->get<std::deque<char>>());
  EXPECT_EQ(v_plain, bytes->get<std::vector<std::uint8_t>>());

  bytes = Bytes(d_plain);
  EXPECT_EQ(s_coded, spanner_internal::BytesToBase64(*bytes));
  EXPECT_EQ(s_plain, bytes->get<std::string>());
  EXPECT_EQ(d_plain, bytes->get<std::deque<char>>());
  EXPECT_EQ(v_plain, bytes->get<std::vector<std::uint8_t>>());

  bytes = Bytes(v_plain);
  EXPECT_EQ(s_coded, spanner_internal::BytesToBase64(*bytes));
  EXPECT_EQ(s_plain, bytes->get<std::string>());
  EXPECT_EQ(d_plain, bytes->get<std::deque<char>>());
  EXPECT_EQ(v_plain, bytes->get<std::vector<std::uint8_t>>());
}

TEST(Bytes, RelationalOperators) {
  std::string const s_plain = "The quick brown fox jumps over the lazy dog.";
  std::deque<char> const d_plain(s_plain.begin(), s_plain.end());
  std::vector<std::uint8_t> const v_plain(s_plain.begin(), s_plain.end());

  auto s_bytes = Bytes(s_plain.begin(), s_plain.end());
  auto d_bytes = Bytes(d_plain.begin(), d_plain.end());
  auto v_bytes = Bytes(v_plain.begin(), v_plain.end());
  EXPECT_EQ(s_bytes, d_bytes);
  EXPECT_EQ(d_bytes, v_bytes);
  EXPECT_EQ(v_bytes, s_bytes);

  auto x_bytes = Bytes(s_plain + " How vexingly quick daft zebras jump!");
  EXPECT_NE(x_bytes, s_bytes);
  EXPECT_NE(x_bytes, d_bytes);
  EXPECT_NE(x_bytes, v_bytes);
}

TEST(Bytes, OutputStream) {
  struct TestCase {
    Bytes bytes;
    std::string expected;
  };

  std::vector<TestCase> test_cases = {
      {Bytes(std::string("")), R"(B"")"},
      {Bytes(std::string("foo")), R"(B"foo")"},
      {Bytes(std::string("a\011B")), R"(B"a\011B")"},
      {Bytes(std::string("a\377B")), R"(B"a\377B")"},
      {Bytes(std::string("!@#$%^&*()-.")), R"(B"!@#$%^&*()-.")"},
      {Bytes(std::string(3, '\0')), R"(B"\000\000\000")"},
      {Bytes(""), R"(B"\000")"},
      {Bytes("foo"), R"(B"foo\000")"},
  };

  for (auto const& tc : test_cases) {
    std::ostringstream ss;
    ss << tc.bytes;
    EXPECT_EQ(ss.str(), tc.expected);
  }
}

TEST(Bytes, OutputStreamEscapingCannotFail) {
  using ByteType = unsigned char;
  for (int i = 0; i < std::numeric_limits<ByteType>::max() + 1; ++i) {
    auto const b = static_cast<ByteType>(i);
    std::ostringstream ss;
    ss << Bytes(std::array<ByteType, 1>{b});
    EXPECT_NE(ss.str(), R"(B"\?")") << "i=" << i;
  }
}

struct CustomContainerWithoutValueType {
  template <typename InputIt>
  CustomContainerWithoutValueType(InputIt first, InputIt last)
      : data(first, last) {}
  std::string data;
};

TEST(Bytes, StdByteConversions) {
  std::string const s_coded = "Zm9vYmFy";
  std::string const s_plain = "foobar";
  std::vector<std::byte> const v_bytes = {
      std::byte{'f'}, std::byte{'o'}, std::byte{'o'},
      std::byte{'b'}, std::byte{'a'}, std::byte{'r'},
  };
  std::deque<std::byte> const d_bytes(v_bytes.begin(), v_bytes.end());
  std::list<std::byte> const l_bytes(v_bytes.begin(), v_bytes.end());
  std::array<std::byte, 6> const a_bytes = {
      std::byte{'f'}, std::byte{'o'}, std::byte{'o'},
      std::byte{'b'}, std::byte{'a'}, std::byte{'r'},
  };
  std::byte const c_bytes[] = {
      std::byte{'f'}, std::byte{'o'}, std::byte{'o'},
      std::byte{'b'}, std::byte{'a'}, std::byte{'r'},
  };

  auto check = [&](Bytes const& b) {
    EXPECT_EQ(s_coded, spanner_internal::BytesToBase64(b));
    EXPECT_EQ(s_plain, b.get<std::string>());
    EXPECT_EQ(v_bytes, b.get<std::vector<std::byte>>());
    EXPECT_EQ(d_bytes, b.get<std::deque<std::byte>>());
    EXPECT_EQ(l_bytes, b.get<std::list<std::byte>>());
    EXPECT_EQ(b, Bytes(s_plain));
  };

  check(Bytes(v_bytes));
  check(Bytes(d_bytes));
  check(Bytes(l_bytes));
  check(Bytes(a_bytes));
  check(Bytes(c_bytes));
  check(Bytes(v_bytes.data(), v_bytes.data() + v_bytes.size()));

  // Empty std::byte vector round-trip.
  std::vector<std::byte> const empty;
  Bytes const empty_bytes(empty);
  EXPECT_EQ("", spanner_internal::BytesToBase64(empty_bytes));
  EXPECT_TRUE(empty_bytes.get<std::vector<std::byte>>().empty());

  // All 256 byte values round-trip.
  std::vector<std::byte> all_bytes;
  all_bytes.reserve(256);
  for (int i = 0; i < 256; ++i) {
    all_bytes.push_back(static_cast<std::byte>(i));
  }
  Bytes const round_trip(all_bytes);
  EXPECT_EQ(all_bytes, round_trip.get<std::vector<std::byte>>());

  // Custom container without a nested `value_type` still works via fallback.
  EXPECT_EQ(s_plain,
            Bytes(v_bytes).get<CustomContainerWithoutValueType>().data);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner
}  // namespace cloud
}  // namespace google

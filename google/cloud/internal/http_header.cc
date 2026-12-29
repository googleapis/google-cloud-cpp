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
#include "google/cloud/internal/make_status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/strip.h"
#include <algorithm>
#include <array>
#include <string_view>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

// RFC 9110 section 5.6.2:
//   tchar = "!" / "#" / "$" / "%" / "&" / "'" / "*"
//         / "+" / "-" / "." / "^" / "_" / "`" / "|" / "~"
//         / DIGIT / ALPHA
constexpr std::array<bool, 256> MakeTcharTable() {
  std::array<bool, 256> table{};
  for (unsigned char c = '0'; c <= '9'; ++c) table[c] = true;
  for (unsigned char c = 'A'; c <= 'Z'; ++c) table[c] = true;
  for (unsigned char c = 'a'; c <= 'z'; ++c) table[c] = true;
  std::string_view constexpr kPunct = "!#$%&'*+-.^_`|~";
  for (char const c : kPunct) {
    table[static_cast<unsigned char>(c)] = true;
  }
  return table;
}

constexpr std::array<bool, 256> kTcharTable = MakeTcharTable();

}  // namespace

HttpHeader::HttpHeader(HttpHeaderName key) : name_(std::move(key)) {}

HttpHeader::HttpHeader(std::pair<std::string, std::string> header)
    : HttpHeader(std::move(header.first), std::move(header.second)) {}

HttpHeader::HttpHeader(HttpHeaderName key, std::string value)
    : name_(std::move(key)), values_({std::move(value)}) {}

HttpHeader::HttpHeader(HttpHeaderName key, std::vector<std::string> values)
    : name_(std::move(key)), values_(std::move(values)) {}

HttpHeader::HttpHeader(HttpHeaderName key,
                       std::initializer_list<char const*> values)
    : name_(std::move(key)) {
  for (auto&& v : values) values_.emplace_back(v);
}

bool operator==(HttpHeader const& lhs, HttpHeader const& rhs) {
  return lhs.name_ == rhs.name_ && lhs.values_ == rhs.values_;
}

bool operator<(HttpHeader const& lhs, HttpHeader const& rhs) {
  return lhs.name_ < rhs.name_;
}

bool HttpHeader::IsSameKey(HttpHeaderName const& name) const {
  return name_ == name.name();
}

bool HttpHeader::IsSameKey(HttpHeader const& other) const {
  return name_ == other.name_;
}

HttpHeader::operator std::string() const {
  if (name_.empty()) return {};
  if (values_.empty()) return absl::StrCat(name_.name(), ":");
  return absl::StrCat(name_.name(), ": ", absl::StrJoin(values_, ","));
}

std::string HttpHeader::DebugString() const {
  if (name_.empty()) return {};
  if (values_.empty()) return absl::StrCat(name_.name(), ":");
  if (IsCensoredHeader(name_.name())) {
    return absl::StrCat(name_.name(), ": [censored]");
  }
  return absl::StrCat(
      name_.name(), ": ",
      absl::StrJoin(values_, ",", [](std::string* out, std::string const& v) {
        absl::StrAppend(out, v.substr(0, 10));
      }));
}

HttpHeader& HttpHeader::MergeHeader(HttpHeader const& other) {
  if (!IsSameKey(other)) return *this;
  values_.insert(values_.end(), other.values_.begin(), other.values_.end());
  return *this;
}

HttpHeader& HttpHeader::MergeHeader(HttpHeader&& other) {
  if (!IsSameKey(other)) return *this;
  values_.insert(values_.end(), std::make_move_iterator(other.values_.begin()),
                 std::make_move_iterator(other.values_.end()));
  return *this;
}

bool IsCensoredHeader(std::string_view name) {
  std::string_view constexpr kEncryptionKeyHeader = "x-goog-encryption-key";
  std::string_view constexpr kCopySourceEncryptionKeyHeader =
      "x-goog-copy-source-encryption-key";
  return absl::EqualsIgnoreCase(name, kEncryptionKeyHeader) ||
         absl::EqualsIgnoreCase(name, kCopySourceEncryptionKeyHeader);
}

bool IsValidHttpHeaderName(std::string_view name) {
  if (name.empty()) return false;
  return std::all_of(name.begin(), name.end(), [](char c) {
    return kTcharTable[static_cast<unsigned char>(c)];
  });
}

bool IsValidHttpHeaderValue(std::string_view value) {
  return std::all_of(value.begin(), value.end(), [](char c) {
    auto const b = static_cast<unsigned char>(c);
    return b == '\t' || (b >= 0x20 && b != 0x7f);
  });
}

Status ValidateHttpHeader(HttpHeader const& header) {
  if (!IsValidHttpHeaderName(header.name_.name())) {
    return internal::InvalidArgumentError("Invalid HTTP header name",
                                          GCP_ERROR_INFO());
  }
  for (std::string const& value : header.values_) {
    if (!IsValidHttpHeaderValue(value)) {
      return internal::InvalidArgumentError(
          absl::StrCat("Invalid HTTP header value for '", header.name_.name(),
                       "'"),
          GCP_ERROR_INFO());
    }
  }
  return {};
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

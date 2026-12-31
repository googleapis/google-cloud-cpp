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
#ifdef _WIN32
#include <Windows.h>
#include <wincrypt.h>
#else
#include <openssl/evp.h>
#endif  // _WIN32
#include <algorithm>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

namespace {
Sha256Type Sha256Hash(void const* data, std::size_t count) {
  Sha256Type hash{};
  unsigned char empty_byte = 0;
  std::size_t const data_size = (data == nullptr) ? 0 : count;
  void const* data_ptr = (data_size == 0) ? &empty_byte : data;
#ifdef _WIN32
// Workaround missing macros in MinGW-w64:
//     https://github.com/mingw-w64/mingw-w64/issues/49
#ifndef BCRYPT_SHA256_ALG_HANDLE
#define BCRYPT_SHA256_ALG_HANDLE ((BCRYPT_ALG_HANDLE)0x00000041)
#endif
  BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
             static_cast<PUCHAR>(const_cast<void*>(data_ptr)),
             static_cast<ULONG>(data_size), hash.data(),
             static_cast<ULONG>(hash.size()));
#else
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  static_assert(EVP_MAX_MD_SIZE >= hash.size(), "EVP_MAX_MD_SIZE is too small");

  unsigned int size = 0;
  EVP_Digest(data_ptr, data_size, digest.data(), &size, EVP_sha256(), nullptr);
  std::copy_n(digest.begin(), std::min<std::size_t>(size, hash.size()),
              hash.begin());
#endif  // _WIN32
  return hash;
}
}  // namespace

Sha256Type Sha256Hash(std::string const& str) {
  return Sha256Hash(str.data(), str.size());
}

Sha256Type Sha256Hash(std::vector<std::uint8_t> const& bytes) {
  return Sha256Hash(bytes.data(), bytes.size());
}

Sha256Type Sha256Hash(absl::Span<std::byte const> bytes) {
  return Sha256Hash(bytes.data(), bytes.size());
}

std::string HexEncode(absl::Span<std::uint8_t const> bytes) {
  std::string result;
  std::array<char, sizeof("ff")> buf{};
  for (auto c : bytes) {
    std::snprintf(buf.data(), buf.size(), "%02x", c);
    result += buf.data();
  }
  return result;
}

std::string HexEncode(absl::Span<std::byte const> bytes) {
  if (bytes.empty()) return {};
  return HexEncode(absl::MakeConstSpan(
      reinterpret_cast<std::uint8_t const*>(bytes.data()), bytes.size()));
}

std::vector<std::uint8_t> HexDecode(std::string const& str) {
  if (str.size() % 2 != 0) return {};

  std::vector<std::uint8_t> result;
  result.reserve(str.size() / 2);
  for (char const* p = str.data(); p != str.data() + str.size(); p += 2) {
    std::string s{p, p + 2};
    std::size_t idx = 0;
    auto constexpr kBaseForHex = 16;
    auto v = std::stol(s, &idx, kBaseForHex);
    if (idx != 2) return {};
    result.push_back(static_cast<std::uint8_t>(v));
  }
  return result;
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

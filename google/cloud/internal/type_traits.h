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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_TYPE_TRAITS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_TYPE_TRAITS_H

#include "google/cloud/version.h"
#include <cstddef>
#include <iosfwd>
#include <iterator>
#include <string_view>
#include <type_traits>
#include <utility>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

/**
 * A helper to detect if expressions are valid and use SFINAE.
 *
 * This class will be introduced in C++17, it makes it easier to write SFINAE
 * expressions, basically you use `void_t< some expression here >` in the SFINAE
 * branch that is trying to test if `some expression here` is valid. If the
 * expression is valid it expands to `void` and your branch continues, if it is
 * invalid it fails and the default SFINAE branch is used.
 *
 * @see https://en.cppreference.com/w/cpp/types/void_t for more details about
 *   this class.
 */
template <typename...>
using void_t = void;

///@{
/**
 * A helper to detect if a type is output streamable.
 */
template <typename T, typename = void>
class IsOStreamable : public std::false_type {};

template <typename T>
class IsOStreamable<
    T, void_t<decltype(std::declval<std::ostream&>() << std::declval<T>())>>
    : public std::true_type {};
///@}

///@{
/**
 * A helper to detect if `Container::value_type` is `std::byte`.
 */
template <typename Container, typename = void>
struct HasStdByteValueType : std::false_type {};

template <typename Container>
struct HasStdByteValueType<
    Container, std::enable_if_t<std::is_same_v<
                   std::remove_cv_t<typename std::remove_cv_t<
                       std::remove_reference_t<Container>>::value_type>,
                   std::byte>>> : std::true_type {};
///@}

namespace byte_traits_detail {

template <typename T, bool IsPointer = std::is_pointer_v<T>, typename = void>
struct IsStdByteIteratorImpl : std::false_type {};

template <typename T>
struct IsStdByteIteratorImpl<
    T, true,
    std::enable_if_t<std::is_same_v<
        std::remove_const_t<std::remove_pointer_t<T>>, std::byte>>>
    : std::true_type {};

template <typename T>
struct IsStdByteIteratorImpl<
    T, false,
    std::enable_if_t<std::is_same_v<
        std::remove_cv_t<typename std::iterator_traits<T>::value_type>,
        std::byte>>> : std::true_type {};

}  // namespace byte_traits_detail

///@{
/**
 * A helper to detect if an iterator's `value_type` is `std::byte`.
 */
template <typename InputIt>
struct IsStdByteIterator
    : byte_traits_detail::IsStdByteIteratorImpl<
          std::remove_cv_t<std::remove_reference_t<InputIt>>> {};
///@}

///@{
/**
 * A helper to detect contiguous ranges of `std::byte` (e.g.,
 * `std::vector<std::byte>`, `std::array<std::byte, N>`, `std::byte[N]`,
 * `absl::Span<std::byte const>`, or C++20 `std::span<std::byte const>`).
 */
template <typename T, typename = void>
struct IsContiguousByteRange : std::false_type {};

template <typename T>
struct IsContiguousByteRange<
    T, std::enable_if_t<
           std::is_pointer_v<decltype(std::data(
               std::declval<std::add_lvalue_reference_t<
                   std::add_const_t<std::remove_reference_t<T>>>>()))> &&
           std::is_same_v<
               std::remove_const_t<std::remove_pointer_t<decltype(std::data(
                   std::declval<std::add_lvalue_reference_t<
                       std::add_const_t<std::remove_reference_t<T>>>>()))>>,
               std::byte> &&
           std::is_convertible_v<
               decltype(std::size(
                   std::declval<std::add_lvalue_reference_t<
                       std::add_const_t<std::remove_reference_t<T>>>>())),
               std::size_t>>> : std::true_type {};
///@}

/// View a contiguous buffer of `std::byte` as a `std::string_view`.
inline std::string_view AsStringView(std::byte const* data, std::size_t size) {
  if (data == nullptr || size == 0) return {};
  return std::string_view(reinterpret_cast<char const*>(data), size);
}

/// View a contiguous range of `std::byte` as a `std::string_view`.
template <typename T,
          std::enable_if_t<IsContiguousByteRange<T>::value, int> = 0>
std::string_view AsStringView(T const& bytes) {
  return AsStringView(std::data(bytes), std::size(bytes));
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_TYPE_TRAITS_H

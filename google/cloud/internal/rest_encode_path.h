// Copyright 2026 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_REST_ENCODE_PATH_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_REST_ENCODE_PATH_H

#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include "absl/strings/str_cat.h"
#include <initializer_list>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// A non-owning view of a piece of a REST URI path used with `EncodePath`.
///
/// Plain arguments convertible to `absl::AlphaNum` (strings,
/// `std::string_view`, integers) construct a single-segment `PathPiece` inside
/// `EncodePath(...)`, which rejects `.`, `..`, and `/` and percent-encodes
/// characters outside `[-_.~0-9a-zA-Z]`.
///
/// Use `PathPiece::EncodeSlashes(...)` for a single path segment whose value
/// may contain `/` characters that must be percent-encoded as `%2F` while still
/// rejecting exact `.` and `..` segments.
///
/// Use `PathPiece::MultiSegment(...)` for variables whose URI template spans
/// multiple `/` segments (e.g. `{parent=projects/*/locations/*}` or
/// `{name=**}`), and `PathPiece::Verb(...)` for trailing custom verbs (e.g.
/// `:cancel`).
///
/// @note Like `std::string_view`, `PathPiece` does not own the underlying
/// character buffer and must only be used as a temporary argument to
/// `EncodePath(...)`.
class PathPiece {
 public:
  enum class EncodingKind {
    kSingleSegment,
    kSingleSegmentEncodeSlashes,
    kMultiSegment,
    kVerb,
  };

  static PathPiece EncodeSlashes(std::string_view value) {
    return PathPiece(value, EncodingKind::kSingleSegmentEncodeSlashes);
  }

  static PathPiece MultiSegment(std::string_view value) {
    return PathPiece(value, EncodingKind::kMultiSegment);
  }

  static PathPiece Verb(std::string_view value) {
    return PathPiece(value, EncodingKind::kVerb);
  }

  PathPiece(PathPiece const&) = default;
  PathPiece(PathPiece&&) = default;
  PathPiece& operator=(PathPiece const&) = delete;
  PathPiece& operator=(PathPiece&&) = delete;

  std::string_view value() const { return value_; }
  EncodingKind kind() const { return kind_; }

 private:
  template <typename... Pieces>
  friend StatusOr<std::string> EncodePath(Pieces const&... pieces);

  explicit PathPiece(absl::AlphaNum const& value)
      : value_(value.Piece().data(), value.Piece().size()),
        kind_(EncodingKind::kSingleSegment) {}

  PathPiece(std::string_view value, EncodingKind kind)
      : value_(value), kind_(kind) {}

  std::string_view value_;
  EncodingKind kind_;
};

StatusOr<std::string> EncodePathImpl(std::initializer_list<PathPiece> pieces);

/// Validates and percent-encodes a sequence of path pieces into a REST URI
/// path, prepending and joining segments with `'/'`.
template <typename... Pieces>
StatusOr<std::string> EncodePath(Pieces const&... pieces) {
  return EncodePathImpl({PathPiece(pieces)...});
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_REST_ENCODE_PATH_H

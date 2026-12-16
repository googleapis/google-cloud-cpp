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

#include "google/cloud/internal/rest_encode_path.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/url_encode.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

bool IsDotSegment(std::string_view value) {
  return value == "." || value == "..";
}

bool IsValidSingleSegment(std::string_view value) {
  return !IsDotSegment(value) && !absl::StrContains(value, '/');
}

}  // namespace

StatusOr<std::string> EncodePathImpl(std::initializer_list<PathPiece> pieces) {
  if (pieces.size() == 0) return std::string("/");
  std::size_t total_size = 0;
  for (PathPiece const& piece : pieces) {
    total_size += piece.value().size() + 1;
  }
  std::string result;
  result.reserve(total_size);
  for (auto const* it = pieces.begin(); it != pieces.end(); ++it) {
    PathPiece const& piece = *it;
    switch (piece.kind()) {
      case PathPiece::EncodingKind::kSingleSegment:
        if (!IsValidSingleSegment(piece.value())) {
          return internal::InvalidArgumentError(
              absl::StrCat("Invalid URI path segment \"", piece.value(), "\"."),
              GCP_ERROR_INFO());
        }
        absl::StrAppend(&result, "/", internal::UrlEncode(piece.value()));
        break;
      case PathPiece::EncodingKind::kSingleSegmentEncodeSlashes:
        if (IsDotSegment(piece.value())) {
          return internal::InvalidArgumentError(
              absl::StrCat("Invalid URI path segment \"", piece.value(), "\"."),
              GCP_ERROR_INFO());
        }
        absl::StrAppend(&result, "/", internal::UrlEncode(piece.value()));
        break;
      case PathPiece::EncodingKind::kMultiSegment:
        for (std::string_view segment : absl::StrSplit(piece.value(), '/')) {
          if (IsDotSegment(segment)) {
            return internal::InvalidArgumentError(
                absl::StrCat("URI path piece \"", piece.value(),
                             "\" must not contain segments that are \".\" or "
                             "\"..\"."),
                GCP_ERROR_INFO());
          }
          absl::StrAppend(&result, "/", internal::UrlEncode(segment));
        }
        break;
      case PathPiece::EncodingKind::kVerb:
        if (it == pieces.begin() || it + 1 != pieces.end() ||
            piece.value().empty() || !IsValidSingleSegment(piece.value())) {
          return internal::InvalidArgumentError(
              absl::StrCat("Invalid URI custom verb \"", piece.value(), "\"."),
              GCP_ERROR_INFO());
        }
        absl::StrAppend(&result, ":", internal::UrlEncode(piece.value()));
        break;
    }
  }
  return result;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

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
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <cstdint>
#include <string>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::testing::Eq;

/// @test Verify `EncodePath` handling of empty calls and empty segments across
/// piece kinds.
TEST(EncodePath, EmptyArgumentsAndEmptySegments) {
  EXPECT_THAT(EncodePath(), IsOkAndHolds(Eq("/")));
  EXPECT_THAT(EncodePath(""), IsOkAndHolds(Eq("/")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("")), IsOkAndHolds(Eq("/")));
  EXPECT_THAT(EncodePath("v1", "", "items"), IsOkAndHolds(Eq("/v1//items")));
  EXPECT_THAT(EncodePath("v1", PathPiece::EncodeSlashes("")),
              IsOkAndHolds(Eq("/v1/")));
  EXPECT_THAT(EncodePath("v1", PathPiece::EncodeSlashes(""), "items"),
              IsOkAndHolds(Eq("/v1//items")));
  EXPECT_THAT(EncodePath("v1", PathPiece::MultiSegment("")),
              IsOkAndHolds(Eq("/v1/")));
  EXPECT_THAT(EncodePath("v1", PathPiece::MultiSegment(""), "items"),
              IsOkAndHolds(Eq("/v1//items")));
}

/// @test Verify single-segment `EncodePath` arguments preserve unreserved
/// characters and percent-encode reserved characters.
TEST(EncodePath, SingleSegmentPreservesUnescapedAndEncodesReservedChars) {
  EXPECT_THAT(EncodePath("abcXYZ019-_.~"), IsOkAndHolds(Eq("/abcXYZ019-_.~")));
  EXPECT_THAT(EncodePath("my.txt"), IsOkAndHolds(Eq("/my.txt")));
  EXPECT_THAT(EncodePath("my..file.txt"), IsOkAndHolds(Eq("/my..file.txt")));
  EXPECT_THAT(EncodePath(".hidden"), IsOkAndHolds(Eq("/.hidden")));
  EXPECT_THAT(EncodePath("..hidden"), IsOkAndHolds(Eq("/..hidden")));
  EXPECT_THAT(EncodePath("a:b"), IsOkAndHolds(Eq("/a%3Ab")));
  EXPECT_THAT(EncodePath("my-instance?$httpMethod=DELETE"),
              IsOkAndHolds(Eq("/my-instance%3F%24httpMethod%3DDELETE")));
  EXPECT_THAT(EncodePath("my-session#fragment"),
              IsOkAndHolds(Eq("/my-session%23fragment")));
  EXPECT_THAT(EncodePath("doc with space"),
              IsOkAndHolds(Eq("/doc%20with%20space")));
  EXPECT_THAT(EncodePath("%2e%2e"), IsOkAndHolds(Eq("/%252e%252e")));
  EXPECT_THAT(EncodePath("v1", "projects", "my-project", "backupRuns",
                         std::int64_t{42}),
              IsOkAndHolds(Eq("/v1/projects/my-project/backupRuns/42")));
}

/// @test Verify single-segment `EncodePath` arguments reject `.`, `..`, and
/// slashes.
TEST(EncodePath, SingleSegmentRejectsDotsAndSlashes) {
  EXPECT_THAT(EncodePath("."), StatusIs(StatusCode::kInvalidArgument,
                                        Eq("Invalid URI path segment \".\".")));
  EXPECT_THAT(EncodePath(".."),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \"..\".")));
  EXPECT_THAT(EncodePath("a/b"),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \"a/b\".")));
  EXPECT_THAT(EncodePath("../other_disk_traversal"),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment "
                          "\"../other_disk_traversal\".")));
  EXPECT_THAT(EncodePath("valid-instance/../target-instance"),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment "
                          "\"valid-instance/../target-instance\".")));
}

/// @test Verify `PathPiece::EncodeSlashes` percent-encodes slashes and other
/// non-unreserved bytes while keeping unreserved characters intact.
TEST(EncodePath, EncodeSlashesEncodesSlashesAndReservedChars) {
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("abcXYZ019-_.~")),
              IsOkAndHolds(Eq("/abcXYZ019-_.~")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("/")),
              IsOkAndHolds(Eq("/%2F")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("//")),
              IsOkAndHolds(Eq("/%2F%2F")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("/.")),
              IsOkAndHolds(Eq("/%2F.")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("dir/sub/file.txt")),
              IsOkAndHolds(Eq("/dir%2Fsub%2Ffile.txt")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("a/../b")),
              IsOkAndHolds(Eq("/a%2F..%2Fb")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("../file")),
              IsOkAndHolds(Eq("/..%2Ffile")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("/..")),
              IsOkAndHolds(Eq("/%2F..")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("a/..")),
              IsOkAndHolds(Eq("/a%2F..")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes(".hidden")),
              IsOkAndHolds(Eq("/.hidden")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("..hidden")),
              IsOkAndHolds(Eq("/..hidden")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("...")),
              IsOkAndHolds(Eq("/...")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("a?b=1#c")),
              IsOkAndHolds(Eq("/a%3Fb%3D1%23c")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("%2e%2e")),
              IsOkAndHolds(Eq("/%252e%252e")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("\x80\xC3\xA9\xFF")),
              IsOkAndHolds(Eq("/%80%C3%A9%FF")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes(std::string("a\0b", 3))),
              IsOkAndHolds(Eq("/a%00b")));
  EXPECT_THAT(
      EncodePath("v1", "items", PathPiece::EncodeSlashes("dir/file.txt"),
                 PathPiece::Verb("restore")),
      IsOkAndHolds(Eq("/v1/items/dir%2Ffile.txt:restore")));
}

/// @test Verify `PathPiece::EncodeSlashes` rejects exact `.` and `..` segments.
TEST(EncodePath, EncodeSlashesRejectsDotSegments) {
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes(".")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \".\".")));
  EXPECT_THAT(EncodePath(PathPiece::EncodeSlashes("..")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \"..\".")));
  EXPECT_THAT(EncodePath("v1", "items", PathPiece::EncodeSlashes("."), "extra"),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \".\".")));
  EXPECT_THAT(
      EncodePath("v1", "items", PathPiece::EncodeSlashes(".."), "extra"),
      StatusIs(StatusCode::kInvalidArgument,
               Eq("Invalid URI path segment \"..\".")));
  EXPECT_THAT(EncodePath("v1", PathPiece::EncodeSlashes(".."),
                         PathPiece::Verb("restore")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \"..\".")));
}

/// @test Verify `PathPiece::MultiSegment` preserves slash separators while
/// percent-encoding reserved characters within each segment.
TEST(EncodePath, MultiSegmentPreservesSlashesAndEncodesReservedChars) {
  EXPECT_THAT(
      EncodePath(
          "v1",
          PathPiece::MultiSegment(
              "projects/my-project/locations/us-central1?$httpMethod=DELETE"),
          "logs"),
      IsOkAndHolds(Eq("/v1/projects/my-project/locations/"
                      "us-central1%3F%24httpMethod%3DDELETE/logs")));
  EXPECT_THAT(
      EncodePath("v1",
                 PathPiece::MultiSegment(
                     "projects/sys-prod-123/databases/default/documents/%2e%2e/"
                     "escape-db")),
      IsOkAndHolds(Eq("/v1/projects/sys-prod-123/databases/default/documents/"
                      "%252e%252e/escape-db")));
  EXPECT_THAT(EncodePath("v1", PathPiece::MultiSegment(
                                   "projects/my-project/items/a:b")),
              IsOkAndHolds(Eq("/v1/projects/my-project/items/a%3Ab")));
  EXPECT_THAT(EncodePath("v1", PathPiece::MultiSegment("/a/b")),
              IsOkAndHolds(Eq("/v1//a/b")));
  EXPECT_THAT(EncodePath("v1", PathPiece::MultiSegment("a/b/")),
              IsOkAndHolds(Eq("/v1/a/b/")));
  EXPECT_THAT(EncodePath("v1", PathPiece::MultiSegment("a//b")),
              IsOkAndHolds(Eq("/v1/a//b")));
}

/// @test Verify `PathPiece::MultiSegment` rejects `.` and `..` in any segment.
TEST(EncodePath, MultiSegmentRejectsDotAndDoubleDotSegments) {
  EXPECT_THAT(EncodePath(PathPiece::MultiSegment(".")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("URI path piece \".\" must not contain segments that "
                          "are \".\" or \"..\".")));
  EXPECT_THAT(EncodePath(PathPiece::MultiSegment("..")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("URI path piece \"..\" must not contain segments "
                          "that are \".\" or \"..\".")));
  EXPECT_THAT(EncodePath(PathPiece::MultiSegment("/..")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("URI path piece \"/..\" must not contain segments "
                          "that are \".\" or \"..\".")));
  EXPECT_THAT(EncodePath(PathPiece::MultiSegment("../")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("URI path piece \"../\" must not contain segments "
                          "that are \".\" or \"..\".")));
  EXPECT_THAT(EncodePath(PathPiece::MultiSegment("../other_disk_traversal")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("URI path piece \"../other_disk_traversal\" must not "
                          "contain segments that are \".\" or \"..\".")));
  EXPECT_THAT(
      EncodePath(PathPiece::MultiSegment("valid-instance/../target-instance")),
      StatusIs(StatusCode::kInvalidArgument,
               Eq("URI path piece \"valid-instance/../target-instance\" must "
                  "not contain segments that are \".\" or \"..\".")));
  EXPECT_THAT(
      EncodePath(PathPiece::MultiSegment("projects/my-project/locations/.")),
      StatusIs(StatusCode::kInvalidArgument,
               Eq("URI path piece \"projects/my-project/locations/.\" must not "
                  "contain segments that are \".\" or \"..\".")));
  EXPECT_THAT(
      EncodePath(PathPiece::MultiSegment("projects/my-project/locations/..")),
      StatusIs(StatusCode::kInvalidArgument,
               Eq("URI path piece \"projects/my-project/locations/..\" must "
                  "not contain segments that are \".\" or \"..\".")));
  EXPECT_THAT(
      EncodePath(PathPiece::MultiSegment("projects/./locations/us-central1")),
      StatusIs(StatusCode::kInvalidArgument,
               Eq("URI path piece \"projects/./locations/us-central1\" must "
                  "not contain segments that are \".\" or \"..\".")));
  EXPECT_THAT(EncodePath("v1", PathPiece::MultiSegment("operations/.."),
                         PathPiece::Verb("cancel")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("URI path piece \"operations/..\" must not contain "
                          "segments that are \".\" or \"..\".")));
}

/// @test Verify `PathPiece::Verb` appends a colon-prefixed trailing verb and
/// rejects misplaced or invalid verbs.
TEST(EncodePath, VerbPrependsColonAndRejectsInvalidVerbs) {
  EXPECT_THAT(EncodePath("v1", PathPiece::MultiSegment("operations/op-123"),
                         PathPiece::Verb("cancel")),
              IsOkAndHolds(Eq("/v1/operations/op-123:cancel")));
  EXPECT_THAT(EncodePath("v1", "items", PathPiece::Verb("cancel?foo=bar")),
              IsOkAndHolds(Eq("/v1/items:cancel%3Ffoo%3Dbar")));
  EXPECT_THAT(EncodePath(PathPiece::Verb("cancel")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI custom verb \"cancel\".")));
  EXPECT_THAT(EncodePath("v1", PathPiece::Verb("cancel"), "extra"),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI custom verb \"cancel\".")));
  EXPECT_THAT(EncodePath("v1", "items", PathPiece::Verb("")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI custom verb \"\".")));
  EXPECT_THAT(EncodePath("v1", "items", PathPiece::Verb(".")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI custom verb \".\".")));
  EXPECT_THAT(EncodePath("v1", "items", PathPiece::Verb("..")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI custom verb \"..\".")));
  EXPECT_THAT(EncodePath("v1", "items", PathPiece::Verb("cancel/extra")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI custom verb \"cancel/extra\".")));
}

/// @test Verify `EncodePath` joins valid pieces and returns the first error
/// encountered when multiple pieces are invalid.
TEST(EncodePath, ConcatenatesValidPiecesAndReturnsFirstError) {
  EXPECT_THAT(EncodePath("v1", "projects", "my-project", "regions",
                         "us-central1", "addresses"),
              IsOkAndHolds(
                  Eq("/v1/projects/my-project/regions/us-central1/addresses")));

  EXPECT_THAT(
      EncodePath("compute", "v1", "projects", "my-project", "zones",
                 "us-central1-a", "operations", "op-123",
                 PathPiece::Verb("cancel")),
      IsOkAndHolds(
          Eq("/compute/v1/projects/my-project/zones/us-central1-a/operations/"
             "op-123:cancel")));

  EXPECT_THAT(EncodePath("v1", "projects", ".", "regions", "..", "addresses"),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \".\".")));
  EXPECT_THAT(EncodePath("v1", PathPiece::EncodeSlashes("."), ".."),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \".\".")));
  EXPECT_THAT(EncodePath("v1", PathPiece::EncodeSlashes(".."),
                         PathPiece::Verb("bad/verb")),
              StatusIs(StatusCode::kInvalidArgument,
                       Eq("Invalid URI path segment \"..\".")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

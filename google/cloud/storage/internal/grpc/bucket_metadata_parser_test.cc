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

#include "google/cloud/storage/internal/grpc/bucket_metadata_parser.h"
#include "google/cloud/storage/internal/bucket_metadata_parser.h"
#include "google/cloud/storage/storage_class.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsProtoEqual;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::Optional;
using ::testing::SizeIs;

TEST(GrpcBucketMetadataParser, BucketAllFieldsRoundtrip) {
  google::storage::v2::Bucket input;
  // Keep the proto fields in the order they show up in the proto file. It is
  // easier to add new fields and to inspect the test for missing fields
  auto constexpr kText = R"pb(
    name: "projects/_/buckets/test-bucket-name"
    bucket_id: "test-bucket-id"
    project: "projects/123456"
    metageneration: 1234567
    location: "test-location"
    location_type: "REGIONAL"
    storage_class: "test-storage-class"
    rpo: "test-rpo"
    acl: { role: "test-role1" entity: "test-entity1", etag: "test-etag1" }
    acl: { role: "test-role2" entity: "test-entity2", etag: "test-etag2" }
    default_object_acl: {
      role: "test-role3"
      entity: "test-entity3",
      etag: "test-etag3"
    }
    default_object_acl: {
      role: "test-role4"
      entity: "test-entity4",
      etag: "test-etag4"
    }
    lifecycle {
      rule {
        action { type: "Delete" }
        condition {
          age_days: 90
          is_live: false
          matches_storage_class: "NEARLINE"
        }
      }
      rule {
        action { type: "SetStorageClass" storage_class: "NEARLINE" }
        condition {
          age_days: 7
          is_live: true
          matches_storage_class: "STANDARD"
        }
      }
    }
    create_time: { seconds: 1565194924 nanos: 123456000 }
    cors: {
      origin: "test-origin-0"
      origin: "test-origin-1"
      method: "GET"
      method: "PUT"
      response_header: "test-header-0"
      response_header: "test-header-1"
      max_age_seconds: 1800
    }
    cors: {
      origin: "test-origin-2"
      origin: "test-origin-3"
      method: "POST"
      response_header: "test-header-3"
      max_age_seconds: 3600
    }
    update_time: { seconds: 1565194925 nanos: 123456000 }
    default_event_based_hold: true
    labels: { key: "test-key-1" value: "test-value-1" }
    labels: { key: "test-key-2" value: "test-value-2" }
    website { main_page_suffix: "index.html" not_found_page: "404.html" }
    custom_placement_config {
      data_locations: "us-central1"
      data_locations: "us-east4"
    }
    versioning { enabled: true }
    logging {
      log_bucket: "projects/_/buckets/test-log-bucket"
      log_object_prefix: "test-log-object-prefix"
    }
    owner { entity: "test-entity" entity_id: "test-entity-id" }
    encryption { default_kms_key: "test-default-kms-key-name" }
    billing { requester_pays: true }
    retention_policy {
      effective_time { seconds: 1565194926 nanos: 123456000 }
      is_locked: true
      retention_duration { seconds: 86400 }
    }
    iam_config {
      uniform_bucket_level_access {
        enabled: true
        lock_time { seconds: 1565194927 nanos: 123456000 }
      }
      public_access_prevention: "inherited"
    }
    etag: "test-etag"
    autoclass {
      enabled: true
      toggle_time { seconds: 1665108184 nanos: 123456000 }
      terminal_storage_class: "NEARLINE"
      terminal_storage_class_update_time: {
        seconds: 1665108124
        nanos: 123456000
      }
    }
    hierarchical_namespace { enabled: true }
    soft_delete_policy {
      effective_time { seconds: 1708000496 nanos: 700000000 }
      retention_duration { seconds: 864000 }
    }
    object_retention { enabled: true }
  )pb";
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &input));

  // To get the dates in RFC-3339 format I used:
  //     date --rfc-3339=seconds --date=@1565194924
  auto const expected =
      storage::internal::BucketMetadataParser::FromString(R"""({
    "acl": [{
      "kind": "storage#bucketAccessControl",
      "bucket": "test-bucket-id",
      "role": "test-role1",
      "entity": "test-entity1",
      "etag": "test-etag1",
      "selfLink": "https://www.googleapis.com/storage/v1/b/test-bucket-id/acl/test-entity1"
    }, {
      "kind": "storage#bucketAccessControl",
      "bucket": "test-bucket-id",
      "role": "test-role2",
      "entity": "test-entity2",
      "etag": "test-etag2",
      "selfLink": "https://www.googleapis.com/storage/v1/b/test-bucket-id/acl/test-entity2"
    }],
    "defaultObjectAcl": [{
      "kind": "storage#objectAccessControl",
      "bucket": "test-bucket-id",
      "role": "test-role3",
      "entity": "test-entity3",
      "etag": "test-etag3"
    }, {
      "kind": "storage#objectAccessControl",
      "bucket": "test-bucket-id",
      "role": "test-role4",
      "entity": "test-entity4",
      "etag": "test-etag4"
    }],
    "lifecycle": {
      "rule": [{
        "action": { "type": "Delete" },
        "condition": {
          "age": 90,
          "isLive": false,
          "matchesStorageClass": "NEARLINE"
        }
      },
      {
        "action": { "type": "SetStorageClass", "storageClass": "NEARLINE" },
        "condition": {
          "age": 7,
          "isLive": true,
          "matchesStorageClass": "STANDARD"
        }
      }]
    },
    "timeCreated": "2019-08-07T16:22:04.123456000Z",
    "id": "test-bucket-id",
    "kind": "storage#bucket",
    "name": "test-bucket-name",
    "projectNumber": 123456,
    "metageneration": "1234567",
    "cors": [{
      "origin": ["test-origin-0", "test-origin-1"],
      "method": ["GET", "PUT"],
      "responseHeader": ["test-header-0", "test-header-1"],
      "maxAgeSeconds": 1800
    }, {
      "origin": ["test-origin-2", "test-origin-3"],
      "method": ["POST"],
      "responseHeader": ["test-header-3"],
      "maxAgeSeconds": 3600
    }],
    "location": "test-location",
    "storageClass": "test-storage-class",
    "updated": "2019-08-07T16:22:05.123456000Z",
    "defaultEventBasedHold": true,
    "labels": {
        "test-key-1": "test-value-1",
        "test-key-2": "test-value-2"
    },
    "website": {
      "mainPageSuffix": "index.html",
      "notFoundPage": "404.html"
    },
    "customPlacementConfig": {
      "dataLocations": ["us-central1", "us-east4"]
    },
    "versioning": { "enabled": true },
    "logging": {
      "logBucket": "test-log-bucket",
      "logObjectPrefix": "test-log-object-prefix"
    },
    "owner": { "entity": "test-entity", "entityId": "test-entity-id" },
    "encryption": { "defaultKmsKeyName": "test-default-kms-key-name" },
    "billing": { "requesterPays": true },
    "retentionPolicy": {
      "effectiveTime": "2019-08-07T16:22:06.123456000Z",
      "isLocked": true,
      "retentionPeriod": 86400
    },
    "rpo": "test-rpo",
    "locationType": "REGIONAL",
    "iamConfiguration": {
      "uniformBucketLevelAccess": {
        "enabled": true,
        "lockedTime": "2019-08-07T16:22:07.123456000Z"
      },
      "publicAccessPrevention": "inherited"
    },
    "etag": "test-etag",
    "selfLink": "https://www.googleapis.com/storage/v1/b/test-bucket-id",
    "autoclass": {
      "enabled": true,
      "toggleTime": "2022-10-07T02:03:04.123456000Z",
      "terminalStorageClass": "NEARLINE",
      "terminalStorageClassUpdateTime": "2022-10-07T02:02:04.123456000Z"
    },
    "hierarchicalNamespace": {
      "enabled": true
    },
    "softDeletePolicy": {
      "effectiveTime": "2024-02-15T12:34:56.700Z",
      "retentionDurationSeconds": "864000"
    },
    "objectRetention": {
      "mode": "Enabled"
    }
  })""");
  ASSERT_THAT(expected, IsOk());

  auto const middle = FromProto(input, Options{});
  EXPECT_EQ(middle, *expected);

  auto const p1 = ToProto(middle);
  auto const p2 = ToProto(*expected);
  EXPECT_THAT(p1, IsProtoEqual(p2));

  auto const actual = ToProto(middle);
  EXPECT_THAT(actual, IsProtoEqual(input));
}

TEST(GrpcBucketMetadataParser, BucketAutoclassRoundtrip) {
  auto constexpr kText = R"pb(
    enabled: true
    toggle_time { seconds: 1665108184 nanos: 123456000 }
    terminal_storage_class: "NEARLINE"
    terminal_storage_class_update_time { seconds: 1665108194 nanos: 123456000 }
  )pb";
  google::storage::v2::Bucket::Autoclass start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected_toggle =
      google::cloud::internal::ParseRfc3339("2022-10-07T02:03:04.123456000Z");
  ASSERT_STATUS_OK(expected_toggle);
  auto const expected_tscu =
      google::cloud::internal::ParseRfc3339("2022-10-07T02:03:14.123456000Z");
  auto const expected = storage::BucketAutoclass{true, *expected_toggle,
                                                 "NEARLINE", *expected_tscu};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

struct BucketAutoclassTerminalStorageClassTestCase {
  std::string name;
  storage::BucketAutoclass input;
  std::optional<std::string> expected_terminal_storage_class;
};

class BucketAutoclassTerminalStorageClassTest
    : public ::testing::TestWithParam<
          BucketAutoclassTerminalStorageClassTestCase> {};

TEST_P(BucketAutoclassTerminalStorageClassTest, ToProto) {
  BucketAutoclassTerminalStorageClassTestCase const& tc = GetParam();
  google::storage::v2::Bucket::Autoclass const actual = ToProto(tc.input);
  EXPECT_THAT(actual.enabled(), Eq(tc.input.enabled));
  EXPECT_THAT(actual.has_terminal_storage_class(),
              Eq(tc.expected_terminal_storage_class.has_value()));
  if (tc.expected_terminal_storage_class.has_value()) {
    EXPECT_THAT(actual.terminal_storage_class(),
                Eq(*tc.expected_terminal_storage_class));
  }
}

INSTANTIATE_TEST_SUITE_P(
    GrpcBucketMetadataParser, BucketAutoclassTerminalStorageClassTest,
    ::testing::Values(
        BucketAutoclassTerminalStorageClassTestCase{
            "EnabledDefault", storage::BucketAutoclass{true}, std::nullopt},
        BucketAutoclassTerminalStorageClassTestCase{
            "DisabledDefault", storage::BucketAutoclass{false}, std::nullopt},
        BucketAutoclassTerminalStorageClassTestCase{
            "ExplicitEmpty", storage::BucketAutoclass{true, ""}, std::nullopt},
        BucketAutoclassTerminalStorageClassTestCase{
            "ToggleTimeOnly",
            storage::BucketAutoclass{true,
                                     std::chrono::system_clock::time_point{
                                         std::chrono::seconds{1665108184}}},
            std::nullopt},
        BucketAutoclassTerminalStorageClassTestCase{
            "SingleChar", storage::BucketAutoclass{true, "A"}, "A"},
        BucketAutoclassTerminalStorageClassTestCase{
            "ExplicitArchive", storage::BucketAutoclass{true, "ARCHIVE"},
            "ARCHIVE"},
        BucketAutoclassTerminalStorageClassTestCase{
            "DisabledExplicitArchive",
            storage::BucketAutoclass{false, "ARCHIVE"}, "ARCHIVE"}),
    [](::testing::TestParamInfo<
        BucketAutoclassTerminalStorageClassTestCase> const& info) {
      return info.param.name;
    });

TEST(GrpcBucketMetadataParser,
     BucketAutoclassUnsetTerminalStorageClassRoundtrip) {
  google::storage::v2::Bucket::Autoclass unset_proto;
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      R"pb(
        enabled: true
        toggle_time { seconds: 1665108184 nanos: 123456000 }
        terminal_storage_class_update_time {}
      )pb",
      &unset_proto));
  storage::BucketAutoclass const middle = FromProto(unset_proto);
  EXPECT_THAT(middle.terminal_storage_class, IsEmpty());
  google::storage::v2::Bucket::Autoclass const roundtrip = ToProto(middle);
  EXPECT_FALSE(roundtrip.has_terminal_storage_class());
  EXPECT_THAT(roundtrip, IsProtoEqual(unset_proto));
}

TEST(GrpcBucketMetadataParser, BucketBillingRoundtrip) {
  auto constexpr kText = R"pb(
    requester_pays: true
  )pb";
  google::storage::v2::Bucket::Billing start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::BucketBilling{true};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketCorsRoundtrip) {
  auto constexpr kText = R"pb(
    origin: "test-origin-1"
    origin: "test-origin-2"
    method: "GET"
    method: "PUT"
    response_header: "test-header-1"
    response_header: "test-header-2"
    max_age_seconds: 3600
  )pb";
  google::storage::v2::Bucket::Cors start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::CorsEntry{3600,
                                           {"GET", "PUT"},
                                           {"test-origin-1", "test-origin-2"},
                                           {"test-header-1", "test-header-2"}};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketEncryptionRoundtrip) {
  auto constexpr kText = R"pb(
    default_kms_key: "projects/test-p/locations/us/keyRings/test-kr/cryptoKeys/test-key"
  )pb";
  google::storage::v2::Bucket::Encryption start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::BucketEncryption{
      "projects/test-p/locations/us/keyRings/test-kr/cryptoKeys/test-key",
      {},
      {},
      {}};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketIamConfigRoundtrip) {
  auto constexpr kText = R"pb(
    uniform_bucket_level_access {
      enabled: true
      lock_time { seconds: 1234 nanos: 5678000 }
    }
    public_access_prevention: "enforced"
  )pb";
  google::storage::v2::Bucket::IamConfig start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto tp = std::chrono::system_clock::time_point{} +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::seconds(1234) + std::chrono::nanoseconds(5678000));
  auto const expected = storage::BucketIamConfiguration{
      /*.uniform_bucket_level_access=*/storage::UniformBucketLevelAccess{true,
                                                                         tp},
      /*.public_access_prevention=*/storage::PublicAccessPreventionEnforced()};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, LifecycleRuleActionRoundtrip) {
  auto constexpr kText = R"pb(
    type: "SetStorageClass" storage_class: "COLDLINE"
  )pb";
  google::storage::v2::Bucket::Lifecycle::Rule::Action start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::LifecycleRule::SetStorageClass("COLDLINE");
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, LifecycleRuleConditionRoundtrip) {
  auto constexpr kText = R"pb(
    age_days: 7
    created_before { year: 2021 month: 12 day: 20 }
    is_live: true
    num_newer_versions: 3
    matches_storage_class: "STANDARD"
    matches_storage_class: "NEARLINE"
    days_since_custom_time: 4
    custom_time_before { year: 2022 month: 2 day: 15 }
    days_since_noncurrent_time: 5
    noncurrent_time_before { year: 2022 month: 1 day: 2 }
    matches_prefix: "p1/"
    matches_prefix: "p2/"
    matches_suffix: ".txt"
    matches_suffix: ".html"
  )pb";
  google::storage::v2::Bucket::Lifecycle::Rule::Condition start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::LifecycleRule::ConditionConjunction(
      storage::LifecycleRule::MaxAge(7),
      storage::LifecycleRule::CreatedBefore(absl::CivilDay(2021, 12, 20)),
      storage::LifecycleRule::IsLive(true),
      storage::LifecycleRule::NumNewerVersions(3),
      storage::LifecycleRule::MatchesStorageClasses({"STANDARD", "NEARLINE"}),
      storage::LifecycleRule::DaysSinceCustomTime(4),
      storage::LifecycleRule::CustomTimeBefore(absl::CivilDay(2022, 2, 15)),
      storage::LifecycleRule::DaysSinceNoncurrentTime(5),
      storage::LifecycleRule::NoncurrentTimeBefore(absl::CivilDay(2022, 1, 2)),
      storage::LifecycleRule::MatchesPrefixes({"p1/", "p2/"}),
      storage::LifecycleRule::MatchesSuffixes({".txt", ".html"}));
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, LifecycleRuleRoundtrip) {
  auto constexpr kText = R"pb(
    action { type: "Delete" }
    condition {
      age_days: 7
      created_before { year: 2021 month: 12 day: 20 }
      is_live: true
      num_newer_versions: 3
      matches_storage_class: "STANDARD"
      matches_storage_class: "NEARLINE"
      matches_prefix: "p1/"
      matches_prefix: "p2/"
      matches_suffix: ".txt"
      matches_suffix: ".html"
    }
  )pb";
  google::storage::v2::Bucket::Lifecycle::Rule start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::LifecycleRule(
      storage::LifecycleRule::ConditionConjunction(
          storage::LifecycleRule::MaxAge(7),
          storage::LifecycleRule::CreatedBefore(absl::CivilDay(2021, 12, 20)),
          storage::LifecycleRule::IsLive(true),
          storage::LifecycleRule::NumNewerVersions(3),
          storage::LifecycleRule::MatchesStorageClasses(
              {"STANDARD", "NEARLINE"}),
          storage::LifecycleRule::MatchesPrefixes({"p1/", "p2/"}),
          storage::LifecycleRule::MatchesSuffixes({".txt", ".html"})),
      storage::LifecycleRule::Delete());
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketLifecycleRoundtrip) {
  auto constexpr kText = R"pb(
    rule {
      action { type: "SetStorageClass" storage_class: "NEARLINE" }
      condition { age_days: 7 is_live: true matches_storage_class: "STANDARD" }
    }
    rule {
      action { type: "Delete" }
      condition { age_days: 180 matches_storage_class: "NEARLINE" }
    }
  )pb";
  google::storage::v2::Bucket::Lifecycle start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::BucketLifecycle{{
      storage::LifecycleRule(
          storage::LifecycleRule::ConditionConjunction(
              storage::LifecycleRule::MaxAge(7),
              storage::LifecycleRule::IsLive(true),
              storage::LifecycleRule::MatchesStorageClassStandard()),
          storage::LifecycleRule::SetStorageClassNearline()),
      storage::LifecycleRule(
          storage::LifecycleRule::ConditionConjunction(
              storage::LifecycleRule::MaxAge(180),
              storage::LifecycleRule::MatchesStorageClassNearline()),
          storage::LifecycleRule::Delete()),
  }};
  auto const middle = FromProto(start);
  EXPECT_THAT(expected.rule, ElementsAreArray(middle.rule));
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketLoggingRoundtrip) {
  auto constexpr kText = R"pb(
    log_bucket: "projects/_/buckets/test-bucket-name"
    log_object_prefix: "test-object-prefix/"
  )pb";
  google::storage::v2::Bucket::Logging start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected =
      storage::BucketLogging{"test-bucket-name", "test-object-prefix/"};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketLoggingEmptyLogBucketRoundtrip) {
  google::storage::v2::Bucket::Logging start_with_prefix;
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      R"pb(
        log_object_prefix: "test-object-prefix/"
      )pb",
      &start_with_prefix));
  storage::BucketLogging const expected_with_prefix{"", "test-object-prefix/"};
  storage::BucketLogging const middle_with_prefix =
      FromProto(start_with_prefix);
  EXPECT_THAT(middle_with_prefix, Eq(expected_with_prefix));
  google::storage::v2::Bucket::Logging const end_with_prefix =
      ToProto(middle_with_prefix);
  EXPECT_THAT(end_with_prefix.log_bucket(), IsEmpty());
  EXPECT_THAT(end_with_prefix, IsProtoEqual(start_with_prefix));

  google::storage::v2::Bucket::Logging const start_empty;
  storage::BucketLogging const expected_empty{"", ""};
  storage::BucketLogging const middle_empty = FromProto(start_empty);
  EXPECT_THAT(middle_empty, Eq(expected_empty));
  google::storage::v2::Bucket::Logging const end_empty = ToProto(middle_empty);
  EXPECT_THAT(end_empty.log_bucket(), IsEmpty());
  EXPECT_THAT(end_empty.log_object_prefix(), IsEmpty());
  EXPECT_THAT(end_empty, IsProtoEqual(start_empty));
}

TEST(GrpcBucketMetadataParser, BucketRetentionPolicyRoundtrip) {
  auto constexpr kText = R"pb(
    retention_duration { seconds: 3600 }
    effective_time { seconds: 1234 nanos: 5678000 }
    is_locked: true
  )pb";
  google::storage::v2::Bucket::RetentionPolicy start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto tp = std::chrono::system_clock::time_point{} +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::seconds(1234) + std::chrono::nanoseconds(5678000));
  auto const expected =
      storage::BucketRetentionPolicy{std::chrono::seconds(3600), tp, true};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketSoftDeletePolicyRoundtrip) {
  auto constexpr kText = R"pb(
    retention_duration { seconds: 864000 }
    effective_time { seconds: 1234 nanos: 5678000 }
  )pb";
  google::storage::v2::Bucket::SoftDeletePolicy start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto tp = std::chrono::system_clock::time_point{} +
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::seconds(1234) + std::chrono::nanoseconds(5678000));
  auto const expected =
      storage::BucketSoftDeletePolicy{std::chrono::seconds(864000), tp};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketVersioningRoundtrip) {
  auto constexpr kText = R"pb(
    enabled: true
  )pb";
  google::storage::v2::Bucket::Versioning start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::BucketVersioning{true};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketWebsiteRoundtrip) {
  auto constexpr kText = R"pb(
    main_page_suffix: "index.html"
    not_found_page: "404.html"
  )pb";
  google::storage::v2::Bucket::Website start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected = storage::BucketWebsite{"index.html", "404.html"};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketCustomPlacementConfigRoundtrip) {
  auto constexpr kText = R"pb(
    data_locations: "us-central1"
    data_locations: "us-east4"
  )pb";
  google::storage::v2::Bucket::CustomPlacementConfig start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected =
      storage::BucketCustomPlacementConfig{{"us-central1", "us-east4"}};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  EXPECT_THAT(end, IsProtoEqual(start));
}

TEST(GrpcBucketMetadataParser, BucketObjectRetentionRoundtrip) {
  google::storage::v2::Bucket input;
  storage::BucketMetadata const empty_metadata = FromProto(input, Options{});
  EXPECT_FALSE(empty_metadata.has_object_retention());
  google::storage::v2::Bucket const empty_roundtrip = ToProto(empty_metadata);
  EXPECT_FALSE(empty_roundtrip.has_object_retention());

  input.mutable_object_retention()->set_enabled(false);
  storage::BucketMetadata const metadata = FromProto(input, Options{});
  ASSERT_TRUE(metadata.has_object_retention());
  EXPECT_EQ(metadata.object_retention(), storage::BucketObjectRetention{false});

  google::storage::v2::Bucket const roundtrip = ToProto(metadata);
  ASSERT_TRUE(roundtrip.has_object_retention());
  EXPECT_FALSE(roundtrip.object_retention().enabled());
}

TEST(GrpcBucketMetadataParser, ProjectNumberParsing) {
  struct TestCase {
    std::string project;
    std::int64_t expected;
  };
  TestCase const cases[] = {
      {"projects/123456789012", std::int64_t{123456789012}},
      {"projects/9223372036854775807",
       std::numeric_limits<std::int64_t>::max()},
      {"projects/0", 0},
      // Negative values are kept, same as the JSON parser.
      {"projects/-1", -1},
      {"projects/-9223372036854775808",
       std::numeric_limits<std::int64_t>::min()},
      {"projects/9223372036854775808", 0},
      {"projects/-9223372036854775809", 0},
      {"projects/my-project", 0},
      {"projects/", 0},
      {"", 0},
      {"other/123", 0},
      {"123456", 0},
      {"projects/123abc", 0},
      {"projects/0x10", 0},
  };
  for (TestCase const& tc : cases) {
    SCOPED_TRACE("project=" + tc.project);
    google::storage::v2::Bucket input;
    input.set_bucket_id("test-bucket");
    input.set_project(tc.project);
    storage::BucketMetadata const actual = FromProto(input, Options{});
    EXPECT_THAT(actual.project_number(), Eq(tc.expected));
    EXPECT_THAT(actual.id(), Eq("test-bucket"));
  }

  google::storage::v2::Bucket input;
  input.set_project("projects/123456789012");
  storage::BucketMetadata const metadata = FromProto(input, Options{});
  EXPECT_THAT(metadata.project_number(), Eq(std::int64_t{123456789012}));
  google::storage::v2::Bucket const roundtrip = ToProto(metadata);
  EXPECT_THAT(roundtrip.project(), Eq("projects/123456789012"));
}

TEST(GrpcBucketMetadataParser, EnterpriseStorageClassRoundtrip) {
  std::vector<std::string> const enterprise_classes = {
      storage::storage_class::StandardEnterprise(),
      storage::storage_class::LrStandardEnterprise(),
      storage::storage_class::StandardFlexbackupEnterprise(),
  };

  for (std::string const& sc : enterprise_classes) {
    SCOPED_TRACE("Testing storage class: " + sc);
    storage::BucketMetadata input;
    input.set_name("enterprise-bucket")
        .set_storage_class(sc)
        .set_lifecycle(storage::BucketLifecycle{{storage::LifecycleRule(
            storage::LifecycleRule::ConditionConjunction(
                storage::LifecycleRule::MaxAge(10),
                storage::LifecycleRule::MatchesStorageClasses(
                    {storage::storage_class::Standard(), sc})),
            storage::LifecycleRule::SetStorageClass(sc))}});

    google::storage::v2::Bucket const proto = ToProto(input);
    EXPECT_THAT(proto.storage_class(), Eq(sc));
    ASSERT_THAT(proto.lifecycle().rule(), SizeIs(1));
    EXPECT_THAT(proto.lifecycle().rule(0).action().storage_class(), Eq(sc));
    EXPECT_THAT(proto.lifecycle().rule(0).condition().matches_storage_class(),
                ElementsAre(storage::storage_class::Standard(), sc));

    storage::BucketMetadata const decoded = FromProto(proto, Options{});
    EXPECT_THAT(decoded.storage_class(), Eq(sc));
    ASSERT_TRUE(decoded.has_lifecycle());
    ASSERT_THAT(decoded.lifecycle().rule, SizeIs(1));
    storage::LifecycleRule const& rule = decoded.lifecycle().rule.front();
    EXPECT_THAT(rule.action(), Eq(storage::LifecycleRule::SetStorageClass(sc)));
    EXPECT_THAT(rule.condition().matches_storage_class,
                Optional(ElementsAre(storage::storage_class::Standard(), sc)));
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

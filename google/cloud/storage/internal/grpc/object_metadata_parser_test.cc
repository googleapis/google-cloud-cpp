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

#include "google/cloud/storage/internal/grpc/object_metadata_parser.h"
#include "google/cloud/storage/internal/object_access_control_parser.h"
#include "google/cloud/storage/internal/object_metadata_parser.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/storage_class.h"
#include "google/cloud/internal/sha256_hash.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/str_cat.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

namespace storage_proto = ::google::storage::v2;
using ::google::cloud::internal::HexDecode;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::StatusIs;
using ::testing::Eq;

TEST(GrpcClientFromProto, ObjectSimple) {
  storage_proto::Object input;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(R"""(
    acl: {
      role: "OWNER"
      entity: "user:test-user@gmail.com"
      etag: "test-etag-acl"
    }
    content_encoding: "test-content-encoding"
    content_disposition: "test-content-disposition"
    cache_control: "test-cache-control"
    content_language: "test-content-language"
    metageneration: 42
    delete_time: {
      seconds: 1565194924
      nanos: 123456789
    }
    content_type: "test-content-type"
    size: 123456
    create_time: {
      seconds: 1565194924
      nanos: 234567890
    }
    # These magic numbers can be obtained using `gcloud storage hash` and then
    # transforming the output from base64 to binary using tools like xxd(1).
    checksums {
      crc32c: 576848900
      md5_hash: "\x9e\x10\x7d\x9d\x37\x2b\xb6\x82\x6b\xd8\x1d\x35\x42\xa4\x19\xd6"
    }
    component_count: 7
    update_time: {
      seconds: 1565194924
      nanos: 345678901
    }
    storage_class: "test-storage-class"
    kms_key: "test-kms-key-name"
    update_storage_class_time: {
      seconds: 1565194924
      nanos: 456789012
    }
    temporary_hold: true
    retention_expire_time: {
      seconds: 1565194924
      nanos: 567890123
    }
    metadata: { key: "test-key-1" value: "test-value-1" }
    metadata: { key: "test-key-2" value: "test-value-2" }
    contexts: {
      custom: {
        key: "custom-key-1" value: {
          value: "custom-value-1"
          create_time: {
          seconds: 1565194924
          nanos: 456789012
        }
        update_time: {
          seconds: 1565194924
          nanos: 456789012
        }
      }}
      custom: {
        key: "custom-key-2" value: {
          value: "custom-value-2"
          create_time: {
          seconds: 1565194924
          nanos: 456789012
        }
        update_time: {
          seconds: 1709555696
          nanos: 987654321
        }
      }}
    }
    event_based_hold: true
    name: "test-object-name"
    bucket: "test-bucket"
    generation: 2345
    owner: {
      entity: "test-entity"
      entity_id: "test-entity-id"
    }
    customer_encryption: {
      encryption_algorithm: "test-encryption-algorithm"
      key_sha256_bytes: "01234567"
    }
    etag: "test-etag"
    soft_delete_time {
      seconds: 1709555696
      nanos: 987654321
    }
    hard_delete_time {
      seconds: 1710160496
      nanos: 987654321
    }
    finalize_time {
      seconds: 1714979289
      nanos: 123456789
    }
    retention {
      mode: UNLOCKED
      retain_until_time {
        seconds: 1714979289
        nanos: 123456789
      }
    }
)""",
                                                            &input));

  // To get the dates in RFC-3339 format I used:
  //     date --rfc-3339=seconds --date=@1565194924
  // The magical values for the CRC32C and MD5 are documented in
  //     hash_validator_test.cc
  auto expected = storage::internal::ObjectMetadataParser::FromString(R"""({
    "acl": [
      {"bucket": "test-bucket",
       "object": "test-object-name",
       "generation": 2345,
       "kind": "storage#objectAccessControl",
       "role": "OWNER",
       "entity": "user:test-user@gmail.com",
       "etag": "test-etag-acl",
       "selfLink":  "https://www.googleapis.com/storage/v1/b/test-bucket/o/test-object-name/acl/user:test-user@gmail.com"
      }
    ],
    "contentEncoding": "test-content-encoding",
    "contentDisposition": "test-content-disposition",
    "cacheControl": "test-cache-control",
    "contentLanguage": "test-content-language",
    "metageneration": 42,
    "timeDeleted": "2019-08-07T16:22:04.123456789Z",
    "contentType": "test-content-type",
    "size": 123456,
    "timeCreated": "2019-08-07T16:22:04.234567890Z",
    "crc32c": "ImIEBA==",
    "componentCount": 7,
    "md5Hash": "nhB9nTcrtoJr2B01QqQZ1g==",
    "updated": "2019-08-07T16:22:04.345678901Z",
    "storageClass": "test-storage-class",
    "kmsKeyName": "test-kms-key-name",
    "timeStorageClassUpdated": "2019-08-07T16:22:04.456789012Z",
    "temporaryHold": true,
    "retentionExpirationTime": "2019-08-07T16:22:04.567890123Z",
    "metadata": {
        "test-key-1": "test-value-1",
        "test-key-2": "test-value-2"
    },
    "contexts": {
        "custom": {
            "custom-key-1": {
                "value": "custom-value-1",
                "createTime": "2019-08-07T16:22:04.456789012Z",
                "updateTime": "2019-08-07T16:22:04.456789012Z"
             },
             "custom-key-2": {
                "value": "custom-value-2",
                "createTime": "2019-08-07T16:22:04.456789012Z",
                "updateTime": "2024-03-04T12:34:56.987654321Z"
             }
        }
    },
    "eventBasedHold": true,
    "name": "test-object-name",
    "id": "test-bucket/test-object-name/2345",
    "kind": "storage#object",
    "bucket": "test-bucket",
    "generation": 2345,
    "selfLink":  "https://www.googleapis.com/storage/v1/b/test-bucket/o/test-object-name",
    "mediaLink": "https://storage.googleapis.com/download/storage/v1/b/test-bucket/o/test-object-name?generation=2345&alt=media",
    "owner": {
      "entity": "test-entity",
      "entityId": "test-entity-id"
    },
    "customerEncryption": {
      "encryptionAlgorithm": "test-encryption-algorithm",
      "keySha256": "MDEyMzQ1Njc="
    },
    "etag": "test-etag",
    "softDeleteTime": "2024-03-04T12:34:56.987654321Z",
    "hardDeleteTime": "2024-03-11T12:34:56.987654321Z",
    "timeFinalized": "2024-05-06T07:08:09.123456789Z",
    "retention": {
      "mode": "Unlocked",
      "retainUntilTime": "2024-05-06T07:08:09.123456789Z"
    }
})""");
  ASSERT_STATUS_OK(expected);

  auto actual = FromProto(input, Options{}.set<storage::RestEndpointOption>(
                                     "https://storage.googleapis.com"));
  EXPECT_EQ(actual, *expected);
}

/// @test Verify an `Object` without `finalize_time` maps to an unset value.
TEST(GrpcClientFromProto, ObjectWithoutFinalizeTime) {
  auto constexpr kText = R"pb(
    name: "test-object-name" bucket: "test-bucket"
  )pb";
  storage_proto::Object input;
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &input));
  storage::ObjectMetadata const actual = FromProto(input, Options{});
  EXPECT_FALSE(actual.has_finalize_time());
  EXPECT_FALSE(actual.has_retention());
}

TEST(GrpcClientFromProto, ObjectCustomerEncryptionRoundtrip) {
  auto constexpr kText = R"pb(
    encryption_algorithm: "test-encryption-algorithm"
    key_sha256_bytes: "01234567"
  )pb";
  google::storage::v2::CustomerEncryption start;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &start));
  auto const expected =
      storage::CustomerEncryption{"test-encryption-algorithm", "MDEyMzQ1Njc="};
  auto const middle = FromProto(start);
  EXPECT_EQ(middle, expected);
  auto const end = ToProto(middle);
  ASSERT_STATUS_OK(end);
  EXPECT_THAT(*end, IsProtoEqual(start));
}

TEST(GrpcClientFromProto, Crc32cRoundtrip) {
  std::string const values[] = {
      "AAAAAA==",
      "ImIEBA==",
      "6Y46Mg==",
  };
  for (auto const& start : values) {
    auto const end = Crc32cFromProto(Crc32cToProto(start).value());
    EXPECT_EQ(start, end);
  }
}

TEST(GrpcClientFromProto, MD5Roundtrip) {
  // As usual, get the values using openssl, e.g.,
  //  TEXT="The quick brown fox jumps over the lazy dog"
  //  /bin/echo -n $TEXT | openssl md5 -binary | openssl base64
  //  /bin/echo -n $TEXT | openssl md5
  struct Test {
    std::string rest;
    std::vector<std::uint8_t> proto;
  } cases[] = {
      {"1B2M2Y8AsgTpgAmY7PhCfg==",
       HexDecode("d41d8cd98f00b204e9800998ecf8427e")},
      {"nhB9nTcrtoJr2B01QqQZ1g==",
       HexDecode("9e107d9d372bb6826bd81d3542a419d6")},
      {"96HF9K981B+JfoQuTVnyCg==",
       HexDecode("f7a1c5f4af7cd41f897e842e4d59f20a")},
  };
  for (auto const& test : cases) {
    auto const p = std::string{test.proto.begin(), test.proto.end()};
    EXPECT_EQ(MD5FromProto(p), test.rest);
    EXPECT_THAT(MD5ToProto(test.rest).value(), testing::ElementsAreArray(p));
  }
}

TEST(GrpcClientFromProto, ObjectRetentionRoundtrip) {
  std::chrono::system_clock::time_point const tp =
      std::chrono::system_clock::time_point{} +
      std::chrono::seconds(1714979289) + std::chrono::microseconds(123456);
  struct TestCase {
    std::string text_proto;
    storage::ObjectRetention expected;
  } cases[] = {
      {R"pb(
         mode: UNLOCKED
         retain_until_time { seconds: 1714979289 nanos: 123456000 }
       )pb",
       storage::ObjectRetention{storage::ObjectRetentionUnlocked(), tp}},
      {R"pb(
         mode: LOCKED
         retain_until_time { seconds: 1714979289 nanos: 123456000 }
       )pb",
       storage::ObjectRetention{storage::ObjectRetentionLocked(), tp}},
      {R"pb(
         mode: MODE_UNSPECIFIED
       )pb",
       storage::ObjectRetention{}},
  };
  for (TestCase const& test : cases) {
    SCOPED_TRACE(absl::StrCat("Testing with text_proto=", test.text_proto));
    google::storage::v2::Object::Retention start;
    ASSERT_TRUE(
        google::protobuf::TextFormat::ParseFromString(test.text_proto, &start));
    storage::ObjectRetention const middle = FromProto(start);
    EXPECT_EQ(middle, test.expected);
    StatusOr<google::storage::v2::Object::Retention> const end =
        ToProto(middle);
    ASSERT_STATUS_OK(end);
    EXPECT_THAT(*end, IsProtoEqual(start));
  }

  // Verify exact TitleCase mode strings succeed and non-canonical casing fails.
  StatusOr<google::storage::v2::Object::Retention> const unlocked =
      ToProto(storage::ObjectRetention{"Unlocked", tp});
  ASSERT_STATUS_OK(unlocked);
  EXPECT_EQ(unlocked->mode(), google::storage::v2::Object::Retention::UNLOCKED);

  StatusOr<google::storage::v2::Object::Retention> const locked =
      ToProto(storage::ObjectRetention{"Locked", tp});
  ASSERT_STATUS_OK(locked);
  EXPECT_EQ(locked->mode(), google::storage::v2::Object::Retention::LOCKED);

  for (char const* invalid_mode : {"UNLOCKED", "locked", "test-only-invalid"}) {
    EXPECT_THAT(ToProto(storage::ObjectRetention{invalid_mode, tp}),
                StatusIs(StatusCode::kInvalidArgument));
  }
}

TEST(GrpcClientFromProto, EnterpriseStorageClass) {
  std::vector<std::string> const enterprise_classes = {
      storage::storage_class::StandardEnterprise(),
      storage::storage_class::LrStandardEnterprise(),
      storage::storage_class::StandardFlexbackupEnterprise(),
  };

  for (std::string const& sc : enterprise_classes) {
    SCOPED_TRACE("Testing storage class: " + sc);
    storage_proto::Object input;
    input.set_bucket("projects/_/buckets/enterprise-bucket");
    input.set_name("enterprise-object");
    input.set_storage_class(sc);

    storage::ObjectMetadata const decoded = FromProto(input, Options{});
    EXPECT_THAT(decoded.storage_class(), Eq(sc));
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

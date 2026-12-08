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

#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/bigtable/internal/sessions/transport/peer_info.h"
#include "absl/strings/escaping.h"
#include "google/bigtable/v2/peer_info.pb.h"
#include <gtest/gtest.h>
#include <map>
#include <string>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace transport {
namespace {

TEST(PeerInfoTest, DecodesWebSafeBase64ProtoHeader) {
  google::bigtable::v2::PeerInfo proto_peer;
  proto_peer.set_google_frontend_id(10101);
  proto_peer.set_application_frontend_id(20202);
  proto_peer.set_application_frontend_region("us-east1");
  proto_peer.set_application_frontend_zone("us-east1-b");
  proto_peer.set_application_frontend_subzone("us-east1-b:sub1");
  proto_peer.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_DIRECT_ACCESS);

  std::string const encoded =
      absl::WebSafeBase64Escape(proto_peer.SerializeAsString());
  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info", encoded}};
  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 10101);
  EXPECT_EQ(info.application_frontend_id, 20202);
  EXPECT_EQ(info.peer_id(), 20202);
  EXPECT_EQ(info.application_frontend_region, "us-east1");
  EXPECT_EQ(info.application_frontend_zone, "us-east1-b");
  EXPECT_EQ(info.application_frontend_subzone, "us-east1-b:sub1");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kSessionDirectAccess);
  EXPECT_TRUE(info.IsDirectAccess());
}

TEST(PeerInfoTest, SkipsInvalidEntryAndParsesSubsequentValidHeader) {
  google::bigtable::v2::PeerInfo proto_peer;
  proto_peer.set_google_frontend_id(16382);
  proto_peer.set_application_frontend_id(777);
  proto_peer.set_application_frontend_zone("us-central1-a");
  proto_peer.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_CLOUD_PATH);

  std::string const encoded =
      absl::Base64Escape(proto_peer.SerializeAsString());
  ASSERT_NE(encoded.find_first_of("+/"), std::string::npos);

  std::string const corrupt_proto = "\x0f";
  google::bigtable::v2::PeerInfo probe;
  ASSERT_FALSE(probe.ParseFromString(corrupt_proto));

  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info", ""},
      {"bigtable-peer-info", "   \t\n"},
      {"bigtable-peer-info", "!!!not-valid-base64!!!"},
      {"bigtable-peer-info", absl::WebSafeBase64Escape(corrupt_proto)},
      {"bigtable-peer-info", encoded},
  };

  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 16382);
  EXPECT_EQ(info.application_frontend_id, 777);
  EXPECT_EQ(info.application_frontend_zone, "us-central1-a");
  EXPECT_EQ(info.application_frontend_subzone, "us-central1-a");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kSessionCloudPath);
  EXPECT_FALSE(info.IsDirectAccess());
}

TEST(PeerInfoTest, DecodesBinaryFallbackHeader) {
  google::bigtable::v2::PeerInfo proto_peer;
  proto_peer.set_google_frontend_id(42);
  proto_peer.set_application_frontend_id(99);
  proto_peer.set_application_frontend_region("europe-west1");
  proto_peer.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS);

  std::string const corrupt_proto = "\x0f";
  google::bigtable::v2::PeerInfo probe;
  ASSERT_FALSE(probe.ParseFromString(corrupt_proto));

  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info-bin", ""},
      {"bigtable-peer-info-bin", corrupt_proto},
      {"bigtable-peer-info-bin", proto_peer.SerializeAsString()},
  };
  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 42);
  EXPECT_EQ(info.application_frontend_id, 99);
  EXPECT_EQ(info.application_frontend_region, "europe-west1");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kDirectAccess);
  EXPECT_TRUE(info.IsDirectAccess());
}

TEST(PeerInfoTest, ValidBase64CorruptProtoFallsBackToBinaryAndText) {
  std::string const corrupt_proto = "\x0f";
  google::bigtable::v2::PeerInfo probe;
  ASSERT_FALSE(probe.ParseFromString(corrupt_proto));
  std::string const valid_base64_corrupt_proto =
      absl::WebSafeBase64Escape(corrupt_proto);

  google::bigtable::v2::PeerInfo binary_peer;
  binary_peer.set_application_frontend_id(88);
  binary_peer.set_application_frontend_zone("us-east1-b");

  std::multimap<std::string, std::string> const binary_fallback_headers = {
      {"bigtable-peer-info", valid_base64_corrupt_proto},
      {"bigtable-peer-info-bin", binary_peer.SerializeAsString()},
      {"bigtable-peer-info-afe-id", "999"},
  };
  PeerInfo const from_binary = PeerInfo::FromHeaders(binary_fallback_headers);
  EXPECT_TRUE(from_binary.present_in_headers);
  EXPECT_EQ(from_binary.application_frontend_id, 88);
  EXPECT_EQ(from_binary.application_frontend_zone, "us-east1-b");
  EXPECT_EQ(from_binary.application_frontend_subzone, "us-east1-b");

  std::multimap<std::string, std::string> const text_fallback_headers = {
      {"bigtable-peer-info", valid_base64_corrupt_proto},
      {"bigtable-peer-info-bin", corrupt_proto},
      {"bigtable-peer-info-afe-id", "77"},
      {"bigtable-peer-info-zone", "us-west1-b"},
  };
  PeerInfo const from_text = PeerInfo::FromHeaders(text_fallback_headers);
  EXPECT_TRUE(from_text.present_in_headers);
  EXPECT_EQ(from_text.application_frontend_id, 77);
  EXPECT_EQ(from_text.application_frontend_zone, "us-west1-b");
  EXPECT_EQ(from_text.application_frontend_subzone, "us-west1-b");
}

TEST(PeerInfoTest, HeaderPrecedencePrefersBase64OverBinaryAndText) {
  google::bigtable::v2::PeerInfo base64_peer;
  base64_peer.set_google_frontend_id(10);
  base64_peer.set_application_frontend_id(20);
  base64_peer.set_application_frontend_region("us-east1");
  base64_peer.set_application_frontend_zone("us-east1-b");
  base64_peer.set_application_frontend_subzone("us-east1-b:s1");
  base64_peer.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_DIRECT_ACCESS);

  google::bigtable::v2::PeerInfo binary_peer;
  binary_peer.set_google_frontend_id(30);
  binary_peer.set_application_frontend_id(40);
  binary_peer.set_application_frontend_zone("us-west1-a");

  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info",
       absl::WebSafeBase64Escape(base64_peer.SerializeAsString())},
      {"bigtable-peer-info-bin", binary_peer.SerializeAsString()},
      {"bigtable-peer-info-gfe-id", "999"},
      {"bigtable-peer-info-afe-id", "888"},
      {"bigtable-peer-info-zone", ""},
      {"bigtable-peer-info-subzone", "overwrite-attempt"},
      {"bigtable-peer-info-region", "overwrite-region"},
      {"bigtable-peer-info-transport", "external"},
  };
  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 10);
  EXPECT_EQ(info.application_frontend_id, 20);
  EXPECT_EQ(info.application_frontend_region, "us-east1");
  EXPECT_EQ(info.application_frontend_zone, "us-east1-b");
  EXPECT_EQ(info.application_frontend_subzone, "us-east1-b:s1");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kSessionDirectAccess);
}

TEST(PeerInfoTest, HeaderPrecedencePrefersBinaryOverText) {
  google::bigtable::v2::PeerInfo binary_peer;
  binary_peer.set_google_frontend_id(30);
  binary_peer.set_application_frontend_id(40);
  binary_peer.set_application_frontend_zone("us-west1-a");
  binary_peer.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_CLOUD_PATH);

  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info-bin", binary_peer.SerializeAsString()},
      {"bigtable-peer-info-gfe-id", "999"},
      {"bigtable-peer-info-afe-id", "888"},
      {"bigtable-peer-info-zone", ""},
      {"bigtable-peer-info-subzone", "overwrite-attempt"},
      {"bigtable-peer-info-transport", "external"},
  };
  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 30);
  EXPECT_EQ(info.application_frontend_id, 40);
  EXPECT_EQ(info.application_frontend_zone, "us-west1-a");
  EXPECT_EQ(info.application_frontend_subzone, "us-west1-a");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kSessionCloudPath);
}

TEST(PeerInfoTest, UsesFallbackPeerIdAndZoneWhenHeadersAbsent) {
  std::multimap<std::string, std::string> const empty_headers;
  PeerInfo const info = PeerInfo::FromHeaders(empty_headers, 555, "us-west1-a");
  EXPECT_FALSE(info.present_in_headers);
  EXPECT_EQ(info.application_frontend_id, 555);
  EXPECT_EQ(info.application_frontend_subzone, "us-west1-a");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kUnknown);
  EXPECT_FALSE(info.IsDirectAccess());
}

TEST(PeerInfoTest, PartialProtoHeadersPreserveFallbackPeerIdAndPreferZone) {
  google::bigtable::v2::PeerInfo zone_only_proto;
  zone_only_proto.set_google_frontend_id(101);
  zone_only_proto.set_application_frontend_zone("us-central1-a");
  std::multimap<std::string, std::string> const zone_headers = {
      {"bigtable-peer-info",
       absl::WebSafeBase64Escape(zone_only_proto.SerializeAsString())},
  };
  PeerInfo const with_zone =
      PeerInfo::FromHeaders(zone_headers, 555, "us-west1-a");
  EXPECT_TRUE(with_zone.present_in_headers);
  EXPECT_EQ(with_zone.google_frontend_id, 101);
  EXPECT_EQ(with_zone.application_frontend_id, 555);
  EXPECT_EQ(with_zone.application_frontend_zone, "us-central1-a");
  EXPECT_EQ(with_zone.application_frontend_subzone, "us-central1-a");

  google::bigtable::v2::PeerInfo region_only_proto;
  region_only_proto.set_google_frontend_id(102);
  region_only_proto.set_application_frontend_region("europe-west1");
  std::multimap<std::string, std::string> const region_headers = {
      {"bigtable-peer-info-bin", region_only_proto.SerializeAsString()},
  };
  PeerInfo const with_region =
      PeerInfo::FromHeaders(region_headers, 555, "us-west1-a");
  EXPECT_TRUE(with_region.present_in_headers);
  EXPECT_EQ(with_region.google_frontend_id, 102);
  EXPECT_EQ(with_region.application_frontend_id, 555);
  EXPECT_EQ(with_region.application_frontend_region, "europe-west1");
  EXPECT_EQ(with_region.application_frontend_zone, "");
  EXPECT_EQ(with_region.application_frontend_subzone, "us-west1-a");
}

TEST(PeerInfoTest, PartialTextHeadersPreserveFallbackPeerIdAndPreferZone) {
  std::multimap<std::string, std::string> const zone_headers = {
      {"bigtable-peer-info-zone", "us-east4-a"},
  };
  PeerInfo const with_zone =
      PeerInfo::FromHeaders(zone_headers, 555, "us-west1-a");
  EXPECT_TRUE(with_zone.present_in_headers);
  EXPECT_EQ(with_zone.application_frontend_id, 555);
  EXPECT_EQ(with_zone.application_frontend_zone, "us-east4-a");
  EXPECT_EQ(with_zone.application_frontend_subzone, "us-east4-a");

  std::multimap<std::string, std::string> const region_headers = {
      {"bigtable-peer-info-region", "us-east4"},
  };
  PeerInfo const with_region =
      PeerInfo::FromHeaders(region_headers, 555, "us-west1-a");
  EXPECT_TRUE(with_region.present_in_headers);
  EXPECT_EQ(with_region.application_frontend_id, 555);
  EXPECT_EQ(with_region.application_frontend_region, "us-east4");
  EXPECT_EQ(with_region.application_frontend_zone, "");
  EXPECT_EQ(with_region.application_frontend_subzone, "us-west1-a");
}

TEST(PeerInfoTest, IgnoresEmptyAndInvalidTextFallbackHeaders) {
  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info-gfe-id", ""},
      {"bigtable-peer-info-gfe-id", "not-a-number"},
      {"bigtable-peer-info-afe-id", ""},
      {"bigtable-peer-info-afe-id", "abc"},
      {"bigtable-peer-info-zone", ""},
      {"bigtable-peer-info-subzone", ""},
      {"bigtable-peer-info-region", ""},
      {"bigtable-peer-info-transport", ""},
      {"bigtable-peer-info-transport", "unrecognized_transport"},
  };
  PeerInfo const info = PeerInfo::FromHeaders(headers, 555, "us-west1-a");
  EXPECT_FALSE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 0);
  EXPECT_EQ(info.application_frontend_id, 555);
  EXPECT_EQ(info.application_frontend_zone, "");
  EXPECT_EQ(info.application_frontend_subzone, "us-west1-a");
  EXPECT_EQ(info.application_frontend_region, "");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kUnknown);
}

TEST(PeerInfoTest, TextFallbackHeadersSkipInvalidDuplicatesAndUseFirstValid) {
  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info-gfe-id", "bad"},
      {"bigtable-peer-info-gfe-id", "12"},
      {"bigtable-peer-info-gfe-id", "99"},
      {"bigtable-peer-info-afe-id", ""},
      {"bigtable-peer-info-afe-id", "34"},
      {"bigtable-peer-info-afe-id", "88"},
      {"bigtable-peer-info-zone", ""},
      {"bigtable-peer-info-zone", "us-east4-a"},
      {"bigtable-peer-info-zone", "us-east4-b"},
      {"bigtable-peer-info-subzone", ""},
      {"bigtable-peer-info-subzone", "us-east4-a:s2"},
      {"bigtable-peer-info-subzone", "us-east4-a:s3"},
      {"bigtable-peer-info-region", ""},
      {"bigtable-peer-info-region", "us-east4"},
      {"bigtable-peer-info-region", "us-west1"},
      {"bigtable-peer-info-transport", ""},
      {"bigtable-peer-info-transport", "bogus"},
      {"bigtable-peer-info-transport", "cloud_path"},
      {"bigtable-peer-info-transport", "external"},
  };
  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 12);
  EXPECT_EQ(info.application_frontend_id, 34);
  EXPECT_EQ(info.application_frontend_zone, "us-east4-a");
  EXPECT_EQ(info.application_frontend_subzone, "us-east4-a:s2");
  EXPECT_EQ(info.application_frontend_region, "us-east4");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kSessionCloudPath);
}

TEST(PeerInfoTest, ParsesTextFallbackHeaders) {
  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info-gfe-id", "12"},
      {"bigtable-peer-info-afe-id", "34"},
      {"bigtable-peer-info-zone", "us-east4-a"},
      {"bigtable-peer-info-subzone", "us-east4-a:s2"},
      {"bigtable-peer-info-region", "us-east4"},
      {"bigtable-peer-info-transport", "direct_access"},
  };
  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 12);
  EXPECT_EQ(info.application_frontend_id, 34);
  EXPECT_EQ(info.application_frontend_zone, "us-east4-a");
  EXPECT_EQ(info.application_frontend_subzone, "us-east4-a:s2");
  EXPECT_EQ(info.application_frontend_region, "us-east4");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kSessionDirectAccess);

  PeerInfo const cloud_path =
      PeerInfo::FromHeaders({{"bigtable-peer-info-transport", "cloud_path"}});
  EXPECT_TRUE(cloud_path.present_in_headers);
  EXPECT_EQ(cloud_path.transport_type,
            PeerInfo::TransportType::kSessionCloudPath);

  PeerInfo const external =
      PeerInfo::FromHeaders({{"bigtable-peer-info-transport", "external"}});
  EXPECT_TRUE(external.present_in_headers);
  EXPECT_EQ(external.transport_type, PeerInfo::TransportType::kSessionExternal);
}

TEST(PeerInfoTest, MapsAllTransportTypesAndFormatsStrings) {
  using ProtoType = google::bigtable::v2::PeerInfo::TransportType;
  using LocalType = PeerInfo::TransportType;

  EXPECT_EQ(PeerInfo::MapProtoTransportType(
                google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_UNKNOWN),
            LocalType::kUnknown);
  EXPECT_EQ(PeerInfo::MapProtoTransportType(
                google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_EXTERNAL),
            LocalType::kExternal);
  EXPECT_EQ(PeerInfo::MapProtoTransportType(
                google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_CLOUD_PATH),
            LocalType::kCloudPath);
  EXPECT_EQ(PeerInfo::MapProtoTransportType(
                google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS),
            LocalType::kDirectAccess);
  EXPECT_EQ(PeerInfo::MapProtoTransportType(
                google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_UNKNOWN),
            LocalType::kSessionUnknown);
  EXPECT_EQ(
      PeerInfo::MapProtoTransportType(
          google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_EXTERNAL),
      LocalType::kSessionExternal);
  EXPECT_EQ(
      PeerInfo::MapProtoTransportType(
          google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_CLOUD_PATH),
      LocalType::kSessionCloudPath);
  EXPECT_EQ(
      PeerInfo::MapProtoTransportType(
          google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_DIRECT_ACCESS),
      LocalType::kSessionDirectAccess);
  EXPECT_EQ(PeerInfo::MapProtoTransportType(static_cast<ProtoType>(999)),
            LocalType::kUnknown);

  EXPECT_EQ(PeerInfo::TransportTypeToString(LocalType::kUnknown),
            "transport_type_unknown");
  EXPECT_EQ(PeerInfo::TransportTypeToString(LocalType::kExternal),
            "transport_type_external");
  EXPECT_EQ(PeerInfo::TransportTypeToString(LocalType::kCloudPath),
            "transport_type_cloud_path");
  EXPECT_EQ(PeerInfo::TransportTypeToString(LocalType::kDirectAccess),
            "transport_type_direct_access");
  EXPECT_EQ(PeerInfo::TransportTypeToString(LocalType::kSessionUnknown),
            "transport_type_session_unknown");
  EXPECT_EQ(PeerInfo::TransportTypeToString(LocalType::kSessionExternal),
            "transport_type_session_external");
  EXPECT_EQ(PeerInfo::TransportTypeToString(LocalType::kSessionCloudPath),
            "transport_type_session_cloud_path");
  EXPECT_EQ(PeerInfo::TransportTypeToString(LocalType::kSessionDirectAccess),
            "transport_type_session_direct_access");
  EXPECT_EQ(PeerInfo::TransportTypeToString(static_cast<LocalType>(999)),
            "transport_type_unknown");
}

}  // namespace
}  // namespace transport
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

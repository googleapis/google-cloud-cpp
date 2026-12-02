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
  proto_peer.set_application_frontend_id(777);
  proto_peer.set_application_frontend_zone("us-central1-a");
  proto_peer.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_CLOUD_PATH);

  std::string const encoded =
      absl::Base64Escape(proto_peer.SerializeAsString());
  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info", ""},
      {"bigtable-peer-info", "!!!not-valid-base64!!!"},
      {"bigtable-peer-info", encoded},
  };

  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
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

  std::multimap<std::string, std::string> const headers = {
      {"bigtable-peer-info-bin", proto_peer.SerializeAsString()}};
  PeerInfo const info = PeerInfo::FromHeaders(headers);
  EXPECT_TRUE(info.present_in_headers);
  EXPECT_EQ(info.google_frontend_id, 42);
  EXPECT_EQ(info.application_frontend_id, 99);
  EXPECT_EQ(info.application_frontend_region, "europe-west1");
  EXPECT_EQ(info.transport_type, PeerInfo::TransportType::kDirectAccess);
  EXPECT_TRUE(info.IsDirectAccess());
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
  EXPECT_EQ(cloud_path.transport_type,
            PeerInfo::TransportType::kSessionCloudPath);

  PeerInfo const external =
      PeerInfo::FromHeaders({{"bigtable-peer-info-transport", "external"}});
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
}

}  // namespace
}  // namespace transport
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

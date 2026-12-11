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
#include "absl/strings/numbers.h"
#include <optional>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace transport {
namespace {

void ApplyPeerInfoProto(google::bigtable::v2::PeerInfo proto_info,
                        PeerInfo& info) {
  info.present_in_headers = true;
  info.google_frontend_id = proto_info.google_frontend_id();
  info.application_frontend_id = proto_info.application_frontend_id();
  if (!proto_info.application_frontend_region().empty()) {
    info.application_frontend_region =
        std::move(*proto_info.mutable_application_frontend_region());
  }
  if (!proto_info.application_frontend_subzone().empty()) {
    info.application_frontend_subzone =
        std::move(*proto_info.mutable_application_frontend_subzone());
  }
  if (!proto_info.application_frontend_zone().empty()) {
    info.application_frontend_zone =
        std::move(*proto_info.mutable_application_frontend_zone());
    if (info.application_frontend_subzone.empty()) {
      info.application_frontend_subzone = info.application_frontend_zone;
    }
  }
  if (proto_info.transport_type() !=
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_UNKNOWN) {
    info.transport_type =
        PeerInfo::MapProtoTransportType(proto_info.transport_type());
  }
}

bool ApplyBase64PeerInfoHeaders(
    std::multimap<std::string, std::string> const& headers, PeerInfo& info) {
  auto const [begin, end] = headers.equal_range("bigtable-peer-info");
  for (auto it = begin; it != end; ++it) {
    if (it->second.empty()) continue;
    std::string decoded;
    if (!absl::WebSafeBase64Unescape(it->second, &decoded) &&
        !absl::Base64Unescape(it->second, &decoded)) {
      continue;
    }
    if (decoded.empty()) continue;
    google::bigtable::v2::PeerInfo proto_info;
    if (proto_info.ParseFromString(decoded)) {
      ApplyPeerInfoProto(std::move(proto_info), info);
      return true;
    }
  }
  return false;
}

bool ApplyBinaryPeerInfoHeaders(
    std::multimap<std::string, std::string> const& headers, PeerInfo& info) {
  auto const [begin, end] = headers.equal_range("bigtable-peer-info-bin");
  for (auto it = begin; it != end; ++it) {
    if (it->second.empty()) continue;
    google::bigtable::v2::PeerInfo proto_info;
    if (proto_info.ParseFromString(it->second)) {
      ApplyPeerInfoProto(std::move(proto_info), info);
      return true;
    }
  }
  return false;
}

std::optional<std::int64_t> FindFirstInt64Header(
    std::multimap<std::string, std::string> const& headers,
    std::string const& key) {
  auto const [begin, end] = headers.equal_range(key);
  for (auto it = begin; it != end; ++it) {
    std::int64_t parsed = 0;
    if (absl::SimpleAtoi(it->second, &parsed)) return parsed;
  }
  return std::nullopt;
}

std::optional<std::string_view> FindFirstNonEmptyHeader(
    std::multimap<std::string, std::string> const& headers,
    std::string const& key) {
  auto const [begin, end] = headers.equal_range(key);
  for (auto it = begin; it != end; ++it) {
    if (!it->second.empty()) return std::string_view(it->second);
  }
  return std::nullopt;
}

void ApplyTextFallbackHeaders(
    std::multimap<std::string, std::string> const& headers, PeerInfo& info) {
  if (std::optional<std::int64_t> const gfe_id =
          FindFirstInt64Header(headers, "bigtable-peer-info-gfe-id");
      gfe_id.has_value()) {
    info.google_frontend_id = *gfe_id;
    info.present_in_headers = true;
  }
  if (std::optional<std::int64_t> const app_frontend_id =
          FindFirstInt64Header(headers, "bigtable-peer-info-afe-id");
      app_frontend_id.has_value()) {
    info.application_frontend_id = *app_frontend_id;
    info.present_in_headers = true;
  }
  if (std::optional<std::string_view> const subzone =
          FindFirstNonEmptyHeader(headers, "bigtable-peer-info-subzone");
      subzone.has_value()) {
    info.application_frontend_subzone = *subzone;
    info.present_in_headers = true;
  }
  if (std::optional<std::string_view> const zone =
          FindFirstNonEmptyHeader(headers, "bigtable-peer-info-zone");
      zone.has_value()) {
    info.application_frontend_zone = *zone;
    if (info.application_frontend_subzone.empty()) {
      info.application_frontend_subzone = info.application_frontend_zone;
    }
    info.present_in_headers = true;
  }
  if (std::optional<std::string_view> const region =
          FindFirstNonEmptyHeader(headers, "bigtable-peer-info-region");
      region.has_value()) {
    info.application_frontend_region = *region;
    info.present_in_headers = true;
  }
  auto const [begin, end] = headers.equal_range("bigtable-peer-info-transport");
  for (auto it = begin; it != end; ++it) {
    if (it->second == "direct_access") {
      info.transport_type = PeerInfo::TransportType::kSessionDirectAccess;
      info.present_in_headers = true;
      break;
    }
    if (it->second == "cloud_path") {
      info.transport_type = PeerInfo::TransportType::kSessionCloudPath;
      info.present_in_headers = true;
      break;
    }
    if (it->second == "external") {
      info.transport_type = PeerInfo::TransportType::kSessionExternal;
      info.present_in_headers = true;
      break;
    }
  }
}

}  // namespace

PeerInfo::TransportType PeerInfo::MapProtoTransportType(
    google::bigtable::v2::PeerInfo::TransportType proto_type) {
  switch (proto_type) {
    case google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_EXTERNAL:
      return TransportType::kExternal;
    case google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_CLOUD_PATH:
      return TransportType::kCloudPath;
    case google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS:
      return TransportType::kDirectAccess;
    case google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_UNKNOWN:
      return TransportType::kSessionUnknown;
    case google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_EXTERNAL:
      return TransportType::kSessionExternal;
    case google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_CLOUD_PATH:
      return TransportType::kSessionCloudPath;
    case google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_SESSION_DIRECT_ACCESS:
      return TransportType::kSessionDirectAccess;
    case google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_UNKNOWN:
    default:
      return TransportType::kUnknown;
  }
}

std::string_view PeerInfo::TransportTypeToString(TransportType type) {
  switch (type) {
    case TransportType::kExternal:
      return "transport_type_external";
    case TransportType::kCloudPath:
      return "transport_type_cloud_path";
    case TransportType::kDirectAccess:
      return "transport_type_direct_access";
    case TransportType::kSessionUnknown:
      return "transport_type_session_unknown";
    case TransportType::kSessionExternal:
      return "transport_type_session_external";
    case TransportType::kSessionCloudPath:
      return "transport_type_session_cloud_path";
    case TransportType::kSessionDirectAccess:
      return "transport_type_session_direct_access";
    case TransportType::kUnknown:
    default:
      return "transport_type_unknown";
  }
}

PeerInfo PeerInfo::FromHeaders(
    std::multimap<std::string, std::string> const& headers) {
  return FromHeaders(headers, 0, "");
}

PeerInfo PeerInfo::FromHeaders(
    std::multimap<std::string, std::string> const& headers,
    std::int64_t fallback_peer_id, std::string fallback_zone) {
  PeerInfo info;
  if (!ApplyBase64PeerInfoHeaders(headers, info) &&
      !ApplyBinaryPeerInfoHeaders(headers, info)) {
    ApplyTextFallbackHeaders(headers, info);
  }
  if (info.application_frontend_id == 0) {
    info.application_frontend_id = fallback_peer_id;
  }
  if (info.application_frontend_subzone.empty()) {
    info.application_frontend_subzone = std::move(fallback_zone);
  }
  return info;
}

}  // namespace transport
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

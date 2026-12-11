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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TRANSPORT_PEER_INFO_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TRANSPORT_PEER_INFO_H

#include "google/cloud/version.h"
#include "google/bigtable/v2/peer_info.pb.h"
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace transport {

/// Parsed representation of the `bigtable-peer-info` initial metadata header.
///
/// Resolved synchronously from server initial metadata before the session is
/// announced to the pool.
struct PeerInfo {
  enum class TransportType {
    kUnknown = 0,
    kExternal = 1,
    kCloudPath = 2,
    kDirectAccess = 3,
    kSessionUnknown = 4,
    kSessionExternal = 5,
    kSessionCloudPath = 6,
    kSessionDirectAccess = 7,
  };

  std::int64_t google_frontend_id = 0;
  // Backend peer ID (0 indicates the default unknown bucket).
  std::int64_t application_frontend_id = 0;
  std::string application_frontend_region;
  std::string application_frontend_zone;
  std::string application_frontend_subzone;
  TransportType transport_type = TransportType::kUnknown;
  bool present_in_headers = false;

  std::int64_t peer_id() const { return application_frontend_id; }

  bool IsDirectAccess() const {
    return transport_type == TransportType::kSessionDirectAccess ||
           transport_type == TransportType::kDirectAccess;
  }

  static TransportType MapProtoTransportType(
      google::bigtable::v2::PeerInfo::TransportType proto_type);

  static std::string_view TransportTypeToString(TransportType type);

  /// Parses `PeerInfo` from initial metadata headers (`bigtable-peer-info`).
  static PeerInfo FromHeaders(
      std::multimap<std::string, std::string> const& headers);

  /// Parses `PeerInfo` from initial metadata headers, using `fallback_peer_id`
  /// and `fallback_zone` when those fields are absent from metadata.
  static PeerInfo FromHeaders(
      std::multimap<std::string, std::string> const& headers,
      std::int64_t fallback_peer_id, std::string fallback_zone);
};

}  // namespace transport
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_TRANSPORT_PEER_INFO_H

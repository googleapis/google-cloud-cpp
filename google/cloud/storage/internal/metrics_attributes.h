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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_ATTRIBUTES_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_ATTRIBUTES_H

#include "google/cloud/storage/version.h"
#include <opentelemetry/common/attribute_value.h>
#include <opentelemetry/nostd/string_view.h>
#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

using MetricAttribute = std::pair<opentelemetry::nostd::string_view,
                                  opentelemetry::common::AttributeValue>;

inline opentelemetry::nostd::string_view ToNostd(std::string_view sv) {
  return opentelemetry::nostd::string_view(sv.data(), sv.size());
}

/// Converts @p elapsed to non-negative seconds for OpenTelemetry duration
/// histograms, clamping negative clock deltas to `0.0`.
inline double DurationToNonNegativeSeconds(
    std::chrono::steady_clock::duration elapsed) {
  return elapsed < std::chrono::steady_clock::duration::zero()
             ? 0.0
             : std::chrono::duration<double>(elapsed).count();
}

/// Returns the bare `major.minor.patch` SDK version for `gcp.client.version`.
std::string SemanticVersionString();

/// Builds the 5 common Storage metric attributes (`gcp.client.version`,
/// `gcp.client.artifact`, `gcp.client.service`, `server.address`, and
/// `rpc.system.name`) followed by metric-specific @p extra attributes.
template <typename... Extra>
std::array<MetricAttribute, 5 + sizeof...(Extra)> MakeStorageMetricAttributes(
    std::string_view client_version, std::string_view server_address,
    std::string_view rpc_system, Extra&&... extra) {
  return {{
      {"gcp.client.version", ToNostd(client_version)},
      {"gcp.client.artifact",
       opentelemetry::nostd::string_view("google-cloud-cpp")},
      {"gcp.client.service", opentelemetry::nostd::string_view("storage")},
      {"server.address", ToNostd(server_address)},
      {"rpc.system.name", ToNostd(rpc_system)},
      std::forward<Extra>(extra)...,
  }};
}

/// Normalizes a configured endpoint into the `server.address` attribute value
/// by stripping URI schemes, paths/queries, IPv6 brackets, and trailing ports.
std::string NormalizeServerAddress(std::string_view endpoint);

/// Classifies a gRPC peer URI or IP address into `"directpath"`,
/// `"cloudpath"`, or `"unknown"` for the `network.path` attribute.
std::string_view NetworkPathOfPeer(std::string_view peer);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_ATTRIBUTES_H

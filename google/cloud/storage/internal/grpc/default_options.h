// Copyright 2024 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_DEFAULT_OPTIONS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_DEFAULT_OPTIONS_H

#include "google/cloud/internal/detect_gcp.h"
#include "google/cloud/options.h"
#include "google/cloud/version.h"
#include <memory>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * The default options for gRPC.
 *
 * This adds some additional defaults to the options for REST. The result has
 * `storage::IamEndpointOption` only if the application set it.
 */
Options DefaultOptionsGrpc(Options = {},
                           std::shared_ptr<internal::GcpDetector> const&
                               gcp_detector = internal::MakeGcpDetector());

/// Overload of `DefaultOptionsGrpc` that takes an explicit `force-xds` support
/// flag for testing.
Options DefaultOptionsGrpc(
    Options options, std::shared_ptr<internal::GcpDetector> const& gcp_detector,
    bool grpc_supports_force_xds);

bool GrpcEnableMetricsIsSafe(int major, int minor, int patch);
bool GrpcEnableMetricsIsSafe();

/// Returns true if gRPC `major.minor.patch` honors the `force-xds` query
/// parameter in `google-c2p` targets (gRPC >= 1.85.0).
bool GrpcForceXdsIsSupported(int major, int minor, int patch);
bool GrpcForceXdsIsSupported();

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_DEFAULT_OPTIONS_H

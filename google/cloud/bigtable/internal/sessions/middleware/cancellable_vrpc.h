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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_CANCELLABLE_VRPC_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_CANCELLABLE_VRPC_H

#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include "google/bigtable/v2/session.pb.h"
#include <chrono>
#include <functional>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace middleware {

/// Short-circuits outbound virtual RPC attempts if the caller's deadline has
/// already expired prior to dispatch.
class CancellableVRpc {
 public:
  using GenericCallback = std::function<void(
      google::cloud::StatusOr<google::bigtable::v2::VirtualRpcResponse>)>;

  using OperationFn = std::function<void(GenericCallback)>;

  /// Checks a pre-computed @p deadline before invoking @p operation (avoiding
  /// dereferencing a `grpc::ClientContext` on background retry threads).
  ///
  /// If @p deadline is finite (less than `time_point::max()`) and has already
  /// elapsed, @p operation is not invoked and @p callback (if non-null) is
  /// immediately completed with `DEADLINE_EXCEEDED` marked write-uncommitted
  /// (`MarkWriteUncommitted`). If @p operation is null and the deadline has not
  /// elapsed, @p callback (if non-null) is completed with `INVALID_ARGUMENT`
  /// marked write-uncommitted.
  static void Intercept(std::chrono::system_clock::time_point deadline,
                        OperationFn const& operation, GenericCallback callback);
};

}  // namespace middleware
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_CANCELLABLE_VRPC_H

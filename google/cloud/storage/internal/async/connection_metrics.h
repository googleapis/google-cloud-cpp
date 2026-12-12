// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_CONNECTION_METRICS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_CONNECTION_METRICS_H

#include "google/cloud/storage/async/connection.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/version.h"
#include <memory>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Wraps an `AsyncConnection` to record operation-level OpenTelemetry metrics
/// (`gcp.storage.client.operations` and `gcp.client.request.duration`) using a
/// constructor-injected `OperationMetrics` recorder.
///
/// Unary async operations (`GetBucket`, `InsertObject`, `ReadObjectRange`,
/// `ComposeObject`, and `DeleteObject`) record when the underlying `future`
/// resolves (using the `opentelemetry::context::Context` active at invocation
/// time); `CANCELLED` is only recorded if the operation state is destroyed
/// without resolving (for example on a broken promise). Streaming handle
/// wrappers (`ReadObject`, `Open`, upload writers, and `RewriteObject`) are
/// forwarded unchanged here and will be instrumented in follow-up changes.
///
/// Returns @p impl unchanged if @p metrics is null.
std::shared_ptr<storage::AsyncConnection> MakeMetricsAsyncConnection(
    std::shared_ptr<storage::AsyncConnection> impl,
    std::shared_ptr<OperationMetrics> metrics);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_CONNECTION_METRICS_H

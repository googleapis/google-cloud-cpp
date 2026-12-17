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
#include "google/cloud/storage/internal/payload_metrics.h"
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
/// without resolving (for example on a broken promise). Resumable upload
/// writers (`StartUnbufferedUpload`, `StartBufferedUpload`,
/// `ResumeUnbufferedUpload`, and `ResumeBufferedUpload`) wrap the returned
/// `AsyncWriterConnection` so operation metrics span from upload initiation
/// until `Finalize()`, `Close()`, a fatal error, or writer destruction
/// (destroying an open writer records `CANCELLED`).
/// Already-finalized resumed writers (whose `PersistedState()` holds an
/// `Object`) record `OK` immediately and are returned unwrapped.
///
/// Streaming handle wrappers (`Open`, `ReadObject`, appendable uploads, and
/// `RewriteObject`) are forwarded unchanged here and will be instrumented in
/// follow-up changes.
///
/// Returns @p impl unchanged if @p metrics is null.
std::shared_ptr<storage::AsyncConnection> MakeMetricsAsyncConnection(
    std::shared_ptr<storage::AsyncConnection> impl,
    std::shared_ptr<OperationMetrics> metrics);

/// Wraps an `AsyncConnection` to record operation-level metrics via @p metrics
/// and `gcp.storage.client.request.body.size` via @p payload_metrics once per
/// logical upload lifecycle for `InsertObject` and resumable upload writers,
/// using the `opentelemetry::context::Context` active at invocation time.
///
/// For `InsertObject`, records the payload size on successful completion
/// (including `0`-byte objects) and omits the metric on error.
///
/// For resumable upload writers, records the cumulative bytes passed to
/// successful `Write()`, `Flush()`, `Close()`, and `Finalize()` calls on
/// `Finalize()`, `Close()`, fatal error, or destruction (whichever comes
/// first). Records `0` for valid empty completions and already-finalized
/// resumes; omits the metric when an error or abandonment occurs with `0`
/// bytes recorded, while still recording prior bytes on partial transfers.
/// Because buffered writers return `OK` from `Write()` as soon as bytes are
/// accepted into the client buffer, failed or abandoned buffered uploads may
/// include accepted bytes that were not yet flushed to the server.
///
/// Returns @p impl unchanged if both @p metrics and @p payload_metrics are
/// null.
std::shared_ptr<storage::AsyncConnection> MakeMetricsAsyncConnection(
    std::shared_ptr<storage::AsyncConnection> impl,
    std::shared_ptr<OperationMetrics> metrics,
    std::shared_ptr<PayloadMetrics> payload_metrics);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_CONNECTION_METRICS_H

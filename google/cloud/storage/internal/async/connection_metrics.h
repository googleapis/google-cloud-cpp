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
/// without resolving (for example on a broken promise). Resumable and
/// appendable upload writers (`StartUnbufferedUpload`, `StartBufferedUpload`,
/// `ResumeUnbufferedUpload`, `ResumeBufferedUpload`,
/// `StartAppendableObjectUpload`, and `ResumeAppendableObjectUpload`) wrap the
/// returned `AsyncWriterConnection` so operation metrics span from upload
/// initiation until `Finalize()`, `Close()`, a fatal error, or writer
/// destruction (destroying an open writer records `CANCELLED`).
/// Already-finalized opens (resumed non-appendable writers whose
/// `PersistedState()` holds an `Object`, appendable opens with
/// `finish_write()`, or resumed appendable writers whose `PersistedState()`
/// `Object` has `finalize_time`) record `OK` immediately and are returned
/// unwrapped; open appendable writers without `finalize_time` are wrapped.
///
/// `RewriteObject` wraps the returned `AsyncRewriterConnection` so each
/// rewrite handle records a single logical operation (`gcp.storage.operation =
/// "RewriteObject"`, `gcp.client.method = "AsyncClient::StartRewrite"` or
/// `"AsyncClient::ResumeRewrite"`) spanning from the first `Iterate()` call
/// (capturing its `opentelemetry::context::Context`) until completion
/// (`has_resource()`), error, or abandonment (`CANCELLED`). Creating and
/// destroying a rewriter without calling `Iterate()` records nothing.
///
/// `ReadObject` wraps the returned `AsyncReaderConnection` and records
/// operation metrics on EOF, error, or early close. Matching sync
/// `MetricsObjectReadSource` (and Go/Java readers), a user-initiated early
/// close via `Cancel()` (the only path used by `~AsyncReader()`, which has no
/// `Close()`) or dropping the reader without a broken `Read()` promise records
/// `OK` (still recording non-`CANCELLED` errors, external `CANCELLED` statuses
/// when `Cancel()` was not called, and `CANCELLED` on a broken `Read()`
/// promise or broken/abandoned open future). `Open` wraps the returned
/// `ObjectDescriptorConnection` and its `Read()` range readers, recording
/// operation metrics once when the descriptor and all its range readers are
/// destroyed (`OK` if no range failed or hit a broken promise, otherwise the
/// first observed error).
///
/// Returns `nullptr` if @p impl is null (even when @p metrics is non-null);
/// otherwise returns @p impl unchanged if @p metrics is null.
std::shared_ptr<storage::AsyncConnection> MakeMetricsAsyncConnection(
    std::shared_ptr<storage::AsyncConnection> impl,
    std::shared_ptr<OperationMetrics> metrics);

/// Wraps an `AsyncConnection` to record operation-level metrics via @p metrics,
/// `gcp.storage.client.request.body.size` for `InsertObject` and resumable or
/// appendable upload writers, and `gcp.storage.client.response.body.size` for
/// `ReadObjectRange`, `ReadObject`, and `Open` via @p payload_metrics, using
/// the `opentelemetry::context::Context` active at invocation time.
///
/// For `InsertObject` and `ReadObjectRange`, records the payload size on
/// successful completion (including `0`-byte objects) and omits the metric on
/// error.
///
/// For `ReadObject`, records `response.body.size` on EOF, error, or early
/// close. For `Open`, records aggregated delivered bytes once when the
/// descriptor and all its range readers are destroyed. Both record `0` for
/// valid empty completions and `OK` early closes, and omit the metric when an
/// error occurs with `0` bytes delivered, while still recording delivered bytes
/// on partial transfers. Chunks drained by `Read()` calls started after
/// `Cancel()` are excluded from `response.body.size`.
///
/// For resumable and appendable upload writers, records the cumulative delta
/// bytes passed on open (when an appendable open request carries initial
/// `checksummed_data`) and to successful `Write()`, `Flush()`, `Close()`, and
/// `Finalize()` calls on that writer handle on `Finalize()`, `Close()`, fatal
/// error, or destruction (whichever comes first, waiting on successful
/// completion for any in-flight `Write()` or `Flush()` calls to settle before
/// emitting payload bytes).
/// Records `0` for valid empty completions and already-finalized opens without
/// opening payload data (or the opening `checksummed_data` size when an
/// already-finalized appendable open carries initial bytes); omits the metric
/// when an error or abandonment occurs with `0` bytes recorded, while still
/// recording prior bytes on partial transfers. Because buffered
/// and appendable writers can succeed from `Write()` before the data is
/// flushed, failed or abandoned buffered or appendable uploads may include
/// accepted bytes that were not yet flushed to the server.
///
/// Returns `nullptr` if @p impl is null (even when @p metrics or
/// @p payload_metrics is non-null); otherwise returns @p impl unchanged if both
/// @p metrics and @p payload_metrics are null.
std::shared_ptr<storage::AsyncConnection> MakeMetricsAsyncConnection(
    std::shared_ptr<storage::AsyncConnection> impl,
    std::shared_ptr<OperationMetrics> metrics,
    std::shared_ptr<PayloadMetrics> payload_metrics);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_CONNECTION_METRICS_H

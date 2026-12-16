// Copyright 2023 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_ASYNC_WRITER_CONNECTION_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_ASYNC_WRITER_CONNECTION_H

#include "google/cloud/storage/async/write_payload.h"
#include "google/cloud/storage/object_metadata.h"
#include "google/cloud/future.h"
#include "google/cloud/rpc_metadata.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include "google/storage/v2/storage.pb.h"
#include <cstdint>
#include <string>
#include <variant>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * An interface to asynchronously perform resumable uploads.
 *
 * The client library uses the
 * `google.storage.v2.StorageService.BidiWriteObject` RPC to perform
 * asynchronous resumable uploads to Google Cloud Storage. As the name implies,
 * this is a bi-directional RPC. The messages sent via this RPC are
 * `google.storage.v2.BidiWriteObjectRequest` and
 * `google.storage.v2.BidiWriteObjectResponse`.
 * - The `BidiWriteObjectRequest` messages upload the object data.
 * - The last `BidiWriteObjectRequest` message in an upload must include a
 *   `finalize` attribute. These messages result in a `BidiWriteObjectResponse`
 *   message, which includes the metadata of the GCS object created by the
 *   upload.
 * - `BidiWriteObjectRequest` messages may include a `flush` attribute. Such
 *   messages result in a `BidiReadObjectResponse` message, which includes how
 *   much of the uploaded data has been persisted.
 * - `BidiWriteObjectRequest` messages may not include more than
 *   `google.storage.v2.ServiceConstants.MAX_WRITE_CHUNK_BYTES` bytes of
 *   payload.
 *
 * In this interface different member functions write messages with different
 * attributes.
 *
 * The `Write()` member function uploads some data, without setting any
 * `finalize` or `flush` attributes. If necessary, the data is broken into
 * multiple `BidiWriteObjectRequest` messages.
 *
 * The `Finalize()` member function uploads some data and sets the `finalize`
 * attribute. If needed, the data is broken into multiple messages to satisfy
 * the `MAX_WRITE_CHUNK_BYTES` limit. Only the last message has the `finalize`
 * attribute. This function also waits for the response message and returns
 * the object metadata (or an error).
 *
 * The `Flush()` member function uploads some data and sets the `flush`
 * attribute. As with the other functions the data may need to be broken into
 * multiple messages. Only the last message will have the `flush` attribute set.
 *
 * This interface can be used to mock the behavior of these bidirectional
 * streaming RPCs. Applications may use these mocks in their own tests.
 *
 * @warning
 * @parblock
 * We expect most applications will use this class in mocks or via the
 * `AsyncWriter` wrapper, and do not recommend its use outside mocks.
 *
 * If using this class directly keep in mind the following restrictions for
 * connections returned by `StartUnbufferedUpload()` or
 * `ResumeUnbufferedUpload()` (connections returned by
 * `StartBufferedUpload()`, `ResumeBufferedUpload()`,
 * `StartAppendableObjectUpload()`, and `ResumeAppendableObjectUpload()`
 * synchronize entry points, allow overlapping `Write()`, `Flush()`, and
 * `Query()` calls, and allow calling `Finalize()` or `Close()` while earlier
 * `Write()`, `Flush()`, or `Query()` calls are pending; however, no
 * `Write()` or `Flush()` may be issued after `Finalize()` or `Close()`
 * starts, and `Finalize()` and `Close()` remain single-use and mutually
 * exclusive):
 *
 * - Never destroy an `AsyncWriterConnection` object while any
 *   calls to `Write()`, `Flush()`, `Query()`, `Finalize()`, or `Close()` are
 *   pending.
 * - For unbuffered connections, have at most one call to `Write()`, `Flush()`,
 *   or `Close()` pending.
 * - For unbuffered connections, do not issue a `Write()` call while a
 *   `Flush()` or `Close()` call is pending or vice-versa.
 * - Do not issue any `Finalize()` or `Close()` calls while a `Write()`,
 *   `Flush()`, or `Query()` call is pending on an unbuffered connection.
 * - Only issue one terminal call (`Finalize()` or `Close()`), and do not
 *   issue `Write()` or `Flush()` after it starts.
 * - For unbuffered connections, issue exactly one `Query()` call after a
 *   `Flush()` call completes.
 * @endparblock
 */
class AsyncWriterConnection {
 public:
  virtual ~AsyncWriterConnection() = default;

  /// Cancels the streaming RPC, terminating any pending operations.
  virtual void Cancel() = 0;

  /// Returns the upload id. Used to checkpoint the state and resume uploads.
  virtual std::string UploadId() const = 0;

  /// Returns the last known state of the upload. Updated during initialization
  /// and by successful `Query()` or `Finalize()` requests.
  virtual std::variant<std::int64_t, google::storage::v2::Object>
  PersistedState() const = 0;

  /// Uploads some data to the service.
  virtual future<Status> Write(WritePayload payload) = 0;

  /// Finalizes an upload.
  virtual future<StatusOr<google::storage::v2::Object>> Finalize(
      WritePayload) = 0;

  /// Uploads some data to the service and flushes the value.
  virtual future<Status> Flush(WritePayload payload) = 0;

  /// Cleanly flushes pending data and piggybacks a stream half-close
  /// (WritesDone).
  virtual future<Status> Close(WritePayload payload) {
    return Flush(std::move(payload));
  }

  /// Wait for the result of a `Flush()` call.
  virtual future<StatusOr<std::int64_t>> Query() = 0;

  /// Return the request metadata.
  virtual RpcMetadata GetRequestMetadata() = 0;

  /// Returns the latest write handle, if any.
  virtual std::optional<google::storage::v2::BidiWriteHandle> WriteHandle()
      const = 0;
  /// Returns the latest persisted data checksums, if any.
  virtual std::optional<google::storage::v2::ObjectChecksums>
  PersistedChecksums() const {
    return std::nullopt;
  }
};

/**
 * Configure the flow control algorithm for buffered uploads.
 *
 * Buffered uploads flow control the sender if the internal buffer exceeds the
 * HWM (High Watermark) value configured in this option.  The flow control is
 * released once the internal buffer drops below the LWM (Low Watermark) value
 * configured via `BufferedUploadLwmOption`, or once all the buffered data has
 * been sent to the service. The second condition matters because the service
 * may acknowledge data without persisting it, e.g., regular buckets only
 * persist 256KiB multiples until the upload is finalized. The library keeps
 * such data buffered, in case the upload needs to be resumed, but does not
 * hold the sender back for data that has already been sent.
 *
 * The library caps these values as follows (1) the LWM is always capped to the
 * [16MiB, 5TiB] range (the upper bound is
 * `std::numeric_limits<std::size_t>::max() / 4` on 32-bit platforms), and (2)
 * the HWM is always at least two times the LWM.
 */
struct BufferedUploadHwmOption {
  using Type = std::size_t;
};

/// @copydoc BufferedUploadHwmOption
struct BufferedUploadLwmOption {
  using Type = std::size_t;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_ASYNC_WRITER_CONNECTION_H

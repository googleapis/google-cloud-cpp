// Copyright 2021 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_OPTIONS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_OPTIONS_H

#include "google/cloud/storage/hashing_options.h"
#include "google/cloud/storage/idempotency_policy.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/backoff_policy.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/rest_options.h"
#include "google/cloud/options.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace storage_experimental {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Enable experimental request hedging for `storage::Client::ReadObject()` and
 * `storage::AsyncClient::Open()`.
 *
 * This option and the connection-wide limit options
 * (`ReadHedgeRateLimitOption`, `MaxConcurrentHedgesOption`, and
 * `MaxTotalHedgesOption`) must be configured at client creation time; enabling
 * hedging or setting connection-wide limits only per call has no effect. When
 * hedging is enabled on the client, individual `storage::Client::ReadObject()`
 * and `storage::AsyncClient::Open()` calls may opt out by setting
 * `EnableReadHedgingOption` to `false` or `MaxReadHedgesOption` to `0`, or
 * override `ReadHedgeDelayOption` and `MaxReadHedgesOption`.
 *
 * For `storage::Client::ReadObject()`, opening a download races the initial
 * request against one or more delayed, duplicate ("hedged") requests, and the
 * first successful response wins, unless a permanent error on the initial
 * request ends the race first. A read that stalls mid-stream, that is, one that
 * takes longer than `ReadHedgeDelayOption`, is raced the same way against
 * duplicate requests resuming from the stream's current offset.
 *
 * For `storage::AsyncClient::Open()`, `Open()` races the initial
 * `BidiReadObject` stream-open handshake against up to `MaxReadHedgesOption`
 * delayed attempts spaced by `ReadHedgeDelayOption`. Any initial read ranges
 * passed to `AsyncClient::Open()` (`storage::AsyncClient::InitialReadRanges`)
 * are sent with each hedged open attempt; subsequent reads and stream resumes
 * are not hedged.
 *
 * Hedging reduces tail latency at the cost of additional requests. For
 * `storage::AsyncClient::Open()`, each hedged attempt retries independently
 * under the configured retry policy, so consider setting
 * `ReadHedgeRateLimitOption`, `MaxConcurrentHedgesOption`, and
 * `MaxTotalHedgesOption` (all disabled by default) to bound load under
 * transient errors.
 *
 * The client records two OpenTelemetry counters through the global meter
 * provider in effect when the client is created:
 * `storage.read_hedging.hedges_dispatched`, the number of hedged requests
 * issued, and `storage.read_hedging.hedge_won`, the number of reads or stream
 * opens completed by a hedged request instead of the original one. Nothing is
 * recorded unless the application installs a meter provider before creating the
 * client.
 *
 * @ingroup storage-options
 */
struct EnableReadHedgingOption {
  using Type = bool;
};

/**
 * The maximum rate of hedged requests per second across the connection.
 *
 * The default is 0.0, meaning no rate limit.
 *
 * @ingroup storage-options
 */
struct ReadHedgeRateLimitOption {
  using Type = double;
};

/**
 * The maximum number of concurrently active hedged requests across the
 * connection.
 *
 * The default is 0, meaning no concurrency limit.
 *
 * @ingroup storage-options
 */
struct MaxConcurrentHedgesOption {
  using Type = std::int64_t;
};

/**
 * The maximum total number of hedged requests over the life of the connection.
 *
 * Once this many hedges have been sent, the connection stops hedging and serves
 * every later read or stream open with the primary request only. This bounds
 * the extra load hedging can add when a VM or the service is degraded, where
 * most requests are slow and hedging them only adds load without making them
 * faster.
 *
 * The default is 0, meaning no limit.
 *
 * @ingroup storage-options
 */
struct MaxTotalHedgesOption {
  using Type = std::int64_t;
};

/**
 * The largest read, in bytes, that is eligible for hedging.
 *
 * Racing requests each buffer their own copy of the data, so the memory used
 * by a raced read grows with the size of that read. A read larger than this
 * value is served without hedging, reading directly into the application's
 * buffer, which bounds that growth. Note this is the size the application asks
 * for in a single read (e.g. `stream.read(buf, n)`), not the size of the
 * object or of a requested range.
 *
 * This bound applies to every raced read, both the stream open and any
 * stalled read that is raced later, so a stream can hold up to
 * `MaxReadHedgesOption` + 1 buffers of this size at once.
 *
 * @note Ignored by `storage::AsyncClient::Open()`.
 *
 * The default is 64 MiB (64 * 1024 * 1024).
 *
 * @ingroup storage-options
 */
struct MaximumHedgeBufferOption {
  using Type = std::size_t;
};

/**
 * The delay before starting a hedged request.
 *
 * For `storage::Client::ReadObject()`, this is also the mid-stream stall
 * threshold: any eligible read, including the first one after a fast open, that
 * takes longer than this is raced against duplicate requests resuming from the
 * stream's current offset.
 *
 * The default is 500 milliseconds.
 *
 * @ingroup storage-options
 */
struct ReadHedgeDelayOption {
  using Type = std::chrono::milliseconds;
};

/**
 * The maximum number of hedged requests per raced read or stream open.
 *
 * For `storage::Client::ReadObject()`, a read is raced when the stream is
 * opened and again whenever a read stalls mid-stream, so this bounds a single
 * race rather than the whole stream; the total number of hedges a stream may
 * issue is bounded at a small multiple of this value so a uniformly slow stream
 * cannot keep racing indefinitely. For `storage::AsyncClient::Open()`, only the
 * initial stream open is raced; subsequent reads and stream resumes are not
 * hedged.
 *
 * The default is 1. Set to 0 to disable hedging even when
 * `EnableReadHedgingOption` is set.
 *
 * @ingroup storage-options
 */
struct MaxReadHedgesOption {
  using Type = int;
};

/**
 * The maximum number of threads in the thread pool used for primary reads
 * when `EnableReadHedgingOption` is enabled.
 *
 * Set to 0 for automatic sizing (defaults to at least 64 threads or 4x hardware
 * concurrency).
 *
 * @note Ignored by `storage::AsyncClient::Open()`.
 *
 * @ingroup storage-options
 */
struct ReadThreadPoolSizeOption {
  using Type = std::size_t;
};

/**
 * The maximum number of threads in the thread pool used for speculative
 * hedged requests when `EnableReadHedgingOption` is enabled.
 *
 * Set to 0 for automatic sizing (defaults to `MaxConcurrentHedgesOption` if
 * set, or at least 16 threads or 2x hardware concurrency).
 *
 * @note Ignored by `storage::AsyncClient::Open()`.
 *
 * @ingroup storage-options
 */
struct HedgingThreadPoolSizeOption {
  using Type = std::size_t;
};

/**
 * Set the HTTP version used by the client.
 *
 * If this option is not provided, or is set to `default` then the library uses
 * [libcurl's default], typically HTTP/2 with SSL. Possible settings include:
 * - "1.0": use HTTP/1.0, this is not recommended as would require a new
 *   connection for each request.
 * - "1.1": use HTTP/1.1, this may be useful when the overhead of HTTP/2 is
 *   unacceptable. Note that this may require additional connections.
 * - "2TLS": use HTTP/2 with TLS
 * - "2.0": use HTTP/2 with our without TLS.
 *
 * [libcurl's default]: https://curl.se/libcurl/c/CURLOPT_HTTP_VERSION.html
 *
 * @ingroup storage-options
 */
struct HttpVersionOption {
  using Type = std::string;
};

/**
 * Enable/disable OpenTelemetry trace span enrichment with GCS bucket resource
 * metadata.
 *
 * When enabled, the GCS client decorates spans with gcp.resource.destination.id
 * and location attributes by fetching metadata in the background.
 *
 * @ingroup storage-options
 */
struct OTelSpanEnrichmentOption {
  using Type = bool;
};

/**
 * Sets the TCP/TLS connection timeout.
 *
 * If the connection cannot be established within this time, the request is
 * aborted. This is useful as a fail-safe against OS-level TCP locks during
 * severe network routing anomalies.
 *
 * This applies to all requests, not just downloads, and it only bounds
 * establishing the connection: it has no effect once bytes start flowing. Use
 * `TransferStallTimeoutOption` and `DownloadStallTimeoutOption` to bound
 * stalled transfers.
 *
 * @ingroup storage-options
 */
struct HttpConnectTimeoutOption {
  using Type = std::chrono::milliseconds;
};

/**
 * Enable or disable OpenTelemetry client metrics collection for Storage.
 *
 * When enabled, the client collects and exports the standard Storage SDK
 * OpenTelemetry metrics (such as operation counts, request durations,
 * attempts, retries, errors, TTFB, and payload sizes). This option is
 * independent of `EnableGrpcMetricsOption`, which controls gRPC's built-in
 * channel and load-balancing telemetry (gRFC A66 / A78); both options may be
 * used together and share the same underlying `MeterProvider`. The synchronous
 * REST client uses the global OpenTelemetry `MeterProvider`
 * (`opentelemetry::metrics::Provider::GetMeterProvider()`), whereas the gRPC
 * and async clients currently use only the exporter registered for the client's
 * authority (skipping metrics export when the library is built without the
 * Cloud Monitoring metrics exporter, when ineligible, or when no monitoring
 * project is available, without falling back to the global `MeterProvider`).
 *
 * The default is `false`. The `GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS`
 * environment variable overrides this option: set it to `"true"` to enable
 * metrics collection, or to `"false"` to disable it even when this option is
 * set. Only these exact values are recognized, and the comparison is
 * case-sensitive; any other value, for example `"1"` or `"TRUE"`, is treated
 * as if the variable were not set. This lets a deployment turn the feature on
 * or off without rebuilding the application.
 *
 * @ingroup storage-options
 */
struct EnableOTelMetricsOption {
  using Type = bool;
};

/**
 * Enable or disable OpenTelemetry debug client metrics collection for Storage.
 *
 * When enabled, the client collects and exports diagnostic OpenTelemetry
 * metrics. This option is independent of `EnableOTelMetricsOption` and
 * `EnableGrpcMetricsOption`, so debug metrics can be enabled on their own or
 * alongside the standard metrics.
 *
 * Currently, sync REST `Client` uses the process-global OpenTelemetry
 * `MeterProvider` (`opentelemetry::metrics::Provider::GetMeterProvider()`) and
 * emits HTTP network timings (`network.dns.lookup.duration`,
 * `network.tcp.connect.duration`, `network.tls.handshake.duration`; when
 * `HttpVersionOption("3")` is enabled, libcurl's QUIC connect time is reported
 * under `network.tcp.connect.duration`) and HTTP `stall.duration` (note that on
 * REST, `stall.duration` records `kDeadlineExceeded` failures, including
 * credential and connect timeouts, not only transfer stalls). Sync gRPC and
 * `AsyncClient` debug metrics wiring is not enabled yet.
 *
 * The default is `false`. The `GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS`
 * environment variable overrides this option: set it to `"true"` to enable
 * debug metrics collection, or to `"false"` to disable it even when this
 * option is set. Only these exact values are recognized, and the comparison is
 * case-sensitive; any other value, for example `"1"` or `"TRUE"`, is treated
 * as if the variable were not set. This lets a deployment turn the feature on
 * or off without rebuilding the application.
 *
 * @ingroup storage-options
 */
struct EnableOTelDebugMetricsOption {
  using Type = bool;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_experimental

namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
/// This is only intended for testing against staging or development versions
/// of the service. It is not for public use.
using TargetApiVersionOption =
    ::google::cloud::rest_internal::TargetApiVersionOption;

/// This is only intended for testing. It is not for public use.
struct CAPathOption {
  using Type = std::string;
};

}  // namespace internal

/**
 * Supported checksum algorithms.
 *
 * @ingroup storage-options
 */
enum class ChecksumAlgorithm {
  kNone,          ///< Disable checksum validation
  kCrc32c,        ///< Use CRC32C for checksum validation
  kMD5,           ///< Use MD5 for checksum validation
  kCrc32cAndMD5,  ///< Use CRC32C and MD5 for checksum validation
};

/**
 * Configure the checksum algorithm used for uploads.
 *
 * If set, the client computes (if necessary) and validates the checksum of
 * an object during uploads. Set to `ChecksumAlgorithm::kNone` to disable
 * checksum validation.
 *
 * @ingroup storage-options
 */
struct UploadChecksumValidationOption {
  using Type = ChecksumAlgorithm;
};

/**
 * Configure the checksum algorithm used for downloads.
 *
 * If set, the client computes (if necessary) and validates the checksum of
 * an object during downloads. Set to `ChecksumAlgorithm::kNone` to disable
 * checksum validation.
 *
 * @ingroup storage-options
 */
struct DownloadChecksumValidationOption {
  using Type = ChecksumAlgorithm;
};

/**
 * Provide precomputed hashes for uploads and downloads.
 *
 * If set, the client will use these precomputed hashes instead of computing
 * them locally. This is useful when the application has already computed the
 * hash and wants to avoid recomputing it.
 *
 * @ingroup storage-options
 */
struct PrecomputedChecksumsOption {
  using Type = PrecomputedChecksums;
};

/**
 * Configure the REST endpoint for the GCS client library.
 *
 * @ingroup storage-options
 */
struct RestEndpointOption {
  using Type = std::string;
};

/**
 * Configure the IAM endpoint for the GCS client library.
 *
 * For gRPC clients (`MakeGrpcClient()`), an `http://` or `https://` URL is
 * reduced to its authority (typically `host[:port]`), and any other value is
 * used as the gRPC target unchanged; the URL scheme selects neither the port
 * nor the channel credentials. A host under `googleapis.com` connects to
 * `iamcredentials.googleapis.com`.
 *
 * @ingroup storage-options
 */
struct IamEndpointOption {
  using Type = std::string;
};

/**
 * Set the Google Cloud Platform project id.
 *
 * @ingroup storage-options
 */
struct ProjectIdOption {
  using Type = std::string;
};

/**
 * Set the maximum connection pool size.
 *
 * The C++ client library uses this value to limit the growth of the
 * connection pool. Once an operation (a RPC or a download) completes the
 * connection used for that operation is returned to the pool. If the pool is
 * full one or more connections are released. Otherwise, the connection is
 * cached for use in following RPCs or downloads.
 *
 * @note Setting this value to 0 disables connection pooling.
 *
 * @warning The behavior of the connection pool may change in the future, only
 *   the maximum number of handles in use can be controlled by the application.
 *   The information about which handles are released and when is for
 *   informational purposes only.
 *
 * The library does not create connections proactively, setting a high value
 * may result in very few connections if your application does not need them.
 * The library may create more connections than this option configures, for
 * example if your application requests many simultaneous downloads. When the
 * pool is full, the library typically releases older connections first, and
 * tries to reuse newer connections if they are available. The library may
 * release more than one connection when the pool becomes full.
 *
 * @ingroup storage-options
 */
struct ConnectionPoolSizeOption {
  using Type = std::size_t;
};

/**
 * Control the formatted I/O download buffer.
 *
 * When using formatted I/O operations (typically `operator>>(std::istream&...)`
 * this option controls the size of the in-memory buffer kept to satisfy any I/O
 * requests.
 *
 * Applications seeking optimal performance for downloads should avoid
 * formatted I/O, and prefer using `std::istream::read()`. This option has no
 * effect in that case.
 *
 * @ingroup storage-options
 */
struct DownloadBufferSizeOption {
  using Type = std::size_t;
};

/**
 * Control the formatted I/O upload buffer.
 *
 * When using formatted I/O operations (typically `operator<<(std::istream&...)`
 * this option controls the size of the in-memory buffer kept before a chunk is
 * uploaded. Note that GCS only accepts chunks in multiples of 256KiB, so this
 * option is always rounded up to the next such multiple.
 *
 * Applications seeking optimal performance for downloads should avoid
 * formatted I/O, and prefer using `std::istream::write()`. This option has no
 * effect in that case.
 *
 * @ingroup storage-options
 */
struct UploadBufferSizeOption {
  using Type = std::size_t;
};

/**
 * Defines the threshold to switch from simple to resumable uploads for files.
 *
 * When uploading small files the faster approach is to use a simple upload. For
 * very large files this is not feasible, as the whole file may not fit in
 * memory (we are ignoring memory mapped files in this discussion). The library
 * automatically switches to resumable upload for files larger than this
 * threshold.
 *
 * @ingroup storage-options
 */
struct MaximumSimpleUploadSizeOption {
  using Type = std::size_t;
};

/**
 * Disables automatic OpenSSL locking.
 *
 * With older versions of OpenSSL any locking must be provided by locking
 * callbacks in the application or intermediate libraries. The C++ client
 * library automatically provides the locking callbacks. If your application
 * already provides such callbacks, and you prefer to use them, set this option
 * to `false`.
 *
 * @note This option is only useful for applications linking against
 * OpenSSL 1.0.2.
 */
struct EnableCurlSslLockingOption {
  using Type = bool;
};

/**
 * Disables automatic OpenSSL sigpipe handler.
 *
 * With some versions of OpenSSL it might be necessary to setup a SIGPIPE
 * handler. If your application already provides such a handler, set this option
 * to `false` to disable the handler in the GCS C++ client library.
 */
struct EnableCurlSigpipeHandlerOption {
  using Type = bool;
};

/**
 * Control the maximum socket receive buffer.
 *
 * The default is to let the operating system pick a value. Applications that
 * perform multiple downloads in parallel may need to use smaller receive
 * buffers to avoid exhausting the OS resources dedicated to TCP buffers.
 */
struct MaximumCurlSocketRecvSizeOption {
  using Type = std::size_t;
};

/**
 * Control the maximum socket send buffer.
 *
 * The default is to let the operating system pick a value, this is almost
 * always a good choice.
 */
struct MaximumCurlSocketSendSizeOption {
  using Type = std::size_t;
};

/**
 * Sets the transfer stall timeout.
 *
 * If a transfer (upload, download, or request) *stalls*, i.e., no bytes are
 * sent or received for a significant period, it may be better to restart the
 * transfer as this may indicate a network glitch.  For downloads the
 * google::cloud::storage::DownloadStallTimeoutOption takes precedence.
 *
 * For large requests (e.g. downloads in the GiB to TiB range) this is a better
 * configuration parameter than a simple timeout, as the transfers will take
 * minutes or hours to complete. Relying on a timeout value for them would not
 * work, as the timeout would be too large to be useful. For small requests,
 * this is as effective as a timeout parameter, but maybe unfamiliar and thus
 * harder to reason about.
 *
 * For gRPC unary RPCs, where no incremental progress can be observed, this
 * option is applied as a per-attempt deadline instead. It is enabled by
 * default (120 seconds); setting it to `std::chrono::seconds(0)` (or a
 * negative value) disables the deadline for these RPCs.
 *
 * @ingroup storage-options
 */
struct TransferStallTimeoutOption {
  using Type = std::chrono::seconds;
};

/**
 * The minimum accepted bytes/second transfer rate.
 *
 * If the average rate is below this value for the `TransferStallTimeoutOption`
 * then the transfer is aborted.
 *
 * @ingroup storage-options
 */
struct TransferStallMinimumRateOption {
  using Type = std::int32_t;
};

/**
 * Sets the download stall timeout.
 *
 * If a download *stalls*, i.e., no bytes are received for a significant period,
 * it may be better to restart the download as this may indicate a network
 * glitch.
 *
 * For large requests (e.g. downloads in the GiB to TiB range) this is a better
 * configuration parameter than a simple timeout, as the transfers will take
 * minutes or hours to complete. Relying on a timeout value for them would not
 * work, as the timeout would be too large to be useful. For small requests,
 * this is as effective as a timeout parameter, but maybe unfamiliar and thus
 * harder to reason about.
 *
 * @ingroup storage-options
 */
struct DownloadStallTimeoutOption {
  using Type = std::chrono::seconds;
};

/**
 * The minimum accepted bytes/second download rate.
 *
 * If the average rate is below this value for the `DownloadStallTimeoutOption`
 * then the download is aborted.
 *
 * @ingroup storage-options
 */
struct DownloadStallMinimumRateOption {
  using Type = std::int32_t;
};

/**
 * Set the retry policy for a GCS client.
 *
 * @ingroup storage-options
 */
struct RetryPolicyOption {
  using Type = std::shared_ptr<RetryPolicy>;
};

/**
 * Set the backoff policy for a GCS client.
 *
 * @ingroup storage-options
 */
struct BackoffPolicyOption {
  using Type = std::shared_ptr<BackoffPolicy>;
};

/**
 * Set the idempotency policy for a GCS client.
 *
 * @ingroup storage-options
 */
struct IdempotencyPolicyOption {
  using Type = std::shared_ptr<IdempotencyPolicy>;
};

/// The complete list of options accepted by `storage::Client`.
using ClientOptionList = ::google::cloud::OptionList<
    RestEndpointOption, IamEndpointOption, ProjectIdOption, ProjectIdOption,
    ConnectionPoolSizeOption, DownloadBufferSizeOption, UploadBufferSizeOption,
    EnableCurlSslLockingOption, EnableCurlSigpipeHandlerOption,
    MaximumCurlSocketRecvSizeOption, MaximumCurlSocketSendSizeOption,
    TransferStallTimeoutOption, RetryPolicyOption, BackoffPolicyOption,
    IdempotencyPolicyOption, CARootsFilePathOption,
    UploadChecksumValidationOption, DownloadChecksumValidationOption,
    PrecomputedChecksumsOption, storage_experimental::HttpVersionOption,
    storage_experimental::HttpConnectTimeoutOption,
    storage_experimental::EnableReadHedgingOption,
    storage_experimental::ReadHedgeRateLimitOption,
    storage_experimental::MaxConcurrentHedgesOption,
    storage_experimental::MaxTotalHedgesOption,
    storage_experimental::MaximumHedgeBufferOption,
    storage_experimental::ReadHedgeDelayOption,
    storage_experimental::MaxReadHedgesOption,
    storage_experimental::ReadThreadPoolSizeOption,
    storage_experimental::HedgingThreadPoolSizeOption,
    storage_experimental::OTelSpanEnrichmentOption,
    storage_experimental::EnableOTelMetricsOption,
    storage_experimental::EnableOTelDebugMetricsOption>;

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_OPTIONS_H

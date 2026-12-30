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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_OPTIONS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_OPTIONS_H

/**
 * @file
 *
 * This file defines options to be used with instances of
 * `google::cloud::Options`. By convention options are named with an "Option"
 * suffix. As the name would imply, all options are optional, and leaving them
 * unset will result in a reasonable default being chosen.
 *
 * Not all options are meaningful to all functions that accept a
 * `google::cloud::Options` instance. Each function that accepts a
 * `google::cloud::Options` should document which options it expects. This is
 * typically done by indicating lists of options using "OptionList" aliases.
 * For example, a function may indicate that users may set any option in
 * `ClientOptionList`.
 *
 * @note Unrecognized options are allowed and will be ignored. To debug issues
 *     with options set `GOOGLE_CLOUD_CPP_ENABLE_CLOG=yes` in the environment
 *     and unexpected options will be logged.
 *
 * @see `google::cloud::CommonOptionList`
 * @see `google::cloud::GrpcOptionList`
 */

#include "google/cloud/bigtable/idempotent_mutation_policy.h"
#include "google/cloud/bigtable/instance_resource.h"
#include "google/cloud/bigtable/internal/endpoint_options.h"
#include "google/cloud/bigtable/retry_policy.h"
#include "google/cloud/bigtable/version.h"
#include "google/cloud/backoff_policy.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/options.h"
#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace google {
namespace cloud {
namespace bigtable {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * The application profile id.
 *
 * An application profile, or app profile, stores settings that tell your Cloud
 * Bigtable instance how to handle incoming requests from an application. When
 * an applications connects to a Bigtable instance, it can specify an app
 * profile, and Bigtable uses that app profile for requests that the application
 * sends over that connection.
 *
 * This option is always used in conjunction with a `bigtable::Table`. The app
 * profile belongs to the table's instance, with an id given by the value of
 * this option.
 *
 * @see https://cloud.google.com/bigtable/docs/app-profiles for an overview of
 *     app profiles.
 *
 * @see https://cloud.google.com/bigtable/docs/replication-overview#app-profiles
 *     for how app profiles are used to achieve replication.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct AppProfileIdOption {
  using Type = std::string;
};

/**
 * Read rows in reverse order.
 *
 * The rows will be streamed in reverse lexicographic order of the keys. This is
 * particularly useful to get the last N records before a key.
 *
 * This option does not affect the contents of the rows, just the order that
 * the rows are returned.
 *
 * @note When using this option, the order of row keys in a `bigtable::RowRange`
 * does not change. The row keys still must be supplied in lexicographic order.
 *
 * @snippet read_snippets.cc reverse scan
 *
 * @see https://cloud.google.com/bigtable/docs/reads#reverse-scan
 *
 * @ingroup google-cloud-bigtable-options
 */
struct ReverseScanOption {
  using Type = bool;
};

/**
 * Minimum time in ms to refresh connections.
 *
 * The server will not disconnect idle connections before this time.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct MinConnectionRefreshOption {
  using Type = std::chrono::milliseconds;
};

/**
 * Maximum time in ms to refresh connections.
 *
 * The server will disconnect idle connections before this time. The
 * connections will not be automatically refreshed in the background if this
 * value is set to `0` (or negative), even if `MinConnectionRefreshOption` is
 * positive.
 *
 * @note If this value is positive and less than the value of
 * `MinConnectionRefreshOption`, it will be set to the value of
 * `MinConnectionRefreshOption`.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct MaxConnectionRefreshOption {
  using Type = std::chrono::milliseconds;
};

namespace experimental {

/**
 * If set, the client will throttle mutations in batch write jobs.
 *
 * This option is for batch write jobs where the goal is to avoid cluster
 * overload and prevent job failure more than it is to minimize latency or
 * maximize throughput.
 *
 * With this option set, the server rate-limits traffic to avoid overloading
 * your Bigtable cluster, while ensuring the cluster is under enough load to
 * trigger Bigtable [autoscaling] (if enabled).
 *
 * The [app profile] associated with these requests must be configured for
 * [single-cluster routing]. See #google::cloud::bigtable::AppProfileIdOption.
 *
 * @note This option must be supplied to `MakeDataConnection()` in order to take
 * effect.
 *
 * @see https://cloud.google.com/bigtable/docs/writes#flow-control
 *
 * [autoscaling]: https://cloud.google.com/bigtable/docs/autoscaling
 * [app profile]: https://cloud.google.com/bigtable/docs/app-profiles
 * [single-cluster routing]:
 * https://cloud.google.com/bigtable/docs/routing#single-cluster
 */
struct BulkApplyThrottlingOption {
  using Type = bool;
};

/**
 * Option to configure the retry policy used in `bigtable::Client::ExecuteQuery`
 * to automatically refresh expired or invalid query plans encountered during
 * execution.
 */
struct ExecuteQueryPlanRefreshRetryPolicyOption {
  using Type = std::shared_ptr<DataRetryPolicy>;
};

/**
 * Option to configure the retry policy used for query plan refresh attempts.
 */
struct QueryPlanRefreshFunctionRetryPolicyOption {
  using Type = std::shared_ptr<DataRetryPolicy>;
};

/**
 * If `MakeDataConnection(std::vector<InstanceResource>, Options)` is called,
 * then all connections will be managed by a Dynamic Channel Pool. The
 * `DynamicChannelPoolSizingPolicy` can be provided via the
 * `experimental::DynamicChannelPoolSizingPolicyOption` and configures the
 * behavior of the `DynamicChannelPool`.
 */
struct DynamicChannelPoolSizingPolicy {
  // Removing unused channels is not as performance critical as adding channels
  // to handle a surge in RPC calls. Thus, there are separate cooldown settings
  // for each.
  std::chrono::milliseconds pool_size_decrease_cooldown_interval =
      std::chrono::seconds(120);

  // If the average number of outstanding RPCs is below this threshold,
  // the pool size will be decreased.
  int minimum_average_outstanding_rpcs_per_channel = 1;
  // If the average number of outstanding RPCs is above this threshold,
  // the pool size will be increased.
  int maximum_average_outstanding_rpcs_per_channel = 25;

  // When channels are removed from the pool, we have to wait until all
  // outstanding RPCs on that channel are completed before destroying it.
  std::chrono::milliseconds remove_channel_polling_interval =
      std::chrono::seconds(30);

  // Limits how large the pool can grow. Default is twice the minimum_pool_size.
  std::size_t maximum_channel_pool_size = 0;

  // This is set to the value of GrpcNumChannelsOption.
  std::size_t minimum_channel_pool_size = 0;
};

struct DynamicChannelPoolSizingPolicyOption {
  using Type = DynamicChannelPoolSizingPolicy;
};

enum class DirectPathMode {
  kDisabled,  // Default.
  kEnabled,
};

/**
 * Option to control whether DirectPath should be used for Bigtable
 * connections.
 *
 * By default, DirectPath is disabled.
 */
struct DirectPathModeOption {
  using Type = DirectPathMode;
};

enum class DirectPathMetricsMode {
  kEnabled,  // Default.
  kDisabled,
};

/**
 * Option to control whether DirectPath should emit OpenTelemetry metrics.
 *
 * By default, DirectPath OpenTelemetry metrics are enabled.
 */
struct DirectPathMetricsModeOption {
  using Type = DirectPathMetricsMode;
};

/**
 * Option to configure the timeout for DirectPath startup compatibility probing.
 *
 * Defaults to 10 seconds.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct DirectPathProbeTimeoutOption {
  using Type = std::chrono::milliseconds;
};

/**
 * Option to configure the overall timeout for DirectPath environmental
 * diagnostics.
 *
 * Defaults to 60 seconds.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct DirectPathDiagnosticsTimeoutOption {
  using Type = std::chrono::milliseconds;
};

/**
 * Option to configure the initialization behavior for DirectPath.
 *
 * - kBlocking - Channel Pool initialization begins only after
 *   DirectPath or CloudPath is determined.
 * - kAsynchronousSpeculative - Both DirectPath and CloudPath channel pools
 *   are initialized on background threads while the probe runs. The unused
 *   channel pool is discarded.
 *
 * @ingroup google-cloud-bigtable-options
 */
enum class DirectPathInitializationMode {
  kBlocking,  // Default.
  kAsynchronousSpeculative,
};

/**
 * Option to configure the initialization behavior for DirectPath.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct DirectPathInitializationModeOption {
  using Type = DirectPathInitializationMode;
};

/**
 * Option to control whether `DataConnection` polls `GetClientConfiguration`
 * in the background per `(instance, app_profile_id)` pair.
 *
 * Enabled by default unless connecting to the Cloud Bigtable emulator.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct EnableClientConfigurationPollingOption {
  using Type = bool;
};

/**
 * Option to enable the Cloud Bigtable Sessions bidirectional streaming
 * transport for eligible data-plane operations (`ReadRow`, `AsyncReadRow`,
 * `Apply`, and `AsyncApply`).
 *
 * By default, Sessions are disabled unless enabled via this option or an
 * environment variable. Precedence is:
 * 1. `GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS`
 * 2. `CBT_ENABLE_SESSIONS`
 * 3. `EnableSessionsOption`
 *
 * Environment variables use exact case-sensitive matching for `"true"`, `"1"`,
 * `"false"`, and `"0"`. Setting either variable to `"false"` or `"0"` overrides
 * an explicit `EnableSessionsOption(true)`. Empty values are ignored; non-empty
 * unrecognized values log a warning and fall through to the next source.
 *
 * When Sessions are enabled and none of `GrpcBackgroundThreadPoolSizeOption`,
 * `GrpcCompletionQueueOption`, or `GrpcBackgroundThreadsFactoryOption` is set,
 * `GrpcBackgroundThreadPoolSizeOption` defaults to
 * `std::clamp(std::thread::hardware_concurrency() / 3, 4, 8)`.
 *
 * Unlike DirectPath, Sessions remain enabled when explicitly opted in even if
 * `BIGTABLE_EMULATOR_HOST` is set, allowing end-to-end testing against local
 * gRPC servers or emulators.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct EnableSessionsOption {
  using Type = bool;
};

}  // namespace experimental

/// The complete list of options accepted by `bigtable::*Client`
using ClientOptionList =
    OptionList<::google::cloud::bigtable_internal::DataEndpointOption,
               ::google::cloud::bigtable_internal::AdminEndpointOption,
               ::google::cloud::bigtable_internal::InstanceAdminEndpointOption,
               MinConnectionRefreshOption, MaxConnectionRefreshOption>;

/**
 * Option to configure the retry policy used by `Table`.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct DataRetryPolicyOption {
  using Type = std::shared_ptr<DataRetryPolicy>;
};

/**
 * Option to configure the backoff policy used by `Table`.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct DataBackoffPolicyOption {
  using Type = std::shared_ptr<BackoffPolicy>;
};

/**
 * Option to set the per RPC attempt deadline.
 *
 * @note If used in conjunction with a LimitedTimeRetryPolicy the last RPC
 *     attempt could cause the maximum duration of the RetryPolicy to be
 *     extended up to the RPC attempt deadline duration.
 *
 * @note If both DeadlineOption and GrpcSetupOption are set, DeadlineOption will
 *     be applied after GrpcSetupOption, overwriting any changes GrpcSetupOption
 *     made to grpc::ClientContext::deadline.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct DeadlineOption {
  using Type = std::chrono::milliseconds;
};

/**
 * Option to configure the idempotency policy used by `Table`.
 *
 * @ingroup google-cloud-bigtable-options
 */
struct IdempotentMutationPolicyOption {
  using Type = std::shared_ptr<bigtable::IdempotentMutationPolicy>;
};

/**
 * Enable [client-side metrics]
 *
 * When this option is enabled (the default), the client will export telemetry
 * to [Google Cloud Monitoring]. This information can help identify performance
 * bottlenecks, and is generally useful for monitoring and troubleshooting
 * applications.
 *
 * Sending this data does not incur any billing charges, and requires minimal
 * CPU (a single RPC every few minutes) or memory (a few KiB to batch the
 * telemetry).
 *
 * The exporter connects to Cloud Monitoring using the client's credentials, CA
 * certificates file, and proxy configuration. Telemetry is exported only when
 * the client's endpoint host belongs to the client's universe domain, the
 * client does not use `google::cloud::MakeInsecureCredentials()`,
 * `google::cloud::MakeApiKeyCredentials()`, or
 * `google::cloud::MakeGDCHServiceAccountCredentials()`, and any credentials
 * file's universe domain matches the client's universe domain. A credentials
 * file without a `universe_domain` field defaults to `googleapis.com`; export
 * is disabled if the file's universe domain cannot be determined. Credential
 * types without a file (such as access tokens, metadata-server credentials, or
 * `google::cloud::GrpcCredentialOption`) skip the universe-domain check.
 * Setting `EnableMetricsOption` to `true` does not override these requirements.
 *
 * [client-side metrics]:
 * https://cloud.google.com/bigtable/docs/client-side-metrics
 * [Google Cloud Monitoring]: https://cloud.google.com/monitoring/docs
 */
struct EnableMetricsOption {
  using Type = bool;
};

/**
 * Metrics export period.
 *
 * When `EnableMetricsOption` is enabled, this option controls the frequency at
 * which metrics are exported to [Google Cloud Monitoring]. The default is 60
 * seconds. Values below 5 seconds are ignored.
 *
 * [Google Cloud Monitoring]: https://cloud.google.com/monitoring/docs
 */
struct MetricsPeriodOption {
  using Type = std::chrono::seconds;
};

using DataPolicyOptionList =
    OptionList<DataRetryPolicyOption, DataBackoffPolicyOption, DeadlineOption,
               IdempotentMutationPolicyOption, EnableMetricsOption,
               MetricsPeriodOption,
               experimental::DynamicChannelPoolSizingPolicyOption,
               experimental::DirectPathInitializationModeOption,
               experimental::EnableClientConfigurationPollingOption,
               experimental::EnableSessionsOption>;

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable

namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Bigtable specific MergeOptions that has special handling for merging
/// `GrpcSetupOption` and `DeadlineOption`.
Options MergeOptions(Options preferred, Options alternatives);

/// For testing only.
Options MergeOptions(
    Options preferred, Options alternatives,
    std::function<std::chrono::system_clock::time_point()> now_fn);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_OPTIONS_H

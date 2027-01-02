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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_OPTIONS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_OPTIONS_H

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
 * `SpannerPolicyOptionList`.
 *
 * @note Unrecognized options are allowed and will be ignored. To debug issues
 *     with options set `GOOGLE_CLOUD_CPP_ENABLE_CLOG=yes` in the environment
 *     and unexpected options will be logged.
 *
 * @see `google::cloud::CommonOptionList`
 * @see `google::cloud::GrpcOptionList`
 */

#include "google/cloud/spanner/backoff_policy.h"
#include "google/cloud/spanner/directed_read_replicas.h"
#include "google/cloud/spanner/internal/session.h"
#include "google/cloud/spanner/lock_hint.h"
#include "google/cloud/spanner/order_by.h"
#include "google/cloud/spanner/polling_policy.h"
#include "google/cloud/spanner/request_priority.h"
#include "google/cloud/spanner/retry_policy.h"
#include "google/cloud/spanner/transaction.h"
#include "google/cloud/spanner/version.h"
#include "google/cloud/options.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace google {
namespace cloud {
namespace spanner {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Option for `google::cloud::Options` to use Multiplexed sessions in lieu of
 * pooled sessions.
 *
 * When Multiplexed sessions are enabled, ALL operations: read-only,
 * partitioned, and read-write will use Multiplexed sessions. Selectively
 * enabling Multiplexed sessions for some subset of operations is not supported.
 *
 * @note None of the GOOGLE_CLOUD_SPANNER_MULTIPLEXED_SESSIONS* environment
 * variables are supported.
 *
 * @see https://cloud.google.com/spanner/docs/sessions#multiplexed_sessions for
 * more information.
 *
 * @ingroup google-cloud-spanner-options
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED("Multiplex Sessions are always enabled")
    EnableMultiplexedSessionOption {
  using Type = std::monostate;
};

/**
 * Option for `google::cloud::Options` to set a `spanner::RetryPolicy`.
 *
 * @ingroup google-cloud-spanner-options
 */
struct SpannerRetryPolicyOption {
  using Type = std::shared_ptr<spanner::RetryPolicy>;
};

/**
 * Option for `google::cloud::Options` to set a `spanner::BackoffPolicy`.
 *
 * @ingroup google-cloud-spanner-options
 */
struct SpannerBackoffPolicyOption {
  using Type = std::shared_ptr<spanner::BackoffPolicy>;
};

/**
 * Option for `google::cloud::Options` to set a `spanner::PollingPolicy`.
 *
 * @ingroup google-cloud-spanner-options
 */
struct SpannerPollingPolicyOption {
  using Type = std::shared_ptr<spanner::PollingPolicy>;
};

namespace experimental {

/**
 * Controls whether Spanner API Frontend (AFE) server-timing headers and
 * AFE built-in metrics are enabled on outgoing RPCs.
 *
 * @ingroup google-cloud-spanner-options
 */
enum class AfeServerTiming {
  /// Send `x-goog-spanner-enable-afe-server-timing: true` and record AFE
  /// latency and connectivity error metrics.
  kEnabled,
  /// Do not send the AFE server-timing header or record AFE metrics.
  kDisabled,
};

/**
 * Configuration settings for Cloud Spanner built-in client-side metrics.
 *
 * Unset (`std::nullopt`) fields fall back to their defaults (and corresponding
 * environment variables) when constructing a `spanner::Connection`.
 *
 * @ingroup google-cloud-spanner-options
 */
struct MetricsConfiguration {
  /// Periodic export interval to Cloud Monitoring. Defaults to 60 seconds;
  /// values below 5 seconds are reset to 60 seconds. Cloud Monitoring
  /// throttles or rejects production intervals shorter than 60 seconds, so
  /// shorter intervals are intended for testing.
  std::optional<std::chrono::seconds> export_period;

  /// Controls AFE server-timing header injection and AFE metrics collection.
  /// Defaults to `AfeServerTiming::kEnabled` unless
  /// `SPANNER_DISABLE_AFE_SERVER_TIMING` is `"true"` (case-insensitive).
  std::optional<AfeServerTiming> afe_server_timing;

  /// Optional Cloud Monitoring endpoint override. Defaults to
  /// `SPANNER_MONITORING_HOST` if set, otherwise the default Monitoring
  /// endpoint for the client's universe domain.
  std::optional<std::string> monitoring_endpoint;

  /// Sets `export_period` to @p v.
  MetricsConfiguration& set_export_period(std::chrono::seconds v) & {
    export_period = v;
    return *this;
  }
  /// Sets `export_period` to @p v.
  MetricsConfiguration&& set_export_period(std::chrono::seconds v) && {
    return std::move(set_export_period(v));
  }

  /// Sets `afe_server_timing` to @p v.
  MetricsConfiguration& set_afe_server_timing(AfeServerTiming v) & {
    afe_server_timing = v;
    return *this;
  }
  /// Sets `afe_server_timing` to @p v.
  MetricsConfiguration&& set_afe_server_timing(AfeServerTiming v) && {
    return std::move(set_afe_server_timing(v));
  }

  /// Sets `monitoring_endpoint` to @p v.
  MetricsConfiguration& set_monitoring_endpoint(std::string v) & {
    monitoring_endpoint = std::move(v);
    return *this;
  }
  /// Sets `monitoring_endpoint` to @p v.
  MetricsConfiguration&& set_monitoring_endpoint(std::string v) && {
    return std::move(set_monitoring_endpoint(std::move(v)));
  }

  friend bool operator==(MetricsConfiguration const& a,
                         MetricsConfiguration const& b) {
    return a.export_period == b.export_period &&
           a.afe_server_timing == b.afe_server_timing &&
           a.monitoring_endpoint == b.monitoring_endpoint;
  }
  friend bool operator!=(MetricsConfiguration const& a,
                         MetricsConfiguration const& b) {
    return !(a == b);
  }
};

/**
 * Enable built-in client-side metrics export to Google Cloud Monitoring.
 *
 * Defaults to `true` unless `SPANNER_EMULATOR_HOST` is set (which always
 * disables export) or `SPANNER_DISABLE_BUILTIN_METRICS` is `"true"`
 * (case-insensitive).
 *
 * @ingroup google-cloud-spanner-options
 */
struct EnableMetricsOption {
  using Type = bool;
};

/**
 * Configure built-in client-side metrics settings for `spanner::Connection`.
 *
 * @ingroup google-cloud-spanner-options
 */
struct MetricsConfigurationOption {
  using Type = MetricsConfiguration;
};

}  // namespace experimental

/**
 * List of all "policy" options.
 */
using SpannerPolicyOptionList =
    OptionList<SpannerRetryPolicyOption, SpannerBackoffPolicyOption,
               SpannerPollingPolicyOption, experimental::EnableMetricsOption,
               experimental::MetricsConfigurationOption>;

/**
 * Control "route to leader region" headers.
 *
 * Unless this option is present and `false` the client library will send
 * headers that route the request to the leader region.
 *
 * @see https://cloud.google.com/spanner/docs/instance-configurations
 * for more information on multi-regional spanner instances and the role of
 * leader regions.
 *
 * @ingroup google-cloud-spanner-options
 */
struct RouteToLeaderOption {
  using Type = bool;
};

/**
 * Option for `google::cloud::Options` to set the database role used for
 * session creation.
 *
 * @note When used in combination with Multiplexed sessions, the database role
 * applies to all operations performed using that spanner::Connection. To
 * perform operations with a different database role, using Multiplexed
 * sessions, a separate spanner::Connection is required.
 *
 * @ingroup google-cloud-spanner-options
 */
struct SessionCreatorRoleOption {
  using Type = std::string;
};

/**
 * Option for `google::cloud::Options` to set the minimum number of sessions to
 * keep in the pool.
 *
 * Values <= 0 are treated as 0.
 * This value will effectively be reduced if it exceeds the overall limit on
 * the number of sessions (`max_sessions_per_channel` * number of channels).
 *
 * @ingroup google-cloud-spanner-options
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED("Option not used with Multiplex Sessions")
    SessionPoolMinSessionsOption {
  using Type = int;
};

/**
 * Option for `google::cloud::Options` to set the maximum number of sessions to
 * create on each channel.
 *
 * Values <= 1 are treated as 1.
 *
 * @ingroup google-cloud-spanner-options
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED("Option not used with Multiplex Sessions")
    SessionPoolMaxSessionsPerChannelOption {
  using Type = int;
};

/**
 * Option for `google::cloud::Options` to set the maximum number of sessions to
 * keep in the pool in an idle state.
 *
 * Values <= 0 are treated as 0.
 *
 * @ingroup google-cloud-spanner-options
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED("Option not used with Multiplex Sessions")
    SessionPoolMaxIdleSessionsOption {
  using Type = int;
};

/// Action to take when the session pool is exhausted.
enum class GOOGLE_CLOUD_CPP_DEPRECATED(
    "Option not used with Multiplex Sessions") ActionOnExhaustion {
  /// Wait until a session is returned to the pool.
  kBlock,
  /// Fail the operation immediately.
  kFail,
};

/**
 * Option for `google::cloud::Options` to set the action to take when
 * attempting to allocate a session when the pool is exhausted.
 *
 * @ingroup google-cloud-spanner-options
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED("Option not used with Multiplex Sessions")
    SessionPoolActionOnExhaustionOption {
  using Type = spanner::ActionOnExhaustion;
};

/**
 * Option for `google::cloud::Options` to set the order in which the rows are
 * returned from a read request.
 *
 * @ingroup google-cloud-spanner-options
 */
struct OrderByOption {
  using Type = spanner::OrderBy;
};

/**
 * Option for `google::cloud::Options` to set the lock hint mechanism for reads
 * done within a transaction.
 *
 * @ingroup google-cloud-spanner-options
 */
struct LockHintOption {
  using Type = spanner::LockHint;
};

/**
 * Option for `google::cloud::Options` to set the interval at which we refresh
 * sessions so they don't get collected by the backend GC.
 *
 * The GC collects objects older than 60 minutes, so any duration
 * below that (less some slack to allow the calls to be made to refresh the
 * sessions) should suffice.
 *
 * @ingroup google-cloud-spanner-options
 */
struct GOOGLE_CLOUD_CPP_DEPRECATED("Option not used with Multiplex Sessions")
    SessionPoolKeepAliveIntervalOption {
  using Type = std::chrono::seconds;
};

/**
 * Option for `google::cloud::Options` to set the labels used when creating
 * sessions within the pool.
 *
 *  * Label keys must match `[a-z]([-a-z0-9]{0,61}[a-z0-9])?`.
 *  * Label values must match `([a-z]([-a-z0-9]{0,61}[a-z0-9])?)?`.
 *  * The maximum number of labels is 64.
 *
 * @ingroup google-cloud-spanner-options
 */
struct SessionPoolLabelsOption {
  using Type = std::map<std::string, std::string>;
};

/**
 * List of all SessionPool options. Pass to `spanner::MakeConnection()`.
 */
using SessionPoolOptionList =
    OptionList<RouteToLeaderOption, SessionCreatorRoleOption,
               SessionPoolLabelsOption>;

/**
 * Option for `google::cloud::Options` to set the optimizer version used in an
 * SQL query.
 *
 * @ingroup google-cloud-spanner-options
 */
struct QueryOptimizerVersionOption {
  using Type = std::string;
};

/**
 * Option for `google::cloud::Options` to set the optimizer statistics package
 * used in an SQL query.
 *
 * @ingroup google-cloud-spanner-options
 */
struct QueryOptimizerStatisticsPackageOption {
  using Type = std::string;
};

/**
 * Option for `google::cloud::Options` to set a `spanner::RequestPriority`.
 *
 * @ingroup google-cloud-spanner-options
 */
struct RequestPriorityOption {
  using Type = spanner::RequestPriority;
};

/**
 * Option for `google::cloud::Options` to set a per-request tag.
 *
 * @ingroup google-cloud-spanner-options
 */
struct RequestTagOption {
  using Type = std::string;
};

/**
 * Option for `google::cloud::Options` to set the name of an index on a
 * database table. This index is used instead of the table primary key when
 * interpreting the `KeySet` and sorting result rows.
 *
 * @ingroup google-cloud-spanner-options
 */
struct ReadIndexNameOption {
  using Type = std::string;
};

/**
 * Option for `google::cloud::Options` to set a limit on the number of rows
 * to yield from `Client::Read()`. There is no limit when the option is unset,
 * or when it is set to 0.
 *
 * @ingroup google-cloud-spanner-options
 */
struct ReadRowLimitOption {
  using Type = std::int64_t;
};

/**
 * Option for `google::cloud::Options` to set a limit on how much data will
 * be buffered to guarantee resumability of a streaming read or SQL query.
 * If the limit is exceeded, and the stream is subsequently interrupted before
 * a new resumption point can be established, the read/query will fail.
 *
 * @ingroup google-cloud-spanner-options
 */
struct StreamingResumabilityBufferSizeOption {
  using Type = std::size_t;
};

/**
 * Option for `google::cloud::Options` to set the desired partition size to
 * be generated by `Client::PartitionRead()` or `PartitionQuery()`.
 *
 * The default for this option is currently 1 GiB. This is only a hint. The
 * actual size of each partition may be smaller or larger than this request.
 *
 * @ingroup google-cloud-spanner-options
 */
struct PartitionSizeOption {
  using Type = std::int64_t;
};

/**
 * Option for `google::cloud::Options` to set the desired maximum number of
 * partitions to return from `Client::PartitionRead()` or `PartitionQuery()`.
 *
 * For example, this may be set to the number of workers available. The
 * default for this option is currently 10,000. The maximum value is
 * currently 200,000. This is only a hint. The actual number of partitions
 * returned may be smaller or larger than this request.
 *
 * @ingroup google-cloud-spanner-options
 */
struct PartitionsMaximumOption {
  using Type = std::int64_t;
};

/**
 * Option for `google::cloud::Options` to use "data boost" in the
 * partitions returned from `Client::PartitionRead()` or `PartitionQuery()`.
 *
 * If true, the requests from the subsequent partitioned `Client::Read()`
 * and `Client::ExecuteQuery()` calls will be executed using the independent
 * compute resources of Cloud Spanner Data Boost.
 *
 * @ingroup google-cloud-spanner-options
 */
struct PartitionDataBoostOption {
  using Type = bool;
};

/**
 * Option for `google::cloud::Options` to indicate which replicas or regions
 * should be used for reads/queries in read-only or single-use transactions.
 * Use of DirectedReadOptions within a read-write transaction will result in
 * a `kInvalidArgument` error.
 *
 * The `IncludeReplicas` variant lists the replicas to try (in order) to
 * process the request, and what to do if the list is exhausted without
 * finding a healthy replica.
 *
 * Alternately, the `ExcludeReplicas` variant lists replicas that should
 * be excluded from serving the request.
 */
struct DirectedReadOption {
  using Type = std::variant<std::monostate, IncludeReplicas, ExcludeReplicas>;
};

/**
 * Option for `google::cloud::Options` to set a per-transaction tag.
 *
 * @ingroup google-cloud-spanner-options
 */
struct TransactionTagOption {
  using Type = std::string;
};

/**
 * Option for `google::cloud::Options` to control when transaction mutations
 * will not be recorded in change streams that track columns modified by the
 * transaction.
 *
 * The mutations will NOT be recorded when this option is true AND the change
 * stream has the `allow_txn_exclusion` DDL option set.
 *
 * May only be specified for read-write transactions, ExecutePartitionedDml(),
 * and the mutation-groups overload of CommitAtLeastOnce().
 *
 * @ingroup google-cloud-spanner-options
 */
struct ExcludeTransactionFromChangeStreamsOption {
  using Type = bool;
};

/**
 * Option for `google::cloud::Options` to set the transaction isolation level.
 *
 * @ingroup google-cloud-spanner-options
 */
struct TransactionIsolationLevelOption {
  using Type = spanner::Transaction::IsolationLevel;
};

/**
 * Option for `google::cloud::Options` to set the transaction read lock mode.
 *
 * @ingroup google-cloud-spanner-options
 */
struct TransactionReadLockModeOption {
  using Type = spanner::Transaction::ReadLockMode;
};

/**
 * Option for `google::cloud::Options` to return additional statistics
 * about the committed transaction in a `spanner::CommitResult`.
 *
 * @ingroup google-cloud-spanner-options
 */
struct CommitReturnStatsOption {
  using Type = bool;
};

/**
 * Option for `google::cloud::Options` to set the amount of latency this request
 * is willing to incur in order to improve throughput. If this field is not set,
 * Spanner assumes requests are relatively latency sensitive and automatically
 * determines an appropriate delay time. Value must be between 0ms and 500ms.
 *
 * @ingroup google-cloud-spanner-options
 */
struct MaxCommitDelayOption {
  using Type = std::chrono::milliseconds;
};

/**
 * List of Request options for `client::ExecuteBatchDml()`.
 */
using RequestOptionList = OptionList<RequestPriorityOption, RequestTagOption>;

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_SPANNER_OPTIONS_H

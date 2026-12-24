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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_DEFAULTS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_DEFAULTS_H

#include "google/cloud/bigtable/options.h"
#include "google/cloud/bigtable/version.h"
#include "google/cloud/options.h"
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "google/cloud/opentelemetry/internal/metrics_exporter_options.h"
#endif
#include <chrono>
#include <string>

namespace google {
namespace cloud {
namespace bigtable {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

int DefaultConnectionPoolSize();

std::string DefaultDirectPathDataEndpoint(Options const& opts);

std::string DefaultDirectPathAuthority(Options const& opts);

constexpr experimental::DirectPathMode DefaultDirectPathMode() {
  return experimental::DirectPathMode::kDisabled;
}

constexpr experimental::DirectPathMetricsMode DefaultDirectPathMetricsMode() {
  return experimental::DirectPathMetricsMode::kEnabled;
}

constexpr std::chrono::milliseconds DefaultDirectPathProbeTimeout() {
  return std::chrono::seconds(10);
}

constexpr std::chrono::milliseconds DefaultDirectPathDiagnosticsTimeout() {
  return std::chrono::seconds(60);
}

constexpr experimental::DirectPathInitializationMode
DefaultDirectPathInitializationMode() {
  return experimental::DirectPathInitializationMode::kBlocking;
}

/**
 * Returns true if Direct Path is permitted by the environment and @p options.
 *
 * Direct Path is only supported in the Google Default Universe
 * (`"googleapis.com"`). Returns false when `UniverseDomainOption` or
 * `GOOGLE_CLOUD_UNIVERSE_DOMAIN` specifies a non-default universe domain, when
 * `BIGTABLE_EMULATOR_HOST` is set, or when a custom `EndpointOption` or
 * `DataEndpointOption` is configured.
 */
bool IsDirectPathAllowed(Options const& options);

/**
 * Returns true if Direct Path is enabled for Bigtable.
 *
 * Returns false whenever `IsDirectPathAllowed(options)` is false.
 */
bool IsDirectPath(Options const& options);

/**
 * Returns a copy of @p opts configured for DirectPath data connections,
 * respecting `UniverseDomainOption`, `GOOGLE_CLOUD_UNIVERSE_DOMAIN`, and any
 * explicit `AuthorityOption`.
 */
Options MakeDirectPathOptions(Options opts);

/**
 * Returns a copy of @p opts configured for CloudPath data connections,
 * respecting `UniverseDomainOption`, `GOOGLE_CLOUD_UNIVERSE_DOMAIN`,
 * `BIGTABLE_EMULATOR_HOST`, and any explicit non-DirectPath `EndpointOption`,
 * `DataEndpointOption`, or `AuthorityOption`.
 */
Options MakeCloudPathOptions(Options opts);

/**
 * Returns true if Sessions transport is enabled for Bigtable.
 *
 * Precedence is `GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS` >
 * `CBT_ENABLE_SESSIONS` > `experimental::EnableSessionsOption`. Environment
 * variables use exact case-sensitive matching for `"true"`, `"1"`, `"false"`,
 * and `"0"`, so setting either variable to `"false"` or `"0"` overrides an
 * explicit `EnableSessionsOption(true)`. Empty values are ignored; non-empty
 * unrecognized values log a warning and fall through to the next source.
 *
 * When enabled in `DefaultDataOptions`, `GrpcBackgroundThreadPoolSizeOption`
 * defaults to `clamp(hardware_concurrency / 3, 4, 8)` if none of
 * `GrpcBackgroundThreadPoolSizeOption`, `GrpcCompletionQueueOption`, or
 * `GrpcBackgroundThreadsFactoryOption` is set. Sessions are not disabled by
 * `BIGTABLE_EMULATOR_HOST` when explicitly opted in.
 */
bool IsSessionsEnabled(Options const& options);

/**
 * Returns an `Options` with the appropriate defaults for Bigtable.
 *
 * Environment variables and the optional @p opts argument may be consulted to
 * determine the correct `Options` to set. It's up to the implementation as to
 * what overrides what. For example, it may be that a user-provided value for
 * `DataEndpointOption` via @p opts takes precedence, OR it may be that an
 * environment variable overrides that, and these rules may differ for each
 * setting.
 *
 * Option values that this implementation doesn't know about will be passed
 * along unmodified.
 */
Options DefaultOptions(Options opts = {});

Options DefaultDataOptions(Options opts);

Options DefaultInstanceAdminOptions(Options opts);

Options DefaultTableAdminOptions(Options opts);

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
/// How Cloud Monitoring metrics export should be configured for a Bigtable
/// client.
using ::google::cloud::otel_internal::MetricsExportMode;

/**
 * Determines the `MetricsExportMode` for the resolved Bigtable @p options.
 *
 * Delegates endpoint-vs-universe and credential validation to
 * `otel_internal::DetectMetricsExportMode()`.
 */
MetricsExportMode DetectMetricsExportMode(Options const& options);

Options MetricsExporterConnectionOptions(Options const& options);
#endif

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_DEFAULTS_H

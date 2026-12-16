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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_METRICS_EXPORTER_OPTIONS_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_METRICS_EXPORTER_OPTIONS_H

#include "google/cloud/options.h"
#include "google/cloud/version.h"

namespace google {
namespace cloud {
namespace otel_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// How Cloud Monitoring metrics export should be configured for a client.
enum class MetricsExportMode {
  /// Skip metrics export.
  kDisabled,
  /// Export metrics without host-detected monitored resource attributes.
  kWithoutHostResource,
  /// Export metrics using host-detected monitored resource attributes.
  kWithHostResource,
};

/**
 * Determines the `MetricsExportMode` for the resolved client @p options.
 *
 * Cloud Monitoring export targets the Monitoring service in the client's
 * universe domain using the client's credentials, so export is enabled only
 * when @p options are compatible with that target:
 *
 * - The effective universe domain (`GOOGLE_CLOUD_UNIVERSE_DOMAIN` if set and
 *   non-empty, else `UniverseDomainOption`, else `"googleapis.com"`) must be
 *   non-empty.
 * - The client's `EndpointOption` must be a `google-c2p` target or
 *   `host[:port]` whose host is a dot-delimited subdomain of the effective
 *   universe domain.
 * - The client must not use `MakeInsecureCredentials()`,
 *   `MakeApiKeyCredentials()`, `MakeGDCHServiceAccountCredentials()`, or error
 *   credentials.
 * - If the credentials specify a universe domain (e.g. service account,
 *   external account, authorized user, ADC file, access token, impersonated
 *   base credentials, or a credential-level `UniverseDomainOption`), it must
 *   match the effective universe domain; if it cannot be determined or is
 *   inconsistent, export is disabled.
 *
 * Returns `kWithHostResource` when the client uses metadata-server credentials,
 * and `kWithoutHostResource` for other supported credentials. Logs the reason
 * at `INFO` when returning `kDisabled`.
 */
MetricsExportMode DetectMetricsExportMode(Options const& options);

/**
 * Returns allowlisted Cloud Monitoring exporter connection options derived
 * from resolved client @p options.
 *
 * Propagates only the client's credentials, CA certificates file, proxy, and
 * universe domain options. Preserves `private.<ud>` and `restricted.<ud>` VIP
 * endpoints for the effective universe domain (normalizing `google-c2p`
 * prefixes, ports, and case), and leaves `EndpointOption` and `AuthorityOption`
 * unset otherwise so `MakeMetricServiceConnection()` targets `monitoring.<ud>`.
 *
 * @param options the client's resolved options.
 */
Options MetricsExporterConnectionOptions(Options const& options);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace otel_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_OPENTELEMETRY_INTERNAL_METRICS_EXPORTER_OPTIONS_H

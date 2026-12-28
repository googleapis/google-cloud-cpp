// Copyright 2020 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_GRPC_PLUGIN_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_GRPC_PLUGIN_H

#include "google/cloud/storage/client.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/status_or.h"

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Create a `google::cloud::storage::Client` object configured to use gRPC.
 *
 * @par Credentials
 * Use `google::cloud::UnifiedCredentialsOption` to configure the credentials.
 * The client also accepts `google::cloud::GrpcCredentialOption`. These gRPC
 * credentials do not expose a service account, so creating signed URLs or
 * signed policy documents with such a client requires the
 * `google::cloud::storage::SigningAccount` option. The client then signs
 * using the IAM Credentials API, authenticated with the configured
 * credentials.
 *
 * @param opts the configuration parameters for the Client.
 *
 * @par Example
 * @snippet storage_grpc_samples.cc grpc-read-write
 */
google::cloud::storage::Client MakeGrpcClient(Options opts = {});

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage

namespace storage_experimental {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/**
 * Enable gRPC telemetry for GCS RPCs.
 *
 * Troubleshooting problems with GCS over gRPC is difficult without some
 * telemetry indicating how the client is configured, and what load balancing
 * information was available to the gRPC library.
 *
 * When this option is enabled (the default), the GCS client will export the
 * gRPC telemetry discussed in [gRFC/66] and [gRFC/78] to
 * [Google Cloud Monitoring]. Google Cloud Support can use this information to
 * more quickly diagnose problems related to GCS and gRPC.
 *
 * Sending this data does not incur any billing charges, and requires minimal
 * CPU (a single RPC every few minutes) or memory (a few KiB to batch the
 * telemetry).
 *
 * The exporter connects to Cloud Monitoring using the client's credentials, CA
 * certificates file, and proxy configuration. Telemetry is exported only when
 * the client's endpoint host belongs to the client's universe domain, the
 * client does not use `google::cloud::MakeInsecureCredentials()`,
 * `google::cloud::MakeApiKeyCredentials()`,
 * `google::cloud::MakeGDCHServiceAccountCredentials()`, or error credentials,
 * and the credentials' universe domain (from a credentials file, access token,
 * or credential-level universe domain option) matches the client's universe
 * domain. A credentials file or access token without an explicit universe
 * domain defaults to `googleapis.com`; export is disabled if the credentials'
 * universe domain cannot be determined. Metadata-server credentials without a
 * universe domain option and opaque `google::cloud::GrpcCredentialOption` skip
 * the universe-domain check. These requirements apply to
 * `EnableGrpcMetricsOption`, `EnableOTelMetricsOption`, and
 * `EnableOTelDebugMetricsOption`; setting any of those options to `true` does
 * not override them.
 *
 * Clients with the same `google::cloud::AuthorityOption` (by default,
 * `storage.` followed by the universe domain) share one Cloud Monitoring
 * exporter for the life of the process. The first qualifying client creates
 * the exporter. For `EnableGrpcMetricsOption`, once the shared gRPC plugin is
 * registered, subsequent clients sharing that authority reuse it without
 * re-checking these requirements. For `EnableOTelMetricsOption` and
 * `EnableOTelDebugMetricsOption`, each client re-checks these requirements and
 * verifies a monitoring project resolves before attaching to the shared
 * provider, so an ineligible client skips storage OTel metrics export instead
 * of reusing another client's exporter. Because the shared registry is keyed on
 * `AuthorityOption` alone, two eligible clients sharing an authority with
 * different monitoring projects both export under the first exporter's project.
 *
 * Monitored resource attributes from the host (project, region, and instance)
 * are used when the client authenticates through the host's metadata server.
 * For other credential types, the monitoring project comes from
 * `google::cloud::storage::ProjectIdOption` or the credentials, and metrics
 * export is skipped when neither specifies a project.
 *
 * [gRFC/66]: https://github.com/grpc/proposal/blob/master/A66-otel-stats.md
 * [gRFC/78]:
 * https://github.com/grpc/proposal/blob/master/A78-grpc-metrics-wrr-pf-xds.md
 * [Google Cloud Monitoring]: https://cloud.google.com/monitoring/docs
 */
struct EnableGrpcMetricsOption {
  using Type = bool;
};

/**
 * gRPC telemetry export period.
 *
 * When `EnableGrpcMetrics` is enabled, this option controls the frequency at
 * which metrics are exported to [Google Cloud Monitoring]. The default is 60
 * seconds. Values below 5 seconds are ignored.
 *
 * [Google Cloud Monitoring]: https://cloud.google.com/monitoring/docs
 */
struct GrpcMetricsPeriodOption {
  using Type = std::chrono::seconds;
};

/**
 * gRPC telemetry export timeout.
 *
 * When `EnableGrpcMetrics` is enabled, this option controls the maximum time
 * to wait for metrics to be exported to [Google Cloud Monitoring]. The default
 * is 30 seconds.
 *
 * This timeout is particularly important for short-lived programs. Setting a
 * lower timeout ensures metrics are flushed before the program exits. For
 * long-running services, the default value is appropriate.
 *
 * @par Example: Configure for short-lived programs
 * @code
 * namespace gcs_ex = google::cloud::storage_experimental;
 * auto client = google::cloud::storage::MakeGrpcClient(
 *     google::cloud::Options{}
 *         .set<gcs_ex::EnableGrpcMetricsOption>(true)
 *         .set<gcs_ex::GrpcMetricsPeriodOption>(
 *             std::chrono::seconds(5))
 *         .set<gcs_ex::GrpcMetricsExportTimeoutOption>(
 *             std::chrono::seconds(2)));
 * @endcode
 *
 * [Google Cloud Monitoring]: https://cloud.google.com/monitoring/docs
 */
struct GrpcMetricsExportTimeoutOption {
  using Type = std::chrono::seconds;
};

/**
 * gRPC telemetry excluded labels.
 *
 * A set of sanitized metric label keys (non-alphanumeric characters replaced
 * with `_`) to exclude when exporting gRPC telemetry. OpenTelemetry resource
 * attributes (`service_name`, `service_namespace`, `service_instance_id`) are
 * not emitted because the exporter uses an empty OpenTelemetry resource, and
 * this option does not filter monitored resource labels.
 *
 * @par Example: Exclude an optional label (grpc.lb.locality)
 * @code
 * namespace gcs_ex = google::cloud::storage_experimental;
 * auto client = google::cloud::storage::MakeGrpcClient(
 *     google::cloud::Options{}
 *         .set<gcs_ex::EnableGrpcMetricsOption>(true)
 *         .set<gcs_ex::GrpcMetricsExcludedLabelsOption>(
 *             std::set<std::string>{"grpc_lb_locality"}));
 * @endcode
 */
struct GrpcMetricsExcludedLabelsOption {
  using Type = std::set<std::string>;
};

/**
 * Option to attempt DirectPath over Interconnect.
 *
 * When this option is enabled, the client bypasses GCE VM environment/BIOS
 * checks and configures the gRPC channel to target
 * `google-c2p:///storage-direct.googleapis.com?force-xds` with standard TLS,
 * sending `storage-direct.googleapis.com` as the `:authority` of each RPC.
 * This makes DirectPath usable from on-premise hosts reaching Google Cloud over
 * [Cloud Interconnect], where the usual GCE environment detection would
 * otherwise disable it. The service identifies DirectPath over Interconnect
 * traffic by that `:authority`, so setting `AuthorityOption` to a different
 * value disables the feature even when this option is enabled; the client
 * logs a warning in that case.
 *
 * This requires gRPC 1.85.0 or later. Older versions accept the `force-xds`
 * query parameter but ignore it, and would silently connect over regular
 * DirectPath or CloudPath instead. When compiled against an older version, the
 * client logs a warning and falls back to the standard endpoint defaults.
 *
 * The default is `false`. The
 * `GOOGLE_CLOUD_ENABLE_DIRECT_PATH_XDS_OVER_INTERCONNECT` environment variable
 * overrides this option: set it to `"true"` to enable the feature, or to
 * `"false"` to disable it even when this option is set. Only these exact
 * values are recognized, and the comparison is case-sensitive; any other
 * value, for example `"1"` or `"TRUE"`, is treated as if the variable were not
 * set. This lets a deployment turn the feature on or off without rebuilding
 * the application. Neither the option nor the variable overrides an
 * application-supplied `EndpointOption`: an application that targets the
 * Interconnect endpoint itself gets the Interconnect `:authority` by default
 * even when the variable is `"false"`. The same applies to the preprod
 * Interconnect host: an application-supplied `force-xds` endpoint for
 * `storage-preprod-direct.sandbox.googleapis.com` gets that host as its
 * default `:authority`.
 *
 * @par Credentials
 * Interconnect hosts are outside Google Cloud, so the ALTS transport security
 * that `grpc::GoogleDefaultCredentials()` would select for DirectPath is not
 * available. On Interconnect channels the default credentials
 * (`MakeGoogleDefaultCredentials()`) therefore use TLS composed with the
 * [Application Default Credentials] attached to the channel. Explicit
 * credentials such as `MakeServiceAccountCredentials()` already use TLS and
 * are unchanged. An application that supplies raw gRPC credentials through
 * `GrpcCredentialOption` must not use ALTS-based credentials here. Application
 * Default Credentials must be configured even when explicit credentials are
 * used, because gRPC's `google-c2p` resolver uses them for its own connection
 * to the control plane.
 *
 * @par Example: Enable DirectPath over Interconnect
 * @code
 * namespace gcs_ex = google::cloud::storage_experimental;
 * auto client = google::cloud::storage::MakeGrpcClient(
 *     google::cloud::Options{}
 *         .set<gcs_ex::DirectPathXdsOverInterconnectOption>(true));
 * @endcode
 *
 * [Application Default Credentials]:
 * https://cloud.google.com/docs/authentication/application-default-credentials
 * [Cloud Interconnect]:
 * https://cloud.google.com/network-connectivity/docs/interconnect
 */
struct DirectPathXdsOverInterconnectOption {
  using Type = bool;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_experimental
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_GRPC_PLUGIN_H

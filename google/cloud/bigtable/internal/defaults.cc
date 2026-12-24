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

#include "google/cloud/bigtable/internal/defaults.h"
#include "google/cloud/bigtable/internal/client_options_defaults.h"
#include "google/cloud/bigtable/internal/rpc_policy_parameters.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/common_options.h"
#include "google/cloud/connection_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/internal/user_agent_prefix.h"
#include "google/cloud/log.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/options.h"
#include "google/cloud/universe_domain_options.h"
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "google/cloud/opentelemetry/internal/metrics_exporter_options.h"
#endif
#include "absl/algorithm/container.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::bigtable_internal::MergeOptions;

auto constexpr kBackoffScaling = 2.0;

// As learned from experiments, idle gRPC connections enter IDLE state after 4m.
auto constexpr kDefaultMaxRefreshPeriod =
    std::chrono::milliseconds(std::chrono::minutes(3));

// Applications with hundreds of clients seem to work better with a longer
// delay for the initial refresh. As there is no particular rush, start with 1m.
auto constexpr kDefaultMinRefreshPeriod =
    std::chrono::milliseconds(std::chrono::minutes(1));

static_assert(kDefaultMinRefreshPeriod <= kDefaultMaxRefreshPeriod,
              "The default period range must be valid");

// For background information on gRPC keepalive pings, see
//     https://github.com/grpc/grpc/blob/master/doc/keepalive.md

// The default value for GRPC_KEEPALIVE_TIME_MS, how long before a keepalive
// ping is sent. A better name may have been "period", but consistency with the
// gRPC naming seems valuable.
auto constexpr kDefaultKeepaliveTime = std::chrono::seconds(30);

// The default value for GRPC_KEEPALIVE_TIMEOUT_MS, how long the sender (in
// this case the Cloud Bigtable C++ client library) waits for an acknowledgement
// for a keepalive ping.
auto constexpr kDefaultKeepaliveTimeout = std::chrono::seconds(10);

auto constexpr kDirectPathScheme = "google-c2p:///";
auto constexpr kGduDirectPathAuthority = "bigtable.googleapis.com";

Options ApplyUniverseDomainEnv(Options opts) {
  std::optional<std::string> ud =
      google::cloud::internal::GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (ud && !ud->empty()) {
    opts.set<google::cloud::internal::UniverseDomainOption>(*std::move(ud));
  }
  return opts;
}

bool IsGoogleDefaultUniverse(Options const& options) {
  std::optional<std::string> const ud_env =
      google::cloud::internal::GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (ud_env && !ud_env->empty()) {
    return google::cloud::internal::IsGoogleDefaultUniverseDomain(*ud_env);
  }
  if (options.has<google::cloud::internal::UniverseDomainOption>()) {
    return google::cloud::internal::IsGoogleDefaultUniverseDomain(
        options.get<google::cloud::internal::UniverseDomainOption>());
  }
  return true;
}

bool IsDirectPathEndpoint(std::string_view endpoint) {
  return absl::StartsWith(endpoint, kDirectPathScheme);
}

bool IsGduDirectPathEndpoint(std::string_view endpoint) {
  if (!IsDirectPathEndpoint(endpoint)) return false;
  endpoint.remove_prefix(std::string_view(kDirectPathScheme).size());
  return absl::EqualsIgnoreCase(endpoint, kGduDirectPathAuthority);
}

// Assumes `IsGoogleDefaultUniverse(options)` has already returned true.
bool HasCustomEndpoint(Options const& options) {
  using ::google::cloud::bigtable_internal::DataEndpointOption;
  if (options.has<DataEndpointOption>()) {
    return !IsGduDirectPathEndpoint(options.get<DataEndpointOption>());
  }
  if (options.has<EndpointOption>()) {
    return !IsGduDirectPathEndpoint(options.get<EndpointOption>());
  }
  return false;
}

Options DefaultConnectionRefreshOptions(Options opts) {
  auto const has_min = opts.has<MinConnectionRefreshOption>();
  auto const has_max = opts.has<MaxConnectionRefreshOption>();
  if (!has_min && !has_max) {
    opts.set<MinConnectionRefreshOption>(kDefaultMinRefreshPeriod);
    opts.set<MaxConnectionRefreshOption>(kDefaultMaxRefreshPeriod);
  } else if (has_min && !has_max) {
    auto const min_refresh = (std::max)(std::chrono::milliseconds(0),
                                        opts.get<MinConnectionRefreshOption>());
    opts.set<MinConnectionRefreshOption>(min_refresh);
    opts.set<MaxConnectionRefreshOption>(
        (std::max)(min_refresh, kDefaultMaxRefreshPeriod));
  } else if (!has_min && has_max) {
    auto const max_refresh = (std::max)(std::chrono::milliseconds(0),
                                        opts.get<MaxConnectionRefreshOption>());
    opts.set<MaxConnectionRefreshOption>(max_refresh);
    opts.set<MinConnectionRefreshOption>(
        (std::min)(max_refresh, kDefaultMinRefreshPeriod));
  } else {
    auto const max_refresh = (std::max)(std::chrono::milliseconds(0),
                                        opts.get<MaxConnectionRefreshOption>());
    if (max_refresh == std::chrono::milliseconds(0)) {
      opts.set<MinConnectionRefreshOption>(std::chrono::milliseconds(0));
      opts.set<MaxConnectionRefreshOption>(std::chrono::milliseconds(0));
    } else {
      // If the range is invalid, use the greater value as both the min and max
      auto const min_refresh = (std::max)(
          std::chrono::milliseconds(0), opts.get<MinConnectionRefreshOption>());
      opts.set<MinConnectionRefreshOption>(min_refresh);
      if (min_refresh > max_refresh) {
        opts.set<MaxConnectionRefreshOption>(min_refresh);
      }
    }
  }
  return opts;
}

Options ConfigureConnectionRefreshOptions(Options opts, bool has_emulator) {
  if (!has_emulator) return DefaultConnectionRefreshOptions(std::move(opts));
  auto const zero = std::chrono::milliseconds(0);
  auto const max_refresh =
      (std::max)(zero, opts.get<MaxConnectionRefreshOption>());
  if (max_refresh == zero) {
    opts.set<MinConnectionRefreshOption>(zero);
    opts.set<MaxConnectionRefreshOption>(zero);
    return opts;
  }
  auto const min_refresh =
      (std::max)(zero, opts.get<MinConnectionRefreshOption>());
  opts.set<MinConnectionRefreshOption>(min_refresh);
  opts.set<MaxConnectionRefreshOption>((std::max)(min_refresh, max_refresh));
  return opts;
}

Options DefaultChannelArgumentOptions(Options opts) {
  using ::google::cloud::internal::GetIntChannelArgument;
  auto c_arg = [](std::chrono::milliseconds ms) {
    return static_cast<int>(ms.count());
  };
  auto& args = opts.lookup<GrpcChannelArgumentsNativeOption>();
  if (!GetIntChannelArgument(args, GRPC_ARG_MAX_SEND_MESSAGE_LENGTH)) {
    args.SetMaxSendMessageSize(BIGTABLE_CLIENT_DEFAULT_MAX_MESSAGE_LENGTH);
  }
  if (!GetIntChannelArgument(args, GRPC_ARG_MAX_RECEIVE_MESSAGE_LENGTH)) {
    args.SetMaxReceiveMessageSize(BIGTABLE_CLIENT_DEFAULT_MAX_MESSAGE_LENGTH);
  }
  if (!GetIntChannelArgument(args, GRPC_ARG_KEEPALIVE_TIME_MS)) {
    args.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS, c_arg(kDefaultKeepaliveTime));
  }
  if (!GetIntChannelArgument(args, GRPC_ARG_KEEPALIVE_TIMEOUT_MS)) {
    args.SetInt(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, c_arg(kDefaultKeepaliveTimeout));
  }
  return opts;
}

std::optional<bool> ParseSessionsEnvVar(char const* env_var) {
  std::optional<std::string> const value =
      google::cloud::internal::GetEnv(env_var);
  if (!value.has_value() || value->empty()) return std::nullopt;
  if (*value == "false" || *value == "0") return false;
  if (*value == "true" || *value == "1") return true;
  GCP_LOG(WARNING) << "Unrecognized value for " << env_var << "=\"" << *value
                   << "\"; expected one of \"true\", \"1\", \"false\", or "
                      "\"0\" (case-sensitive). Ignoring.";
  return std::nullopt;
}

}  // namespace

int DefaultConnectionPoolSize() {
  // For better resource utilization and greater throughput, it is recommended
  // to calculate the default pool size based on cores(CPU) available. However,
  // as per C++11 documentation `std::thread::hardware_concurrency()` cannot be
  // fully relied upon. It is only a hint and the value can be 0 if it is not
  // well-defined or not computable. Apart from CPU count, multiple channels
  // can be opened for each CPU to increase throughput. The pool size is also
  // capped so that servers with many cores do not create too many channels.
  int cpu_count = std::thread::hardware_concurrency();
  if (cpu_count == 0) return BIGTABLE_CLIENT_DEFAULT_CONNECTION_POOL_SIZE;
  return (std::min)(BIGTABLE_CLIENT_DEFAULT_CONNECTION_POOL_SIZE_MAX,
                    cpu_count * BIGTABLE_CLIENT_DEFAULT_CHANNELS_PER_CPU);
}

std::string DefaultDirectPathAuthority(Options const& opts) {
  if (IsGoogleDefaultUniverse(opts)) {
    return std::string(kGduDirectPathAuthority);
  }
  return google::cloud::internal::UniverseDomainEndpoint(
      kGduDirectPathAuthority, opts);
}

std::string DefaultDirectPathDataEndpoint(Options const& opts) {
  return absl::StrCat(kDirectPathScheme, DefaultDirectPathAuthority(opts));
}

bool IsDirectPathAllowed(Options const& options) {
  if (!IsGoogleDefaultUniverse(options)) return false;
  std::optional<std::string> const emulator =
      google::cloud::internal::GetEnv("BIGTABLE_EMULATOR_HOST");
  if (emulator && !emulator->empty()) return false;
  return !HasCustomEndpoint(options);
}

bool IsDirectPath(Options const& options) {
  if (!IsDirectPathAllowed(options)) return false;
  std::optional<std::string> const direct_path =
      google::cloud::internal::GetEnv("GOOGLE_CLOUD_ENABLE_DIRECT_PATH");
  // Bigtable specific env var for Direct Path support used by all clients.
  std::optional<std::string> const cbt_direct_path =
      google::cloud::internal::GetEnv("CBT_ENABLE_DIRECTPATH");
  if (cbt_direct_path.has_value()) {
    if (*cbt_direct_path == "false") return false;
    if (*cbt_direct_path == "true") return true;
  }
  if (direct_path.has_value()) {
    return absl::c_any_of(absl::StrSplit(*direct_path, ','),
                          [](std::string_view v) { return v == "bigtable"; });
  }
  return options.get<experimental::DirectPathModeOption>() ==
         experimental::DirectPathMode::kEnabled;
}

Options MakeDirectPathOptions(Options opts) {
  opts = ApplyUniverseDomainEnv(std::move(opts));
  std::string authority = DefaultDirectPathAuthority(opts);
  std::string endpoint = absl::StrCat(kDirectPathScheme, authority);
  opts.set<::google::cloud::bigtable_internal::DataEndpointOption>(endpoint);
  opts.set<EndpointOption>(std::move(endpoint));
  if (!opts.has<AuthorityOption>()) {
    opts.set<AuthorityOption>(std::move(authority));
  }
  opts.set<bigtable::experimental::DirectPathModeOption>(
      bigtable::experimental::DirectPathMode::kEnabled);
  return opts;
}

Options MakeCloudPathOptions(Options opts) {
  using ::google::cloud::bigtable_internal::DataEndpointOption;
  opts = ApplyUniverseDomainEnv(std::move(opts));
  std::string const default_endpoint =
      google::cloud::internal::UniverseDomainEndpoint("bigtable.googleapis.com",
                                                      opts);
  std::optional<std::string> const emulator =
      google::cloud::internal::GetEnv("BIGTABLE_EMULATOR_HOST");
  std::string endpoint;
  if (emulator && !emulator->empty()) {
    endpoint = *emulator;
  } else if (opts.has<DataEndpointOption>() &&
             !IsDirectPathEndpoint(opts.get<DataEndpointOption>())) {
    endpoint = opts.get<DataEndpointOption>();
  } else if (opts.has<EndpointOption>() &&
             !IsDirectPathEndpoint(opts.get<EndpointOption>())) {
    endpoint = opts.get<EndpointOption>();
  } else {
    endpoint = default_endpoint;
  }
  opts.set<DataEndpointOption>(endpoint);
  opts.set<EndpointOption>(std::move(endpoint));
  if (!opts.has<AuthorityOption>()) {
    opts.set<AuthorityOption>(default_endpoint);
  }
  opts.set<bigtable::experimental::DirectPathModeOption>(
      bigtable::experimental::DirectPathMode::kDisabled);
  return opts;
}

bool IsSessionsEnabled(Options const& options) {
  std::optional<bool> const env_sessions =
      ParseSessionsEnvVar("GOOGLE_CLOUD_CPP_BIGTABLE_ENABLE_SESSIONS");
  if (env_sessions.has_value()) return *env_sessions;
  std::optional<bool> const cbt_sessions =
      ParseSessionsEnvVar("CBT_ENABLE_SESSIONS");
  if (cbt_sessions.has_value()) return *cbt_sessions;
  return options.get<experimental::EnableSessionsOption>();
}

Options HandleUniverseDomain(Options opts) {
  if (!opts.has<::google::cloud::bigtable_internal::DataEndpointOption>()) {
    auto ep = google::cloud::internal::UniverseDomainEndpoint(
        "bigtable.googleapis.com", opts);
    opts.set<::google::cloud::bigtable_internal::DataEndpointOption>(
        std::move(ep));
  }
  if (!opts.has<::google::cloud::bigtable_internal::AdminEndpointOption>()) {
    auto ep = google::cloud::internal::UniverseDomainEndpoint(
        "bigtableadmin.googleapis.com", opts);
    opts.set<::google::cloud::bigtable_internal::AdminEndpointOption>(
        std::move(ep));
  }
  if (!opts.has<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>()) {
    auto ep = google::cloud::internal::UniverseDomainEndpoint(
        "bigtableadmin.googleapis.com", opts);
    opts.set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
        std::move(ep));
  }
  return opts;
}

Options DefaultOptions(Options opts) {
  using ::google::cloud::internal::GetEnv;
  opts = ApplyUniverseDomainEnv(std::move(opts));

  if (opts.has<EndpointOption>()) {
    auto const& ep = opts.get<EndpointOption>();
    if (!opts.has<::google::cloud::bigtable_internal::DataEndpointOption>()) {
      opts.set<::google::cloud::bigtable_internal::DataEndpointOption>(ep);
    }
    if (!opts.has<::google::cloud::bigtable_internal::AdminEndpointOption>()) {
      opts.set<::google::cloud::bigtable_internal::AdminEndpointOption>(ep);
    }
    if (!opts.has<::google::cloud::bigtable_internal::
                      InstanceAdminEndpointOption>()) {
      opts.set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
          ep);
    }
  }

  // Set the specific data endpoints if Direct Path is enabled.
  if (IsDirectPath(opts)) {
    std::string authority = DefaultDirectPathAuthority(opts);
    opts.set<::google::cloud::bigtable_internal::DataEndpointOption>(
        absl::StrCat(kDirectPathScheme, authority));
    if (!opts.has<AuthorityOption>()) {
      opts.set<AuthorityOption>(std::move(authority));
    }
  }

  auto emulator = GetEnv("BIGTABLE_EMULATOR_HOST");
  if (emulator) {
    opts.set<::google::cloud::bigtable_internal::DataEndpointOption>(*emulator);
    opts.set<::google::cloud::bigtable_internal::AdminEndpointOption>(
        *emulator);
    opts.set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
        *emulator);
  }

  auto instance_admin_emulator =
      GetEnv("BIGTABLE_INSTANCE_ADMIN_EMULATOR_HOST");
  if (instance_admin_emulator) {
    opts.set<::google::cloud::bigtable_internal::InstanceAdminEndpointOption>(
        *std::move(instance_admin_emulator));
  }

  // Handle `UniverseDomainOption`. Note that we have already addressed the
  // cases where the emulator env var or `EndpointOption` is set. The endpoint
  // options are always set as a result of calling this function.
  opts = HandleUniverseDomain(std::move(opts));

  if (!opts.has<UnifiedCredentialsOption>() &&
      !opts.has<GrpcCredentialOption>()) {
    opts.set<GrpcCredentialOption>(emulator ? grpc::InsecureChannelCredentials()
                                            : grpc::GoogleDefaultCredentials());
  }

  // Fill any missing default values.
  auto defaults = Options{}
                      .set<LoggingComponentsOption>(
                          ::google::cloud::internal::DefaultTracingComponents())
                      .set<GrpcTracingOptionsOption>(
                          ::google::cloud::internal::DefaultTracingOptions())
                      .set<GrpcNumChannelsOption>(DefaultConnectionPoolSize());

  opts = MergeOptions(std::move(opts), std::move(defaults));

  opts =
      ConfigureConnectionRefreshOptions(std::move(opts), emulator.has_value());
  opts = DefaultChannelArgumentOptions(std::move(opts));

  // Inserts our user-agent string at the front.
  auto& products = opts.lookup<UserAgentProductsOption>();
  products.insert(products.begin(),
                  ::google::cloud::internal::UserAgentPrefix());

  if (!opts.has<EnableMetricsOption>()) {
    opts.set<EnableMetricsOption>(true);
  }

  if (opts.get<EnableMetricsOption>()) {
    if (!opts.has<MetricsPeriodOption>() ||
        (opts.get<MetricsPeriodOption>() < std::chrono::seconds(5))) {
      opts.set<MetricsPeriodOption>(std::chrono::seconds(60));
    }
  }

  if (!opts.has<experimental::DirectPathProbeTimeoutOption>()) {
    opts.set<experimental::DirectPathProbeTimeoutOption>(
        DefaultDirectPathProbeTimeout());
  }
  if (!opts.has<experimental::DirectPathDiagnosticsTimeoutOption>()) {
    opts.set<experimental::DirectPathDiagnosticsTimeoutOption>(
        DefaultDirectPathDiagnosticsTimeout());
  }
  if (!opts.has<experimental::DirectPathInitializationModeOption>()) {
    opts.set<experimental::DirectPathInitializationModeOption>(
        DefaultDirectPathInitializationMode());
  }

  return opts;
}

Options DefaultDataOptions(Options opts) {
  using ::google::cloud::internal::GetEnv;
  auto user_project = GetEnv("GOOGLE_CLOUD_CPP_USER_PROJECT");
  if (user_project && !user_project->empty()) {
    opts.set<UserProjectOption>(*std::move(user_project));
  }
  auto tracing = GetEnv("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING");
  if (tracing && !tracing->empty()) {
    opts.set<OpenTelemetryTracingOption>(true);
  }
  if (!opts.has<bigtable::DataRetryPolicyOption>()) {
    opts.set<bigtable::DataRetryPolicyOption>(
        bigtable::DataLimitedTimeRetryPolicy(
            kBigtableLimits.maximum_retry_period)
            .clone());
  }
  if (!opts.has<
          bigtable::experimental::ExecuteQueryPlanRefreshRetryPolicyOption>()) {
    opts.set<bigtable::experimental::ExecuteQueryPlanRefreshRetryPolicyOption>(
        bigtable::experimental::ExecuteQueryPlanRefreshLimitedTimeRetryPolicy(
            kBigtableLimits.maximum_retry_period)
            .clone());
  }
  if (!opts.has<bigtable::experimental::
                    QueryPlanRefreshFunctionRetryPolicyOption>()) {
    opts.set<bigtable::experimental::QueryPlanRefreshFunctionRetryPolicyOption>(
        bigtable::experimental::QueryPlanRefreshFunctionLimitedTimeRetryPolicy(
            kBigtableLimits.maximum_retry_period)
            .clone());
  }

  if (!opts.has<bigtable::DataBackoffPolicyOption>()) {
    opts.set<bigtable::DataBackoffPolicyOption>(
        ExponentialBackoffPolicy(kBigtableLimits.initial_delay / 2,
                                 kBigtableLimits.maximum_delay, kBackoffScaling)
            .clone());
  }
  if (!opts.has<bigtable::IdempotentMutationPolicyOption>()) {
    opts.set<bigtable::IdempotentMutationPolicyOption>(
        bigtable::DefaultIdempotentMutationPolicy());
  }
  if (!opts.has<EnableServerRetriesOption>()) {
    opts.set<EnableServerRetriesOption>(true);
  }
  std::optional<std::string> const emulator = GetEnv("BIGTABLE_EMULATOR_HOST");
  if (!opts.has<experimental::EnableClientConfigurationPollingOption>()) {
    opts.set<experimental::EnableClientConfigurationPollingOption>(
        !emulator.has_value());
  }
  if (!opts.has<UnifiedCredentialsOption>() &&
      !opts.has<GrpcCredentialOption>()) {
    opts.set<UnifiedCredentialsOption>(emulator.has_value()
                                           ? MakeInsecureCredentials()
                                           : MakeGoogleDefaultCredentials());
  }
  opts.set<experimental::EnableSessionsOption>(IsSessionsEnabled(opts));
  if (opts.get<experimental::EnableSessionsOption>() &&
      !opts.has<GrpcBackgroundThreadPoolSizeOption>() &&
      !opts.has<GrpcCompletionQueueOption>() &&
      !opts.has<GrpcBackgroundThreadsFactoryOption>()) {
    unsigned int const hc = std::thread::hardware_concurrency();
    std::size_t const cq_threads = std::clamp<std::size_t>(hc / 3U, 4U, 8U);
    opts.set<GrpcBackgroundThreadPoolSizeOption>(cq_threads);
  }
  opts = DefaultOptions(std::move(opts));
  if (!opts.has<AuthorityOption>()) {
    auto ep = google::cloud::internal::UniverseDomainEndpoint(
        "bigtable.googleapis.com", opts);
    opts.set<AuthorityOption>(std::move(ep));
  }
  return opts.set<EndpointOption>(
      opts.get<::google::cloud::bigtable_internal::DataEndpointOption>());
}

Options DefaultInstanceAdminOptions(Options opts) {
  opts = DefaultOptions(std::move(opts));
  return opts.set<EndpointOption>(
      opts.get<
          ::google::cloud::bigtable_internal::InstanceAdminEndpointOption>());
}

Options DefaultTableAdminOptions(Options opts) {
  opts = DefaultOptions(std::move(opts));
  return opts.set<EndpointOption>(
      opts.get<::google::cloud::bigtable_internal::AdminEndpointOption>());
}

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
namespace {

Options ResolveMetricsEndpointOption(Options const& options) {
  if (!options.has<EndpointOption>() &&
      options.has<::google::cloud::bigtable_internal::DataEndpointOption>()) {
    Options resolved = options;
    resolved.set<EndpointOption>(
        options.get<::google::cloud::bigtable_internal::DataEndpointOption>());
    return resolved;
  }
  return options;
}

}  // namespace

MetricsExportMode DetectMetricsExportMode(Options const& options) {
  return otel_internal::DetectMetricsExportMode(
      ResolveMetricsEndpointOption(options));
}

Options MetricsExporterConnectionOptions(Options const& options) {
  Options result = otel_internal::MetricsExporterConnectionOptions(
      ResolveMetricsEndpointOption(options));
  std::optional<std::string> const collector = google::cloud::internal::GetEnv(
      "GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR");
  if (collector.has_value()) {
    result.set<google::cloud::UnifiedCredentialsOption>(
        google::cloud::MakeInsecureCredentials());
    result.unset<google::cloud::GrpcCredentialOption>();
  }
  return result;
}
#endif

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable
}  // namespace cloud
}  // namespace google

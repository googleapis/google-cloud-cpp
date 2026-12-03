// Copyright 2025 Google LLC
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

#include "google/cloud/opentelemetry/internal/monitoring_exporter.h"
#include "google/cloud/monitoring/v3/metric_connection.h"
#include "google/cloud/opentelemetry/internal/time_series.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/noexcept_action.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/log.h"
#include "google/cloud/project.h"
#include "google/cloud/status_or.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
namespace otel_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

constexpr std::string_view kC2pPrefix = "google-c2p:///";
constexpr std::string_view kC2pExperimentalPrefix =
    "google-c2p-experimental:///";

template <typename Option>
void Forward(Options const& from, Options& to) {
  if (from.has<Option>()) to.set<Option>(from.get<Option>());
}

// Returns true if @p host is a DNS name: non-empty labels of letters, digits
// and `-`, separated by `.`.
bool IsHostName(std::string_view host) {
  for (std::string_view const label : absl::StrSplit(host, '.')) {
    if (label.empty()) return false;
    for (unsigned char const c : label) {
      if (!absl::ascii_isalnum(c) && c != '-') return false;
    }
  }
  return true;
}

// Extracts the DNS host from supported gRPC targets (`google-c2p` targets and
// scheme-less `host` or `host:port` endpoints). Returns an empty view for
// other gRPC target formats (such as `unix:` or `dns:` URIs, IPv6 literals,
// or targets with paths).
std::string_view EndpointHost(std::string_view endpoint) {
  for (std::string_view const prefix : {kC2pPrefix, kC2pExperimentalPrefix}) {
    if (absl::StartsWith(endpoint, prefix)) {
      std::string_view const rest = endpoint.substr(prefix.size());
      endpoint = rest.substr(0, rest.find('?'));
      break;
    }
  }
  std::string_view::size_type const colon = endpoint.find(':');
  std::string_view const host = endpoint.substr(0, colon);
  if (colon != std::string_view::npos) {
    std::string_view const port = endpoint.substr(colon + 1);
    bool const is_port =
        !port.empty() &&
        std::all_of(port.begin(), port.end(),
                    [](unsigned char c) { return absl::ascii_isdigit(c); });
    if (!is_port) return {};
  }
  if (!IsHostName(host)) return {};
  return host;
}

struct CredentialsSummary {
  bool insecure = false;
  bool unsupported = false;
  bool from_host = false;
  // False when a credential source carries a universe domain that could not
  // be read or parsed.
  bool universe_domain_known = true;
  std::optional<std::string> universe_domain;
};

CredentialsSummary Summarize(Credentials const& credentials) {
  struct Visitor : public internal::CredentialsVisitor {
    CredentialsSummary summary;

    void UniverseDomainUnknown() { summary.universe_domain_known = false; }

    void FromCredentialsFile(std::string const& contents) {
      nlohmann::json const json =
          nlohmann::json::parse(contents, nullptr, false);
      // `GetUniverseDomainFromCredentialsJson()` expects a JSON object. It
      // reads anything else as a file without the field, that is, as a file
      // for the default universe.
      if (!json.is_object()) return UniverseDomainUnknown();
      StatusOr<std::string> universe_domain =
          oauth2_internal::GetUniverseDomainFromCredentialsJson(json);
      if (!universe_domain) return UniverseDomainUnknown();
      summary.universe_domain = *std::move(universe_domain);
    }

    void visit(internal::ErrorCredentialsConfig const&) override {}
    void visit(internal::InsecureCredentialsConfig const&) override {
      summary.insecure = true;
    }
    void visit(internal::GoogleDefaultCredentialsConfig const&) override {
      StatusOr<internal::AdcLookup> adc =
          internal::LookupApplicationDefaultCredentials();
      if (!adc) return UniverseDomainUnknown();
      switch (adc->source) {
        case internal::AdcSource::kNone:
          summary.from_host = true;
          return;
        case internal::AdcSource::kServiceAccount:
        case internal::AdcSource::kAuthorizedUser:
        case internal::AdcSource::kExternalAccount:
          return FromCredentialsFile(*adc->contents);
        case internal::AdcSource::kNotJsonObject:
        case internal::AdcSource::kUnsupportedType:
          // gRPC's Google Default credentials do not accept these files, so
          // this library cannot tell which credentials the channel uses.
          return UniverseDomainUnknown();
      }
    }
    void visit(internal::AccessTokenConfig const&) override {}
    void visit(internal::ImpersonateServiceAccountConfig const& cfg) override {
      // Impersonated credentials are obtained with the base credentials, so
      // the base credentials decide which universe they are for, and whether
      // they come from the host.
      std::shared_ptr<Credentials> const base = cfg.base_credentials();
      if (!base) return UniverseDomainUnknown();
      internal::CredentialsVisitor::dispatch(*base, *this);
    }
    void visit(internal::ServiceAccountConfig const& cfg) override {
      if (cfg.json_object().has_value()) {
        return FromCredentialsFile(*cfg.json_object());
      }
      // A file that cannot be read yields an empty string, which is not a
      // JSON object.
      std::ifstream is(cfg.file_path().value_or(""));
      FromCredentialsFile(std::string{std::istreambuf_iterator<char>{is}, {}});
    }
    void visit(internal::ExternalAccountConfig const& cfg) override {
      FromCredentialsFile(cfg.json_object());
    }
    void visit(internal::ApiKeyConfig const&) override {
      summary.unsupported = true;
    }
    void visit(internal::ComputeEngineCredentialsConfig const&) override {
      summary.from_host = true;
    }
    void visit(internal::AuthorizedUserConfig const& cfg) override {
      FromCredentialsFile(cfg.json_object());
    }
    void visit(internal::GDCHServiceAccountConfig const&) override {
      summary.unsupported = true;
    }
  };

  Visitor visitor;
  internal::CredentialsVisitor::dispatch(credentials, visitor);
  return visitor.summary;
}

std::string EffectiveUniverseDomain(Options const& options) {
  std::optional<std::string> ud_env =
      internal::GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (ud_env && !ud_env->empty()) return *std::move(ud_env);
  if (options.has<internal::UniverseDomainOption>()) {
    return options.get<internal::UniverseDomainOption>();
  }
  return oauth2_internal::GoogleDefaultUniverseDomain();
}

std::string FormatProjectFullName(std::string const& project) {
  return absl::StrCat("projects/", project);
}

otel_internal::ResourceFilterDataFn MakeResourceFilterFn(
    Options const& options) {
  if (!options.has<otel_internal::ResourceFilterDataFnOption>()) {
    return nullptr;
  }

  // Get the metric labels set to be excluded.
  auto const& excluded =
      options.get<otel_internal::ResourceFilterDataFnOption>();
  if (excluded.empty()) return nullptr;

  // Capture by value to avoid dangling reference in the lambda.
  return [excluded = std::move(excluded)](
             std::string const& key,
             opentelemetry::sdk::metrics::PointAttributes const&) -> bool {
    return excluded.count(key) > 0;
  };
}

otel_internal::MonitoredResourceFromDataFn MakeDynamicResourceFn(
    Options const& options, std::optional<Project> const& project,
    std::optional<google::api::MonitoredResource> const& mr_proto) {
  if (!options.has<otel_internal::ResourceFilterDataFnOption>()) {
    return nullptr;
  }

  // `resource_filter_fn_` and `dynamic_resource_fn_` are meant to be used as a
  // pair. Here we have a filter but no dynamic function, create a default one
  // that returns the same project and monitored resource for all data points.
  auto project_id = project->project_id();
  auto monitored_resource = mr_proto.value_or(google::api::MonitoredResource{});
  return [project_id, monitored_resource](
             opentelemetry::sdk::metrics::PointDataAttributes const&) {
    return std::make_pair(project_id, monitored_resource);
  };
}

}  // namespace

MetricsExportMode DetectMetricsExportMode(Options const& options) {
  std::string const universe_domain = EffectiveUniverseDomain(options);
  if (universe_domain.empty()) {
    GCP_LOG(INFO) << "Cloud Monitoring metrics export is disabled: the"
                     " universe domain is empty";
    return MetricsExportMode::kDisabled;
  }
  std::string_view const host = EndpointHost(options.get<EndpointOption>());
  // Require a dot-delimited subdomain of `universe_domain` (for example,
  // `bigtable.googleapis.com` or `storage.googleapis.com` in
  // `googleapis.com`).
  if (!absl::EndsWithIgnoreCase(host, absl::StrCat(".", universe_domain))) {
    GCP_LOG(INFO) << "Cloud Monitoring metrics export is disabled: the"
                     " endpoint is not in the universe domain, endpoint_host="
                  << (host.empty() ? "(unrecognized)" : host)
                  << ", universe_domain=" << universe_domain;
    return MetricsExportMode::kDisabled;
  }

  std::shared_ptr<Credentials> const& credentials =
      options.get<UnifiedCredentialsOption>();
  // Only `GrpcCredentialOption` is set. gRPC channel credentials are opaque,
  // so nothing ties them to the host.
  if (!credentials) return MetricsExportMode::kWithoutHostResource;
  CredentialsSummary const summary = Summarize(*credentials);
  if (summary.insecure) {
    GCP_LOG(INFO) << "Cloud Monitoring metrics export is disabled: the client"
                     " uses insecure credentials";
    return MetricsExportMode::kDisabled;
  }
  if (summary.unsupported) {
    GCP_LOG(INFO) << "Cloud Monitoring metrics export is disabled: the client"
                     " uses unsupported credentials";
    return MetricsExportMode::kDisabled;
  }
  if (!summary.universe_domain_known) {
    GCP_LOG(INFO) << "Cloud Monitoring metrics export is disabled: cannot"
                     " determine the universe domain of the credentials,"
                     " universe_domain="
                  << universe_domain;
    return MetricsExportMode::kDisabled;
  }
  if (summary.universe_domain.has_value() &&
      !absl::EqualsIgnoreCase(*summary.universe_domain, universe_domain)) {
    GCP_LOG(INFO)
        << "Cloud Monitoring metrics export is disabled: the credentials are"
           " for another universe domain, credentials_universe_domain="
        << *summary.universe_domain << ", universe_domain=" << universe_domain;
    return MetricsExportMode::kDisabled;
  }
  return summary.from_host ? MetricsExportMode::kWithHostResource
                           : MetricsExportMode::kWithoutHostResource;
}

Options MetricsExporterConnectionOptions(Options const& options,
                                         std::string_view canonical_service) {
  Options result;
  Forward<UnifiedCredentialsOption>(options, result);
  Forward<GrpcCredentialOption>(options, result);
  Forward<CARootsFilePathOption>(options, result);
  Forward<ProxyOption>(options, result);
  std::string ud = oauth2_internal::GoogleDefaultUniverseDomain();
  if (options.has<internal::UniverseDomainOption>()) {
    ud = options.get<internal::UniverseDomainOption>();
    result.set<internal::UniverseDomainOption>(ud);
  }
  if (!options.has<EndpointOption>()) return result;
  std::string const ep_canonical = absl::StrCat(canonical_service, ".", ud);
  std::string const ep_private = absl::StrCat("private.", ud);
  std::string const ep_restricted = absl::StrCat("restricted.", ud);
  std::string const& ep = options.get<EndpointOption>();
  auto matches = [&ep](std::string const& candidate) {
    return ep == candidate || ep == absl::StrCat(kC2pPrefix, candidate);
  };
  if (matches(ep_canonical)) return result;
  if (matches(ep_private)) result.set<EndpointOption>(ep_private);
  if (matches(ep_restricted)) result.set<EndpointOption>(ep_restricted);
  return result;
}

MonitoringExporter::MonitoringExporter(
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    otel_internal::MonitoredResourceFromDataFn dynamic_resource_fn,
    otel_internal::ResourceFilterDataFn resource_filter_fn,
    Options const& options)
    : client_(std::move(conn)),
      formatter_(options.get<otel::MetricNameFormatterOption>()),
      use_service_time_series_(options.get<otel::ServiceTimeSeriesOption>()),
      mr_proto_(internal::FetchOption<otel::MonitoredResourceOption>(options)),
      dynamic_resource_fn_(std::move(dynamic_resource_fn)),
      resource_filter_fn_(std::move(resource_filter_fn)) {}

MonitoringExporter::MonitoringExporter(
    Project project,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    Options const& options)
    : MonitoringExporter(std::move(conn), nullptr, nullptr, options) {
  project_ = std::move(project);
  resource_filter_fn_ = MakeResourceFilterFn(options);
  dynamic_resource_fn_ = MakeDynamicResourceFn(options, project_, mr_proto_);
}

opentelemetry::sdk::common::ExportResult MonitoringExporter::Export(
    opentelemetry::sdk::metrics::ResourceMetrics const& data) noexcept {
  auto result =
      internal::NoExceptAction<opentelemetry::sdk::common::ExportResult>(
          [&] { return ExportImpl(data); });
  if (result) return *std::move(result);
  GCP_LOG(WARNING) << "Exception thrown while exporting metrics.";
  return opentelemetry::sdk::common::ExportResult::kFailure;
}

opentelemetry::sdk::common::ExportResult MonitoringExporter::SendRequests(
    std::vector<google::monitoring::v3::CreateTimeSeriesRequest> const&
        requests) {
  auto result = opentelemetry::sdk::common::ExportResult::kSuccess;
  for (auto const& request : requests) {
    auto status = use_service_time_series_
                      ? client_.CreateServiceTimeSeries(request)
                      : client_.CreateTimeSeries(request);
    if (status.ok()) continue;
    GCP_LOG(WARNING) << "Cloud Monitoring Export failed with status=" << status;
    // Ultimately, we can only report one error, even though we may send
    // multiple RPCs. If *all* failures are `kInvalidArgument` we should
    // report that. Otherwise, we will report a generic failure.
    if (status.code() == StatusCode::kInvalidArgument &&
        result == opentelemetry::sdk::common::ExportResult::kSuccess) {
      result =
          opentelemetry::sdk::common::ExportResult::kFailureInvalidArgument;
    } else if (status.code() != StatusCode::kInvalidArgument) {
      result = opentelemetry::sdk::common::ExportResult::kFailure;
    }
  }
  return result;
}

opentelemetry::sdk::common::ExportResult MonitoringExporter::ExportImpl(
    opentelemetry::sdk::metrics::ResourceMetrics const& data) {
  opentelemetry::sdk::common::ExportResult result =
      opentelemetry::sdk::common::ExportResult::kSuccess;
  if (otel_internal::IsEmptyTimeSeries(data)) {
    GCP_LOG(INFO) << "Cloud Monitoring Export skipped. No data.";
    // Return early to save the littlest bit of processing.
    return result;
  }

  std::vector<google::monitoring::v3::CreateTimeSeriesRequest> requests;
  if (dynamic_resource_fn_) {
    auto tss_map = otel_internal::ToTimeSeriesWithResources(
        data, formatter_, resource_filter_fn_, dynamic_resource_fn_);
    for (auto& tss : tss_map) {
      requests = otel_internal::ToRequests(FormatProjectFullName(tss.first),
                                           std::move(tss.second));
      result = SendRequests(requests);
    }
  } else {
    auto tss = otel_internal::ToTimeSeries(data, formatter_);
    auto mr = otel_internal::ToMonitoredResource(data, mr_proto_);
    requests =
        otel_internal::ToRequests(project_->FullName(), mr, std::move(tss));
    result = SendRequests(requests);
  }
  return result;
}

Options DefaultOptions(Options o) {
  if (!o.has<otel::MetricNameFormatterOption>()) {
    o.set<otel::MetricNameFormatterOption>([](std::string s) {
      return "workload.googleapis.com/" + std::move(s);
    });
  }
  return o;
}

std::unique_ptr<opentelemetry::sdk::metrics::PushMetricExporter>
MakeMonitoringExporter(MonitoredResourceFromDataFn dynamic_resource_fn,
                       ResourceFilterDataFn resource_filter_fn,
                       Options options) {
  // TODO(#15321): Determine which options, if any, should be passed along from
  //  the options parameter to MakeMetricServiceConnection.
  auto connection = monitoring_v3::MakeMetricServiceConnection();
  options = DefaultOptions(std::move(options));
  return std::make_unique<otel_internal::MonitoringExporter>(
      std::move(connection), std::move(dynamic_resource_fn),
      std::move(resource_filter_fn), std::move(options));
}

std::unique_ptr<opentelemetry::sdk::metrics::PushMetricExporter>
MakeMonitoringExporter(
    MonitoredResourceFromDataFn dynamic_resource_fn,
    ResourceFilterDataFn resource_filter_fn,
    std::shared_ptr<monitoring_v3::MetricServiceConnection> conn,
    Options options) {
  options = DefaultOptions(std::move(options));
  return std::make_unique<otel_internal::MonitoringExporter>(
      std::move(conn), std::move(dynamic_resource_fn),
      std::move(resource_filter_fn), std::move(options));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace otel_internal
}  // namespace cloud
}  // namespace google

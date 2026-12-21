// Copyright 2024 Google LLC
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

#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

#include "google/cloud/storage/internal/grpc/metrics_exporter_options.h"
#include "google/cloud/opentelemetry/internal/metrics_exporter_options.h"
#include "google/cloud/opentelemetry/monitoring_exporter.h"
#include "google/cloud/storage/internal/metrics_constants.h"
#include "google/cloud/internal/invocation_id_generator.h"
#include "absl/strings/match.h"
#include "google/api/monitored_resource.pb.h"
#include <opentelemetry/nostd/variant.h>
#include <opentelemetry/semconv/incubating/cloud_attributes.h>
#include <opentelemetry/semconv/incubating/faas_attributes.h>
#include <opentelemetry/semconv/incubating/host_attributes.h>
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

std::string ByName(
    opentelemetry::sdk::resource::ResourceAttributes const& attributes,
    std::string const& name, std::string default_value) {
  auto const l = attributes.find(name);
  if (l == attributes.end()) return default_value;
  std::string const* const value =
      opentelemetry::nostd::get_if<std::string>(&l->second);
  if (value == nullptr || value->empty()) return default_value;
  return *value;
}

std::string Location(
    opentelemetry::sdk::resource::ResourceAttributes const& attributes) {
  namespace sc = ::opentelemetry::semconv;
  std::string region = ByName(attributes, sc::cloud::kCloudRegion, "");
  if (!region.empty()) return region;
  std::string zone = ByName(attributes, sc::cloud::kCloudAvailabilityZone, "");
  if (zone.empty()) return "global";
  // On zonal GKE clusters, the resource detector populates
  // `cloud.availability_zone` (for example `us-west1-a`) without
  // `cloud.region`.
  if (std::count(zone.begin(), zone.end(), '-') == 2) {
    std::size_t const pos = zone.rfind('-');
    if (pos + 1 < zone.size()) return zone.substr(0, pos);
  }
  return zone;
}

}  // namespace

Options MetricsExporterOptions(
    Project const& project,
    opentelemetry::sdk::resource::Resource const& resource) {
  namespace sc = ::opentelemetry::semconv;

  auto const& attributes = resource.GetAttributes();
  auto monitored_resource = google::api::MonitoredResource{};
  monitored_resource.set_type("storage.googleapis.com/Client");
  auto& labels = *monitored_resource.mutable_labels();
  labels["project_id"] = project.project_id();
  labels["location"] = Location(attributes);
  labels["cloud_platform"] =
      ByName(attributes, sc::cloud::kCloudPlatform, "unknown");
  labels["host_id"] =
      ByName(attributes, "faas.id",
             ByName(attributes, sc::faas::kFaasInstance,
                    ByName(attributes, sc::host::kHostId, "unknown")));

  // We need a UUID because there may be multiple monitored resources within the
  // same process, and we need these monitored resources to be globally unique
  // or GCM may complain about the publication rate. There is no information
  // available that can make this unique enough, all the clients in a service
  // may be using the same project and bucket (not that buckets are available).
  //
  // This is fairly expensive, it requires initializing a new PRNG, and fetching
  // entropy from the OS. Outside tests, this function will be called a handful
  // of times, so the performance is not that important.
  labels["instance_id"] =
      google::cloud::internal::InvocationIdGenerator().MakeInvocationId();
  labels["api"] = "GRPC";

  return Options{}
      .set<otel::ServiceTimeSeriesOption>(true)
      .set<otel::MetricNameFormatterOption>([](std::string s) -> std::string {
        if (s == kRequestDurationMetric) {
          return "storage.googleapis.com/client/request_duration";
        }
        // Storage SDK metrics under `gcp.storage.client.*` are registered in
        // Cloud Monitoring with flat underscore-separated names rather than
        // slash-separated paths.
        constexpr std::string_view kStorageClientPrefix = "gcp.storage.client.";
        if (absl::StartsWith(s, kStorageClientPrefix)) {
          s.erase(0, kStorageClientPrefix.size());
          std::replace(s.begin(), s.end(), '.', '_');
          return "storage.googleapis.com/client/" + std::move(s);
        }
        std::replace(s.begin(), s.end(), '.', '/');
        if (absl::StartsWith(s, kInternalMetricPrefix)) {
          return "storage.googleapis.com/" + std::move(s);
        }
        return "storage.googleapis.com/client/" + std::move(s);
      })
      .set<otel::MonitoredResourceOption>(std::move(monitored_resource));
}

Options MetricsExporterConnectionOptions(Options const& options) {
  return otel_internal::MetricsExporterConnectionOptions(options);
}

MetricsExportMode DetectMetricsExportMode(Options const& options) {
  return otel_internal::DetectMetricsExportMode(options);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

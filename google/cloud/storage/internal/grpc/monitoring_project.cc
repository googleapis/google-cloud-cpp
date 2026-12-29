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

#include "google/cloud/storage/internal/grpc/monitoring_project.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/internal/unified_rest_credentials.h"
#include "google/cloud/status_or.h"
#include <opentelemetry/nostd/variant.h>
#include <opentelemetry/semconv/incubating/cloud_attributes.h>
#include <memory>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

std::optional<Project> MonitoringProject(
    opentelemetry::sdk::resource::Resource const& resource,
    Options const& options) {
  auto project = MonitoringProject(resource);
  if (project) return project;
  project = MonitoringProject(options);
  if (project) return project;
  auto const& credentials = options.get<UnifiedCredentialsOption>();
  if (!credentials) return std::nullopt;
  return MonitoringProject(*credentials);
}

std::optional<Project> MonitoringProject(Credentials const& credentials) {
  std::shared_ptr<oauth2_internal::Credentials> const rest_credentials =
      google::cloud::rest_internal::MapCredentials(credentials);
  return MonitoringProject(*rest_credentials);
}

std::optional<Project> MonitoringProject(
    oauth2_internal::Credentials const& credentials) {
  StatusOr<std::string> project_id = credentials.project_id();
  if (!project_id || project_id->empty()) return std::nullopt;
  return Project(*std::move(project_id));
}

std::optional<Project> MonitoringProject(
    opentelemetry::sdk::resource::Resource const& resource) {
  namespace sc = ::opentelemetry::semconv;
  auto const& attributes = resource.GetAttributes();
  auto l = attributes.find(sc::cloud::kCloudProvider);
  if (l == attributes.end()) return std::nullopt;
  std::string const* const provider =
      opentelemetry::nostd::get_if<std::string>(&l->second);
  if (provider == nullptr || *provider != "gcp") return std::nullopt;
  l = attributes.find(sc::cloud::kCloudAccountId);
  if (l == attributes.end()) return std::nullopt;
  std::string const* const account_id =
      opentelemetry::nostd::get_if<std::string>(&l->second);
  if (account_id == nullptr || account_id->empty()) return std::nullopt;
  return Project(*account_id);
}

std::optional<Project> MonitoringProject(Options const& options) {
  if (!options.has<storage::ProjectIdOption>()) return std::nullopt;
  auto project_id = options.get<storage::ProjectIdOption>();
  if (project_id.empty()) return std::nullopt;
  return Project(std::move(project_id));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

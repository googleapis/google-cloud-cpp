// Copyright 2023 Google LLC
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

#include "google/cloud/storage/internal/generic_stub_factory.h"
#include "google/cloud/storage/internal/attempt_metrics.h"
#include "google/cloud/storage/internal/attempt_timing_metrics.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/http_attempt_timing_metrics.h"
#include "google/cloud/storage/internal/logging_stub.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/network_metrics.h"
#include "google/cloud/storage/internal/rest/metrics_rest_client.h"
#include "google/cloud/storage/internal/rest/stub.h"
#include "google/cloud/storage/internal/server_unreached_metrics.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/internal/algorithm.h"
#include "google/cloud/internal/rest_client.h"
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <memory>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

bool RequiresLogging(Options const& opts) {
  using ::google::cloud::internal::Contains;
  auto const& tracing_components = opts.get<LoggingComponentsOption>();
  return Contains(tracing_components, "raw-client") ||
         Contains(tracing_components, "rpc");
}

std::unique_ptr<GenericStub> DecorateStub(bool logging,
                                          std::unique_ptr<GenericStub> stub) {
  if (logging) {
    stub = std::make_unique<storage::internal::LoggingStub>(std::move(stub));
  }
  return stub;
}

}  // namespace

std::unique_ptr<GenericStub> DecorateStub(Options const& opts,
                                          std::unique_ptr<GenericStub> stub) {
  return DecorateStub(RequiresLogging(opts), std::move(stub));
}

std::unique_ptr<GenericStub> MakeDefaultStorageStub(Options opts) {
  bool const logging = RequiresLogging(opts);
  bool const standard_enabled =
      opts.get<storage_experimental::EnableOTelMetricsOption>();
  bool const debug_enabled =
      opts.get<storage_experimental::EnableOTelDebugMetricsOption>();
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      provider;
  if (standard_enabled || debug_enabled) {
    // Resolve the provider once so standard and debug recorders share the same
    // snapshot even under concurrent `Provider::SetMeterProvider()`.
    provider = opts.has<OTelMeterProviderOption>()
                   ? opts.get<OTelMeterProviderOption>()
                   : opentelemetry::metrics::Provider::GetMeterProvider();
  }
  opts.unset<OTelMeterProviderOption>();
  opts.unset<StandardOperationMetricsOption>();
  if (!provider) {
    return DecorateStub(logging, std::make_unique<storage::internal::RestStub>(
                                     std::move(opts)));
  }
  using storage::internal::RestStub;
  std::string const endpoint = RestStub::ResolveRestEndpoint(opts);
  std::string const server_address = NormalizeServerAddress(endpoint);
  RestAttemptMetricsConfig config;
  if (standard_enabled) {
    config.attempt_metrics =
        std::make_shared<AttemptMetrics>(provider, server_address);
    config.attempt_timing_metrics =
        std::make_shared<AttemptTimingMetrics>(provider, server_address);
    config.http_attempt_timing_metrics =
        std::make_shared<HttpAttemptTimingMetrics>(provider, server_address);
    config.server_unreached_metrics =
        std::make_shared<ServerUnreachedMetrics>(provider, server_address);
  }
  std::shared_ptr<DebugRequestMetrics> debug_metrics;
  if (debug_enabled) {
    // REST debug wiring currently emits HTTP network timings (`NetworkMetrics`)
    // and HTTP stall durations (`DebugRequestMetrics` on `RestStub`).
    // `request.active` and `auth.credential_refresh.duration` are wired in
    // follow-ups; `network.io` and `server.duration` have no REST emitters yet.
    config.network_metrics =
        std::make_shared<NetworkMetrics>(provider, server_address);
    debug_metrics =
        std::make_shared<DebugRequestMetrics>(provider, server_address);
  }
  // Wrap the pooled RestClient directly (note: `TracingRestClient` lives
  // inside `MakePooledRestClient()`, so HTTP attempt exemplars attach to the
  // enclosing operation span unless `MakePooledRestClient()` exposes an inner
  // hook or this function builds `CurlRestClient` and `MakeTracingRestClient`
  // directly).
  std::shared_ptr<rest_internal::RestClient> storage_client =
      MakeMetricsRestClient(
          rest_internal::MakePooledRestClient(
              endpoint, RestStub::ResolveStorageAuthority(opts)),
          std::move(config));
  std::shared_ptr<rest_internal::RestClient> iam_client =
      rest_internal::MakePooledRestClient(
          RestStub::ResolveIamEndpoint(opts),
          RestStub::MakeIamRestClientOptions(opts));
  return DecorateStub(logging,
                      std::make_unique<RestStub>(
                          std::move(opts), std::move(storage_client),
                          std::move(iam_client), std::move(debug_metrics)));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

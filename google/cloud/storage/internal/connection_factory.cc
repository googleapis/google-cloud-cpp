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

#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/connection_impl.h"
#include "google/cloud/storage/internal/generic_stub_adapter.h"
#include "google/cloud/storage/internal/generic_stub_factory.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/metrics_connection.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/internal/rest/stub.h"
#include "google/cloud/storage/internal/tracing_connection.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/internal/opentelemetry.h"
#include <opentelemetry/metrics/provider.h>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
ResolveStandardMeterProvider(Options const& opts) {
  if (!opts.get<storage_experimental::EnableOTelMetricsOption>()) return {};
  if (opts.has<OTelMeterProviderOption>()) {
    return opts.get<OTelMeterProviderOption>();
  }
  return opentelemetry::metrics::Provider::GetMeterProvider();
}

StandardOperationMetrics MakeStandardOperationMetrics(
    Options const& opts, std::string_view rpc_system,
    std::string_view endpoint) {
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      provider = ResolveStandardMeterProvider(opts);
  if (!provider) return {};
  std::string server_address = NormalizeServerAddress(endpoint);
  StandardOperationMetrics result;
  result.operation_metrics = std::make_shared<OperationMetrics>(
      provider, server_address, std::string(rpc_system));
  result.payload_metrics = std::make_shared<PayloadMetrics>(
      provider, std::move(server_address), std::string(rpc_system));
  return result;
}

std::shared_ptr<storage::internal::StorageConnection> DecorateConnection(
    Options const& opts,
    std::shared_ptr<storage::internal::StorageConnection> connection) {
  auto stub = MakeGenericStubAdapter(std::move(connection));
  return MakeStorageConnection(opts, std::move(stub));
}

std::shared_ptr<storage::internal::StorageConnection> MakeStorageConnection(
    Options const& opts, std::unique_ptr<storage_internal::GenericStub> stub,
    TracingConnection::AsyncRunner runner) {
  std::shared_ptr<storage::internal::StorageConnection> connection =
      storage::internal::StorageConnectionImpl::Create(std::move(stub), opts);
  if (opts.get<storage_experimental::EnableOTelMetricsOption>() &&
      opts.has<StandardOperationMetricsOption>()) {
    // Place `MetricsConnection` inside `TracingConnection` so histograms
    // capture the active operation span as an exemplar; `TracingConnection`'s
    // background enrichment fetches set `SuppressOperationMetricsOption`.
    StandardOperationMetrics const& metrics =
        opts.get<StandardOperationMetricsOption>();
    connection =
        MakeMetricsConnection(std::move(connection), metrics.operation_metrics,
                              metrics.payload_metrics);
  }
  if (google::cloud::internal::TracingEnabled(opts)) {
    connection = storage_internal::MakeTracingClient(std::move(connection),
                                                     std::move(runner));
  }
  return connection;
}

std::shared_ptr<storage::internal::StorageConnection> MakeStorageConnection(
    Options const& opts) {
  if (!opts.get<storage_experimental::EnableOTelMetricsOption>()) {
    return MakeStorageConnection(opts, MakeDefaultStorageStub(opts));
  }
  Options effective = opts;
  if (!effective.has<OTelMeterProviderOption>()) {
    // Snapshot the global provider once (even if null) so operation and attempt
    // recorders share the same provider under concurrent `SetMeterProvider()`.
    effective.set<OTelMeterProviderOption>(
        ResolveStandardMeterProvider(effective));
  }
  if (!effective.has<StandardOperationMetricsOption>()) {
    std::string const endpoint =
        storage::internal::RestStub::ResolveRestEndpoint(effective);
    StandardOperationMetrics metrics =
        MakeStandardOperationMetrics(effective, "http", endpoint);
    if (metrics.operation_metrics) {
      effective.set<StandardOperationMetricsOption>(std::move(metrics));
    }
  }
  return MakeStorageConnection(effective, MakeDefaultStorageStub(effective));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

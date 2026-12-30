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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_CONNECTION_FACTORY_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_CONNECTION_FACTORY_H

#include "google/cloud/storage/internal/storage_connection.h"
#include "google/cloud/storage/internal/tracing_connection.h"
#include "google/cloud/options.h"
#include "google/cloud/version.h"
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <memory>
#include <string_view>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
class GenericStub;
class OperationMetrics;
class PayloadMetrics;

/// Internal option allowing callers (such as the gRPC plugin or unit tests) to
/// inject the OpenTelemetry `MeterProvider` used when
/// `storage_experimental::EnableOTelMetricsOption` or
/// `storage_experimental::EnableOTelDebugMetricsOption` is enabled.
struct OTelMeterProviderOption {
  using Type =
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>;
};

/// Internal bundle of operation- and payload-scoped Standard OpenTelemetry
/// metrics recorders attached to `StorageConnection::options()` so `Client`
/// helpers (such as `WriteObject()` and `ObjectRewriter`) share the
/// connection's recorders without changing public layouts.
struct StandardOperationMetrics {
  std::shared_ptr<OperationMetrics> operation_metrics;
  std::shared_ptr<PayloadMetrics> payload_metrics;
};

/// Internal option carrying `StandardOperationMetrics` for a connection.
struct StandardOperationMetricsOption {
  using Type = StandardOperationMetrics;
};

/// Returns the `MeterProvider` for OpenTelemetry Storage metrics under @p opts,
/// or null when both `storage_experimental::EnableOTelMetricsOption` and
/// `storage_experimental::EnableOTelDebugMetricsOption` are false, or when an
/// explicitly injected `OTelMeterProviderOption` is null. Falls back to the
/// global OpenTelemetry `Provider::GetMeterProvider()` when no
/// `OTelMeterProviderOption` is set.
opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
ResolveOTelMeterProvider(Options const& opts);

/// Constructs `OperationMetrics` and `PayloadMetrics` for @p rpc_system and
/// @p endpoint when `storage_experimental::EnableOTelMetricsOption` is true
/// and `ResolveOTelMeterProvider(opts)` is non-null.
StandardOperationMetrics MakeStandardOperationMetrics(
    Options const& opts, std::string_view rpc_system,
    std::string_view endpoint);

/**
 * Applies all the decorators configured in @p opts to @p connection.
 *
 * Some existing tests in the storage library (and possibly in customer code),
 * depend on creating a mock connection and then applying all the decorators.
 */
std::shared_ptr<storage::internal::StorageConnection> DecorateConnection(
    Options const& opts,
    std::shared_ptr<storage::internal::StorageConnection> connection);

/**
 * Creates a storage connection object.
 *
 * In most libraries we have no need for such a factory function. Storage has
 * the GCS+gRPC plugin. This plugin needs to create its own stubs and then
 * wrap them with all the decorators, including the `*Connection`. We also want
 * to make the plugin compile-time and link-time optional, so we cannot simply
 * initialize this stub in the usual `MakeStorageConnection(Options)` function.
 *
 * Note: `MetricsConnection` is inserted by this overload only when
 * `EnableOTelMetricsOption` is true and `StandardOperationMetricsOption` is
 * already populated on @p opts.
 */
std::shared_ptr<storage::internal::StorageConnection> MakeStorageConnection(
    Options const& opts, std::unique_ptr<GenericStub> stub,
    TracingConnection::AsyncRunner runner = {});

/// Creates a fully configured connection for the storage service.
std::shared_ptr<storage::internal::StorageConnection> MakeStorageConnection(
    Options const& opts);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_CONNECTION_FACTORY_H

// Copyright 2022 Google LLC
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

#include "google/cloud/storage/internal/storage_stub_factory.h"
#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/attempt_metrics.h"
#include "google/cloud/storage/internal/attempt_timing_metrics.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/grpc/channel_metrics.h"
#include "google/cloud/storage/internal/grpc/channel_telemetry.h"
#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/internal/metrics_attributes.h"
#include "google/cloud/storage/internal/server_unreached_metrics.h"
#include "google/cloud/storage/internal/storage_auth_decorator.h"
#include "google/cloud/storage/internal/storage_logging_decorator.h"
#include "google/cloud/storage/internal/storage_metadata_decorator.h"
#include "google/cloud/storage/internal/storage_round_robin_decorator.h"
#include "google/cloud/storage/internal/storage_tracing_stub.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/algorithm.h"
#include "google/cloud/internal/api_client_header.h"
#include "google/cloud/internal/completion_queue_impl.h"
#include "google/cloud/internal/opentelemetry.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/log.h"
#include "absl/strings/match.h"
#include <grpcpp/grpcpp.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

std::shared_ptr<grpc::Channel> CreateGrpcChannel(
    google::cloud::internal::GrpcAuthenticationStrategy& auth,
    Options const& options, int channel_id) {
  auto args = internal::MakeChannelArguments(options);
  // Use a local subchannel pool to avoid contention in gRPC.
  args.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
  // Use separate sockets for each channel. This is redundant since we also set
  // `GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL`, but it is harmless.
  args.SetInt(GRPC_ARG_CHANNEL_ID, channel_id);

  // Disable queries. GCS+gRPC does not use a load-balancer (such as `grpclb`)
  // that requires server queries. Disabling the server queries is, therefore,
  // harmless. Furthermore, it avoids triggering any latent bugs in the code
  // to send and/or receive those queries.
  args.SetInt(GRPC_ARG_DNS_ENABLE_SRV_QUERIES, 0);

  // This is needed to filter GCS+gRPC metrics based on the authority field.
  if (options.has<AuthorityOption>()) {
    args.SetString(GRPC_ARG_DEFAULT_AUTHORITY, options.get<AuthorityOption>());
  }

  return auth.CreateChannel(options.get<EndpointOption>(), std::move(args));
}

constexpr std::string_view kHttpsScheme = "https://";
constexpr std::string_view kHttpScheme = "http://";
constexpr std::string_view kIamCredentialsHost =
    "iamcredentials.googleapis.com";

// Returns the authority of an `http://` or `https://` URL: the text between
// the scheme and the first `/`, `?`, or `#`. Returns any other value unchanged.
std::string_view UrlAuthority(std::string_view endpoint) {
  for (std::string_view const scheme : {kHttpsScheme, kHttpScheme}) {
    if (!absl::StartsWithIgnoreCase(endpoint, scheme)) continue;
    endpoint.remove_prefix(scheme.size());
    return endpoint.substr(0, endpoint.find_first_of("/?#"));
  }
  return endpoint;
}

// `IamEndpointOption` defaults to a REST URL, such as
// "https://iamcredentials.googleapis.com/v1", while the IAM Credentials channel
// needs a gRPC target. Returns the authority (typically `host[:port]`) of an
// `http://` or `https://` URL. Any other value is returned unchanged, so
// applications can also set a gRPC target such as
// "dns:///iam.example.com:443".
//
// A host under `googleapis.com` yields the IAM Credentials host. By default,
// REST sends `Host: iamcredentials.googleapis.com` to such an endpoint (see
// `RestStub::ResolveIamAuthority()`). This channel has no separate authority,
// so it connects to that name.
std::string NormalizeIamGrpcEndpoint(std::string_view iam_endpoint) {
  std::string_view const target = UrlAuthority(iam_endpoint);
  std::optional<std::string_view> const host =
      google::cloud::internal::ExtractValidatedAuthorityHost(target);
  if (host.has_value() && google::cloud::internal::IsGoogleapisHost(*host)) {
    return std::string(kIamCredentialsHost);
  }
  return std::string(target);
}

}  // namespace

std::pair<std::vector<std::shared_ptr<grpc::Channel>>,
          std::shared_ptr<StorageStub>>
CreateDecoratedStubs(google::cloud::CompletionQueue cq, Options const& options,
                     BaseStorageStubFactory const& base_factory) {
  LogChannelConfiguration(options);
  auto auth = google::cloud::internal::CreateAuthenticationStrategy(
      std::move(cq), options);

  std::vector<std::shared_ptr<grpc::Channel>> channels(
      (std::max)(1, options.get<GrpcNumChannelsOption>()));
  int id = 0;
  std::generate(channels.begin(), channels.end(),
                [&] { return CreateGrpcChannel(*auth, options, id++); });
  std::vector<std::shared_ptr<StorageStub>> children(channels.size());
  std::transform(channels.begin(), channels.end(), children.begin(),
                 base_factory);

  std::shared_ptr<StorageStub> stub =
      std::make_shared<StorageRoundRobin>(std::move(children));
  if (auth->RequiresConfigureContext()) {
    stub = std::make_shared<StorageAuth>(std::move(auth), std::move(stub));
  }
  stub = std::make_shared<StorageMetadata>(
      std::move(stub), std::multimap<std::string, std::string>{},
      internal::HandCraftedLibClientHeader());
  if (google::cloud::internal::Contains(options.get<LoggingComponentsOption>(),
                                        "rpc")) {
    GCP_LOG(INFO) << "Enabled logging for gRPC calls";
    stub = std::make_shared<StorageLogging>(
        std::move(stub), options.get<GrpcTracingOptionsOption>(),
        options.get<LoggingComponentsOption>());
  }
  if (options.get<storage_experimental::EnableOTelMetricsOption>() &&
      options.has<OTelMeterProviderOption>() &&
      options.get<OTelMeterProviderOption>()) {
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
        provider = options.get<OTelMeterProviderOption>();
    // Place `StorageMetricsStub` inside `StorageTracingStub` so per-attempt
    // histograms capture the active RPC span as an exemplar.
    std::string const server_address =
        NormalizeServerAddress(options.get<EndpointOption>());
    GrpcAttemptMetricsConfig config;
    config.attempt_metrics =
        std::make_shared<AttemptMetrics>(provider, server_address);
    config.attempt_timing_metrics =
        std::make_shared<AttemptTimingMetrics>(provider, server_address);
    config.server_unreached_metrics =
        std::make_shared<ServerUnreachedMetrics>(provider, server_address);
    stub = MakeStorageMetricsStub(std::move(stub), std::move(config));
  }
  if (internal::TracingEnabled(options)) {
    stub = MakeStorageTracingStub(std::move(stub));
  }
  return std::make_pair(std::move(channels), std::move(stub));
}

std::pair<std::shared_ptr<GrpcChannelRefresh>, std::shared_ptr<StorageStub>>
CreateStorageStub(google::cloud::CompletionQueue cq, Options const& options) {
  std::chrono::steady_clock::time_point const start =
      std::chrono::steady_clock::now();
  auto p =
      CreateDecoratedStubs(cq, options, [](std::shared_ptr<grpc::Channel> c) {
        return std::make_shared<DefaultStorageStub>(
            google::storage::v2::Storage::NewStub(std::move(c)));
      });
  auto refresh = std::make_shared<GrpcChannelRefresh>(std::move(p.first));
  // Like `GrpcChannelRefresh`, hold the completion queue weakly. If nothing
  // else owns it, nobody would drain the operations scheduled on it, and gRPC
  // asserts when such a queue is destroyed with operations still pending.
  std::weak_ptr<google::cloud::internal::CompletionQueueImpl> const wcq =
      google::cloud::internal::GetCompletionQueueImpl(cq);
  refresh->StartRefreshLoop(std::move(cq));
  if (std::shared_ptr<google::cloud::internal::CompletionQueueImpl> impl =
          wcq.lock()) {
    (void)StartChannelTelemetry(
        google::cloud::CompletionQueue(std::move(impl)), refresh->channels(),
        DetectTransportType(options.get<EndpointOption>()), start,
        kDefaultChannelReadyTimeout, MakeChannelMetricsCallback(options));
  }
  return std::make_pair(std::move(refresh), std::move(p.second));
}

Options MakeStorageIamCredentialsOptions(Options options) {
  Options iam_options =
      google::cloud::internal::MakeMinimalIamCredentialsOptions(
          std::move(options));
  if (iam_options.has<storage::IamEndpointOption>()) {
    std::string endpoint =
        NormalizeIamGrpcEndpoint(iam_options.get<storage::IamEndpointOption>());
    iam_options.set<EndpointOption>(std::move(endpoint));
  }
  return iam_options;
}

std::shared_ptr<google::cloud::internal::MinimalIamCredentialsStub>
CreateStorageIamStub(google::cloud::CompletionQueue cq,
                     Options const& options) {
  // Create the authentication strategy from the IAM options as well. They
  // omit settings, such as `GrpcComputeEngineUseGoogleDefaultOption`, that only
  // apply to the Cloud Storage endpoint.
  Options const iam_options = MakeStorageIamCredentialsOptions(options);
  std::shared_ptr<google::cloud::internal::GrpcAuthenticationStrategy> auth =
      google::cloud::internal::CreateAuthenticationStrategy(std::move(cq),
                                                            iam_options);
  return google::cloud::internal::MakeMinimalIamCredentialsStub(std::move(auth),
                                                                iam_options);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

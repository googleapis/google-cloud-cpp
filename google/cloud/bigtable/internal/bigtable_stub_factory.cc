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

#include "google/cloud/bigtable/internal/bigtable_stub_factory.h"
#include "google/cloud/bigtable/internal/bigtable_auth_decorator.h"
#include "google/cloud/bigtable/internal/bigtable_channel_refresh.h"
#include "google/cloud/bigtable/internal/bigtable_logging_decorator.h"
#include "google/cloud/bigtable/internal/bigtable_metadata_decorator.h"
#include "google/cloud/bigtable/internal/bigtable_random_two_least_used_decorator.h"
#include "google/cloud/bigtable/internal/bigtable_round_robin_decorator.h"
#include "google/cloud/bigtable/internal/bigtable_tracing_stub.h"
#include "google/cloud/bigtable/internal/connection_refresh_state.h"
#include "google/cloud/bigtable/internal/defaults.h"
#include "google/cloud/bigtable/internal/operation_context.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/algorithm.h"
#include "google/cloud/internal/api_client_header.h"
#include "google/cloud/internal/base64_transforms.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/opentelemetry.h"
#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/log.h"
#include "google/bigtable/v2/feature_flags.pb.h"
#include <grpcpp/grpcpp.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

auto constexpr kDefaultPrimingTimeout =
    std::chrono::milliseconds(std::chrono::seconds(10));

std::chrono::milliseconds PrimingTimeout(Options const& options,
                                         bool is_speculative) {
  if (is_speculative && bigtable::internal::IsDirectPath(options) &&
      options.has<bigtable::experimental::DirectPathProbeTimeoutOption>()) {
    std::chrono::milliseconds const probe_timeout =
        options.get<bigtable::experimental::DirectPathProbeTimeoutOption>();
    if (probe_timeout > std::chrono::milliseconds::zero()) {
      return (std::min)(probe_timeout, kDefaultPrimingTimeout);
    }
  }
  return kDefaultPrimingTimeout;
}

std::shared_ptr<grpc::Channel> CreateGrpcChannel(
    internal::GrpcAuthenticationStrategy& auth, Options const& options,
    int channel_id) {
  auto args = internal::MakeChannelArguments(options);
  args.SetInt("grpc.channel_id", channel_id);
  return auth.CreateChannel(options.get<EndpointOption>(), std::move(args));
}

std::string CreateFeaturesMetadata(bool is_direct_path) {
  google::bigtable::v2::FeatureFlags proto;
  proto.set_reverse_scans(true);
  proto.set_last_scanned_row_responses(true);
  proto.set_mutate_rows_rate_limit(true);
  proto.set_mutate_rows_rate_limit2(true);
  proto.set_routing_cookie(true);
  proto.set_retry_info(true);
  proto.set_peer_info(true);
  if (is_direct_path) {
    proto.set_traffic_director_enabled(true);
    proto.set_direct_access_requested(true);
  }
  return internal::UrlsafeBase64EncodeWithPadding(proto.SerializeAsString());
}

std::string const& FeaturesMetadata(Options const& options) {
  if (bigtable::internal::IsDirectPath(options)) {
    static auto const* const kDirectPathFeatures =
        new std::string(CreateFeaturesMetadata(true));
    return *kDirectPathFeatures;
  }
  static auto const* const kFeatures =
      new std::string(CreateFeaturesMetadata(false));
  return *kFeatures;
}

std::shared_ptr<BigtableStub> ApplyAuthAndMetadataDecorators(
    std::shared_ptr<internal::GrpcAuthenticationStrategy> auth,
    bool requires_configure_context, std::shared_ptr<BigtableStub> stub,
    Options const& options) {
  if (requires_configure_context) {
    stub = std::make_shared<BigtableAuth>(std::move(auth), std::move(stub));
  }
  return std::make_shared<BigtableMetadata>(
      std::move(stub),
      std::multimap<std::string, std::string>{
          {"bigtable-features", FeaturesMetadata(options)}},
      internal::HandCraftedLibClientHeader());
}

std::shared_ptr<BigtableStub> ApplyCommonDecorators(
    std::shared_ptr<internal::GrpcAuthenticationStrategy> auth,
    bool requires_configure_context, std::shared_ptr<BigtableStub> stub,
    Options const& options) {
  stub = ApplyAuthAndMetadataDecorators(
      std::move(auth), requires_configure_context, std::move(stub), options);
  if (internal::Contains(options.get<LoggingComponentsOption>(), "rpc")) {
    GCP_LOG(INFO) << "Enabled logging for gRPC calls";
    stub = std::make_shared<BigtableLogging>(
        std::move(stub), options.get<GrpcTracingOptionsOption>(),
        options.get<LoggingComponentsOption>());
  }
  if (internal::TracingEnabled(options)) {
    stub = MakeBigtableTracingStub(std::move(stub));
  }
  return stub;
}

std::function<void(Status const&)> MakeConnectionStatusFn(
    std::weak_ptr<ChannelUsage<BigtableStub>> weak) {
  return [weak = std::move(weak)](Status const& s) {
    if (auto self = weak.lock()) {
      self->set_last_refresh_status(s);
    }
    if (!s.ok()) {
      if (ChannelUsage<BigtableStub>::IsSuccessfulRefreshStatus(s)) {
        GCP_LOG(WARNING)
            << "Connection refreshed; treating received Status as non-error: "
            << s;
      } else {
        GCP_LOG(WARNING) << "Failed to refresh connection. Error: " << s;
      }
    }
  };
}

Status PrimeChannelSynchronously(BigtableStub& refresh_stub,
                                 Options const& options,
                                 std::string_view target_instance,
                                 PrimingCancellationToken* token) {
  auto client_context = std::make_shared<grpc::ClientContext>();
  internal::ConfigureContext(*client_context, options);
  client_context->set_deadline(
      std::chrono::system_clock::now() +
      PrimingTimeout(options, /*is_speculative=*/token != nullptr));
  if (token != nullptr && !token->RegisterContext(client_context)) {
    return internal::CancelledError("Speculative priming cancelled",
                                    GCP_ERROR_INFO());
  }
  google::bigtable::v2::PingAndWarmRequest request;
  request.set_name(std::string{target_instance});
  if (options.has<bigtable::AppProfileIdOption>()) {
    request.set_app_profile_id(options.get<bigtable::AppProfileIdOption>());
  }
  OperationContext op_ctx;
  StatusOr<google::bigtable::v2::PingAndWarmResponse> response =
      refresh_stub.PingAndWarm(*client_context, options, request, op_ctx);
  if (token != nullptr) token->ClearContext();
  return response.status();
}

std::shared_ptr<BigtableStub> CreateBigtableStubRandomTwoLeastUsedImpl(
    std::shared_ptr<internal::GrpcAuthenticationStrategy> auth,
    bool requires_configure_context,
    std::shared_ptr<internal::CompletionQueueImpl> cq_impl,
    std::string_view instance_name, StubManager::Priming priming,
    Options const& options, BaseBigtableStubFactory stub_factory,
    std::shared_ptr<ConnectionRefreshState> refresh_state) {
  std::shared_ptr<PrimingCancellationToken> const& cancel_token =
      options.get<PrimingCancellationTokenOption>();
  Options runtime_options = options;
  runtime_options.unset<PrimingCancellationTokenOption>();
  internal::ImmutableOptions immutable_options =
      internal::MakeImmutableOptions(std::move(runtime_options));
  auto create_channel_usage =
      [stub_factory = std::move(stub_factory), cq_impl, refresh_state,
       auth = std::move(auth), requires_configure_context,
       immutable_options = std::move(immutable_options)](
          std::uint32_t id, std::string_view target_instance,
          StubManager::Priming target_priming, PrimingCancellationToken* token)
      -> StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>> {
    if (token != nullptr && token->IsCancelled()) {
      return internal::CancelledError("Speculative priming cancelled",
                                      GCP_ERROR_INFO());
    }
    auto wrapper = std::make_shared<ChannelUsage<BigtableStub>>();
    std::shared_ptr<grpc::Channel> channel =
        CreateGrpcChannel(*auth, *immutable_options, id);
    std::shared_ptr<BigtableStub> stub = stub_factory(std::move(channel));
    bool const needs_priming =
        target_priming == StubManager::Priming::kSynchronousPriming;
    bool const refresh_enabled = refresh_state && refresh_state->enabled();
    std::shared_ptr<BigtableStub> refresh_stub;
    if (needs_priming || refresh_enabled) {
      refresh_stub = ApplyAuthAndMetadataDecorators(
          auth, requires_configure_context, stub, *immutable_options);
    }
    if (needs_priming) {
      Status status = PrimeChannelSynchronously(
          *refresh_stub, *immutable_options, target_instance, token);
      if (!ChannelUsage<BigtableStub>::IsSuccessfulRefreshStatus(status)) {
        return status;
      }
      wrapper->set_last_refresh_status(std::move(status));
    }

    wrapper->set_stub(std::move(stub));
    if (refresh_enabled) {
      wrapper->set_refresh_stub(refresh_stub);
      ScheduleStubRefresh(cq_impl, refresh_state, refresh_stub,
                          immutable_options, std::string{target_instance},
                          MakeConnectionStatusFn(wrapper->MakeWeak()));
    }
    return wrapper;
  };

  std::vector<std::shared_ptr<ChannelUsage<BigtableStub>>> children;
  children.reserve(static_cast<std::size_t>(
      (std::max)(1, options.get<GrpcNumChannelsOption>())));
  std::uint32_t id = 0;
  for (std::size_t i = 0; i < children.capacity(); ++i) {
    if (cancel_token != nullptr && cancel_token->IsCancelled()) break;
    StatusOr<std::shared_ptr<ChannelUsage<BigtableStub>>> stub =
        create_channel_usage(id++, instance_name, priming, cancel_token.get());
    if (stub.ok()) {
      children.push_back(*std::move(stub));
    }
  }

  auto refreshing_channel_stub_factory =
      [create_channel_usage = std::move(create_channel_usage)](
          std::uint32_t channel_id, std::string_view target_instance,
          StubManager::Priming target_priming) {
        return create_channel_usage(channel_id, target_instance, target_priming,
                                    nullptr);
      };

  return std::make_shared<BigtableRandomTwoLeastUsed>(
      DynamicChannelPool<BigtableStub>::Create(
          std::string{instance_name}, CompletionQueue(std::move(cq_impl)),
          std::move(children), std::move(refresh_state),
          std::move(refreshing_channel_stub_factory),
          options.get<
              bigtable::experimental::DynamicChannelPoolSizingPolicyOption>(),
          bigtable::internal::IsDirectPath(options)
              ? TransportType::kDirectPath
              : TransportType::kCloudPath));
}
}  // namespace

std::shared_ptr<BigtableStub> CreateBigtableStubRoundRobin(
    Options const& options, std::function<std::shared_ptr<BigtableStub>(int)>
                                refreshing_channel_stub_factory) {
  std::vector<std::shared_ptr<BigtableStub>> children(
      (std::max)(1, options.get<GrpcNumChannelsOption>()));
  int id = 0;
  std::generate(children.begin(), children.end(),
                [&id, &refreshing_channel_stub_factory] {
                  return refreshing_channel_stub_factory(id++);
                });
  return std::make_shared<BigtableRoundRobin>(std::move(children));
}

std::shared_ptr<BigtableStub> CreateBigtableStubRandomTwoLeastUsed(
    std::shared_ptr<internal::GrpcAuthenticationStrategy> auth,
    std::shared_ptr<internal::CompletionQueueImpl> cq_impl,
    std::string_view instance_name, StubManager::Priming priming,
    Options const& options, BaseBigtableStubFactory stub_factory,
    std::shared_ptr<ConnectionRefreshState> refresh_state) {
  bool const requires_configure_context = auth->RequiresConfigureContext();
  return CreateBigtableStubRandomTwoLeastUsedImpl(
      std::move(auth), requires_configure_context, std::move(cq_impl),
      instance_name, priming, options, std::move(stub_factory),
      std::move(refresh_state));
}

std::shared_ptr<BigtableStub> CreateDecoratedStubs(
    std::shared_ptr<internal::GrpcAuthenticationStrategy> auth,
    CompletionQueue const& cq, std::string_view instance_name,
    StubManager::Priming priming, Options const& options,
    BaseBigtableStubFactory const& stub_factory) {
  auto cq_impl = internal::GetCompletionQueueImpl(cq);
  auto refresh = std::make_shared<ConnectionRefreshState>(
      cq_impl, options.get<bigtable::MinConnectionRefreshOption>(),
      options.get<bigtable::MaxConnectionRefreshOption>());
  bool const requires_configure_context = auth->RequiresConfigureContext();
  std::shared_ptr<BigtableStub> stub = CreateBigtableStubRandomTwoLeastUsedImpl(
      auth, requires_configure_context, std::move(cq_impl), instance_name,
      priming, options, stub_factory, std::move(refresh));
  return ApplyCommonDecorators(std::move(auth), requires_configure_context,
                               std::move(stub), options);
}

std::shared_ptr<BigtableStub> CreateDecoratedStubs(
    std::shared_ptr<internal::GrpcAuthenticationStrategy> auth,
    CompletionQueue const& cq, Options const& options,
    BaseBigtableStubFactory const& stub_factory) {
  auto cq_impl = internal::GetCompletionQueueImpl(cq);
  auto refresh = std::make_shared<ConnectionRefreshState>(
      cq_impl, options.get<bigtable::MinConnectionRefreshOption>(),
      options.get<bigtable::MaxConnectionRefreshOption>());
  // Cannot use Dynamic Channel Pool as it requires affinity.
  auto refreshing_channel_stub_factory = [stub_factory, cq_impl, refresh, &auth,
                                          options](int id) {
    auto channel = CreateGrpcChannel(*auth, options, id);
    if (refresh->enabled()) ScheduleChannelRefresh(cq_impl, refresh, channel);
    return stub_factory(std::move(channel));
  };
  auto stub = CreateBigtableStubRoundRobin(
      options, std::move(refreshing_channel_stub_factory));
  if (refresh->enabled()) {
    stub = std::make_shared<BigtableChannelRefresh>(std::move(stub),
                                                    std::move(refresh));
  }
  bool const requires_configure_context = auth->RequiresConfigureContext();
  return ApplyCommonDecorators(std::move(auth), requires_configure_context,
                               std::move(stub), options);
}

absl::flat_hash_map<std::string, std::shared_ptr<BigtableStub>>
CreateBigtableAffinityStubs(
    std::vector<bigtable::InstanceResource> const& instances,
    StubManager::StubCreationFn const& stub_creation_fn) {
  absl::flat_hash_map<std::string, std::shared_ptr<BigtableStub>>
      affinity_stubs;
  for (auto const& instance : instances) {
    affinity_stubs.insert(std::make_pair(
        instance.FullName(),
        stub_creation_fn(instance.FullName(),
                         StubManager::Priming::kSynchronousPriming)));
  }
  return affinity_stubs;
}

std::shared_ptr<BigtableStub> CreateBigtableStub(
    std::shared_ptr<internal::GrpcAuthenticationStrategy> auth,
    CompletionQueue const& cq, Options const& options) {
  return CreateDecoratedStubs(
      std::move(auth), cq, options, [](std::shared_ptr<grpc::Channel> c) {
        return std::make_shared<DefaultBigtableStub>(
            google::bigtable::v2::Bigtable::NewStub(std::move(c)));
      });
}

std::shared_ptr<BigtableStub> CreateBigtableStub(
    std::shared_ptr<internal::GrpcAuthenticationStrategy> auth,
    CompletionQueue const& cq, std::string_view instance_name,
    StubManager::Priming priming, Options const& options) {
  return CreateDecoratedStubs(
      std::move(auth), cq, instance_name, priming, options,
      [](std::shared_ptr<grpc::Channel> c) {
        return std::make_shared<DefaultBigtableStub>(
            google::bigtable::v2::Bigtable::NewStub(std::move(c)));
      });
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

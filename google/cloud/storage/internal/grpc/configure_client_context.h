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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_CONFIGURE_CLIENT_CONTEXT_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_CONFIGURE_CLIENT_CONTEXT_H

#include "google/cloud/storage/internal/generic_request.h"
#include "google/cloud/storage/internal/object_requests.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/storage/well_known_parameters.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/rest_context.h"
#include "google/cloud/options.h"
#include "google/storage/v2/storage.pb.h"
#include <grpcpp/client_context.h>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

struct RoutingHeaderOptions {
  // The routing token to be included in x-goog-request-params.
  std::string routing_token;
};

/**
 * Copies the headers the connection layer sets on the `RestContext`
 * (idempotency token, client feature mask) into the gRPC `ClientContext`.
 *
 * Only an explicit allowlist of headers is forwarded; the `RestContext` may
 * carry headers that are meaningful to the REST transport alone.
 */
void ApplyRestContextHeaders(grpc::ClientContext& ctx,
                             rest_internal::RestContext const& context);

/// Configures @p ctx using @p token.
void AddIdempotencyToken(grpc::ClientContext& ctx, std::string const& token);

/**
 * Returns the first value of the `x-goog-gcs-idempotency-token` header on
 * @p context when @p otel_metrics_enabled is true and that value is non-empty,
 * or `std::nullopt` otherwise.
 *
 * The returned view references @p context, which must outlive it.
 */
std::optional<std::string_view> AttemptIdempotencyToken(
    bool otel_metrics_enabled, rest_internal::RestContext const& context);

void AttemptIdempotencyToken(bool, rest_internal::RestContext const&&) = delete;

/**
 * Sets `GrpcAttemptIdempotencyTokenOption` on @p options to @p token when
 * @p otel_metrics_enabled is true and @p token is non-empty.
 */
void SetAttemptIdempotencyToken(Options& options, bool otel_metrics_enabled,
                                std::string_view token);

/**
 * Returns a copy of @p options with `GrpcAttemptIdempotencyTokenOption` set to
 * @p token when @p options is non-null, @p otel_metrics_enabled is true, and
 * @p token is non-empty; otherwise returns @p options unchanged without
 * copying.
 */
google::cloud::internal::ImmutableOptions WithAttemptIdempotencyToken(
    google::cloud::internal::ImmutableOptions options,
    bool otel_metrics_enabled, std::string_view token);

/**
 * Sets `storage_internal::kFeaturesHeader` on @p ctx to the encoding of
 * @p mask.
 *
 * Does nothing when @p mask is zero: the header is omitted, not sent empty.
 * This is the gRPC counterpart of the `RestContext` overload declared in
 * `internal/tracked_features.h`.
 */
void AddFeaturesHeader(grpc::ClientContext& ctx, std::uint32_t mask);

template <typename Request>
struct IsStreamingRequest : std::false_type {};

template <>
struct IsStreamingRequest<storage::internal::ReadObjectRangeRequest>
    : std::true_type {};

template <>
struct IsStreamingRequest<storage::internal::InsertObjectMediaRequest>
    : std::true_type {};

template <>
struct IsStreamingRequest<storage::internal::UploadChunkRequest>
    : std::true_type {};

/// Applies the unary RPC deadline from `TransferStallTimeoutOption` to @p ctx
/// if a deadline has not already been set on @p ctx. Returns the applied
/// timeout, or `0s` if no deadline was applied.
inline std::chrono::seconds ApplyUnaryRpcDeadline(grpc::ClientContext& ctx,
                                                  Options const& options) {
  std::chrono::seconds const timeout =
      options.get<storage::TransferStallTimeoutOption>();
  if (timeout > std::chrono::seconds::zero() &&
      ctx.deadline() == std::chrono::system_clock::time_point::max()) {
    ctx.set_deadline(std::chrono::system_clock::now() + timeout);
    return timeout;
  }
  return std::chrono::seconds::zero();
}

template <typename Request>
void ApplyQuotaUserAndFieldMask(grpc::ClientContext& ctx,
                                Request const& request, std::true_type) {
  // The gRPC API has a single field for the `QuotaUser` parameter, while the
  // JSON API has two:
  //    https://cloud.google.com/storage/docs/json_api/v1/parameters#quotaUser
  // Fortunately the semantics are to use `quotaUser` if set, so we can set
  // the `UserIp` value into the `quota_user` field, and overwrite it if
  // `QuotaUser` is also set. A bit bizarre, but at least it is backwards
  // compatible.
  if (request.template HasOption<storage::QuotaUser>()) {
    ctx.AddMetadata("x-goog-quota-user",
                    request.template GetOption<storage::QuotaUser>().value());
  } else if (request.template HasOption<storage::UserIp>()) {
    ctx.AddMetadata("x-goog-quota-user",
                    request.template GetOption<storage::UserIp>().value());
  }

  if (request.template HasOption<storage::Fields>()) {
    ctx.AddMetadata("x-goog-fieldmask",
                    request.template GetOption<storage::Fields>().value());
  }
}

template <typename Request>
void ApplyQuotaUserAndFieldMask(grpc::ClientContext&, Request const&,
                                std::false_type) {}

template <typename Request>
bool HasUserProject(Request const& request, std::true_type) {
  return request.template HasOption<storage::UserProject>();
}

template <typename Request>
bool HasUserProject(Request const&, std::false_type) {
  return false;
}

template <typename Request>
void ApplyUserProject(grpc::ClientContext& ctx, Request const& request,
                      std::true_type) {
  if (request.template HasOption<storage::UserProject>()) {
    ctx.AddMetadata("x-goog-user-project",
                    request.template GetOption<storage::UserProject>().value());
  }
}

template <typename Request>
void ApplyUserProject(grpc::ClientContext&, Request const&, std::false_type) {}

/**
 * Returns a copy of @p options with `UserProjectOption` unset when @p request
 * explicitly sets `storage::UserProject`.
 *
 * Returns `std::nullopt` when either option is absent so callers can avoid
 * copying @p options on the common path.
 */
template <typename Request>
std::optional<Options> OptionsWithoutOverriddenUserProject(
    Options const& options, Request const& request) {
  if (!options.has<UserProjectOption>() ||
      !HasUserProject(request, typename storage::internal::SupportsOption<
                                   Request, storage::UserProject>::type{})) {
    return std::nullopt;
  }
  Options copy = options;
  copy.unset<UserProjectOption>();
  return copy;
}

/**
 * Configure a grpc::ClientContext for a storage request.
 *
 * Inject the request query parameters into the context. The REST API has a
 * number of "standard" query parameters that are not part of the gRPC request
 * body, instead they are sent via metadata headers in the gRPC request. This
 * also maps per-request `storage::UserProject` to `x-goog-user-project`;
 * callers forwarding @p options to `StorageMetadata` should drop an overridden
 * `UserProjectOption` via `OptionsWithoutOverriddenUserProject()` to avoid
 * emitting duplicate headers.
 *
 * For non-streaming requests this also sets a per-attempt deadline from
 * `storage::TransferStallTimeoutOption` (see `ApplyUnaryRpcDeadline()`).
 * Finally, for all requests, it applies any `GrpcSetupOption`; this runs last
 * so applications can override the deadline.
 *
 * Returns the applied `storage::TransferStallTimeoutOption` duration if it set
 * the deadline on @p ctx and `GrpcSetupOption` left it unchanged, or `0s`
 * otherwise.
 *
 * @see https://cloud.google.com/apis/docs/system-parameters
 */
template <typename Request>
std::chrono::seconds ApplyQueryParameters(grpc::ClientContext& ctx,
                                          Options const& options,
                                          Request const& request) {
  using HasStandardParameters =
      std::integral_constant<bool,
                             storage::internal::SupportsOption<
                                 Request, storage::QuotaUser>::type::value &&
                                 storage::internal::SupportsOption<
                                     Request, storage::UserIp>::type::value &&
                                 storage::internal::SupportsOption<
                                     Request, storage::Fields>::type::value>;
  ApplyQuotaUserAndFieldMask(ctx, request, HasStandardParameters{});
  // Keep `UserProject` separate from `HasStandardParameters`: requests such as
  // `MoveObjectRequest` support standard parameters without supporting
  // `storage::UserProject`.
  ApplyUserProject(
      ctx, request,
      typename storage::internal::SupportsOption<Request,
                                                 storage::UserProject>::type{});
  if (!IsStreamingRequest<Request>::value) {
    std::chrono::seconds const applied = ApplyUnaryRpcDeadline(ctx, options);
    std::chrono::system_clock::time_point const after = ctx.deadline();
    internal::ConfigureContext(ctx, options);
    return applied > std::chrono::seconds::zero() && ctx.deadline() == after
               ? applied
               : std::chrono::seconds::zero();
  }
  internal::ConfigureContext(ctx, options);
  return std::chrono::seconds::zero();
}

/**
 * The generated `StorageMetadata` stub can not handle dynamic routing headers
 * for client side streaming. So we manually match and extract the headers in
 * this function.
 */
void ApplyRoutingHeaders(
    grpc::ClientContext& context,
    storage::internal::InsertObjectMediaRequest const& request);

/// @copydoc ApplyRoutingHeaders(grpc::ClientContext&,)
void ApplyRoutingHeaders(grpc::ClientContext& context,
                         google::storage::v2::WriteObjectSpec const& spec,
                         RoutingHeaderOptions const& options = {});

/// @copydoc ApplyRoutingHeaders(grpc::ClientContext&,)
void ApplyRoutingHeaders(grpc::ClientContext& context,
                         google::storage::v2::AppendObjectSpec const& spec,
                         RoutingHeaderOptions const& options = {});

/**
 * The generated `StorageMetadata` stub can not handle dynamic routing headers
 * for client side streaming. So we manually match and extract the headers in
 * this function.
 */
void ApplyRoutingHeaders(grpc::ClientContext& context,
                         storage::internal::UploadChunkRequest const& request);

/**
 * The generated `StorageMetadata` stub can not handle dynamic routing headers
 * for bi-directional streaming. So we manually match and extract the headers in
 * this function.
 */
void ApplyResumableUploadRoutingHeader(grpc::ClientContext& context,
                                       std::string const& upload_id);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_GRPC_CONFIGURE_CLIENT_CONTEXT_H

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

#include "google/cloud/internal/oauth2_minimal_iam_credentials_rest.h"
#include "google/cloud/common_options.h"
#include "google/cloud/internal/api_client_header.h"
#include "google/cloud/internal/format_time_point.h"
#include "google/cloud/internal/http_header.h"
#include "google/cloud/internal/json_parsing.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_credentials.h"
#include "google/cloud/internal/parse_rfc3339.h"
#include "google/cloud/internal/rest_client.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/log.h"
#include "google/cloud/options.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

// Always derive the IAM Credentials endpoint from the validated universe
// domain rather than honoring `EndpointOption`, matching gRPC impersonation so
// target-service endpoints cannot redirect IAM requests or bypass universe
// domain checks.
StatusOr<std::string> IamCredentialsEndpoint(
    StatusOr<std::string> universe_domain) {
  if (!universe_domain) return std::move(universe_domain).status();
  if (universe_domain->empty()) {
    return internal::InvalidArgumentError(
        "credentials universe_domain cannot be empty", GCP_ERROR_INFO());
  }
  return absl::StrCat("https://iamcredentials.", *universe_domain);
}

}  // namespace

using ::google::cloud::internal::InvalidArgumentError;

bool AllowedLocationsResponse::IsUnbounded() const {
  return !encoded_locations.empty() && encoded_locations == "0x0";
}

MinimalIamCredentialsRestStub::MinimalIamCredentialsRestStub(
    std::shared_ptr<oauth2_internal::Credentials> credentials, Options options,
    HttpClientFactory client_factory)
    : credentials_(std::move(credentials)),
      options_(std::move(options)),
      client_factory_(std::move(client_factory)) {}

StatusOr<google::cloud::AccessToken>
MinimalIamCredentialsRestStub::GenerateAccessToken(
    GenerateAccessTokenRequest const& request) {
  StatusOr<std::string> path = MakeRequestPath(request);
  if (!path) return std::move(path).status();
  StatusOr<rest_internal::HttpHeader> authorization_header =
      credentials_->Authorization(std::chrono::system_clock::now());
  if (!authorization_header) return std::move(authorization_header).status();
  rest_internal::RestRequest rest_request;
  rest_request.AddHeader(*std::move(authorization_header));
  rest_request.AddHeader("Content-Type", "application/json");
  rest_request.SetPath(*std::move(path));
  nlohmann::json payload{
      {"delegates", request.delegates},
      {"scope", request.scopes},
      {"lifetime", std::to_string(request.lifetime.count()) + "s"},
  };

  auto client = client_factory_(options_);
  rest_internal::RestContext context;
  auto response = client->Post(context, rest_request, {payload.dump()});
  if (!response) return std::move(response).status();
  return ParseGenerateAccessTokenResponse(
      **response,
      internal::ErrorContext(
          {{"gcloud-cpp.root.class", "MinimalIamCredentialsRestStub"},
           {"gcloud-cpp.root.function", __func__},
           {"serviceAccount", request.service_account}}));
}

StatusOr<std::string> MinimalIamCredentialsRestStub::MakeRequestPath(
    GenerateAccessTokenRequest const& request) const {
  StatusOr<std::string> endpoint =
      IamCredentialsEndpoint(universe_domain(Options{}));
  if (!endpoint) return std::move(endpoint).status();
  return absl::StrCat(*endpoint, "/v1/projects/-/serviceAccounts/",
                      request.service_account, ":generateAccessToken");
}

StatusOr<AllowedLocationsResponse>
MinimalIamCredentialsRestStub::AllowedLocationsHelper(
    std::string_view relative_path) {
  StatusOr<std::string> endpoint =
      IamCredentialsEndpoint(universe_domain(Options{}));
  if (!endpoint) return std::move(endpoint).status();
  StatusOr<rest_internal::HttpHeader> authorization_header =
      credentials_->Authorization(std::chrono::system_clock::now());
  if (!authorization_header) return std::move(authorization_header).status();
  rest_internal::RestRequest rest_request;
  rest_request.AddHeader(*std::move(authorization_header));
  rest_request.SetPath(absl::StrCat(*endpoint, relative_path));

  auto client = client_factory_(options_);
  rest_internal::RestContext context;
  auto response = client->Get(context, rest_request);
  if (!response) return std::move(response).status();
  return ParseAllowedLocationsResponse(
      **response,
      internal::ErrorContext(
          {{"gcloud-cpp.root.class", "MinimalIamCredentialsRestStub"},
           {"gcloud-cpp.root.function", __func__},
           {"path", rest_request.path()}}));
}

StatusOr<AllowedLocationsResponse>
MinimalIamCredentialsRestStub::AllowedLocations(
    ServiceAccountAllowedLocationsRequest const& request) {
  return AllowedLocationsHelper(absl::StrCat("/v1/projects/-/serviceAccounts/",
                                             request.service_account_email,
                                             "/allowedLocations"));
}

StatusOr<AllowedLocationsResponse>
MinimalIamCredentialsRestStub::AllowedLocations(
    WorkloadIdentityAllowedLocationsRequest const& request) {
  return AllowedLocationsHelper(
      absl::StrCat("/v1/projects/", request.project_id,
                   "/locations/global/workloadIdentityPools/", request.pool_id,
                   "/allowedLocations"));
}

StatusOr<AllowedLocationsResponse>
MinimalIamCredentialsRestStub::AllowedLocations(
    WorkforceIdentityAllowedLocationsRequest const& request) {
  return AllowedLocationsHelper(
      absl::StrCat("/v1/locations/global/workforcePools/", request.pool_id,
                   "/allowedLocations"));
}

StatusOr<std::string> MinimalIamCredentialsRestStub::universe_domain(
    Options const& options) const {
  StatusOr<std::optional<std::string>> configured_ud =
      internal::ResolveExplicitConfiguredUniverseDomain(options_, options);
  if (!configured_ud) return std::move(configured_ud).status();

  Options const merged_options = internal::MergeOptions(options, options_);
  StatusOr<std::string> cred_ud = credentials_->universe_domain(merged_options);
  if (!cred_ud) return std::move(cred_ud).status();
  if (cred_ud->empty()) {
    return InvalidArgumentError("credentials universe_domain cannot be empty",
                                GCP_ERROR_INFO());
  }
  if (configured_ud->has_value()) {
    Status match = internal::CheckUniverseDomainMatch(
        *cred_ud, "credentials universe_domain", **configured_ud,
        "configured universe_domain");
    if (!match.ok()) return match;
  }
  return cred_ud;
}

MinimalIamCredentialsRestLogging::MinimalIamCredentialsRestLogging(
    std::shared_ptr<MinimalIamCredentialsRest> child)
    : child_(std::move(child)) {}

StatusOr<google::cloud::AccessToken>
MinimalIamCredentialsRestLogging::GenerateAccessToken(
    GenerateAccessTokenRequest const& request) {
  GCP_LOG(INFO) << __func__
                << "() << {service_account=" << request.service_account
                << ", lifetime=" << std::to_string(request.lifetime.count())
                << "s, scopes=[" << absl::StrJoin(request.scopes, ",")
                << "], delegates=[" << absl::StrJoin(request.delegates, ",")
                << "]}";
  auto response = child_->GenerateAccessToken(request);
  if (!response) {
    GCP_LOG(INFO) << __func__ << "() >> status={" << response.status() << "}";
    return response;
  }
  GCP_LOG(INFO) << __func__
                << "() >> response={access_token=[censored], expiration="
                << google::cloud::internal::FormatRfc3339(response->expiration)
                << "}";
  return response;
}

StatusOr<AllowedLocationsResponse>
MinimalIamCredentialsRestLogging::AllowedLocations(
    ServiceAccountAllowedLocationsRequest const& request) {
  GCP_LOG(INFO) << __func__ << "() << {service_account_email="
                << request.service_account_email << "}";
  auto response = child_->AllowedLocations(request);
  if (!response) {
    GCP_LOG(INFO) << __func__ << "() >> status={" << response.status() << "}";
    return response;
  }
  GCP_LOG(INFO) << __func__ << "() >> response={locations="
                << absl::StrJoin(response->locations, ",")
                << ", encoded_locations=" << response->encoded_locations << "}";
  return response;
}

StatusOr<AllowedLocationsResponse>
MinimalIamCredentialsRestLogging::AllowedLocations(
    WorkloadIdentityAllowedLocationsRequest const& request) {
  GCP_LOG(INFO) << __func__ << "() << {project_id=" << request.project_id
                << ", pool_id=" << request.pool_id << "}";
  auto response = child_->AllowedLocations(request);
  if (!response) {
    GCP_LOG(INFO) << __func__ << "() >> status={" << response.status() << "}";
    return response;
  }
  GCP_LOG(INFO) << __func__ << "() >> response={locations="
                << absl::StrJoin(response->locations, ",")
                << ", encoded_locations=" << response->encoded_locations << "}";
  return response;
}

StatusOr<AllowedLocationsResponse>
MinimalIamCredentialsRestLogging::AllowedLocations(
    WorkforceIdentityAllowedLocationsRequest const& request) {
  GCP_LOG(INFO) << __func__ << "() << {pool_id=" << request.pool_id << "}";
  auto response = child_->AllowedLocations(request);
  if (!response) {
    GCP_LOG(INFO) << __func__ << "() >> status={" << response.status() << "}";
    return response;
  }
  GCP_LOG(INFO) << __func__ << "() >> response={locations="
                << absl::StrJoin(response->locations, ",")
                << ", encoded_locations=" << response->encoded_locations << "}";
  return response;
}

StatusOr<AccessToken> ParseGenerateAccessTokenResponse(
    rest_internal::RestResponse& response,
    google::cloud::internal::ErrorContext const& ec) {
  if (IsHttpError(response)) return AsStatus(std::move(response));
  auto response_payload =
      rest_internal::ReadAll(std::move(response).ExtractPayload());
  if (!response_payload) return std::move(response_payload).status();
  auto parsed = nlohmann::json::parse(*response_payload, nullptr, false);
  if (!parsed.is_object()) {
    return InvalidArgumentError("cannot parse response as a JSON object",
                                GCP_ERROR_INFO().WithContext(ec));
  }
  auto token = ValidateStringField(parsed, "accessToken",
                                   "GenerateAccessToken() response", ec);
  if (!token) return std::move(token).status();
  auto expire_time_field = ValidateStringField(
      parsed, "expireTime", "GenerateAccessToken() response", ec);
  if (!expire_time_field) return std::move(expire_time_field).status();
  auto expire_time = google::cloud::internal::ParseRfc3339(*expire_time_field);
  if (!expire_time) {
    return InvalidArgumentError(
        "invalid format for `expireTime` field in `GenerateAccessToken() "
        "response`",
        GCP_ERROR_INFO().WithContext(ec));
  }
  return google::cloud::AccessToken{*std::move(token), *expire_time};
}

StatusOr<AllowedLocationsResponse> ParseAllowedLocationsResponse(
    rest_internal::RestResponse& response,
    google::cloud::internal::ErrorContext const& ec) {
  if (IsHttpError(response)) return AsStatus(std::move(response));
  auto response_payload =
      rest_internal::ReadAll(std::move(response).ExtractPayload());
  if (!response_payload) return std::move(response_payload).status();
  auto parsed = nlohmann::json::parse(*response_payload, nullptr, false);
  if (!parsed.is_object()) {
    return InvalidArgumentError("cannot parse response as a JSON object",
                                GCP_ERROR_INFO().WithContext(ec));
  }
  auto locations = ValidateStringArrayField(parsed, "locations",
                                            "AllowedLocations() response", ec);
  if (!locations) return std::move(locations).status();

  auto encoded_locations = ValidateStringField(
      parsed, "encodedLocations", "AllowedLocations() response", ec);
  if (!encoded_locations) return std::move(encoded_locations).status();
  return AllowedLocationsResponse{*std::move(locations),
                                  *std::move(encoded_locations)};
}

std::shared_ptr<MinimalIamCredentialsRest> MakeMinimalIamCredentialsRestStub(
    std::shared_ptr<oauth2_internal::Credentials> credentials, Options options,
    HttpClientFactory client_factory) {
  auto enable_logging =
      options.get<LoggingComponentsOption>().count("rpc") != 0 ||
      options.get<LoggingComponentsOption>().count("raw-client") != 0;
  std::shared_ptr<MinimalIamCredentialsRest> stub =
      std::make_shared<MinimalIamCredentialsRestStub>(
          std::move(credentials), std::move(options),
          std::move(client_factory));
  if (enable_logging) {
    stub = std::make_shared<MinimalIamCredentialsRestLogging>(std::move(stub));
  }
  return stub;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

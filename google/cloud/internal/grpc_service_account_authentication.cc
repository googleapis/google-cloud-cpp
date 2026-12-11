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

#include "google/cloud/internal/grpc_service_account_authentication.h"
#include "google/cloud/internal/make_status.h"
#include <memory>
#include <optional>
#include <utility>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

GrpcServiceAccountAuthentication::GrpcServiceAccountAuthentication(
    std::string const& json_object, Options const& opts)
    : credentials_(grpc::ServiceAccountJWTAccessCredentials(json_object)) {
  std::optional<std::string> cainfo = LoadCAInfo(opts);
  if (cainfo) ssl_options_.pem_root_certs = std::move(*cainfo);
}

std::shared_ptr<grpc::Channel> GrpcServiceAccountAuthentication::CreateChannel(
    std::string const& endpoint, grpc::ChannelArguments const& arguments) {
  if (!credentials_) {
    return grpc::CreateCustomChannel("error:///",
                                     grpc::InsecureChannelCredentials(), {});
  }
  std::shared_ptr<grpc::ChannelCredentials> credentials =
      grpc::SslCredentials(ssl_options_);
  return grpc::CreateCustomChannel(endpoint, credentials, arguments);
}

bool GrpcServiceAccountAuthentication::RequiresConfigureContext() const {
  return true;
}

Status GrpcServiceAccountAuthentication::ConfigureContext(
    grpc::ClientContext& context) {
  if (!credentials_) {
    return InvalidArgumentError(
        "Error creating grpc::ServiceAccountJWTAccessCredentials",
        GCP_ERROR_INFO());
  }
  context.set_credentials(credentials_);
  return Status{};
}

future<StatusOr<std::shared_ptr<grpc::ClientContext>>>
GrpcServiceAccountAuthentication::AsyncConfigureContext(
    std::shared_ptr<grpc::ClientContext> context) {
  if (!credentials_) {
    return make_ready_future<StatusOr<std::shared_ptr<grpc::ClientContext>>>(
        InvalidArgumentError(
            "Error creating grpc::ServiceAccountJWTAccessCredentials",
            GCP_ERROR_INFO()));
  }
  context->set_credentials(credentials_);
  return make_ready_future(make_status_or(std::move(context)));
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

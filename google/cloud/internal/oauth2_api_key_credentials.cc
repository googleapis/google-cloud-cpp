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

#include "google/cloud/internal/oauth2_api_key_credentials.h"
#include "google/cloud/internal/make_status.h"

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

ApiKeyCredentials::ApiKeyCredentials(std::string api_key)
    : api_key_(std::move(api_key)) {}

StatusOr<AccessToken> ApiKeyCredentials::GetToken(
    std::chrono::system_clock::time_point tp) {
  return AccessToken{std::string{}, tp};
}

StatusOr<rest_internal::HttpHeader> ApiKeyCredentials::Authorization(
    std::chrono::system_clock::time_point) {
  return rest_internal::HttpHeader{"x-goog-api-key", api_key_};
}

StatusOr<std::string> ApiKeyCredentials::universe_domain() const {
  return internal::UnimplementedError(
      "ApiKeyCredentials do not support universe_domain", GCP_ERROR_INFO());
}

StatusOr<std::string> ApiKeyCredentials::universe_domain(Options const&) const {
  return universe_domain();
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

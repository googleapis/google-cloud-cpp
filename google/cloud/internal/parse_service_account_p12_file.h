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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_PARSE_SERVICE_ACCOUNT_P12_FILE_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_PARSE_SERVICE_ACCOUNT_P12_FILE_H

#include "google/cloud/internal/oauth2_service_account_credentials.h"
#include "google/cloud/options.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include <string>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

/// Parses the contents of a P12 keyfile into a ServiceAccountCredentialsInfo.
///
/// Legacy PKCS#12 (`.p12`) service account keys do not contain
/// `universe_domain` or `token_uri` metadata and are only supported in the
/// Google Default Universe (`googleapis.com`). On success in the Google Default
/// Universe, the returned `ServiceAccountCredentialsInfo` has `universe_domain`
/// set to `GoogleDefaultUniverseDomain()` (`"googleapis.com"`). Returns an
/// error if a non-empty `GOOGLE_CLOUD_UNIVERSE_DOMAIN` environment variable
/// configures a non-default universe domain, or if
/// `internal::UniverseDomainOption` in @p options is empty or configures a
/// non-default universe domain.
StatusOr<ServiceAccountCredentialsInfo> ParseServiceAccountP12File(
    std::string const& source, Options const& options);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_INTERNAL_PARSE_SERVICE_ACCOUNT_P12_FILE_H

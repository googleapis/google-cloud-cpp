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

#include "google/cloud/internal/unified_rest_credentials.h"
#include "google/cloud/common_options.h"
#include "google/cloud/internal/make_jwt_assertion.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_access_token_credentials.h"
#include "google/cloud/internal/oauth2_anonymous_credentials.h"
#include "google/cloud/internal/oauth2_api_key_credentials.h"
#include "google/cloud/internal/oauth2_authorized_user_credentials.h"
#include "google/cloud/internal/oauth2_compute_engine_credentials.h"
#include "google/cloud/internal/oauth2_decorate_credentials.h"
#include "google/cloud/internal/oauth2_error_credentials.h"
#include "google/cloud/internal/oauth2_external_account_credentials.h"
#include "google/cloud/internal/oauth2_gdch_service_account_credentials.h"
#include "google/cloud/internal/oauth2_google_credentials.h"
#include "google/cloud/internal/oauth2_impersonate_service_account_credentials.h"
#include "google/cloud/internal/oauth2_service_account_credentials.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/universe_domain_options.h"
#include <optional>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::internal::AccessTokenConfig;
using ::google::cloud::internal::ApiKeyConfig;
using ::google::cloud::internal::AuthorizedUserConfig;
using ::google::cloud::internal::ComputeEngineCredentialsConfig;
using ::google::cloud::internal::CredentialsVisitor;
using ::google::cloud::internal::ErrorCredentialsConfig;
using ::google::cloud::internal::ExternalAccountConfig;
using ::google::cloud::internal::GDCHServiceAccountConfig;
using ::google::cloud::internal::GoogleDefaultCredentialsConfig;
using ::google::cloud::internal::ImpersonateServiceAccountConfig;
using ::google::cloud::internal::InsecureCredentialsConfig;
using ::google::cloud::internal::ServiceAccountConfig;
using ::google::cloud::oauth2_internal::Decorate;

std::shared_ptr<oauth2_internal::Credentials> MakeErrorCredentials(
    Status status) {
  return std::make_shared<oauth2_internal::ErrorCredentials>(std::move(status));
}

StatusOr<Options> MergeConfiguredUniverseDomain(Options cred_options,
                                                Options const& caller_options) {
  StatusOr<std::optional<std::string>> configured_ud =
      internal::ResolveExplicitConfiguredUniverseDomain(cred_options,
                                                        caller_options);
  if (!configured_ud) return std::move(configured_ud).status();
  if (configured_ud->has_value()) {
    cred_options.set<internal::UniverseDomainOption>(**configured_ud);
  }
  return cred_options;
}

}  // namespace

std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials) {
  return MapCredentials(credentials, Options{},
                        oauth2_internal::TokenRefreshObserver{});
}

std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials, Options const& options) {
  return MapCredentials(credentials, options,
                        oauth2_internal::TokenRefreshObserver{});
}

std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials, Options const& options,
    oauth2_internal::TokenRefreshObserver observer) {
  return MapCredentials(
      credentials,
      [](Options const& opts) {
        Options rest_opts = opts;
        rest_opts.unset<UnifiedCredentialsOption>();
        return MakeDefaultRestClient("", std::move(rest_opts));
      },
      options, std::move(observer));
}

std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials,
    oauth2_internal::HttpClientFactory client_factory) {
  return MapCredentials(credentials, std::move(client_factory), Options{},
                        oauth2_internal::TokenRefreshObserver{});
}

std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials,
    oauth2_internal::HttpClientFactory client_factory, Options const& options) {
  return MapCredentials(credentials, std::move(client_factory), options,
                        oauth2_internal::TokenRefreshObserver{});
}

std::shared_ptr<oauth2_internal::Credentials> MapCredentials(
    google::cloud::Credentials const& credentials,
    oauth2_internal::HttpClientFactory client_factory, Options const& options,
    oauth2_internal::TokenRefreshObserver observer) {
  class Visitor : public CredentialsVisitor {
   public:
    Visitor(oauth2_internal::HttpClientFactory client_factory,
            Options const& options,
            oauth2_internal::TokenRefreshObserver observer)
        : client_factory_(std::move(client_factory)),
          options_(options),
          observer_(std::move(observer)) {}

    std::shared_ptr<oauth2_internal::Credentials> result;

    void visit(ErrorCredentialsConfig const& cfg) override {
      result =
          std::make_shared<oauth2_internal::ErrorCredentials>(cfg.status());
    }

    void visit(InsecureCredentialsConfig const&) override {
      result = std::make_shared<oauth2_internal::AnonymousCredentials>();
    }

    void visit(GoogleDefaultCredentialsConfig const& cfg) override {
      StatusOr<Options> effective_options =
          MergeConfiguredUniverseDomain(cfg.options(), options_);
      if (!effective_options) {
        result = MakeErrorCredentials(std::move(effective_options).status());
        return;
      }
      StatusOr<std::shared_ptr<oauth2_internal::Credentials>> credentials =
          google::cloud::oauth2_internal::GoogleDefaultCredentials(
              *effective_options, client_factory_);
      if (credentials) {
        result = Decorate(*std::move(credentials), std::move(client_factory_),
                          *effective_options, std::move(observer_));
        return;
      }
      result = MakeErrorCredentials(std::move(credentials).status());
    }

    void visit(AccessTokenConfig const& cfg) override {
      // Do not merge caller UniverseDomainOption into the token's own options:
      // raw access tokens carry no universe metadata and define their own
      // universe domain at creation time. Still validate consistency against
      // any explicitly configured universe domain.
      StatusOr<std::optional<std::string>> token_ud_opt =
          internal::GetExplicitUniverseDomainOption(cfg.options());
      if (!token_ud_opt) {
        result = MakeErrorCredentials(internal::InvalidArgumentError(
            "universe_domain option in AccessTokenCredentials cannot be empty",
            GCP_ERROR_INFO()));
        return;
      }
      StatusOr<std::optional<std::string>> configured_ud =
          internal::ResolveExplicitConfiguredUniverseDomain(Options{},
                                                            options_);
      if (!configured_ud) {
        result = MakeErrorCredentials(std::move(configured_ud).status());
        return;
      }
      if (configured_ud->has_value()) {
        std::string const token_ud =
            token_ud_opt->value_or(internal::GoogleDefaultUniverseDomain());
        Status match = internal::CheckUniverseDomainMatch(
            token_ud, "AccessTokenCredentials universe_domain", **configured_ud,
            "configured universe_domain");
        if (!match.ok()) {
          result = MakeErrorCredentials(std::move(match));
          return;
        }
      }
      result = std::make_shared<oauth2_internal::AccessTokenCredentials>(
          cfg.access_token(), cfg.options());
    }

    void visit(ImpersonateServiceAccountConfig const& cfg) override {
      if (!cfg.base_credentials()) {
        result = MakeErrorCredentials(internal::InvalidArgumentError(
            "ImpersonateServiceAccountCredentials base_credentials cannot be "
            "null",
            GCP_ERROR_INFO()));
        return;
      }
      StatusOr<Options> effective_options =
          MergeConfiguredUniverseDomain(cfg.options(), options_);
      if (!effective_options) {
        result = MakeErrorCredentials(std::move(effective_options).status());
        return;
      }
      ImpersonateServiceAccountConfig const effective_cfg(
          cfg.base_credentials(), cfg.target_service_account(),
          *effective_options);
      result = std::make_shared<
          oauth2_internal::ImpersonateServiceAccountCredentials>(
          effective_cfg, client_factory_);
      result = Decorate(std::move(result), std::move(client_factory_),
                        *effective_options, std::move(observer_));
    }

    void visit(ServiceAccountConfig const& cfg) override {
      StatusOr<Options> effective_options =
          MergeConfiguredUniverseDomain(cfg.options(), options_);
      if (!effective_options) {
        result = MakeErrorCredentials(std::move(effective_options).status());
        return;
      }
      StatusOr<std::shared_ptr<oauth2_internal::Credentials>> creds;
      if (cfg.file_path().has_value()) {
        creds = oauth2_internal::CreateServiceAccountCredentialsFromFilePath(
            *cfg.file_path(), *effective_options, client_factory_);
      } else if (cfg.json_object().has_value()) {
        creds =
            oauth2_internal::CreateServiceAccountCredentialsFromJsonContents(
                *cfg.json_object(), *effective_options, client_factory_);
      } else {
        creds = internal::InternalError(
            "ServiceAccountConfig has neither json_object nor file_path",
            GCP_ERROR_INFO());
      }

      if (creds.ok()) {
        result = Decorate(*creds, std::move(client_factory_),
                          *effective_options, std::move(observer_));
      } else {
        result = MakeErrorCredentials(std::move(creds).status());
      }
    }

    void visit(ExternalAccountConfig const& cfg) override {
      StatusOr<Options> effective_options =
          MergeConfiguredUniverseDomain(cfg.options(), options_);
      if (!effective_options) {
        result = MakeErrorCredentials(std::move(effective_options).status());
        return;
      }
      auto const ec = internal::ErrorContext();
      auto info = oauth2_internal::ParseExternalAccountConfiguration(
          cfg.json_object(), ec);
      if (!info) {
        result = MakeErrorCredentials(std::move(info).status());
        return;
      }
      auto creds =
          std::make_shared<oauth2_internal::ExternalAccountCredentials>(
              *std::move(info), client_factory_, *effective_options);
      result = Decorate(std::move(creds), std::move(client_factory_),
                        *effective_options, std::move(observer_));
    }

    void visit(ApiKeyConfig const& cfg) override {
      result =
          std::make_shared<oauth2_internal::ApiKeyCredentials>(cfg.api_key());
    }

    void visit(ComputeEngineCredentialsConfig const& cfg) override {
      StatusOr<Options> effective_options =
          MergeConfiguredUniverseDomain(cfg.options(), options_);
      if (!effective_options) {
        result = MakeErrorCredentials(std::move(effective_options).status());
        return;
      }
      auto creds = std::make_shared<
          google::cloud::oauth2_internal::ComputeEngineCredentials>(
          *effective_options, client_factory_);
      result = Decorate(std::move(creds), std::move(client_factory_),
                        *effective_options, std::move(observer_));
    }
    void visit(GDCHServiceAccountConfig const& cfg) override {
      auto options = cfg.options();
      StatusOr<std::unique_ptr<oauth2_internal::Credentials>> creds;
      if (cfg.file_path().has_value()) {
        creds =
            oauth2_internal::GDCHServiceAccountCredentials::CreateFromFilePath(
                *cfg.file_path(), cfg.audience(), options, client_factory_);
      } else if (!cfg.json_object().empty()) {
        creds = oauth2_internal::GDCHServiceAccountCredentials::
            CreateFromJsonContents(cfg.json_object(), cfg.audience(), options,
                                   client_factory_);
      } else {
        creds = internal::InvalidArgumentError(
            "GDCH ServiceAccount Credentials require either a JSON object or "
            "the "
            "GOOGLE_APPLICATION_CREDENTIALS environment variable to be set");
      }
      if (!creds.ok()) {
        result = MakeErrorCredentials(std::move(creds).status());
      } else {
        result = Decorate(*std::move(creds), std::move(client_factory_),
                          std::move(options), std::move(observer_));
      }
    }

    void visit(AuthorizedUserConfig const& cfg) override {
      StatusOr<Options> effective_options =
          MergeConfiguredUniverseDomain(cfg.options(), options_);
      if (!effective_options) {
        result = MakeErrorCredentials(std::move(effective_options).status());
        return;
      }
      auto info = oauth2_internal::ParseAuthorizedUserCredentials(
          cfg.json_object(), "MakeUserAccountCredentials");
      if (!info) {
        result = MakeErrorCredentials(std::move(info).status());
        return;
      }
      auto creds = std::make_shared<oauth2_internal::AuthorizedUserCredentials>(
          *info, *effective_options, client_factory_);
      result = Decorate(std::move(creds), std::move(client_factory_),
                        *effective_options, std::move(observer_));
    }

   private:
    oauth2_internal::HttpClientFactory client_factory_;
    Options const& options_;
    oauth2_internal::TokenRefreshObserver observer_;
  };

  Visitor visitor(std::move(client_factory), options, std::move(observer));
  CredentialsVisitor::dispatch(credentials, visitor);
  return std::move(visitor.result);
}

std::shared_ptr<oauth2_internal::Credentials> MapRestCredentials(
    Options const& options) {
  return MapRestCredentials(options, oauth2_internal::TokenRefreshObserver{});
}

std::shared_ptr<oauth2_internal::Credentials> MapRestCredentials(
    Options const& options, oauth2_internal::TokenRefreshObserver observer) {
  if (!options.has<UnifiedCredentialsOption>()) return nullptr;
  std::shared_ptr<google::cloud::Credentials> const& unified =
      options.get<UnifiedCredentialsOption>();
  if (!unified) return nullptr;
  StatusOr<std::string> client_ud =
      internal::ResolveConfiguredUniverseDomain(options);
  if (!client_ud) {
    return MakeErrorCredentials(std::move(client_ud).status());
  }
  Options cred_options = options;
  cred_options.set<internal::UniverseDomainOption>(*std::move(client_ud));
  return MapCredentials(*unified, cred_options, std::move(observer));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

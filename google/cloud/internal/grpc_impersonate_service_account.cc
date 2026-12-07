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

#include "google/cloud/internal/grpc_impersonate_service_account.h"
#include "google/cloud/common_options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/minimal_iam_credentials_stub.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/internal/time_utils.h"
#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::iam::credentials::v1::GenerateAccessTokenRequest;
using ::google::iam::credentials::v1::GenerateAccessTokenResponse;

StatusOr<std::string> ExtractUniverseDomainFromJson(
    nlohmann::json const& json) {
  auto const it = json.find("universe_domain");
  if (it == json.end()) return GoogleDefaultUniverseDomain();
  if (!it->is_string()) {
    return InvalidArgumentError(
        "Invalid type for universe_domain field in credentials; expected "
        "string",
        GCP_ERROR_INFO());
  }
  std::string ud = it->get<std::string>();
  if (ud.empty()) {
    return InvalidArgumentError(
        "universe_domain field in credentials file cannot be empty",
        GCP_ERROR_INFO());
  }
  return ud;
}

StatusOr<std::optional<std::string>> GetExplicitUniverseDomainOption(
    Options const& options) {
  if (!options.has<UniverseDomainOption>()) {
    return std::optional<std::string>{};
  }
  std::string const& ud = options.get<UniverseDomainOption>();
  if (ud.empty()) {
    return InvalidArgumentError("universe_domain option cannot be empty",
                                GCP_ERROR_INFO());
  }
  return std::optional<std::string>(ud);
}

Status CheckUniverseDomainMatch(std::string_view lhs, std::string_view lhs_desc,
                                std::string_view rhs,
                                std::string_view rhs_desc) {
  if (absl::EqualsIgnoreCase(lhs, rhs)) return Status{};
  return InvalidArgumentError(
      absl::StrCat("Universe domain mismatch between ", lhs_desc, " (", lhs,
                   ") and ", rhs_desc, " (", rhs, ")"),
      GCP_ERROR_INFO());
}

// Resolves an explicitly configured universe domain from (in priority order):
// 1. A non-empty `GOOGLE_CLOUD_UNIVERSE_DOMAIN` environment variable.
// 2. `UniverseDomainOption` in @p cred_options and/or @p caller_options
//    (failing closed if either is empty, or if both are set and disagree).
// Returns `std::nullopt` when none of these are configured.
StatusOr<std::optional<std::string>> ResolveExplicitConfiguredUniverseDomain(
    Options const& cred_options, Options const& caller_options) {
  std::optional<std::string> env_ud = GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (env_ud && !env_ud->empty()) return env_ud;
  StatusOr<std::optional<std::string>> cred_ud =
      GetExplicitUniverseDomainOption(cred_options);
  if (!cred_ud) return std::move(cred_ud).status();
  StatusOr<std::optional<std::string>> caller_ud =
      GetExplicitUniverseDomainOption(caller_options);
  if (!caller_ud) return std::move(caller_ud).status();
  if (cred_ud->has_value() && caller_ud->has_value()) {
    Status match =
        CheckUniverseDomainMatch(**cred_ud, "credentials UniverseDomainOption",
                                 **caller_ud, "caller UniverseDomainOption");
    if (!match.ok()) return match;
    return cred_ud;
  }
  if (cred_ud->has_value()) return cred_ud;
  return caller_ud;
}

StatusOr<std::string> ResolveJsonCredentialUniverseDomain(
    std::string const& contents, std::string_view source,
    Options const& cred_options, Options const& caller_options) {
  nlohmann::json const json = nlohmann::json::parse(contents, nullptr, false);
  if (json.is_discarded() || !json.is_object()) {
    return InvalidArgumentError(
        absl::StrCat("Cannot parse credentials from ", source,
                     ", it does not contain a JSON object."),
        GCP_ERROR_INFO());
  }
  StatusOr<std::string> cred_ud = ExtractUniverseDomainFromJson(json);
  if (!cred_ud) return std::move(cred_ud).status();
  StatusOr<std::optional<std::string>> configured_ud =
      ResolveExplicitConfiguredUniverseDomain(cred_options, caller_options);
  if (!configured_ud) return std::move(configured_ud).status();
  if (configured_ud->has_value()) {
    Status match =
        CheckUniverseDomainMatch(*cred_ud, "credentials universe_domain",
                                 **configured_ud, "configured universe_domain");
    if (!match.ok()) return match;
  }
  return cred_ud;
}

AsyncAccessTokenSource MakeSource(ImpersonateServiceAccountConfig const& config,
                                  CompletionQueue cq,
                                  Options const& iam_options) {
  Options base_options = iam_options;
  base_options.unset<EndpointOption>();
  std::shared_ptr<MinimalIamCredentialsStub> stub =
      MakeMinimalIamCredentialsStub(
          CreateAuthenticationStrategy(*config.base_credentials(),
                                       std::move(cq), std::move(base_options)),
          iam_options);

  GenerateAccessTokenRequest request;
  request.set_name("projects/-/serviceAccounts/" +
                   config.target_service_account());
  *request.mutable_delegates() = {config.delegates().begin(),
                                  config.delegates().end()};
  *request.mutable_scope() = {config.scopes().begin(), config.scopes().end()};
  request.mutable_lifetime()->set_seconds(config.lifetime().count());

  return [stub, request](CompletionQueue& cq) {
    return stub
        ->AsyncGenerateAccessToken(cq, std::make_shared<grpc::ClientContext>(),
                                   request)
        .then([](future<StatusOr<GenerateAccessTokenResponse>> f)
                  -> StatusOr<AccessToken> {
          auto response = f.get();
          if (!response) return std::move(response).status();
          auto expiration = ToChronoTimePoint(response->expire_time());
          return AccessToken{std::move(*response->mutable_access_token()),
                             expiration};
        });
  };
}

std::shared_ptr<GrpcAsyncAccessTokenCache> MakeCache(
    CompletionQueue cq, ImpersonateServiceAccountConfig const& config,
    Options const& iam_options) {
  auto source = MakeSource(config, cq, iam_options);
  return GrpcAsyncAccessTokenCache::Create(std::move(cq), std::move(source));
}

}  // namespace

StatusOr<std::string> ResolveGrpcCredentialsUniverseDomain(
    Credentials const& credentials, Options const& options) {
  struct Visitor : public CredentialsVisitor {
    explicit Visitor(Options const& opts) : caller_options_(opts) {}

    void visit(ErrorCredentialsConfig const& cfg) override {
      result = cfg.status();
    }

    void visit(InsecureCredentialsConfig const& cfg) override {
      StatusOr<std::optional<std::string>> configured_ud =
          ResolveExplicitConfiguredUniverseDomain(cfg.options(),
                                                  caller_options_);
      if (!configured_ud) {
        result = std::move(configured_ud).status();
        return;
      }
      result = configured_ud->value_or(GoogleDefaultUniverseDomain());
    }

    void visit(GoogleDefaultCredentialsConfig const& cfg) override {
      StatusOr<AdcLookup> adc = LookupApplicationDefaultCredentials();
      if (!adc) {
        result = std::move(adc).status();
        return;
      }
      switch (adc->source) {
        case AdcSource::kNone: {
          StatusOr<std::optional<std::string>> configured_ud =
              ResolveExplicitConfiguredUniverseDomain(cfg.options(),
                                                      caller_options_);
          if (!configured_ud) {
            result = std::move(configured_ud).status();
            return;
          }
          result = configured_ud->value_or(GoogleDefaultUniverseDomain());
          return;
        }
        case AdcSource::kServiceAccount:
        case AdcSource::kAuthorizedUser:
        case AdcSource::kExternalAccount:
          result = ResolveJsonCredentialUniverseDomain(
              *adc->contents, *adc->path, cfg.options(), caller_options_);
          return;
        case AdcSource::kNotJsonObject:
          result = InvalidArgumentError(
              absl::StrCat("Cannot open credentials file ", *adc->path,
                           ", it does not contain a JSON object."),
              GCP_ERROR_INFO());
          return;
        case AdcSource::kUnsupportedType:
          result = InvalidArgumentError(
              absl::StrCat(
                  "Unsupported credential type (",
                  adc->type.value_or("no type given"),
                  ") when reading Application Default Credentials file from ",
                  *adc->path, "."),
              GCP_ERROR_INFO());
          return;
      }
    }

    void visit(AccessTokenConfig const& cfg) override {
      StatusOr<std::optional<std::string>> token_ud_opt =
          GetExplicitUniverseDomainOption(cfg.options());
      if (!token_ud_opt) {
        result = InvalidArgumentError(
            "universe_domain option in AccessTokenCredentials cannot be empty",
            GCP_ERROR_INFO());
        return;
      }
      std::string token_ud =
          token_ud_opt->value_or(GoogleDefaultUniverseDomain());
      // Raw access tokens do not inherit caller UniverseDomainOption; verify
      // consistency against any explicitly configured universe domain.
      StatusOr<std::optional<std::string>> configured_ud =
          ResolveExplicitConfiguredUniverseDomain(Options{}, caller_options_);
      if (!configured_ud) {
        result = std::move(configured_ud).status();
        return;
      }
      if (configured_ud->has_value()) {
        Status match = CheckUniverseDomainMatch(
            token_ud, "AccessTokenCredentials universe_domain", **configured_ud,
            "configured universe_domain");
        if (!match.ok()) {
          result = std::move(match);
          return;
        }
      }
      result = std::move(token_ud);
    }

    void visit(ImpersonateServiceAccountConfig const& cfg) override {
      if (!cfg.base_credentials()) {
        result = InvalidArgumentError(
            "ImpersonateServiceAccountCredentials base_credentials cannot be "
            "null",
            GCP_ERROR_INFO());
        return;
      }
      StatusOr<std::optional<std::string>> configured_ud =
          ResolveExplicitConfiguredUniverseDomain(cfg.options(),
                                                  caller_options_);
      if (!configured_ud) {
        result = std::move(configured_ud).status();
        return;
      }
      Options effective_options;
      if (configured_ud->has_value()) {
        effective_options.set<UniverseDomainOption>(**configured_ud);
      }
      result = ResolveGrpcCredentialsUniverseDomain(*cfg.base_credentials(),
                                                    effective_options);
    }

    void visit(ServiceAccountConfig const& cfg) override {
      if (cfg.file_path().has_value()) {
        std::ifstream is(*cfg.file_path());
        if (!is.is_open()) {
          result =
              UnknownError("Cannot open credentials file " + *cfg.file_path(),
                           GCP_ERROR_INFO());
          return;
        }
        std::string contents(std::istreambuf_iterator<char>{is}, {});
        result = ResolveJsonCredentialUniverseDomain(
            contents, *cfg.file_path(), cfg.options(), caller_options_);
        return;
      }
      if (cfg.json_object().has_value()) {
        result = ResolveJsonCredentialUniverseDomain(
            *cfg.json_object(), "ServiceAccountCredentials", cfg.options(),
            caller_options_);
        return;
      }
      result = InternalError(
          "ServiceAccountConfig has neither json_object nor file_path",
          GCP_ERROR_INFO());
    }

    void visit(ExternalAccountConfig const& cfg) override {
      result = ResolveJsonCredentialUniverseDomain(
          cfg.json_object(), "ExternalAccountCredentials", cfg.options(),
          caller_options_);
    }

    void visit(ApiKeyConfig const&) override {
      result = UnimplementedError(
          "ApiKeyCredentials do not support universe_domain", GCP_ERROR_INFO());
    }

    void visit(ComputeEngineCredentialsConfig const& cfg) override {
      StatusOr<std::optional<std::string>> configured_ud =
          ResolveExplicitConfiguredUniverseDomain(cfg.options(),
                                                  caller_options_);
      if (!configured_ud) {
        result = std::move(configured_ud).status();
        return;
      }
      result = configured_ud->value_or(GoogleDefaultUniverseDomain());
    }

    void visit(AuthorizedUserConfig const&) override {
      result = UnimplementedError(
          "User account credentials (MakeUserAccountCredentials) are not "
          "supported with gRPC transport. Use Google Default Credentials or "
          "Access Token Credentials instead.",
          GCP_ERROR_INFO());
    }

    void visit(GDCHServiceAccountConfig const&) override {
      result = UnimplementedError(
          "GDCHServiceAccountCredentials do not support universe_domain",
          GCP_ERROR_INFO());
    }

    Options const& caller_options_;
    StatusOr<std::string> result;
  } visitor(options);

  CredentialsVisitor::dispatch(credentials, visitor);
  return std::move(visitor.result);
}

StatusOr<Options> MakeImpersonateIamCredentialsOptions(
    ImpersonateServiceAccountConfig const& config, Options const& options) {
  StatusOr<std::string> ud =
      ResolveGrpcCredentialsUniverseDomain(config, options);
  if (!ud) return std::move(ud).status();

  Options iam_options;
  iam_options.set<UniverseDomainOption>(*ud);
  iam_options.set<EndpointOption>(absl::StrCat("iamcredentials.", *ud));

  Options const& cred_options = config.options();
  if (cred_options.has<CARootsFilePathOption>()) {
    iam_options.set<CARootsFilePathOption>(
        cred_options.get<CARootsFilePathOption>());
  } else if (options.has<CARootsFilePathOption>()) {
    iam_options.set<CARootsFilePathOption>(
        options.get<CARootsFilePathOption>());
  }

  std::set<std::string> logging_components =
      cred_options.get<LoggingComponentsOption>();
  std::set<std::string> const& caller_logging =
      options.get<LoggingComponentsOption>();
  logging_components.insert(caller_logging.begin(), caller_logging.end());
  iam_options.set<LoggingComponentsOption>(std::move(logging_components));

  if (cred_options.has<GrpcTracingOptionsOption>()) {
    iam_options.set<GrpcTracingOptionsOption>(
        cred_options.get<GrpcTracingOptionsOption>());
  } else if (options.has<GrpcTracingOptionsOption>()) {
    iam_options.set<GrpcTracingOptionsOption>(
        options.get<GrpcTracingOptionsOption>());
  }

  if (cred_options.has<OpenTelemetryTracingOption>()) {
    iam_options.set<OpenTelemetryTracingOption>(
        cred_options.get<OpenTelemetryTracingOption>());
  } else if (options.has<OpenTelemetryTracingOption>()) {
    iam_options.set<OpenTelemetryTracingOption>(
        options.get<OpenTelemetryTracingOption>());
  }

  if (cred_options.has<GrpcGoogleDefaultTlsOnlyOption>()) {
    iam_options.set<GrpcGoogleDefaultTlsOnlyOption>(
        cred_options.get<GrpcGoogleDefaultTlsOnlyOption>());
  } else if (options.has<GrpcGoogleDefaultTlsOnlyOption>()) {
    iam_options.set<GrpcGoogleDefaultTlsOnlyOption>(
        options.get<GrpcGoogleDefaultTlsOnlyOption>());
  }

  return iam_options;
}

std::shared_ptr<GrpcImpersonateServiceAccount>
GrpcImpersonateServiceAccount::Create(
    CompletionQueue cq, ImpersonateServiceAccountConfig const& config,
    Options const& options) {
  return std::shared_ptr<GrpcImpersonateServiceAccount>(
      new GrpcImpersonateServiceAccount(std::move(cq), config, options));
}

GrpcImpersonateServiceAccount::GrpcImpersonateServiceAccount(
    CompletionQueue cq, ImpersonateServiceAccountConfig const& config,
    Options const& opts) {
  std::optional<std::string> cainfo = LoadCAInfo(opts);
  if (!cainfo) cainfo = LoadCAInfo(config.options());
  if (cainfo) ssl_options_.pem_root_certs = std::move(*cainfo);

  StatusOr<Options> iam_options =
      MakeImpersonateIamCredentialsOptions(config, opts);
  if (!iam_options) {
    error_status_ = std::move(iam_options).status();
    return;
  }
  cache_ = MakeCache(std::move(cq), config, *std::move(iam_options));
}

GrpcImpersonateServiceAccount::~GrpcImpersonateServiceAccount() = default;

std::shared_ptr<grpc::Channel> GrpcImpersonateServiceAccount::CreateChannel(
    std::string const& endpoint, grpc::ChannelArguments const& arguments) {
  auto credentials = grpc::SslCredentials(ssl_options_);
  return grpc::CreateCustomChannel(endpoint, credentials, arguments);
}

bool GrpcImpersonateServiceAccount::RequiresConfigureContext() const {
  return true;
}

Status GrpcImpersonateServiceAccount::ConfigureContext(
    grpc::ClientContext& context) {
  if (!error_status_.ok()) return error_status_;
  auto token = cache_->GetAccessToken();
  if (!token) return std::move(token).status();
  context.set_credentials(UpdateCallCredentials(std::move(token->token)));
  return Status{};
}

future<StatusOr<std::shared_ptr<grpc::ClientContext>>>
GrpcImpersonateServiceAccount::AsyncConfigureContext(
    std::shared_ptr<grpc::ClientContext> context) {
  if (!error_status_.ok()) {
    return make_ready_future<StatusOr<std::shared_ptr<grpc::ClientContext>>>(
        error_status_);
  }
  struct Capture {
    std::weak_ptr<GrpcImpersonateServiceAccount> w;
    std::shared_ptr<grpc::ClientContext> context;

    StatusOr<std::shared_ptr<grpc::ClientContext>> operator()(
        future<StatusOr<AccessToken>> f) {
      auto self = w.lock();
      if (!self)
        return internal::UnknownError("lost reference", GCP_ERROR_INFO());
      return self->OnGetCallCredentials(std::move(context), f.get());
    }
  };
  return cache_->AsyncGetAccessToken().then(
      Capture{WeakFromThis(), std::move(context)});
}

std::shared_ptr<grpc::CallCredentials>
GrpcImpersonateServiceAccount::UpdateCallCredentials(std::string token) {
  std::lock_guard<std::mutex> lk(mu_);
  if (access_token_ != token) {
    credentials_ = grpc::AccessTokenCredentials(token);
    access_token_ = std::move(token);
  }
  return credentials_;
}

StatusOr<std::shared_ptr<grpc::ClientContext>>
GrpcImpersonateServiceAccount::OnGetCallCredentials(
    std::shared_ptr<grpc::ClientContext> context,
    StatusOr<AccessToken> result) {
  if (!result) return std::move(result).status();
  context->set_credentials(UpdateCallCredentials(std::move(result->token)));
  return make_status_or(std::move(context));
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

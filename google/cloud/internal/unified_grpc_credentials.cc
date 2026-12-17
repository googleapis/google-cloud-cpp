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

#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/grpc_error_delegate.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/grpc_access_token_authentication.h"
#include "google/cloud/internal/grpc_api_key_authentication.h"
#include "google/cloud/internal/grpc_channel_credentials_authentication.h"
#include "google/cloud/internal/grpc_compute_engine_authentication.h"
#include "google/cloud/internal/grpc_impersonate_service_account.h"
#include "google/cloud/internal/grpc_service_account_authentication.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/log.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/str_cat.h"
#include <grpcpp/security/credentials.h>
#if __has_include(<grpcpp/version_info.h>)
#include <grpcpp/version_info.h>
#endif
#include <nlohmann/json.hpp>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace {

// Put this outside our own namespace to avoid conflicts when using a naked
// `ExternalAccountCredentials()` call.
std::shared_ptr<grpc::CallCredentials> GrpcExternalAccountCredentials(
    google::cloud::internal::ExternalAccountConfig const& cfg) {
  // The using directives are a deviation from the Google Style Guide. The
  // `ExternalAccountCredentials()` function appeared in gRPC 1.35, in the
  // `grpc::experimental` namespace. It was moved to the `grpc` namespace in
  // gRPC 1.36. We support gRPC >= 1.35. gRPC does not offer version macros
  // until gRPC 1.51. We think the minor deviation from the style guide is
  // justified in this case.
  using namespace ::grpc;                // NOLINT(google-build-using-namespace)
  using namespace ::grpc::experimental;  // NOLINT(google-build-using-namespace)
  return ExternalAccountCredentials(
      cfg.json_object(), cfg.options().get<google::cloud::ScopesOption>());
}

}  // namespace

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

class GrpcErrorCredentialsAuthentication : public GrpcAuthenticationStrategy {
 public:
  explicit GrpcErrorCredentialsAuthentication(ErrorCredentialsConfig const& cfg)
      : error_status_(std::move(cfg.status())) {}
  ~GrpcErrorCredentialsAuthentication() override = default;

  std::shared_ptr<grpc::Channel> CreateChannel(
      std::string const&, grpc::ChannelArguments const&) override {
    return grpc::CreateCustomChannel("error:///",
                                     grpc::InsecureChannelCredentials(), {});
  }
  bool RequiresConfigureContext() const override { return true; }
  Status ConfigureContext(grpc::ClientContext&) override {
    return error_status_;
  }
  future<StatusOr<std::shared_ptr<grpc::ClientContext>>> AsyncConfigureContext(
      std::shared_ptr<grpc::ClientContext>) override {
    return make_ready_future<StatusOr<std::shared_ptr<grpc::ClientContext>>>(
        error_status_);
  }

 private:
  Status error_status_;
};

namespace {

// The lookup below mirrors `oauth2_internal::GoogleDefaultCredentials()`. The
// REST helpers it would reuse are compiled into `rest_internal`, which depends
// on libcurl; `grpc_utils` does not link that library, so the lookup is
// duplicated here rather than adding the dependency.
std::string AdcFilePathFromEnvVarOrEmpty() {
  return GetEnv("GOOGLE_APPLICATION_CREDENTIALS").value_or("");
}

std::string AdcFilePathFromWellKnownPathOrEmpty() {
#ifdef _WIN32
  std::optional<std::string> const root = GetEnv("APPDATA");
  constexpr std::string_view kSuffix =
      "/gcloud/application_default_credentials.json";
#else
  std::optional<std::string> const root = GetEnv("HOME");
  constexpr std::string_view kSuffix =
      "/.config/gcloud/application_default_credentials.json";
#endif
  if (!root.has_value()) return "";
  return absl::StrCat(*root, kSuffix);
}

// gRPC's Google Default credentials accept a fixed set of `type` values; each
// of its credential factories checks the field again and returns null for
// anything else.
AdcLookup ClassifyAdcFile(std::string path, std::string contents) {
  AdcLookup lookup;
  lookup.path = std::move(path);
  lookup.contents = std::move(contents);
  nlohmann::json const json =
      nlohmann::json::parse(*lookup.contents, nullptr, false);
  if (json.is_discarded() || !json.is_object()) {
    lookup.source = AdcSource::kNotJsonObject;
    return lookup;
  }
  auto const type = json.find("type");
  if (type != json.end() && type->is_string()) {
    lookup.type = type->get<std::string>();
  }
  if (lookup.type == "service_account") {
    lookup.source = AdcSource::kServiceAccount;
  } else if (lookup.type == "authorized_user") {
    lookup.source = AdcSource::kAuthorizedUser;
  } else if (lookup.type == "external_account") {
    lookup.source = AdcSource::kExternalAccount;
  } else {
    lookup.source = AdcSource::kUnsupportedType;
  }
  return lookup;
}

// Mirrors `oauth2_internal::GetUniverseDomainFromCredentialsJson()` in
// `google/cloud/internal/oauth2_universe_domain.cc`. Kept separate because
// `google_cloud_cpp_grpc_utils` does not link `google_cloud_cpp_rest_internal`
// (libcurl); keep any changes to JSON `universe_domain` semantics in sync.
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

StatusOr<std::string> ParseJsonCredentialUniverseDomain(
    std::string const& contents, std::string_view source) {
  nlohmann::json const json = nlohmann::json::parse(contents, nullptr, false);
  if (json.is_discarded() || !json.is_object()) {
    return InvalidArgumentError(
        absl::StrCat("Cannot parse credentials from ", source,
                     ", it does not contain a JSON object."),
        GCP_ERROR_INFO());
  }
  return ExtractUniverseDomainFromJson(json);
}

// Resolves the client's effective universe domain
// (`GOOGLE_CLOUD_UNIVERSE_DOMAIN` > @p caller_options > GDU) and validates
// @p cred_options against it. Credential-only `UniverseDomainOption` cannot
// override the client's default GDU target because `PopulateCommonOptions()`
// never reads options from `UnifiedCredentialsOption`.
StatusOr<std::string> ResolveClientAndCredentialUniverseDomain(
    Options const& cred_options, Options const& caller_options) {
  StatusOr<std::string> client_ud =
      ResolveConfiguredUniverseDomain(caller_options);
  if (!client_ud) return std::move(client_ud).status();
  return ResolveConfiguredOrDefaultUniverseDomain(
      cred_options, Options{}.set<UniverseDomainOption>(*std::move(client_ud)));
}

Status ValidateJsonCredentialMatchesConfiguredOrDefaultUniverseDomain(
    std::string const& contents, std::string_view source,
    Options const& cred_options, Options const& caller_options) {
  StatusOr<std::string> cred_ud =
      ParseJsonCredentialUniverseDomain(contents, source);
  if (!cred_ud) return std::move(cred_ud).status();
  StatusOr<std::string> configured_ud =
      ResolveClientAndCredentialUniverseDomain(cred_options, caller_options);
  if (!configured_ud) return std::move(configured_ud).status();
  return CheckUniverseDomainMatch(*cred_ud, "credentials universe_domain",
                                  *configured_ud, "configured universe_domain");
}

Status ValidateExternalAccountJsonUrls(nlohmann::json const& json,
                                       std::string_view cred_ud,
                                       std::string_view source) {
  if (!IsGoogleDefaultUniverseDomain(cred_ud)) {
    auto const token_url_it = json.find("token_url");
    if (token_url_it == json.end()) {
      return InvalidArgumentError(
          absl::StrCat("Invalid ExternalAccountCredentials, the token_url "
                       "field is missing for non-default universe_domain (",
                       cred_ud, ") on data loaded from ", source),
          GCP_ERROR_INFO());
    }
    if (!token_url_it->is_string()) {
      return InvalidArgumentError(
          absl::StrCat("Invalid ExternalAccountCredentials, the token_url "
                       "field is not a string on data loaded from ",
                       source),
          GCP_ERROR_INFO());
    }
    Status token_url_status = ValidateTokenUriForUniverseDomain(
        token_url_it->get<std::string>(), cred_ud, "ExternalAccountCredentials",
        "token_url", source);
    if (!token_url_status.ok()) return token_url_status;
  }

  auto const imp_url_it = json.find("service_account_impersonation_url");
  if (imp_url_it != json.end()) {
    if (!imp_url_it->is_string()) {
      return InvalidArgumentError(
          absl::StrCat("Malformed `service_account_impersonation_url` field is "
                       "not a string on data from ",
                       source),
          GCP_ERROR_INFO());
    }
    StatusOr<ParsedIamImpersonationUrl> parsed =
        ParseIamImpersonationUrl(imp_url_it->get<std::string>(), source);
    if (!parsed) return std::move(parsed).status();
    Status match = CheckUniverseDomainMatch(
        parsed->universe_domain, "service_account_impersonation_url host",
        cred_ud, "credentials universe_domain");
    if (!match.ok()) return match;
  }
  return Status{};
}

Status ValidateExternalAccountJsonMatchesConfiguredOrDefaultUniverseDomain(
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
  StatusOr<std::string> configured_ud =
      ResolveClientAndCredentialUniverseDomain(cred_options, caller_options);
  if (!configured_ud) return std::move(configured_ud).status();
  Status match =
      CheckUniverseDomainMatch(*cred_ud, "credentials universe_domain",
                               *configured_ud, "configured universe_domain");
  if (!match.ok()) return match;
  return ValidateExternalAccountJsonUrls(json, *cred_ud, source);
}

Status ValidateAccessTokenMatchesConfiguredOrDefaultUniverseDomain(
    AccessTokenConfig const& cfg, Options const& caller_options) {
  StatusOr<std::optional<std::string>> token_ud_opt =
      GetExplicitUniverseDomainOption(cfg.options());
  if (!token_ud_opt) {
    return InvalidArgumentError(
        "universe_domain option in AccessTokenCredentials cannot be empty",
        GCP_ERROR_INFO());
  }
  std::string const token_ud =
      token_ud_opt->value_or(GoogleDefaultUniverseDomain());
  // Raw access tokens do not inherit caller UniverseDomainOption; verify
  // consistency against the configured (or default GDU) universe domain.
  StatusOr<std::string> configured_ud =
      ResolveConfiguredUniverseDomain(caller_options);
  if (!configured_ud) return std::move(configured_ud).status();
  return CheckUniverseDomainMatch(token_ud,
                                  "AccessTokenCredentials universe_domain",
                                  *configured_ud, "configured universe_domain");
}

bool HasValidatableAdcSource(AdcLookup const& adc) {
  switch (adc.source) {
    case AdcSource::kAuthorizedUser:
    case AdcSource::kServiceAccount:
    case AdcSource::kExternalAccount:
      return true;
    case AdcSource::kNone:
    case AdcSource::kNotJsonObject:
    case AdcSource::kUnsupportedType:
      return false;
  }
  return false;
}

Status ValidateAdcLookupUniverseDomain(
    AdcLookup const& adc, GoogleDefaultCredentialsConfig const& cfg,
    Options const& options) {
  switch (adc.source) {
    case AdcSource::kAuthorizedUser: {
      StatusOr<std::string> ud = ResolveAuthorizedUserAdcUniverseDomain(
          *adc.contents, *adc.path, cfg.options(), options);
      return std::move(ud).status();
    }
    case AdcSource::kServiceAccount:
      return ValidateJsonCredentialMatchesConfiguredOrDefaultUniverseDomain(
          *adc.contents, *adc.path, cfg.options(), options);
    case AdcSource::kExternalAccount:
      return ValidateExternalAccountJsonMatchesConfiguredOrDefaultUniverseDomain(
          *adc.contents, *adc.path, cfg.options(), options);
    case AdcSource::kNone:
    case AdcSource::kNotJsonObject:
    case AdcSource::kUnsupportedType:
      return Status{};
  }
  return Status{};
}

std::optional<AdcLookup> TryReadAdcFile(std::string path) {
  if (path.empty()) return std::nullopt;
  std::ifstream is(path);
  if (!is.is_open()) return std::nullopt;
  std::string contents(std::istreambuf_iterator<char>{is}, {});
  return ClassifyAdcFile(std::move(path), std::move(contents));
}

// Checks whether gRPC's `create_default_creds_from_path()` accepts the
// credentials in @p adc (stopping ADC fallback) rather than falling through to
// the well-known gcloud file.
bool GrpcAcceptsAdcFile(AdcLookup const& adc) {
  switch (adc.source) {
    case AdcSource::kServiceAccount:
      return grpc::ServiceAccountJWTAccessCredentials(*adc.contents) != nullptr;
    case AdcSource::kAuthorizedUser:
      return grpc::GoogleRefreshTokenCredentials(*adc.contents) != nullptr;
    case AdcSource::kExternalAccount:
      return GrpcExternalAccountCredentials(
                 ExternalAccountConfig(*adc.contents, Options{})) != nullptr;
    case AdcSource::kNone:
    case AdcSource::kNotJsonObject:
    case AdcSource::kUnsupportedType:
      return false;
  }
  return false;
}

// Validates that `grpc::GoogleDefaultCredentials()` will not load a
// universe-domain-mismatched or misconfigured ADC file. Mirrors gRPC's
// `CreateGoogleDefaultCallCredentials()` search order: if
// `GOOGLE_APPLICATION_CREDENTIALS` fails to produce valid call credentials,
// gRPC falls through to the well-known gcloud ADC file, so we check that file
// too. When neither file applies (e.g., Compute Engine fallback), still fails
// closed on empty or conflicting `UniverseDomainOption`.
Status ValidateGoogleDefaultCredentialsUniverseDomain(
    GoogleDefaultCredentialsConfig const& cfg, Options const& options) {
  std::optional<AdcLookup> env_adc;
  std::string env_path = AdcFilePathFromEnvVarOrEmpty();
  bool validated_env_adc = false;
  if (!env_path.empty()) {
    env_adc = TryReadAdcFile(std::move(env_path));
    if (env_adc.has_value() && HasValidatableAdcSource(*env_adc)) {
      Status status = ValidateAdcLookupUniverseDomain(*env_adc, cfg, options);
      if (!status.ok()) return status;
      validated_env_adc = true;
    }
  }

  // Defer `GrpcAcceptsAdcFile(*env_adc)` (which constructs a temporary gRPC
  // `CallCredentials` object) unless the well-known gcloud ADC file actually
  // exists and would be rejected on fallback.
  std::optional<AdcLookup> well_known_adc =
      TryReadAdcFile(AdcFilePathFromWellKnownPathOrEmpty());
  if (!well_known_adc.has_value() ||
      !HasValidatableAdcSource(*well_known_adc)) {
    if (validated_env_adc) return Status{};
    return ResolveClientAndCredentialUniverseDomain(cfg.options(), options)
        .status();
  }
  Status well_known_status =
      ValidateAdcLookupUniverseDomain(*well_known_adc, cfg, options);
  if (well_known_status.ok()) return Status{};
  if (env_adc.has_value() && GrpcAcceptsAdcFile(*env_adc)) return Status{};
  return well_known_status;
}

std::shared_ptr<GrpcAuthenticationStrategy> ErrorStrategy(Status status) {
  return std::make_shared<GrpcErrorCredentialsAuthentication>(
      ErrorCredentialsConfig{std::move(status)});
}

std::shared_ptr<grpc::ChannelCredentials> MakeSslCredentials(
    Options const& options) {
  grpc::SslCredentialsOptions ssl_options;
  std::optional<std::string> cainfo = LoadCAInfo(options);
  if (cainfo) ssl_options.pem_root_certs = std::move(*cainfo);
  return grpc::SslCredentials(ssl_options);
}

// gRPC's call-credential factories return nullptr on malformed input, and
// `grpc::CompositeChannelCredentials()` dereferences its argument without
// checking for null, so we validate @p call_creds first. @p factory names the
// gRPC factory for the error message.
std::shared_ptr<GrpcAuthenticationStrategy> TlsWithCallCredentials(
    Options const& options,
    std::shared_ptr<grpc::CallCredentials> const& call_creds,
    std::string_view factory, std::optional<std::string> const& path) {
  if (!call_creds) {
    return ErrorStrategy(InvalidArgumentError(
        absl::StrCat("Error creating ", factory,
                     " for Application Default Credentials",
                     path ? absl::StrCat(" from ", *path) : ""),
        GCP_ERROR_INFO()));
  }
  return std::make_shared<GrpcChannelCredentialsAuthentication>(
      grpc::CompositeChannelCredentials(MakeSslCredentials(options),
                                        call_creds));
}

// The strategy for `GrpcGoogleDefaultTlsOnlyOption`: the call credentials
// gRPC's `GoogleDefaultCredentials()` derives from Application Default
// Credentials (see `create_default_creds_from_path()` in gRPC), composed with
// TLS instead of letting gRPC choose between TLS and ALTS per endpoint. The
// error codes and messages follow the REST ADC loader.
std::shared_ptr<GrpcAuthenticationStrategy> MakeTlsGoogleDefaultStrategy(
    GoogleDefaultCredentialsConfig const& cfg, Options const& options) {
  StatusOr<AdcLookup> adc = LookupApplicationDefaultCredentials();
  if (!adc) return ErrorStrategy(std::move(adc).status());
  switch (adc->source) {
    case AdcSource::kNone: {
      StatusOr<std::string> ud =
          ResolveClientAndCredentialUniverseDomain(cfg.options(), options);
      if (!ud) return ErrorStrategy(std::move(ud).status());
      return TlsWithCallCredentials(
          options, grpc::GoogleComputeEngineCredentials(),
          "grpc::GoogleComputeEngineCredentials", adc->path);
    }
    case AdcSource::kServiceAccount: {
      Status status =
          ValidateJsonCredentialMatchesConfiguredOrDefaultUniverseDomain(
              *adc->contents, *adc->path, cfg.options(), options);
      if (!status.ok()) return ErrorStrategy(std::move(status));
      return TlsWithCallCredentials(
          options, grpc::ServiceAccountJWTAccessCredentials(*adc->contents),
          "grpc::ServiceAccountJWTAccessCredentials", adc->path);
    }
    case AdcSource::kAuthorizedUser: {
      StatusOr<std::string> ud = ResolveAuthorizedUserAdcUniverseDomain(
          *adc->contents, *adc->path, cfg.options(), options);
      if (!ud) return ErrorStrategy(std::move(ud).status());
      return TlsWithCallCredentials(
          options, grpc::GoogleRefreshTokenCredentials(*adc->contents),
          "grpc::GoogleRefreshTokenCredentials", adc->path);
    }
    case AdcSource::kExternalAccount: {
      Status status =
          ValidateExternalAccountJsonMatchesConfiguredOrDefaultUniverseDomain(
              *adc->contents, *adc->path, cfg.options(), options);
      if (!status.ok()) return ErrorStrategy(std::move(status));
      return TlsWithCallCredentials(
          options,
          GrpcExternalAccountCredentials(
              ExternalAccountConfig(*adc->contents, cfg.options())),
          "grpc::ExternalAccountCredentials", adc->path);
    }
    case AdcSource::kNotJsonObject:
      return ErrorStrategy(InvalidArgumentError(
          absl::StrCat("Cannot open credentials file ", *adc->path,
                       ", it does not contain a JSON object."),
          GCP_ERROR_INFO()));
    case AdcSource::kUnsupportedType:
      break;
  }
  return ErrorStrategy(InvalidArgumentError(
      absl::StrCat("Unsupported credential type (",
                   adc->type.value_or("no type given"),
                   ") when reading Application Default Credentials file from ",
                   *adc->path, "."),
      GCP_ERROR_INFO()));
}

// Returns a diagnostic reason if gRPC's Google Default credentials may load
// an Application Default Credentials file instead of using the metadata
// server, or `std::nullopt` if no such file can be loaded.
std::optional<std::string> AmbientGrpcAdcFileReason() {
  // gRPC skips a `GOOGLE_APPLICATION_CREDENTIALS` file it cannot load. Treat
  // any value as a file anyway, so the result does not depend on how gRPC
  // validates the file.
  if (!AdcFilePathFromEnvVarOrEmpty().empty()) {
    return "GOOGLE_APPLICATION_CREDENTIALS is set";
  }
  std::string const path = AdcFilePathFromWellKnownPathOrEmpty();
  if (path.empty()) return std::nullopt;
  std::error_code ec;
  file_status const gcloud_file_status = status(path, ec);
  // A home directory that is not a directory, such as `HOME=/dev/null`, cannot
  // hold the file. After any other error the file may still be there.
  if (ec) {
    if (ec == std::errc::not_a_directory) return std::nullopt;
    return absl::StrCat(
        "cannot inspect the well-known gcloud Application Default Credentials "
        "path (",
        ec.message(), ")");
  }
  // `status()` reports a path under a directory the process cannot search as
  // `file_type::unknown`, which `exists()` counts as present.
  if (gcloud_file_status.type() == file_type::unknown) {
    return "cannot determine whether the well-known gcloud Application "
           "Default Credentials file exists";
  }
  if (exists(gcloud_file_status)) {
#ifdef _WIN32
    return "the well-known gcloud Application Default Credentials file exists "
           "under %APPDATA%/gcloud";
#else
    return "the well-known gcloud Application Default Credentials file exists "
           "under $HOME/.config/gcloud";
#endif
  }
  return std::nullopt;
}

}  // namespace

StatusOr<AdcLookup> LookupApplicationDefaultCredentials() {
  std::string path = AdcFilePathFromEnvVarOrEmpty();
  if (path.empty()) {
    path = AdcFilePathFromWellKnownPathOrEmpty();
    std::error_code ec;
    if (path.empty() || !exists(status(path, ec))) return AdcLookup{};
  }
  std::ifstream is(path);
  if (!is.is_open()) {
    // We use kUnknown here because we don't know if the file does not exist,
    // or if we were unable to open it for some other reason.
    return UnknownError("Cannot open credentials file " + path,
                        GCP_ERROR_INFO());
  }
  std::string contents(std::istreambuf_iterator<char>{is}, {});
  return ClassifyAdcFile(std::move(path), std::move(contents));
}

StatusOr<std::string> ResolveJsonCredentialUniverseDomain(
    std::string const& contents, std::string_view source,
    Options const& cred_options, Options const& caller_options) {
  StatusOr<std::string> cred_ud =
      ParseJsonCredentialUniverseDomain(contents, source);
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

StatusOr<std::string> ResolveAuthorizedUserAdcUniverseDomain(
    std::string const& contents, std::string_view source,
    Options const& cred_options, Options const& caller_options) {
  StatusOr<std::string> ud = ResolveJsonCredentialUniverseDomain(
      contents, source, cred_options, caller_options);
  if (!ud) return std::move(ud).status();
  // gRPC's `grpc_google_refresh_token_credentials` hardcodes
  // `oauth2.googleapis.com` and ignores `token_uri`, so non-default universe
  // `authorized_user` ADC must fail closed to avoid sending refresh tokens to
  // the GDU OAuth2 endpoint.
  if (!IsGoogleDefaultUniverseDomain(*ud)) {
    return InvalidArgumentError(
        absl::StrCat("authorized_user Application Default Credentials are not "
                     "supported for non-default universe domain (",
                     *ud,
                     ") with gRPC transport because gRPC refresh token "
                     "credentials always use oauth2.googleapis.com"),
        GCP_ERROR_INFO());
  }
  return ud;
}

StatusOr<std::string> ResolveExternalAccountJsonUniverseDomain(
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
  Status url_status = ValidateExternalAccountJsonUrls(json, *cred_ud, source);
  if (!url_status.ok()) return url_status;
  return cred_ud;
}

std::optional<std::string> ComputeEngineGoogleDefaultFallbackReason(
    Options const& options) {
  if (options.get<GrpcGoogleDefaultTlsOnlyOption>()) {
    return "GrpcGoogleDefaultTlsOnlyOption is enabled";
  }
  // Like `LoadCAInfo()`, treat any `CARootsFilePathOption` as a request for
  // custom roots.
  if (options.has<CARootsFilePathOption>()) {
    return "CARootsFilePathOption is set";
  }
  // Check the filesystem last because it is the only guard that does I/O.
  return AmbientGrpcAdcFileReason();
}

std::shared_ptr<GrpcAuthenticationStrategy>
MakeComputeEngineAuthenticationStrategy(
    Options const& options,
    std::function<std::shared_ptr<grpc::ChannelCredentials>()> const&
        google_default_credentials_factory) {
  if (!options.get<GrpcComputeEngineUseGoogleDefaultOption>()) {
    return std::make_shared<GrpcComputeEngineAuthentication>(options);
  }
  if (std::optional<std::string> const reason =
          ComputeEngineGoogleDefaultFallbackReason(options)) {
    GCP_LOG(WARNING) << "Compute Engine credentials cannot use "
                        "grpc::GoogleDefaultCredentials() for ALTS; falling "
                        "back to TLS-only: "
                     << *reason;
    return std::make_shared<GrpcComputeEngineAuthentication>(options);
  }
  // gRPC returns null when it finds no credentials, for example on a host
  // without a metadata server. Keep the default strategy then: a channel
  // created with null credentials fails every RPC.
  std::shared_ptr<grpc::ChannelCredentials> credentials =
      google_default_credentials_factory();
  if (!credentials) {
    GCP_LOG(WARNING)
        << "Compute Engine credentials cannot use "
           "grpc::GoogleDefaultCredentials() for ALTS; falling back to "
           "TLS-only: grpc::GoogleDefaultCredentials() returned null";
    return std::make_shared<GrpcComputeEngineAuthentication>(options);
  }
  GCP_LOG(INFO) << "Compute Engine credentials using "
                   "grpc::GoogleDefaultCredentials() for ALTS-capable channel "
                   "credentials";
  return std::make_shared<GrpcChannelCredentialsAuthentication>(
      std::move(credentials));
}

std::shared_ptr<GrpcAuthenticationStrategy> CreateAuthenticationStrategy(
    google::cloud::CompletionQueue cq, Options const& options) {
  if (options.has<google::cloud::UnifiedCredentialsOption>()) {
    return google::cloud::internal::CreateAuthenticationStrategy(
        *options.get<google::cloud::UnifiedCredentialsOption>(), std::move(cq),
        options);
  }
  return google::cloud::internal::CreateAuthenticationStrategy(
      options.get<google::cloud::GrpcCredentialOption>());
}

std::shared_ptr<GrpcAuthenticationStrategy> CreateAuthenticationStrategy(
    Credentials const& credentials, CompletionQueue cq, Options options) {
  struct Visitor : public CredentialsVisitor {
    CompletionQueue cq;
    Options options;
    std::shared_ptr<GrpcAuthenticationStrategy> result;

    Visitor(CompletionQueue c, Options o)
        : cq(std::move(c)), options(std::move(o)) {}

    void visit(ErrorCredentialsConfig const& cfg) override {
      result = std::make_unique<GrpcErrorCredentialsAuthentication>(cfg);
    }
    void visit(InsecureCredentialsConfig const&) override {
      result = std::make_unique<GrpcChannelCredentialsAuthentication>(
          grpc::InsecureChannelCredentials());
    }
    void visit(GoogleDefaultCredentialsConfig const& cfg) override {
      if (options.get<GrpcGoogleDefaultTlsOnlyOption>()) {
        result = MakeTlsGoogleDefaultStrategy(cfg, options);
        return;
      }
      Status status =
          ValidateGoogleDefaultCredentialsUniverseDomain(cfg, options);
      if (!status.ok()) {
        result = ErrorStrategy(std::move(status));
        return;
      }
      result = std::make_unique<GrpcChannelCredentialsAuthentication>(
          grpc::GoogleDefaultCredentials());
    }
    void visit(AccessTokenConfig const& cfg) override {
      Status status =
          ValidateAccessTokenMatchesConfiguredOrDefaultUniverseDomain(cfg,
                                                                      options);
      if (!status.ok()) {
        result = ErrorStrategy(std::move(status));
        return;
      }
      result = std::make_unique<GrpcAccessTokenAuthentication>(
          cfg.access_token(), std::move(options));
    }
    void visit(ImpersonateServiceAccountConfig const& cfg) override {
      result = GrpcImpersonateServiceAccount::Create(std::move(cq), cfg,
                                                     std::move(options));
    }
    void visit(ServiceAccountConfig const& cfg) override {
      std::string file_contents;
      std::string const* contents = nullptr;
      std::string_view source = "ServiceAccountCredentials";
      if (cfg.file_path().has_value()) {
        std::ifstream is(*cfg.file_path());
        if (!is.is_open()) {
          // We use kUnknown here because we don't know if the file does not
          // exist, or if we were unable to open it for some other reason.
          result = ErrorStrategy(
              UnknownError("Cannot open credentials file " + *cfg.file_path(),
                           GCP_ERROR_INFO()));
          return;
        }
        file_contents.assign(std::istreambuf_iterator<char>{is}, {});
        contents = &file_contents;
        source = *cfg.file_path();
      } else if (cfg.json_object().has_value()) {
        contents = &*cfg.json_object();
      } else {
        result = ErrorStrategy(InternalError(
            "ServiceAccountConfig has neither json_object nor file_path",
            GCP_ERROR_INFO()));
        return;
      }
      Status status =
          ValidateJsonCredentialMatchesConfiguredOrDefaultUniverseDomain(
              *contents, source, cfg.options(), options);
      if (!status.ok()) {
        result = ErrorStrategy(std::move(status));
        return;
      }
      result = std::make_unique<GrpcServiceAccountAuthentication>(
          *contents, std::move(options));
    }
    void visit(ExternalAccountConfig const& cfg) override {
      Status status =
          ValidateExternalAccountJsonMatchesConfiguredOrDefaultUniverseDomain(
              cfg.json_object(), "ExternalAccountCredentials", cfg.options(),
              options);
      if (!status.ok()) {
        result = ErrorStrategy(std::move(status));
        return;
      }
      std::shared_ptr<grpc::CallCredentials> external_account_creds =
          GrpcExternalAccountCredentials(cfg);
      if (!external_account_creds) {
        result = ErrorStrategy(InvalidArgumentError(
            "Error creating grpc::ExternalAccountCredentials",
            GCP_ERROR_INFO()));
        return;
      }
      result = std::make_unique<GrpcChannelCredentialsAuthentication>(
          grpc::CompositeChannelCredentials(MakeSslCredentials(options),
                                            std::move(external_account_creds)));
    }
    void visit(ApiKeyConfig const& cfg) override {
      result = std::make_unique<GrpcApiKeyAuthentication>(cfg.api_key());
    }
    void visit(ComputeEngineCredentialsConfig const& cfg) override {
      StatusOr<std::string> ud =
          ResolveClientAndCredentialUniverseDomain(cfg.options(), options);
      if (!ud) {
        result = ErrorStrategy(std::move(ud).status());
        return;
      }
      // A lambda, not the function: some gRPC versions declare it with a
      // defaulted parameter.
      result = MakeComputeEngineAuthenticationStrategy(
          options, [] { return grpc::GoogleDefaultCredentials(); });
    }
    void visit(AuthorizedUserConfig const&) override {
      result = std::make_unique<GrpcErrorCredentialsAuthentication>(
          ErrorCredentialsConfig{UnimplementedError(
              "User account credentials (MakeUserAccountCredentials) are not "
              "supported with gRPC transport. Use Google Default Credentials "
              "or Access Token Credentials instead.",
              GCP_ERROR_INFO())});
    }
    void visit(GDCHServiceAccountConfig const& cfg) override {
#if defined(GRPC_CPP_VERSION_MAJOR) && \
    (GRPC_CPP_VERSION_MAJOR > 1 ||     \
     (GRPC_CPP_VERSION_MAJOR == 1 && GRPC_CPP_VERSION_MINOR >= 84))
      std::string json_contents;
      if (cfg.file_path().has_value()) {
        std::ifstream is(*cfg.file_path());
        if (!is.is_open()) {
          result = std::make_unique<GrpcErrorCredentialsAuthentication>(
              ErrorCredentialsConfig{UnknownError(
                  "Cannot open credentials file " + *cfg.file_path(),
                  GCP_ERROR_INFO())});
          return;
        }
        json_contents = std::string{std::istreambuf_iterator<char>{is}, {}};
      } else if (!cfg.json_object().empty()) {
        json_contents = cfg.json_object();
      } else {
        result = std::make_unique<GrpcErrorCredentialsAuthentication>(
            ErrorCredentialsConfig{
                InternalError("GDCHServiceAccountConfig has neither "
                              "json_object nor file_path",
                              GCP_ERROR_INFO())});
        return;
      }

      std::shared_ptr<grpc::CallCredentials> gdch_creds =
          grpc::GDCHServiceAccountCredentials(json_contents, cfg.audience());
      if (!gdch_creds) {
        result = std::make_unique<GrpcErrorCredentialsAuthentication>(
            ErrorCredentialsConfig{InternalError(
                "Error creating grpc::GDCHServiceAccountCredentials",
                GCP_ERROR_INFO())});
        return;
      }

      std::string ca_cert_path;
      nlohmann::json j = nlohmann::json::parse(json_contents, nullptr, false);
      if (!j.is_discarded() && j.is_object()) {
        auto it = j.find("ca_cert_path");
        if (it != j.end() && it->is_string()) {
          ca_cert_path = it->get<std::string>();
        }
      }
      std::shared_ptr<grpc::ChannelCredentials> ssl_creds;
      if (!ca_cert_path.empty()) {
        std::ifstream is(ca_cert_path);
        if (!is.is_open()) {
          result = std::make_unique<GrpcErrorCredentialsAuthentication>(
              ErrorCredentialsConfig{UnknownError(
                  "Cannot open CA certificate file " + ca_cert_path,
                  GCP_ERROR_INFO())});
          return;
        }
        grpc::SslCredentialsOptions ssl_options;
        ssl_options.pem_root_certs =
            std::string{std::istreambuf_iterator<char>{is.rdbuf()}, {}};
        ssl_creds = grpc::SslCredentials(ssl_options);
      } else {
        ssl_creds = MakeSslCredentials(options);
      }
      result = std::make_unique<GrpcChannelCredentialsAuthentication>(
          grpc::CompositeChannelCredentials(ssl_creds, gdch_creds));
#else
      (void)cfg;
      result = std::make_unique<GrpcErrorCredentialsAuthentication>(
          ErrorCredentialsConfig{UnimplementedError(
              "GDCHServiceAccountCredentials require gRPC v1.84.0 or greater",
              GCP_ERROR_INFO())});
#endif
    }

  } visitor(std::move(cq), std::move(options));

  CredentialsVisitor::dispatch(credentials, visitor);
  return std::move(visitor.result);
}

std::shared_ptr<GrpcAuthenticationStrategy> CreateAuthenticationStrategy(
    std::shared_ptr<grpc::ChannelCredentials> const& credentials) {
  return std::make_shared<GrpcChannelCredentialsAuthentication>(credentials);
}

std::optional<std::string> LoadCAInfo(Options const& opts) {
  if (!opts.has<CARootsFilePathOption>()) return std::nullopt;
  std::ifstream is(opts.get<CARootsFilePathOption>());
  return std::string{std::istreambuf_iterator<char>{is.rdbuf()}, {}};
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

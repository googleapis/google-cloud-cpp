// Copyright 2023 Google LLC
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

#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/strip.h"
#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {
constexpr std::string_view kGoogleDefaultUniverse = "googleapis.com";
constexpr std::string_view kGoogleDefaultUniverseSuffix = ".googleapis.com";

bool HasControlOrWhitespace(std::string_view value) {
  return std::any_of(value.begin(), value.end(), [](char c) {
    auto const uc = static_cast<unsigned char>(c);
    return uc <= 0x20 || uc == 0x7f;
  });
}

bool IsValidHostname(std::string_view host) {
  if (host.empty()) return false;
  for (std::string_view const label : absl::StrSplit(host, '.')) {
    if (label.empty()) return false;
    if (label.front() == '-' || label.back() == '-') return false;
    for (char const c : label) {
      if (!absl::ascii_isalnum(static_cast<unsigned char>(c)) && c != '-') {
        return false;
      }
    }
  }
  return true;
}

bool IsValidPort(std::string_view port) {
  if (port.empty()) return false;
  return std::all_of(port.begin(), port.end(), [](char c) {
    return absl::ascii_isdigit(static_cast<unsigned char>(c));
  });
}

bool IsValidIpv6Literal(std::string_view literal) {
  if (literal.empty()) return false;
  return std::all_of(literal.begin(), literal.end(), [](char c) {
    auto const uc = static_cast<unsigned char>(c);
    return absl::ascii_isxdigit(uc) || c == ':' || c == '.';
  });
}

std::optional<std::string_view> ExtractValidatedTokenUriHost(
    std::string_view uri) {
  if (HasControlOrWhitespace(uri)) return std::nullopt;

  constexpr std::string_view kHttpsPrefix = "https://";
  constexpr std::string_view kHttpPrefix = "http://";
  if (absl::StartsWithIgnoreCase(uri, kHttpsPrefix)) {
    uri.remove_prefix(kHttpsPrefix.size());
  } else if (absl::StartsWithIgnoreCase(uri, kHttpPrefix)) {
    uri.remove_prefix(kHttpPrefix.size());
  } else {
    return std::nullopt;
  }

  std::size_t const authority_end = uri.find_first_of("/?#\\");
  if (authority_end != std::string_view::npos && uri[authority_end] == '\\') {
    return std::nullopt;
  }
  return ExtractValidatedAuthorityHost(uri.substr(0, authority_end));
}

bool IsGoogleDefaultUniverseHost(std::string_view host) {
  return IsGoogleapisHost(host) ||
         absl::EqualsIgnoreCase(host, "accounts.google.com") ||
         absl::EndsWithIgnoreCase(host, ".accounts.google.com");
}
}  // namespace

std::string GoogleDefaultUniverseDomain() {
  return std::string(kGoogleDefaultUniverse);
}

bool IsGoogleDefaultUniverseDomain(std::string_view universe_domain) {
  return absl::EqualsIgnoreCase(universe_domain, kGoogleDefaultUniverse);
}

bool IsGoogleapisHost(std::string_view host) {
  return IsGoogleDefaultUniverseDomain(host) ||
         (host.size() > kGoogleDefaultUniverseSuffix.size() &&
          absl::EndsWithIgnoreCase(host, kGoogleDefaultUniverseSuffix));
}

std::optional<std::string_view> ExtractValidatedAuthorityHost(
    std::string_view authority) {
  if (authority.empty() || HasControlOrWhitespace(authority)) {
    return std::nullopt;
  }
  if (authority.find_first_of("@%/?#\\") != std::string_view::npos) {
    return std::nullopt;
  }

  if (authority.front() == '[') {
    std::size_t const close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos) return std::nullopt;
    std::string_view const literal = authority.substr(1, close_bracket - 1);
    if (!IsValidIpv6Literal(literal)) return std::nullopt;
    std::string_view const rest = authority.substr(close_bracket + 1);
    if (!rest.empty()) {
      if (rest.front() != ':' || !IsValidPort(rest.substr(1))) {
        return std::nullopt;
      }
    }
    return authority.substr(0, close_bracket + 1);
  }

  std::string_view host = authority;
  if (std::size_t const port_pos = authority.find(':');
      port_pos != std::string_view::npos) {
    if (!IsValidPort(authority.substr(port_pos + 1))) return std::nullopt;
    host = authority.substr(0, port_pos);
  }
  if (!host.empty() && host.back() == '.') host.remove_suffix(1);
  if (!IsValidHostname(host)) return std::nullopt;
  return host;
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

StatusOr<std::string> ResolveConfiguredOrDefaultUniverseDomain(
    Options const& cred_options, Options const& caller_options) {
  StatusOr<std::optional<std::string>> configured_ud =
      ResolveExplicitConfiguredUniverseDomain(cred_options, caller_options);
  if (!configured_ud) return std::move(configured_ud).status();
  return configured_ud->value_or(GoogleDefaultUniverseDomain());
}

StatusOr<std::string> ResolveConfiguredUniverseDomain(Options const& options) {
  return ResolveConfiguredOrDefaultUniverseDomain(options, Options{});
}

StatusOr<ParsedIamImpersonationUrl> ParseIamImpersonationUrl(
    std::string_view url, std::string_view source) {
  std::string const source_suffix =
      source.empty() ? std::string{} : absl::StrCat(" on data from ", source);
  auto malformed_url = [&](std::string_view detail) {
    return InvalidArgumentError(
        absl::StrCat("Malformed `service_account_impersonation_url` field "
                     "contents",
                     source_suffix, detail.empty() ? "" : ": ", detail),
        GCP_ERROR_INFO());
  };

  if (HasControlOrWhitespace(url)) {
    return malformed_url("contains whitespace or control characters");
  }

  constexpr std::string_view kHttpsPrefix = "https://";
  if (!absl::StartsWithIgnoreCase(url, kHttpsPrefix)) {
    return malformed_url("must use the https scheme");
  }
  std::string_view const without_scheme = url.substr(kHttpsPrefix.size());
  std::size_t const path_start = without_scheme.find('/');
  if (path_start == std::string_view::npos) {
    return malformed_url("missing path");
  }

  std::string_view authority = without_scheme.substr(0, path_start);
  std::string_view const path = without_scheme.substr(path_start);
  if (authority.empty() ||
      authority.find_first_of("@%?#\\") != std::string_view::npos) {
    return malformed_url("invalid host");
  }
  if (std::size_t const port_pos = authority.find(':');
      port_pos != std::string_view::npos) {
    if (authority.substr(port_pos) != ":443") {
      return malformed_url("unsupported port");
    }
    authority = authority.substr(0, port_pos);
  }

  std::string host = absl::AsciiStrToLower(authority);
  if (!host.empty() && host.back() == '.') host.pop_back();
  std::string_view universe_domain = host;
  if (!absl::ConsumePrefix(&universe_domain, "iamcredentials.") ||
      !IsValidHostname(universe_domain)) {
    return malformed_url("host must be `iamcredentials.<universe_domain>`");
  }
  if (absl::StartsWith(universe_domain, "mtls.") ||
      absl::StartsWith(universe_domain, "rep.") ||
      absl::StrContains(universe_domain, ".rep.")) {
    return malformed_url(
        "mTLS and regional hosts are not supported; host must be "
        "`iamcredentials.<universe_domain>`");
  }

  if (path.find_first_of("?#") != std::string_view::npos) {
    return malformed_url("unexpected query or fragment");
  }
  std::size_t const last_slash = path.rfind('/');
  // In the url, after the last slash, it is in the format of
  // `service_account[:action]`.
  std::string_view const service_account_action = path.substr(last_slash + 1);
  std::size_t const colon = service_account_action.rfind(':');
  std::size_t const end =
      colon == std::string_view::npos ? service_account_action.size() : colon;
  std::string_view const service_account =
      service_account_action.substr(0, end);
  if (service_account.empty()) {
    return malformed_url("missing service account");
  }

  return ParsedIamImpersonationUrl{
      /*.universe_domain=*/std::string(universe_domain),
      /*.service_account=*/std::string(service_account),
  };
}

Status ValidateTokenUriForUniverseDomain(std::string_view token_uri,
                                         std::string_view universe_domain,
                                         std::string_view credential_type,
                                         std::string_view field_name,
                                         std::string_view source) {
  std::string const source_suffix =
      source.empty() ? std::string{}
                     : absl::StrCat(" on data loaded from ", source);
  if (token_uri.empty()) {
    return InvalidArgumentError(
        absl::StrCat("Invalid ", credential_type, ", the ", field_name,
                     " field is empty", source_suffix),
        GCP_ERROR_INFO());
  }
  if (IsGoogleDefaultUniverseDomain(universe_domain)) {
    return Status{};
  }
  std::optional<std::string_view> const host =
      ExtractValidatedTokenUriHost(token_uri);
  if (!host.has_value()) {
    return InvalidArgumentError(
        absl::StrCat("Invalid ", credential_type, ", malformed ", field_name,
                     " for non-default universe_domain (", universe_domain, ")",
                     source_suffix),
        GCP_ERROR_INFO());
  }
  if (IsGoogleDefaultUniverseHost(*host)) {
    return InvalidArgumentError(
        absl::StrCat("Invalid ", credential_type,
                     ", non-default universe_domain (", universe_domain,
                     ") cannot use a Google Default Universe ", field_name,
                     source_suffix),
        GCP_ERROR_INFO());
  }
  return Status{};
}

std::string UniverseDomainEndpoint(std::string gdu_endpoint,
                                   Options const& options) {
  std::optional<std::string> ud = GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (!ud || ud->empty()) {
    if (!options.has<UniverseDomainOption>()) return gdu_endpoint;
    ud = options.get<UniverseDomainOption>();
  }
  // Support both "foo.googleapis.com" and "foo.googleapis.com."
  return absl::StrCat(absl::StripSuffix(absl::StripSuffix(gdu_endpoint, "."),
                                        ".googleapis.com"),
                      ".", *ud);
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

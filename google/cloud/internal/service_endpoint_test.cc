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
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AllOf;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Optional;

TEST(GoogleDefaultUniverseDomain, MatchesDefaultCaseInsensitively) {
  EXPECT_THAT(GoogleDefaultUniverseDomain(), Eq("googleapis.com"));
  EXPECT_TRUE(IsGoogleDefaultUniverseDomain("googleapis.com"));
  EXPECT_TRUE(IsGoogleDefaultUniverseDomain("GOOGLEAPIS.COM"));
  EXPECT_TRUE(IsGoogleDefaultUniverseDomain("GoogleApis.Com"));
  EXPECT_FALSE(IsGoogleDefaultUniverseDomain("test-ud.net"));
  EXPECT_FALSE(IsGoogleDefaultUniverseDomain(""));
}

TEST(IsGoogleapisHost, MatchesGoogleapisAndSubdomainsOnly) {
  EXPECT_TRUE(IsGoogleapisHost("googleapis.com"));
  EXPECT_TRUE(IsGoogleapisHost("GOOGLEAPIS.COM"));
  EXPECT_TRUE(IsGoogleapisHost("storage.googleapis.com"));
  EXPECT_TRUE(IsGoogleapisHost("PRIVATE.GOOGLEAPIS.COM"));
  EXPECT_TRUE(IsGoogleapisHost("iamcredentials-test.p.googleapis.com"));

  EXPECT_FALSE(IsGoogleapisHost(""));
  EXPECT_FALSE(IsGoogleapisHost(".googleapis.com"));
  EXPECT_FALSE(IsGoogleapisHost("notgoogleapis.com"));
  EXPECT_FALSE(IsGoogleapisHost("googleapis.com.example.com"));
  EXPECT_FALSE(IsGoogleapisHost("storage.googleapis.com."));
  EXPECT_FALSE(IsGoogleapisHost("accounts.google.com"));
  EXPECT_FALSE(IsGoogleapisHost("sub.accounts.google.com"));
}

TEST(ExtractValidatedAuthorityHost, ValidAuthorities) {
  EXPECT_THAT(ExtractValidatedAuthorityHost("googleapis.com"),
              Optional(Eq("googleapis.com")));
  EXPECT_THAT(ExtractValidatedAuthorityHost("my-host.googleapis.com"),
              Optional(Eq("my-host.googleapis.com")));
  EXPECT_THAT(ExtractValidatedAuthorityHost("PRIVATE.GOOGLEAPIS.COM:443"),
              Optional(Eq("PRIVATE.GOOGLEAPIS.COM")));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com."),
              Optional(Eq("private.googleapis.com")));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com.:443"),
              Optional(Eq("private.googleapis.com")));
  EXPECT_THAT(ExtractValidatedAuthorityHost("127.0.0.1:8080"),
              Optional(Eq("127.0.0.1")));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[::1]"), Optional(Eq("[::1]")));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[::1]:8443"),
              Optional(Eq("[::1]")));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[::ffff:127.0.0.1]"),
              Optional(Eq("[::ffff:127.0.0.1]")));
}

TEST(ExtractValidatedAuthorityHost, RejectsInvalidAuthorities) {
  EXPECT_THAT(ExtractValidatedAuthorityHost(""), Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost(" private.googleapis.com"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com "),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com\t"),
              Eq(std::nullopt));
  EXPECT_THAT(
      ExtractValidatedAuthorityHost(std::string_view("a.googleapis.com\x7f")),
      Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("user@private.googleapis.com"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.google%61pis.com"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com/v1"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com?a=b"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com#f"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com\\evil"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com:"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com:notaport"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com:443:443"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost(":443"), Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost(".googleapis.com"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("private.googleapis.com.."),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("foo..googleapis.com"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("bad_host.googleapis.com"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("-bad.googleapis.com"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("bad-.googleapis.com"),
              Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[]"), Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[::1"), Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[::1]:"), Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[::1]:bad"), Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[::1]extra"), Eq(std::nullopt));
  EXPECT_THAT(ExtractValidatedAuthorityHost("[invalid]"), Eq(std::nullopt));
}

TEST(GetExplicitUniverseDomainOption, UnsetEmptyAndNonEmpty) {
  EXPECT_THAT(GetExplicitUniverseDomainOption(Options{}),
              IsOkAndHolds(Eq(std::nullopt)));
  EXPECT_THAT(GetExplicitUniverseDomainOption(
                  Options{}.set<UniverseDomainOption>("opt-ud.net")),
              IsOkAndHolds(Optional(Eq("opt-ud.net"))));
  EXPECT_THAT(
      GetExplicitUniverseDomainOption(Options{}.set<UniverseDomainOption>("")),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("universe_domain option cannot be empty")));
}

TEST(CheckUniverseDomainMatch, MatchesCaseInsensitivelyAndRejectsMismatch) {
  EXPECT_THAT(CheckUniverseDomainMatch("my-ud.net", "lhs", "my-ud.net", "rhs"),
              IsOk());
  EXPECT_THAT(CheckUniverseDomainMatch("my-ud.net", "lhs", "MY-UD.NET", "rhs"),
              IsOk());
  EXPECT_THAT(
      CheckUniverseDomainMatch("test-ud-a.net", "credentials universe_domain",
                               "test-ud-b.net", "configured universe_domain"),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Universe domain mismatch"),
                     HasSubstr("credentials universe_domain (test-ud-a.net)"),
                     HasSubstr("configured universe_domain (test-ud-b.net)"))));
}

TEST(ResolveExplicitConfiguredUniverseDomain, PrecedenceAndConflicts) {
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    EXPECT_THAT(ResolveExplicitConfiguredUniverseDomain(Options{}, Options{}),
                IsOkAndHolds(Eq(std::nullopt)));
    EXPECT_THAT(
        ResolveExplicitConfiguredUniverseDomain(
            Options{}.set<UniverseDomainOption>("cred-ud.net"), Options{}),
        IsOkAndHolds(Optional(Eq("cred-ud.net"))));
    EXPECT_THAT(
        ResolveExplicitConfiguredUniverseDomain(
            Options{}, Options{}.set<UniverseDomainOption>("caller-ud.net")),
        IsOkAndHolds(Optional(Eq("caller-ud.net"))));
    EXPECT_THAT(ResolveExplicitConfiguredUniverseDomain(
                    Options{}.set<UniverseDomainOption>("my-ud.net"),
                    Options{}.set<UniverseDomainOption>("MY-UD.NET")),
                IsOkAndHolds(Optional(Eq("my-ud.net"))));
    EXPECT_THAT(ResolveExplicitConfiguredUniverseDomain(
                    Options{}.set<UniverseDomainOption>(""), Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
    EXPECT_THAT(ResolveExplicitConfiguredUniverseDomain(
                    Options{}, Options{}.set<UniverseDomainOption>("")),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
    EXPECT_THAT(
        ResolveExplicitConfiguredUniverseDomain(
            Options{}.set<UniverseDomainOption>("cred-ud.net"),
            Options{}.set<UniverseDomainOption>("caller-ud.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("cred-ud.net"), HasSubstr("caller-ud.net"))));
  }

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
    EXPECT_THAT(ResolveExplicitConfiguredUniverseDomain(
                    Options{}.set<UniverseDomainOption>("cred-ud.net"),
                    Options{}.set<UniverseDomainOption>("caller-ud.net")),
                IsOkAndHolds(Optional(Eq("env-ud.net"))));
  }

  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "");
    EXPECT_THAT(
        ResolveExplicitConfiguredUniverseDomain(
            Options{}.set<UniverseDomainOption>("cred-ud.net"), Options{}),
        IsOkAndHolds(Optional(Eq("cred-ud.net"))));
    EXPECT_THAT(ResolveExplicitConfiguredUniverseDomain(Options{}, Options{}),
                IsOkAndHolds(Eq(std::nullopt)));
  }
}

TEST(ResolveConfiguredOrDefaultUniverseDomain, DefaultsAndFailsClosed) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  EXPECT_THAT(ResolveConfiguredOrDefaultUniverseDomain(Options{}, Options{}),
              IsOkAndHolds(Eq("googleapis.com")));
  EXPECT_THAT(ResolveConfiguredOrDefaultUniverseDomain(
                  Options{}, Options{}.set<UniverseDomainOption>("my-ud.net")),
              IsOkAndHolds(Eq("my-ud.net")));
  EXPECT_THAT(ResolveConfiguredOrDefaultUniverseDomain(
                  Options{}.set<UniverseDomainOption>("cred-ud.net"),
                  Options{}.set<UniverseDomainOption>("caller-ud.net")),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("Universe domain mismatch")));
}

TEST(ResolveConfiguredUniverseDomain, DefaultsToGdu) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  EXPECT_THAT(ResolveConfiguredUniverseDomain(Options{}),
              IsOkAndHolds(Eq("googleapis.com")));
}

TEST(ResolveConfiguredUniverseDomain, UsesOptionWhenEnvUnset) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  EXPECT_THAT(ResolveConfiguredUniverseDomain(
                  Options{}.set<UniverseDomainOption>("opt-ud.net")),
              IsOkAndHolds(Eq("opt-ud.net")));
}

TEST(ResolveConfiguredUniverseDomain, EnvOverridesOption) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  EXPECT_THAT(ResolveConfiguredUniverseDomain(
                  Options{}.set<UniverseDomainOption>("opt-ud.net")),
              IsOkAndHolds(Eq("env-ud.net")));
}

TEST(ResolveConfiguredUniverseDomain, EmptyEnvFallsBackToOptionOrGdu) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "");
  EXPECT_THAT(ResolveConfiguredUniverseDomain(
                  Options{}.set<UniverseDomainOption>("opt-ud.net")),
              IsOkAndHolds(Eq("opt-ud.net")));
  EXPECT_THAT(ResolveConfiguredUniverseDomain(Options{}),
              IsOkAndHolds(Eq("googleapis.com")));
}

TEST(ResolveConfiguredUniverseDomain, RejectsEmptyOption) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  EXPECT_THAT(
      ResolveConfiguredUniverseDomain(Options{}.set<UniverseDomainOption>("")),
      StatusIs(StatusCode::kInvalidArgument,
               HasSubstr("universe_domain option cannot be empty")));
}

TEST(UniverseDomainEndpoint, WithoutUniverseDomainOption) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::string ep = UniverseDomainEndpoint("foo.googleapis.com.", Options{});
  EXPECT_THAT(ep, Eq("foo.googleapis.com."));

  ep = UniverseDomainEndpoint("foo.googleapis.com", Options{});
  EXPECT_THAT(ep, Eq("foo.googleapis.com"));
}

TEST(UniverseDomainEndpoint, WithUniverseDomainOption) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::string ep = UniverseDomainEndpoint(
      "foo.googleapis.com.", Options{}.set<UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(ep, Eq("foo.my-ud.net"));

  ep = UniverseDomainEndpoint("foo.googleapis.com",
                              Options{}.set<UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(ep, Eq("foo.my-ud.net"));
}

TEST(UniverseDomainEndpoint, WithUniverseDomainEnvVar) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  std::string ep = UniverseDomainEndpoint("foo.googleapis.com.", Options{});
  EXPECT_THAT(ep, Eq("foo.env-ud.net"));

  ep = UniverseDomainEndpoint("foo.googleapis.com", Options{});
  EXPECT_THAT(ep, Eq("foo.env-ud.net"));
}

TEST(UniverseDomainEndpoint, EmptyUniverseDomainEnvVar) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "");
  std::string ep = UniverseDomainEndpoint("foo.googleapis.com.", Options{});
  EXPECT_THAT(ep, Eq("foo.googleapis.com."));

  ep = UniverseDomainEndpoint("foo.googleapis.com", Options{});
  EXPECT_THAT(ep, Eq("foo.googleapis.com"));

  ep = UniverseDomainEndpoint("foo.googleapis.com",
                              Options{}.set<UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(ep, Eq("foo.my-ud.net"));
}

TEST(UniverseDomainEndpoint, EnvVarOverridesUniverseDomainOption) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  std::string ep = UniverseDomainEndpoint(
      "foo.googleapis.com.", Options{}.set<UniverseDomainOption>("opt-ud.net"));
  EXPECT_THAT(ep, Eq("foo.env-ud.net"));

  ep = UniverseDomainEndpoint(
      "foo.googleapis.com", Options{}.set<UniverseDomainOption>("opt-ud.net"));
  EXPECT_THAT(ep, Eq("foo.env-ud.net"));
}

TEST(ParseIamImpersonationUrl, ValidUrls) {
  struct Case {
    std::string url;
    std::string expected_universe_domain;
    std::string expected_service_account;
  };
  std::vector<Case> const cases = {
      {
          "https://iamcredentials.googleapis.com/v1/projects/-/"
          "serviceAccounts/sa@proj.iam.gserviceaccount.com:generateAccessToken",
          "googleapis.com",
          "sa@proj.iam.gserviceaccount.com",
      },
      {
          "https://iamcredentials.googleapis.com/v1/projects/-/"
          "serviceAccounts/sa@proj.iam.gserviceaccount.com",
          "googleapis.com",
          "sa@proj.iam.gserviceaccount.com",
      },
      {
          "https://iamcredentials.my-ud.net/v1/projects/-/serviceAccounts/"
          "sa@proj.iam.gserviceaccount.com:generateAccessToken",
          "my-ud.net",
          "sa@proj.iam.gserviceaccount.com",
      },
      {
          "HTTPS://IAMCREDENTIALS.MY-UD.NET:443/v1/projects/-/"
          "serviceAccounts/sa@proj.iam.gserviceaccount.com:generateAccessToken",
          "my-ud.net",
          "sa@proj.iam.gserviceaccount.com",
      },
      {
          "https://iamcredentials.my-ud.net./v1/projects/-/serviceAccounts/"
          "sa@proj.iam.gserviceaccount.com:generateIdToken",
          "my-ud.net",
          "sa@proj.iam.gserviceaccount.com",
      },
      {
          "https://iamcredentials.my-ud.net.:443/v1/projects/-/"
          "serviceAccounts/sa@proj.iam.gserviceaccount.com:generateAccessToken",
          "my-ud.net",
          "sa@proj.iam.gserviceaccount.com",
      },
  };
  for (Case const& tc : cases) {
    SCOPED_TRACE(tc.url);
    StatusOr<ParsedIamImpersonationUrl> parsed =
        ParseIamImpersonationUrl(tc.url, "test-source");
    ASSERT_THAT(parsed, IsOk());
    EXPECT_THAT(parsed->universe_domain, Eq(tc.expected_universe_domain));
    EXPECT_THAT(parsed->service_account, Eq(tc.expected_service_account));
  }
}

TEST(ParseIamImpersonationUrl, RejectsInvalidUrls) {
  std::string const path =
      "/v1/projects/-/serviceAccounts/"
      "sa@proj.iam.gserviceaccount.com:generateAccessToken";
  std::string const missing_sa_path =
      "/v1/projects/-/serviceAccounts/:generateAccessToken";
  std::vector<std::string> const bad_urls = {
      "",
      "http://iamcredentials.googleapis.com" + path,
      "ftp://iamcredentials.googleapis.com" + path,
      "iamcredentials.googleapis.com" + path,
      "https://evil.example.com" + path,
      "https://iamcredentials.googleapis.com:8443" + path,
      "https://iamcredentials.googleapis.com:80" + path,
      "https://iamcredentials.googleapis.com:443:443" + path,
      "https://iamcredentials.googleapis.com:" + path,
      "https://iamcredentials.mtls.googleapis.com" + path,
      "https://iamcredentials.mtls.my-ud.net" + path,
      "https://iamcredentials.rep.googleapis.com" + path,
      "https://iamcredentials.us-central1.rep.googleapis.com" + path,
      "https://iamcredentials.us-central1.rep.my-ud.net" + path,
      " https://iamcredentials.googleapis.com" + path,
      "https://iamcredentials.googleapis.com" + path + " ",
      "https://iamcredentials.googleapis.com\t" + path,
      "https://iamcredentials.googleapis.com\n" + path,
      std::string("https://iamcredentials.googleapis.com\x7f") + path,
      "https://iamcredentials.googleapis.com@evil.com" + path,
      "https://iamcredentials.google%61pis.com" + path,
      "https://iamcredentials.googleapis.com\\evil.com" + path,
      "https://iamcredentials.googleapis.com?evil=1" + path,
      "https://iamcredentials.googleapis.com#evil" + path,
      "https://iamcredentials." + path,
      "https://iamcredentials..googleapis.com" + path,
      "https://iamcredentials.-bad.com" + path,
      "https://iamcredentials.bad-.com" + path,
      "https://iamcredentials.googleapis.com.." + path,
      "https://iamcredentials.googleapis.com",
      "https://iamcredentials.googleapis.com/",
      "https://iamcredentials.googleapis.com" + missing_sa_path,
      "https://iamcredentials.googleapis.com" + path + "?foo=bar",
      "https://iamcredentials.googleapis.com" + path + "#frag",
  };
  for (std::string const& url : bad_urls) {
    SCOPED_TRACE(url);
    EXPECT_THAT(ParseIamImpersonationUrl(url, "test-source"),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Malformed"),
                               HasSubstr("service_account_impersonation_url"),
                               HasSubstr("test-source"))));
    EXPECT_THAT(ParseIamImpersonationUrl(url, ""),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Malformed"),
                               HasSubstr("service_account_impersonation_url"),
                               HasSubstr("contents"))));
  }
}

TEST(ValidateTokenUriForUniverseDomain, AllowsAndRejectsExpectedUris) {
  // Empty token URI fails unconditionally for both GDU and non-GDU.
  for (std::string_view const ud : {"googleapis.com", "my-ud.net"}) {
    EXPECT_THAT(
        ValidateTokenUriForUniverseDomain("", ud, "ExternalAccountCredentials",
                                          "token_url", "test-source"),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("ExternalAccountCredentials"),
                       HasSubstr("token_url"), HasSubstr("empty"),
                       HasSubstr("test-source"))));
  }

  // GDU passes through non-empty URIs (case-insensitive universe_domain).
  for (std::string_view const ud : {"googleapis.com", "GOOGLEAPIS.COM"}) {
    EXPECT_THAT(ValidateTokenUriForUniverseDomain(
                    "https://sts.googleapis.com/v1/token", ud,
                    "ExternalAccountCredentials", "token_url", "test-source"),
                IsOk());
    EXPECT_THAT(ValidateTokenUriForUniverseDomain(
                    "https://accounts.google.com/o/oauth2/token", ud,
                    "AuthorizedUserCredentials", "token_uri", "test-source"),
                IsOk());
  }

  // Non-GDU rejects GDU hosts.
  for (std::string_view const gdu_uri : {
           "https://googleapis.com/v1/token",
           "https://sts.googleapis.com/v1/token",
           "HTTPS://STS.GOOGLEAPIS.COM/v1/token",
           "https://sts.googleapis.com:443/v1/token",
           "https://sts.googleapis.com./v1/token",
           "https://sts.googleapis.com.:443/v1/token",
           "http://sts.googleapis.com/v1/token",
           "https://accounts.google.com/o/oauth2/token",
           "HTTPS://ACCOUNTS.GOOGLE.COM/o/oauth2/token",
           "https://sub.accounts.google.com/o/oauth2/token",
           "https://accounts.google.com.:443/o/oauth2/token",
       }) {
    SCOPED_TRACE(gdu_uri);
    EXPECT_THAT(ValidateTokenUriForUniverseDomain(gdu_uri, "my-ud.net",
                                                  "ExternalAccountCredentials",
                                                  "token_url", "test-source"),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("ExternalAccountCredentials"),
                               HasSubstr("token_url"), HasSubstr("my-ud.net"),
                               HasSubstr("Google Default Universe"),
                               HasSubstr("test-source"))));
  }

  // Non-GDU rejects malformed URIs.
  for (std::string_view const malformed_uri : {
           "sts.my-ud.net/v1/token",
           "ftp://sts.my-ud.net/v1/token",
           "https:///sts.my-ud.net/v1/token",
           "https://\\sts.my-ud.net/v1/token",
           "https://sts.my-ud.net\\@sts.googleapis.com/v1/token",
           "https://sts.google%61pis.com/v1/token",
           "https://sts.my-ud.net@sts.googleapis.com/v1/token",
           " https://sts.my-ud.net/v1/token",
           "https://sts.my-ud.net\t/v1/token",
           "https://sts.my-ud.net../v1/token",
           "https://-bad.my-ud.net/v1/token",
           "https://:443/v1/token",
           "https://sts.my-ud.net:notaport/v1/token",
           "https://[invalid]/v1/token",
           "https://[::1/v1/token",
           "https://[::1]:bad/v1/token",
       }) {
    SCOPED_TRACE(malformed_uri);
    EXPECT_THAT(
        ValidateTokenUriForUniverseDomain(malformed_uri, "my-ud.net",
                                          "ExternalAccountCredentials",
                                          "token_url", "test-source"),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("ExternalAccountCredentials"),
                       HasSubstr("malformed token_url"), HasSubstr("my-ud.net"),
                       HasSubstr("test-source"))));
  }

  // Non-GDU accepts valid custom-universe HTTPS/HTTP and IPv6 URIs.
  for (std::string_view const valid_uri : {
           "https://sts.my-ud.net/v1/token",
           "HTTPS://STS.MY-UD.NET:8443/v1/token",
           "https://sts.my-ud.net./v1/token",
           "http://127.0.0.1:8080/v1/token",
           "http://[::1]:8080/v1/token",
           "https://[2001:db8::1]/v1/token",
       }) {
    SCOPED_TRACE(valid_uri);
    EXPECT_THAT(ValidateTokenUriForUniverseDomain(valid_uri, "my-ud.net",
                                                  "ExternalAccountCredentials",
                                                  "token_url", "test-source"),
                IsOk());
  }
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

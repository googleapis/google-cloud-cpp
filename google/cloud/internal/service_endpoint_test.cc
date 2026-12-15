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
  EXPECT_FALSE(IsGoogleDefaultUniverseDomain("my-tpc-universe.com"));
  EXPECT_FALSE(IsGoogleDefaultUniverseDomain(""));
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
      CheckUniverseDomainMatch("tpc-a.com", "credentials universe_domain",
                               "tpc-b.com", "configured universe_domain"),
      StatusIs(StatusCode::kInvalidArgument,
               AllOf(HasSubstr("Universe domain mismatch"),
                     HasSubstr("credentials universe_domain (tpc-a.com)"),
                     HasSubstr("configured universe_domain (tpc-b.com)"))));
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

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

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

using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::Eq;
using ::testing::HasSubstr;

TEST(GoogleDefaultUniverseDomain, MatchesDefaultCaseInsensitively) {
  EXPECT_THAT(GoogleDefaultUniverseDomain(), Eq("googleapis.com"));
  EXPECT_TRUE(IsGoogleDefaultUniverseDomain("googleapis.com"));
  EXPECT_TRUE(IsGoogleDefaultUniverseDomain("GOOGLEAPIS.COM"));
  EXPECT_TRUE(IsGoogleDefaultUniverseDomain("GoogleApis.Com"));
  EXPECT_FALSE(IsGoogleDefaultUniverseDomain("my-tpc-universe.com"));
  EXPECT_FALSE(IsGoogleDefaultUniverseDomain(""));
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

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

#include "google/cloud/internal/oauth2_access_token_credentials.h"
#include "google/cloud/internal/oauth2_universe_domain.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <chrono>
#include <optional>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::AccessToken;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::StatusIs;
using ::testing::Eq;
using ::testing::HasSubstr;

TEST(AccessTokenCredentials, Simple) {
  auto const now = std::chrono::system_clock::now();
  auto const expiration = now - std::chrono::minutes(10);
  auto const expected = AccessToken{"token1", expiration};
  AccessTokenCredentials tested(expected);
  EXPECT_EQ(expected, tested.GetToken(now).value());
  EXPECT_EQ(expected, tested.GetToken(now).value());
}

TEST(AccessTokenCredentials, UniverseDomainDefaultsToGoogleDefaultUniverse) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::minutes(10);
  AccessTokenCredentials tested(AccessToken{"token1", expiration});
  EXPECT_THAT(tested.universe_domain(),
              IsOkAndHolds(Eq(GoogleDefaultUniverseDomain())));
  EXPECT_THAT(tested.universe_domain(Options{}),
              IsOkAndHolds(Eq(GoogleDefaultUniverseDomain())));
  // Call-time options do not override the credential's universe domain.
  EXPECT_THAT(tested.universe_domain(
                  Options{}.set<internal::UniverseDomainOption>("ignored.net")),
              IsOkAndHolds(Eq(GoogleDefaultUniverseDomain())));
}

TEST(AccessTokenCredentials, UniverseDomainFromOptions) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::minutes(10);
  AccessTokenCredentials tested(
      AccessToken{"token1", expiration},
      Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(tested.universe_domain(), IsOkAndHolds(Eq("my-ud.net")));
  EXPECT_THAT(tested.universe_domain(Options{}), IsOkAndHolds(Eq("my-ud.net")));
}

TEST(AccessTokenCredentials, UniverseDomainFromEnvVar) {
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::minutes(10);
  std::optional<AccessTokenCredentials> tested;
  {
    ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
    tested.emplace(AccessToken{"token1", expiration});
  }
  ScopedEnvironment const unset_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                    std::nullopt);
  EXPECT_THAT(tested->universe_domain(), IsOkAndHolds(Eq("env-ud.net")));
  EXPECT_THAT(tested->universe_domain(Options{}),
              IsOkAndHolds(Eq("env-ud.net")));
}

TEST(AccessTokenCredentials, UniverseDomainEnvVarOverridesOption) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::minutes(10);
  AccessTokenCredentials tested(
      AccessToken{"token1", expiration},
      Options{}.set<internal::UniverseDomainOption>("opt-ud.net"));
  EXPECT_THAT(tested.universe_domain(), IsOkAndHolds(Eq("env-ud.net")));
  EXPECT_THAT(tested.universe_domain(Options{}),
              IsOkAndHolds(Eq("env-ud.net")));
}

TEST(AccessTokenCredentials, UniverseDomainEmptyEnvVarIgnored) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "");
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::minutes(10);
  AccessTokenCredentials default_tested(AccessToken{"token1", expiration});
  EXPECT_THAT(default_tested.universe_domain(),
              IsOkAndHolds(Eq(GoogleDefaultUniverseDomain())));
  AccessTokenCredentials opt_tested(
      AccessToken{"token1", expiration},
      Options{}.set<internal::UniverseDomainOption>("opt-ud.net"));
  EXPECT_THAT(opt_tested.universe_domain(), IsOkAndHolds(Eq("opt-ud.net")));
}

TEST(AccessTokenCredentials, UniverseDomainEmptyOptionError) {
  ScopedEnvironment const env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::minutes(10);
  AccessTokenCredentials tested(
      AccessToken{"token1", expiration},
      Options{}.set<internal::UniverseDomainOption>(""));
  EXPECT_THAT(tested.universe_domain(), StatusIs(StatusCode::kInvalidArgument,
                                                 HasSubstr("cannot be empty")));
  EXPECT_THAT(
      tested.universe_domain(Options{}),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

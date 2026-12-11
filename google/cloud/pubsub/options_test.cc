// Copyright 2022 Google LLC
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

#include "google/cloud/pubsub/options.h"
#include "google/cloud/pubsub/connection_options.h"
#include "google/cloud/common_options.h"
#include "google/cloud/internal/populate_common_options.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <optional>

namespace google {
namespace cloud {
namespace pubsub {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::ScopedEnvironment;
using ::testing::Eq;

TEST(IAMPolicyOptions, Default) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  Options const actual = IAMPolicyOptions();
  EXPECT_THAT(actual.get<EndpointOption>(), Eq("pubsub.googleapis.com"));
  EXPECT_THAT(actual.get<AuthorityOption>(), Eq("pubsub.googleapis.com"));
}

TEST(IAMPolicyOptions, OverrideAll) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  Options const actual =
      IAMPolicyOptions(Options{}
                           .set<EndpointOption>("test-only-endpoint")
                           .set<AuthorityOption>("test-only-authority")
                           .set<UserProjectOption>("test-only-user-project"));
  EXPECT_THAT(actual.get<EndpointOption>(), Eq("test-only-endpoint"));
  EXPECT_THAT(actual.get<AuthorityOption>(), Eq("test-only-authority"));
  EXPECT_THAT(actual.get<UserProjectOption>(), Eq("test-only-user-project"));
}

TEST(IAMPolicyOptions, OverrideEndpoint) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  Options const actual =
      IAMPolicyOptions(Options{}
                           .set<EndpointOption>("test-only-endpoint")
                           .set<UserProjectOption>("test-only-user-project"));
  EXPECT_THAT(actual.get<EndpointOption>(), Eq("test-only-endpoint"));
  EXPECT_THAT(actual.get<AuthorityOption>(), Eq("pubsub.googleapis.com"));
  EXPECT_THAT(actual.get<UserProjectOption>(), Eq("test-only-user-project"));
}

TEST(IAMPolicyOptions, OverrideAuthority) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  Options const actual =
      IAMPolicyOptions(Options{}
                           .set<AuthorityOption>("test-only-authority")
                           .set<UserProjectOption>("test-only-user-project"));
  EXPECT_THAT(actual.get<EndpointOption>(), Eq("pubsub.googleapis.com"));
  EXPECT_THAT(actual.get<AuthorityOption>(), Eq("test-only-authority"));
  EXPECT_THAT(actual.get<UserProjectOption>(), Eq("test-only-user-project"));
}

TEST(IAMPolicyOptions, IncorporatesUniverseDomain) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  Options const actual = IAMPolicyOptions(
      Options{}.set<internal::UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(actual.get<EndpointOption>(), Eq("pubsub.my-ud.net"));
  EXPECT_THAT(actual.get<AuthorityOption>(), Eq("pubsub.my-ud.net"));
}

TEST(IAMPolicyOptions, EndpointOverridesUniverseDomain) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  Options const actual =
      IAMPolicyOptions(Options{}
                           .set<internal::UniverseDomainOption>("my-ud.net")
                           .set<EndpointOption>("test-only-endpoint")
                           .set<AuthorityOption>("test-only-authority"));
  EXPECT_THAT(actual.get<EndpointOption>(), Eq("test-only-endpoint"));
  EXPECT_THAT(actual.get<AuthorityOption>(), Eq("test-only-authority"));
}

TEST(IAMPolicyOptions, IncorporatesUniverseDomainEnvVar) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  ScopedEnvironment iam_ep("GOOGLE_CLOUD_CPP_IAM_POLICY_ENDPOINT",
                           std::nullopt);
  ScopedEnvironment iam_auth("GOOGLE_CLOUD_CPP_IAM_POLICY_AUTHORITY",
                             std::nullopt);
  Options const actual = IAMPolicyOptions();
  EXPECT_THAT(actual.get<EndpointOption>(), Eq("pubsub.env-ud.net"));
  EXPECT_THAT(actual.get<AuthorityOption>(), Eq("pubsub.env-ud.net"));

  // Verify the options survive IAMPolicyDefaultOptions' PopulateCommonOptions.
  Options const populated = internal::PopulateCommonOptions(
      actual, "GOOGLE_CLOUD_CPP_IAM_POLICY_ENDPOINT", "",
      "GOOGLE_CLOUD_CPP_IAM_POLICY_AUTHORITY", "iam-meta-api.googleapis.com");
  EXPECT_THAT(populated.get<EndpointOption>(), Eq("pubsub.env-ud.net"));
  EXPECT_THAT(populated.get<AuthorityOption>(), Eq("pubsub.env-ud.net"));
}

TEST(IAMPolicyOptions, UniverseDomainEnvVarOverridesOption) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  Options const actual = IAMPolicyOptions(
      Options{}.set<internal::UniverseDomainOption>("opt-ud.net"));
  EXPECT_THAT(actual.get<EndpointOption>(), Eq("pubsub.env-ud.net"));
  EXPECT_THAT(actual.get<AuthorityOption>(), Eq("pubsub.env-ud.net"));
}

TEST(IAMPolicyOptions, EmptyUniverseDomainEnvVar) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "");
  Options const defaults = IAMPolicyOptions();
  EXPECT_THAT(defaults.get<EndpointOption>(), Eq("pubsub.googleapis.com"));
  EXPECT_THAT(defaults.get<AuthorityOption>(), Eq("pubsub.googleapis.com"));

  Options const with_opt = IAMPolicyOptions(
      Options{}.set<internal::UniverseDomainOption>("opt-ud.net"));
  EXPECT_THAT(with_opt.get<EndpointOption>(), Eq("pubsub.opt-ud.net"));
  EXPECT_THAT(with_opt.get<AuthorityOption>(), Eq("pubsub.opt-ud.net"));
}

TEST(IAMPolicyOptions, EndpointOverridesUniverseDomainEnvVar) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  Options const endpoint_override =
      IAMPolicyOptions(Options{}.set<EndpointOption>("test-only-endpoint"));
  EXPECT_THAT(endpoint_override.get<EndpointOption>(),
              Eq("test-only-endpoint"));
  EXPECT_THAT(endpoint_override.get<AuthorityOption>(),
              Eq("pubsub.env-ud.net"));

  Options const authority_override =
      IAMPolicyOptions(Options{}.set<AuthorityOption>("test-only-authority"));
  EXPECT_THAT(authority_override.get<EndpointOption>(),
              Eq("pubsub.env-ud.net"));
  EXPECT_THAT(authority_override.get<AuthorityOption>(),
              Eq("test-only-authority"));
}

TEST(ConnectionOptions, DefaultEndpointRespectsUniverseDomain) {
  ScopedEnvironment emulator("PUBSUB_EMULATOR_HOST", std::nullopt);
  {
    ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
    EXPECT_THAT(ConnectionOptionsTraits::default_endpoint(),
                Eq("pubsub.googleapis.com"));
  }
  {
    ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
    EXPECT_THAT(ConnectionOptionsTraits::default_endpoint(),
                Eq("pubsub.env-ud.net"));
  }
}

TEST(ConnectionOptions, DefaultEndpointRespectsEmulator) {
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  ScopedEnvironment emulator("PUBSUB_EMULATOR_HOST", "localhost:8085");
  EXPECT_THAT(ConnectionOptionsTraits::default_endpoint(),
              Eq("localhost:8085"));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace pubsub
}  // namespace cloud
}  // namespace google

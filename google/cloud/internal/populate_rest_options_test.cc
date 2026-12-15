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

#include "google/cloud/internal/populate_rest_options.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/rest_options.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/rest_options.h"
#include "google/cloud/testing_util/credentials.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <optional>
#include <string>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {
namespace {

using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::TestCredentialsVisitor;
using ::testing::Eq;

TEST(PopulateRestOptions, EndpointOption) {
  struct TestCase {
    std::string input;
    std::string output;
  };
  std::vector<TestCase> cases = {
      {"", ""},
      {"example.com", "https://example.com"},
      {"http-but-not-the-schema.com", "https://http-but-not-the-schema.com"},
      {"http://example.com", "http://example.com"},
      {"https://example.com", "https://example.com"}};

  for (auto const& c : cases) {
    Options options =
        PopulateRestOptions(Options{}.set<EndpointOption>(c.input));
    EXPECT_THAT(options.get<EndpointOption>(), Eq(c.output));
  }
}

TEST(PopulateRestOptions, EmptyCredentials) {
  auto options = Options{};
  options = PopulateRestOptions(std::move(options));
  auto const& creds = options.get<UnifiedCredentialsOption>();

  TestCredentialsVisitor v;
  CredentialsVisitor::dispatch(*creds, v);
  EXPECT_EQ(v.name, "GoogleDefaultCredentialsConfig");
}

TEST(PopulateRestOptions, EmptyCredentialsUsesAuthOptions) {
  auto options =
      Options{}.set<EndpointOption>("ignored").set<OpenTelemetryTracingOption>(
          true);
  options = PopulateRestOptions(std::move(options));
  auto const& creds = options.get<UnifiedCredentialsOption>();

  TestCredentialsVisitor v;
  CredentialsVisitor::dispatch(*creds, v);
  EXPECT_EQ(v.name, "GoogleDefaultCredentialsConfig");
  EXPECT_FALSE(v.options.has<EndpointOption>());
  EXPECT_TRUE(v.options.get<OpenTelemetryTracingOption>());
}

TEST(PopulateRestOptions, CustomCredentials) {
  auto const expiration = std::chrono::system_clock::now();
  auto creds = MakeAccessTokenCredentials("access-token", expiration);
  auto options =
      PopulateRestOptions(Options{}.set<UnifiedCredentialsOption>(creds));
  EXPECT_EQ(options.get<UnifiedCredentialsOption>(), creds);
}

TEST(PopulateRestOptions, LongrunningEndpointOption) {
  using ::google::cloud::rest_internal::LongrunningEndpointOption;
  ScopedEnvironment ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  Options options = PopulateRestOptions(Options{});
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://longrunning.googleapis.com"));

  options = PopulateRestOptions(
      Options{}.set<EndpointOption>("spanner.googleapis.com"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://spanner.googleapis.com"));

  options = PopulateRestOptions(
      Options{}.set<EndpointOption>("http://localhost:9020"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("http://localhost:9020"));

  options = PopulateRestOptions(Options{}.set<EndpointOption>(""));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://longrunning.googleapis.com"));

  options =
      PopulateRestOptions(Options{}.set<UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://longrunning.my-ud.net"));

  options = PopulateRestOptions(
      Options{}.set<EndpointOption>("").set<UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://longrunning.my-ud.net"));

  options = PopulateRestOptions(Options{}
                                    .set<EndpointOption>("private.my-ud.net")
                                    .set<UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://private.my-ud.net"));

  options = PopulateRestOptions(
      Options{}.set<LongrunningEndpointOption>("https://foo.googleapis.com"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://foo.googleapis.com"));

  options = PopulateRestOptions(
      Options{}.set<LongrunningEndpointOption>("foo.googleapis.com"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://foo.googleapis.com"));

  options = PopulateRestOptions(
      Options{}
          .set<LongrunningEndpointOption>("https://foo.googleapis.com")
          .set<EndpointOption>("spanner.my-ud.net")
          .set<UniverseDomainOption>("my-ud.net"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://foo.googleapis.com"));

  ScopedEnvironment ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "env-ud.net");
  options = PopulateRestOptions(Options{});
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://longrunning.env-ud.net"));

  options =
      PopulateRestOptions(Options{}.set<EndpointOption>("private.env-ud.net"));
  EXPECT_THAT(options.get<LongrunningEndpointOption>(),
              Eq("https://private.env-ud.net"));
}

TEST(PopulateRestOptions, TracingOptions) {
  ScopedEnvironment env("GOOGLE_CLOUD_CPP_TRACING_OPTIONS",
                        "truncate_string_field_longer_than=42");
  auto actual = PopulateRestOptions(Options{});
  auto tracing = actual.get<RestTracingOptionsOption>();
  EXPECT_EQ(tracing.truncate_string_field_longer_than(), 42);
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

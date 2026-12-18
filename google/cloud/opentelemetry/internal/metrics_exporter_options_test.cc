// Copyright 2026 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/opentelemetry/internal/metrics_exporter_options.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <grpcpp/security/credentials.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace otel_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::ScopedLog;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::Each;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Not;

class ScopedTempFile {
 public:
  explicit ScopedTempFile(std::string const& contents)
      : path_(CreateRandomPath()) {
    std::ofstream os(path_);
    os << contents;
  }

  ~ScopedTempFile() { (void)std::remove(path_.c_str()); }

  std::string const& path() const { return path_; }

 private:
  static std::string CreateRandomPath() {
    static auto generator = google::cloud::internal::MakeDefaultPRNG();
    return google::cloud::internal::PathAppend(
        ::testing::TempDir(),
        "otel-metrics-exporter-options-test-" +
            google::cloud::internal::Sample(
                generator, 8, "abcdefghijklmnopqrstuvwxyz0123456789") +
            ".json");
  }

  std::string path_;
};

std::string MissingFile() {
  return google::cloud::internal::PathAppend(
      ::testing::TempDir(),
      "otel-metrics-exporter-options-test-missing-file.json");
}

std::shared_ptr<Credentials> AccessTokenCredentials() {
  return MakeAccessTokenCredentials(
      "test-only-invalid",
      std::chrono::system_clock::now() + std::chrono::minutes(15));
}

std::shared_ptr<Credentials> AccessTokenCredentialsWithOptions(Options opts) {
  return MakeAccessTokenCredentials(
      "test-only-invalid",
      std::chrono::system_clock::now() + std::chrono::minutes(15),
      std::move(opts));
}

nlohmann::json ServiceAccountKey() {
  return nlohmann::json{
      {"type", "service_account"},
      {"project_id", "test-only-project"},
      {"private_key_id", "test-only-key-id"},
      {"private_key", "test-only-key"},
      {"client_email", "sa@test-only-project.iam.gserviceaccount.com"},
      {"client_id", "test-only-client-id"},
      {"auth_uri", "https://accounts.google.com/o/oauth2/auth"},
      {"token_uri", "https://accounts.google.com/o/oauth2/token"},
  };
}

nlohmann::json ExternalAccountKey() {
  return nlohmann::json{
      {"type", "external_account"},
      {"audience", "//iam.googleapis.com/projects/123/locations/global"},
      {"subject_token_type", "urn:ietf:params:oauth:token-type:jwt"},
      {"token_url", "https://sts.googleapis.com/v1/token"},
  };
}

nlohmann::json AuthorizedUserKey() {
  return nlohmann::json{
      {"type", "authorized_user"},
      {"client_id", "test-only-client-id"},
      {"client_secret", "test-only-client-secret"},
      {"refresh_token", "test-only-refresh-token"},
  };
}

class DetectMetricsExportModeTest : public ::testing::Test {
 protected:
  void SetApplicationDefaultCredentials(std::string const& contents) {
    adc_override_.reset();
    adc_file_.emplace(contents);
    adc_override_.emplace("GOOGLE_APPLICATION_CREDENTIALS", adc_file_->path());
  }

  void SetMissingApplicationDefaultCredentials() {
    adc_override_.reset();
    adc_file_.reset();
    adc_override_.emplace("GOOGLE_APPLICATION_CREDENTIALS", MissingFile());
  }

 private:
  ScopedEnvironment universe_domain_{"GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt};
  ScopedEnvironment metric_endpoint_{"GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                     std::nullopt};
  ScopedEnvironment adc_{"GOOGLE_APPLICATION_CREDENTIALS", std::nullopt};
  ScopedEnvironment home_{"HOME", std::nullopt};
  ScopedEnvironment appdata_{"APPDATA", std::nullopt};
  std::optional<ScopedTempFile> adc_file_;
  std::optional<ScopedEnvironment> adc_override_;
};

struct EndpointCase {
  std::string name;
  std::string endpoint;
  std::optional<std::string> universe_domain;
  MetricsExportMode expected;
};

class DetectMetricsExportModeEndpointTest
    : public DetectMetricsExportModeTest,
      public ::testing::WithParamInterface<EndpointCase> {};

TEST_P(DetectMetricsExportModeEndpointTest, ClassifiesEndpoint) {
  EndpointCase const& param = GetParam();
  Options options =
      Options{}
          .set<EndpointOption>(param.endpoint)
          .set<UnifiedCredentialsOption>(MakeComputeEngineCredentials());
  if (param.universe_domain.has_value()) {
    options.set<internal::UniverseDomainOption>(*param.universe_domain);
  }
  EXPECT_THAT(DetectMetricsExportMode(options), Eq(param.expected));
}

INSTANTIATE_TEST_SUITE_P(
    Endpoint, DetectMetricsExportModeEndpointTest,
    ::testing::Values(
        EndpointCase{"CloudPath", "bigtable.googleapis.com", std::nullopt,
                     MetricsExportMode::kWithHostResource},
        EndpointCase{"CloudPathWithPort", "bigtable.googleapis.com:443",
                     std::nullopt, MetricsExportMode::kWithHostResource},
        EndpointCase{"DirectPath", "google-c2p:///bigtable.googleapis.com",
                     std::nullopt, MetricsExportMode::kWithHostResource},
        EndpointCase{"DirectPathExperimental",
                     "google-c2p-experimental:///storage.googleapis.com",
                     std::nullopt, MetricsExportMode::kWithHostResource},
        EndpointCase{"DirectPathWithQuery",
                     "google-c2p:///storage-direct.googleapis.com?force-xds",
                     std::nullopt, MetricsExportMode::kWithHostResource},
        EndpointCase{"CustomUniverseDomain", "bigtable.test-ud.invalid",
                     "test-ud.invalid", MetricsExportMode::kWithHostResource},
        EndpointCase{"OtherUniverseWithoutOption", "bigtable.test-ud.invalid",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"DefaultEndpointInOtherUniverse",
                     "bigtable.googleapis.com", "test-ud.invalid",
                     MetricsExportMode::kDisabled},
        EndpointCase{"EmptyUniverseDomain", "bigtable.googleapis.com", "",
                     MetricsExportMode::kDisabled},
        EndpointCase{"BareUniverseDomain", "googleapis.com", std::nullopt,
                     MetricsExportMode::kDisabled},
        EndpointCase{"SuffixWithoutDot", "bigtable.notgoogleapis.com",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"EmptyInteriorDnsLabel", "storage..googleapis.com",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"EmptyLeadingDnsLabel", ".googleapis.com", std::nullopt,
                     MetricsExportMode::kDisabled},
        EndpointCase{"EmptyTrailingDnsLabel", "bigtable.googleapis.com.",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"InvalidDnsCharacter", "bigtable_bad.googleapis.com",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"EmptyPort", "bigtable.googleapis.com:", std::nullopt,
                     MetricsExportMode::kDisabled},
        EndpointCase{"NonNumericPort", "bigtable.googleapis.com:abc",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"IpLiteral", "10.0.0.1:443", std::nullopt,
                     MetricsExportMode::kDisabled},
        EndpointCase{"Ipv6Literal", "[::1]:443", std::nullopt,
                     MetricsExportMode::kDisabled},
        EndpointCase{"Localhost", "localhost:8086", std::nullopt,
                     MetricsExportMode::kDisabled},
        EndpointCase{"DnsScheme", "dns:///bigtable.googleapis.com",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"EndpointWithPath", "bigtable.googleapis.com/path",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"EmptyEndpoint", "", std::nullopt,
                     MetricsExportMode::kDisabled}),
    [](::testing::TestParamInfo<EndpointCase> const& info) {
      return info.param.name;
    });

TEST_F(DetectMetricsExportModeTest, UniverseDomainEnvVarOverridesOption) {
  ScopedEnvironment const ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.invalid");
  Options const gdu_endpoint =
      Options{}
          .set<EndpointOption>("bigtable.googleapis.com")
          .set<internal::UniverseDomainOption>("googleapis.com")
          .set<UnifiedCredentialsOption>(AccessTokenCredentials());
  EXPECT_THAT(DetectMetricsExportMode(gdu_endpoint),
              Eq(MetricsExportMode::kDisabled));

  Options const non_default_endpoint =
      Options{}
          .set<EndpointOption>("bigtable.test-ud.invalid")
          .set<internal::UniverseDomainOption>("googleapis.com")
          .set<UnifiedCredentialsOption>(AccessTokenCredentials());
  EXPECT_THAT(DetectMetricsExportMode(non_default_endpoint),
              Eq(MetricsExportMode::kWithoutHostResource));
}

TEST_F(DetectMetricsExportModeTest, IgnoresMetricServiceEndpointEnvVar) {
  ScopedEnvironment const metric_endpoint(
      "GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT", "monitoring.example.com");
  Options const outside =
      Options{}
          .set<EndpointOption>("bigtable.test-ud.invalid")
          .set<UnifiedCredentialsOption>(AccessTokenCredentials());
  EXPECT_THAT(DetectMetricsExportMode(outside),
              Eq(MetricsExportMode::kDisabled));

  Options const inside =
      Options{}
          .set<EndpointOption>("bigtable.googleapis.com")
          .set<UnifiedCredentialsOption>(AccessTokenCredentials());
  EXPECT_THAT(DetectMetricsExportMode(inside),
              Eq(MetricsExportMode::kWithoutHostResource));
}

TEST_F(DetectMetricsExportModeTest, ClassifiesCredentials) {
  auto with_creds = [](std::shared_ptr<Credentials> creds,
                       std::string endpoint = "bigtable.googleapis.com",
                       std::optional<std::string> ud = std::nullopt) {
    Options options = Options{}
                          .set<EndpointOption>(std::move(endpoint))
                          .set<UnifiedCredentialsOption>(std::move(creds));
    if (ud.has_value()) {
      options.set<internal::UniverseDomainOption>(*std::move(ud));
    }
    return options;
  };

  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(MakeComputeEngineCredentials())),
      Eq(MetricsExportMode::kWithHostResource));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(MakeGoogleDefaultCredentials())),
      Eq(MetricsExportMode::kWithHostResource));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeImpersonateServiceAccountCredentials(
                      MakeComputeEngineCredentials(),
                      "target@test-only-project.iam.gserviceaccount.com"))),
              Eq(MetricsExportMode::kWithHostResource));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(AccessTokenCredentials())),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(AccessTokenCredentials(),
                                                 "bigtable.test-ud.invalid",
                                                 "test-ud.invalid")),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(
          AccessTokenCredentialsWithOptions(
              Options{}.set<internal::UniverseDomainOption>("test-ud.invalid")),
          "bigtable.test-ud.invalid", "test-ud.invalid")),
      Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(AccessTokenCredentialsWithOptions(
          Options{}.set<internal::UniverseDomainOption>("test-ud.invalid")))),
      Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(
          AccessTokenCredentialsWithOptions(
              Options{}.set<internal::UniverseDomainOption>("TEST-UD.INVALID")),
          "bigtable.test-ud.invalid", "test-ud.invalid")),
      Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(AccessTokenCredentialsWithOptions(
          Options{}.set<internal::UniverseDomainOption>("")))),
      Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeImpersonateServiceAccountCredentials(
                      AccessTokenCredentialsWithOptions(
                          Options{}.set<internal::UniverseDomainOption>(
                              "test-ud.invalid")),
                      "target@test-only-project.iam.gserviceaccount.com"),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeImpersonateServiceAccountCredentials(
                      AccessTokenCredentials(),
                      "target@test-only-project.iam.gserviceaccount.com"),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeImpersonateServiceAccountCredentials(
                      AccessTokenCredentialsWithOptions(
                          Options{}.set<internal::UniverseDomainOption>(
                              "test-ud.invalid")),
                      "target@test-only-project.iam.gserviceaccount.com"))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeImpersonateServiceAccountCredentials(
                      AccessTokenCredentialsWithOptions(
                          Options{}.set<internal::UniverseDomainOption>("")),
                      "target@test-only-project.iam.gserviceaccount.com"))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(
      DetectMetricsExportMode(
          Options{}
              .set<EndpointOption>("bigtable.googleapis.com")
              .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())),
      Eq(MetricsExportMode::kWithoutHostResource));

  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(ServiceAccountKey().dump()))),
              Eq(MetricsExportMode::kWithoutHostResource));
  nlohmann::json non_default_sa = ServiceAccountKey();
  non_default_sa["universe_domain"] = "test-ud.invalid";
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(non_default_sa.dump()),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(non_default_sa.dump()))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(ServiceAccountKey().dump()),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeImpersonateServiceAccountCredentials(
                      MakeServiceAccountCredentials(non_default_sa.dump()),
                      "target@test-only-project.iam.gserviceaccount.com"))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeImpersonateServiceAccountCredentials(
                      MakeServiceAccountCredentials(non_default_sa.dump()),
                      "target@test-only-project.iam.gserviceaccount.com"),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeServiceAccountCredentials("not-json"))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(MakeServiceAccountCredentials("[]"))),
      Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentialsFromFile(MissingFile()))),
              Eq(MetricsExportMode::kDisabled));

  nlohmann::json empty_ud_sa = ServiceAccountKey();
  empty_ud_sa["universe_domain"] = "";
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(empty_ud_sa.dump()))),
              Eq(MetricsExportMode::kDisabled));

  nlohmann::json non_string_ud_sa = ServiceAccountKey();
  non_string_ud_sa["universe_domain"] = 123;
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(non_string_ud_sa.dump()))),
              Eq(MetricsExportMode::kDisabled));

  ScopedTempFile const sa_file(non_default_sa.dump());
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentialsFromFile(sa_file.path()),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentialsFromFile(sa_file.path()))),
              Eq(MetricsExportMode::kDisabled));

  nlohmann::json non_default_external = ExternalAccountKey();
  non_default_external["universe_domain"] = "test-ud.invalid";
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeExternalAccountCredentials(non_default_external.dump()))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeExternalAccountCredentials(non_default_external.dump()),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  nlohmann::json invalid_ud_external = ExternalAccountKey();
  invalid_ud_external["universe_domain"] = "";
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeExternalAccountCredentials(invalid_ud_external.dump()))),
              Eq(MetricsExportMode::kDisabled));

  // Authorized user credentials (`internal::AuthorizedUserConfig`).
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(internal::MakeUserAccountCredentials(
          AuthorizedUserKey().dump(), Options{}))),
      Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(internal::MakeUserAccountCredentials(
                                 AuthorizedUserKey().dump(), Options{}),
                             "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kDisabled));
  nlohmann::json non_default_user = AuthorizedUserKey();
  non_default_user["universe_domain"] = "test-ud.invalid";
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(internal::MakeUserAccountCredentials(
                                 non_default_user.dump(), Options{}),
                             "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(internal::MakeUserAccountCredentials(
          non_default_user.dump(), Options{}))),
      Eq(MetricsExportMode::kDisabled));
  nlohmann::json non_string_ud_user = AuthorizedUserKey();
  non_string_ud_user["universe_domain"] = 42;
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(internal::MakeUserAccountCredentials(
          non_string_ud_user.dump(), Options{}))),
      Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  internal::MakeUserAccountCredentials("not-json", Options{}))),
              Eq(MetricsExportMode::kDisabled));

  EXPECT_THAT(DetectMetricsExportMode(with_creds(MakeInsecureCredentials())),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(MakeApiKeyCredentials("test-key"))),
      Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeGDCHServiceAccountCredentials("{}"))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(internal::MakeErrorCredentials(
                  Status(StatusCode::kPermissionDenied, "test-only")))),
              Eq(MetricsExportMode::kDisabled));

  // Credential-level `UniverseDomainOption` validation across credential types.
  Options const non_default_cred_opts =
      Options{}.set<internal::UniverseDomainOption>("test-ud.invalid");
  Options const empty_cred_opts =
      Options{}.set<internal::UniverseDomainOption>("");

  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeImpersonateServiceAccountCredentials(
                      MakeComputeEngineCredentials(),
                      "target@test-only-project.iam.gserviceaccount.com",
                      non_default_cred_opts))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeImpersonateServiceAccountCredentials(
                      MakeComputeEngineCredentials(),
                      "target@test-only-project.iam.gserviceaccount.com",
                      non_default_cred_opts),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithHostResource));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeImpersonateServiceAccountCredentials(
                      MakeComputeEngineCredentials(),
                      "target@test-only-project.iam.gserviceaccount.com",
                      empty_cred_opts))),
              Eq(MetricsExportMode::kDisabled));

  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeComputeEngineCredentials(non_default_cred_opts))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeComputeEngineCredentials(non_default_cred_opts),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithHostResource));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeComputeEngineCredentials(empty_cred_opts))),
              Eq(MetricsExportMode::kDisabled));

  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeGoogleDefaultCredentials(non_default_cred_opts))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeGoogleDefaultCredentials(non_default_cred_opts),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithHostResource));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeGoogleDefaultCredentials(empty_cred_opts))),
              Eq(MetricsExportMode::kDisabled));

  // Credential-level `UniverseDomainOption` conflicting with JSON fails closed.
  EXPECT_THAT(DetectMetricsExportMode(with_creds(MakeServiceAccountCredentials(
                  ServiceAccountKey().dump(), non_default_cred_opts))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(ServiceAccountKey().dump(),
                                                non_default_cred_opts),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeServiceAccountCredentials(
                                 non_default_sa.dump(), non_default_cred_opts),
                             "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(MakeServiceAccountCredentials(
                  ServiceAccountKey().dump(), empty_cred_opts))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeExternalAccountCredentials(ExternalAccountKey().dump(),
                                                 non_default_cred_opts),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(MakeExternalAccountCredentials(
                  ExternalAccountKey().dump(), empty_cred_opts))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  internal::MakeUserAccountCredentials(
                      AuthorizedUserKey().dump(), non_default_cred_opts),
                  "bigtable.test-ud.invalid", "test-ud.invalid")),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(
      DetectMetricsExportMode(with_creds(internal::MakeUserAccountCredentials(
          AuthorizedUserKey().dump(), empty_cred_opts))),
      Eq(MetricsExportMode::kDisabled));

  // A non-empty `GOOGLE_CLOUD_UNIVERSE_DOMAIN` overrides a conflicting
  // credential-level `UniverseDomainOption` on file-backed credentials, but
  // does not override an access token created in another universe.
  std::shared_ptr<Credentials> const gdu_token = AccessTokenCredentials();
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "test-ud.invalid");
    Options const gdu_cred_opts =
        Options{}.set<internal::UniverseDomainOption>("googleapis.com");
    EXPECT_THAT(
        DetectMetricsExportMode(with_creds(
            MakeServiceAccountCredentials(non_default_sa.dump(), gdu_cred_opts),
            "bigtable.test-ud.invalid")),
        Eq(MetricsExportMode::kWithoutHostResource));
    EXPECT_THAT(DetectMetricsExportMode(
                    with_creds(gdu_token, "bigtable.test-ud.invalid")),
                Eq(MetricsExportMode::kDisabled));
  }
}

TEST_F(DetectMetricsExportModeTest, InspectsAdcFile) {
  Options const gdu_options =
      Options{}
          .set<EndpointOption>("bigtable.googleapis.com")
          .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials());
  Options const non_default_options =
      Options{}
          .set<EndpointOption>("bigtable.test-ud.invalid")
          .set<internal::UniverseDomainOption>("test-ud.invalid")
          .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials());

  SetApplicationDefaultCredentials(ServiceAccountKey().dump());
  EXPECT_THAT(DetectMetricsExportMode(gdu_options),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(
      DetectMetricsExportMode(
          Options{}
              .set<EndpointOption>("bigtable.test-ud.invalid")
              .set<internal::UniverseDomainOption>("test-ud.invalid")
              .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials(
                  Options{}.set<internal::UniverseDomainOption>(
                      "test-ud.invalid")))),
      Eq(MetricsExportMode::kDisabled));

  nlohmann::json non_default_key = ServiceAccountKey();
  non_default_key["universe_domain"] = "test-ud.invalid";
  SetApplicationDefaultCredentials(non_default_key.dump());
  EXPECT_THAT(DetectMetricsExportMode(gdu_options),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(non_default_options),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(
      DetectMetricsExportMode(
          Options{}
              .set<EndpointOption>("bigtable.test-ud.invalid")
              .set<internal::UniverseDomainOption>("test-ud.invalid")
              .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials(
                  Options{}.set<internal::UniverseDomainOption>(
                      "test-ud.invalid")))),
      Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(
      DetectMetricsExportMode(
          Options{}
              .set<EndpointOption>("bigtable.test-ud.invalid")
              .set<internal::UniverseDomainOption>("test-ud.invalid")
              .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials(
                  Options{}.set<internal::UniverseDomainOption>(
                      "googleapis.com")))),
      Eq(MetricsExportMode::kDisabled));

  SetApplicationDefaultCredentials(AuthorizedUserKey().dump());
  EXPECT_THAT(DetectMetricsExportMode(gdu_options),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(non_default_options),
              Eq(MetricsExportMode::kDisabled));

  nlohmann::json non_default_external = ExternalAccountKey();
  non_default_external["universe_domain"] = "test-ud.invalid";
  SetApplicationDefaultCredentials(non_default_external.dump());
  EXPECT_THAT(DetectMetricsExportMode(gdu_options),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(non_default_options),
              Eq(MetricsExportMode::kWithoutHostResource));

  // Malformed JSON, non-object JSON, invalid universe_domain, unsupported ADC
  // type, and missing ADC file all fail closed.
  for (std::string_view const bad_contents : {
           "not-json",
           "[]",
           R"json({"type": "unsupported_type"})json",
           R"json({"type": "service_account", "universe_domain": ""})json",
           R"json({"type": "service_account", "universe_domain": 123})json",
       }) {
    SCOPED_TRACE("bad_contents=" + std::string(bad_contents));
    SetApplicationDefaultCredentials(std::string(bad_contents));
    EXPECT_THAT(DetectMetricsExportMode(gdu_options),
                Eq(MetricsExportMode::kDisabled));
  }

  SetMissingApplicationDefaultCredentials();
  EXPECT_THAT(DetectMetricsExportMode(gdu_options),
              Eq(MetricsExportMode::kDisabled));
}

TEST_F(DetectMetricsExportModeTest, LogsDisableReasons) {
  {
    ScopedLog log;
    Options const options =
        Options{}
            .set<EndpointOption>("bigtable.test-ud.invalid:443")
            .set<UnifiedCredentialsOption>(AccessTokenCredentials());
    EXPECT_THAT(DetectMetricsExportMode(options),
                Eq(MetricsExportMode::kDisabled));
    EXPECT_THAT(
        log.ExtractLines(),
        Contains(AllOf(HasSubstr("metrics export is disabled"),
                       HasSubstr("endpoint_host=bigtable.test-ud.invalid,"),
                       HasSubstr("universe_domain=googleapis.com"))));
  }
  {
    ScopedLog log;
    Options const options =
        Options{}
            .set<EndpointOption>("unix:/tmp/secret.sock")
            .set<UnifiedCredentialsOption>(AccessTokenCredentials());
    EXPECT_THAT(DetectMetricsExportMode(options),
                Eq(MetricsExportMode::kDisabled));
    std::vector<std::string> const lines = log.ExtractLines();
    EXPECT_THAT(lines,
                Contains(AllOf(HasSubstr("metrics export is disabled"),
                               HasSubstr("endpoint_host=(unrecognized)"))));
    EXPECT_THAT(lines, Each(Not(HasSubstr("secret.sock"))));
  }
  {
    ScopedLog log;
    Options const options =
        Options{}
            .set<EndpointOption>("bigtable.googleapis.com")
            .set<UnifiedCredentialsOption>(internal::MakeErrorCredentials(
                Status(StatusCode::kPermissionDenied, "test-only")));
    EXPECT_THAT(DetectMetricsExportMode(options),
                Eq(MetricsExportMode::kDisabled));
    EXPECT_THAT(log.ExtractLines(),
                Contains(AllOf(HasSubstr("metrics export is disabled"),
                               HasSubstr("unsupported credentials"))));
  }
  {
    ScopedLog log;
    Options const options =
        Options{}
            .set<EndpointOption>("bigtable.googleapis.com")
            .set<UnifiedCredentialsOption>(AccessTokenCredentials());
    EXPECT_THAT(DetectMetricsExportMode(options),
                Eq(MetricsExportMode::kWithoutHostResource));
    EXPECT_THAT(log.ExtractLines(),
                Each(Not(HasSubstr("metrics export is disabled"))));
  }
}

TEST(MetricsExporterConnectionOptionsTest, ForwardsAllowlistedOptions) {
  ScopedEnvironment const ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::shared_ptr<Credentials> const unified = AccessTokenCredentials();
  std::shared_ptr<grpc::ChannelCredentials> const channel =
      grpc::InsecureChannelCredentials();
  Options const client_options =
      Options{}
          .set<UnifiedCredentialsOption>(unified)
          .set<GrpcCredentialOption>(channel)
          .set<CARootsFilePathOption>("/test-only/ca.pem")
          .set<ProxyOption>(
              ProxyConfig().set_hostname("proxy.example.com").set_port("3128"))
          .set<internal::UniverseDomainOption>("test-ud.invalid")
          .set<EndpointOption>("bigtable.test-ud.invalid")
          .set<AuthorityOption>("bigtable.test-ud.invalid")
          .set<UserProjectOption>("test-user-project")
          .set<CustomHeadersOption>({{"x-test", "value"}})
          .set<GrpcChannelArgumentsOption>({{"test-arg", "value"}})
          .set<GrpcNumChannelsOption>(8);

  Options const actual = MetricsExporterConnectionOptions(client_options);
  EXPECT_THAT(actual.get<UnifiedCredentialsOption>(), Eq(unified));
  EXPECT_THAT(actual.get<GrpcCredentialOption>(), Eq(channel));
  EXPECT_THAT(actual.get<CARootsFilePathOption>(), Eq("/test-only/ca.pem"));
  EXPECT_THAT(actual.get<ProxyOption>().hostname(), Eq("proxy.example.com"));
  EXPECT_THAT(actual.get<ProxyOption>().port(), Eq("3128"));
  EXPECT_THAT(actual.get<internal::UniverseDomainOption>(),
              Eq("test-ud.invalid"));

  EXPECT_FALSE(actual.has<EndpointOption>());
  EXPECT_FALSE(actual.has<AuthorityOption>());
  EXPECT_FALSE(actual.has<UserProjectOption>());
  EXPECT_FALSE(actual.has<CustomHeadersOption>());
  EXPECT_FALSE(actual.has<GrpcChannelArgumentsOption>());
  EXPECT_FALSE(actual.has<GrpcNumChannelsOption>());
}

TEST(MetricsExporterConnectionOptionsTest, PreservesPrivateAndRestrictedVips) {
  ScopedEnvironment const ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  for (std::string_view const prefix :
       {"", "google-c2p:///", "google-c2p-experimental:///"}) {
    for (std::string_view const suffix : {"", ":443"}) {
      Options const private_gdu =
          MetricsExporterConnectionOptions(Options{}.set<EndpointOption>(
              std::string(prefix) + "private.googleapis.com" +
              std::string(suffix)));
      EXPECT_THAT(private_gdu.get<EndpointOption>(),
                  Eq("private.googleapis.com"));

      Options const restricted_gdu =
          MetricsExporterConnectionOptions(Options{}.set<EndpointOption>(
              std::string(prefix) + "RESTRICTED.GOOGLEAPIS.COM" +
              std::string(suffix)));
      EXPECT_THAT(restricted_gdu.get<EndpointOption>(),
                  Eq("restricted.googleapis.com"));

      Options const restricted_ud = MetricsExporterConnectionOptions(
          Options{}
              .set<EndpointOption>(std::string(prefix) +
                                   "restricted.test-ud.invalid" +
                                   std::string(suffix))
              .set<internal::UniverseDomainOption>("test-ud.invalid"));
      EXPECT_THAT(restricted_ud.get<EndpointOption>(),
                  Eq("restricted.test-ud.invalid"));
      EXPECT_THAT(restricted_ud.get<internal::UniverseDomainOption>(),
                  Eq("test-ud.invalid"));

      Options const canonical =
          MetricsExporterConnectionOptions(Options{}.set<EndpointOption>(
              std::string(prefix) + "bigtable.googleapis.com" +
              std::string(suffix)));
      EXPECT_FALSE(canonical.has<EndpointOption>());
    }
  }
}

TEST(MetricsExporterConnectionOptionsTest,
     VipMatchingRespectsUniverseDomainEnvPrecedence) {
  ScopedEnvironment const ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "test-ud.invalid");

  Options const matching_env = MetricsExporterConnectionOptions(
      Options{}.set<EndpointOption>("private.test-ud.invalid:443"));
  EXPECT_THAT(matching_env.get<EndpointOption>(),
              Eq("private.test-ud.invalid"));

  Options const env_overrides_option = MetricsExporterConnectionOptions(
      Options{}
          .set<internal::UniverseDomainOption>("googleapis.com")
          .set<EndpointOption>("restricted.test-ud.invalid:443"));
  EXPECT_THAT(env_overrides_option.get<EndpointOption>(),
              Eq("restricted.test-ud.invalid"));

  Options const mismatched_vip = MetricsExporterConnectionOptions(
      Options{}
          .set<internal::UniverseDomainOption>("googleapis.com")
          .set<EndpointOption>("private.googleapis.com"));
  EXPECT_FALSE(mismatched_vip.has<EndpointOption>());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace otel_internal
}  // namespace cloud
}  // namespace google

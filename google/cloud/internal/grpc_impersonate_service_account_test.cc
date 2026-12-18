// Copyright 2026 Google LLC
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
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/internal/unified_grpc_credentials.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/options.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/tracing_options.h"
#include "google/cloud/universe_domain_options.h"
#include "google/iam/credentials/v1/iamcredentials.grpc.pb.h"
#include <gmock/gmock.h>
#include <grpcpp/security/server_credentials.h>
#include <grpcpp/server.h>
#include <grpcpp/server_builder.h>
#include <nlohmann/json.hpp>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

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
using ::testing::NotNull;
using ::testing::UnorderedElementsAre;

constexpr std::string_view kTargetServiceAccount =
    "target@test-project.iam.gserviceaccount.com";

std::string CreateRandomFileName() {
  static DefaultPRNG generator = MakeDefaultPRNG();
  return PathAppend(
      ::testing::TempDir(),
      Sample(generator, 16, "abcdefghijklmnopqrstuvwxyz0123456789"));
}

class ScopedTempFile {
 public:
  explicit ScopedTempFile(std::string_view contents)
      : path_(CreateRandomFileName()) {
    std::ofstream ofs(path_, std::ios::binary);
    ofs.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  }
  ScopedTempFile(ScopedTempFile const&) = delete;
  ScopedTempFile& operator=(ScopedTempFile const&) = delete;
  ~ScopedTempFile() {
    if (!path_.empty()) (void)std::remove(path_.c_str());
  }

  std::string const& path() const { return path_; }

 private:
  std::string path_;
};

struct AdcEnvironment {
  explicit AdcEnvironment(std::optional<std::string> const& adc_file)
      : env("GOOGLE_APPLICATION_CREDENTIALS", adc_file),
        home("HOME", std::nullopt),
        appdata("APPDATA", std::nullopt) {}
  ScopedEnvironment env;
  ScopedEnvironment home;
  ScopedEnvironment appdata;
};

std::string MakeServiceAccountJson(std::optional<std::string> const& ud) {
  nlohmann::json j{
      {"type", "service_account"},
      {"project_id", "test-project"},
      {"private_key_id", "test-key-id"},
      {"private_key", "unused-in-universe-resolution"},
      {"client_email", "sa@test-project.iam.gserviceaccount.com"},
      {"token_uri", "https://oauth2.googleapis.com/token"},
  };
  if (ud.has_value()) j["universe_domain"] = *ud;
  return j.dump();
}

std::string MakeExternalAccountJson(std::optional<std::string> const& ud) {
  nlohmann::json j{
      {"type", "external_account"},
      {"audience",
       "//iam.googleapis.com/projects/123/locations/global/"
       "workloadIdentityPools/pool/providers/provider"},
      {"subject_token_type", "urn:ietf:params:oauth:token-type:jwt"},
      {"token_url", "https://sts.googleapis.com/v1/token"},
      {"credential_source", {{"file", "/var/run/secrets/token"}}},
  };
  if (ud.has_value()) {
    j["universe_domain"] = *ud;
    if (!ud->empty()) {
      j["token_url"] = "https://sts." + *ud + "/v1/token";
    }
  }
  return j.dump();
}

std::string MakeAuthorizedUserJson(
    std::optional<std::string> const& ud,
    std::optional<std::string> const& token_uri) {
  nlohmann::json j{
      {"type", "authorized_user"},
      {"client_id", "test-client-id"},
      {"client_secret", "test-client-secret"},
      {"refresh_token", "test-refresh-token"},
  };
  if (ud.has_value()) j["universe_domain"] = *ud;
  if (token_uri.has_value()) j["token_uri"] = *token_uri;
  return j.dump();
}

ImpersonateServiceAccountConfig MakeConfig(
    std::shared_ptr<Credentials> base_credentials, Options opts) {
  return ImpersonateServiceAccountConfig(std::move(base_credentials),
                                         std::string(kTargetServiceAccount),
                                         std::move(opts));
}

TEST(GrpcImpersonateServiceAccountTest,
     ServiceAccountJsonNonDefaultUniverseUnderEndpointOnlyClient) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ImpersonateServiceAccountConfig const config = MakeConfig(
      MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud.net")),
      Options{});

  StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
      config, Options{}.set<EndpointOption>("cloudkms.test-ud.net"));
  ASSERT_THAT(iam_options, IsOk());
  EXPECT_THAT(iam_options->get<EndpointOption>(),
              Eq("iamcredentials.test-ud.net"));
  EXPECT_THAT(iam_options->get<UniverseDomainOption>(), Eq("test-ud.net"));
}

TEST(GrpcImpersonateServiceAccountTest, ServiceAccountJsonDefaultGdu) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ImpersonateServiceAccountConfig const config = MakeConfig(
      MakeServiceAccountCredentials(MakeServiceAccountJson(std::nullopt)),
      Options{});

  StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
      config, Options{}.set<EndpointOption>("cloudkms.googleapis.com"));
  ASSERT_THAT(iam_options, IsOk());
  EXPECT_THAT(iam_options->get<EndpointOption>(),
              Eq("iamcredentials.googleapis.com"));
  EXPECT_THAT(iam_options->get<UniverseDomainOption>(), Eq("googleapis.com"));
}

TEST(GrpcImpersonateServiceAccountTest, ServiceAccountJsonMatchingOptions) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ImpersonateServiceAccountConfig const config = MakeConfig(
      MakeServiceAccountCredentials(MakeServiceAccountJson("TEST-UD.NET")),
      Options{}.set<UniverseDomainOption>("test-ud.net"));

  StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
      config, Options{}.set<UniverseDomainOption>("Test-Ud.Net"));
  ASSERT_THAT(iam_options, IsOk());
  EXPECT_THAT(iam_options->get<EndpointOption>(),
              Eq("iamcredentials.TEST-UD.NET"));
}

TEST(GrpcImpersonateServiceAccountTest, ServiceAccountJsonEmptyUniverseFails) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ImpersonateServiceAccountConfig const config = MakeConfig(
      MakeServiceAccountCredentials(MakeServiceAccountJson("")), Options{});

  EXPECT_THAT(
      MakeImpersonateIamCredentialsOptions(config, Options{}),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
}

TEST(GrpcImpersonateServiceAccountTest,
     ServiceAccountJsonNonStringUniverseFails) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  nlohmann::json j =
      nlohmann::json::parse(MakeServiceAccountJson(std::nullopt));
  j["universe_domain"] = 42;
  ImpersonateServiceAccountConfig const config =
      MakeConfig(MakeServiceAccountCredentials(j.dump()), Options{});

  EXPECT_THAT(
      MakeImpersonateIamCredentialsOptions(config, Options{}),
      StatusIs(StatusCode::kInvalidArgument, HasSubstr("expected string")));
}

TEST(GrpcImpersonateServiceAccountTest, ServiceAccountJsonMalformedFails) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ImpersonateServiceAccountConfig const config =
      MakeConfig(MakeServiceAccountCredentials("not-json"), Options{});

  EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
              StatusIs(StatusCode::kInvalidArgument,
                       HasSubstr("does not contain a JSON object")));
}

TEST(GrpcImpersonateServiceAccountTest, ServiceAccountJsonMismatchFails) {
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud-a.net")),
        Options{}.set<UniverseDomainOption>("test-ud-b.net"));
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("Universe domain mismatch"),
                               HasSubstr("test-ud-a.net"),
                               HasSubstr("test-ud-b.net"))));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud-a.net")),
        Options{});
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(
            config, Options{}.set<UniverseDomainOption>("test-ud-b.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Universe domain mismatch")));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "test-ud-b.net");
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud-a.net")),
        Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    // GDU service account JSON (no universe_domain field) rejected in a
    // non-default universe.
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeServiceAccountCredentials(MakeServiceAccountJson(std::nullopt)),
        Options{}.set<UniverseDomainOption>("test-ud.net"));
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(config, Options{}),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeServiceAccountCredentials(
                       MakeServiceAccountJson("test-ud-a.net"),
                       Options{}.set<UniverseDomainOption>("test-ud-b.net")),
                   Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }
}

TEST(GrpcImpersonateServiceAccountTest,
     ServiceAccountFileNonDefaultUniverseAndFailureCases) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  {
    ScopedTempFile const file(MakeServiceAccountJson("file-ud.net"));
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeServiceAccountCredentialsFromFile(file.path()), Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.file-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.file-ud.net"));
  }
  {
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeServiceAccountCredentialsFromFile(CreateRandomFileName()),
        Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kUnknown,
                         HasSubstr("Cannot open credentials file")));
  }
  {
    // Non-JSON file (such as a binary PKCS#12 .p12 key) fails closed.
    ScopedTempFile const p12_like("\x30\x82\x01\x02not-json");
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeServiceAccountCredentialsFromFile(p12_like.path()), Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("does not contain a JSON object")));
  }
}

TEST(GrpcImpersonateServiceAccountTest,
     ExternalAccountNonDefaultUniverseAndFailureCases) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  {
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeExternalAccountCredentials(MakeExternalAccountJson("ea-ud.net")),
        Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.ea-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.ea-ud.net"));
  }
  {
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeExternalAccountCredentials(MakeExternalAccountJson(std::nullopt)),
        Options{});
    StatusOr<Options> const iam_options =
        MakeImpersonateIamCredentialsOptions(config, Options{});
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.googleapis.com"));
  }
  {
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeExternalAccountCredentials(MakeExternalAccountJson("")), Options{});
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(config, Options{}),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
  {
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeExternalAccountCredentials(MakeExternalAccountJson("ea-ud.net")),
        Options{}.set<UniverseDomainOption>("other-ud.net"));
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }
}

TEST(GrpcImpersonateServiceAccountTest, GoogleDefaultCredentialsAdcFiles) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  {
    ScopedTempFile const file(MakeServiceAccountJson("adc-sa-ud.net"));
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.adc-sa-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.adc-sa-ud.net"));
  }
  {
    ScopedTempFile const file(MakeExternalAccountJson("adc-ea-ud.net"));
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.adc-ea-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.adc-ea-ud.net"));
  }
  {
    // GDU authorized_user ADC is supported (both omitted and explicit GDU).
    ScopedTempFile const file(
        MakeAuthorizedUserJson(std::nullopt, std::nullopt));
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.googleapis.com"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.googleapis.com"));
  }
  {
    ScopedTempFile const file(
        MakeAuthorizedUserJson("GOOGLEAPIS.COM", std::nullopt));
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    StatusOr<Options> const iam_options =
        MakeImpersonateIamCredentialsOptions(config, Options{});
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.GOOGLEAPIS.COM"));
  }
  {
    // Non-default universe authorized_user ADC must fail closed even when
    // token_uri is omitted or set, because gRPC refresh token credentials
    // hardcode oauth2.googleapis.com.
    ScopedTempFile const file(
        MakeAuthorizedUserJson("adc-user-ud.net", std::nullopt));
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(
            config, Options{}.set<EndpointOption>("cloudkms.adc-user-ud.net")),
        StatusIs(
            StatusCode::kInvalidArgument,
            AllOf(HasSubstr("authorized_user"), HasSubstr("adc-user-ud.net"),
                  HasSubstr("oauth2.googleapis.com"))));
  }
  {
    ScopedTempFile const file(MakeAuthorizedUserJson(
        "adc-user-ud.net", "https://oauth2.adc-user-ud.net/token"));
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(
            config, Options{}.set<EndpointOption>("cloudkms.adc-user-ud.net")),
        StatusIs(
            StatusCode::kInvalidArgument,
            AllOf(HasSubstr("authorized_user"), HasSubstr("adc-user-ud.net"),
                  HasSubstr("oauth2.googleapis.com"))));
  }
  {
    ScopedTempFile const file(MakeServiceAccountJson("adc-sa-ud.net"));
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(),
                   Options{}.set<UniverseDomainOption>("other-ud.net"));
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }
  {
    ScopedTempFile const file(
        R"""({"type": "impersonated_service_account"})""");
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Unsupported credential type")));
  }
  {
    ScopedTempFile const file("not-json");
    AdcEnvironment const adc(file.path());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("does not contain a JSON object")));
  }
  {
    AdcEnvironment const adc(CreateRandomFileName());
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kUnknown,
                         HasSubstr("Cannot open credentials file")));
  }
}

TEST(GrpcImpersonateServiceAccountTest,
     GoogleDefaultCredentialsComputeFallback) {
  AdcEnvironment const adc(std::nullopt);
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(), Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.googleapis.com"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.googleapis.com"));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(),
                   Options{}.set<UniverseDomainOption>("config-ud.net"));
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.config-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.config-ud.net"));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(
                       Options{}.set<UniverseDomainOption>("base-ud.net")),
                   Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.base-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.base-ud.net"));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(),
                   Options{}.set<UniverseDomainOption>("config-ud.net"));
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(
            config, Options{}.set<UniverseDomainOption>("client-ud.net")),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Universe domain mismatch")));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   "env-ud.net");
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeGoogleDefaultCredentials(),
                   Options{}.set<UniverseDomainOption>("config-ud.net"));
    StatusOr<Options> const iam_options =
        MakeImpersonateIamCredentialsOptions(config, Options{});
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.env-ud.net"));
  }
}

TEST(GrpcImpersonateServiceAccountTest, ComputeEngineCredentials) {
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeComputeEngineCredentials(),
                   Options{}.set<UniverseDomainOption>("gce-ud.net"));
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.gce-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.gce-ud.net"));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeComputeEngineCredentials(
                       Options{}.set<UniverseDomainOption>("gce-base-ud.net")),
                   Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.gce-base-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.gce-base-ud.net"));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeComputeEngineCredentials(),
                   Options{}.set<UniverseDomainOption>(""));
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("universe_domain option cannot be empty")));
  }
}

TEST(GrpcImpersonateServiceAccountTest, AccessTokenCredentials) {
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::hours(1);
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeAccessTokenCredentials(
                       "token", expiration,
                       Options{}.set<UniverseDomainOption>("token-ud.net")),
                   Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.token-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.token-ud.net"));
  }
  {
    // AccessTokenCredentials captures GOOGLE_CLOUD_UNIVERSE_DOMAIN at creation
    // time and retains it even if the env var is cleared later.
    std::shared_ptr<Credentials> token_creds;
    {
      ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     "captured-ud.net");
      token_creds = MakeAccessTokenCredentials("token", expiration);
    }
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(std::move(token_creds), Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<EndpointOption>("cloudkms.captured-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.captured-ud.net"));
  }
  {
    // Raw access tokens do not inherit caller UniverseDomainOption; a mismatch
    // between the token's universe (GDU) and configured non-default universe
    // fails closed.
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeAccessTokenCredentials("token", expiration),
                   Options{}.set<UniverseDomainOption>("test-ud.net"));
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(config, Options{}),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("googleapis.com"), HasSubstr("test-ud.net"))));
  }
  {
    ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                   std::nullopt);
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeAccessTokenCredentials("token", expiration,
                                   Options{}.set<UniverseDomainOption>("")),
        Options{});
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(config, Options{}),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr("cannot be empty")));
  }
}

TEST(GrpcImpersonateServiceAccountTest, NestedImpersonation) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  {
    std::shared_ptr<Credentials> inner =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentials(
                MakeServiceAccountJson("nest-ud.net")),
            "inner@test-project.iam.gserviceaccount.com");
    ImpersonateServiceAccountConfig const outer =
        MakeConfig(std::move(inner), Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        outer, Options{}.set<EndpointOption>("cloudkms.nest-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.nest-ud.net"));
  }
  {
    std::shared_ptr<Credentials> inner =
        MakeImpersonateServiceAccountCredentials(
            MakeComputeEngineCredentials(),
            "inner@test-project.iam.gserviceaccount.com");
    ImpersonateServiceAccountConfig const outer = MakeConfig(
        std::move(inner), Options{}.set<UniverseDomainOption>("outer-ud.net"));
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        outer, Options{}.set<EndpointOption>("cloudkms.outer-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.outer-ud.net"));
  }
  {
    std::shared_ptr<Credentials> inner =
        MakeImpersonateServiceAccountCredentials(
            MakeComputeEngineCredentials(),
            "inner@test-project.iam.gserviceaccount.com",
            Options{}.set<UniverseDomainOption>("inner-ud.net"));
    ImpersonateServiceAccountConfig const outer = MakeConfig(
        std::move(inner), Options{}.set<UniverseDomainOption>("outer-ud.net"));
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(outer, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
  }
}

TEST(GrpcImpersonateServiceAccountTest, UnsupportedAndErrorBaseCredentials) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  {
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeApiKeyCredentials("api-key"), Options{});
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(config, Options{}),
        StatusIs(StatusCode::kUnimplemented, HasSubstr("ApiKeyCredentials")));
  }
  {
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeGDCHServiceAccountCredentials("{}", "https://aud.example.com"),
        Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kUnimplemented,
                         HasSubstr("GDCHServiceAccountCredentials")));
  }
  {
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeUserAccountCredentials("{}"), Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kUnimplemented));
  }
  {
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeErrorCredentials(PermissionDeniedError("denied", GCP_ERROR_INFO())),
        Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kPermissionDenied, HasSubstr("denied")));
  }
  {
    ImpersonateServiceAccountConfig const config =
        MakeConfig(nullptr, Options{});
    EXPECT_THAT(MakeImpersonateIamCredentialsOptions(config, Options{}),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("base_credentials cannot be null")));
  }
}

TEST(GrpcImpersonateServiceAccountTest, OptionForwardingAndIsolation) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedEnvironment const trace_env("GOOGLE_CLOUD_CPP_ENABLE_TRACING",
                                    std::nullopt);

  // Credential options override client options; logging components are unioned
  // so PopulateAuthOptions's default empty set does not clobber client logging.
  ImpersonateServiceAccountConfig const config = MakeConfig(
      MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud.net")),
      Options{}
          .set<EndpointOption>("ignored-cred-endpoint.example.com")
          .set<CARootsFilePathOption>("/cred/roots.pem")
          .set<LoggingComponentsOption>({"auth"})
          .set<GrpcTracingOptionsOption>(
              TracingOptions{}.SetOptions("single_line_mode=off"))
          .set<OpenTelemetryTracingOption>(true)
          .set<GrpcGoogleDefaultTlsOnlyOption>(true));

  Options const client_options =
      Options{}
          .set<EndpointOption>("cloudkms.test-ud.net")
          .set<AuthorityOption>("cloudkms.test-ud.net")
          .set<UnifiedCredentialsOption>(MakeInsecureCredentials())
          .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
          .set<CARootsFilePathOption>("/client/roots.pem")
          .set<LoggingComponentsOption>({"rpc"})
          .set<GrpcTracingOptionsOption>(
              TracingOptions{}.SetOptions("single_line_mode=on"))
          .set<OpenTelemetryTracingOption>(false)
          .set<GrpcGoogleDefaultTlsOnlyOption>(false);

  StatusOr<Options> const iam_options =
      MakeImpersonateIamCredentialsOptions(config, client_options);
  ASSERT_THAT(iam_options, IsOk());
  EXPECT_THAT(iam_options->get<EndpointOption>(),
              Eq("iamcredentials.test-ud.net"));
  EXPECT_THAT(iam_options->get<UniverseDomainOption>(), Eq("test-ud.net"));
  EXPECT_THAT(iam_options->get<CARootsFilePathOption>(), Eq("/cred/roots.pem"));
  EXPECT_THAT(iam_options->get<LoggingComponentsOption>(),
              UnorderedElementsAre("auth", "rpc"));
  EXPECT_FALSE(iam_options->get<GrpcTracingOptionsOption>().single_line_mode());
  EXPECT_TRUE(iam_options->get<OpenTelemetryTracingOption>());
  EXPECT_TRUE(iam_options->get<GrpcGoogleDefaultTlsOnlyOption>());
  EXPECT_FALSE(iam_options->has<AuthorityOption>());
  EXPECT_FALSE(iam_options->has<UnifiedCredentialsOption>());
  EXPECT_FALSE(iam_options->has<GrpcCredentialOption>());

  // When unset on config.options(), client options serve as fallback.
  ImpersonateServiceAccountConfig const default_config = MakeConfig(
      MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud.net")),
      Options{});
  StatusOr<Options> const fallback_options =
      MakeImpersonateIamCredentialsOptions(default_config, client_options);
  ASSERT_THAT(fallback_options, IsOk());
  EXPECT_THAT(fallback_options->get<CARootsFilePathOption>(),
              Eq("/client/roots.pem"));
  EXPECT_THAT(fallback_options->get<LoggingComponentsOption>(),
              UnorderedElementsAre("rpc"));
  EXPECT_TRUE(
      fallback_options->get<GrpcTracingOptionsOption>().single_line_mode());
  EXPECT_FALSE(fallback_options->get<OpenTelemetryTracingOption>());
  EXPECT_FALSE(fallback_options->get<GrpcGoogleDefaultTlsOnlyOption>());
}

TEST(GrpcImpersonateServiceAccountTest, FailsClosedWithoutDialingSyncAndAsync) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  // Note: `cq` has no background thread running; fail-closed errors must
  // return immediately without attempting an IAM RPC or blocking on `cq`.
  CompletionQueue cq;

  {
    std::shared_ptr<Credentials> creds =
        MakeImpersonateServiceAccountCredentials(
            MakeApiKeyCredentials("api-key"),
            std::string(kTargetServiceAccount));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    EXPECT_THAT(auth->CreateChannel("cloudkms.test-ud.net", {}), NotNull());

    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kUnimplemented, HasSubstr("ApiKeyCredentials")));
    EXPECT_THAT(
        auth->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
            .get(),
        StatusIs(StatusCode::kUnimplemented, HasSubstr("ApiKeyCredentials")));
  }

  {
    std::shared_ptr<Credentials> creds =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentials(
                MakeServiceAccountJson("test-ud-a.net")),
            std::string(kTargetServiceAccount),
            Options{}.set<UniverseDomainOption>("test-ud-b.net"));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());

    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("Universe domain mismatch")));
    EXPECT_THAT(
        auth->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
            .get(),
        StatusIs(StatusCode::kInvalidArgument,
                 HasSubstr("Universe domain mismatch")));
  }

  {
    std::shared_ptr<Credentials> creds =
        MakeImpersonateServiceAccountCredentials(
            MakeGDCHServiceAccountCredentials("{}", "https://aud.example.com"),
            std::string(kTargetServiceAccount));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());

    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kUnimplemented,
                         HasSubstr("GDCHServiceAccountCredentials")));
    EXPECT_THAT(
        auth->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
            .get(),
        StatusIs(StatusCode::kUnimplemented,
                 HasSubstr("GDCHServiceAccountCredentials")));
  }

  {
    ScopedTempFile const file(MakeAuthorizedUserJson(
        "adc-user-ud.net", "https://oauth2.adc-user-ud.net/token"));
    AdcEnvironment const adc(file.path());
    std::shared_ptr<Credentials> creds =
        MakeImpersonateServiceAccountCredentials(
            MakeGoogleDefaultCredentials(), std::string(kTargetServiceAccount));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());

    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         AllOf(HasSubstr("authorized_user"),
                               HasSubstr("oauth2.googleapis.com"))));
    EXPECT_THAT(
        auth->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
            .get(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("authorized_user"),
                       HasSubstr("oauth2.googleapis.com"))));
  }

  {
    std::shared_ptr<Credentials> creds =
        MakeImpersonateServiceAccountCredentials(
            nullptr, std::string(kTargetServiceAccount));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());

    grpc::ClientContext context;
    EXPECT_THAT(auth->ConfigureContext(context),
                StatusIs(StatusCode::kInvalidArgument,
                         HasSubstr("base_credentials cannot be null")));
  }
}

TEST(GrpcImpersonateServiceAccountTest, FailClosedCreateChannelUsesErrorUri) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);

  class CountingService final
      : public google::iam::credentials::v1::IAMCredentials::Service {
   public:
    grpc::Status GenerateAccessToken(
        grpc::ServerContext*,
        google::iam::credentials::v1::GenerateAccessTokenRequest const*,
        google::iam::credentials::v1::GenerateAccessTokenResponse*) override {
      ++calls;
      return grpc::Status::OK;
    }
    std::atomic<int> calls{0};
  };

  CountingService service;
  int port = 0;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  ASSERT_THAT(server, NotNull());

  CompletionQueue cq;
  std::shared_ptr<Credentials> creds = MakeImpersonateServiceAccountCredentials(
      MakeApiKeyCredentials("api-key"), std::string(kTargetServiceAccount));
  std::shared_ptr<GrpcAuthenticationStrategy> auth =
      CreateAuthenticationStrategy(*creds, cq);
  ASSERT_THAT(auth, NotNull());

  std::shared_ptr<grpc::Channel> channel =
      auth->CreateChannel("localhost:" + std::to_string(port), {});
  ASSERT_THAT(channel, NotNull());

  std::unique_ptr<google::iam::credentials::v1::IAMCredentials::Stub> stub =
      google::iam::credentials::v1::IAMCredentials::NewStub(channel);
  grpc::ClientContext context;
  google::iam::credentials::v1::GenerateAccessTokenRequest request;
  google::iam::credentials::v1::GenerateAccessTokenResponse response;
  grpc::Status const status =
      stub->GenerateAccessToken(&context, request, &response);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(service.calls.load(), 0);

  server->Shutdown();
}

TEST(GrpcImpersonateServiceAccountTest,
     FileBackedServiceAccountMaterializesWithoutError) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  ScopedTempFile const file(MakeServiceAccountJson("file-ud.net"));
  CompletionQueue cq;
  Options const client_opts =
      Options{}.set<UniverseDomainOption>("file-ud.net");

  {
    std::shared_ptr<Credentials> creds =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentialsFromFile(file.path()),
            std::string(kTargetServiceAccount));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq, client_opts);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
  }

  {
    std::shared_ptr<Credentials> inner =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentialsFromFile(file.path()),
            "inner@test-project.iam.gserviceaccount.com");
    std::shared_ptr<Credentials> outer =
        MakeImpersonateServiceAccountCredentials(
            std::move(inner), std::string(kTargetServiceAccount));
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*outer, cq, client_opts);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
  }
}

TEST(GrpcImpersonateServiceAccountTest,
     DefaultGduClientRejectsNonDefaultUniverseBase) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::chrono::system_clock::time_point const expiration =
      std::chrono::system_clock::now() + std::chrono::hours(1);
  CompletionQueue cq;

  auto expect_rejected = [&](std::shared_ptr<Credentials> const& creds) {
    std::shared_ptr<GrpcAuthenticationStrategy> auth =
        CreateAuthenticationStrategy(*creds, cq);
    ASSERT_THAT(auth, NotNull());
    EXPECT_TRUE(auth->RequiresConfigureContext());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
    EXPECT_THAT(
        auth->AsyncConfigureContext(std::make_shared<grpc::ClientContext>())
            .get(),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
  };

  // Non-default universe service account JSON.
  expect_rejected(MakeImpersonateServiceAccountCredentials(
      MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud.net")),
      std::string(kTargetServiceAccount)));

  // Non-default universe service account file.
  {
    ScopedTempFile const file(MakeServiceAccountJson("test-ud.net"));
    expect_rejected(MakeImpersonateServiceAccountCredentials(
        MakeServiceAccountCredentialsFromFile(file.path()),
        std::string(kTargetServiceAccount)));
  }

  // Non-default universe external account JSON.
  expect_rejected(MakeImpersonateServiceAccountCredentials(
      MakeExternalAccountCredentials(MakeExternalAccountJson("test-ud.net")),
      std::string(kTargetServiceAccount)));

  // Non-default universe access token credentials.
  expect_rejected(MakeImpersonateServiceAccountCredentials(
      MakeAccessTokenCredentials(
          "token", expiration,
          Options{}.set<UniverseDomainOption>("test-ud.net")),
      std::string(kTargetServiceAccount)));

  // Credential-only non-default UniverseDomainOption on impersonation config.
  expect_rejected(MakeImpersonateServiceAccountCredentials(
      MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud.net")),
      std::string(kTargetServiceAccount),
      Options{}.set<UniverseDomainOption>("test-ud.net")));

  // Credential-only non-default UniverseDomainOption on Compute Engine base.
  expect_rejected(MakeImpersonateServiceAccountCredentials(
      MakeComputeEngineCredentials(
          Options{}.set<UniverseDomainOption>("test-ud.net")),
      std::string(kTargetServiceAccount)));

  // Non-default universe ADC service account and external account files.
  for (std::string const& adc_json : {MakeServiceAccountJson("test-ud.net"),
                                      MakeExternalAccountJson("test-ud.net")}) {
    ScopedTempFile const file(adc_json);
    AdcEnvironment const adc(file.path());
    expect_rejected(MakeImpersonateServiceAccountCredentials(
        MakeGoogleDefaultCredentials(), std::string(kTargetServiceAccount)));
  }

  // Nested impersonation with non-default universe base.
  {
    std::shared_ptr<Credentials> inner =
        MakeImpersonateServiceAccountCredentials(
            MakeServiceAccountCredentials(
                MakeServiceAccountJson("test-ud.net")),
            "inner@test-project.iam.gserviceaccount.com");
    expect_rejected(MakeImpersonateServiceAccountCredentials(
        std::move(inner), std::string(kTargetServiceAccount)));
  }

  // Direct GrpcImpersonateServiceAccount::Create() also fails closed.
  {
    ImpersonateServiceAccountConfig const config = MakeConfig(
        MakeServiceAccountCredentials(MakeServiceAccountJson("test-ud.net")),
        Options{});
    std::shared_ptr<GrpcImpersonateServiceAccount> auth =
        GrpcImpersonateServiceAccount::Create(cq, config, Options{});
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument,
                 AllOf(HasSubstr("Universe domain mismatch"),
                       HasSubstr("test-ud.net"), HasSubstr("googleapis.com"))));
  }
}

TEST(GrpcImpersonateServiceAccountTest,
     ResolveGrpcCredentialsUniverseDomainDirect) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  std::shared_ptr<Credentials> sa =
      MakeServiceAccountCredentials(MakeServiceAccountJson("direct-ud.net"));
  EXPECT_THAT(ResolveGrpcCredentialsUniverseDomain(*sa, Options{}),
              IsOkAndHolds(Eq("direct-ud.net")));

  std::shared_ptr<Credentials> insecure = MakeInsecureCredentials();
  EXPECT_THAT(ResolveGrpcCredentialsUniverseDomain(*insecure, Options{}),
              IsOkAndHolds(Eq("googleapis.com")));
  EXPECT_THAT(ResolveGrpcCredentialsUniverseDomain(
                  *insecure, Options{}.set<UniverseDomainOption>("custom.net")),
              IsOkAndHolds(Eq("custom.net")));
}

TEST(GrpcImpersonateServiceAccountTest,
     RejectsInvalidExternalAccountUrlsUpFront) {
  ScopedEnvironment const ud_env("GOOGLE_CLOUD_UNIVERSE_DOMAIN", std::nullopt);
  CompletionQueue cq;
  std::string const sa_path =
      "/v1/projects/-/serviceAccounts/"
      "sa@test-project.iam.gserviceaccount.com:generateAccessToken";

  auto expect_rejected = [&](std::shared_ptr<Credentials> base,
                             std::string const& configured_ud,
                             std::string const& expected_substr) {
    Options const opts = Options{}.set<UniverseDomainOption>(configured_ud);
    ImpersonateServiceAccountConfig const config =
        MakeConfig(std::move(base), Options{});
    EXPECT_THAT(
        MakeImpersonateIamCredentialsOptions(config, opts),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr(expected_substr)));

    std::shared_ptr<GrpcImpersonateServiceAccount> auth =
        GrpcImpersonateServiceAccount::Create(cq, config, opts);
    ASSERT_THAT(auth, NotNull());
    grpc::ClientContext context;
    EXPECT_THAT(
        auth->ConfigureContext(context),
        StatusIs(StatusCode::kInvalidArgument, HasSubstr(expected_substr)));
  };

  // Direct external account with non-default universe + GDU token_url.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["token_url"] = "https://sts.googleapis.com/v1/token";
    expect_rejected(MakeExternalAccountCredentials(j.dump()), "my-ud.net",
                    "token_url");
  }
  // Direct external account with mismatched service_account_impersonation_url.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["service_account_impersonation_url"] =
        "https://iamcredentials.googleapis.com" + sa_path;
    expect_rejected(MakeExternalAccountCredentials(j.dump()), "my-ud.net",
                    "Universe domain mismatch");
  }
  // ADC external account with non-default universe + GDU token_url.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["token_url"] = "https://sts.googleapis.com/v1/token";
    ScopedTempFile const file(j.dump());
    AdcEnvironment const adc(file.path());
    expect_rejected(MakeGoogleDefaultCredentials(), "my-ud.net", "token_url");
  }
  // ADC external account with malformed service_account_impersonation_url.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson(std::nullopt));
    j["service_account_impersonation_url"] =
        "http://iamcredentials.googleapis.com" + sa_path;
    ScopedTempFile const file(j.dump());
    AdcEnvironment const adc(file.path());
    expect_rejected(MakeGoogleDefaultCredentials(), "googleapis.com",
                    "service_account_impersonation_url");
  }
  // Valid non-default universe external account with matching URLs succeeds.
  {
    nlohmann::json j =
        nlohmann::json::parse(MakeExternalAccountJson("my-ud.net"));
    j["service_account_impersonation_url"] =
        "https://iamcredentials.my-ud.net" + sa_path;
    ImpersonateServiceAccountConfig const config =
        MakeConfig(MakeExternalAccountCredentials(j.dump()), Options{});
    StatusOr<Options> const iam_options = MakeImpersonateIamCredentialsOptions(
        config, Options{}.set<UniverseDomainOption>("my-ud.net"));
    ASSERT_THAT(iam_options, IsOk());
    EXPECT_THAT(iam_options->get<EndpointOption>(),
                Eq("iamcredentials.my-ud.net"));
    EXPECT_THAT(iam_options->get<UniverseDomainOption>(), Eq("my-ud.net"));
  }
}

}  // namespace
}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace cloud
}  // namespace google

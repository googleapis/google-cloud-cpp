// Copyright 2024 Google LLC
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

#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

#include "google/cloud/storage/internal/grpc/metrics_exporter_options.h"
#include "google/cloud/opentelemetry/monitoring_exporter.h"
#include "google/cloud/storage/internal/grpc/default_options.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/constants.h"
#include "google/cloud/storage/testing/temp_file.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/options.h"
#include "google/cloud/project.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/universe_domain_options.h"
#include "google/api/monitored_resource.pb.h"
#include <google/protobuf/map.h>
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::protobuf::TextFormat;
using ::testing::Contains;
using ::testing::Eq;
using ::testing::Pair;

TEST(MetricsExporterConnectionOptions, DefaultEndpoint) {
  // In all these cases the default monitoring endpoint is either the best
  // choice, or the least bad choice.
  struct TestCase {
    std::string storage_endpoint;
    std::string universe_domain;
  } const cases[] = {
      {"", ""},
      {"storage.googleapis.com", ""},
      {"storage.ud.net", ""},
      {"storage-foo.p.googleapis.com", ""},
      {"", "ud.net"},
      {"storage.ud.net", "ud.net"},
      {"storage.googleapis.com", "ud.net"},
      {"private.googleapis.com", "ud.net"},
      {"restricted.googleapis.com", "ud.net"},
      {"storage-foo.p.googleapis.com", "ud.net"},

      {"google-c2p:///storage.googleapis.com", ""},
      {"google-c2p:///storage.ud.net", ""},
      {"google-c2p:///storage.ud.net", "ud.net"},
      {"google-c2p:///storage.googleapis.com", "ud.net"},
      {"google-c2p:///private.googleapis.com", "ud.net"},
      {"google-c2p:///restricted.googleapis.com", "ud.net"},
  };

  for (auto const& t : cases) {
    SCOPED_TRACE("Testing with " + t.storage_endpoint + " and " +
                 t.universe_domain);
    auto options = Options{};
    if (!t.storage_endpoint.empty()) {
      options.set<EndpointOption>(t.storage_endpoint);
    }
    auto expected_ud = std::string{};
    if (!t.universe_domain.empty()) {
      options.set<internal::UniverseDomainOption>(t.universe_domain);
      expected_ud = t.universe_domain;
    }
    options = DefaultOptionsGrpc(std::move(options));
    auto const actual = MetricsExporterConnectionOptions(options);
    EXPECT_FALSE(actual.has<EndpointOption>());
    EXPECT_EQ(actual.get<internal::UniverseDomainOption>(), expected_ud);
  }
}

TEST(MetricsExporterConnectionOptions, PrivateDefaultUD) {
  for (std::string prefix : {"", "google-c2p:///"}) {
    SCOPED_TRACE("Testing with prefix = " + prefix);
    auto actual = MetricsExporterConnectionOptions(
        Options{}.set<EndpointOption>(prefix + "private.googleapis.com"));
    EXPECT_THAT(actual.get<EndpointOption>(), "private.googleapis.com");
  }
}

TEST(MetricsExporterConnectionOptions, PrivateUD) {
  for (std::string prefix : {"", "google-c2p:///"}) {
    SCOPED_TRACE("Testing with prefix = " + prefix);
    auto actual = MetricsExporterConnectionOptions(
        Options{}
            .set<EndpointOption>(prefix + "private.ud.net")
            .set<internal::UniverseDomainOption>("ud.net"));
    EXPECT_THAT(actual.get<EndpointOption>(), "private.ud.net");
  }
}

TEST(MetricsExporterConnectionOptions, RestrictedDefaultUD) {
  for (std::string prefix : {"", "google-c2p:///"}) {
    SCOPED_TRACE("Testing with prefix = " + prefix);
    auto actual = MetricsExporterConnectionOptions(
        Options{}.set<EndpointOption>(prefix + "restricted.googleapis.com"));
    EXPECT_THAT(actual.get<EndpointOption>(), "restricted.googleapis.com");
  }
}

TEST(MetricsExporterConnectionOptions, RestrictedUD) {
  for (std::string prefix : {"", "google-c2p:///"}) {
    SCOPED_TRACE("Testing with prefix = " + prefix);
    auto actual = MetricsExporterConnectionOptions(
        Options{}
            .set<EndpointOption>(prefix + "restricted.ud.net")
            .set<internal::UniverseDomainOption>("ud.net"));
    EXPECT_THAT(actual.get<EndpointOption>(), "restricted.ud.net");
  }
}

MATCHER(MatchesInstanceId, "looks like an instance id") {
  std::regex re("[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}");
  return std::regex_match(arg, re);
}

TEST(MetricsExporterOptions, MonitoredResource) {
  auto actual = MetricsExporterOptions(
      Project("test-project"), opentelemetry::sdk::resource::Resource::Create({
                                   {"cloud.availability_zone", "us-central1-c"},
                                   {"cloud.region", "us-central1"},
                                   {"cloud.platform", "gcp"},
                                   {"host.id", "test-host-id"},
                               }));

  EXPECT_TRUE(actual.has<otel::MonitoredResourceOption>());
  auto mr = actual.get<otel::MonitoredResourceOption>();
  auto labels = mr.labels();
  // The `instance_id` label has unpredictable values,
  EXPECT_THAT(labels, Contains(Pair("instance_id", MatchesInstanceId())));
  mr.mutable_labels()->erase("instance_id");

  auto constexpr kExpected = R"pb(
    type: "storage.googleapis.com/Client"
    labels { key: "project_id" value: "test-project" }
    labels { key: "location" value: "us-central1" }
    labels { key: "cloud_platform" value: "gcp" }
    labels { key: "host_id" value: "test-host-id" }
    labels { key: "api" value: "GRPC" }
  )pb";
  auto expected = google::api::MonitoredResource{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpected, &expected));
  EXPECT_THAT(mr, IsProtoEqual(expected));
}

TEST(MetricsExporterOptions, DefaultMonitoredResource) {
  auto actual = MetricsExporterOptions(
      Project("test-project"),
      opentelemetry::sdk::resource::Resource::Create({}));

  EXPECT_TRUE(actual.has<otel::MonitoredResourceOption>());
  auto mr = actual.get<otel::MonitoredResourceOption>();
  auto labels = mr.labels();
  // The `instance_id` label has unpredictable values,
  EXPECT_THAT(labels, Contains(Pair("instance_id", MatchesInstanceId())));
  mr.mutable_labels()->erase("instance_id");

  auto constexpr kExpected = R"pb(
    type: "storage.googleapis.com/Client"
    labels { key: "project_id" value: "test-project" }
    labels { key: "location" value: "global" }
    labels { key: "cloud_platform" value: "unknown" }
    labels { key: "host_id" value: "unknown" }
    labels { key: "api" value: "GRPC" }
  )pb";
  auto expected = google::api::MonitoredResource{};
  ASSERT_TRUE(TextFormat::ParseFromString(kExpected, &expected));
  EXPECT_THAT(mr, IsProtoEqual(expected));
}

TEST(MetricsExporterOptions, LocationAndHostIdPrecedenceAndInvalidAttributes) {
  auto labels_for = [](opentelemetry::sdk::resource::Resource const& resource) {
    Options const opts =
        MetricsExporterOptions(Project("test-project"), resource);
    return opts.get<otel::MonitoredResourceOption>().labels();
  };

  // `cloud.region` takes precedence over `cloud.availability_zone`.
  google::protobuf::Map<std::string, std::string> const both =
      labels_for(opentelemetry::sdk::resource::Resource::Create({
          {"cloud.region", "europe-west1"},
          {"cloud.availability_zone", "us-central1-c"},
      }));
  EXPECT_THAT(both, Contains(Pair("location", "europe-west1")));

  // Empty `cloud.region` falls back to `cloud.availability_zone` (with trailing
  // zone segment stripped for zonal GKE-style `region-zone` values).
  google::protobuf::Map<std::string, std::string> const zonal =
      labels_for(opentelemetry::sdk::resource::Resource::Create({
          {"cloud.region", ""},
          {"cloud.availability_zone", "us-west1-a"},
      }));
  EXPECT_THAT(zonal, Contains(Pair("location", "us-west1")));

  // Single-hyphen, 3-hyphen, and trailing-hyphen availability zones are kept
  // verbatim.
  google::protobuf::Map<std::string, std::string> const regional_az =
      labels_for(opentelemetry::sdk::resource::Resource::Create({
          {"cloud.availability_zone", "us-west1"},
      }));
  EXPECT_THAT(regional_az, Contains(Pair("location", "us-west1")));
  google::protobuf::Map<std::string, std::string> const three_hyphens =
      labels_for(opentelemetry::sdk::resource::Resource::Create({
          {"cloud.availability_zone", "us-west1-a-b"},
      }));
  EXPECT_THAT(three_hyphens, Contains(Pair("location", "us-west1-a-b")));
  google::protobuf::Map<std::string, std::string> const trailing_hyphen =
      labels_for(opentelemetry::sdk::resource::Resource::Create({
          {"cloud.availability_zone", "us-west1-"},
      }));
  EXPECT_THAT(trailing_hyphen, Contains(Pair("location", "us-west1-")));

  // `host_id` prefers `faas.id` > `faas.instance` > `host.id` > `unknown`.
  EXPECT_THAT(labels_for(opentelemetry::sdk::resource::Resource::Create({
                  {"faas.id", "id-1"},
                  {"faas.instance", "inst-1"},
                  {"host.id", "host-1"},
              })),
              Contains(Pair("host_id", "id-1")));
  EXPECT_THAT(labels_for(opentelemetry::sdk::resource::Resource::Create({
                  {"faas.instance", "inst-1"},
                  {"host.id", "host-1"},
              })),
              Contains(Pair("host_id", "inst-1")));
  EXPECT_THAT(labels_for(opentelemetry::sdk::resource::Resource::Create({
                  {"faas.instance", ""},
                  {"host.id", "host-1"},
              })),
              Contains(Pair("host_id", "host-1")));

  // Empty and non-string attribute values fall back to defaults without
  // throwing.
  google::protobuf::Map<std::string, std::string> const invalid =
      labels_for(opentelemetry::sdk::resource::Resource::Create({
          {"cloud.region", std::int64_t{42}},
          {"cloud.availability_zone", std::int64_t{99}},
          {"cloud.platform", ""},
          {"faas.id", true},
          {"faas.instance", std::int64_t{7}},
          {"host.id", ""},
      }));
  EXPECT_THAT(invalid, Contains(Pair("location", "global")));
  EXPECT_THAT(invalid, Contains(Pair("cloud_platform", "unknown")));
  EXPECT_THAT(invalid, Contains(Pair("host_id", "unknown")));
}

/// @test Verify the formatter routes instruments to the right namespace.
///
/// Customer-visible gRPC and SDK instruments stay under `client/`, while
/// internal-only instruments opt into `internal/client/`. Only a leading
/// prefix may route to `internal/client/`, so a gRPC instrument cannot reach
/// the internal namespace by accident.
TEST(MetricsExporterOptions, MetricNameFormatter) {
  auto actual = MetricsExporterOptions(
      Project("test-project"),
      opentelemetry::sdk::resource::Resource::Create({}));
  ASSERT_TRUE(actual.has<otel::MetricNameFormatterOption>());
  auto const formatter = actual.get<otel::MetricNameFormatterOption>();

  struct TestCase {
    std::string input;
    std::string expected;
  } const cases[] = {
      // gRPC's instruments are customer-visible, and keep the `client/`
      // namespace. Note that `.` becomes `/`.
      {"grpc.client.attempt.duration",
       "storage.googleapis.com/client/grpc/client/attempt/duration"},
      // Internal-only instruments opt into the internal namespace by naming
      // themselves `internal/client/<name>` (with `.` normalized to `/`).
      {"internal/client/channel_creation_latency",
       "storage.googleapis.com/internal/client/channel_creation_latency"},
      {"internal/client/foo.bar",
       "storage.googleapis.com/internal/client/foo/bar"},
      {"internal.client.foo", "storage.googleapis.com/internal/client/foo"},
      // Only a leading prefix counts, otherwise a gRPC instrument could
      // accidentally land in the internal namespace.
      {"client/internal/client/duration",
       "storage.googleapis.com/client/client/internal/client/duration"},
      // Standard and debug OTel SDK instruments map to their Cloud Monitoring
      // descriptor names under `storage.googleapis.com/client/`.
      {"gcp.client.request.duration",
       "storage.googleapis.com/client/request_duration"},
      {"gcp.storage.client.operations",
       "storage.googleapis.com/client/operations"},
      {"gcp.storage.client.attempts", "storage.googleapis.com/client/attempts"},
      {"gcp.storage.client.retries", "storage.googleapis.com/client/retries"},
      {"gcp.storage.client.errors", "storage.googleapis.com/client/errors"},
      {"gcp.storage.client.request.body.size",
       "storage.googleapis.com/client/request_body_size"},
      {"gcp.storage.client.response.body.size",
       "storage.googleapis.com/client/response_body_size"},
      {"gcp.storage.client.ttfb", "storage.googleapis.com/client/ttfb"},
      {"gcp.storage.client.server.unreached",
       "storage.googleapis.com/client/server_unreached"},
      {"rpc.client.call.duration",
       "storage.googleapis.com/client/rpc/client/call/duration"},
      {"http.client.request.duration",
       "storage.googleapis.com/client/http/client/request/duration"},
      {"gcp.storage.client.network.io",
       "storage.googleapis.com/client/network_io"},
      {"gcp.storage.client.stall.duration",
       "storage.googleapis.com/client/stall_duration"},
      {"gcp.storage.client.server.duration",
       "storage.googleapis.com/client/server_duration"},
      {"gcp.storage.client.network.tls.handshake.duration",
       "storage.googleapis.com/client/network_tls_handshake_duration"},
      {"gcp.storage.client.network.dns.lookup.duration",
       "storage.googleapis.com/client/network_dns_lookup_duration"},
      {"gcp.storage.client.network.tcp.connect.duration",
       "storage.googleapis.com/client/network_tcp_connect_duration"},
      {"gcp.storage.client.auth.credential_refresh.duration",
       "storage.googleapis.com/client/auth_credential_refresh_duration"},
      {"gcp.storage.client.request.active",
       "storage.googleapis.com/client/request_active"},
  };
  for (auto const& t : cases) {
    SCOPED_TRACE("Testing with " + t.input);
    EXPECT_THAT(formatter(t.input), Eq(t.expected));
  }
}

std::string MissingFile() {
  return internal::PathAppend(
      ::testing::TempDir(),
      "grpc-metrics-exporter-options-test-missing-file.json");
}

std::shared_ptr<Credentials> AccessTokenCredentials() {
  return MakeAccessTokenCredentials(
      "test-only-invalid",
      std::chrono::system_clock::now() + std::chrono::minutes(15));
}

nlohmann::json ServiceAccountKey() {
  return nlohmann::json{
      {"type", "service_account"},
      {"project_id", "project-id-credentials"},
      {"private_key_id", "test-only-key-id"},
      {"private_key", google::cloud::storage::testing::kWellFormattedKey},
      {"client_email", "sa@invalid-test-only-project.iam.gserviceaccount.com"},
      {"client_id", "invalid-test-only-client-id"},
      {"auth_uri", "https://accounts.google.com/o/oauth2/auth"},
      {"token_uri", "https://accounts.google.com/o/oauth2/token"},
      {"auth_provider_x509_cert_url",
       "https://www.googleapis.com/oauth2/v1/certs"},
      {"client_x509_cert_url",
       "https://www.googleapis.com/robot/v1/metadata/x509/"
       "foo-email%40foo-project.iam.gserviceaccount.com"},
  };
}

/// @test Verify `MetricsExporterConnectionOptions()` forwards only the client's
/// credential, CA certificates, and proxy options, omitting Storage-specific
/// channel and request options.
TEST(MetricsExporterConnectionOptions, ForwardsClientConnectionOptions) {
  std::shared_ptr<Credentials> const unified = AccessTokenCredentials();
  std::shared_ptr<grpc::ChannelCredentials> const channel =
      grpc::InsecureChannelCredentials();
  Options const storage_options =
      Options{}
          .set<UnifiedCredentialsOption>(unified)
          .set<GrpcCredentialOption>(channel)
          .set<CARootsFilePathOption>("/test-only/ca-certificates.pem")
          .set<ProxyOption>(
              ProxyConfig().set_hostname("proxy.example.com").set_port("3128"))
          .set<AuthorityOption>("storage.googleapis.com")
          .set<UserProjectOption>("test-only-user-project")
          .set<CustomHeadersOption>({{"x-test-only-header", "value"}})
          .set<GrpcChannelArgumentsOption>({{"test-only-argument", "value"}})
          .set<GrpcNumChannelsOption>(4)
          .set<storage::ProjectIdOption>("test-only-project");

  Options const actual = MetricsExporterConnectionOptions(storage_options);
  EXPECT_THAT(actual.get<UnifiedCredentialsOption>(), Eq(unified));
  EXPECT_THAT(actual.get<GrpcCredentialOption>(), Eq(channel));
  EXPECT_EQ(actual.get<CARootsFilePathOption>(),
            "/test-only/ca-certificates.pem");
  EXPECT_EQ(actual.get<ProxyOption>().hostname(), "proxy.example.com");
  EXPECT_EQ(actual.get<ProxyOption>().port(), "3128");

  EXPECT_FALSE(actual.has<AuthorityOption>());
  EXPECT_FALSE(actual.has<UserProjectOption>());
  EXPECT_FALSE(actual.has<CustomHeadersOption>());
  EXPECT_FALSE(actual.has<GrpcChannelArgumentsOption>());
  EXPECT_FALSE(actual.has<GrpcNumChannelsOption>());
  EXPECT_FALSE(actual.has<storage::ProjectIdOption>());
}

/// @test Verify `MetricsExporterConnectionOptions()` leaves unset connection
/// options absent instead of synthesizing defaults.
TEST(MetricsExporterConnectionOptions, OmitsUnsetConnectionOptions) {
  Options const actual = MetricsExporterConnectionOptions(Options{});
  EXPECT_FALSE(actual.has<UnifiedCredentialsOption>());
  EXPECT_FALSE(actual.has<GrpcCredentialOption>());
  EXPECT_FALSE(actual.has<CARootsFilePathOption>());
  EXPECT_FALSE(actual.has<ProxyOption>());
  EXPECT_FALSE(actual.has<EndpointOption>());
  EXPECT_FALSE(actual.has<internal::UniverseDomainOption>());
}

/// Controls process-wide environment variables read by `DefaultOptionsGrpc()`
/// and the ADC lookup so `DetectMetricsExportMode()` tests are deterministic.
class DetectMetricsExportModeTest : public ::testing::Test {
 protected:
  void SetApplicationDefaultCredentials(std::string const& contents) {
    adc_file_.emplace(contents);
    adc_override_.emplace("GOOGLE_APPLICATION_CREDENTIALS", adc_file_->name());
  }

  void SetMissingApplicationDefaultCredentials() {
    adc_override_.emplace("GOOGLE_APPLICATION_CREDENTIALS", MissingFile());
  }

 private:
  ScopedEnvironment universe_domain_{"GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt};
  ScopedEnvironment emulator_{
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt};
  ScopedEnvironment preserve_credentials_{
      "GOOGLE_CLOUD_CPP_STORAGE_TESTING_PRESERVE_CREDENTIALS", std::nullopt};
  ScopedEnvironment interconnect_{
      "GOOGLE_CLOUD_ENABLE_DIRECT_PATH_XDS_OVER_INTERCONNECT", std::nullopt};
  ScopedEnvironment adc_{"GOOGLE_APPLICATION_CREDENTIALS", std::nullopt};
  ScopedEnvironment home_{"HOME", std::nullopt};
  ScopedEnvironment appdata_{"APPDATA", std::nullopt};
  std::optional<storage::testing::TempFile> adc_file_;
  std::optional<ScopedEnvironment> adc_override_;
};

struct EndpointModeCase {
  std::string name;
  std::string endpoint;
  std::optional<std::string> universe_domain;
  MetricsExportMode expected;
};

class DetectMetricsExportModeEndpointTest
    : public DetectMetricsExportModeTest,
      public ::testing::WithParamInterface<EndpointModeCase> {};

/// @test Verify `DetectMetricsExportMode()` enables export only when the
/// parsed endpoint host is a subdomain of the client's universe domain.
TEST_P(DetectMetricsExportModeEndpointTest, ClassifiesEndpoint) {
  EndpointModeCase const& param = GetParam();
  Options options =
      Options{}
          .set<EndpointOption>(param.endpoint)
          .set<UnifiedCredentialsOption>(MakeComputeEngineCredentials());
  if (param.universe_domain.has_value()) {
    options.set<internal::UniverseDomainOption>(*param.universe_domain);
  }
  EXPECT_EQ(DetectMetricsExportMode(options), param.expected);
}

INSTANTIATE_TEST_SUITE_P(
    Endpoint, DetectMetricsExportModeEndpointTest,
    ::testing::Values(
        EndpointModeCase{"CloudPath", "storage.googleapis.com", std::nullopt,
                         MetricsExportMode::kWithHostResource},
        EndpointModeCase{"CloudPathWithPort", "storage.googleapis.com:443",
                         std::nullopt, MetricsExportMode::kWithHostResource},
        EndpointModeCase{"DirectPath", "google-c2p:///storage.googleapis.com",
                         std::nullopt, MetricsExportMode::kWithHostResource},
        EndpointModeCase{
            "Interconnect",
            "google-c2p:///storage-direct.googleapis.com?force-xds",
            std::nullopt, MetricsExportMode::kWithHostResource},
        EndpointModeCase{"CustomUniverseDomain", "storage.ud.net", "ud.net",
                         MetricsExportMode::kWithHostResource},
        EndpointModeCase{"OtherUniverseEndpoint", "storage.ud.net",
                         std::nullopt, MetricsExportMode::kDisabled},
        EndpointModeCase{"DefaultEndpointInOtherUniverse",
                         "storage.googleapis.com", "ud.net",
                         MetricsExportMode::kDisabled},
        EndpointModeCase{"SuffixWithoutDot", "storage.notgoogleapis.com",
                         std::nullopt, MetricsExportMode::kDisabled},
        EndpointModeCase{"Localhost", "localhost:8080", std::nullopt,
                         MetricsExportMode::kDisabled},
        EndpointModeCase{"DnsScheme", "dns:///storage.googleapis.com",
                         std::nullopt, MetricsExportMode::kDisabled},
        EndpointModeCase{"EndpointWithPath", "storage.googleapis.com/path",
                         std::nullopt, MetricsExportMode::kDisabled},
        EndpointModeCase{"EmptyEndpoint", "", std::nullopt,
                         MetricsExportMode::kDisabled}),
    [](::testing::TestParamInfo<EndpointModeCase> const& info) {
      return info.param.name;
    });

struct CredentialsModeCase {
  std::string name;
  std::function<Options()> make_options;
  MetricsExportMode expected;
};

class DetectMetricsExportModeCredentialsTest
    : public DetectMetricsExportModeTest,
      public ::testing::WithParamInterface<CredentialsModeCase> {};

/// @test Verify `DetectMetricsExportMode()` classifies credential kinds and
/// universe-domain compatibility into host-attributed, non-host, or disabled.
TEST_P(DetectMetricsExportModeCredentialsTest, ClassifiesCredentials) {
  CredentialsModeCase const& param = GetParam();
  EXPECT_EQ(DetectMetricsExportMode(param.make_options()), param.expected);
}

INSTANTIATE_TEST_SUITE_P(
    Credentials, DetectMetricsExportModeCredentialsTest,
    ::testing::Values(
        CredentialsModeCase{"ComputeEngine",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeComputeEngineCredentials());
                            },
                            MetricsExportMode::kWithHostResource},
        CredentialsModeCase{"GoogleDefaultHostMetadata",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeGoogleDefaultCredentials());
                            },
                            MetricsExportMode::kWithHostResource},
        CredentialsModeCase{
            "ImpersonationFromComputeEngine",
            [] {
              return Options{}
                  .set<EndpointOption>("storage.googleapis.com")
                  .set<UnifiedCredentialsOption>(
                      MakeImpersonateServiceAccountCredentials(
                          MakeComputeEngineCredentials(),
                          "target@invalid-test-only.iam.gserviceaccount.com"));
            },
            MetricsExportMode::kWithHostResource},
        CredentialsModeCase{"AccessToken",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      AccessTokenCredentials());
                            },
                            MetricsExportMode::kWithoutHostResource},
        CredentialsModeCase{"GrpcCredentialOnly",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<GrpcCredentialOption>(
                                      grpc::InsecureChannelCredentials());
                            },
                            MetricsExportMode::kWithoutHostResource},
        CredentialsModeCase{"ServiceAccountDefaultUniverse",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeServiceAccountCredentials(
                                          ServiceAccountKey().dump()));
                            },
                            MetricsExportMode::kWithoutHostResource},
        CredentialsModeCase{"ServiceAccountMatchingCustomUniverse",
                            [] {
                              nlohmann::json key = ServiceAccountKey();
                              key["universe_domain"] = "ud.net";
                              return Options{}
                                  .set<EndpointOption>("storage.ud.net")
                                  .set<internal::UniverseDomainOption>("ud.net")
                                  .set<UnifiedCredentialsOption>(
                                      MakeServiceAccountCredentials(
                                          key.dump()));
                            },
                            MetricsExportMode::kWithoutHostResource},
        CredentialsModeCase{"ServiceAccountMismatchedUniverse",
                            [] {
                              nlohmann::json key = ServiceAccountKey();
                              key["universe_domain"] = "ud.net";
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeServiceAccountCredentials(
                                          key.dump()));
                            },
                            MetricsExportMode::kDisabled},
        CredentialsModeCase{"ServiceAccountDefaultKeyInCustomUniverse",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.ud.net")
                                  .set<internal::UniverseDomainOption>("ud.net")
                                  .set<UnifiedCredentialsOption>(
                                      MakeServiceAccountCredentials(
                                          ServiceAccountKey().dump()));
                            },
                            MetricsExportMode::kDisabled},
        CredentialsModeCase{"ServiceAccountInvalidJson",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeServiceAccountCredentials(
                                          "not-json"));
                            },
                            MetricsExportMode::kDisabled},
        CredentialsModeCase{"ServiceAccountMissingFile",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeServiceAccountCredentialsFromFile(
                                          MissingFile()));
                            },
                            MetricsExportMode::kDisabled},
        CredentialsModeCase{"InsecureCredentials",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeInsecureCredentials());
                            },
                            MetricsExportMode::kDisabled},
        CredentialsModeCase{"ApiKeyCredentials",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeApiKeyCredentials("test-api-key"));
                            },
                            MetricsExportMode::kDisabled},
        CredentialsModeCase{"GdchServiceAccountCredentials",
                            [] {
                              return Options{}
                                  .set<EndpointOption>("storage.googleapis.com")
                                  .set<UnifiedCredentialsOption>(
                                      MakeGDCHServiceAccountCredentials("{}"));
                            },
                            MetricsExportMode::kDisabled},
        CredentialsModeCase{
            "ErrorCredentials",
            [] {
              return Options{}
                  .set<EndpointOption>("storage.googleapis.com")
                  .set<UnifiedCredentialsOption>(internal::MakeErrorCredentials(
                      Status(StatusCode::kPermissionDenied, "test-only")));
            },
            MetricsExportMode::kDisabled}),
    [](::testing::TestParamInfo<CredentialsModeCase> const& info) {
      return info.param.name;
    });

/// @test Verify `DetectMetricsExportMode()` inspects ADC files for
/// `MakeGoogleDefaultCredentials()`, disabling host attribution for matching
/// files and disabling export on mismatched or unreadable files.
TEST_F(DetectMetricsExportModeTest, DefaultCredentialsAdcFile) {
  Options const options =
      Options{}
          .set<EndpointOption>("storage.googleapis.com")
          .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials());

  SetApplicationDefaultCredentials(ServiceAccountKey().dump());
  EXPECT_EQ(DetectMetricsExportMode(options),
            MetricsExportMode::kWithoutHostResource);

  nlohmann::json other_universe_key = ServiceAccountKey();
  other_universe_key["universe_domain"] = "ud.net";
  SetApplicationDefaultCredentials(other_universe_key.dump());
  EXPECT_EQ(DetectMetricsExportMode(options), MetricsExportMode::kDisabled);

  SetMissingApplicationDefaultCredentials();
  EXPECT_EQ(DetectMetricsExportMode(options), MetricsExportMode::kDisabled);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

// Copyright 2025 Google LLC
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

#include "google/cloud/opentelemetry/internal/monitoring_exporter.h"
#include "google/cloud/monitoring/v3/mocks/mock_metric_connection.h"
#include "google/cloud/opentelemetry/internal/time_series.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/algorithm.h"
#include "google/cloud/internal/credentials_impl.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/cloud/universe_domain_options.h"
#include "google/cloud/version.h"
#include <gmock/gmock.h>
#include <grpcpp/security/credentials.h>
#include <nlohmann/json.hpp>
#include <opentelemetry/sdk/metrics/export/metric_producer.h>
#include <opentelemetry/sdk/resource/resource.h>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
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
using ::testing::ResultOf;
using ::testing::SizeIs;
using ::testing::StartsWith;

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
        "otel-monitoring-exporter-test-" +
            google::cloud::internal::Sample(
                generator, 8, "abcdefghijklmnopqrstuvwxyz0123456789") +
            ".json");
  }

  std::string path_;
};

std::string MissingFile() {
  return google::cloud::internal::PathAppend(
      ::testing::TempDir(), "otel-monitoring-exporter-test-missing-file.json");
}

std::shared_ptr<Credentials> AccessTokenCredentials() {
  return MakeAccessTokenCredentials(
      "test-only-invalid",
      std::chrono::system_clock::now() + std::chrono::minutes(15));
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

auto MetricTypePrefix(std::string const& type) {
  return ResultOf(
      "metric.type",
      [](google::monitoring::v3::TimeSeries const& ts) {
        return ts.metric().type();
      },
      StartsWith(type));
}

auto RequestProject(std::string const& project) {
  return ResultOf(
      "resource.project",
      [](google::monitoring::v3::CreateTimeSeriesRequest const& request) {
        return request.name();
      },
      Eq(project));
}

auto ResourceLabelsAre(
    std::unordered_map<std::string, std::string> const& resource_labels) {
  return ResultOf(
      "resource.labels",
      [](google::monitoring::v3::TimeSeries const& ts) {
        auto const& labels = ts.resource().labels();
        return std::unordered_map<std::string, std::string>(labels.begin(),
                                                            labels.end());
      },
      Eq(resource_labels));
}

opentelemetry::sdk::metrics::ResourceMetrics MakeResourceMetrics(
    std::vector<std::unordered_map<std::string, std::string>> const&
        resource_labels) {
  opentelemetry::sdk::metrics::ScopeMetrics sm;
  for (auto const& r : resource_labels) {
    opentelemetry::sdk::metrics::PointDataAttributes pda;
    pda.point_data = opentelemetry::sdk::metrics::SumPointData{};
    for (auto const& l : r) {
      pda.attributes.SetAttribute(l.first, l.second);
    }

    opentelemetry::sdk::metrics::MetricData md;
    md.instrument_descriptor.type_ = {};
    md.instrument_descriptor.value_type_ = {};
    md.point_data_attr_.push_back(pda);

    sm.metric_data_.push_back(md);
  }

  opentelemetry::sdk::metrics::ResourceMetrics rm;
  rm.resource_ = nullptr;
  rm.scope_metric_data_.push_back(std::move(sm));

  return rm;
}

TEST(MonitoringExporter, ExportSuccess) {
  std::unordered_map<std::string, std::string> resource_labels_1{
      {"project_id", "my-project-1"},
      {"instance", "my-instance-1"},
      {"cluster", "my-cluster-1"},
      {"table", "my-table-1"},
      {"zone", "my-zone-1"}};

  std::unordered_map<std::string, std::string> resource_labels_2{
      {"project_id", "my-project-2"},
      {"instance", "my-instance-2"},
      {"cluster", "my-cluster-2"},
      {"table", "my-table-2"},
      {"zone", "my-zone-2"}};

  auto mock =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  EXPECT_CALL(*mock, CreateTimeSeries(RequestProject("projects/my-project-1")))
      .WillOnce(
          [&](google::monitoring::v3::CreateTimeSeriesRequest const& request) {
            EXPECT_THAT(request.time_series(), SizeIs(1));
            EXPECT_THAT(request.time_series(),
                        Each(MetricTypePrefix("workload.googleapis.com/")));
            EXPECT_THAT(request.time_series(0),
                        ResourceLabelsAre(resource_labels_1));
            return Status();
          });
  EXPECT_CALL(*mock, CreateTimeSeries(RequestProject("projects/my-project-2")))
      .WillOnce(
          [&](google::monitoring::v3::CreateTimeSeriesRequest const& request) {
            EXPECT_THAT(request.time_series(), SizeIs(1));
            EXPECT_THAT(request.time_series(),
                        Each(MetricTypePrefix("workload.googleapis.com/")));
            EXPECT_THAT(request.time_series(0),
                        ResourceLabelsAre(resource_labels_2));
            return Status();
          });

  auto resource_fn =
      [&](opentelemetry::sdk::metrics::PointDataAttributes const& pda) {
        google::api::MonitoredResource resource;
        resource.set_type("bigtable_client_raw");
        auto& labels = *resource.mutable_labels();
        auto const& attributes = pda.attributes.GetAttributes();
        labels["project_id"] =
            std::get<std::string>(attributes.find("project_id")->second);
        labels["instance"] =
            std::get<std::string>(attributes.find("instance")->second);
        labels["cluster"] =
            std::get<std::string>(attributes.find("cluster")->second);
        labels["table"] =
            std::get<std::string>(attributes.find("table")->second);
        labels["zone"] = std::get<std::string>(attributes.find("zone")->second);
        return std::make_pair(labels["project_id"], resource);
      };

  auto filter_fn = [resources =
                        std::set<std::string>{"project_id", "instance",
                                              "cluster", "table", "zone"}](
                       std::string const& l,
                       opentelemetry::sdk::metrics::PointAttributes const&) {
    return internal::Contains(resources, l);
  };

  auto exporter =
      MakeMonitoringExporter(resource_fn, filter_fn, std::move(mock), {});
  auto data = MakeResourceMetrics({resource_labels_1, resource_labels_2});
  auto result = exporter->Export(data);
  EXPECT_EQ(result, opentelemetry::sdk::common::ExportResult::kSuccess);
}

TEST(MonitoringExporterTest, MakeFilterNoOption) {
  auto mock =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  Options options;

  auto exporter = std::make_unique<MonitoringExporter>(Project("test-project"),
                                                       mock, options);
  EXPECT_NE(exporter, nullptr);
}

TEST(MonitoringExporterTest, MakeFilterEmptySet) {
  auto mock =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  Options options;
  options.set<otel_internal::ResourceFilterDataFnOption>(
      std::set<std::string>{});

  auto exporter = std::make_unique<MonitoringExporter>(Project("test-project"),
                                                       mock, options);
  EXPECT_NE(exporter, nullptr);
}

TEST(MonitoringExporterTest, MakeFilterWithExcludedKeys) {
  auto mock =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  Options options;
  std::set<std::string> excluded{"service_name", "service_version"};
  options.set<otel_internal::ResourceFilterDataFnOption>(excluded);

  auto exporter = std::make_unique<MonitoringExporter>(Project("test-project"),
                                                       mock, options);
  EXPECT_NE(exporter, nullptr);
}

class DetectMetricsExportModeTest : public ::testing::Test {
 protected:
  void SetApplicationDefaultCredentials(std::string const& contents) {
    adc_file_.emplace(contents);
    adc_override_.emplace("GOOGLE_APPLICATION_CREDENTIALS", adc_file_->path());
  }

  void SetMissingApplicationDefaultCredentials() {
    adc_override_.emplace("GOOGLE_APPLICATION_CREDENTIALS", MissingFile());
  }

 private:
  ScopedEnvironment universe_domain_{"GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt};
  ScopedEnvironment metric_endpoint_{"GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT",
                                     std::nullopt};
  ScopedEnvironment adc_{"GOOGLE_APPLICATION_CREDENTIALS", std::nullopt};
  ScopedEnvironment gcloud_adc_{"GOOGLE_GCLOUD_ADC_PATH_OVERRIDE",
                                MissingFile()};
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
        EndpointCase{"CustomUniverseDomain", "bigtable.tpc.invalid",
                     "tpc.invalid", MetricsExportMode::kWithHostResource},
        EndpointCase{"OtherUniverseWithoutOption", "bigtable.tpc.invalid",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"DefaultEndpointInOtherUniverse",
                     "bigtable.googleapis.com", "tpc.invalid",
                     MetricsExportMode::kDisabled},
        EndpointCase{"EmptyUniverseDomain", "bigtable.googleapis.com", "",
                     MetricsExportMode::kDisabled},
        EndpointCase{"BareUniverseDomain", "googleapis.com", std::nullopt,
                     MetricsExportMode::kDisabled},
        EndpointCase{"SuffixWithoutDot", "bigtable.notgoogleapis.com",
                     std::nullopt, MetricsExportMode::kDisabled},
        EndpointCase{"IpLiteral", "10.0.0.1:443", std::nullopt,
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
  ScopedEnvironment const ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "tpc.invalid");
  Options const gdu_endpoint =
      Options{}
          .set<EndpointOption>("bigtable.googleapis.com")
          .set<internal::UniverseDomainOption>("googleapis.com")
          .set<UnifiedCredentialsOption>(AccessTokenCredentials());
  EXPECT_THAT(DetectMetricsExportMode(gdu_endpoint),
              Eq(MetricsExportMode::kDisabled));

  Options const tpc_endpoint =
      Options{}
          .set<EndpointOption>("bigtable.tpc.invalid")
          .set<internal::UniverseDomainOption>("googleapis.com")
          .set<UnifiedCredentialsOption>(AccessTokenCredentials());
  EXPECT_THAT(DetectMetricsExportMode(tpc_endpoint),
              Eq(MetricsExportMode::kWithoutHostResource));
}

TEST_F(DetectMetricsExportModeTest, IgnoresMetricServiceEndpointEnvVar) {
  ScopedEnvironment const metric_endpoint(
      "GOOGLE_CLOUD_CPP_METRIC_SERVICE_ENDPOINT", "monitoring.example.com");
  Options const outside =
      Options{}
          .set<EndpointOption>("bigtable.tpc.invalid")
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
  EXPECT_THAT(
      DetectMetricsExportMode(
          Options{}
              .set<EndpointOption>("bigtable.googleapis.com")
              .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())),
      Eq(MetricsExportMode::kWithoutHostResource));

  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(ServiceAccountKey().dump()))),
              Eq(MetricsExportMode::kWithoutHostResource));
  nlohmann::json tpc_sa = ServiceAccountKey();
  tpc_sa["universe_domain"] = "tpc.invalid";
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeServiceAccountCredentials(tpc_sa.dump()),
                             "bigtable.tpc.invalid", "tpc.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeServiceAccountCredentials(tpc_sa.dump()))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentials(ServiceAccountKey().dump()),
                  "bigtable.tpc.invalid", "tpc.invalid")),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(
                  with_creds(MakeServiceAccountCredentials("not-json"))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentialsFromFile(MissingFile()))),
              Eq(MetricsExportMode::kDisabled));

  ScopedTempFile const sa_file(tpc_sa.dump());
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentialsFromFile(sa_file.path()),
                  "bigtable.tpc.invalid", "tpc.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeServiceAccountCredentialsFromFile(sa_file.path()))),
              Eq(MetricsExportMode::kDisabled));

  nlohmann::json tpc_external = ExternalAccountKey();
  tpc_external["universe_domain"] = "tpc.invalid";
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeExternalAccountCredentials(tpc_external.dump()))),
              Eq(MetricsExportMode::kDisabled));
  EXPECT_THAT(DetectMetricsExportMode(with_creds(
                  MakeExternalAccountCredentials(tpc_external.dump()),
                  "bigtable.tpc.invalid", "tpc.invalid")),
              Eq(MetricsExportMode::kWithoutHostResource));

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
              Eq(MetricsExportMode::kWithoutHostResource));
}

TEST_F(DetectMetricsExportModeTest, InspectsAdcFile) {
  Options const options =
      Options{}
          .set<EndpointOption>("bigtable.googleapis.com")
          .set<UnifiedCredentialsOption>(MakeGoogleDefaultCredentials());

  SetApplicationDefaultCredentials(ServiceAccountKey().dump());
  EXPECT_THAT(DetectMetricsExportMode(options),
              Eq(MetricsExportMode::kWithoutHostResource));

  nlohmann::json tpc_key = ServiceAccountKey();
  tpc_key["universe_domain"] = "tpc.invalid";
  SetApplicationDefaultCredentials(tpc_key.dump());
  EXPECT_THAT(DetectMetricsExportMode(options),
              Eq(MetricsExportMode::kDisabled));

  SetMissingApplicationDefaultCredentials();
  EXPECT_THAT(DetectMetricsExportMode(options),
              Eq(MetricsExportMode::kDisabled));
}

TEST_F(DetectMetricsExportModeTest, LogsDisableReasons) {
  {
    ScopedLog log;
    Options const options =
        Options{}
            .set<EndpointOption>("bigtable.tpc.invalid:443")
            .set<UnifiedCredentialsOption>(AccessTokenCredentials());
    EXPECT_THAT(DetectMetricsExportMode(options),
                Eq(MetricsExportMode::kDisabled));
    EXPECT_THAT(log.ExtractLines(),
                Contains(AllOf(HasSubstr("metrics export is disabled"),
                               HasSubstr("endpoint_host=bigtable.tpc.invalid,"),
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
          .set<internal::UniverseDomainOption>("tpc.invalid")
          .set<EndpointOption>("bigtable.tpc.invalid")
          .set<AuthorityOption>("bigtable.tpc.invalid")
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
  EXPECT_THAT(actual.get<internal::UniverseDomainOption>(), Eq("tpc.invalid"));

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
                                   "restricted.tpc.invalid" +
                                   std::string(suffix))
              .set<internal::UniverseDomainOption>("tpc.invalid"));
      EXPECT_THAT(restricted_ud.get<EndpointOption>(),
                  Eq("restricted.tpc.invalid"));
      EXPECT_THAT(restricted_ud.get<internal::UniverseDomainOption>(),
                  Eq("tpc.invalid"));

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
  ScopedEnvironment const ud("GOOGLE_CLOUD_UNIVERSE_DOMAIN", "tpc.invalid");

  Options const matching_env = MetricsExporterConnectionOptions(
      Options{}.set<EndpointOption>("private.tpc.invalid:443"));
  EXPECT_THAT(matching_env.get<EndpointOption>(), Eq("private.tpc.invalid"));

  Options const env_overrides_option = MetricsExporterConnectionOptions(
      Options{}
          .set<internal::UniverseDomainOption>("googleapis.com")
          .set<EndpointOption>("restricted.tpc.invalid:443"));
  EXPECT_THAT(env_overrides_option.get<EndpointOption>(),
              Eq("restricted.tpc.invalid"));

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

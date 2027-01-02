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
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/spanner/internal/spanner_operation_context_factory.h"
#include "google/cloud/monitoring/v3/mocks/mock_metric_connection.h"
#include "google/cloud/spanner/internal/defaults.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/testing_util/credentials.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "google/cloud/universe_domain_options.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/sdk/metrics/meter_provider.h>
#include <opentelemetry/semconv/incubating/cloud_attributes.h>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <vector>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace google {
namespace cloud {
namespace spanner_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::FakeSteadyClock;
using ::google::cloud::testing_util::ScopedEnvironment;
using ::google::cloud::testing_util::SetServerMetadata;
using ::google::cloud::testing_util::TestCredentialsVisitor;
using ::testing::_;
using ::testing::Contains;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::Ge;
using ::testing::IsEmpty;
using ::testing::Ne;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::Return;
using ::testing::StrEq;
using ::testing::UnorderedElementsAre;

class MockSpannerSchemaMetric : public SpannerSchemaMetric {
 public:
  MOCK_METHOD(std::unique_ptr<SpannerSchemaMetric>, clone,
              (SpannerDataLabels const&), (const, override));
};

MATCHER_P(MatchesStdRegex, pattern, "") {
  if (std::regex_match(arg, std::regex(pattern))) {
    return true;
  }
  *result_listener << "which does not match regex \"" << pattern << "\"";
  return false;
}

TEST(SpannerOperationContextFactoryTest, HandlesNullProcessRandomId) {
  DefaultSpannerOperationContextFactory factory(100, nullptr);
  auto ctx = factory.ExecuteSql();
  grpc::ClientContext client_context;
  ctx->PreCall(client_context);
  EXPECT_THAT(ctx->RequestId().value_or(""),
              MatchesStdRegex(R"(^1\.[0-9a-f]{16}\.100\.0\.1\.1$)"));
}

TEST(SpannerOperationContextFactoryTest, CounterIsolationAndRpcNames) {
  auto process_random_id =
      std::make_shared<std::string const>("0123456789abcdef");
  DefaultSpannerOperationContextFactory factory(100, process_random_id);

  // User RPCs
  auto ctx_create_session = factory.CreateSession();
  EXPECT_THAT(ctx_create_session->request_index(), Eq(1ULL));
  EXPECT_THAT(ctx_create_session->rpc_name(), StrEq("CreateSession"));

  auto ctx_exec_sql = factory.ExecuteSql();
  EXPECT_THAT(ctx_exec_sql->request_index(), Eq(2ULL));
  EXPECT_THAT(ctx_exec_sql->rpc_name(), StrEq("ExecuteSql"));

  auto ctx_commit = factory.Commit();
  EXPECT_THAT(ctx_commit->request_index(), Eq(3ULL));
  EXPECT_THAT(ctx_commit->rpc_name(), StrEq("Commit"));

  // Background RPCs
  auto bg_create_session = factory.BackgroundCreateSession();
  EXPECT_THAT(bg_create_session->request_index(), Eq(1ULL));
  EXPECT_THAT(bg_create_session->rpc_name(), StrEq("BackgroundCreateSession"));

  auto bg_batch_create = factory.BackgroundBatchCreateSessions();
  EXPECT_THAT(bg_batch_create->request_index(), Eq(2ULL));
  EXPECT_THAT(bg_batch_create->rpc_name(),
              StrEq("BackgroundBatchCreateSessions"));

  auto bg_delete = factory.BackgroundDeleteSession();
  EXPECT_THAT(bg_delete->request_index(), Eq(3ULL));
  EXPECT_THAT(bg_delete->rpc_name(), StrEq("BackgroundDeleteSession"));

  auto bg_refresh = factory.BackgroundRefreshSession();
  EXPECT_THAT(bg_refresh->request_index(), Eq(4ULL));
  EXPECT_THAT(bg_refresh->rpc_name(), StrEq("BackgroundRefreshSession"));

  // Next user RPC resumes user counter without interference from background
  // counter
  auto ctx_rollback = factory.Rollback();
  EXPECT_THAT(ctx_rollback->request_index(), Eq(4ULL));
  EXPECT_THAT(ctx_rollback->rpc_name(), StrEq("Rollback"));
}

TEST(SpannerOperationContextFactoryTest, HeaderGenerationFromFactory) {
  auto process_random_id =
      std::make_shared<std::string const>("0123456789abcdef");
  DefaultSpannerOperationContextFactory factory(5, process_random_id);

  auto op_context = factory.ExecuteSql();
  op_context->BindChannel(2);

  grpc::ClientContext client_context;
  op_context->PreCall(client_context);

  EXPECT_THAT(op_context->RequestId(),
              Optional(Eq("1.0123456789abcdef.5.2.1.1")));
}

#ifndef _WIN32
TEST(SpannerOperationContextFactoryTest,
     ForkDetectsAndRegeneratesStaticPrefix) {
  auto process_random_id =
      std::make_shared<std::string const>("0123456789abcdef");
  DefaultSpannerOperationContextFactory factory(7, process_random_id);

  auto parent_ctx = factory.ExecuteSql();
  grpc::ClientContext parent_client_context;
  parent_ctx->PreCall(parent_client_context);
  EXPECT_THAT(parent_ctx->RequestId(),
              Optional(Eq("1.0123456789abcdef.7.0.1.1")));

  int pipe_fds[2];
  ASSERT_THAT(pipe(pipe_fds), Eq(0));

  pid_t const pid = fork();
  ASSERT_THAT(pid, Ge(0));

  if (pid == 0) {
    close(pipe_fds[0]);
    auto child_ctx = factory.ExecuteSql();
    grpc::ClientContext child_client_context;
    child_ctx->PreCall(child_client_context);
    auto const child_request_id = child_ctx->RequestId().value_or("");
    write(pipe_fds[1], child_request_id.data(), child_request_id.size());
    close(pipe_fds[1]);
    _exit(0);
  }

  close(pipe_fds[1]);
  char buffer[128] = {0};
  ssize_t const bytes_read = read(pipe_fds[0], buffer, sizeof(buffer) - 1);
  close(pipe_fds[0]);

  int status = 0;
  waitpid(pid, &status, 0);
  ASSERT_THAT(WIFEXITED(status), Eq(true));
  ASSERT_THAT(WEXITSTATUS(status), Eq(0));

  std::string const child_request_id(buffer,
                                     static_cast<std::size_t>(bytes_read));
  EXPECT_THAT(child_request_id,
              MatchesStdRegex(R"(^1\.[0-9a-f]{16}\.7\.0\.2\.1$)"));
  EXPECT_THAT(child_request_id, Ne("1.0123456789abcdef.7.0.2.1"));
}
#endif

TEST(MetricsSpannerOperationContextFactoryTest,
     AllDataPlaneAndMultiplexedSessionMethodNamesAndIsolation) {
  auto process_random_id =
      std::make_shared<std::string const>("0123456789abcdef");
  spanner::Database const db("my-project", "my-instance", "my-db");
  auto mock_metric = std::make_shared<MockSpannerSchemaMetric const>();

  std::vector<std::string> seen_methods;
  EXPECT_CALL(*mock_metric, clone)
      .WillRepeatedly([&](SpannerDataLabels const& labels) {
        EXPECT_THAT(labels.database, Eq("my-db"));
        EXPECT_THAT(labels.client_name,
                    Eq("spanner-cpp/" + spanner::VersionString()));
        EXPECT_THAT(labels.client_uid, Eq("testclientuid123"));
        EXPECT_THAT(labels.status, IsEmpty());
        EXPECT_THAT(labels.directpath_enabled, Eq("false"));
        EXPECT_THAT(labels.directpath_used, Eq("false"));
        seen_methods.push_back(labels.method);
        return std::make_unique<MockSpannerSchemaMetric>();
      });

  MetricsSpannerOperationContextFactory factory(
      42, process_random_id, db, "testclientuid123", mock_metric,
      spanner::experimental::AfeServerTiming::kEnabled);

  struct RpcCase {
    std::function<std::shared_ptr<OperationContext>()> fn;
    std::string expected_rpc_name;
    std::string expected_method;
    std::uint64_t expected_req_idx;
  };
  std::vector<RpcCase> const cases = {
      {[&] { return factory.CreateSession(); }, "CreateSession",
       "Spanner.CreateSession", 1},
      {[&] { return factory.BatchCreateSessions(); }, "BatchCreateSessions",
       "Spanner.BatchCreateSessions", 2},
      {[&] { return factory.GetSession(); }, "GetSession", "Spanner.GetSession",
       3},
      {[&] { return factory.ListSessions(); }, "ListSessions",
       "Spanner.ListSessions", 4},
      {[&] { return factory.DeleteSession(); }, "DeleteSession",
       "Spanner.DeleteSession", 5},
      {[&] { return factory.ExecuteSql(); }, "ExecuteSql", "Spanner.ExecuteSql",
       6},
      {[&] { return factory.ExecuteStreamingSql(); }, "ExecuteStreamingSql",
       "Spanner.ExecuteStreamingSql", 7},
      {[&] { return factory.ExecuteBatchDml(); }, "ExecuteBatchDml",
       "Spanner.ExecuteBatchDml", 8},
      {[&] { return factory.StreamingRead(); }, "StreamingRead",
       "Spanner.StreamingRead", 9},
      {[&] { return factory.BeginTransaction(); }, "BeginTransaction",
       "Spanner.BeginTransaction", 10},
      {[&] { return factory.Commit(); }, "Commit", "Spanner.Commit", 11},
      {[&] { return factory.Rollback(); }, "Rollback", "Spanner.Rollback", 12},
      {[&] { return factory.PartitionQuery(); }, "PartitionQuery",
       "Spanner.PartitionQuery", 13},
      {[&] { return factory.PartitionRead(); }, "PartitionRead",
       "Spanner.PartitionRead", 14},
      {[&] { return factory.BatchWrite(); }, "BatchWrite", "Spanner.BatchWrite",
       15},
      // Background multiplexed session creation shares Spanner.CreateSession
      // while keeping the background request-ID counter isolated.
      {[&] { return factory.BackgroundCreateSession(); },
       "BackgroundCreateSession", "Spanner.CreateSession", 1},
  };

  std::vector<std::string> expected_methods;
  for (auto const& c : cases) {
    auto ctx = c.fn();
    EXPECT_THAT(ctx->rpc_name(), StrEq(c.expected_rpc_name));
    EXPECT_THAT(ctx->request_index(), Eq(c.expected_req_idx));
    expected_methods.push_back(c.expected_method);
  }
  EXPECT_THAT(seen_methods, ElementsAreArray(expected_methods));

  // Legacy background session pool RPCs are not instrumented in v1 and must
  // not clone metrics or inject the AFE header.
  std::size_t const before_legacy = seen_methods.size();
  testing_util::ValidateMetadataFixture metadata_fixture;
  for (auto const& ctx : {factory.BackgroundBatchCreateSessions(),
                          factory.BackgroundDeleteSession(),
                          factory.BackgroundRefreshSession()}) {
    grpc::ClientContext client_ctx;
    ctx->PreCall(client_ctx);
    EXPECT_THAT(
        metadata_fixture.GetMetadata(client_ctx),
        Not(Contains(Pair("x-goog-spanner-enable-afe-server-timing", _))));
  }
  EXPECT_THAT(seen_methods.size(), Eq(before_legacy));
}

TEST(MetricsSpannerOperationContextFactoryTest,
     ExportsAllEightMetricsWithStaticResourceAndFiftyBuckets) {
  namespace sc = ::opentelemetry::semconv;
  auto mock_conn =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  EXPECT_CALL(*mock_conn, options()).WillRepeatedly(Return(Options{}));
  std::mutex mu;
  std::vector<google::monitoring::v3::CreateTimeSeriesRequest> requests;
  EXPECT_CALL(*mock_conn, CreateServiceTimeSeries)
      .WillRepeatedly(
          [&](google::monitoring::v3::CreateTimeSeriesRequest const& req) {
            std::lock_guard<std::mutex> lk(mu);
            requests.push_back(req);
            return Status{};
          });

  auto clock = std::make_shared<FakeSteadyClock>();
  spanner::Database const db("test-project", "test-instance", "test-db");
  opentelemetry::sdk::resource::Resource const detected_resource =
      opentelemetry::sdk::resource::Resource::Create(
          {{sc::cloud::kCloudRegion, "us-central1"}});
  Options const opts =
      Options{}.set<spanner::experimental::MetricsConfigurationOption>(
          spanner::experimental::MetricsConfiguration{}
              .set_export_period(std::chrono::seconds(60))
              .set_afe_server_timing(
                  spanner::experimental::AfeServerTiming::kEnabled));

  MetricsSpannerOperationContextFactory factory(
      1, std::make_shared<std::string const>("0123456789abcdef"), db, "foobar",
      mock_conn, clock, detected_resource, opts);

  auto op_ctx = factory.ExecuteSql();

  // Attempt 1: fails UNAVAILABLE with no server-timing headers -> GFE & AFE
  // connectivity errors + UNAVAILABLE attempt latency & count.
  {
    grpc::ClientContext client_ctx;
    SetServerMetadata(client_ctx, RpcMetadata{});
    op_ctx->PreCall(client_ctx);
    clock->AdvanceTime(std::chrono::milliseconds(15));
    op_ctx->PostCall(client_ctx, Status{StatusCode::kUnavailable, "retry"});
  }

  // Attempt 2: succeeds OK with both gfet4t7 (initial) and afe (trailing).
  clock->AdvanceTime(std::chrono::milliseconds(5));
  {
    grpc::ClientContext client_ctx;
    RpcMetadata md;
    md.headers.emplace("server-timing", "gfet4t7; dur=10.5");
    md.trailers.emplace("server-timing", "afe; dur=3.25");
    SetServerMetadata(client_ctx, md);
    op_ctx->PreCall(client_ctx);
    clock->AdvanceTime(std::chrono::milliseconds(12));
    op_ctx->PostCall(client_ctx, Status{});
  }
  op_ctx->OnDone(Status{});

  static_cast<opentelemetry::sdk::metrics::MeterProvider*>(
      factory.meter_provider().get())
      ->ForceFlush();

  std::lock_guard<std::mutex> lk(mu);
  ASSERT_FALSE(requests.empty());
  auto const& last_req = requests.back();
  EXPECT_THAT(last_req.name(), Eq("projects/test-project"));

  std::map<std::string, std::vector<google::monitoring::v3::TimeSeries>>
      by_type;
  for (auto const& ts : last_req.time_series()) {
    EXPECT_THAT(ts.resource().type(), Eq("spanner_instance_client"));
    EXPECT_THAT(ts.resource().labels(),
                UnorderedElementsAre(Pair("project_id", "test-project"),
                                     Pair("instance_id", "test-instance"),
                                     Pair("instance_config", "unknown"),
                                     Pair("location", "us-central1"),
                                     Pair("client_hash", "000216")));
    // Verify none of the resource keys or OTel service_name leak into metric
    // labels.
    EXPECT_THAT(ts.metric().labels(), Not(Contains(Pair("project_id", _))));
    EXPECT_THAT(ts.metric().labels(), Not(Contains(Pair("instance_id", _))));
    EXPECT_THAT(ts.metric().labels(), Not(Contains(Pair("location", _))));
    EXPECT_THAT(ts.metric().labels(), Not(Contains(Pair("client_hash", _))));
    EXPECT_THAT(ts.metric().labels(), Not(Contains(Pair("service_name", _))));
    EXPECT_THAT(
        ts.metric().labels(),
        UnorderedElementsAre(
            Pair("database", "test-db"),
            Pair("client_name", "spanner-cpp/" + spanner::VersionString()),
            Pair("client_uid", "foobar"), Pair("method", "Spanner.ExecuteSql"),
            Pair("status", _), Pair("directpath_enabled", "false"),
            Pair("directpath_used", "false")));
    by_type[ts.metric().type()].push_back(ts);
  }

  std::string const prefix = "spanner.googleapis.com/internal/client/";
  std::set<std::string> exported_types;
  for (auto const& [k, v] : by_type) exported_types.insert(k);
  EXPECT_THAT(
      exported_types,
      UnorderedElementsAre(
          prefix + "operation_latencies", prefix + "operation_count",
          prefix + "attempt_latencies", prefix + "attempt_count",
          prefix + "gfe_latencies", prefix + "gfe_connectivity_error_count",
          prefix + "afe_latencies", prefix + "afe_connectivity_error_count"));

  // All 4 latency histograms must carry the exact 50 millisecond boundaries.
  for (char const* hist_name : {"operation_latencies", "attempt_latencies",
                                "gfe_latencies", "afe_latencies"}) {
    for (auto const& ts : by_type.at(prefix + hist_name)) {
      ASSERT_EQ(ts.points_size(), 1);
      auto const& dist = ts.points(0).value().distribution_value();
      EXPECT_THAT(dist.bucket_options().explicit_buckets().bounds(),
                  ElementsAreArray(SpannerHistogramBoundaries()));
    }
  }

  // Per-attempt attempt_count preserves both UNAVAILABLE and OK statuses.
  std::set<std::string> attempt_statuses;
  for (auto const& ts : by_type.at(prefix + "attempt_count")) {
    attempt_statuses.insert(ts.metric().labels().at("status"));
    EXPECT_THAT(ts.points(0).value().int64_value(), Eq(1));
  }
  EXPECT_THAT(attempt_statuses, UnorderedElementsAre("UNAVAILABLE", "OK"));
}

TEST(MetricsSpannerOperationContextFactoryTest, AfeDisabledOmitsAfeMetrics) {
  auto mock_conn =
      std::make_shared<monitoring_v3_mocks::MockMetricServiceConnection>();
  EXPECT_CALL(*mock_conn, options()).WillRepeatedly(Return(Options{}));
  std::mutex mu;
  std::vector<google::monitoring::v3::CreateTimeSeriesRequest> requests;
  EXPECT_CALL(*mock_conn, CreateServiceTimeSeries)
      .WillRepeatedly(
          [&](google::monitoring::v3::CreateTimeSeriesRequest const& req) {
            std::lock_guard<std::mutex> lk(mu);
            requests.push_back(req);
            return Status{};
          });

  auto clock = std::make_shared<FakeSteadyClock>();
  spanner::Database const db("test-project", "test-instance", "test-db");
  Options const opts =
      Options{}.set<spanner::experimental::MetricsConfigurationOption>(
          spanner::experimental::MetricsConfiguration{}
              .set_export_period(std::chrono::seconds(60))
              .set_afe_server_timing(
                  spanner::experimental::AfeServerTiming::kDisabled));

  MetricsSpannerOperationContextFactory factory(
      1, std::make_shared<std::string const>("0123456789abcdef"), db, "foobar",
      mock_conn, clock, opentelemetry::sdk::resource::Resource::GetEmpty(),
      opts);

  auto op_ctx = factory.Commit();
  grpc::ClientContext client_ctx;
  RpcMetadata md;
  md.headers.emplace("server-timing", "gfet4t7; dur=5.0, afe; dur=1.0");
  SetServerMetadata(client_ctx, md);
  op_ctx->PreCall(client_ctx);
  clock->AdvanceTime(std::chrono::milliseconds(8));
  op_ctx->PostCall(client_ctx, Status{});
  op_ctx->OnDone(Status{});

  static_cast<opentelemetry::sdk::metrics::MeterProvider*>(
      factory.meter_provider().get())
      ->ForceFlush();

  std::lock_guard<std::mutex> lk(mu);
  ASSERT_FALSE(requests.empty());
  std::set<std::string> exported_types;
  for (auto const& ts : requests.back().time_series()) {
    exported_types.insert(ts.metric().type());
  }
  std::string const prefix = "spanner.googleapis.com/internal/client/";
  EXPECT_THAT(exported_types,
              UnorderedElementsAre(
                  prefix + "operation_latencies", prefix + "operation_count",
                  prefix + "attempt_latencies", prefix + "attempt_count",
                  prefix + "gfe_latencies"));
}

class BuildMonitoringExporterOptionsTest : public ::testing::Test {
 private:
  ScopedEnvironment endpoint_{"GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_ENDPOINT",
                              std::nullopt};
  ScopedEnvironment authority_{"GOOGLE_CLOUD_CPP_SPANNER_DEFAULT_AUTHORITY",
                               std::nullopt};
  ScopedEnvironment emulator_{"SPANNER_EMULATOR_HOST", std::nullopt};
  ScopedEnvironment monitoring_host_{"SPANNER_MONITORING_HOST", std::nullopt};
  ScopedEnvironment universe_domain_{"GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                     std::nullopt};
  ScopedEnvironment collector_{"GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR",
                               std::nullopt};
};

TEST_F(BuildMonitoringExporterOptionsTest, StripsSpannerOptionsAndAllowlists) {
  std::shared_ptr<Credentials> const unified = MakeAccessTokenCredentials(
      "test-only-invalid",
      std::chrono::system_clock::now() + std::chrono::minutes(15));
  std::shared_ptr<grpc::ChannelCredentials> const channel =
      grpc::InsecureChannelCredentials();
  Options const client_opts = DefaultOptions(
      Options{}
          .set<UnifiedCredentialsOption>(unified)
          .set<GrpcCredentialOption>(channel)
          .set<CARootsFilePathOption>("/test-only/ca.pem")
          .set<ProxyOption>(
              ProxyConfig().set_hostname("proxy.example.com").set_port("3128"))
          .set<internal::UniverseDomainOption>("test-ud.invalid")
          .set<EndpointOption>("spanner.test-ud.invalid")
          .set<AuthorityOption>("spanner.test-ud.invalid")
          .set<GrpcNumChannelsOption>(12)
          .set<UserProjectOption>("test-user-project")
          .set<CustomHeadersOption>({{"x-test", "value"}})
          .set<GrpcChannelArgumentsOption>({{"test-arg", "value"}}));

  Options const actual = BuildMonitoringExporterOptions(client_opts);
  EXPECT_THAT(actual.get<UnifiedCredentialsOption>(), Eq(unified));
  EXPECT_THAT(actual.get<GrpcCredentialOption>(), Eq(channel));
  EXPECT_THAT(actual.get<CARootsFilePathOption>(), Eq("/test-only/ca.pem"));
  EXPECT_THAT(actual.get<ProxyOption>().hostname(), Eq("proxy.example.com"));
  EXPECT_THAT(actual.get<ProxyOption>().port(), Eq("3128"));
  EXPECT_THAT(actual.get<internal::UniverseDomainOption>(),
              Eq("test-ud.invalid"));

  EXPECT_FALSE(actual.has<EndpointOption>());
  EXPECT_FALSE(actual.has<AuthorityOption>());
  EXPECT_FALSE(actual.has<GrpcNumChannelsOption>());
  EXPECT_FALSE(actual.has<UserProjectOption>());
  EXPECT_FALSE(actual.has<CustomHeadersOption>());
  EXPECT_FALSE(actual.has<GrpcChannelArgumentsOption>());
  EXPECT_FALSE(actual.has<spanner::SpannerRetryPolicyOption>());
  EXPECT_FALSE(actual.has<spanner::SpannerBackoffPolicyOption>());
  EXPECT_FALSE(actual.has<spanner::experimental::EnableMetricsOption>());
  EXPECT_FALSE(actual.has<spanner::experimental::MetricsConfigurationOption>());

  // Default Spanner endpoint and authority (spanner.googleapis.com) are also
  // stripped so MakeMetricServiceConnection() resolves
  // monitoring.googleapis.com.
  Options const defaults_actual =
      BuildMonitoringExporterOptions(DefaultOptions());
  EXPECT_FALSE(defaults_actual.has<EndpointOption>());
  EXPECT_FALSE(defaults_actual.has<AuthorityOption>());
}

TEST_F(BuildMonitoringExporterOptionsTest, PreservesPrivateAndRestrictedVips) {
  Options const private_vip = BuildMonitoringExporterOptions(DefaultOptions(
      Options{}.set<EndpointOption>("private.googleapis.com:443")));
  EXPECT_THAT(private_vip.get<EndpointOption>(), Eq("private.googleapis.com"));
  EXPECT_FALSE(private_vip.has<AuthorityOption>());

  Options const restricted_vip = BuildMonitoringExporterOptions(DefaultOptions(
      Options{}.set<EndpointOption>("restricted.googleapis.com")));
  EXPECT_THAT(restricted_vip.get<EndpointOption>(),
              Eq("restricted.googleapis.com"));
  EXPECT_FALSE(restricted_vip.has<AuthorityOption>());

  Options const restricted_ud = BuildMonitoringExporterOptions(DefaultOptions(
      Options{}
          .set<internal::UniverseDomainOption>("test-ud.invalid")
          .set<EndpointOption>("restricted.test-ud.invalid:443")));
  EXPECT_THAT(restricted_ud.get<EndpointOption>(),
              Eq("restricted.test-ud.invalid"));
  EXPECT_THAT(restricted_ud.get<internal::UniverseDomainOption>(),
              Eq("test-ud.invalid"));
  EXPECT_FALSE(restricted_ud.has<AuthorityOption>());
}

TEST_F(BuildMonitoringExporterOptionsTest, AppliesMonitoringEndpointOverride) {
  // Explicit monitoring_endpoint overrides even a preserved private VIP without
  // setting AuthorityOption.
  Options const overridden = BuildMonitoringExporterOptions(DefaultOptions(
      Options{}
          .set<EndpointOption>("private.googleapis.com")
          .set<spanner::experimental::MetricsConfigurationOption>(
              spanner::experimental::MetricsConfiguration{}
                  .set_monitoring_endpoint("monitoring.example.com:443"))));
  EXPECT_THAT(overridden.get<EndpointOption>(),
              Eq("monitoring.example.com:443"));
  EXPECT_FALSE(overridden.has<AuthorityOption>());

  // Empty monitoring_endpoint leaves EndpointOption untouched.
  Options const empty_override = BuildMonitoringExporterOptions(DefaultOptions(
      Options{}.set<spanner::experimental::MetricsConfigurationOption>(
          spanner::experimental::MetricsConfiguration{}.set_monitoring_endpoint(
              ""))));
  EXPECT_FALSE(empty_override.has<EndpointOption>());
  EXPECT_FALSE(empty_override.has<AuthorityOption>());

  // SPANNER_MONITORING_HOST flows through DefaultOptions() without setting
  // AuthorityOption.
  ScopedEnvironment const env_host("SPANNER_MONITORING_HOST",
                                   "env-monitoring.example.com:443");
  Options const from_env = BuildMonitoringExporterOptions(DefaultOptions());
  EXPECT_THAT(from_env.get<EndpointOption>(),
              Eq("env-monitoring.example.com:443"));
  EXPECT_FALSE(from_env.has<AuthorityOption>());
}

TEST_F(BuildMonitoringExporterOptionsTest, TestingCollectorOverridesCreds) {
  ScopedEnvironment const collector("GOOGLE_CLOUD_CPP_TESTING_OTEL_COLLECTOR",
                                    "1");
  Options const client_opts =
      Options{}
          .set<UnifiedCredentialsOption>(MakeAccessTokenCredentials(
              "test-only-invalid",
              std::chrono::system_clock::now() + std::chrono::minutes(15)))
          .set<GrpcCredentialOption>(grpc::GoogleDefaultCredentials());

  Options const actual = BuildMonitoringExporterOptions(client_opts);
  ASSERT_TRUE(actual.has<UnifiedCredentialsOption>());
  EXPECT_FALSE(actual.has<GrpcCredentialOption>());
  TestCredentialsVisitor visitor;
  internal::CredentialsVisitor::dispatch(
      *actual.get<UnifiedCredentialsOption>(), visitor);
  EXPECT_THAT(visitor.name, Eq("InsecureCredentialsConfig"));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner_internal
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

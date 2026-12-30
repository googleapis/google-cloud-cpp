// Copyright 2022 Google LLC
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

#include "google/cloud/bigtable/internal/data_connection_impl.h"
#include "google/cloud/bigtable/data_connection.h"
#include "google/cloud/bigtable/internal/bigtable_metadata_decorator.h"
#include "google/cloud/bigtable/internal/crc32c.h"
#include "google/cloud/bigtable/internal/defaults.h"
#include "google/cloud/bigtable/internal/operation_context.h"
#include "google/cloud/bigtable/internal/operation_context_factory.h"
#include "google/cloud/bigtable/internal/query_plan.h"
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#include "google/cloud/bigtable/internal/metrics.h"
#include "google/cloud/bigtable/internal/table_schema_metrics.h"
#include "google/cloud/testing_util/fake_clock.h"
#if !defined(_WIN32) && !defined(__MACH__)
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#endif
#endif
#include "google/cloud/bigtable/bound_query.h"
#include "google/cloud/bigtable/client.h"
#include "google/cloud/bigtable/instance_resource.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/bigtable/prepared_query.h"
#include "google/cloud/bigtable/sql_statement.h"
#include "google/cloud/bigtable/testing/mock_bigtable_stub.h"
#include "google/cloud/bigtable/testing/mock_mutate_rows_limiter.h"
#include "google/cloud/bigtable/testing/mock_policies.h"
#include "google/cloud/bigtable/value.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/async_streaming_read_rpc_impl.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/internal/time_utils.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/fake_completion_queue_impl.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_backoff_policy.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "absl/strings/substitute.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <grpcpp/client_context.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

namespace v2 = ::google::bigtable::v2;
using ::google::cloud::bigtable::AppProfileIdOption;
using ::google::cloud::bigtable::DataBackoffPolicyOption;
using ::google::cloud::bigtable::DataLimitedErrorCountRetryPolicy;
using ::google::cloud::bigtable::DataRetryPolicyOption;
using ::google::cloud::bigtable::IdempotentMutationPolicyOption;
using ::google::cloud::bigtable::ReverseScanOption;
using ::google::cloud::bigtable::testing::MockAsyncReadRowsStream;
using ::google::cloud::bigtable::testing::MockBigtableStub;
using ::google::cloud::bigtable::testing::MockExecuteQueryStream;
using ::google::cloud::bigtable::testing::MockIdempotentMutationPolicy;
using ::google::cloud::bigtable::testing::MockMutateRowsLimiter;
using ::google::cloud::bigtable::testing::MockMutateRowsStream;
using ::google::cloud::bigtable::testing::MockReadRowsStream;
using ::google::cloud::bigtable::testing::MockSampleRowKeysStream;
using ::google::cloud::testing_util::FakeCompletionQueueImpl;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MockBackoffPolicy;
using ::google::cloud::testing_util::StatusIs;
using ::testing::An;
using ::testing::ByMove;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Matcher;
using ::testing::MockFunction;
using ::testing::Pair;
using ::testing::Property;
using ::testing::Return;
using ms = std::chrono::milliseconds;

auto constexpr kNumRetries = 2;
auto const* const kTableName =
    "projects/the-project/instances/the-instance/tables/the-table";
auto const* const kAppProfile = "the-profile";

Status TransientError() {
  return Status(StatusCode::kUnavailable, "try again");
}

Status PermanentError() {
  return Status(StatusCode::kPermissionDenied, "fail");
}

Status QueryPlanError() {
  return Status(StatusCode::kFailedPrecondition,
                "oops! PREPARED_QUERY_EXPIRED");
}

bigtable::SingleRowMutation IdempotentMutation(std::string const& row_key) {
  return bigtable::SingleRowMutation(
      row_key, {bigtable::SetCell("fam", "col", ms(0), "val")});
}

bigtable::SingleRowMutation NonIdempotentMutation(std::string const& row_key) {
  return bigtable::SingleRowMutation(row_key,
                                     {bigtable::SetCell("fam", "col", "val")});
}

Matcher<v2::MutateRowsRequest::Entry> Entry(std::string const& row_key) {
  return Property(&v2::MutateRowsRequest::Entry::row_key, row_key);
}

void CheckFailedMutations(
    std::vector<bigtable::FailedMutation> const& actual,
    std::vector<bigtable::FailedMutation> const& expected) {
  struct Unroll {
    explicit Unroll(std::vector<bigtable::FailedMutation> const& failed) {
      for (auto const& f : failed) {
        statuses.push_back(f.status().code());
        indices.push_back(f.original_index());
      }
    }
    std::vector<StatusCode> statuses;
    std::vector<int> indices;
  };

  auto a = Unroll(actual);
  auto e = Unroll(expected);
  EXPECT_THAT(a.statuses, ElementsAreArray(e.statuses));
  EXPECT_THAT(a.indices, ElementsAreArray(e.indices));
}

// Individual entry pairs are: {index, StatusCode}
v2::MutateRowsResponse MakeBulkApplyResponse(
    std::vector<std::pair<int, grpc::StatusCode>> const& entries) {
  v2::MutateRowsResponse resp;
  for (auto entry : entries) {
    auto& e = *resp.add_entries();
    e.set_index(entry.first);
    e.mutable_status()->set_code(entry.second);
  }
  return resp;
}

bigtable::RowSet TestRowSet() { return bigtable::RowSet("r1", "r2"); }

Matcher<v2::ReadRowsRequest const&> HasTestRowSet() {
  return Property(&v2::ReadRowsRequest::rows,
                  Property(&v2::RowSet::row_keys, ElementsAre("r1", "r2")));
}

bigtable::Filter TestFilter() { return bigtable::Filter::Latest(5); }

Matcher<v2::RowFilter const&> IsTestFilter() {
  return Property(&v2::RowFilter::cells_per_column_limit_filter, Eq(5));
}

Matcher<v2::Mutation const&> MatchMutation(bigtable::Mutation const& m) {
  // For simplicity, we only use SetCell mutations in these tests.
  auto const& s = m.op.set_cell();
  return Property(
      &v2::Mutation::set_cell,
      AllOf(Property(&v2::Mutation::SetCell::family_name, s.family_name()),
            Property(&v2::Mutation::SetCell::column_qualifier,
                     s.column_qualifier()),
            Property(&v2::Mutation::SetCell::timestamp_micros,
                     s.timestamp_micros()),
            Property(&v2::Mutation::SetCell::value, s.value())));
}

Matcher<bigtable::Cell const&> MatchCell(bigtable::Cell const& c) {
  return AllOf(
      Property(&bigtable::Cell::row_key, c.row_key()),
      Property(&bigtable::Cell::family_name, c.family_name()),
      Property(&bigtable::Cell::column_qualifier, c.column_qualifier()),
      Property(&bigtable::Cell::timestamp, c.timestamp()),
      Property(&bigtable::Cell::value, c.value()),
      Property(&bigtable::Cell::labels, ElementsAreArray(c.labels())));
}

v2::SampleRowKeysResponse MakeSampleRowsResponse(std::string row_key,
                                                 std::int64_t offset) {
  v2::SampleRowKeysResponse r;
  r.set_row_key(std::move(row_key));
  r.set_offset_bytes(offset);
  return r;
};

struct RowKeySampleVectors {
  explicit RowKeySampleVectors(std::vector<bigtable::RowKeySample> samples) {
    row_keys.reserve(samples.size());
    offset_bytes.reserve(samples.size());
    for (auto& sample : samples) {
      row_keys.emplace_back(std::move(sample.row_key));
      offset_bytes.emplace_back(std::move(sample.offset_bytes));
    }
  }

  std::vector<std::string> row_keys;
  std::vector<std::int64_t> offset_bytes;
};

DataLimitedErrorCountRetryPolicy TestRetryPolicy() {
  return DataLimitedErrorCountRetryPolicy(kNumRetries);
}

bigtable::experimental::ExecuteQueryPlanRefreshLimitedErrorCountRetryPolicy
TestQueryPlanRefreshRetryPolicy() {
  return bigtable::experimental::
      ExecuteQueryPlanRefreshLimitedErrorCountRetryPolicy(kNumRetries);
}

ExponentialBackoffPolicy TestBackoffPolicy() {
  return ExponentialBackoffPolicy(ms(0), ms(0), 2.0);
}

void MakeResponse(google::bigtable::v2::PartialResultSet& response,
                  std::vector<std::string> const& values,
                  std::optional<std::string> resume_token, bool reset) {
  google::bigtable::v2::ProtoRows proto_rows;
  for (auto const& v : values) {
    proto_rows.add_values()->set_string_value(v);
  }
  std::string binary_batch_data = proto_rows.SerializeAsString();
  auto correct_checksum =
      static_cast<uint32_t>(bigtable_internal::Crc32c(binary_batch_data));
  auto text = absl::Substitute(
      R"pb(
        proto_rows_batch: {
          batch_data: "$0",
        },
            $1 $2
        estimated_batch_size: 31,
        batch_checksum: $3
      )pb",
      binary_batch_data,
      resume_token ? absl::Substitute(R"(resume_token: "$0")", *resume_token)
                   : "",
      reset ? "reset: true," : "", correct_checksum);
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(text, &response));
}

// For tests that need to manually interact with the client/server metadata in a
// `grpc::ClientContext`.
Options CallOptionsWithoutClientContextSetup() {
  return bigtable::internal::DefaultDataOptions(
      Options{}
          .set<bigtable::AppProfileIdOption>(kAppProfile)
          .set<DataRetryPolicyOption>(TestRetryPolicy().clone())
          .set<
              bigtable::experimental::ExecuteQueryPlanRefreshRetryPolicyOption>(
              TestQueryPlanRefreshRetryPolicy().clone())
          .set<DataBackoffPolicyOption>(TestBackoffPolicy().clone()));
}

std::shared_ptr<DataConnectionImpl> TestConnection(
    std::shared_ptr<BigtableStub> stub,
    std::shared_ptr<MutateRowsLimiter> limiter =
        std::make_shared<NoopMutateRowsLimiter>()) {
  auto background = internal::MakeBackgroundThreadsFactory()();
  return std::make_shared<DataConnectionImpl>(
      std::move(background), std::move(stub),
      std::make_unique<SimpleOperationContextFactory>(), std::move(limiter),
      Options{});
}

std::shared_ptr<DataConnectionImpl> TestConnection(
    std::unique_ptr<BackgroundThreads> background,
    std::shared_ptr<BigtableStub> stub,
    std::unique_ptr<OperationContextFactory> operation_context_factory,
    std::shared_ptr<MutateRowsLimiter> limiter =
        std::make_shared<NoopMutateRowsLimiter>()) {
  return std::make_shared<DataConnectionImpl>(
      std::move(background), std::move(stub),
      std::move(operation_context_factory), std::move(limiter), Options{});
}

std::shared_ptr<DataConnectionImpl> TestConnection(
    std::shared_ptr<BigtableStub> stub,
    std::unique_ptr<OperationContextFactory> operation_context_factory,
    std::shared_ptr<MutateRowsLimiter> limiter =
        std::make_shared<NoopMutateRowsLimiter>()) {
  auto background = internal::MakeBackgroundThreadsFactory()();
  return std::make_shared<DataConnectionImpl>(
      std::move(background), std::move(stub),
      std::move(operation_context_factory), std::move(limiter), Options{});
}

TEST(TransformReadModifyWriteRowResponse, Basic) {
  v2::ReadModifyWriteRowResponse response;
  auto constexpr kText = R"pb(
    row {
      key: "row"
      families {
        name: "cf1"
        columns {
          qualifier: "cq1"
          cells { value: "100" }
          cells { value: "200" }
        }
      }
      families {
        name: "cf2"
        columns {
          qualifier: "cq2"
          cells { value: "with-timestamp" timestamp_micros: 10 }
        }
        columns {
          qualifier: "cq3"
          cells { value: "with-labels" labels: "l1" labels: "l2" }
        }
      }
    })pb";
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &response));

  auto row = TransformReadModifyWriteRowResponse(std::move(response));
  EXPECT_EQ("row", row.row_key());

  auto c1 = bigtable::Cell("row", "cf1", "cq1", 0, "100");
  auto c2 = bigtable::Cell("row", "cf1", "cq1", 0, "200");
  auto c3 = bigtable::Cell("row", "cf2", "cq2", 10, "with-timestamp");
  auto c4 = bigtable::Cell("row", "cf2", "cq3", 0, "with-labels", {"l1", "l2"});
  EXPECT_THAT(row.cells(), ElementsAre(MatchCell(c1), MatchCell(c2),
                                       MatchCell(c3), MatchCell(c4)));
}

class MockBackgroundThreads : public BackgroundThreads {
 public:
  MOCK_METHOD(CompletionQueue, cq, (), (const, override));
};

#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

class MockMetric : public TableSchemaMetric {
 public:
  MOCK_METHOD(void, PreCall,
              (opentelemetry::context::Context const&, PreCallParams const&),
              (override));
  MOCK_METHOD(void, PostCall,
              (opentelemetry::context::Context const&,
               grpc::ClientContext const&, PostCallParams const&),
              (override));
  MOCK_METHOD(void, OnDone,
              (opentelemetry::context::Context const&, OnDoneParams const&),
              (override));
  MOCK_METHOD(void, ElementRequest,
              (opentelemetry::context::Context const&,
               ElementRequestParams const&),
              (override));
  MOCK_METHOD(void, ElementDelivery,
              (opentelemetry::context::Context const&,
               ElementDeliveryParams const&),
              (override));
  MOCK_METHOD(std::unique_ptr<TableSchemaMetric>, clone,
              (TableResourceLabels const& resource_labels,
               TableDataLabels const& data_labels),
              (const, override));
};

// This class is a vehicle to get a MockMetric into the OperationContext object.
class CloningMetric : public TableSchemaMetric {
 public:
  explicit CloningMetric(std::unique_ptr<MockMetric> metric) {
    metrics_.push_back(std::move(metric));
  }
  explicit CloningMetric(std::vector<std::unique_ptr<MockMetric>> metrics)
      : metrics_(std::move(metrics)) {
    std::reverse(metrics_.begin(), metrics_.end());
  }

  std::unique_ptr<TableSchemaMetric> clone(
      TableResourceLabels const&, TableDataLabels const&) const override {
    auto m = std::move(metrics_.back());
    metrics_.pop_back();
    return m;
  }

 private:
  mutable std::vector<std::unique_ptr<MockMetric>> metrics_;
};

class FakeOperationContextFactory : public OperationContextFactory {
 public:
  FakeOperationContextFactory(TableResourceLabels r, TableDataLabels d,
                              std::shared_ptr<Metric> metric,
                              std::shared_ptr<OperationContext::Clock> clock)
      : resource_labels_(std::move(r)),
        data_labels_(std::move(d)),
        clock_(std::move(clock)) {
    metrics_.push_back(std::move(metric));
  }

  std::shared_ptr<OperationContext> ReadRow(
      std::string const& name, std::string const& app_profile) override {
    return Helper(name, app_profile);
  }
  std::shared_ptr<OperationContext> ReadRows(
      std::string const& name, std::string const& app_profile) override {
    return Helper(name, app_profile);
  }
  std::shared_ptr<OperationContext> MutateRow(
      std::string const& name, std::string const& app_profile) override {
    return Helper(name, app_profile);
  }
  std::shared_ptr<OperationContext> MutateRows(
      std::string const& name, std::string const& app_profile) override {
    return Helper(name, app_profile);
  }
  std::shared_ptr<OperationContext> CheckAndMutateRow(
      std::string const& name, std::string const& app_profile) override {
    return Helper(name, app_profile);
  }
  std::shared_ptr<OperationContext> SampleRowKeys(
      std::string const& name, std::string const& app_profile) override {
    return Helper(name, app_profile);
  }
  std::shared_ptr<OperationContext> ReadModifyWriteRow(
      std::string const& name, std::string const& app_profile) override {
    return Helper(name, app_profile);
  }

  std::shared_ptr<OperationContext> PrepareQuery(
      std::string const&, std::string const& app_profile) override {
    return Helper("", app_profile);
  }

  std::shared_ptr<OperationContext> ExecuteQuery(
      std::string const&, std::string const& app_profile) override {
    return Helper("", app_profile);
  }

 private:
  std::shared_ptr<OperationContext> Helper(std::string const& name,
                                           std::string const& app_profile) {
    resource_labels_.table = name;
    data_labels_.app_profile = app_profile;
    return std::make_shared<OperationContext>(
        CloneMetrics(resource_labels_, data_labels_, metrics_), clock_);
  }

  TableResourceLabels resource_labels_;
  TableDataLabels data_labels_;
  std::vector<std::shared_ptr<Metric const>> metrics_;
  std::shared_ptr<OperationContext::Clock> clock_;
};

#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

class MockOperationContextFactory : public OperationContextFactory {
 public:
  MOCK_METHOD(std::shared_ptr<OperationContext>, ReadRow,
              (std::string const&, std::string const&), (override));
  MOCK_METHOD(std::shared_ptr<OperationContext>, ReadRows,
              (std::string const&, std::string const&), (override));
  MOCK_METHOD(std::shared_ptr<OperationContext>, MutateRow,
              (std::string const&, std::string const&), (override));
  MOCK_METHOD(std::shared_ptr<OperationContext>, MutateRows,
              (std::string const&, std::string const&), (override));
  MOCK_METHOD(std::shared_ptr<OperationContext>, CheckAndMutateRow,
              (std::string const&, std::string const&), (override));
  MOCK_METHOD(std::shared_ptr<OperationContext>, SampleRowKeys,
              (std::string const&, std::string const&), (override));
  MOCK_METHOD(std::shared_ptr<OperationContext>, ReadModifyWriteRow,
              (std::string const&, std::string const&), (override));
  MOCK_METHOD(std::shared_ptr<OperationContext>, PrepareQuery,
              (std::string const&, std::string const&), (override));
  MOCK_METHOD(std::shared_ptr<OperationContext>, ExecuteQuery,
              (std::string const&, std::string const&), (override));
};

class DataConnectionTest : public ::testing::Test {
 protected:
  Options CallOptions() {
    auto options = CallOptionsWithoutClientContextSetup();
    // All code paths try to access the server metadata returned in the
    // `grpc::ClientContext`. As a hack to get around some asserts in gRPC,
    // make sure that these `grpc::ClientContext`s have server metadata.
    auto setup = [this](grpc::ClientContext& context) {
      metadata_fixture_.SetServerMetadata(context, {});
    };
    return options.set<internal::GrpcSetupOption>(setup);
  }

  testing_util::ValidateMetadataFixture metadata_fixture_;
};

TEST_F(DataConnectionTest, ApplySuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::MutateRowRequest const& request,
                   bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return v2::MutateRowResponse{};
      });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto status = conn->Apply(kTableName, IdempotentMutation("row"));
  ASSERT_STATUS_OK(status);
}

TEST_F(DataConnectionTest, ApplyPermanentFailure) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::MutateRowRequest const& request,
                   bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return PermanentError();
      });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto status = conn->Apply(kTableName, IdempotentMutation("row"));
  EXPECT_THAT(status, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, ApplyRetryThenSuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(2);
  EXPECT_CALL(*mock_metric, PostCall).Times(2);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::MutateRowRequest const& request,
                   bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return TransientError();
      })
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::MutateRowRequest const& request,
                   bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return v2::MutateRowResponse{};
      });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto status = conn->Apply(kTableName, IdempotentMutation("row"));
  ASSERT_STATUS_OK(status);
}

TEST_F(DataConnectionTest, ApplyRetryExhausted) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, PostCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRow)
      .Times(kNumRetries + 1)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         v2::MutateRowRequest const& request,
                         bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return TransientError();
      });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(kNumRetries);
    return clone;
  });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<DataBackoffPolicyOption>(std::move(mock_b)));
  auto status = conn->Apply(kTableName, IdempotentMutation("row"));
  EXPECT_THAT(status, StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, ApplyRetryIdempotency) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::MutateRowRequest const& request,
                   bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return TransientError();
      });

  auto mock_i = std::make_unique<MockIdempotentMutationPolicy>();
  EXPECT_CALL(*mock_i, clone).WillOnce([]() {
    auto clone = std::make_unique<MockIdempotentMutationPolicy>();
    EXPECT_CALL(*clone, is_idempotent(An<v2::Mutation const&>()))
        .WillOnce(Return(false));
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<IdempotentMutationPolicyOption>(std::move(mock_i)));
  auto status = conn->Apply(kTableName, NonIdempotentMutation("row"));
  EXPECT_THAT(status, StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, ApplyBigtableCookie) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(2);
  EXPECT_CALL(*mock_metric, PostCall).Times(2);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::MutateRowRequest const&,
                       bigtable_internal::OperationContext&) {
        // Return a bigtable cookie in the first request.
        metadata_fixture_.SetServerMetadata(
            context, {{}, {{"x-goog-cbt-cookie-routing", "routing"}}});
        return TransientError();
      })
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::MutateRowRequest const&,
                       bigtable_internal::OperationContext&) {
        // Verify that the next request includes the bigtable cookie from
        // above.
        auto headers = metadata_fixture_.GetMetadata(context);
        EXPECT_THAT(headers,
                    Contains(Pair("x-goog-cbt-cookie-routing", "routing")));
        return PermanentError();
      });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(1);
    return clone;
  });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptionsWithoutClientContextSetup().set<DataBackoffPolicyOption>(
          std::move(mock_b)));
  auto status = conn->Apply(kTableName, IdempotentMutation("row"));
  EXPECT_THAT(status, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, AsyncApplySuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncMutateRow)
      .WillOnce(
          [](google::cloud::CompletionQueue&, auto, auto,
             v2::MutateRowRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future(make_status_or(v2::MutateRowResponse{}));
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto status = conn->AsyncApply(kTableName, IdempotentMutation("row"));
  ASSERT_STATUS_OK(status.get());
}

TEST_F(DataConnectionTest, AsyncApplyPermanentFailure) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncMutateRow)
      .WillOnce(
          [](google::cloud::CompletionQueue&, auto, auto,
             v2::MutateRowRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future<StatusOr<v2::MutateRowResponse>>(
                PermanentError());
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  auto status = conn->AsyncApply(kTableName, IdempotentMutation("row"));
  EXPECT_THAT(status.get(), StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, AsyncApplyRetryExhausted) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, PostCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncMutateRow)
      .Times(kNumRetries + 1)
      .WillRepeatedly(
          [](google::cloud::CompletionQueue&, auto, auto,
             v2::MutateRowRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future<StatusOr<v2::MutateRowResponse>>(
                TransientError());
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(kNumRetries);
    return clone;
  });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<DataBackoffPolicyOption>(std::move(mock_b)));
  auto status = conn->AsyncApply(kTableName, IdempotentMutation("row"));
  EXPECT_THAT(status.get(), StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, AsyncApplyRetryIdempotency) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncMutateRow)
      .WillOnce(
          [](google::cloud::CompletionQueue&, auto, auto,
             v2::MutateRowRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future<StatusOr<v2::MutateRowResponse>>(
                TransientError());
          });

  auto mock_i = std::make_unique<MockIdempotentMutationPolicy>();
  EXPECT_CALL(*mock_i, clone).WillOnce([]() {
    auto clone = std::make_unique<MockIdempotentMutationPolicy>();
    EXPECT_CALL(*clone, is_idempotent(An<v2::Mutation const&>()))
        .WillOnce(Return(false));
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<IdempotentMutationPolicyOption>(std::move(mock_i)));
  auto status = conn->AsyncApply(kTableName, NonIdempotentMutation("row"));
  EXPECT_THAT(status.get(), StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, AsyncApplyBigtableCookie) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncMutateRow)
      .WillOnce(
          [this](CompletionQueue&,
                 std::shared_ptr<grpc::ClientContext> const& context, auto,
                 v2::MutateRowRequest const&,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            // Return a bigtable cookie in the first request.
            metadata_fixture_.SetServerMetadata(
                *context, {{}, {{"x-goog-cbt-cookie-routing", "routing"}}});
            return make_ready_future<StatusOr<v2::MutateRowResponse>>(
                TransientError());
          })
      .WillOnce(
          [this](CompletionQueue&,
                 std::shared_ptr<grpc::ClientContext> const& context, auto,
                 v2::MutateRowRequest const&,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            // Verify that the next request includes the bigtable cookie from
            // above.
            auto headers = metadata_fixture_.GetMetadata(*context);
            EXPECT_THAT(headers,
                        Contains(Pair("x-goog-cbt-cookie-routing", "routing")));
            return make_ready_future<StatusOr<v2::MutateRowResponse>>(
                PermanentError());
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(1);
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptionsWithoutClientContextSetup().set<DataBackoffPolicyOption>(
          std::move(mock_b)));
  auto status = conn->AsyncApply(kTableName, IdempotentMutation("row"));
  EXPECT_THAT(status.get(), StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, BulkApplyEmpty) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone).Times(0);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  auto conn = TestConnection(std::move(mock), std::move(factory));
  auto actual = conn->BulkApply(kTableName, bigtable::BulkMutation());
  CheckFailedMutations(actual, {});
}

TEST_F(DataConnectionTest, BulkApplySuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  bigtable::BulkMutation mut(IdempotentMutation("r0"),
                             IdempotentMutation("r1"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_THAT(request.entries(),
                        ElementsAre(Entry("r0"), Entry("r1")));
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::MutateRowsResponse* r) {
                  *r = MakeBulkApplyResponse(
                      {{0, grpc::StatusCode::OK}, {1, grpc::StatusCode::OK}});
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, {});
}

TEST_F(DataConnectionTest, BulkApplyRetryMutationPolicy) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(2);
  EXPECT_CALL(*mock_metric, PostCall).Times(2);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  std::vector<bigtable::FailedMutation> expected = {{PermanentError(), 2},
                                                    {TransientError(), 3}};
  bigtable::BulkMutation mut(
      IdempotentMutation("success"),
      IdempotentMutation("retries-transient-error"),
      IdempotentMutation("fails-with-permanent-error"),
      NonIdempotentMutation("fails-with-transient-error"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::MutateRowsResponse* r) {
                  *r = MakeBulkApplyResponse(
                      {{0, grpc::StatusCode::OK},
                       {1, grpc::StatusCode::UNAVAILABLE},
                       {2, grpc::StatusCode::PERMISSION_DENIED},
                       {3, grpc::StatusCode::UNAVAILABLE}});
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          })
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_THAT(request.entries(),
                        ElementsAre(Entry("retries-transient-error")));
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::MutateRowsResponse* r) {
                  *r = MakeBulkApplyResponse({{0, grpc::StatusCode::OK}});
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, expected);
}

TEST_F(DataConnectionTest, BulkApplyIncompleteStreamRetried) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(2);
  EXPECT_CALL(*mock_metric, PostCall).Times(2);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  bigtable::BulkMutation mut(IdempotentMutation("returned"),
                             IdempotentMutation("forgotten"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::MutateRowsResponse* r) {
                  *r = MakeBulkApplyResponse({{0, grpc::StatusCode::OK}});
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          })
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_THAT(request.entries(), ElementsAre(Entry("forgotten")));
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::MutateRowsResponse* r) {
                  *r = MakeBulkApplyResponse({{0, grpc::StatusCode::OK}});
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, {});
}

TEST_F(DataConnectionTest, BulkApplyStreamRetryExhausted) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, PostCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif
  std::vector<bigtable::FailedMutation> expected = {{TransientError(), 0}};
  bigtable::BulkMutation mut(IdempotentMutation("row"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .Times(kNumRetries + 1)
      .WillRepeatedly(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(TransientError()));
            return stream;
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(kNumRetries);
    return clone;
  });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<DataBackoffPolicyOption>(std::move(mock_b)));
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, expected);
}

TEST_F(DataConnectionTest, BulkApplyStreamPermanentError) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  std::vector<bigtable::FailedMutation> expected = {{PermanentError(), 0}};
  bigtable::BulkMutation mut(IdempotentMutation("row"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, expected);
}

TEST_F(DataConnectionTest, BulkApplyNoSleepIfNoPendingMutations) {
  bigtable::BulkMutation mut(IdempotentMutation("succeeds"),
                             IdempotentMutation("fails-immediately"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::MutateRowsResponse* r) {
                  *r = MakeBulkApplyResponse(
                      {{0, grpc::StatusCode::OK},
                       {1, grpc::StatusCode::PERMISSION_DENIED}});
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).Times(0);

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<DataBackoffPolicyOption>(std::move(mock_b)));
  (void)conn->BulkApply(kTableName, std::move(mut));
}

TEST_F(DataConnectionTest, BulkApplyRetriesOkStreamWithFailedMutations) {
  std::vector<bigtable::FailedMutation> expected = {
      {Status(StatusCode::kUnavailable, "try again"), 0}};
  bigtable::BulkMutation mut(IdempotentMutation("r1"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .Times(kNumRetries + 1)
      .WillRepeatedly(
          [](auto, auto const&,
             google::bigtable::v2::MutateRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockMutateRowsStream>();
            // Our retry and backoff policies should take effect.
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::MutateRowsResponse* r) {
                  *r = MakeBulkApplyResponse(
                      {{0, grpc::StatusCode::UNAVAILABLE}});
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(kNumRetries);
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<DataBackoffPolicyOption>(std::move(mock_b)));
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, expected);
}

TEST_F(DataConnectionTest, BulkApplyRetryInfoHeeded) {
  bigtable::BulkMutation mut(IdempotentMutation("row"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .WillOnce(
          [](auto, auto const&, v2::MutateRowsRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto status = PermanentError();
            internal::SetRetryInfo(status, internal::RetryInfo{ms(0)});
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(status));
            return stream;
          })
      .WillOnce(
          [](auto, auto const&, v2::MutateRowsRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::MutateRowsResponse* r) {
                  *r = MakeBulkApplyResponse({{0, grpc::StatusCode::OK}});
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<EnableServerRetriesOption>(true));
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, {});
}

TEST_F(DataConnectionTest, BulkApplyRetryInfoIgnored) {
  std::vector<bigtable::FailedMutation> expected = {{PermanentError(), 0}};
  bigtable::BulkMutation mut(IdempotentMutation("row"));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRows)
      .WillOnce(
          [](auto, auto const&, v2::MutateRowsRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto status = PermanentError();
            internal::SetRetryInfo(status, internal::RetryInfo{ms(0)});
            auto stream = std::make_unique<MockMutateRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(status));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<EnableServerRetriesOption>(false));
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, expected);
}

TEST_F(DataConnectionTest, BulkApplyThrottling) {
  std::vector<bigtable::FailedMutation> expected = {{PermanentError(), 0}};
  bigtable::BulkMutation mut(IdempotentMutation("row"));

  auto mock_limiter = std::make_shared<MockMutateRowsLimiter>();
  auto mock_stub = std::make_shared<MockBigtableStub>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock_limiter, Acquire);
    EXPECT_CALL(*mock_stub, MutateRows).WillOnce([] {
      auto stream = std::make_unique<MockMutateRowsStream>();
      EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
      return stream;
    });
  }

  auto conn = TestConnection(std::move(mock_stub), std::move(mock_limiter));
  internal::OptionsSpan span(CallOptions());
  auto actual = conn->BulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual, expected);
}

// The `AsyncBulkApplier` is tested extensively in `async_bulk_apply_test.cc`.
// In this test, we just verify that the configuration is passed along.
TEST_F(DataConnectionTest, AsyncBulkApply) {
  std::vector<bigtable::FailedMutation> expected = {{PermanentError(), 0}};
  bigtable::BulkMutation mut(IdempotentMutation("row"));

  auto mock_limiter = std::make_shared<MockMutateRowsLimiter>();
  auto mock_stub = std::make_shared<MockBigtableStub>();
  {
    ::testing::InSequence seq;
    EXPECT_CALL(*mock_limiter, AsyncAcquire)
        .WillOnce(Return(ByMove(make_ready_future())));
    EXPECT_CALL(*mock_stub, AsyncMutateRows)
        .WillOnce(
            [](CompletionQueue const&, auto, auto,
               v2::MutateRowsRequest const& request,
               std::shared_ptr<bigtable_internal::OperationContext> const&) {
              EXPECT_EQ(kAppProfile, request.app_profile_id());
              EXPECT_EQ(kTableName, request.table_name());
              using ErrorStream =
                  internal::AsyncStreamingReadRpcError<v2::MutateRowsResponse>;
              return std::make_unique<ErrorStream>(PermanentError());
            });
  }

  auto conn = TestConnection(std::move(mock_stub), std::move(mock_limiter));
  internal::OptionsSpan span(CallOptions());
  auto actual = conn->AsyncBulkApply(kTableName, std::move(mut));
  CheckFailedMutations(actual.get(), expected);
}

// The DefaultRowReader is tested extensively in `default_row_reader_test.cc`.
// In this test, we just verify that the configuration is passed along.
TEST_F(DataConnectionTest, ReadRows) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(42, request.rows_limit());
            EXPECT_THAT(request, HasTestRowSet());
            EXPECT_THAT(request.filter(), IsTestFilter());
            EXPECT_FALSE(request.reversed());

            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  auto reader = conn->ReadRows(kTableName, TestRowSet(), 42, TestFilter());
  EXPECT_EQ(reader.begin(), reader.end());
}

TEST_F(DataConnectionTest, ReadRowsReverseScan) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_TRUE(request.reversed());

            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions().set<ReverseScanOption>(true));
  auto reader = conn->ReadRows(kTableName, TestRowSet(), 42, TestFilter());
  EXPECT_EQ(reader.begin(), reader.end());
}

// The DefaultRowReader is tested extensively in `default_row_reader_test.cc`.
// In this test, we just verify that the configuration is passed along.
TEST_F(DataConnectionTest, ReadRowsFull) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(42, request.rows_limit());
            EXPECT_THAT(request, HasTestRowSet());
            EXPECT_THAT(request.filter(), IsTestFilter());
            EXPECT_TRUE(request.reversed());

            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  auto reader = conn->ReadRowsFull(bigtable::ReadRowsParams{
      kTableName, kAppProfile, TestRowSet(), 42, TestFilter(), true});
  EXPECT_EQ(reader.begin(), reader.end());
}

TEST_F(DataConnectionTest, ReadRowsRetryInfoHeeded) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](auto, auto const&, google::bigtable::v2::ReadRowsRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto status = PermanentError();
            internal::SetRetryInfo(status, internal::RetryInfo{ms(0)});
            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(status));
            return stream;
          })
      .WillOnce(
          [](auto, auto const&, google::bigtable::v2::ReadRowsRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<EnableServerRetriesOption>(true));
  auto reader = conn->ReadRowsFull(bigtable::ReadRowsParams{
      kTableName, kAppProfile, TestRowSet(), 42, TestFilter(), true});
  EXPECT_EQ(reader.begin(), reader.end());
}

TEST_F(DataConnectionTest, ReadRowsRetryInfoIgnored) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](auto, auto const&, google::bigtable::v2::ReadRowsRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto status = PermanentError();
            internal::SetRetryInfo(status, internal::RetryInfo{ms(0)});
            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(status));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<EnableServerRetriesOption>(false));
  auto reader = conn->ReadRowsFull(bigtable::ReadRowsParams{
      kTableName, kAppProfile, TestRowSet(), 42, TestFilter(), true});
  std::vector<StatusOr<bigtable::Row>> rows;
  for (auto const& row : reader) rows.push_back(row);
  EXPECT_THAT(rows, ElementsAre(StatusIs(PermanentError().code())));
}

TEST_F(DataConnectionTest, ReadRowsNegativeRowsLimit) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows).Times(0);

  std::shared_ptr<DataConnectionImpl> conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  bigtable::RowReader reader =
      conn->ReadRows(kTableName, TestRowSet(), -1, TestFilter());
  std::vector<StatusOr<bigtable::Row>> rows;
  for (StatusOr<bigtable::Row> const& row : reader) rows.push_back(row);
  EXPECT_THAT(
      rows, ElementsAre(StatusIs(StatusCode::kInvalidArgument,
                                 HasSubstr("rows_limit cannot be negative"))));
}

TEST_F(DataConnectionTest, ReadRowEmpty) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));
            EXPECT_THAT(request.filter(), IsTestFilter());

            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto resp = conn->ReadRow(kTableName, "row", TestFilter());
  ASSERT_STATUS_OK(resp);
  EXPECT_FALSE(resp->first);
}

TEST_F(DataConnectionTest, ReadRowSuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(1);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(1);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));
            EXPECT_THAT(request.filter(), IsTestFilter());

            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::ReadRowsResponse* r) {
                  v2::ReadRowsResponse resp;
                  auto& chunk = *resp.add_chunks();
                  *chunk.mutable_row_key() = "row";
                  chunk.mutable_family_name()->set_value("cf");
                  chunk.mutable_qualifier()->set_value("cq");
                  chunk.set_commit_row(true);
                  *r = resp;
                  return std::nullopt;
                })
                .WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto resp = conn->ReadRow(kTableName, "row", TestFilter());
  ASSERT_STATUS_OK(resp);
  EXPECT_TRUE(resp->first);
  EXPECT_EQ("row", resp->second.row_key());
}

TEST_F(DataConnectionTest, ReadRowParserFailureAfterRow) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](std::shared_ptr<grpc::ClientContext> const&, Options const&,
             v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));

            auto stream = std::make_unique<MockReadRowsStream>();
            ::testing::InSequence s;
            EXPECT_CALL(*stream, Read).WillOnce([](v2::ReadRowsResponse* r) {
              v2::ReadRowsResponse resp;
              v2::ReadRowsResponse::CellChunk& c1 = *resp.add_chunks();
              c1.set_row_key("row");
              c1.mutable_family_name()->set_value("cf");
              c1.mutable_qualifier()->set_value("cq");
              c1.set_commit_row(true);
              v2::ReadRowsResponse::CellChunk& bad = *resp.add_chunks();
              bad.set_row_key("a");
              bad.mutable_family_name()->set_value("cf");
              bad.mutable_qualifier()->set_value("cq");
              bad.set_commit_row(true);
              *r = std::move(resp);
              return std::nullopt;
            });
            EXPECT_CALL(*stream, Cancel);
            EXPECT_CALL(*stream, Read).WillOnce(Return(Status()));
            return stream;
          });

  std::shared_ptr<DataConnectionImpl> conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  StatusOr<std::pair<bool, bigtable::Row>> resp =
      conn->ReadRow(kTableName, "row", TestFilter());
  EXPECT_THAT(resp,
              StatusIs(StatusCode::kInternal, Not(HasSubstr("more than one"))));
}

TEST_F(DataConnectionTest, ReadRowFailure) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadRows)
      .WillOnce(
          [](auto, auto const&,
             google::bigtable::v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));
            EXPECT_THAT(request.filter(), IsTestFilter());

            auto stream = std::make_unique<MockReadRowsStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto resp = conn->ReadRow(kTableName, "row", TestFilter());
  EXPECT_THAT(resp, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, CheckAndMutateRowSuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric1 = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric1, PreCall).Times(1);
  EXPECT_CALL(*mock_metric1, PostCall).Times(1);
  EXPECT_CALL(*mock_metric1, OnDone).Times(1);
  EXPECT_CALL(*mock_metric1, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric1, ElementDelivery).Times(0);
  auto mock_metric2 = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric2, PreCall).Times(1);
  EXPECT_CALL(*mock_metric2, PostCall).Times(1);
  EXPECT_CALL(*mock_metric2, OnDone).Times(1);
  EXPECT_CALL(*mock_metric2, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric2, ElementDelivery).Times(0);
  std::vector<std::unique_ptr<MockMetric>> v;
  v.push_back(std::move(mock_metric1));
  v.push_back(std::move(mock_metric2));
  auto fake_metric = std::make_shared<CloningMetric>(std::move(v));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif
  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, CheckAndMutateRow)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::CheckAndMutateRowRequest const& request,
                    bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        EXPECT_THAT(request.predicate_filter(), IsTestFilter());
        EXPECT_THAT(request.true_mutations(),
                    ElementsAre(MatchMutation(t1), MatchMutation(t2)));
        EXPECT_THAT(request.false_mutations(),
                    ElementsAre(MatchMutation(f1), MatchMutation(f2)));

        v2::CheckAndMutateRowResponse resp;
        resp.set_predicate_matched(true);
        return resp;
      })
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::CheckAndMutateRowRequest const& request,
                    bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        EXPECT_THAT(request.predicate_filter(), IsTestFilter());
        EXPECT_THAT(request.true_mutations(),
                    ElementsAre(MatchMutation(t1), MatchMutation(t2)));
        EXPECT_THAT(request.false_mutations(),
                    ElementsAre(MatchMutation(f1), MatchMutation(f2)));

        v2::CheckAndMutateRowResponse resp;
        resp.set_predicate_matched(false);
        return resp;
      });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto predicate = conn->CheckAndMutateRow(kTableName, "row", TestFilter(),
                                           {t1, t2}, {f1, f2});
  ASSERT_STATUS_OK(predicate);
  EXPECT_EQ(*predicate, bigtable::MutationBranch::kPredicateMatched);

  predicate = conn->CheckAndMutateRow(kTableName, "row", TestFilter(), {t1, t2},
                                      {f1, f2});
  ASSERT_STATUS_OK(predicate);
  EXPECT_EQ(*predicate, bigtable::MutationBranch::kPredicateNotMatched);
}

TEST_F(DataConnectionTest, CheckAndMutateRowIdempotency) {
  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, CheckAndMutateRow)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::CheckAndMutateRowRequest const& request,
                    bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        EXPECT_THAT(request.predicate_filter(), IsTestFilter());
        EXPECT_THAT(request.true_mutations(),
                    ElementsAre(MatchMutation(t1), MatchMutation(t2)));
        EXPECT_THAT(request.false_mutations(),
                    ElementsAre(MatchMutation(f1), MatchMutation(f2)));
        return TransientError();
      });

  auto mock_i = std::make_unique<MockIdempotentMutationPolicy>();
  EXPECT_CALL(*mock_i, clone).WillOnce([]() {
    auto clone = std::make_unique<MockIdempotentMutationPolicy>();
    EXPECT_CALL(*clone,
                is_idempotent(An<v2::CheckAndMutateRowRequest const&>()))
        .WillOnce(Return(false));
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<IdempotentMutationPolicyOption>(std::move(mock_i)));
  auto status = conn->CheckAndMutateRow(kTableName, "row", TestFilter(),
                                        {t1, t2}, {f1, f2});
  EXPECT_THAT(status, StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, CheckAndMutateRowPermanentError) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, CheckAndMutateRow)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::CheckAndMutateRowRequest const& request,
                    bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        EXPECT_THAT(request.predicate_filter(), IsTestFilter());
        EXPECT_THAT(request.true_mutations(),
                    ElementsAre(MatchMutation(t1), MatchMutation(t2)));
        EXPECT_THAT(request.false_mutations(),
                    ElementsAre(MatchMutation(f1), MatchMutation(f2)));
        return PermanentError();
      });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto status = conn->CheckAndMutateRow(kTableName, "row", TestFilter(),
                                        {t1, t2}, {f1, f2});
  EXPECT_THAT(status, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, CheckAndMutateRowRetryExhausted) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, PostCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, CheckAndMutateRow)
      .Times(kNumRetries + 1)
      .WillRepeatedly([&](grpc::ClientContext&, Options const&,
                          v2::CheckAndMutateRowRequest const& request,
                          bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        EXPECT_THAT(request.predicate_filter(), IsTestFilter());
        EXPECT_THAT(request.true_mutations(),
                    ElementsAre(MatchMutation(t1), MatchMutation(t2)));
        EXPECT_THAT(request.false_mutations(),
                    ElementsAre(MatchMutation(f1), MatchMutation(f2)));
        return TransientError();
      });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(kNumRetries);
    return clone;
  });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions()
          .set<DataBackoffPolicyOption>(std::move(mock_b))
          .set<IdempotentMutationPolicyOption>(
              bigtable::AlwaysRetryMutationPolicy().clone()));
  auto status = conn->CheckAndMutateRow(kTableName, "row", TestFilter(),
                                        {t1, t2}, {f1, f2});
  EXPECT_THAT(status, StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, CheckAndMutateRowBigtableCookie) {
  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, CheckAndMutateRow)
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::CheckAndMutateRowRequest const&,
                       bigtable_internal::OperationContext&) {
        // Return a bigtable cookie in the first request.
        metadata_fixture_.SetServerMetadata(
            context, {{}, {{"x-goog-cbt-cookie-routing", "routing"}}});
        return TransientError();
      })
      .WillOnce([this](grpc::ClientContext& context, Options const&,
                       v2::CheckAndMutateRowRequest const&,
                       bigtable_internal::OperationContext&) {
        // Verify that the next request includes the bigtable cookie from above.
        auto headers = metadata_fixture_.GetMetadata(context);
        EXPECT_THAT(headers,
                    Contains(Pair("x-goog-cbt-cookie-routing", "routing")));
        return PermanentError();
      });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(1);
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptionsWithoutClientContextSetup()
          .set<DataBackoffPolicyOption>(std::move(mock_b))
          .set<IdempotentMutationPolicyOption>(
              bigtable::AlwaysRetryMutationPolicy().clone()));
  auto status = conn->CheckAndMutateRow(kTableName, "row", TestFilter(),
                                        {t1, t2}, {f1, f2});
  EXPECT_THAT(status, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, AsyncCheckAndMutateRowSuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric1 = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric1, PreCall).Times(1);
  EXPECT_CALL(*mock_metric1, PostCall).Times(1);
  EXPECT_CALL(*mock_metric1, OnDone).Times(1);
  EXPECT_CALL(*mock_metric1, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric1, ElementDelivery).Times(0);
  auto mock_metric2 = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric2, PreCall).Times(1);
  EXPECT_CALL(*mock_metric2, PostCall).Times(1);
  EXPECT_CALL(*mock_metric2, OnDone).Times(1);
  EXPECT_CALL(*mock_metric2, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric2, ElementDelivery).Times(0);
  std::vector<std::unique_ptr<MockMetric>> v;
  v.push_back(std::move(mock_metric1));
  v.push_back(std::move(mock_metric2));
  auto fake_metric = std::make_shared<CloningMetric>(std::move(v));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncCheckAndMutateRow)
      .WillOnce(
          [&](google::cloud::CompletionQueue&, auto, auto,
              v2::CheckAndMutateRowRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            EXPECT_THAT(request.predicate_filter(), IsTestFilter());
            EXPECT_THAT(request.true_mutations(),
                        ElementsAre(MatchMutation(t1), MatchMutation(t2)));
            EXPECT_THAT(request.false_mutations(),
                        ElementsAre(MatchMutation(f1), MatchMutation(f2)));

            v2::CheckAndMutateRowResponse resp;
            resp.set_predicate_matched(true);
            return make_ready_future(make_status_or(resp));
          })
      .WillOnce(
          [&](google::cloud::CompletionQueue&, auto, auto,
              v2::CheckAndMutateRowRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            EXPECT_THAT(request.predicate_filter(), IsTestFilter());
            EXPECT_THAT(request.true_mutations(),
                        ElementsAre(MatchMutation(t1), MatchMutation(t2)));
            EXPECT_THAT(request.false_mutations(),
                        ElementsAre(MatchMutation(f1), MatchMutation(f2)));

            v2::CheckAndMutateRowResponse resp;
            resp.set_predicate_matched(false);
            return make_ready_future(make_status_or(resp));
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto predicate = conn->AsyncCheckAndMutateRow(kTableName, "row", TestFilter(),
                                                {t1, t2}, {f1, f2})
                       .get();
  ASSERT_STATUS_OK(predicate);
  EXPECT_EQ(*predicate, bigtable::MutationBranch::kPredicateMatched);

  predicate = conn->AsyncCheckAndMutateRow(kTableName, "row", TestFilter(),
                                           {t1, t2}, {f1, f2})
                  .get();
  ASSERT_STATUS_OK(predicate);
  EXPECT_EQ(*predicate, bigtable::MutationBranch::kPredicateNotMatched);
}

TEST_F(DataConnectionTest, AsyncCheckAndMutateRowIdempotency) {
  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncCheckAndMutateRow)
      .WillOnce(
          [&](google::cloud::CompletionQueue&, auto, auto,
              v2::CheckAndMutateRowRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            EXPECT_THAT(request.predicate_filter(), IsTestFilter());
            EXPECT_THAT(request.true_mutations(),
                        ElementsAre(MatchMutation(t1), MatchMutation(t2)));
            EXPECT_THAT(request.false_mutations(),
                        ElementsAre(MatchMutation(f1), MatchMutation(f2)));
            return make_ready_future<StatusOr<v2::CheckAndMutateRowResponse>>(
                TransientError());
          });

  auto mock_i = std::make_unique<MockIdempotentMutationPolicy>();
  EXPECT_CALL(*mock_i, clone).WillOnce([]() {
    auto clone = std::make_unique<MockIdempotentMutationPolicy>();
    EXPECT_CALL(*clone,
                is_idempotent(An<v2::CheckAndMutateRowRequest const&>()))
        .WillOnce(Return(false));
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<IdempotentMutationPolicyOption>(std::move(mock_i)));
  auto status = conn->AsyncCheckAndMutateRow(kTableName, "row", TestFilter(),
                                             {t1, t2}, {f1, f2});
  EXPECT_THAT(status.get(), StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, AsyncCheckAndMutateRowPermanentError) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncCheckAndMutateRow)
      .WillOnce(
          [&](google::cloud::CompletionQueue&, auto, auto,
              v2::CheckAndMutateRowRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            EXPECT_THAT(request.predicate_filter(), IsTestFilter());
            EXPECT_THAT(request.true_mutations(),
                        ElementsAre(MatchMutation(t1), MatchMutation(t2)));
            EXPECT_THAT(request.false_mutations(),
                        ElementsAre(MatchMutation(f1), MatchMutation(f2)));
            return make_ready_future<StatusOr<v2::CheckAndMutateRowResponse>>(
                PermanentError());
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto status = conn->AsyncCheckAndMutateRow(kTableName, "row", TestFilter(),
                                             {t1, t2}, {f1, f2});
  EXPECT_THAT(status.get(), StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, AsyncCheckAndMutateRowRetryExhausted) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, PostCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncCheckAndMutateRow)
      .Times(kNumRetries + 1)
      .WillRepeatedly(
          [&](google::cloud::CompletionQueue&, auto, auto,
              v2::CheckAndMutateRowRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            EXPECT_THAT(request.predicate_filter(), IsTestFilter());
            EXPECT_THAT(request.true_mutations(),
                        ElementsAre(MatchMutation(t1), MatchMutation(t2)));
            EXPECT_THAT(request.false_mutations(),
                        ElementsAre(MatchMutation(f1), MatchMutation(f2)));
            return make_ready_future<StatusOr<v2::CheckAndMutateRowResponse>>(
                TransientError());
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(kNumRetries);
    return clone;
  });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions()
          .set<DataBackoffPolicyOption>(std::move(mock_b))
          .set<IdempotentMutationPolicyOption>(
              bigtable::AlwaysRetryMutationPolicy().clone()));
  auto status = conn->AsyncCheckAndMutateRow(kTableName, "row", TestFilter(),
                                             {t1, t2}, {f1, f2});
  EXPECT_THAT(status.get(), StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, AsyncCheckAndMutateRowBigtableCookie) {
  auto t1 = bigtable::SetCell("f1", "c1", ms(0), "true1");
  auto t2 = bigtable::SetCell("f2", "c2", ms(0), "true2");
  auto f1 = bigtable::SetCell("f1", "c1", ms(0), "false1");
  auto f2 = bigtable::SetCell("f2", "c2", ms(0), "false2");

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncCheckAndMutateRow)
      .WillOnce(
          [this](CompletionQueue&,
                 std::shared_ptr<grpc::ClientContext> const& context, auto,
                 v2::CheckAndMutateRowRequest const&,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            // Return a bigtable cookie in the first request.
            metadata_fixture_.SetServerMetadata(
                *context, {{}, {{"x-goog-cbt-cookie-routing", "routing"}}});
            return make_ready_future<StatusOr<v2::CheckAndMutateRowResponse>>(
                TransientError());
          })
      .WillOnce(
          [this](CompletionQueue&,
                 std::shared_ptr<grpc::ClientContext> const& context, auto,
                 v2::CheckAndMutateRowRequest const&,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            // Verify that the next request includes the bigtable cookie from
            // above.
            auto headers = metadata_fixture_.GetMetadata(*context);
            EXPECT_THAT(headers,
                        Contains(Pair("x-goog-cbt-cookie-routing", "routing")));
            return make_ready_future<StatusOr<v2::CheckAndMutateRowResponse>>(
                PermanentError());
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(1);
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptionsWithoutClientContextSetup()
          .set<DataBackoffPolicyOption>(std::move(mock_b))
          .set<IdempotentMutationPolicyOption>(
              bigtable::AlwaysRetryMutationPolicy().clone()));
  auto status = conn->AsyncCheckAndMutateRow(kTableName, "row", TestFilter(),
                                             {t1, t2}, {f1, f2});
  EXPECT_THAT(status.get(), StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, SampleRowsSuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, SampleRowKeys)
      .WillOnce(
          [this](auto client_context, auto const&,
                 v2::SampleRowKeysRequest const& request,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            metadata_fixture_.SetServerMetadata(*client_context, {});
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::SampleRowKeysResponse* r) {
                  *r = MakeSampleRowsResponse("test1", 11);
                  return std::nullopt;
                })
                .WillOnce([](google::bigtable::v2::SampleRowKeysResponse* r) {
                  *r = MakeSampleRowsResponse("test2", 22);
                  return std::nullopt;
                })
                .WillOnce(Return(Status{}));
            return stream;
          });

  MockFunction<void(grpc::ClientContext&)> mock_setup;
  EXPECT_CALL(mock_setup, Call).Times(1);

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<internal::GrpcSetupOption>(mock_setup.AsStdFunction()));
  auto samples = conn->SampleRows(kTableName);
  ASSERT_STATUS_OK(samples);
  auto actual = RowKeySampleVectors(*samples);
  EXPECT_THAT(actual.offset_bytes, ElementsAre(11, 22));
  EXPECT_THAT(actual.row_keys, ElementsAre("test1", "test2"));
}

TEST_F(DataConnectionTest, SampleRowsRetryResetsSamples) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(2);
  EXPECT_CALL(*mock_metric, PostCall).Times(2);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, SampleRowKeys)
      .WillOnce(
          [](auto, auto const&, v2::SampleRowKeysRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::SampleRowKeysResponse* r) {
                  *r = MakeSampleRowsResponse("discarded", 11);
                  return std::nullopt;
                })
                .WillOnce(Return(TransientError()));
            return stream;
          })
      .WillOnce(
          [](auto, auto const&, v2::SampleRowKeysRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::SampleRowKeysResponse* r) {
                  *r = MakeSampleRowsResponse("returned", 22);
                  return std::nullopt;
                })
                .WillOnce(Return(Status{}));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto samples = conn->SampleRows(kTableName);
  ASSERT_STATUS_OK(samples);
  auto actual = RowKeySampleVectors(*samples);
  EXPECT_THAT(actual.offset_bytes, ElementsAre(22));
  EXPECT_THAT(actual.row_keys, ElementsAre("returned"));
}

TEST_F(DataConnectionTest, SampleRowsRetryExhausted) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, PostCall).Times(kNumRetries + 1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, SampleRowKeys)
      .Times(kNumRetries + 1)
      .WillRepeatedly(
          [this](auto context, auto const&,
                 v2::SampleRowKeysRequest const& request,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            metadata_fixture_.SetServerMetadata(*context, {});
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(TransientError()));
            return stream;
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(kNumRetries);
    return clone;
  });
  MockFunction<void(grpc::ClientContext&)> mock_setup;
  EXPECT_CALL(mock_setup, Call).Times(kNumRetries + 1);

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions()
          .set<DataBackoffPolicyOption>(std::move(mock_b))
          .set<internal::GrpcSetupOption>(mock_setup.AsStdFunction()));
  auto samples = conn->SampleRows(kTableName);
  EXPECT_THAT(samples, StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, SampleRowsPermanentError) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, SampleRowKeys)
      .WillOnce(
          [this](auto client_context, auto const&,
                 v2::SampleRowKeysRequest const& request,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            metadata_fixture_.SetServerMetadata(*client_context, {});
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
            return stream;
          });

  MockFunction<void(grpc::ClientContext&)> mock_setup;
  EXPECT_CALL(mock_setup, Call).Times(1);

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<internal::GrpcSetupOption>(mock_setup.AsStdFunction()));
  auto samples = conn->SampleRows(kTableName);
  EXPECT_THAT(samples, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, SampleRowsBigtableCookie) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, SampleRowKeys)
      .WillOnce(
          [this](auto context, auto const&, v2::SampleRowKeysRequest const&,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            // Return a bigtable cookie in the first request.
            metadata_fixture_.SetServerMetadata(
                *context, {{}, {{"x-goog-cbt-cookie-routing", "routing"}}});
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(TransientError()));
            return stream;
          })
      .WillOnce(
          [this](auto context, auto const&, v2::SampleRowKeysRequest const&,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            // Verify that the next request includes the bigtable cookie from
            // above.
            auto headers = metadata_fixture_.GetMetadata(*context);
            EXPECT_THAT(headers,
                        Contains(Pair("x-goog-cbt-cookie-routing", "routing")));
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
            return stream;
          });

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(1);
    return clone;
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptionsWithoutClientContextSetup().set<DataBackoffPolicyOption>(
          std::move(mock_b)));
  auto samples = conn->SampleRows(kTableName);
  EXPECT_THAT(samples, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, SampleRowsRetryInfoHeeded) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, SampleRowKeys)
      .WillOnce(
          [](auto, auto const&, v2::SampleRowKeysRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto status = PermanentError();
            internal::SetRetryInfo(status, internal::RetryInfo{ms(0)});
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(status));
            return stream;
          })
      .WillOnce(
          [](auto, auto const&, v2::SampleRowKeysRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<EnableServerRetriesOption>(true));
  auto samples = conn->SampleRows(kTableName);
  EXPECT_STATUS_OK(samples);
}

TEST_F(DataConnectionTest, SampleRowsRetryInfoIgnored) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, SampleRowKeys)
      .WillOnce(
          [](auto, auto const&, v2::SampleRowKeysRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto status = PermanentError();
            internal::SetRetryInfo(status, internal::RetryInfo{ms(0)});
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(status));
            return stream;
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions().set<EnableServerRetriesOption>(false));
  auto samples = conn->SampleRows(kTableName);
  EXPECT_THAT(samples, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, SampleRowsForwardsOptions) {
  auto mock = std::make_shared<MockBigtableStub>();
  CustomHeadersOption::Type const custom_headers = {
      {"x-custom-header", "custom-value"},
  };
  auto verify_attempt = [this](grpc::ClientContext& context,
                               Options const& options,
                               v2::SampleRowKeysRequest const& request) {
    EXPECT_EQ(options.get<UserProjectOption>(), "test-user-project");
    EXPECT_EQ(options.get<AuthorityOption>(), "custom-authority.example.com");
    EXPECT_EQ(options.get<QuotaUserOption>(), "test-quota-user");
    EXPECT_EQ(options.get<FieldMaskOption>(), "row_key,offset_bytes");
    EXPECT_THAT(options.get<CustomHeadersOption>(),
                ElementsAre(Pair("x-custom-header", "custom-value")));
    EXPECT_EQ(kAppProfile, request.app_profile_id());
    EXPECT_EQ(kTableName, request.table_name());

    std::multimap<std::string, std::string> headers =
        metadata_fixture_.GetMetadata(context);
    EXPECT_THAT(headers,
                Contains(Pair("x-goog-user-project", "test-user-project")));
    EXPECT_THAT(headers,
                Contains(Pair("x-goog-quota-user", "test-quota-user")));
    EXPECT_THAT(headers,
                Contains(Pair("x-goog-fieldmask", "row_key,offset_bytes")));
    EXPECT_THAT(headers, Contains(Pair("x-custom-header", "custom-value")));
  };

  EXPECT_CALL(*mock, SampleRowKeys)
      .WillOnce(
          [&verify_attempt](
              std::shared_ptr<grpc::ClientContext> const& context,
              Options const& options, v2::SampleRowKeysRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            verify_attempt(*context, options, request);
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(TransientError()));
            return stream;
          })
      .WillOnce(
          [&verify_attempt](
              std::shared_ptr<grpc::ClientContext> const& context,
              Options const& options, v2::SampleRowKeysRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            verify_attempt(*context, options, request);
            auto stream = std::make_unique<MockSampleRowKeysStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([](google::bigtable::v2::SampleRowKeysResponse* r) {
                  *r = MakeSampleRowsResponse("row1", 42);
                  return std::nullopt;
                })
                .WillOnce(Return(Status{}));
            return stream;
          });

  MockFunction<void(grpc::ClientContext&)> mock_setup;
  EXPECT_CALL(mock_setup, Call).Times(2);

  auto decorated = std::make_shared<BigtableMetadata>(
      std::move(mock), std::multimap<std::string, std::string>{});
  std::shared_ptr<DataConnectionImpl> conn =
      TestConnection(std::move(decorated));
  internal::OptionsSpan span(
      CallOptionsWithoutClientContextSetup()
          .set<internal::GrpcSetupOption>(mock_setup.AsStdFunction())
          .set<UserProjectOption>("test-user-project")
          .set<AuthorityOption>("custom-authority.example.com")
          .set<QuotaUserOption>("test-quota-user")
          .set<FieldMaskOption>("row_key,offset_bytes")
          .set<CustomHeadersOption>(custom_headers));
  StatusOr<std::vector<bigtable::RowKeySample>> samples =
      conn->SampleRows(kTableName);
  ASSERT_STATUS_OK(samples);
  RowKeySampleVectors actual(*samples);
  EXPECT_THAT(actual.offset_bytes, ElementsAre(42));
  EXPECT_THAT(actual.row_keys, ElementsAre("row1"));
}

// The `AsyncRowSampler` is tested extensively in `async_row_sampler_test.cc`.
// In this test, we just verify that the configuration is passed along.
TEST_F(DataConnectionTest, AsyncSampleRows) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncSampleRowKeys)
      .WillOnce(
          [](CompletionQueue const&, auto, auto,
             v2::SampleRowKeysRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            using ErrorStream =
                internal::AsyncStreamingReadRpcError<v2::SampleRowKeysResponse>;
            return std::make_unique<ErrorStream>(PermanentError());
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  auto samples = conn->AsyncSampleRows(kTableName).get();
  EXPECT_THAT(samples, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, ReadModifyWriteRowSuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  v2::ReadModifyWriteRowResponse response;
  auto constexpr kText = R"pb(
    row {
      key: "row"
      families {
        name: "cf"
        columns {
          qualifier: "cq"
          cells { value: "value" }
        }
      }
    })pb";
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &response));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadModifyWriteRow)
      .WillOnce([&response](grpc::ClientContext&, Options const&,
                            v2::ReadModifyWriteRowRequest const& request,
                            bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return response;
      });

  v2::ReadModifyWriteRowRequest req;
  req.set_app_profile_id(kAppProfile);
  req.set_table_name(kTableName);
  req.set_row_key("row");

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto row = conn->ReadModifyWriteRow(req);
  ASSERT_STATUS_OK(row);
  EXPECT_EQ("row", row->row_key());

  auto c = bigtable::Cell("row", "cf", "cq", 0, "value");
  EXPECT_THAT(row->cells(), ElementsAre(MatchCell(c)));
}

TEST_F(DataConnectionTest, ReadModifyWriteRowPermanentError) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadModifyWriteRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::ReadModifyWriteRowRequest const& request,
                   bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return PermanentError();
      });

  v2::ReadModifyWriteRowRequest req;
  req.set_app_profile_id(kAppProfile);
  req.set_table_name(kTableName);
  req.set_row_key("row");

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto row = conn->ReadModifyWriteRow(req);
  EXPECT_THAT(row, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, ReadModifyWriteRowTransientErrorNotRetried) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadModifyWriteRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::ReadModifyWriteRowRequest const& request,
                   bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return TransientError();
      });

  v2::ReadModifyWriteRowRequest req;
  req.set_app_profile_id(kAppProfile);
  req.set_table_name(kTableName);
  req.set_row_key("row");

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(0);
    return clone;
  });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<DataBackoffPolicyOption>(std::move(mock_b)));
  auto row = conn->ReadModifyWriteRow(req);
  EXPECT_THAT(row, StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest, AsyncReadModifyWriteRowSuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  v2::ReadModifyWriteRowResponse response;
  auto constexpr kText = R"pb(
    row {
      key: "row"
      families {
        name: "cf"
        columns {
          qualifier: "cq"
          cells { value: "value" }
        }
      }
    })pb";
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(kText, &response));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadModifyWriteRow)
      .WillOnce(
          [&response, this](
              google::cloud::CompletionQueue&, auto client_context, auto,
              v2::ReadModifyWriteRowRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            metadata_fixture_.SetServerMetadata(*client_context, {});
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future(make_status_or(response));
          });

  v2::ReadModifyWriteRowRequest req;
  req.set_app_profile_id(kAppProfile);
  req.set_table_name(kTableName);
  req.set_row_key("row");

  MockFunction<void(grpc::ClientContext&)> mock_setup;
  EXPECT_CALL(mock_setup, Call).Times(1);

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<internal::GrpcSetupOption>(mock_setup.AsStdFunction()));
  auto row = conn->AsyncReadModifyWriteRow(req).get();
  ASSERT_STATUS_OK(row);
  EXPECT_EQ("row", row->row_key());

  auto c = bigtable::Cell("row", "cf", "cq", 0, "value");
  EXPECT_THAT(row->cells(), ElementsAre(MatchCell(c)));
}

TEST_F(DataConnectionTest, AsyncReadModifyWriteRowPermanentError) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadModifyWriteRow)
      .WillOnce(
          [this](google::cloud::CompletionQueue&, auto client_context, auto,
                 v2::ReadModifyWriteRowRequest const& request,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            metadata_fixture_.SetServerMetadata(*client_context, {});
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future<StatusOr<v2::ReadModifyWriteRowResponse>>(
                PermanentError());
          });

  v2::ReadModifyWriteRowRequest req;
  req.set_app_profile_id(kAppProfile);
  req.set_table_name(kTableName);
  req.set_row_key("row");

  MockFunction<void(grpc::ClientContext&)> mock_setup;
  EXPECT_CALL(mock_setup, Call).Times(1);

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<internal::GrpcSetupOption>(mock_setup.AsStdFunction()));
  auto row = conn->AsyncReadModifyWriteRow(req).get();
  EXPECT_THAT(row, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, AsyncReadModifyWriteRowTransientErrorNotRetried) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadModifyWriteRow)
      .WillOnce(
          [this](google::cloud::CompletionQueue&, auto client_context, auto,
                 v2::ReadModifyWriteRowRequest const& request,
                 std::shared_ptr<bigtable_internal::OperationContext> const&) {
            metadata_fixture_.SetServerMetadata(*client_context, {});
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future<StatusOr<v2::ReadModifyWriteRowResponse>>(
                TransientError());
          });

  v2::ReadModifyWriteRowRequest req;
  req.set_app_profile_id(kAppProfile);
  req.set_table_name(kTableName);
  req.set_row_key("row");

  auto mock_b = std::make_unique<MockBackoffPolicy>();
  EXPECT_CALL(*mock_b, clone).WillOnce([]() {
    auto clone = std::make_unique<MockBackoffPolicy>();
    EXPECT_CALL(*clone, OnCompletion).Times(0);
    return clone;
  });

  MockFunction<void(grpc::ClientContext&)> mock_setup;
  EXPECT_CALL(mock_setup, Call).Times(1);

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(
      CallOptions()
          .set<internal::GrpcSetupOption>(mock_setup.AsStdFunction())
          .set<DataBackoffPolicyOption>(std::move(mock_b)));
  auto row = conn->AsyncReadModifyWriteRow(req).get();
  EXPECT_THAT(row, StatusIs(StatusCode::kUnavailable));
}

TEST_F(DataConnectionTest,
       ReadModifyWriteRowAppProfileIdOptionOverridesRequest) {
  auto factory = std::make_unique<MockOperationContextFactory>();
  EXPECT_CALL(*factory, ReadModifyWriteRow(kTableName, "override-profile"))
      .WillOnce(Return(std::make_shared<OperationContext>()))
      .WillOnce(Return(std::make_shared<OperationContext>()));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadModifyWriteRow)
      .Times(2)
      .WillRepeatedly([](grpc::ClientContext&, Options const&,
                         v2::ReadModifyWriteRowRequest const& request,
                         bigtable_internal::OperationContext&) {
        EXPECT_EQ("override-profile", request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return PermanentError();
      });

  std::shared_ptr<DataConnectionImpl> conn =
      TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<AppProfileIdOption>("override-profile"));

  v2::ReadModifyWriteRowRequest req_with_stale_profile;
  req_with_stale_profile.set_app_profile_id("stale-profile");
  req_with_stale_profile.set_table_name(kTableName);
  req_with_stale_profile.set_row_key("row");
  EXPECT_THAT(conn->ReadModifyWriteRow(req_with_stale_profile),
              StatusIs(StatusCode::kPermissionDenied));

  v2::ReadModifyWriteRowRequest req_without_profile;
  req_without_profile.set_table_name(kTableName);
  req_without_profile.set_row_key("row");
  EXPECT_THAT(conn->ReadModifyWriteRow(req_without_profile),
              StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest,
       ReadModifyWriteRowPreservesRequestAppProfileIdWhenOptionUnset) {
  auto factory = std::make_unique<MockOperationContextFactory>();
  EXPECT_CALL(*factory, ReadModifyWriteRow(kTableName, "proto-profile"))
      .WillOnce(Return(std::make_shared<OperationContext>()));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ReadModifyWriteRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::ReadModifyWriteRowRequest const& request,
                   bigtable_internal::OperationContext&) {
        EXPECT_EQ("proto-profile", request.app_profile_id());
        EXPECT_EQ(kTableName, request.table_name());
        EXPECT_EQ("row", request.row_key());
        return PermanentError();
      });

  v2::ReadModifyWriteRowRequest req;
  req.set_app_profile_id("proto-profile");
  req.set_table_name(kTableName);
  req.set_row_key("row");

  Options options = CallOptions();
  options.unset<AppProfileIdOption>();
  std::shared_ptr<DataConnectionImpl> conn =
      TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(std::move(options));
  EXPECT_THAT(conn->ReadModifyWriteRow(req),
              StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest,
       AsyncReadModifyWriteRowAppProfileIdOptionOverridesRequest) {
  auto factory = std::make_unique<MockOperationContextFactory>();
  EXPECT_CALL(*factory, ReadModifyWriteRow(kTableName, "override-profile"))
      .WillOnce(Return(std::make_shared<OperationContext>()))
      .WillOnce(Return(std::make_shared<OperationContext>()));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadModifyWriteRow)
      .Times(2)
      .WillRepeatedly(
          [](google::cloud::CompletionQueue&,
             std::shared_ptr<grpc::ClientContext> const&,
             internal::ImmutableOptions const&,
             v2::ReadModifyWriteRowRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ("override-profile", request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future<StatusOr<v2::ReadModifyWriteRowResponse>>(
                PermanentError());
          });

  std::shared_ptr<DataConnectionImpl> conn =
      TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(
      CallOptions().set<AppProfileIdOption>("override-profile"));

  v2::ReadModifyWriteRowRequest req_with_stale_profile;
  req_with_stale_profile.set_app_profile_id("stale-profile");
  req_with_stale_profile.set_table_name(kTableName);
  req_with_stale_profile.set_row_key("row");
  EXPECT_THAT(conn->AsyncReadModifyWriteRow(req_with_stale_profile).get(),
              StatusIs(StatusCode::kPermissionDenied));

  v2::ReadModifyWriteRowRequest req_without_profile;
  req_without_profile.set_table_name(kTableName);
  req_without_profile.set_row_key("row");
  EXPECT_THAT(conn->AsyncReadModifyWriteRow(req_without_profile).get(),
              StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest,
       AsyncReadModifyWriteRowPreservesRequestAppProfileIdWhenOptionUnset) {
  auto factory = std::make_unique<MockOperationContextFactory>();
  EXPECT_CALL(*factory, ReadModifyWriteRow(kTableName, "proto-profile"))
      .WillOnce(Return(std::make_shared<OperationContext>()));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadModifyWriteRow)
      .WillOnce(
          [](google::cloud::CompletionQueue&,
             std::shared_ptr<grpc::ClientContext> const&,
             internal::ImmutableOptions const&,
             v2::ReadModifyWriteRowRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ("proto-profile", request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ("row", request.row_key());
            return make_ready_future<StatusOr<v2::ReadModifyWriteRowResponse>>(
                PermanentError());
          });

  v2::ReadModifyWriteRowRequest req;
  req.set_app_profile_id("proto-profile");
  req.set_table_name(kTableName);
  req.set_row_key("row");

  Options options = CallOptions();
  options.unset<AppProfileIdOption>();
  std::shared_ptr<DataConnectionImpl> conn =
      TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(std::move(options));
  EXPECT_THAT(conn->AsyncReadModifyWriteRow(req).get(),
              StatusIs(StatusCode::kPermissionDenied));
}

// The `AsyncRowReader` is tested extensively in `async_row_reader_test.cc`.
// In this test, we just verify that the configuration is passed along.
TEST_F(DataConnectionTest, AsyncReadRows) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadRows)
      .WillOnce(
          [](CompletionQueue const&, auto, auto,
             v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(42, request.rows_limit());
            EXPECT_THAT(request, HasTestRowSet());
            EXPECT_THAT(request.filter(), IsTestFilter());
            using ErrorStream =
                internal::AsyncStreamingReadRpcError<v2::ReadRowsResponse>;
            return std::make_unique<ErrorStream>(PermanentError());
          });

  MockFunction<future<bool>(bigtable::Row const&)> on_row;
  EXPECT_CALL(on_row, Call).Times(0);

  MockFunction<void(Status)> on_finish;
  EXPECT_CALL(on_finish, Call).WillOnce([](Status const& status) {
    EXPECT_THAT(status, StatusIs(StatusCode::kPermissionDenied));
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  conn->AsyncReadRows(kTableName, on_row.AsStdFunction(),
                      on_finish.AsStdFunction(), TestRowSet(), 42,
                      TestFilter());
}

TEST_F(DataConnectionTest, AsyncReadRowsReverseScan) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadRows)
      .WillOnce(
          [](CompletionQueue const&, auto, auto,
             v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_TRUE(request.reversed());
            using ErrorStream =
                internal::AsyncStreamingReadRpcError<v2::ReadRowsResponse>;
            return std::make_unique<ErrorStream>(PermanentError());
          });

  MockFunction<future<bool>(bigtable::Row const&)> on_row;
  EXPECT_CALL(on_row, Call).Times(0);

  MockFunction<void(Status)> on_finish;
  EXPECT_CALL(on_finish, Call).WillOnce([](Status const& status) {
    EXPECT_THAT(status, StatusIs(StatusCode::kPermissionDenied));
  });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions().set<ReverseScanOption>(true));
  conn->AsyncReadRows(kTableName, on_row.AsStdFunction(),
                      on_finish.AsStdFunction(), TestRowSet(), 42,
                      TestFilter());
}

TEST_F(DataConnectionTest, AsyncReadRowsNegativeRowsLimit) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadRows).Times(0);

  MockFunction<future<bool>(bigtable::Row const&)> on_row;
  EXPECT_CALL(on_row, Call).Times(0);

  MockFunction<void(Status)> on_finish;
  EXPECT_CALL(on_finish, Call).WillOnce([](Status const& status) {
    EXPECT_THAT(status, StatusIs(StatusCode::kInvalidArgument,
                                 HasSubstr("rows_limit cannot be negative")));
  });

  std::shared_ptr<DataConnectionImpl> conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  conn->AsyncReadRows(kTableName, on_row.AsStdFunction(),
                      on_finish.AsStdFunction(), TestRowSet(), -1,
                      TestFilter());
}

TEST_F(DataConnectionTest, AsyncReadRowEmpty) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadRows)
      .WillOnce(
          [](CompletionQueue const&, auto, auto,
             v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));
            EXPECT_THAT(request.filter(), IsTestFilter());

            auto stream = std::make_unique<MockAsyncReadRowsStream>();
            EXPECT_CALL(*stream, Start).WillOnce([] {
              return make_ready_future(true);
            });
            EXPECT_CALL(*stream, Read).WillOnce([] {
              return make_ready_future<std::optional<v2::ReadRowsResponse>>({});
            });
            EXPECT_CALL(*stream, Finish).WillOnce([] {
              return make_ready_future(Status{});
            });
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto resp = conn->AsyncReadRow(kTableName, "row", TestFilter()).get();
  ASSERT_STATUS_OK(resp);
  EXPECT_FALSE(resp->first);
}

TEST_F(DataConnectionTest, AsyncReadRowSuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce(
          [](opentelemetry::context::Context const&, OnDoneParams const& p) {
            EXPECT_STATUS_OK(p.operation_status);
          });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(1);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(1);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadRows)
      .WillOnce(
          [](CompletionQueue const&, auto, auto,
             v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));
            EXPECT_THAT(request.filter(), IsTestFilter());

            auto stream = std::make_unique<MockAsyncReadRowsStream>();
            EXPECT_CALL(*stream, Start).WillOnce([] {
              return make_ready_future(true);
            });
            EXPECT_CALL(*stream, Read)
                .WillOnce([] {
                  v2::ReadRowsResponse r;
                  auto& c = *r.add_chunks();
                  c.set_row_key("row");
                  c.mutable_family_name()->set_value("cf");
                  c.mutable_qualifier()->set_value("cq");
                  c.set_commit_row(true);
                  return make_ready_future(std::make_optional(r));
                })
                .WillOnce([] {
                  return make_ready_future<std::optional<v2::ReadRowsResponse>>(
                      {});
                });
            EXPECT_CALL(*stream, Finish).WillOnce([] {
              return make_ready_future(Status{});
            });
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto resp = conn->AsyncReadRow(kTableName, "row", TestFilter()).get();
  ASSERT_STATUS_OK(resp);
  EXPECT_TRUE(resp->first);
  EXPECT_EQ("row", resp->second.row_key());
}

TEST_F(DataConnectionTest, AsyncReadRowParserFailureAfterRow) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadRows)
      .WillOnce(
          [](CompletionQueue const&,
             std::shared_ptr<grpc::ClientContext> const&,
             internal::ImmutableOptions const&,
             v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));

            auto stream = std::make_unique<MockAsyncReadRowsStream>();
            ::testing::InSequence s;
            EXPECT_CALL(*stream, Start).WillOnce([] {
              return make_ready_future(true);
            });
            EXPECT_CALL(*stream, Read).WillOnce([] {
              v2::ReadRowsResponse r;
              v2::ReadRowsResponse::CellChunk& c1 = *r.add_chunks();
              c1.set_row_key("row");
              c1.mutable_family_name()->set_value("cf");
              c1.mutable_qualifier()->set_value("cq");
              c1.set_commit_row(true);
              v2::ReadRowsResponse::CellChunk& bad = *r.add_chunks();
              bad.set_row_key("a");
              bad.mutable_family_name()->set_value("cf");
              bad.mutable_qualifier()->set_value("cq");
              bad.set_commit_row(true);
              return make_ready_future(std::make_optional(std::move(r)));
            });
            EXPECT_CALL(*stream, Cancel);
            EXPECT_CALL(*stream, Read).WillOnce([] {
              return make_ready_future<std::optional<v2::ReadRowsResponse>>({});
            });
            EXPECT_CALL(*stream, Finish).WillOnce([] {
              return make_ready_future(Status{});
            });
            return stream;
          });

  std::shared_ptr<DataConnectionImpl> conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  StatusOr<std::pair<bool, bigtable::Row>> resp =
      conn->AsyncReadRow(kTableName, "row", TestFilter()).get();
  EXPECT_THAT(resp,
              StatusIs(StatusCode::kInternal, Not(HasSubstr("more than one"))));
}

TEST_F(DataConnectionTest, AsyncReadRowExtraRowFails) {
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadRows)
      .WillOnce(
          [](CompletionQueue const&,
             std::shared_ptr<grpc::ClientContext> const&,
             internal::ImmutableOptions const&,
             v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));

            auto stream = std::make_unique<MockAsyncReadRowsStream>();
            ::testing::InSequence s;
            EXPECT_CALL(*stream, Start).WillOnce([] {
              return make_ready_future(true);
            });
            EXPECT_CALL(*stream, Read).WillOnce([] {
              v2::ReadRowsResponse r;
              v2::ReadRowsResponse::CellChunk& c1 = *r.add_chunks();
              c1.set_row_key("row");
              c1.mutable_family_name()->set_value("cf");
              c1.mutable_qualifier()->set_value("cq");
              c1.set_commit_row(true);
              v2::ReadRowsResponse::CellChunk& c2 = *r.add_chunks();
              c2.set_row_key("row2");
              c2.mutable_family_name()->set_value("cf");
              c2.mutable_qualifier()->set_value("cq");
              c2.set_commit_row(true);
              return make_ready_future(std::make_optional(std::move(r)));
            });
            EXPECT_CALL(*stream, Cancel);
            EXPECT_CALL(*stream, Read).WillOnce([] {
              return make_ready_future<std::optional<v2::ReadRowsResponse>>({});
            });
            EXPECT_CALL(*stream, Finish).WillOnce([] {
              return make_ready_future(Status{});
            });
            return stream;
          });

  std::shared_ptr<DataConnectionImpl> conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  StatusOr<std::pair<bool, bigtable::Row>> resp =
      conn->AsyncReadRow(kTableName, "row", TestFilter()).get();
  EXPECT_THAT(resp,
              StatusIs(StatusCode::kInternal,
                       HasSubstr("AsyncRowReader returned more than one row")));
}

TEST_F(DataConnectionTest, AsyncReadRowFailure) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncReadRows)
      .WillOnce(
          [](CompletionQueue const&, auto, auto,
             v2::ReadRowsRequest const& request,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ(kTableName, request.table_name());
            EXPECT_EQ(1, request.rows_limit());
            EXPECT_THAT(request.rows().row_keys(), ElementsAre("row"));
            EXPECT_THAT(request.filter(), IsTestFilter());

            using ErrorStream =
                internal::AsyncStreamingReadRpcError<v2::ReadRowsResponse>;
            return std::make_unique<ErrorStream>(PermanentError());
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto resp = conn->AsyncReadRow(kTableName, "row", TestFilter()).get();
  EXPECT_THAT(resp, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, PrepareQuerySuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif
  auto mock = std::make_shared<MockBigtableStub>();
  v2::PrepareQueryResponse response;

  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  *response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, response.mutable_metadata()));
  EXPECT_CALL(*mock, PrepareQuery)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::PrepareQueryRequest const& request,
                    bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        EXPECT_EQ("projects/the-project/instances/the-instance",
                  request.instance_name());
        EXPECT_EQ("SELECT * FROM the-table", request.query());
        return response;
      });

  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  auto conn =
      TestConnection(std::move(mock_bg), std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto params = bigtable::PrepareQueryParams{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};
  auto prepared_query = conn->PrepareQuery(params);
  ASSERT_STATUS_OK(prepared_query);
  EXPECT_EQ(prepared_query->instance(), params.instance);
  EXPECT_EQ(prepared_query->sql_statement(), params.sql_statement);

  // Cancel all pending operations, satisfying any remaining futures.
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, PrepareQueryPermanentError) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, PrepareQuery)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::PrepareQueryRequest const&,
                   bigtable_internal::OperationContext&) {
        return PermanentError();
      });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto result = conn->PrepareQuery(bigtable::PrepareQueryParams{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")});
  EXPECT_THAT(result, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, AsyncPrepareQuerySuccess) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif
  auto mock = std::make_shared<MockBigtableStub>();
  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse response;
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, response.mutable_metadata()));
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&, auto, auto,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ("projects/the-project/instances/the-instance",
                      request.instance_name());
            EXPECT_EQ("SELECT * FROM the-table", request.query());
            return make_ready_future(make_status_or(response));
          });

  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  auto conn =
      TestConnection(std::move(mock_bg), std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto params = bigtable::PrepareQueryParams{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};
  auto future = conn->AsyncPrepareQuery(params);
  auto result = future.get();
  ASSERT_STATUS_OK(result);

  // Cancel all pending operations, satisfying any remaining futures.
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, AsyncPrepareQueryPermanentError) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif
  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [](CompletionQueue&, auto, auto, v2::PrepareQueryRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future<StatusOr<v2::PrepareQueryResponse>>(
                PermanentError());
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  auto params = bigtable::PrepareQueryParams{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};
  auto future = conn->AsyncPrepareQuery(params);
  auto result = future.get();
  EXPECT_THAT(result, StatusIs(StatusCode::kPermissionDenied));
}

TEST_F(DataConnectionTest, ExecuteQuerySuccessWithTransientErrors) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(3);
  EXPECT_CALL(*mock_metric, PostCall).Times(3);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(3);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(3);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });
  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse pq_response;
  pq_response.set_prepared_query("test-pq-id-54321");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, pq_response.mutable_metadata()));
  *pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  auto refresh_fn = []() {
    return make_ready_future(
        StatusOr<google::bigtable::v2::PrepareQueryResponse>(
            Status{StatusCode::kUnimplemented, "not implemented"}));
  };
  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](auto, auto const&,
              google::bigtable::v2::ExecuteQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto error_stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*error_stream, Read).WillOnce(Return(TransientError()));
            return error_stream;
          })
      .WillOnce(
          [&](auto, auto const&,
              google::bigtable::v2::ExecuteQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto error_stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*error_stream, Read).WillOnce(Return(TransientError()));
            return error_stream;
          })
      .WillOnce(
          [&](auto, auto const&,
              google::bigtable::v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.app_profile_id(), kAppProfile);
            EXPECT_EQ(request.instance_name(),
                      "projects/test-project/instances/test-instance");

            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([&](google::bigtable::v2::ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r1", "v1"},
                               std::nullopt, false);
                  return std::nullopt;
                })
                .WillOnce([&](google::bigtable::v2::ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r2", "v2"},
                               "sentinel-token", false);
                  return std::nullopt;
                })
                // End of stream
                .WillOnce(Return(google::cloud::Status()));

            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT * FROM the-table");
  bigtable::InstanceResource instance(p, "test-instance");
  auto query_plan =
      QueryPlan::Create(CompletionQueue(fake_cq_impl), std::move(pq_response),
                        std::move(refresh_fn));
  auto prepared_query =
      bigtable::PreparedQuery(instance, statement, std::move(query_plan));
  auto bq = prepared_query.BindParameters({});
  bigtable::ExecuteQueryParams params{std::move(bq)};
  auto row_stream = conn->ExecuteQuery(std::move(params));
  std::vector<StatusOr<bigtable::QueryRow>> rows;
  for (auto const& row : row_stream) {
    ASSERT_STATUS_OK(row);
    rows.push_back(row);
  }

  ASSERT_EQ(rows.size(), 2);
  ASSERT_STATUS_OK(rows[0]);
  auto const& row1 = *rows[0];
  EXPECT_EQ(row1.columns().at(0), "row_key");
  EXPECT_EQ(row1.columns().at(1), "value");
  EXPECT_THAT(row1.values().at(0).get<std::string>(), IsOkAndHolds("r1"));
  EXPECT_THAT(row1.values().at(1).get<std::string>(), IsOkAndHolds("v1"));
  auto const& row2 = *rows[1];
  EXPECT_THAT(row2.values().at(0).get<std::string>(), IsOkAndHolds("r2"));
  EXPECT_THAT(row2.values().at(1).get<std::string>(), IsOkAndHolds("v2"));
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, ExecuteQueryFailure) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });
  auto refresh_fn = []() {
    return make_ready_future(
        StatusOr<google::bigtable::v2::PrepareQueryResponse>(
            Status{StatusCode::kUnimplemented, "not implemented"}));
  };
  v2::PrepareQueryResponse pq_response;
  auto query_plan =
      QueryPlan::Create(CompletionQueue(fake_cq_impl), std::move(pq_response),
                        std::move(refresh_fn));

  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](auto, auto const&, auto const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT key, val FROM t");
  bigtable::InstanceResource instance(p, "test-instance");
  bigtable::PreparedQuery pq(instance, statement, std::move(query_plan));
  auto bq = pq.BindParameters({});

  auto row_stream = conn->ExecuteQuery({std::move(bq)});
  for (auto const& row : row_stream) {
    EXPECT_THAT(row, StatusIs(StatusCode::kPermissionDenied));
  }
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, ExecuteQueryOperationRetryExhausted) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(3);
  EXPECT_CALL(*mock_metric, PostCall).Times(3);
  EXPECT_CALL(*mock_metric, OnDone).Times(1);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });
  auto refresh_fn = []() {
    return make_ready_future(
        StatusOr<google::bigtable::v2::PrepareQueryResponse>(
            Status{StatusCode::kUnimplemented, "not implemented"}));
  };
  v2::PrepareQueryResponse pq_response;
  auto query_plan =
      QueryPlan::Create(CompletionQueue(fake_cq_impl), std::move(pq_response),
                        std::move(refresh_fn));

  EXPECT_CALL(*mock, ExecuteQuery)
      .Times(3)
      .WillRepeatedly(
          [&](auto, auto const&, auto const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read).WillOnce(Return(TransientError()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT key, val FROM t");
  bigtable::InstanceResource instance(p, "test-instance");
  bigtable::PreparedQuery pq(instance, statement, std::move(query_plan));
  auto bq = pq.BindParameters({});

  auto row_stream = conn->ExecuteQuery({std::move(bq)});
  for (auto const& row : row_stream) {
    EXPECT_THAT(row, StatusIs(StatusCode::kUnavailable));
  }
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, ExecuteQuerySuccessWithQueryPlanRefresh) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(2);
  EXPECT_CALL(*mock_metric, PostCall).Times(2);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce(
          [](opentelemetry::context::Context const&, OnDoneParams const& p) {
            EXPECT_THAT(p.operation_status, testing_util::IsOk());
          });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(3);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(3);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  auto constexpr kInitialResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
      columns {
        name: "other_value"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kInitialResultMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  auto constexpr kRefreshResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse refresh_pq_response;
  refresh_pq_response.set_prepared_query("test-pq-id-refresh");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kRefreshResultMetadataText, refresh_pq_response.mutable_metadata()));
  *refresh_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  using RefreshReturnType =
      StatusOr<google::bigtable::v2::PrepareQueryResponse>;
  MockFunction<future<RefreshReturnType>()> refresh_fn;
  EXPECT_CALL(refresh_fn, Call)
      .WillOnce([&]() {
        return make_ready_future(RefreshReturnType(TransientError()));
      })
      .WillOnce([&]() {
        return make_ready_future(make_status_or(refresh_pq_response));
      });

  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](auto, auto const&,
              google::bigtable::v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.prepared_query(), "test-pq-id-initial");
            auto error_stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*error_stream, Read).WillOnce(Return(QueryPlanError()));
            return error_stream;
          })
      .WillOnce(
          [&](auto, auto const&,
              google::bigtable::v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.app_profile_id(), kAppProfile);
            EXPECT_EQ(request.instance_name(),
                      "projects/test-project/instances/test-instance");
            EXPECT_EQ(request.prepared_query(), "test-pq-id-refresh");

            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([&](google::bigtable::v2::ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r1", "v1"},
                               std::nullopt, false);
                  return std::nullopt;
                })
                .WillOnce([&](google::bigtable::v2::ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r2", "v2"},
                               "sentinel-token", false);
                  return std::nullopt;
                })
                // End of stream
                .WillOnce(Return(google::cloud::Status()));

            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT * FROM the-table");
  bigtable::InstanceResource instance(p, "test-instance");
  auto query_plan = QueryPlan::Create(CompletionQueue(fake_cq_impl),
                                      std::move(initial_pq_response),
                                      refresh_fn.AsStdFunction());
  auto prepared_query =
      bigtable::PreparedQuery(instance, statement, std::move(query_plan));
  auto bq = prepared_query.BindParameters({});
  bigtable::ExecuteQueryParams params{std::move(bq)};
  auto row_stream = conn->ExecuteQuery(std::move(params));
  std::vector<StatusOr<bigtable::QueryRow>> rows;
  for (auto const& row : row_stream) {
    ASSERT_STATUS_OK(row);
    rows.push_back(row);
  }

  ASSERT_EQ(rows.size(), 2);
  ASSERT_STATUS_OK(rows[0]);
  auto const& row1 = *rows[0];
  EXPECT_EQ(row1.columns().at(0), "row_key");
  EXPECT_EQ(row1.columns().at(1), "value");
  EXPECT_THAT(row1.values().at(0).get<std::string>(), IsOkAndHolds("r1"));
  EXPECT_THAT(row1.values().at(1).get<std::string>(), IsOkAndHolds("v1"));
  auto const& row2 = *rows[1];
  EXPECT_THAT(row2.values().at(0).get<std::string>(), IsOkAndHolds("r2"));
  EXPECT_THAT(row2.values().at(1).get<std::string>(), IsOkAndHolds("v2"));
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, PrepareAndExecuteQuerySuccessWithQueryPlanRefresh) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<MockOperationContextFactory>();

  auto mock_metric_prepared_query_initial = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric_prepared_query_initial, PreCall).Times(1);
  EXPECT_CALL(*mock_metric_prepared_query_initial, PostCall).Times(1);
  EXPECT_CALL(*mock_metric_prepared_query_initial, OnDone).Times(1);
  auto mock_metric_prepared_query_refresh = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric_prepared_query_refresh, PreCall).Times(1);
  EXPECT_CALL(*mock_metric_prepared_query_refresh, PostCall).Times(1);
  EXPECT_CALL(*mock_metric_prepared_query_refresh, OnDone).Times(1);

  EXPECT_CALL(*factory, PrepareQuery)
      .WillOnce([&](auto const&, auto const&) {
        std::vector<std::shared_ptr<Metric const>> metrics;
        metrics.push_back(std::make_shared<CloningMetric>(
            std::move(mock_metric_prepared_query_initial)));
        return std::make_shared<OperationContext>(
            CloneMetrics(TableResourceLabels{}, TableDataLabels{}, metrics),
            clock);
      })
      .WillOnce([&](auto const&, auto const&) {
        std::vector<std::shared_ptr<Metric const>> metrics;
        metrics.push_back(std::make_shared<CloningMetric>(
            std::move(mock_metric_prepared_query_refresh)));
        return std::make_shared<OperationContext>(
            CloneMetrics(TableResourceLabels{}, TableDataLabels{}, metrics),
            clock);
      });

  auto mock_metric_execute_query = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric_execute_query, PreCall).Times(2);
  EXPECT_CALL(*mock_metric_execute_query, PostCall).Times(2);
  EXPECT_CALL(*mock_metric_execute_query, OnDone)
      .WillOnce(
          [](opentelemetry::context::Context const&, OnDoneParams const& p) {
            EXPECT_THAT(p.operation_status, testing_util::IsOk());
          });
  EXPECT_CALL(*mock_metric_execute_query, ElementRequest).Times(3);
  EXPECT_CALL(*mock_metric_execute_query, ElementDelivery).Times(3);

  EXPECT_CALL(*factory, ExecuteQuery).WillOnce([&](auto const&, auto const&) {
    std::vector<std::shared_ptr<Metric const>> metrics;
    metrics.push_back(
        std::make_shared<CloningMetric>(std::move(mock_metric_execute_query)));
    return std::make_shared<OperationContext>(
        CloneMetrics(TableResourceLabels{}, TableDataLabels{}, metrics), clock);
  });
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif
  using google::bigtable::v2::ExecuteQueryRequest;
  using google::bigtable::v2::ExecuteQueryResponse;
  using google::bigtable::v2::PrepareQueryRequest;
  using google::bigtable::v2::PrepareQueryResponse;

  auto constexpr kInitialResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
      columns {
        name: "other_value"
        type { string_type {} }
      }
    }
  )pb";
  PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kInitialResultMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  auto constexpr kRefreshResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  PrepareQueryResponse refresh_pq_response;
  refresh_pq_response.set_prepared_query("test-pq-id-refresh");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kRefreshResultMetadataText, refresh_pq_response.mutable_metadata()));
  *refresh_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, PrepareQuery)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    PrepareQueryRequest const&,
                    bigtable_internal::OperationContext&) {
        return initial_pq_response;
      });
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&, auto, auto,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(refresh_pq_response));
          });
  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](auto, auto const&, ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.prepared_query(), "test-pq-id-initial");
            auto error_stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*error_stream, Read).WillOnce(Return(QueryPlanError()));
            return error_stream;
          })
      .WillOnce(
          [&](auto, auto const&, ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.app_profile_id(), kAppProfile);
            EXPECT_EQ(request.instance_name(),
                      "projects/test-project/instances/test-instance");
            EXPECT_EQ(request.prepared_query(), "test-pq-id-refresh");

            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([&](ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r1", "v1"},
                               std::nullopt, false);
                  return std::nullopt;
                })
                .WillOnce([&](ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r2", "v2"},
                               "sentinel-token", false);
                  return std::nullopt;
                })
                // End of stream
                .WillOnce(Return(google::cloud::Status()));

            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT * FROM the-table");
  bigtable::InstanceResource instance(p, "test-instance");

  auto prepared_query = conn->PrepareQuery({instance, statement});
  ASSERT_STATUS_OK(prepared_query);
  auto bound_query = prepared_query->BindParameters({});
  bigtable::ExecuteQueryParams params{std::move(bound_query)};

  auto row_stream = conn->ExecuteQuery(std::move(params));

  std::vector<StatusOr<bigtable::QueryRow>> rows;
  for (auto const& row : row_stream) {
    ASSERT_STATUS_OK(row);
    rows.push_back(row);
  }
  ASSERT_EQ(rows.size(), 2);
  ASSERT_STATUS_OK(rows[0]);
  auto const& row1 = *rows[0];
  EXPECT_EQ(row1.columns().at(0), "row_key");
  EXPECT_EQ(row1.columns().at(1), "value");
  EXPECT_THAT(row1.values().at(0).get<std::string>(), IsOkAndHolds("r1"));
  EXPECT_THAT(row1.values().at(1).get<std::string>(), IsOkAndHolds("v1"));
  auto const& row2 = *rows[1];
  EXPECT_THAT(row2.values().at(0).get<std::string>(), IsOkAndHolds("r2"));
  EXPECT_THAT(row2.values().at(1).get<std::string>(), IsOkAndHolds("v2"));
}

TEST_F(DataConnectionTest,
       AsyncPrepareAndExecuteQuerySuccessWithQueryPlanRefresh) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<MockOperationContextFactory>();

  auto mock_metric_prepared_query_initial = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric_prepared_query_initial, PreCall).Times(1);
  EXPECT_CALL(*mock_metric_prepared_query_initial, PostCall).Times(1);
  EXPECT_CALL(*mock_metric_prepared_query_initial, OnDone).Times(1);
  auto mock_metric_prepared_query_refresh = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric_prepared_query_refresh, PreCall).Times(1);
  EXPECT_CALL(*mock_metric_prepared_query_refresh, PostCall).Times(1);
  EXPECT_CALL(*mock_metric_prepared_query_refresh, OnDone).Times(1);

  EXPECT_CALL(*factory, PrepareQuery)
      .WillOnce([&](auto const&, auto const&) {
        std::vector<std::shared_ptr<Metric const>> metrics;
        metrics.push_back(std::make_shared<CloningMetric>(
            std::move(mock_metric_prepared_query_initial)));
        return std::make_shared<OperationContext>(
            CloneMetrics(TableResourceLabels{}, TableDataLabels{}, metrics),
            clock);
      })
      .WillOnce([&](auto const&, auto const&) {
        std::vector<std::shared_ptr<Metric const>> metrics;
        metrics.push_back(std::make_shared<CloningMetric>(
            std::move(mock_metric_prepared_query_refresh)));
        return std::make_shared<OperationContext>(
            CloneMetrics(TableResourceLabels{}, TableDataLabels{}, metrics),
            clock);
      });

  auto mock_metric_execute_query = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric_execute_query, PreCall).Times(2);
  EXPECT_CALL(*mock_metric_execute_query, PostCall).Times(2);
  EXPECT_CALL(*mock_metric_execute_query, OnDone)
      .WillOnce(
          [](opentelemetry::context::Context const&, OnDoneParams const& p) {
            EXPECT_THAT(p.operation_status, testing_util::IsOk());
          });
  EXPECT_CALL(*mock_metric_execute_query, ElementRequest).Times(3);
  EXPECT_CALL(*mock_metric_execute_query, ElementDelivery).Times(3);

  EXPECT_CALL(*factory, ExecuteQuery).WillOnce([&](auto const&, auto const&) {
    std::vector<std::shared_ptr<Metric const>> metrics;
    metrics.push_back(
        std::make_shared<CloningMetric>(std::move(mock_metric_execute_query)));
    return std::make_shared<OperationContext>(
        CloneMetrics(TableResourceLabels{}, TableDataLabels{}, metrics), clock);
  });
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif
  using google::bigtable::v2::ExecuteQueryRequest;
  using google::bigtable::v2::ExecuteQueryResponse;
  using google::bigtable::v2::PrepareQueryRequest;
  using google::bigtable::v2::PrepareQueryResponse;

  auto constexpr kInitialResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
      columns {
        name: "other_value"
        type { string_type {} }
      }
    }
  )pb";
  PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kInitialResultMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  auto constexpr kRefreshResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  PrepareQueryResponse refresh_pq_response;
  refresh_pq_response.set_prepared_query("test-pq-id-refresh");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kRefreshResultMetadataText, refresh_pq_response.mutable_metadata()));
  *refresh_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&, auto, auto, PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(initial_pq_response));
          })
      .WillOnce(
          [&](CompletionQueue const&, auto, auto, PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(refresh_pq_response));
          });
  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](auto, auto const&, ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.prepared_query(), "test-pq-id-initial");
            auto error_stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*error_stream, Read).WillOnce(Return(QueryPlanError()));
            return error_stream;
          })
      .WillOnce(
          [&](auto, auto const&, ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.app_profile_id(), kAppProfile);
            EXPECT_EQ(request.instance_name(),
                      "projects/test-project/instances/test-instance");
            EXPECT_EQ(request.prepared_query(), "test-pq-id-refresh");

            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([&](ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r1", "v1"},
                               std::nullopt, false);
                  return std::nullopt;
                })
                .WillOnce([&](ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r2", "v2"},
                               "sentinel-token", false);
                  return std::nullopt;
                })
                // End of stream
                .WillOnce(Return(google::cloud::Status()));

            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT * FROM the-table");
  bigtable::InstanceResource instance(p, "test-instance");

  auto prepared_query = conn->AsyncPrepareQuery({instance, statement}).get();
  ASSERT_STATUS_OK(prepared_query);
  auto bound_query = prepared_query->BindParameters({});
  bigtable::ExecuteQueryParams params{std::move(bound_query)};

  auto row_stream = conn->ExecuteQuery(std::move(params));

  std::vector<StatusOr<bigtable::QueryRow>> rows;
  for (auto const& row : row_stream) {
    ASSERT_STATUS_OK(row);
    rows.push_back(row);
  }
  ASSERT_EQ(rows.size(), 2);
  ASSERT_STATUS_OK(rows[0]);
  auto const& row1 = *rows[0];
  EXPECT_EQ(row1.columns().at(0), "row_key");
  EXPECT_EQ(row1.columns().at(1), "value");
  EXPECT_THAT(row1.values().at(0).get<std::string>(), IsOkAndHolds("r1"));
  EXPECT_THAT(row1.values().at(1).get<std::string>(), IsOkAndHolds("v1"));
  auto const& row2 = *rows[1];
  EXPECT_THAT(row2.values().at(0).get<std::string>(), IsOkAndHolds("r2"));
  EXPECT_THAT(row2.values().at(1).get<std::string>(), IsOkAndHolds("v2"));
}

TEST_F(DataConnectionTest, ExecuteQueryFailureWithSchemaChange) {
  auto factory = std::make_unique<SimpleOperationContextFactory>();

  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });
  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse pq_response;
  pq_response.set_prepared_query("test-pq-id-54321");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, pq_response.mutable_metadata()));
  *pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));
  v2::ExecuteQueryResponse eq_response;
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, eq_response.mutable_metadata()));

  auto refresh_fn = []() {
    return make_ready_future(
        StatusOr<google::bigtable::v2::PrepareQueryResponse>(
            Status{StatusCode::kUnimplemented, "not implemented"}));
  };
  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](auto, auto const&,
              google::bigtable::v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.app_profile_id(), kAppProfile);
            EXPECT_EQ(request.instance_name(),
                      "projects/test-project/instances/test-instance");
            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([&](google::bigtable::v2::ExecuteQueryResponse* r) {
                  *r = eq_response;
                  return std::nullopt;
                });
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT * FROM the-table");
  bigtable::InstanceResource instance(p, "test-instance");
  auto query_plan =
      QueryPlan::Create(CompletionQueue(fake_cq_impl), std::move(pq_response),
                        std::move(refresh_fn));
  auto prepared_query =
      bigtable::PreparedQuery(instance, statement, std::move(query_plan));
  auto bq = prepared_query.BindParameters({});
  bigtable::ExecuteQueryParams params{std::move(bq)};
  auto row_stream = conn->ExecuteQuery(std::move(params));
  for (auto const& row : row_stream) {
    EXPECT_THAT(
        row,
        StatusIs(
            StatusCode::kInternal,
            HasSubstr("Expected results response, but received: METADATA")));
  }
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest,
       ExecuteQueryInitialQueryPlanRefreshFailureDoesNotCallOnDone) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone).Times(0);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ExecuteQuery).Times(0);
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto refresh_fn = []() {
    return make_ready_future(
        StatusOr<v2::PrepareQueryResponse>(PermanentError()));
  };
  auto query_plan = QueryPlan::Create(CompletionQueue(fake_cq_impl),
                                      TransientError(), std::move(refresh_fn));

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT key, val FROM t");
  bigtable::InstanceResource instance(p, "test-instance");
  bigtable::PreparedQuery pq(instance, statement, std::move(query_plan));
  auto bq = pq.BindParameters({});

  {
    auto row_stream = conn->ExecuteQuery({std::move(bq)});
    int row_count = 0;
    for (auto const& row : row_stream) {
      ++row_count;
      EXPECT_THAT(row, StatusIs(StatusCode::kPermissionDenied));
    }
    EXPECT_EQ(row_count, 1);
  }
}

TEST_F(DataConnectionTest,
       ExecuteQueryPlanExpiredThenRefreshFailureCallsOnDoneOnce) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(1);
  EXPECT_CALL(*mock_metric, PostCall).Times(1);
  EXPECT_CALL(*mock_metric, OnDone)
      .WillOnce(
          [](opentelemetry::context::Context const&, OnDoneParams const& p) {
            EXPECT_THAT(p.operation_status,
                        StatusIs(StatusCode::kPermissionDenied));
          });
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  auto refresh_fn = []() {
    return make_ready_future(
        StatusOr<v2::PrepareQueryResponse>(PermanentError()));
  };
  auto query_plan =
      QueryPlan::Create(CompletionQueue(fake_cq_impl),
                        std::move(initial_pq_response), std::move(refresh_fn));

  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](auto, auto const&, v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.prepared_query(), "test-pq-id-initial");
            auto error_stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*error_stream, Read).WillOnce(Return(QueryPlanError()));
            return error_stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT key, val FROM t");
  bigtable::InstanceResource instance(p, "test-instance");
  bigtable::PreparedQuery pq(instance, statement, std::move(query_plan));
  auto bq = pq.BindParameters({});

  {
    auto row_stream = conn->ExecuteQuery({std::move(bq)});
    int row_count = 0;
    for (auto const& row : row_stream) {
      ++row_count;
      EXPECT_THAT(row, StatusIs(StatusCode::kPermissionDenied));
    }
    EXPECT_EQ(row_count, 1);
  }
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, ExecuteQueryUnconsumedRowStreamDoesNotCallOnDone) {
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
  auto mock_metric = std::make_unique<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall).Times(0);
  EXPECT_CALL(*mock_metric, PostCall).Times(0);
  EXPECT_CALL(*mock_metric, OnDone).Times(0);
  EXPECT_CALL(*mock_metric, ElementRequest).Times(0);
  EXPECT_CALL(*mock_metric, ElementDelivery).Times(0);
  auto fake_metric = std::make_shared<CloningMetric>(std::move(mock_metric));
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  auto factory = std::make_unique<FakeOperationContextFactory>(
      TableResourceLabels{}, TableDataLabels{}, fake_metric, clock);
#else
  auto factory = std::make_unique<SimpleOperationContextFactory>();
#endif

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ExecuteQuery).Times(0);
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  v2::PrepareQueryResponse pq_response;
  pq_response.set_prepared_query("test-pq-id");
  *pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));
  auto refresh_fn = []() {
    return make_ready_future(
        StatusOr<v2::PrepareQueryResponse>(PermanentError()));
  };
  auto query_plan =
      QueryPlan::Create(CompletionQueue(fake_cq_impl), std::move(pq_response),
                        std::move(refresh_fn));

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT key, val FROM t");
  bigtable::InstanceResource instance(p, "test-instance");
  bigtable::PreparedQuery pq(instance, statement, std::move(query_plan));
  auto bq = pq.BindParameters({});

  {
    auto row_stream = conn->ExecuteQuery({std::move(bq)});
    (void)row_stream;
  }
  fake_cq_impl->SimulateCompletion(false);
}

#if !defined(_WIN32) && !defined(__MACH__)
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
TEST_F(DataConnectionTest,
       ExecuteQueryApplicationBlockingLatencyWithQueryPlanRefresh) {
  auto app_histogram = std::make_unique<testing_util::MockHistogram<double>>();
  EXPECT_CALL(
      *app_histogram,
      Record(::testing::A<double>(),
             ::testing::A<opentelemetry::common::KeyValueIterable const&>(),
             ::testing::A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 11.0);
      })
      .WillOnce([](double value, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 17.0);
      });

  auto op_histogram = std::make_unique<testing_util::MockHistogram<double>>();
  EXPECT_CALL(
      *op_histogram,
      Record(::testing::A<double>(),
             ::testing::A<opentelemetry::common::KeyValueIterable const&>(),
             ::testing::A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {
        EXPECT_DOUBLE_EQ(value, 28.0);
      });

  opentelemetry::nostd::shared_ptr<testing_util::MockMeter> mock_meter =
      std::make_shared<testing_util::MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(app_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("application_latencies"));
        return std::move(mock);
      })
      .WillOnce([mock = std::move(op_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("operation_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<testing_util::MockMeterProvider>
      mock_provider = std::make_shared<testing_util::MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .Times(2)
      .WillRepeatedly(
          [&](opentelemetry::nostd::string_view,
              opentelemetry::nostd::string_view,
              opentelemetry::nostd::string_view,
              opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .Times(2)
      .WillRepeatedly([&](opentelemetry::nostd::string_view,
                          opentelemetry::nostd::string_view,
                          opentelemetry::nostd::string_view) mutable {
#endif
            return mock_meter;
          });

  auto app_metric =
      std::make_shared<ApplicationBlockingLatency>("scope", mock_provider);
  auto op_metric = std::make_shared<OperationLatency>("scope", mock_provider);
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  clock->SetTime(std::chrono::steady_clock::time_point{} +
                 std::chrono::hours(24));

  auto factory = std::make_unique<MockOperationContextFactory>();
  EXPECT_CALL(*factory, ExecuteQuery).WillOnce([&](auto const&, auto const&) {
    std::vector<std::shared_ptr<Metric const>> metrics{app_metric, op_metric};
    return std::make_shared<OperationContext>(
        CloneMetrics(
            TableResourceLabels{"p", "i", "", "", ""},
            TableDataLabels{"ExecuteQuery", "true", "c", "u", kAppProfile, ""},
            metrics),
        clock);
  });

  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  v2::PrepareQueryResponse refresh_pq_response;
  refresh_pq_response.set_prepared_query("test-pq-id-refresh");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, refresh_pq_response.mutable_metadata()));
  *refresh_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto refresh_fn = [&]() {
    return make_ready_future(make_status_or(refresh_pq_response));
  };

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](auto, auto const&, v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.prepared_query(), "test-pq-id-initial");
            auto error_stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*error_stream, Read).WillOnce(Return(QueryPlanError()));
            return error_stream;
          })
      .WillOnce(
          [&](auto, auto const&, v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.prepared_query(), "test-pq-id-refresh");
            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce([&](v2::ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r1", "v1"}, "token-1",
                               false);
                  return std::nullopt;
                })
                .WillOnce([&](v2::ExecuteQueryResponse* r) {
                  MakeResponse(*r->mutable_results(), {"r2", "v2"},
                               "sentinel-token", false);
                  return std::nullopt;
                })
                .WillOnce(Return(google::cloud::Status()));
            return stream;
          });

  auto conn = TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(CallOptions());
  Project p("test-project");
  bigtable::SqlStatement statement("SELECT * FROM the-table");
  bigtable::InstanceResource instance(p, "test-instance");
  auto query_plan =
      QueryPlan::Create(CompletionQueue(fake_cq_impl),
                        std::move(initial_pq_response), std::move(refresh_fn));
  bigtable::PreparedQuery prepared_query(instance, statement,
                                         std::move(query_plan));
  auto bq = prepared_query.BindParameters({});

  {
    auto row_stream = conn->ExecuteQuery({std::move(bq)});
    std::vector<std::chrono::milliseconds> user_blocking_times{
        std::chrono::milliseconds(11), std::chrono::milliseconds(17)};
    std::size_t idx = 0;
    for (auto const& row : row_stream) {
      ASSERT_STATUS_OK(row);
      clock->AdvanceTime(user_blocking_times.at(idx++));
    }
    EXPECT_EQ(idx, std::size_t{2});
  }
  fake_cq_impl->SimulateCompletion(false);
}
#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#endif  // !defined(_WIN32) && !defined(__MACH__)

TEST_F(DataConnectionTest, PrepareQueryFailsOnInvalidType) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  v2::PrepareQueryResponse pq_response;
  pq_response.set_prepared_query("test-pq-id-54321");
  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "test"
        type { string_type {} }
      }
      columns {
        name: "invalid"
        type {}
      }
    }
  )pb";
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, pq_response.mutable_metadata()));
  *pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  EXPECT_CALL(*mock, PrepareQuery)
      .WillOnce(
          [&](grpc::ClientContext&, Options const&,
              v2::PrepareQueryRequest const&,
              bigtable_internal::OperationContext&) { return pq_response; });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  auto params = bigtable::PrepareQueryParams{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};
  auto prepared_query = conn->PrepareQuery(params);
  EXPECT_THAT(prepared_query,
              StatusIs(StatusCode::kInternal, "Column type cannot be empty"));

  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, AsyncPrepareQueryFailsOnInvalidType) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  v2::PrepareQueryResponse pq_response;
  pq_response.set_prepared_query("test-pq-id-54321");
  auto constexpr kResultMetadataText = R"pb(
    proto_schema {
      columns {
        name: "test"
        type { string_type {} }
      }
      columns {
        name: "invalid"
        type {}
      }
    }
  )pb";
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, pq_response.mutable_metadata()));
  *pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&, auto, auto,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(pq_response));
          });

  auto conn = TestConnection(std::move(mock));
  internal::OptionsSpan span(CallOptions());
  auto params = bigtable::PrepareQueryParams{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};
  auto prepared_query = conn->AsyncPrepareQuery(params).get();
  EXPECT_THAT(prepared_query,
              StatusIs(StatusCode::kInternal, "Column type cannot be empty"));

  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest,
       PrepareQueryExpiredRefreshDoesNotDeadlockDefaultBackgroundThreads) {
  char constexpr kResultMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::milliseconds(500));

  v2::PrepareQueryResponse refresh_pq_response;
  refresh_pq_response.set_prepared_query("test-pq-id-refresh");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, refresh_pq_response.mutable_metadata()));
  *refresh_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::hours(1));

  std::promise<void> refresh_done;
  std::future<void> refresh_done_future = refresh_done.get_future();
  std::atomic<bool> notified{false};

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, PrepareQuery)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::PrepareQueryRequest const&,
                    bigtable_internal::OperationContext&) {
        return initial_pq_response;
      });
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue& cq, std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions options,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.instance_name(),
                      "projects/test-project/instances/test-instance");
            EXPECT_EQ(request.app_profile_id(), kAppProfile);
            auto p =
                std::make_shared<promise<StatusOr<v2::PrepareQueryResponse>>>();
            future<StatusOr<v2::PrepareQueryResponse>> f = p->get_future();
            cq.RunAsync([p, options = std::move(options), refresh_pq_response,
                         &refresh_done, &notified]() mutable {
              internal::OptionsSpan span(std::move(options));
              p->set_value(std::move(refresh_pq_response));
              if (!notified.exchange(true)) refresh_done.set_value();
            });
            return f;
          });
  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](std::shared_ptr<grpc::ClientContext> const&, Options const&,
              v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.prepared_query(), "test-pq-id-refresh");
            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce(Return(google::cloud::Status{}));
            return stream;
          });
  EXPECT_CALL(*mock, AsyncMutateRow)
      .WillOnce(
          [](CompletionQueue& cq, std::shared_ptr<grpc::ClientContext> const&,
             google::cloud::internal::ImmutableOptions options,
             v2::MutateRowRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto p =
                std::make_shared<promise<StatusOr<v2::MutateRowResponse>>>();
            future<StatusOr<v2::MutateRowResponse>> f = p->get_future();
            cq.RunAsync([p, options = std::move(options)]() mutable {
              internal::OptionsSpan span(std::move(options));
              p->set_value(v2::MutateRowResponse{});
            });
            return f;
          });

  {
    std::unique_ptr<BackgroundThreads> background =
        internal::MakeBackgroundThreadsFactory(
            bigtable::internal::DefaultDataOptions(Options{}))();
    std::shared_ptr<bigtable::DataConnection> conn =
        TestConnection(std::move(background), std::move(mock),
                       std::make_unique<SimpleOperationContextFactory>());
    internal::OptionsSpan span(CallOptions());

    bigtable::InstanceResource instance(Project("test-project"),
                                        "test-instance");
    bigtable::SqlStatement statement("SELECT * FROM the-table");
    StatusOr<bigtable::PreparedQuery> prepared_query =
        conn->PrepareQuery({instance, statement});
    ASSERT_STATUS_OK(prepared_query);

    ASSERT_EQ(refresh_done_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);

    bigtable::RowStream row_stream =
        conn->ExecuteQuery({prepared_query->BindParameters({})});
    for (StatusOr<bigtable::QueryRow> const& row : row_stream) {
      ASSERT_STATUS_OK(row);
    }

    future<Status> apply_status =
        conn->AsyncApply(kTableName, IdempotentMutation("row"));
    ASSERT_STATUS_OK(apply_status.get());
  }
}

TEST_F(DataConnectionTest,
       AsyncPrepareQueryExpiredRefreshDoesNotDeadlockDefaultBackgroundThreads) {
  char constexpr kResultMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
      columns {
        name: "value"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::milliseconds(500));

  v2::PrepareQueryResponse refresh_pq_response;
  refresh_pq_response.set_prepared_query("test-pq-id-refresh");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kResultMetadataText, refresh_pq_response.mutable_metadata()));
  *refresh_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::hours(1));

  std::promise<void> refresh_done;
  std::future<void> refresh_done_future = refresh_done.get_future();
  std::atomic<bool> notified{false};

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue& cq, std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions options,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.instance_name(),
                      "projects/test-project/instances/test-instance");
            EXPECT_EQ(request.app_profile_id(), kAppProfile);
            auto p =
                std::make_shared<promise<StatusOr<v2::PrepareQueryResponse>>>();
            future<StatusOr<v2::PrepareQueryResponse>> f = p->get_future();
            cq.RunAsync([p, options = std::move(options),
                         initial_pq_response]() mutable {
              internal::OptionsSpan span(std::move(options));
              p->set_value(std::move(initial_pq_response));
            });
            return f;
          })
      .WillOnce(
          [&](CompletionQueue& cq, std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions options,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.instance_name(),
                      "projects/test-project/instances/test-instance");
            EXPECT_EQ(request.app_profile_id(), kAppProfile);
            auto p =
                std::make_shared<promise<StatusOr<v2::PrepareQueryResponse>>>();
            future<StatusOr<v2::PrepareQueryResponse>> f = p->get_future();
            cq.RunAsync([p, options = std::move(options), refresh_pq_response,
                         &refresh_done, &notified]() mutable {
              internal::OptionsSpan span(std::move(options));
              p->set_value(std::move(refresh_pq_response));
              if (!notified.exchange(true)) refresh_done.set_value();
            });
            return f;
          });
  EXPECT_CALL(*mock, ExecuteQuery)
      .WillOnce(
          [&](std::shared_ptr<grpc::ClientContext> const&, Options const&,
              v2::ExecuteQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(request.prepared_query(), "test-pq-id-refresh");
            auto stream = std::make_unique<MockExecuteQueryStream>();
            EXPECT_CALL(*stream, Read)
                .WillOnce(Return(google::cloud::Status{}));
            return stream;
          });
  EXPECT_CALL(*mock, AsyncMutateRow)
      .WillOnce(
          [](CompletionQueue& cq, std::shared_ptr<grpc::ClientContext> const&,
             google::cloud::internal::ImmutableOptions options,
             v2::MutateRowRequest const&,
             std::shared_ptr<bigtable_internal::OperationContext> const&) {
            auto p =
                std::make_shared<promise<StatusOr<v2::MutateRowResponse>>>();
            future<StatusOr<v2::MutateRowResponse>> f = p->get_future();
            cq.RunAsync([p, options = std::move(options)]() mutable {
              internal::OptionsSpan span(std::move(options));
              p->set_value(v2::MutateRowResponse{});
            });
            return f;
          });

  {
    std::unique_ptr<BackgroundThreads> background =
        internal::MakeBackgroundThreadsFactory(
            bigtable::internal::DefaultDataOptions(Options{}))();
    std::shared_ptr<bigtable::DataConnection> conn =
        TestConnection(std::move(background), std::move(mock),
                       std::make_unique<SimpleOperationContextFactory>());
    internal::OptionsSpan span(CallOptions());

    bigtable::InstanceResource instance(Project("test-project"),
                                        "test-instance");
    bigtable::SqlStatement statement("SELECT * FROM the-table");
    StatusOr<bigtable::PreparedQuery> prepared_query =
        conn->AsyncPrepareQuery({instance, statement}).get();
    ASSERT_STATUS_OK(prepared_query);

    ASSERT_EQ(refresh_done_future.wait_for(std::chrono::seconds(5)),
              std::future_status::ready);

    bigtable::RowStream row_stream =
        conn->ExecuteQuery({prepared_query->BindParameters({})});
    for (StatusOr<bigtable::QueryRow> const& row : row_stream) {
      ASSERT_STATUS_OK(row);
    }

    future<Status> apply_status =
        conn->AsyncApply(kTableName, IdempotentMutation("row"));
    ASSERT_STATUS_OK(apply_status.get());
  }
}

TEST_F(DataConnectionTest, PrepareQueryFailsOnEmptyColumns) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  v2::PrepareQueryResponse pq_response;
  pq_response.set_prepared_query("test-pq-id-empty");
  *pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  EXPECT_CALL(*mock, PrepareQuery)
      .WillOnce(
          [&](grpc::ClientContext&, Options const&,
              v2::PrepareQueryRequest const&,
              bigtable_internal::OperationContext&) { return pq_response; });

  std::shared_ptr<bigtable::DataConnection> conn =
      TestConnection(std::move(mock_bg), std::move(mock),
                     std::make_unique<SimpleOperationContextFactory>());
  internal::OptionsSpan span(CallOptions());
  bigtable::PrepareQueryParams params{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};
  StatusOr<bigtable::PreparedQuery> prepared_query = conn->PrepareQuery(params);
  EXPECT_THAT(prepared_query,
              StatusIs(StatusCode::kInternal,
                       "ResultSetMetadata columns cannot be empty"));
}

TEST_F(DataConnectionTest, AsyncPrepareQueryFailsOnEmptyColumns) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  v2::PrepareQueryResponse pq_response;
  pq_response.set_prepared_query("test-pq-id-empty");
  *pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(3600));

  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(pq_response));
          });

  std::shared_ptr<bigtable::DataConnection> conn =
      TestConnection(std::move(mock_bg), std::move(mock),
                     std::make_unique<SimpleOperationContextFactory>());
  internal::OptionsSpan span(CallOptions());
  bigtable::PrepareQueryParams params{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};
  StatusOr<bigtable::PreparedQuery> prepared_query =
      conn->AsyncPrepareQuery(params).get();
  EXPECT_THAT(prepared_query,
              StatusIs(StatusCode::kInternal,
                       "ResultSetMetadata columns cannot be empty"));
}

TEST_F(DataConnectionTest,
       AsyncPrepareQueryBackgroundTimerRefreshWithoutActiveOptionsSpan) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  char constexpr kValidMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kValidMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(10));

  v2::PrepareQueryResponse refresh_pq_response_1 = initial_pq_response;
  refresh_pq_response_1.set_prepared_query("test-pq-id-refresh-1");
  v2::PrepareQueryResponse refresh_pq_response_2 = initial_pq_response;
  refresh_pq_response_2.set_prepared_query("test-pq-id-refresh-2");

  promise<StatusOr<v2::PrepareQueryResponse>> initial_promise;
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ("projects/the-project/instances/the-instance",
                      request.instance_name());
            EXPECT_EQ("SELECT * FROM the-table", request.query());
            return initial_promise.get_future();
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            EXPECT_EQ("projects/the-project/instances/the-instance",
                      request.instance_name());
            EXPECT_EQ("SELECT * FROM the-table", request.query());
            return make_ready_future(make_status_or(refresh_pq_response_1));
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return make_ready_future(make_status_or(refresh_pq_response_2));
          });

  std::shared_ptr<bigtable::DataConnection> conn =
      TestConnection(std::move(mock_bg), std::move(mock),
                     std::make_unique<SimpleOperationContextFactory>());
  bigtable::PrepareQueryParams params{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};

  future<StatusOr<bigtable::PreparedQuery>> pq_future = [&] {
    internal::OptionsSpan span(CallOptions());
    return conn->AsyncPrepareQuery(params);
  }();

  // Verify the caller's OptionsSpan has been destroyed before the async
  // continuation and background refresh timers run.
  ASSERT_FALSE(internal::CurrentOptions().has<AppProfileIdOption>());
  ASSERT_FALSE(internal::CurrentOptions()
                   .has<bigtable::experimental::
                            QueryPlanRefreshFunctionRetryPolicyOption>());

  initial_promise.set_value(initial_pq_response);
  StatusOr<bigtable::PreparedQuery> prepared_query = pq_future.get();
  ASSERT_STATUS_OK(prepared_query);
  ASSERT_STATUS_OK(prepared_query->response());
  EXPECT_EQ(prepared_query->response()->prepared_query(), "test-pq-id-initial");

  // Trigger two consecutive background timer refreshes without an active
  // OptionsSpan to ensure captured options remain valid across refreshes.
  ASSERT_EQ(fake_cq_impl->size(), 1);
  fake_cq_impl->SimulateCompletion(true);
  ASSERT_STATUS_OK(prepared_query->response());
  EXPECT_EQ(prepared_query->response()->prepared_query(),
            "test-pq-id-refresh-1");

  ASSERT_EQ(fake_cq_impl->size(), 1);
  fake_cq_impl->SimulateCompletion(true);
  ASSERT_STATUS_OK(prepared_query->response());
  EXPECT_EQ(prepared_query->response()->prepared_query(),
            "test-pq-id-refresh-2");

  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest,
       PrepareQueryResponseRefreshWithoutActiveOptionsSpan) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  char constexpr kValidMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kValidMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(10));

  v2::PrepareQueryResponse refresh_pq_response_1 = initial_pq_response;
  refresh_pq_response_1.set_prepared_query("test-pq-id-refresh-1");
  v2::PrepareQueryResponse refresh_pq_response_2 = initial_pq_response;
  refresh_pq_response_2.set_prepared_query("test-pq-id-refresh-2");

  EXPECT_CALL(*mock, PrepareQuery)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::PrepareQueryRequest const& request,
                    bigtable_internal::OperationContext&) {
        EXPECT_EQ(kAppProfile, request.app_profile_id());
        return initial_pq_response;
      });
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return make_ready_future<StatusOr<v2::PrepareQueryResponse>>(
                PermanentError());
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return make_ready_future(make_status_or(refresh_pq_response_1));
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return make_ready_future<StatusOr<v2::PrepareQueryResponse>>(
                PermanentError());
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return make_ready_future(make_status_or(refresh_pq_response_2));
          });

  std::shared_ptr<bigtable::DataConnection> conn =
      TestConnection(std::move(mock_bg), std::move(mock),
                     std::make_unique<SimpleOperationContextFactory>());
  bigtable::PrepareQueryParams params{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};

  StatusOr<bigtable::PreparedQuery> prepared_query = [&] {
    internal::OptionsSpan span(CallOptions());
    return conn->PrepareQuery(params);
  }();
  ASSERT_STATUS_OK(prepared_query);
  ASSERT_FALSE(internal::CurrentOptions().has<AppProfileIdOption>());

  // Simulate failed background timer refresh so QueryPlan enters kBegin.
  ASSERT_EQ(fake_cq_impl->size(), 1);
  fake_cq_impl->SimulateCompletion(true);
  EXPECT_EQ(fake_cq_impl->size(), 0);

  // PreparedQuery::response() triggers refresh without an active OptionsSpan
  // on the caller thread.
  StatusOr<v2::PrepareQueryResponse> pq_resp = prepared_query->response();
  ASSERT_STATUS_OK(pq_resp);
  EXPECT_EQ(pq_resp->prepared_query(), "test-pq-id-refresh-1");

  // Repeat for BoundQuery::response() without an active OptionsSpan.
  bigtable::BoundQuery bound_query = prepared_query->BindParameters({});
  ASSERT_EQ(fake_cq_impl->size(), 1);
  fake_cq_impl->SimulateCompletion(true);
  EXPECT_EQ(fake_cq_impl->size(), 0);

  StatusOr<v2::PrepareQueryResponse> bq_resp = bound_query.response();
  ASSERT_STATUS_OK(bq_resp);
  EXPECT_EQ(bq_resp->prepared_query(), "test-pq-id-refresh-2");

  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, ClientAsyncPrepareQueryAndResponseRefreshEndToEnd) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  char constexpr kValidMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("client-pq-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kValidMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(10));

  v2::PrepareQueryResponse timer_refreshed_response = initial_pq_response;
  timer_refreshed_response.set_prepared_query("client-pq-timer-refresh");
  v2::PrepareQueryResponse manual_refreshed_response = initial_pq_response;
  manual_refreshed_response.set_prepared_query("client-pq-response-refresh");

  promise<StatusOr<v2::PrepareQueryResponse>> initial_promise;
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return initial_promise.get_future();
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return make_ready_future(make_status_or(timer_refreshed_response));
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return make_ready_future<StatusOr<v2::PrepareQueryResponse>>(
                PermanentError());
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const& request,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            EXPECT_EQ(kAppProfile, request.app_profile_id());
            return make_ready_future(make_status_or(manual_refreshed_response));
          });

  auto conn = std::make_shared<DataConnectionImpl>(
      std::move(mock_bg), std::move(mock),
      std::make_unique<SimpleOperationContextFactory>(),
      std::make_shared<NoopMutateRowsLimiter>(), CallOptions());
  bigtable::Client client(std::move(conn));

  bigtable::InstanceResource instance(google::cloud::Project("the-project"),
                                      "the-instance");
  bigtable::SqlStatement statement("SELECT * FROM the-table");

  // Client::AsyncPrepareQuery destroys its stack-local OptionsSpan before
  // returning pq_future.
  future<StatusOr<bigtable::PreparedQuery>> pq_future =
      client.AsyncPrepareQuery(instance, statement);
  initial_promise.set_value(initial_pq_response);
  StatusOr<bigtable::PreparedQuery> prepared_query = pq_future.get();
  ASSERT_STATUS_OK(prepared_query);

  // Fire background refresh timer (~9s after PrepareQuery in production).
  ASSERT_EQ(fake_cq_impl->size(), 1);
  fake_cq_impl->SimulateCompletion(true);
  ASSERT_STATUS_OK(prepared_query->response());
  EXPECT_EQ(prepared_query->response()->prepared_query(),
            "client-pq-timer-refresh");

  // Fail next background refresh and verify BoundQuery::response() refreshes.
  bigtable::BoundQuery bound_query = prepared_query->BindParameters({});
  ASSERT_EQ(fake_cq_impl->size(), 1);
  fake_cq_impl->SimulateCompletion(true);
  StatusOr<v2::PrepareQueryResponse> bq_resp = bound_query.response();
  ASSERT_STATUS_OK(bq_resp);
  EXPECT_EQ(bq_resp->prepared_query(), "client-pq-response-refresh");

  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest, PrepareQueryRefreshFailsOnInvalidMetadata) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  char constexpr kValidMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kValidMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(10));

  v2::PrepareQueryResponse empty_columns_response;
  empty_columns_response.set_prepared_query("test-pq-id-empty-cols");

  v2::PrepareQueryResponse empty_type_response;
  empty_type_response.set_prepared_query("test-pq-id-empty-type");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      R"pb(
        proto_schema {
          columns {
            name: "invalid"
            type {}
          }
        }
      )pb",
      empty_type_response.mutable_metadata()));

  EXPECT_CALL(*mock, PrepareQuery)
      .WillOnce([&](grpc::ClientContext&, Options const&,
                    v2::PrepareQueryRequest const&,
                    bigtable_internal::OperationContext&) {
        return initial_pq_response;
      });
  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(empty_columns_response));
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(empty_columns_response));
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(empty_type_response));
          });

  std::shared_ptr<bigtable::DataConnection> conn =
      TestConnection(std::move(mock_bg), std::move(mock),
                     std::make_unique<SimpleOperationContextFactory>());
  bigtable::PrepareQueryParams params{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};

  StatusOr<bigtable::PreparedQuery> prepared_query = [&] {
    internal::OptionsSpan span(CallOptions());
    return conn->PrepareQuery(params);
  }();
  ASSERT_STATUS_OK(prepared_query);

  ASSERT_EQ(fake_cq_impl->size(), 1);
  fake_cq_impl->SimulateCompletion(true);
  EXPECT_THAT(prepared_query->response(),
              StatusIs(StatusCode::kInternal,
                       "ResultSetMetadata columns cannot be empty"));
  EXPECT_THAT(prepared_query->response(),
              StatusIs(StatusCode::kInternal, "Column type cannot be empty"));
}

TEST_F(DataConnectionTest, AsyncPrepareQueryRefreshFailsOnInvalidMetadata) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  char constexpr kValidMetadataText[] = R"pb(
    proto_schema {
      columns {
        name: "row_key"
        type { string_type {} }
      }
    }
  )pb";
  v2::PrepareQueryResponse initial_pq_response;
  initial_pq_response.set_prepared_query("test-pq-id-initial");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      kValidMetadataText, initial_pq_response.mutable_metadata()));
  *initial_pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
      std::chrono::system_clock::now() + std::chrono::seconds(10));

  v2::PrepareQueryResponse empty_columns_response;
  empty_columns_response.set_prepared_query("test-pq-id-empty-cols");

  v2::PrepareQueryResponse empty_type_response;
  empty_type_response.set_prepared_query("test-pq-id-empty-type");
  ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
      R"pb(
        proto_schema {
          columns {
            name: "invalid"
            type {}
          }
        }
      )pb",
      empty_type_response.mutable_metadata()));

  EXPECT_CALL(*mock, AsyncPrepareQuery)
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(initial_pq_response));
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(empty_columns_response));
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(empty_columns_response));
          })
      .WillOnce(
          [&](CompletionQueue const&,
              std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const&,
              v2::PrepareQueryRequest const&,
              std::shared_ptr<bigtable_internal::OperationContext> const&) {
            return make_ready_future(make_status_or(empty_type_response));
          });

  std::shared_ptr<bigtable::DataConnection> conn =
      TestConnection(std::move(mock_bg), std::move(mock),
                     std::make_unique<SimpleOperationContextFactory>());
  bigtable::PrepareQueryParams params{
      bigtable::InstanceResource(google::cloud::Project("the-project"),
                                 "the-instance"),
      bigtable::SqlStatement("SELECT * FROM the-table")};

  StatusOr<bigtable::PreparedQuery> prepared_query = [&] {
    internal::OptionsSpan span(CallOptions());
    return conn->AsyncPrepareQuery(params).get();
  }();
  ASSERT_STATUS_OK(prepared_query);

  ASSERT_EQ(fake_cq_impl->size(), 1);
  fake_cq_impl->SimulateCompletion(true);
  EXPECT_THAT(prepared_query->response(),
              StatusIs(StatusCode::kInternal,
                       "ResultSetMetadata columns cannot be empty"));
  EXPECT_THAT(prepared_query->response(),
              StatusIs(StatusCode::kInternal, "Column type cannot be empty"));
}

TEST_F(DataConnectionTest,
       EagerClientConfigInitializationForAffinityInstancesAndCleanShutdown) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  v2::ClientConfiguration server_cfg;
  server_cfg.mutable_polling_configuration()
      ->mutable_polling_interval()
      ->set_seconds(180);
  server_cfg.mutable_session_configuration()
      ->mutable_session_diversion_configuration()
      ->mutable_global_diversion()
      ->set_session_load(0.6F);

  bigtable::InstanceResource instance(google::cloud::Project("the-project"),
                                      "the-instance");
  EXPECT_CALL(*mock, AsyncGetClientConfiguration)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const&,
                    google::cloud::internal::ImmutableOptions const&,
                    v2::GetClientConfigurationRequest const& req,
                    std::shared_ptr<OperationContext> const&) {
        EXPECT_EQ(req.instance_name(), instance.FullName());
        EXPECT_EQ(req.app_profile_id(), kAppProfile);
        return make_ready_future(make_status_or(server_cfg));
      });

  Options opts = CallOptions();
  opts.set<InstanceChannelAffinityOption>({instance})
      .set<EnableClientConfigurationManagerOption>(true);

  auto conn = std::make_shared<DataConnectionImpl>(
      std::move(mock_bg), mock,
      std::make_unique<SimpleOperationContextFactory>(),
      std::make_shared<NoopMutateRowsLimiter>(), std::move(opts));

  std::shared_ptr<ClientConfigurationManager> mgr =
      conn->GetClientConfigurationManager(instance.FullName(), kAppProfile);
  ASSERT_NE(mgr, nullptr);
  EXPECT_EQ(mgr->config_seq(), 1);
  EXPECT_FLOAT_EQ(mgr->GetConfig()
                      .session_configuration()
                      .session_diversion_configuration()
                      .global_diversion()
                      .session_load(),
                  0.6F);
  EXPECT_EQ(fake_cq_impl->size(), 1U);

  // Destroying DataConnectionImpl shuts down the ClientConfigurationManager and
  // cancels its periodic poll timer.
  conn.reset();
  EXPECT_TRUE(mgr->IsShutdown());
  fake_cq_impl->SimulateCompletion(false);
}

TEST_F(DataConnectionTest,
       LazyClientConfigInitializationPerInstanceAndAppProfileOnDataOperations) {
  auto mock = std::make_shared<MockBigtableStub>();
  auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
  auto mock_bg = std::make_unique<MockBackgroundThreads>();
  EXPECT_CALL(*mock_bg, cq).WillRepeatedly([&]() {
    return CompletionQueue{fake_cq_impl};
  });

  v2::ClientConfiguration server_cfg;
  server_cfg.set_stop_polling(true);
  server_cfg.mutable_session_configuration()
      ->mutable_session_diversion_configuration()
      ->mutable_global_diversion()
      ->set_session_load(0.35F);

  std::vector<std::pair<std::string, std::string>> polled_targets;
  EXPECT_CALL(*mock, AsyncGetClientConfiguration)
      .Times(2)
      .WillRepeatedly([&](CompletionQueue&,
                          std::shared_ptr<grpc::ClientContext> const&,
                          google::cloud::internal::ImmutableOptions const&,
                          v2::GetClientConfigurationRequest const& req,
                          std::shared_ptr<OperationContext> const&) {
        polled_targets.emplace_back(req.instance_name(), req.app_profile_id());
        return make_ready_future(make_status_or(server_cfg));
      });

  EXPECT_CALL(*mock, MutateRow)
      .Times(3)
      .WillRepeatedly(Return(v2::MutateRowResponse{}));

  Options conn_opts = CallOptions();
  conn_opts.set<EnableClientConfigurationManagerOption>(true);

  auto conn = std::make_shared<DataConnectionImpl>(
      std::move(mock_bg), mock,
      std::make_unique<SimpleOperationContextFactory>(),
      std::make_shared<NoopMutateRowsLimiter>(), conn_opts);

  constexpr char kInstance[] = "projects/the-project/instances/the-instance";
  EXPECT_EQ(conn->GetClientConfigurationManager(kInstance, "profile-a"),
            nullptr);

  // Two Apply calls on profile-a initialize and reuse a single manager.
  {
    internal::OptionsSpan span(
        Options{conn_opts}.set<bigtable::AppProfileIdOption>("profile-a"));
    EXPECT_STATUS_OK(conn->Apply(kTableName, IdempotentMutation("r1")));
    EXPECT_STATUS_OK(conn->Apply(kTableName, IdempotentMutation("r2")));
  }
  // A call on profile-b initializes a second distinct manager.
  {
    internal::OptionsSpan span(
        Options{conn_opts}.set<bigtable::AppProfileIdOption>("profile-b"));
    EXPECT_STATUS_OK(conn->Apply(kTableName, IdempotentMutation("r3")));
  }

  EXPECT_THAT(polled_targets, ElementsAre(Pair(kInstance, "profile-a"),
                                          Pair(kInstance, "profile-b")));
  EXPECT_NE(conn->GetClientConfigurationManager(kInstance, "profile-a"),
            nullptr);
  EXPECT_NE(conn->GetClientConfigurationManager(kInstance, "profile-b"),
            nullptr);
  EXPECT_NE(conn->GetClientConfigurationManager(kInstance, "profile-a"),
            conn->GetClientConfigurationManager(kInstance, "profile-b"));
}

void ExpectDefaultAppProfileRouting(grpc::ClientContext& context,
                                    std::string const& app_profile_id,
                                    std::string const& resource_param) {
  EXPECT_EQ(app_profile_id, "default");
  testing_util::ValidateMetadataFixture fixture;
  std::multimap<std::string, std::string> headers =
      fixture.GetMetadata(context);
  EXPECT_EQ(headers.count("x-goog-request-params"), 1U);
  EXPECT_THAT(
      headers,
      Contains(Pair(
          "x-goog-request-params",
          ::testing::AnyOf(Eq(resource_param + "&app_profile_id=default"),
                           Eq("app_profile_id=default&" + resource_param)))));
}

std::vector<Options> UnsetAndEmptyAppProfileOptions() {
  Options unset = CallOptionsWithoutClientContextSetup();
  unset.unset<AppProfileIdOption>();
  Options empty = CallOptionsWithoutClientContextSetup();
  empty.set<AppProfileIdOption>("");
  return {std::move(unset), std::move(empty)};
}

TEST_F(DataConnectionTest, SyncDataRpcsDefaultEmptyAppProfileId) {
  std::string const table_param =
      "table_name=projects%2Fthe-project%2Finstances%2Fthe-instance"
      "%2Ftables%2Fthe-table";
  for (Options const& options : UnsetAndEmptyAppProfileOptions()) {
    SCOPED_TRACE(options.has<AppProfileIdOption>() ? "empty" : "unset");
    auto mock = std::make_shared<MockBigtableStub>();
    EXPECT_CALL(*mock, MutateRow)
        .WillOnce([&](grpc::ClientContext& context, Options const&,
                      v2::MutateRowRequest const& request, OperationContext&) {
          ExpectDefaultAppProfileRouting(context, request.app_profile_id(),
                                         table_param);
          return PermanentError();
        });
    EXPECT_CALL(*mock, MutateRows)
        .WillOnce([&](std::shared_ptr<grpc::ClientContext> const& context,
                      Options const&, v2::MutateRowsRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          auto stream = std::make_unique<MockMutateRowsStream>();
          EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
          return stream;
        });
    EXPECT_CALL(*mock, ReadRows)
        .Times(2)
        .WillRepeatedly([&](std::shared_ptr<grpc::ClientContext> const& context,
                            Options const&, v2::ReadRowsRequest const& request,
                            std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          auto stream = std::make_unique<MockReadRowsStream>();
          EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
          return stream;
        });
    EXPECT_CALL(*mock, CheckAndMutateRow)
        .WillOnce([&](grpc::ClientContext& context, Options const&,
                      v2::CheckAndMutateRowRequest const& request,
                      OperationContext&) {
          ExpectDefaultAppProfileRouting(context, request.app_profile_id(),
                                         table_param);
          return PermanentError();
        });
    EXPECT_CALL(*mock, SampleRowKeys)
        .WillOnce([&](std::shared_ptr<grpc::ClientContext> const& context,
                      Options const&, v2::SampleRowKeysRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          auto stream = std::make_unique<MockSampleRowKeysStream>();
          EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
          return stream;
        });
    EXPECT_CALL(*mock, ReadModifyWriteRow)
        .WillOnce([&](grpc::ClientContext& context, Options const&,
                      v2::ReadModifyWriteRowRequest const& request,
                      OperationContext&) {
          ExpectDefaultAppProfileRouting(context, request.app_profile_id(),
                                         table_param);
          return PermanentError();
        });

    auto decorated = std::make_shared<BigtableMetadata>(
        std::move(mock), std::multimap<std::string, std::string>{});
    std::shared_ptr<DataConnectionImpl> conn =
        TestConnection(std::move(decorated));
    internal::OptionsSpan span(options);

    EXPECT_THAT(conn->Apply(kTableName, IdempotentMutation("r1")),
                StatusIs(StatusCode::kPermissionDenied));
    EXPECT_EQ(conn->BulkApply(kTableName,
                              bigtable::BulkMutation(IdempotentMutation("r1")))
                  .size(),
              1U);
    bigtable::RowReader reader = conn->ReadRowsFull(
        bigtable::ReadRowsParams{kTableName, "", bigtable::RowSet("r1"), 1,
                                 bigtable::Filter::PassAllFilter()});
    EXPECT_THAT(*reader.begin(), StatusIs(StatusCode::kPermissionDenied));
    EXPECT_THAT(
        conn->ReadRow(kTableName, "r1", bigtable::Filter::PassAllFilter()),
        StatusIs(StatusCode::kPermissionDenied));
    EXPECT_THAT(
        conn->CheckAndMutateRow(kTableName, "r1",
                                bigtable::Filter::PassAllFilter(), {}, {}),
        StatusIs(StatusCode::kPermissionDenied));
    EXPECT_THAT(conn->SampleRows(kTableName),
                StatusIs(StatusCode::kPermissionDenied));

    v2::ReadModifyWriteRowRequest rmw;
    rmw.set_table_name(kTableName);
    rmw.set_row_key("r1");
    if (options.has<AppProfileIdOption>()) {
      rmw.set_app_profile_id("stale-profile");
    }
    EXPECT_THAT(conn->ReadModifyWriteRow(std::move(rmw)),
                StatusIs(StatusCode::kPermissionDenied));
  }
}

TEST_F(DataConnectionTest, AsyncDataRpcsDefaultEmptyAppProfileId) {
  std::string const table_param =
      "table_name=projects%2Fthe-project%2Finstances%2Fthe-instance"
      "%2Ftables%2Fthe-table";
  for (Options const& options : UnsetAndEmptyAppProfileOptions()) {
    SCOPED_TRACE(options.has<AppProfileIdOption>() ? "empty" : "unset");
    auto mock = std::make_shared<MockBigtableStub>();
    EXPECT_CALL(*mock, AsyncMutateRow)
        .WillOnce([&](CompletionQueue&,
                      std::shared_ptr<grpc::ClientContext> const& context,
                      internal::ImmutableOptions const&,
                      v2::MutateRowRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          return make_ready_future<StatusOr<v2::MutateRowResponse>>(
              PermanentError());
        });
    EXPECT_CALL(*mock, AsyncMutateRows)
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const& context,
                      internal::ImmutableOptions const&,
                      v2::MutateRowsRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          return std::make_unique<
              internal::AsyncStreamingReadRpcError<v2::MutateRowsResponse>>(
              PermanentError());
        });
    EXPECT_CALL(*mock, AsyncReadRows)
        .Times(2)
        .WillRepeatedly([&](CompletionQueue const&,
                            std::shared_ptr<grpc::ClientContext> const& context,
                            internal::ImmutableOptions const&,
                            v2::ReadRowsRequest const& request,
                            std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          return std::make_unique<
              internal::AsyncStreamingReadRpcError<v2::ReadRowsResponse>>(
              PermanentError());
        });
    EXPECT_CALL(*mock, AsyncCheckAndMutateRow)
        .WillOnce([&](CompletionQueue&,
                      std::shared_ptr<grpc::ClientContext> const& context,
                      internal::ImmutableOptions const&,
                      v2::CheckAndMutateRowRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          return make_ready_future<StatusOr<v2::CheckAndMutateRowResponse>>(
              PermanentError());
        });
    EXPECT_CALL(*mock, AsyncSampleRowKeys)
        .WillOnce([&](CompletionQueue const&,
                      std::shared_ptr<grpc::ClientContext> const& context,
                      internal::ImmutableOptions const&,
                      v2::SampleRowKeysRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          return std::make_unique<
              internal::AsyncStreamingReadRpcError<v2::SampleRowKeysResponse>>(
              PermanentError());
        });
    EXPECT_CALL(*mock, AsyncReadModifyWriteRow)
        .WillOnce([&](CompletionQueue&,
                      std::shared_ptr<grpc::ClientContext> const& context,
                      internal::ImmutableOptions const&,
                      v2::ReadModifyWriteRowRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         table_param);
          return make_ready_future<StatusOr<v2::ReadModifyWriteRowResponse>>(
              PermanentError());
        });

    auto decorated = std::make_shared<BigtableMetadata>(
        std::move(mock), std::multimap<std::string, std::string>{});
    std::shared_ptr<DataConnectionImpl> conn =
        TestConnection(std::move(decorated));
    internal::OptionsSpan span(options);

    EXPECT_THAT(conn->AsyncApply(kTableName, IdempotentMutation("r1")).get(),
                StatusIs(StatusCode::kPermissionDenied));
    EXPECT_EQ(conn->AsyncBulkApply(kTableName, bigtable::BulkMutation(
                                                   IdempotentMutation("r1")))
                  .get()
                  .size(),
              1U);
    promise<Status> read_done;
    future<Status> read_future = read_done.get_future();
    conn->AsyncReadRows(
        kTableName,
        [](bigtable::Row const&) { return make_ready_future(false); },
        [&read_done](Status s) { read_done.set_value(std::move(s)); },
        bigtable::RowSet("r1"), 1, bigtable::Filter::PassAllFilter());
    EXPECT_THAT(read_future.get(), StatusIs(StatusCode::kPermissionDenied));
    EXPECT_THAT(
        conn->AsyncReadRow(kTableName, "r1", bigtable::Filter::PassAllFilter())
            .get(),
        StatusIs(StatusCode::kPermissionDenied));
    EXPECT_THAT(
        conn->AsyncCheckAndMutateRow(kTableName, "r1",
                                     bigtable::Filter::PassAllFilter(), {}, {})
            .get(),
        StatusIs(StatusCode::kPermissionDenied));
    EXPECT_THAT(conn->AsyncSampleRows(kTableName).get(),
                StatusIs(StatusCode::kPermissionDenied));

    v2::ReadModifyWriteRowRequest rmw;
    rmw.set_table_name(kTableName);
    rmw.set_row_key("r1");
    if (options.has<AppProfileIdOption>()) {
      rmw.set_app_profile_id("stale-profile");
    }
    EXPECT_THAT(conn->AsyncReadModifyWriteRow(std::move(rmw)).get(),
                StatusIs(StatusCode::kPermissionDenied));
  }
}

TEST_F(DataConnectionTest, SqlRpcsDefaultEmptyAppProfileId) {
  std::string const instance_param =
      "name=projects%2Fthe-project%2Finstances%2Fthe-instance";
  bigtable::InstanceResource const instance(Project("the-project"),
                                            "the-instance");
  bigtable::SqlStatement const statement("SELECT * FROM the-table");
  for (Options const& options : UnsetAndEmptyAppProfileOptions()) {
    SCOPED_TRACE(options.has<AppProfileIdOption>() ? "empty" : "unset");
    auto mock = std::make_shared<MockBigtableStub>();
    EXPECT_CALL(*mock, PrepareQuery)
        .WillOnce([&](grpc::ClientContext& context, Options const&,
                      v2::PrepareQueryRequest const& request,
                      OperationContext&) {
          ExpectDefaultAppProfileRouting(context, request.app_profile_id(),
                                         instance_param);
          return PermanentError();
        });
    EXPECT_CALL(*mock, AsyncPrepareQuery)
        .WillOnce([&](CompletionQueue&,
                      std::shared_ptr<grpc::ClientContext> const& context,
                      internal::ImmutableOptions const&,
                      v2::PrepareQueryRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         instance_param);
          return make_ready_future<StatusOr<v2::PrepareQueryResponse>>(
              PermanentError());
        });
    EXPECT_CALL(*mock, ExecuteQuery)
        .WillOnce([&](std::shared_ptr<grpc::ClientContext> const& context,
                      Options const&, v2::ExecuteQueryRequest const& request,
                      std::shared_ptr<OperationContext> const&) {
          ExpectDefaultAppProfileRouting(*context, request.app_profile_id(),
                                         instance_param);
          auto stream = std::make_unique<MockExecuteQueryStream>();
          EXPECT_CALL(*stream, Read).WillOnce(Return(PermanentError()));
          return stream;
        });

    auto decorated = std::make_shared<BigtableMetadata>(
        std::move(mock), std::multimap<std::string, std::string>{});
    std::shared_ptr<DataConnectionImpl> conn =
        TestConnection(std::move(decorated));
    internal::OptionsSpan span(options);

    EXPECT_THAT(conn->PrepareQuery({instance, statement}),
                StatusIs(StatusCode::kPermissionDenied));
    EXPECT_THAT(conn->AsyncPrepareQuery({instance, statement}).get(),
                StatusIs(StatusCode::kPermissionDenied));

    v2::PrepareQueryResponse pq_response;
    pq_response.set_prepared_query("test-pq");
    ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
        R"pb(proto_schema {
               columns {
                 name: "row_key"
                 type { string_type {} }
               }
             })pb",
        pq_response.mutable_metadata()));
    *pq_response.mutable_valid_until() = internal::ToProtoTimestamp(
        std::chrono::system_clock::now() + std::chrono::hours(1));
    auto fake_cq_impl = std::make_shared<FakeCompletionQueueImpl>();
    std::shared_ptr<QueryPlan> query_plan = QueryPlan::Create(
        CompletionQueue(fake_cq_impl), std::move(pq_response), [] {
          return make_ready_future<StatusOr<v2::PrepareQueryResponse>>(
              PermanentError());
        });
    bigtable::PreparedQuery prepared_query(instance, statement,
                                           std::move(query_plan));
    bigtable::RowStream rows =
        conn->ExecuteQuery({prepared_query.BindParameters({})});
    EXPECT_THAT(*rows.begin(), StatusIs(StatusCode::kPermissionDenied));
    while (!fake_cq_impl->empty()) {
      fake_cq_impl->SimulateCompletion(false);
    }
  }
}

TEST_F(DataConnectionTest, EmptyAppProfileIdPreservesRawOperationContextLabel) {
  auto factory = std::make_unique<MockOperationContextFactory>();
  EXPECT_CALL(*factory, MutateRow(kTableName, ""))
      .WillOnce(Return(std::make_shared<OperationContext>()));
  EXPECT_CALL(*factory, ReadModifyWriteRow(kTableName, ""))
      .WillOnce(Return(std::make_shared<OperationContext>()));

  auto mock = std::make_shared<MockBigtableStub>();
  EXPECT_CALL(*mock, MutateRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::MutateRowRequest const& request, OperationContext&) {
        EXPECT_EQ(request.app_profile_id(), "default");
        return PermanentError();
      });
  EXPECT_CALL(*mock, ReadModifyWriteRow)
      .WillOnce([](grpc::ClientContext&, Options const&,
                   v2::ReadModifyWriteRowRequest const& request,
                   OperationContext&) {
        EXPECT_EQ(request.app_profile_id(), "default");
        return PermanentError();
      });

  Options options = CallOptions();
  options.unset<AppProfileIdOption>();
  std::shared_ptr<DataConnectionImpl> conn =
      TestConnection(std::move(mock), std::move(factory));
  internal::OptionsSpan span(std::move(options));

  EXPECT_THAT(conn->Apply(kTableName, IdempotentMutation("r1")),
              StatusIs(StatusCode::kPermissionDenied));
  v2::ReadModifyWriteRowRequest rmw;
  rmw.set_table_name(kTableName);
  rmw.set_row_key("r1");
  EXPECT_THAT(conn->ReadModifyWriteRow(std::move(rmw)),
              StatusIs(StatusCode::kPermissionDenied));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

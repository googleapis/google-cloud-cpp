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
#include "google/cloud/spanner/internal/operation_context.h"
#include "google/cloud/spanner/options.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace google {
namespace cloud {
namespace spanner_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::internal::OnDoneParams;
using ::google::cloud::internal::PostCallParams;
using ::google::cloud::internal::PreCallParams;
using ::google::cloud::testing_util::FakeSteadyClock;
using ::testing::_;
using ::testing::Contains;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Not;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::StrEq;

class MockMetric : public google::cloud::internal::Metric {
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
};

class OperationContextTest : public ::testing::Test {
 protected:
  std::multimap<std::string, std::string> GetMetadata(
      grpc::ClientContext& context) {
    return validate_metadata_fixture_.GetMetadata(context);
  }

  testing_util::ValidateMetadataFixture validate_metadata_fixture_;
};

TEST_F(OperationContextTest, PreCallSetsRequestIdHeader) {
  auto static_prefix =
      std::make_shared<std::string const>("1.0123456789abcdef.1.");
  OperationContext op_context(static_prefix, 42, "ExecuteSql");

  EXPECT_THAT(op_context.request_index(), Eq(42ULL));
  EXPECT_THAT(op_context.attempt_index(), Eq(0U));
  EXPECT_THAT(op_context.channel_id(), Eq(0U));
  EXPECT_THAT(op_context.rpc_name(), StrEq("ExecuteSql"));
  EXPECT_THAT(op_context.RequestId(), Eq(std::nullopt));

  op_context.BindChannel(3);
  EXPECT_THAT(op_context.channel_id(), Eq(3U));

  grpc::ClientContext context1;
  op_context.PreCall(context1);

  EXPECT_THAT(op_context.attempt_index(), Eq(1U));
  EXPECT_THAT(op_context.RequestId(),
              Optional(Eq("1.0123456789abcdef.1.3.42.1")));

  auto metadata = GetMetadata(context1);
  EXPECT_THAT(metadata, Contains(Pair("x-goog-spanner-request-id",
                                      "1.0123456789abcdef.1.3.42.1")));

  // Next attempt increments attempt_index to 2
  grpc::ClientContext context2;
  op_context.PreCall(context2);

  EXPECT_THAT(op_context.attempt_index(), Eq(2U));
  EXPECT_THAT(op_context.RequestId(),
              Optional(Eq("1.0123456789abcdef.1.3.42.2")));

  metadata = GetMetadata(context2);
  EXPECT_THAT(metadata, Contains(Pair("x-goog-spanner-request-id",
                                      "1.0123456789abcdef.1.3.42.2")));
}

TEST_F(OperationContextTest, PostCallAndOnDoneHooks) {
  auto static_prefix =
      std::make_shared<std::string const>("1.0123456789abcdef.1.");
  OperationContext op_context(static_prefix, 1, "ExecuteSql");

  grpc::ClientContext context;
  op_context.PreCall(context);
  op_context.PostCall(context, Status{});
  op_context.OnDone(Status{});
  EXPECT_THAT(op_context.attempt_index(), Eq(1U));
  EXPECT_THAT(
      GetMetadata(context),
      Not(Contains(Pair("x-goog-spanner-enable-afe-server-timing", _))));
}

TEST_F(OperationContextTest, AfeHeaderInjectionAndMetricsLifecycle) {
  auto static_prefix =
      std::make_shared<std::string const>("1.0123456789abcdef.1.");
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock_metric = std::make_shared<MockMetric>();

  auto const t0 = clock->Now();
  auto const t1 = t0 + std::chrono::milliseconds(10);
  auto const t2 = t1 + std::chrono::milliseconds(5);
  auto const t3 = t2 + std::chrono::milliseconds(7);
  auto const t4 = t3 + std::chrono::milliseconds(2);

  {
    testing::InSequence seq;
    EXPECT_CALL(
        *mock_metric,
        PreCall(
            _, testing::AllOf(Field(&PreCallParams::attempt_start, Eq(t0)),
                              Field(&PreCallParams::first_attempt, Eq(true)))));
    EXPECT_CALL(
        *mock_metric,
        PostCall(_, _,
                 testing::AllOf(
                     Field(&PostCallParams::attempt_end, Eq(t1)),
                     Field(&PostCallParams::attempt_status,
                           Eq(Status{StatusCode::kUnavailable, "retry"})))));
    EXPECT_CALL(
        *mock_metric,
        PreCall(_, testing::AllOf(
                       Field(&PreCallParams::attempt_start, Eq(t2)),
                       Field(&PreCallParams::first_attempt, Eq(false)))));
    EXPECT_CALL(
        *mock_metric,
        PostCall(_, _,
                 testing::AllOf(
                     Field(&PostCallParams::attempt_end, Eq(t3)),
                     Field(&PostCallParams::attempt_status, Eq(Status{})))));
    EXPECT_CALL(
        *mock_metric,
        OnDone(_, testing::AllOf(
                      Field(&OnDoneParams::operation_end, Eq(t4)),
                      Field(&OnDoneParams::operation_status, Eq(Status{})))))
        .Times(1);
  }

  OperationContext op_context(static_prefix, 10, "ExecuteSql", {mock_metric},
                              clock,
                              spanner::experimental::AfeServerTiming::kEnabled);

  grpc::ClientContext ctx1;
  op_context.PreCall(ctx1);
  EXPECT_THAT(
      GetMetadata(ctx1),
      Contains(Pair("x-goog-spanner-enable-afe-server-timing", "true")));
  clock->AdvanceTime(std::chrono::milliseconds(10));
  op_context.PostCall(ctx1, Status{StatusCode::kUnavailable, "retry"});

  clock->AdvanceTime(std::chrono::milliseconds(5));
  grpc::ClientContext ctx2;
  op_context.PreCall(ctx2);
  EXPECT_THAT(
      GetMetadata(ctx2),
      Contains(Pair("x-goog-spanner-enable-afe-server-timing", "true")));
  clock->AdvanceTime(std::chrono::milliseconds(7));
  op_context.PostCall(ctx2, Status{});

  clock->AdvanceTime(std::chrono::milliseconds(2));
  op_context.OnDone(Status{});
  // Second OnDone is a no-op (idempotent).
  clock->AdvanceTime(std::chrono::milliseconds(100));
  op_context.OnDone(Status{StatusCode::kCancelled, "late"});
}

TEST_F(OperationContextTest, AfeHeaderOmittedWhenDisabled) {
  auto static_prefix =
      std::make_shared<std::string const>("1.0123456789abcdef.1.");
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PreCall(_, _)).Times(1);

  OperationContext op_context(
      static_prefix, 11, "Commit", {mock_metric}, clock,
      spanner::experimental::AfeServerTiming::kDisabled);
  grpc::ClientContext ctx;
  op_context.PreCall(ctx);
  EXPECT_THAT(
      GetMetadata(ctx),
      Not(Contains(Pair("x-goog-spanner-enable-afe-server-timing", _))));
}

TEST_F(OperationContextTest, OnDoneSkippedWhenZeroAttemptsStarted) {
  auto static_prefix =
      std::make_shared<std::string const>("1.0123456789abcdef.1.");
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock_metric = std::make_shared<MockMetric>();
  EXPECT_CALL(*mock_metric, PostCall(_, _, _)).Times(0);
  EXPECT_CALL(*mock_metric, OnDone(_, _)).Times(0);

  OperationContext op_context(static_prefix, 12, "ExecuteSql", {mock_metric},
                              clock,
                              spanner::experimental::AfeServerTiming::kEnabled);
  grpc::ClientContext ctx;
  op_context.PostCall(ctx, Status{StatusCode::kInvalidArgument, "never sent"});
  op_context.OnDone(Status{StatusCode::kInvalidArgument, "never sent"});
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace spanner_internal
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

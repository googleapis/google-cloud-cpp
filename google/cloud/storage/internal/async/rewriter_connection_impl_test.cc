// Copyright 2024 Google LLC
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

#include "google/cloud/storage/internal/async/rewriter_connection_impl.h"
#include "google/cloud/storage/async/bucket_name.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include <gmock/gmock.h>
#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::google::storage::v2::RewriteResponse;
using ::testing::AllOf;
using ::testing::AtLeast;
using ::testing::IsEmpty;
using ::testing::ResultOf;

internal::ImmutableOptions TestOptions(Options options = {}) {
  using ms = std::chrono::milliseconds;
  options = internal::MergeOptions(
      std::move(options),
      Options{}
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(2).clone())
          .set<storage::BackoffPolicyOption>(
              storage::ExponentialBackoffPolicy(ms(1), ms(2), 2.0).clone()));
  return internal::MakeImmutableOptions(
      DefaultOptionsAsync(std::move(options)));
}

auto TransientError() {
  return StatusOr<google::storage::v2::RewriteResponse>(
      storage::testing::canonical_errors::TransientError());
}

auto PermanentError() {
  return StatusOr<google::storage::v2::RewriteResponse>(
      storage::testing::canonical_errors::PermanentError());
}

auto MakeRequest() {
  google::storage::v2::RewriteObjectRequest request;
  request.set_source_bucket(storage::BucketName("source-bucket").FullName());
  request.set_source_object("source-object");
  request.set_destination_bucket(
      storage::BucketName("destination-bucket").FullName());
  request.set_destination_name("destination-object");
  return request;
}

auto constexpr kAuthority = "storage.googleapis.com";

TEST(RewriterConnectionImplTest, Basic) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncRewriteObject)
      .WillOnce([&] {
        return sequencer.PushBack("RewriteObject(1)").then([](auto) {
          return TransientError();
        });
      })
      .WillOnce([&](auto&, auto, internal::ImmutableOptions const& options,
                    auto const& request) {
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        EXPECT_THAT(request.destination_bucket(),
                    "projects/_/buckets/destination-bucket");
        EXPECT_THAT(request.destination_name(), "destination-object");
        EXPECT_THAT(request.source_bucket(),
                    "projects/_/buckets/source-bucket");
        EXPECT_THAT(request.source_object(), "source-object");
        EXPECT_THAT(request.rewrite_token(), IsEmpty());
        return sequencer.PushBack("RewriteObject(2)").then([](auto) {
          google::storage::v2::RewriteResponse response;
          response.set_total_bytes_rewritten(1000);
          response.set_object_size(3000);
          response.set_rewrite_token("test-rewrite-token");
          return make_status_or(response);
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("RewriteObject(3)").then([](auto) {
          return TransientError();
        });
      })
      .WillOnce([&](auto&, auto, internal::ImmutableOptions const& options,
                    auto const& request) {
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        EXPECT_THAT(request.destination_bucket(),
                    "projects/_/buckets/destination-bucket");
        EXPECT_THAT(request.destination_name(), "destination-object");
        EXPECT_THAT(request.source_bucket(),
                    "projects/_/buckets/source-bucket");
        EXPECT_THAT(request.source_object(), "source-object");
        EXPECT_THAT(request.rewrite_token(), "test-rewrite-token");
        return sequencer.PushBack("RewriteObject(4)").then([](auto) {
          google::storage::v2::RewriteResponse response;
          response.set_total_bytes_rewritten(2000);
          response.set_object_size(3000);
          response.set_rewrite_token("test-rewrite-token");
          return make_status_or(response);
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("RewriteObject(5)").then([](auto) {
          return TransientError();
        });
      })
      .WillOnce([&](auto&, auto, internal::ImmutableOptions const& options,
                    auto const& request) {
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        EXPECT_THAT(request.destination_bucket(),
                    "projects/_/buckets/destination-bucket");
        EXPECT_THAT(request.destination_name(), "destination-object");
        EXPECT_THAT(request.source_bucket(),
                    "projects/_/buckets/source-bucket");
        EXPECT_THAT(request.source_object(), "source-object");
        EXPECT_THAT(request.rewrite_token(), "test-rewrite-token");
        return sequencer.PushBack("RewriteObject(6)").then([](auto) {
          google::storage::v2::RewriteResponse response;
          response.set_total_bytes_rewritten(3000);
          response.set_object_size(3000);
          response.mutable_resource()->set_bucket(
              "projects/_/buckets/destination-bucket");
          response.mutable_resource()->set_name("destination-object");
          response.mutable_resource()->set_size(3000);
          return make_status_or(response);
        });
      });

  auto match_progress = [](int rewritten, int size) {
    return AllOf(
        ResultOf(
            "total bytes",
            [](RewriteResponse const& v) { return v.total_bytes_rewritten(); },
            rewritten),
        ResultOf(
            "size", [](RewriteResponse const& v) { return v.object_size(); },
            size),
        ResultOf(
            "token", [](RewriteResponse const& v) { return v.rewrite_token(); },
            "test-rewrite-token"));
  };

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<RewriterConnectionImpl>(
      pool.cq(), std::move(mock), TestOptions(), MakeRequest(),
      /*otel_metrics_enabled=*/false);

  auto r1 = connection->Iterate();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(1)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(2)");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(), IsOkAndHolds(match_progress(1000, 3000)));

  auto r2 = connection->Iterate();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(3)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(4)");
  next.first.set_value(true);
  EXPECT_THAT(r2.get(), IsOkAndHolds(match_progress(2000, 3000)));

  auto r3 = connection->Iterate();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(5)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(6)");
  next.first.set_value(true);
  auto response = r3.get();
  ASSERT_STATUS_OK(response);
  ASSERT_TRUE(response->has_resource());
  EXPECT_EQ(response->resource().bucket(),
            "projects/_/buckets/destination-bucket");
  EXPECT_EQ(response->resource().name(), "destination-object");
  EXPECT_EQ(response->resource().size(), 3000);
}

TEST(RewriterConnectionImplTest, PermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncRewriteObject).WillOnce([&] {
    return sequencer.PushBack("RewriteObject(1)").then([](auto) {
      return PermanentError();
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<RewriterConnectionImpl>(
      pool.cq(), std::move(mock), TestOptions(), MakeRequest(),
      /*otel_metrics_enabled=*/false);

  auto r1 = connection->Iterate();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(1)");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(), StatusIs(PermanentError().status().code()));
}

TEST(RewriterConnectionImplTest, TooManyTransients) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncRewriteObject).Times(AtLeast(2)).WillRepeatedly([] {
    return make_ready_future(TransientError());
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<RewriterConnectionImpl>(
      pool.cq(), std::move(mock), TestOptions(), MakeRequest(),
      /*otel_metrics_enabled=*/false);

  auto r1 = connection->Iterate();
  ASSERT_EQ(r1.wait_for(std::chrono::seconds(10)), std::future_status::ready);
  EXPECT_THAT(r1.get(), StatusIs(TransientError().status().code()));
}

TEST(RewriterConnectionImplTest, IterateReusesIdempotencyTokenOnRetry) {
  testing_util::ScopedEnvironment const env(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  google::cloud::testing_util::ValidateMetadataFixture
      validate_metadata_fixture;
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<MockStorageStub>();
  std::string first_token;

  EXPECT_CALL(*mock, AsyncRewriteObject)
      .WillOnce([&](auto&, auto const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::RewriteObjectRequest const&) {
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        auto metadata = validate_metadata_fixture.GetMetadata(*context);
        auto l = metadata.find("x-goog-gcs-idempotency-token");
        EXPECT_NE(l, metadata.end());
        if (l != metadata.end()) {
          first_token = l->second;
          EXPECT_FALSE(first_token.empty());
        }
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                  first_token);

        return sequencer.PushBack("RewriteObject(1)").then([](auto) {
          return TransientError();
        });
      })
      .WillOnce([&](auto&, auto const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::RewriteObjectRequest const&) {
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        auto metadata = validate_metadata_fixture.GetMetadata(*context);
        auto l = metadata.find("x-goog-gcs-idempotency-token");
        EXPECT_NE(l, metadata.end());
        if (l != metadata.end()) {
          EXPECT_EQ(l->second, first_token);
        }
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                  first_token);

        return sequencer.PushBack("RewriteObject(2)").then([](auto) {
          google::storage::v2::RewriteResponse response;
          response.set_total_bytes_rewritten(1000);
          response.set_object_size(3000);
          response.set_rewrite_token("test-rewrite-token");
          return make_status_or(response);
        });
      })
      .WillOnce([&](auto&, auto const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::RewriteObjectRequest const& request) {
        EXPECT_EQ(request.rewrite_token(), "test-rewrite-token");
        std::multimap<std::string, std::string> const metadata =
            validate_metadata_fixture.GetMetadata(*context);
        auto const l = metadata.find("x-goog-gcs-idempotency-token");
        EXPECT_NE(l, metadata.end());
        std::string second_token;
        if (l != metadata.end()) second_token = l->second;
        EXPECT_FALSE(second_token.empty());
        EXPECT_NE(second_token, first_token);
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                  second_token);

        return sequencer.PushBack("RewriteObject(3)").then([](auto) {
          google::storage::v2::RewriteResponse response;
          response.set_total_bytes_rewritten(3000);
          response.set_object_size(3000);
          response.mutable_resource()->set_name("destination-object");
          return make_status_or(response);
        });
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<RewriterConnectionImpl> connection =
      std::make_shared<RewriterConnectionImpl>(
          pool.cq(), std::move(mock),
          TestOptions(
              Options{}.set<storage_experimental::EnableOTelMetricsOption>(
                  true)),
          MakeRequest(), /*otel_metrics_enabled=*/true);

  future<StatusOr<RewriteResponse>> r1 = connection->Iterate();
  std::pair<promise<bool>, std::string> next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(1)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(2)");
  next.first.set_value(true);
  EXPECT_THAT(
      r1.get(),
      IsOkAndHolds(ResultOf(
          "total bytes",
          [](RewriteResponse const& v) { return v.total_bytes_rewritten(); },
          1000)));

  future<StatusOr<RewriteResponse>> r2 = connection->Iterate();
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(3)");
  next.first.set_value(true);
  EXPECT_THAT(
      r2.get(),
      IsOkAndHolds(ResultOf(
          "total bytes",
          [](RewriteResponse const& v) { return v.total_bytes_rewritten(); },
          3000)));
}

TEST(RewriterConnectionImplTest,
     IterateHonorsAsyncRetryPolicyOptionAndIgnoresSyncRetryPolicyOption) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncRewriteObject).Times(1).WillRepeatedly([] {
    return make_ready_future(TransientError());
  });

  internal::ImmutableOptions options =
      TestOptions(Options{}
                      .set<storage::AsyncRetryPolicyOption>(
                          storage::LimitedErrorCountAsyncRetryPolicy(0).clone())
                      .set<storage::RetryPolicyOption>(
                          storage::LimitedErrorCountRetryPolicy(5).clone()));

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<RewriterConnectionImpl>(
      pool.cq(), std::move(mock), std::move(options), MakeRequest(),
      /*otel_metrics_enabled=*/false);

  future<StatusOr<RewriteResponse>> r1 = connection->Iterate();
  ASSERT_EQ(r1.wait_for(std::chrono::seconds(10)), std::future_status::ready);
  StatusOr<RewriteResponse> response = r1.get();
  EXPECT_THAT(response, StatusIs(StatusCode::kUnavailable));
}

TEST(RewriterConnectionImplTest, IterateRetriesAbortedWithAsyncRetryPolicy) {
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncRewriteObject)
      .WillOnce([] {
        return make_ready_future(StatusOr<RewriteResponse>(
            Status(StatusCode::kAborted, "try-again")));
      })
      .WillOnce([] {
        RewriteResponse response;
        response.set_total_bytes_rewritten(1000);
        response.set_object_size(3000);
        response.set_rewrite_token("test-rewrite-token");
        return make_ready_future(make_status_or(response));
      });

  internal::ImmutableOptions options =
      TestOptions(Options{}.set<storage::RetryPolicyOption>(
          storage::LimitedErrorCountRetryPolicy(0).clone()));

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = std::make_shared<RewriterConnectionImpl>(
      pool.cq(), std::move(mock), std::move(options), MakeRequest(),
      /*otel_metrics_enabled=*/false);

  future<StatusOr<RewriteResponse>> r1 = connection->Iterate();
  ASSERT_EQ(r1.wait_for(std::chrono::seconds(10)), std::future_status::ready);
  StatusOr<RewriteResponse> response = r1.get();
  ASSERT_STATUS_OK(response);
  EXPECT_EQ(response->total_bytes_rewritten(), 1000);
  EXPECT_EQ(response->object_size(), 3000);
  EXPECT_EQ(response->rewrite_token(), "test-rewrite-token");
}

TEST(RewriterConnectionImplTest, IterateOmitsAttemptTokenWhenMetricsDisabled) {
  testing_util::ScopedEnvironment const env(
      "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS", std::nullopt);
  testing_util::ValidateMetadataFixture validate_metadata_fixture;
  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncRewriteObject)
      .WillOnce([](auto&, auto const&,
                   google::cloud::internal::ImmutableOptions const& options,
                   google::storage::v2::RewriteObjectRequest const&) {
        EXPECT_FALSE(options->has<GrpcAttemptIdempotencyTokenOption>());
        return make_ready_future(make_status_or(RewriteResponse{}));
      })
      .WillOnce([&](auto&, auto const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::RewriteObjectRequest const&) {
        std::multimap<std::string, std::string> const metadata =
            validate_metadata_fixture.GetMetadata(*context);
        auto const it = metadata.find("x-goog-gcs-idempotency-token");
        EXPECT_NE(it, metadata.end());
        EXPECT_TRUE(options->has<GrpcAttemptIdempotencyTokenOption>());
        if (it != metadata.end() &&
            options->has<GrpcAttemptIdempotencyTokenOption>()) {
          EXPECT_FALSE(it->second.empty());
          EXPECT_EQ(options->get<GrpcAttemptIdempotencyTokenOption>(),
                    it->second);
        }
        return make_ready_future(make_status_or(RewriteResponse{}));
      });
  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  // Client disabled overrides per-call `true`.
  std::shared_ptr<RewriterConnectionImpl> disabled_conn =
      std::make_shared<RewriterConnectionImpl>(
          pool.cq(), mock,
          TestOptions(
              Options{}.set<storage_experimental::EnableOTelMetricsOption>(
                  true)),
          MakeRequest(), /*otel_metrics_enabled=*/false);
  EXPECT_STATUS_OK(disabled_conn->Iterate().get());
  // Client enabled overrides per-call `false`.
  std::shared_ptr<RewriterConnectionImpl> enabled_conn =
      std::make_shared<RewriterConnectionImpl>(
          pool.cq(), mock,
          TestOptions(
              Options{}.set<storage_experimental::EnableOTelMetricsOption>(
                  false)),
          MakeRequest(), /*otel_metrics_enabled=*/true);
  EXPECT_STATUS_OK(enabled_conn->Iterate().get());
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

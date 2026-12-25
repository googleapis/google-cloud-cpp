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

#include "google/cloud/storage/internal/async/connection_impl.h"
#include "google/cloud/storage/async/idempotency_policy.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/grpc_plugin.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/async/write_payload_impl.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/grpc/enable_metrics.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/storage/testing/mock_storage_stub.h"
#include "google/cloud/common_options.h"
#include "google/cloud/credentials.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/testing_util/async_sequencer.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/is_proto_equal.h"
#include "google/cloud/testing_util/mock_completion_queue_impl.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/scoped_environment.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "google/cloud/version.h"
#include "absl/strings/str_cat.h"
#include <google/protobuf/text_format.h>
#include <gmock/gmock.h>
#include <grpcpp/generic/async_generic_service.h>
#include <grpcpp/generic/generic_stub.h>
#include <grpcpp/grpcpp.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
#include "google/cloud/storage/internal/grpc/metrics_exporter_impl.h"
#include <opentelemetry/sdk/metrics/meter_provider.h>
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::MockStorageStub;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::AsyncSequencer;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::IsProtoEqual;
using ::google::cloud::testing_util::StatusIs;
using ::google::cloud::testing_util::ValidateMetadataFixture;
using ::google::protobuf::TextFormat;
using ::testing::AllOf;
using ::testing::ResultOf;

class AsyncConnectionImplTest : public ::testing::Test {
 protected:
  std::multimap<std::string, std::string> GetMetadata(
      grpc::ClientContext& context) {
    return validate_metadata_fixture_.GetMetadata(context);
  }

 private:
  ValidateMetadataFixture validate_metadata_fixture_;
};

auto constexpr kAuthority = "storage.googleapis.com";

auto TestOptions(Options options = {}) {
  using ms = std::chrono::milliseconds;
  options = internal::MergeOptions(
      std::move(options),
      Options{}
          .set<GrpcNumChannelsOption>(1)
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(2).clone())
          .set<storage::BackoffPolicyOption>(
              storage::ExponentialBackoffPolicy(ms(1), ms(2), 2.0).clone()));
  return DefaultOptionsAsync(std::move(options));
}

std::shared_ptr<storage::AsyncConnection> MakeTestConnection(
    CompletionQueue cq, std::shared_ptr<storage::testing::MockStorageStub> mock,
    Options options = {}) {
  return MakeAsyncConnection(std::move(cq), std::move(mock),
                             TestOptions(std::move(options)));
}

TEST_F(AsyncConnectionImplTest, GetBucket) {
  auto constexpr kExpectedRequest = R"pb(
    name: "projects/_/buckets/test-bucket"
  )pb";
  auto constexpr kExpectedBucket = R"pb(
    name: "projects/_/buckets/test-bucket"
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncGetBucket)
      .WillOnce([&] {
        return sequencer.PushBack("GetBucket(1)").then([](auto) {
          return StatusOr<google::storage::v2::Bucket>(TransientError());
        });
      })
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::GetBucketRequest const& request) {
        EXPECT_THAT(GetMetadata(*context),
                    testing::Not(testing::Contains(
                        testing::Key("x-goog-gcs-idempotency-token"))));
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        auto expected = google::storage::v2::GetBucketRequest{};
        EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("GetBucket(2)").then([&](auto) {
          auto result = google::storage::v2::Bucket{};
          EXPECT_TRUE(TextFormat::ParseFromString(kExpectedBucket, &result));
          return make_status_or(std::move(result));
        });
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::GetBucketRequest{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending =
      connection->GetBucket({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "GetBucket(1)");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "GetBucket(2)");
  next.first.set_value(true);

  auto expected = google::storage::v2::Bucket{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedBucket, &expected));
  auto response = pending.get();
  ASSERT_STATUS_OK(response);
  EXPECT_THAT(*response, IsProtoEqual(expected));
}

TEST_F(AsyncConnectionImplTest, ComposeObject) {
  auto constexpr kExpectedRequest = R"pb(
    destination { bucket: "projects/_/buckets/test-bucket" name: "test-object" }
    source_objects { name: "input-0" }
    source_objects { name: "input-1" }
    if_generation_match: 0
  )pb";
  auto constexpr kExpectedObject = R"pb(
    bucket: "projects/_/buckets/test-bucket"
    name: "test-object"
    size: 4096
    component_count: 2
  )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncComposeObject)
      .WillOnce([&] {
        return sequencer.PushBack("ComposeObject(1)").then([](auto) {
          return StatusOr<google::storage::v2::Object>(TransientError());
        });
      })
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::ComposeObjectRequest const& request) {
        EXPECT_THAT(
            GetMetadata(*context),
            testing::Contains(testing::Pair("x-goog-gcs-idempotency-token",
                                            testing::Not(testing::IsEmpty()))));
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        // Verify at least one option is initialized with the correct value.
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        auto expected = google::storage::v2::ComposeObjectRequest{};
        EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("ComposeObject(2)").then([&](auto) {
          auto result = google::storage::v2::Object{};
          EXPECT_TRUE(TextFormat::ParseFromString(kExpectedObject, &result));
          return make_status_or(std::move(result));
        });
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto request = google::storage::v2::ComposeObjectRequest{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedRequest, &request));
  auto pending =
      connection->ComposeObject({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "ComposeObject(1)");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "ComposeObject(2)");
  next.first.set_value(true);

  auto expected = google::storage::v2::Object{};
  EXPECT_TRUE(TextFormat::ParseFromString(kExpectedObject, &expected));
  EXPECT_THAT(pending.get(), IsOkAndHolds(IsProtoEqual(expected)));
}

TEST_F(AsyncConnectionImplTest, ComposeObjectPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncComposeObject).WillOnce([&] {
    return sequencer.PushBack("ComposeObject").then([](auto) {
      return StatusOr<google::storage::v2::Object>(PermanentError());
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->ComposeObject(
      {google::storage::v2::ComposeObjectRequest{}, connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "ComposeObject");
  next.first.set_value(false);

  auto response = pending.get();
  EXPECT_THAT(response, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, ComposeObjectTooManyTransients) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncComposeObject).Times(3).WillRepeatedly([&] {
    return sequencer.PushBack("ComposeObject").then([](auto) {
      return StatusOr<google::storage::v2::Object>(TransientError());
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  // Use a policy that makes a default-initialized request retryable.
  auto connection =
      MakeTestConnection(pool.cq(), mock,
                         Options{}.set<storage::AsyncIdempotencyPolicyOption>(
                             storage::MakeAlwaysRetryAsyncIdempotencyPolicy));
  auto pending = connection->ComposeObject(
      {google::storage::v2::ComposeObjectRequest{}, connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "ComposeObject");
    next.first.set_value(false);
  }

  auto response = pending.get();
  EXPECT_THAT(response, StatusIs(TransientError().code()));
}

TEST_F(AsyncConnectionImplTest, DeleteObject) {
  auto constexpr kRequestText = R"pb(
    bucket: "invalid-test-only"
    object: "test-object"
    generation: 12345
    if_metageneration_match: 42
  )pb";
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncDeleteObject)
      .WillOnce([&] {
        return sequencer.PushBack("DeleteObject(1)").then([](auto) {
          return TransientError();
        });
      })
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    google::cloud::internal::ImmutableOptions const& options,
                    google::storage::v2::DeleteObjectRequest const& request) {
        EXPECT_THAT(
            GetMetadata(*context),
            testing::Contains(testing::Pair("x-goog-gcs-idempotency-token",
                                            testing::Not(testing::IsEmpty()))));
        EXPECT_LT(context->deadline(),
                  std::chrono::system_clock::time_point::max());
        // Verify at least one option is initialized with the correct values.
        EXPECT_EQ(options->get<AuthorityOption>(), kAuthority);
        google::storage::v2::DeleteObjectRequest expected;
        EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &expected));
        EXPECT_THAT(request, IsProtoEqual(expected));
        return sequencer.PushBack("DeleteObject(2)").then([](auto) {
          return Status{};
        });
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  google::storage::v2::DeleteObjectRequest request;
  EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending =
      connection->DeleteObject({std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "DeleteObject(1)");
  next.first.set_value(false);

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "DeleteObject(2)");
  next.first.set_value(true);

  auto response = pending.get();
  ASSERT_STATUS_OK(response);
}

TEST_F(AsyncConnectionImplTest, DeleteObjectPermanentError) {
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncDeleteObject).WillOnce([&] {
    return sequencer.PushBack("DeleteObject").then([](auto) {
      return PermanentError();
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto pending = connection->DeleteObject(
      {google::storage::v2::DeleteObjectRequest{}, connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "DeleteObject");
  next.first.set_value(false);

  auto response = pending.get();
  EXPECT_THAT(response, StatusIs(PermanentError().code()));
}

TEST_F(AsyncConnectionImplTest, AsyncDeleteObjectTooManyTransients) {
  auto constexpr kRequestText =
      R"pb(
    bucket: "invalid-test-only" object: "test-object" generation: 12345
      )pb";

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncDeleteObject).Times(3).WillRepeatedly([&] {
    return sequencer.PushBack("DeleteObject").then([](auto) {
      return TransientError();
    });
  });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);
  google::storage::v2::DeleteObjectRequest request;
  EXPECT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending =
      connection->DeleteObject({std::move(request), connection->options()});

  for (int i = 0; i != 3; ++i) {
    auto next = sequencer.PopFrontWithName();
    EXPECT_EQ(next.second, "DeleteObject");
    next.first.set_value(false);
  }

  auto response = pending.get();
  EXPECT_THAT(response, StatusIs(TransientError().code()));
}

// For RewriteObject just validate the basic functionality. The tests for
// `RewriterConnectionImpl` are the important ones.
TEST_F(AsyncConnectionImplTest, RewriteObject) {
  using ::google::storage::v2::RewriteObjectRequest;
  using ::google::storage::v2::RewriteResponse;

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();
  EXPECT_CALL(*mock, AsyncRewriteObject)
      .WillOnce([&] {
        return sequencer.PushBack("RewriteObject(1)").then([](auto) {
          return StatusOr<google::storage::v2::RewriteResponse>(
              TransientError());
        });
      })
      .WillOnce([&] {
        return sequencer.PushBack("RewriteObject(2)").then([](auto) {
          google::storage::v2::RewriteResponse response;
          response.set_total_bytes_rewritten(1000);
          response.set_object_size(3000);
          response.set_rewrite_token("test-rewrite-token");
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
  auto connection = MakeTestConnection(pool.cq(), mock);
  auto rewriter = connection->RewriteObject(
      {RewriteObjectRequest{}, connection->options()});

  auto r1 = rewriter->Iterate();
  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(1)");
  next.first.set_value(true);
  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "RewriteObject(2)");
  next.first.set_value(true);
  EXPECT_THAT(r1.get(), IsOkAndHolds(match_progress(1000, 3000)));
}

TEST_F(AsyncConnectionImplTest, AppendableObjectUploadToken) {
  auto constexpr kRequestText = R"pb(
    write_object_spec {
      resource {
        bucket: "projects/_/buckets/test-bucket"
        name: "test-object"
        content_type: "text/plain"
      }
    }
  )pb";
  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<storage::testing::MockStorageStub>();

  EXPECT_CALL(*mock, AsyncBidiWriteObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& context,
                    internal::ImmutableOptions const&) {
        EXPECT_THAT(
            GetMetadata(*context),
            testing::Contains(testing::Pair("x-goog-gcs-idempotency-token",
                                            testing::Not(testing::IsEmpty()))));

        auto stream = std::make_unique<::google::cloud::storage::testing::
                                           MockAsyncBidiWriteObjectStream>();
        EXPECT_CALL(*stream, Start).WillOnce([&] {
          return sequencer.PushBack("Start");
        });
        EXPECT_CALL(*stream, Finish).WillOnce([&] {
          return sequencer.PushBack("Finish").then(
              [](auto) { return Status(StatusCode::kCancelled, "cancelled"); });
        });
        using AsyncBidiWriteObjectStream =
            ::google::cloud::AsyncStreamingReadWriteRpc<
                google::storage::v2::BidiWriteObjectRequest,
                google::storage::v2::BidiWriteObjectResponse>;
        return std::unique_ptr<AsyncBidiWriteObjectStream>(std::move(stream));
      });

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto connection = MakeTestConnection(pool.cq(), mock);

  auto request = google::storage::v2::BidiWriteObjectRequest{};
  ASSERT_TRUE(TextFormat::ParseFromString(kRequestText, &request));
  auto pending = connection->StartAppendableObjectUpload(
      {std::move(request), connection->options()});

  auto next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Start");
  next.first.set_value(false);  // Fail to start

  next = sequencer.PopFrontWithName();
  EXPECT_EQ(next.second, "Finish");
  next.first.set_value(true);

  EXPECT_THAT(pending.get(), StatusIs(StatusCode::kCancelled));
}

/// @test Verify `MakeAsyncConnection()` accepts `GrpcCredentialOption` without
/// `UnifiedCredentialsOption`.
TEST_F(AsyncConnectionImplTest, MakeAsyncConnectionWithGrpcCredentialOption) {
  testing_util::ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           std::nullopt);
  testing_util::ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);
  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<storage::AsyncConnection> const connection =
      MakeAsyncConnection(
          pool.cq(),
          Options{}
              .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
              .set<EndpointOption>("localhost:1")
              .set<GrpcNumChannelsOption>(1)
              .set<storage_experimental::EnableGrpcMetricsOption>(false));
  ASSERT_THAT(connection, ::testing::NotNull());
  Options const options = connection->options();
  EXPECT_FALSE(options.has<UnifiedCredentialsOption>());
  EXPECT_TRUE(options.has<GrpcCredentialOption>());
}

TEST_F(AsyncConnectionImplTest, MakeAsyncConnectionStandardMetricsWiring) {
  using ::google::cloud::testing_util::MockMeterProvider;
  using ::testing::Return;

  testing_util::ScopedEnvironment otel_metrics(
      "GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
  testing_util::ScopedEnvironment otel_debug_metrics(
      "GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS", std::nullopt);
  testing_util::ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           std::nullopt);
  testing_util::ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);

  auto base = [] {
    return Options{}
        .set<GrpcCredentialOption>(grpc::InsecureChannelCredentials())
        .set<EndpointOption>("localhost:1")
        .set<GrpcNumChannelsOption>(1)
        .set<storage_experimental::EnableGrpcMetricsOption>(false)
        .set<storage_experimental::EnableOTelDebugMetricsOption>(false);
  };

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  auto provider = std::make_shared<MockMeterProvider>();
  // 2 meters for operation/payload + 2 meters for attempt/timing.
  EXPECT_CALL(*provider, GetMeter)
      .Times(4)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  std::shared_ptr<storage::AsyncConnection> const enabled = MakeAsyncConnection(
      pool.cq(), base()
                     .set<storage_experimental::EnableOTelMetricsOption>(true)
                     .set<OTelMeterProviderOption>(
                         opentelemetry::nostd::shared_ptr<
                             opentelemetry::metrics::MeterProvider>(provider)));
  ASSERT_THAT(enabled, ::testing::NotNull());
  EXPECT_EQ(dynamic_cast<AsyncConnectionImpl*>(enabled.get()), nullptr);
  EXPECT_FALSE(enabled->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(enabled->options().has<OTelMeterProviderOption>());

  std::shared_ptr<storage::AsyncConnection> const null_provider =
      MakeAsyncConnection(
          pool.cq(),
          base()
              .set<storage_experimental::EnableOTelMetricsOption>(true)
              .set<OTelMeterProviderOption>(
                  opentelemetry::nostd::shared_ptr<
                      opentelemetry::metrics::MeterProvider>{}));
  ASSERT_THAT(null_provider, ::testing::NotNull());
  EXPECT_NE(dynamic_cast<AsyncConnectionImpl*>(null_provider.get()), nullptr);
  EXPECT_FALSE(null_provider->options().has<StandardOperationMetricsOption>());

  auto unused_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*unused_provider, GetMeter).Times(0);
  std::shared_ptr<storage::AsyncConnection> const disabled =
      MakeAsyncConnection(
          pool.cq(),
          base()
              .set<storage_experimental::EnableOTelMetricsOption>(false)
              .set<OTelMeterProviderOption>(
                  opentelemetry::nostd::shared_ptr<
                      opentelemetry::metrics::MeterProvider>(unused_provider)));
  ASSERT_THAT(disabled, ::testing::NotNull());
  EXPECT_NE(dynamic_cast<AsyncConnectionImpl*>(disabled.get()), nullptr);
  EXPECT_FALSE(disabled->options().has<StandardOperationMetricsOption>());

  // AttachGrpcStandardOperationMetrics snapshots OTelMeterProviderOption even
  // when null, and preserves an already-attached
  // StandardOperationMetricsOption.
  Options snapshot_opts =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<AuthorityOption>("unregistered-authority.invalid");
  StandardOperationMetrics const empty =
      AttachGrpcStandardOperationMetrics(snapshot_opts, {});
  EXPECT_EQ(empty.operation_metrics, nullptr);
  EXPECT_EQ(empty.payload_metrics, nullptr);
  EXPECT_TRUE(snapshot_opts.has<OTelMeterProviderOption>());
  EXPECT_EQ(snapshot_opts.get<OTelMeterProviderOption>(), nullptr);

  auto preset_provider = std::make_shared<MockMeterProvider>();
  // 2 for `preset_src_opts` + 2 each for `op_only` and `payload_only` stubs.
  EXPECT_CALL(*preset_provider, GetMeter)
      .Times(6)
      .WillRepeatedly(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  Options preset_src_opts =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(preset_provider));
  StandardOperationMetrics const preset =
      AttachGrpcStandardOperationMetrics(preset_src_opts, {});
  ASSERT_THAT(preset.operation_metrics, ::testing::NotNull());
  ASSERT_THAT(preset.payload_metrics, ::testing::NotNull());
  Options preset_opts =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(preset_provider))
          .set<StandardOperationMetricsOption>(preset);
  StandardOperationMetrics const reused =
      AttachGrpcStandardOperationMetrics(preset_opts, {});
  EXPECT_EQ(reused.operation_metrics, preset.operation_metrics);
  EXPECT_EQ(reused.payload_metrics, preset.payload_metrics);

  // Forwarding only operation_metrics or only payload_metrics still wraps when
  // the provider is non-null; explicit null provider clears the preset.
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider> const
      nostd_preset(preset_provider);
  StandardOperationMetrics op_only{preset.operation_metrics, nullptr};
  StandardOperationMetrics payload_only{nullptr, preset.payload_metrics};
  EXPECT_EQ(
      dynamic_cast<AsyncConnectionImpl*>(
          MakeAsyncConnection(
              pool.cq(),
              base()
                  .set<storage_experimental::EnableOTelMetricsOption>(true)
                  .set<OTelMeterProviderOption>(nostd_preset)
                  .set<StandardOperationMetricsOption>(std::move(op_only)))
              .get()),
      nullptr);
  EXPECT_EQ(
      dynamic_cast<AsyncConnectionImpl*>(
          MakeAsyncConnection(
              pool.cq(),
              base()
                  .set<storage_experimental::EnableOTelMetricsOption>(true)
                  .set<OTelMeterProviderOption>(nostd_preset)
                  .set<StandardOperationMetricsOption>(std::move(payload_only)))
              .get()),
      nullptr);
  EXPECT_NE(
      dynamic_cast<AsyncConnectionImpl*>(
          MakeAsyncConnection(
              pool.cq(),
              base()
                  .set<storage_experimental::EnableOTelMetricsOption>(true)
                  .set<OTelMeterProviderOption>({})
                  .set<StandardOperationMetricsOption>(preset))
              .get()),
      nullptr);

  // Disabled early return neither snapshots `OTelMeterProviderOption` nor
  // returns a preset `StandardOperationMetricsOption`.
  Options disabled_attach =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(false)
          .set<StandardOperationMetricsOption>(preset);
  StandardOperationMetrics const disabled_res =
      AttachGrpcStandardOperationMetrics(disabled_attach, {});
  EXPECT_EQ(disabled_res.operation_metrics, nullptr);
  EXPECT_EQ(disabled_res.payload_metrics, nullptr);
  EXPECT_FALSE(disabled_attach.has<OTelMeterProviderOption>());

  // Verify `AttachGrpcStandardOperationMetrics` passes `"grpc"` and normalized
  // `EndpointOption` as `server.address`.
  auto ops_counter = std::make_unique<
      google::cloud::testing_util::MockCounter<std::uint64_t>>();
  std::map<std::string, std::string> recorded_attrs;
  EXPECT_CALL(*ops_counter, Add(std::uint64_t{1}, ::testing::_, ::testing::_))
      .WillOnce([&](std::uint64_t,
                    opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const&) {
        recorded_attrs = storage::testing::ExtractStringMetricAttrs(kv);
      });
  opentelemetry::nostd::shared_ptr<google::cloud::testing_util::MockMeter>
      op_meter = std::make_shared<google::cloud::testing_util::MockMeter>();
  EXPECT_CALL(*op_meter, CreateUInt64Counter(
                             ::testing::Eq("gcp.storage.client.operations"),
                             ::testing::_, ::testing::_))
      .WillOnce(Return(
          ::testing::ByMove(opentelemetry::nostd::unique_ptr<
                            opentelemetry::metrics::Counter<std::uint64_t>>(
              ops_counter.release()))));
  EXPECT_CALL(*op_meter, CreateDoubleHistogram)
      .WillOnce(Return(
          ::testing::ByMove(opentelemetry::nostd::unique_ptr<
                            opentelemetry::metrics::Histogram<double>>{})));
  auto label_provider = std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*label_provider, GetMeter)
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>(
              op_meter)))
      .WillOnce(Return(
          opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter>{}));
  Options label_opts =
      Options{}
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<EndpointOption>("https://private.googleapis.com:8443")
          .set<OTelMeterProviderOption>(
              opentelemetry::nostd::shared_ptr<
                  opentelemetry::metrics::MeterProvider>(label_provider));
  StandardOperationMetrics const label_metrics =
      AttachGrpcStandardOperationMetrics(label_opts, {});
  ASSERT_THAT(label_metrics.operation_metrics, ::testing::NotNull());
  ASSERT_THAT(label_metrics.payload_metrics, ::testing::NotNull());
  label_metrics.operation_metrics->RecordOperation(
      {"GetBucket", "AsyncClient::GetBucket",
       "google.storage.v2.Storage/GetBucket", "OK"},
      std::chrono::milliseconds(1), opentelemetry::context::Context{});
  EXPECT_EQ(recorded_attrs["rpc.system.name"], "grpc");
  EXPECT_EQ(recorded_attrs["server.address"], "private.googleapis.com");
}

#ifdef GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS
TEST_F(AsyncConnectionImplTest,
       MakeAsyncConnectionFreshAuthorityWithoutInjectedProvider) {
  testing_util::ScopedEnvironment otel_tracing(
      "GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING", std::nullopt);
  testing_util::ScopedEnvironment otel_metrics(
      "GCP_STORAGE_CPP_ENABLE_OTEL_METRICS", std::nullopt);
  testing_util::ScopedEnvironment otel_debug_metrics(
      "GCP_STORAGE_CPP_ENABLE_OTEL_DEBUG_METRICS", std::nullopt);
  testing_util::ScopedEnvironment emulator("CLOUD_STORAGE_EMULATOR_ENDPOINT",
                                           std::nullopt);
  testing_util::ScopedEnvironment testbench(
      "CLOUD_STORAGE_EXPERIMENTAL_GRPC_TESTBENCH_ENDPOINT", std::nullopt);
  testing_util::ScopedEnvironment universe("GOOGLE_CLOUD_UNIVERSE_DOMAIN",
                                           std::nullopt);
  testing_util::ScopedEnvironment project("GOOGLE_CLOUD_PROJECT", std::nullopt);

  std::string const authority = storage::testing::UniqueMetricsTestAuthority(
      "test-only-async-conn-fresh-authority");
  ASSERT_THAT(FindMeterProvider(authority), ::testing::IsNull());

  internal::AutomaticallyCreatedBackgroundThreads pool(1);
  std::shared_ptr<storage::AsyncConnection> const conn = MakeAsyncConnection(
      pool.cq(),
      Options{}
          .set<UnifiedCredentialsOption>(MakeAccessTokenCredentials(
              "test-only-invalid",
              std::chrono::system_clock::now() + std::chrono::minutes(15)))
          .set<storage::ProjectIdOption>("test-only-project")
          .set<AuthorityOption>(authority)
          .set<GrpcNumChannelsOption>(1)
          .set<storage_experimental::EnableGrpcMetricsOption>(false)
          .set<storage_experimental::EnableOTelMetricsOption>(true)
          .set<storage_experimental::EnableOTelDebugMetricsOption>(false)
          .set<storage_experimental::GrpcMetricsPeriodOption>(
              std::chrono::hours(24)));
  storage::testing::ScopedMeterProviderShutdown<
      opentelemetry::sdk::metrics::MeterProvider> const
      shutdown(FindMeterProvider(authority));
  ASSERT_THAT(shutdown.provider(), ::testing::NotNull());
  ASSERT_THAT(conn, ::testing::NotNull());
  EXPECT_EQ(dynamic_cast<AsyncConnectionImpl*>(conn.get()), nullptr);
  EXPECT_FALSE(conn->options().has<StandardOperationMetricsOption>());
  EXPECT_FALSE(conn->options().has<OTelMeterProviderOption>());
}
#endif  // GOOGLE_CLOUD_CPP_STORAGE_WITH_OTEL_METRICS

template <typename StreamMock, typename FinishResult>
std::unique_ptr<StreamMock> MakeStalledStream(FinishResult finish_result) {
  auto stream = std::make_unique<StreamMock>();
  EXPECT_CALL(*stream, Start).WillOnce([] { return make_ready_future(false); });
  EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(1));
  EXPECT_CALL(*stream, Finish)
      .WillOnce([r = std::move(finish_result)]() mutable {
        return make_ready_future(std::move(r));
      });
  return stream;
}

TEST_F(AsyncConnectionImplTest, StallDurationRecordedForStreamingRpcs) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::storage::testing::MockAsyncBidiReadObjectStream;
  using ::google::cloud::storage::testing::MockAsyncBidiWriteObjectStream;
  using ::google::cloud::storage::testing::MockAsyncInsertStream;
  using ::google::cloud::storage::testing::MockAsyncObjectMediaStream;
  using ::google::cloud::testing_util::MockCompletionQueueImpl;
  using ::google::cloud::testing_util::MockHistogram;
  using ::testing::_;
  using ::testing::DoubleNear;
  using ::testing::Pair;
  using ::testing::StrictMock;
  using ::testing::UnorderedElementsAre;

  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::vector<std::pair<double, std::map<std::string, std::string>>> recorded;
  EXPECT_CALL(*stall_hist, Record(_, _, _))
      .Times(5)
      .WillRepeatedly([&](double value,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        recorded.emplace_back(value, ExtractStringMetricAttrs(kv));
      });
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "private.googleapis.com");

  auto mock = std::make_shared<MockStorageStub>();
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillRepeatedly([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  CompletionQueue cq(mock_cq);
  // Use distinct timeouts and 2x chunk-size minimum rates to verify both
  // option separation and `ScaleStallTimeout()` (6s/2 = 3s, 10s/2 = 5s).
  Options const opts = TestOptions(
      Options{}
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(0).clone())
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(6))
          .set<storage::DownloadStallMinimumRateOption>(
              2 * google::storage::v2::ServiceConstants::MAX_READ_CHUNK_BYTES)
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(10))
          .set<storage::TransferStallMinimumRateOption>(
              2 *
              google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES));
  std::shared_ptr<storage::AsyncConnection> conn =
      MakeAsyncConnection(cq, mock, opts, debug_metrics);
  Status const cancelled(StatusCode::kCancelled, "stalled");

  // 1. ReadObject
  EXPECT_CALL(*mock, AsyncReadObject).WillOnce([&] {
    return MakeStalledStream<MockAsyncObjectMediaStream>(cancelled);
  });
  EXPECT_THAT(
      conn->ReadObjectRange({google::storage::v2::ReadObjectRequest{}, opts})
          .get(),
      StatusIs(StatusCode::kCancelled));

  // 2. InsertObject
  EXPECT_CALL(*mock, AsyncWriteObject).WillOnce([&] {
    return MakeStalledStream<MockAsyncInsertStream>(
        StatusOr<google::storage::v2::WriteObjectResponse>(cancelled));
  });
  EXPECT_THAT(conn->InsertObject({google::storage::v2::WriteObjectRequest{},
                                  storage::WritePayload("data"), opts})
                  .get(),
              StatusIs(StatusCode::kCancelled));

  // 3. StartUnbufferedUpload (BidiWriteObject)
  EXPECT_CALL(*mock, AsyncStartResumableWrite).WillOnce([] {
    google::storage::v2::StartResumableWriteResponse resp;
    resp.set_upload_id("upload-1");
    return make_ready_future(make_status_or(std::move(resp)));
  });
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&] {
    return MakeStalledStream<MockAsyncBidiWriteObjectStream>(cancelled);
  });
  EXPECT_THAT(conn->StartUnbufferedUpload(
                      {google::storage::v2::StartResumableWriteRequest{}, opts})
                  .get(),
              StatusIs(StatusCode::kCancelled));

  // 4. StartAppendableObjectUpload (BidiWriteObject)
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&] {
    return MakeStalledStream<MockAsyncBidiWriteObjectStream>(cancelled);
  });
  EXPECT_THAT(conn->StartAppendableObjectUpload(
                      {google::storage::v2::BidiWriteObjectRequest{}, opts})
                  .get(),
              StatusIs(StatusCode::kCancelled));

  // 5. Open (BidiReadObject)
  EXPECT_CALL(*mock, AsyncBidiReadObject).WillOnce([&] {
    return MakeStalledStream<MockAsyncBidiReadObjectStream>(cancelled);
  });
  EXPECT_THAT(
      conn->Open({google::storage::v2::BidiReadObjectSpec{}, opts}).get(),
      StatusIs(StatusCode::kCancelled));

  std::string const expected_version =
      absl::StrCat(version_major(), ".", version_minor(), ".", version_patch());
  auto expect_entry =
      [&expected_version](
          std::pair<double, std::map<std::string, std::string>> const& entry,
          double expected_seconds, std::string const& operation,
          std::string const& method) {
        SCOPED_TRACE(method);
        EXPECT_THAT(entry.first, DoubleNear(expected_seconds, 1e-9));
        EXPECT_THAT(
            entry.second,
            UnorderedElementsAre(
                Pair("gcp.client.version", expected_version),
                Pair("gcp.client.artifact", "google-cloud-cpp"),
                Pair("gcp.client.service", "storage"),
                Pair("server.address", "private.googleapis.com"),
                Pair("rpc.system.name", "grpc"),
                Pair("gcp.storage.operation", operation),
                Pair("rpc.method", method), Pair("network.path", "unknown")));
      };
  ASSERT_EQ(recorded.size(), 5);
  expect_entry(recorded[0], 3.0, "ReadObject",
               "google.storage.v2.Storage/ReadObject");
  expect_entry(recorded[1], 5.0, "WriteObject",
               "google.storage.v2.Storage/WriteObject");
  expect_entry(recorded[2], 5.0, "WriteObject",
               "google.storage.v2.Storage/BidiWriteObject");
  expect_entry(recorded[3], 5.0, "WriteObject",
               "google.storage.v2.Storage/BidiWriteObject");
  expect_entry(recorded[4], 3.0, "ReadObject",
               "google.storage.v2.Storage/BidiReadObject");
}

TEST_F(AsyncConnectionImplTest,
       StallDurationStartMaskedWithOkFinishReturnsInternal) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::storage::testing::MockAsyncBidiWriteObjectStream;
  using ::google::cloud::storage::testing::MockAsyncObjectMediaStream;
  using ::google::cloud::testing_util::MockCompletionQueueImpl;
  using ::google::cloud::testing_util::MockHistogram;
  using ::testing::_;
  using ::testing::DoubleNear;
  using ::testing::HasSubstr;
  using ::testing::StrictMock;

  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::vector<std::pair<double, std::map<std::string, std::string>>> recorded;
  EXPECT_CALL(*stall_hist, Record(_, _, _))
      .Times(2)
      .WillRepeatedly(
          [&recorded](double v,
                      opentelemetry::common::KeyValueIterable const& kv,
                      opentelemetry::context::Context const&) {
            recorded.emplace_back(v, ExtractStringMetricAttrs(kv));
          });
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "private.googleapis.com");

  auto mock = std::make_shared<MockStorageStub>();
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillRepeatedly([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  CompletionQueue cq(mock_cq);
  Options const opts = TestOptions(
      Options{}
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(0).clone())
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(6))
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(10)));
  std::shared_ptr<storage::AsyncConnection> conn =
      MakeAsyncConnection(cq, mock, opts, debug_metrics);

  auto make_masked_ok = [](auto* tag) {
    using StreamMock = std::remove_pointer_t<decltype(tag)>;
    auto stream = std::make_unique<StreamMock>();
    EXPECT_CALL(*stream, Start).WillOnce([] {
      return make_ready_future(true);
    });
    EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(1));
    EXPECT_CALL(*stream, Finish).WillOnce([] {
      return make_ready_future(Status{});
    });
    return stream;
  };

  EXPECT_CALL(*mock, AsyncReadObject).WillOnce([&] {
    return make_masked_ok(static_cast<MockAsyncObjectMediaStream*>(nullptr));
  });
  EXPECT_THAT(
      conn->ReadObjectRange({google::storage::v2::ReadObjectRequest{}, opts})
          .get(),
      StatusIs(StatusCode::kInternal, HasSubstr("could not open stream")));

  EXPECT_CALL(*mock, AsyncStartResumableWrite).WillOnce([] {
    google::storage::v2::StartResumableWriteResponse resp;
    resp.set_upload_id("upload-masked-ok");
    return make_ready_future(make_status_or(std::move(resp)));
  });
  EXPECT_CALL(*mock, AsyncBidiWriteObject).WillOnce([&] {
    return make_masked_ok(
        static_cast<MockAsyncBidiWriteObjectStream*>(nullptr));
  });
  EXPECT_THAT(
      conn->StartUnbufferedUpload(
              {google::storage::v2::StartResumableWriteRequest{}, opts})
          .get(),
      StatusIs(StatusCode::kInternal, HasSubstr("could not open stream")));
  ASSERT_EQ(recorded.size(), 2U);
  EXPECT_THAT(recorded[0].first, DoubleNear(6.0, 1e-9));
  EXPECT_EQ(recorded[0].second.at("gcp.storage.operation"), "ReadObject");
  EXPECT_EQ(recorded[0].second.at("rpc.method"),
            "google.storage.v2.Storage/ReadObject");
  EXPECT_THAT(recorded[1].first, DoubleNear(10.0, 1e-9));
  EXPECT_EQ(recorded[1].second.at("gcp.storage.operation"), "WriteObject");
  EXPECT_EQ(recorded[1].second.at("rpc.method"),
            "google.storage.v2.Storage/BidiWriteObject");
}

TEST_F(AsyncConnectionImplTest,
       InsertObjectStartMaskedWithOkFinishReturnsDeadlineExceeded) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::storage::testing::MockAsyncInsertStream;
  using ::google::cloud::testing_util::MockCompletionQueueImpl;
  using ::google::cloud::testing_util::MockHistogram;
  using ::testing::_;
  using ::testing::DoubleNear;
  using ::testing::StrictMock;

  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::vector<std::pair<double, std::map<std::string, std::string>>> recorded;
  EXPECT_CALL(*stall_hist, Record(_, _, _))
      .Times(2)
      .WillRepeatedly(
          [&recorded](double v,
                      opentelemetry::common::KeyValueIterable const& kv,
                      opentelemetry::context::Context const&) {
            recorded.emplace_back(v, ExtractStringMetricAttrs(kv));
          });
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "private.googleapis.com");

  auto mock = std::make_shared<MockStorageStub>();
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer)
      .WillOnce([] {
        return make_ready_future(
            make_status_or(std::chrono::system_clock::now()));
      })
      .WillOnce([] {
        return make_ready_future(
            StatusOr<std::chrono::system_clock::time_point>(
                Status(StatusCode::kCancelled, "start-ok")));
      })
      .WillOnce([] {
        return make_ready_future(
            make_status_or(std::chrono::system_clock::now()));
      });
  CompletionQueue cq(mock_cq);
  Options const opts = TestOptions(
      Options{}
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(0).clone())
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(10)));
  std::shared_ptr<storage::AsyncConnection> conn =
      MakeAsyncConnection(cq, mock, opts, debug_metrics);

  // Empty response after a stalled Start() is rewritten to DEADLINE_EXCEEDED.
  EXPECT_CALL(*mock, AsyncWriteObject)
      .WillOnce([] {
        auto stream = std::make_unique<MockAsyncInsertStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(1));
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          return make_ready_future(
              make_status_or(google::storage::v2::WriteObjectResponse{}));
        });
        return stream;
      })
      // Finalized resource returned when the final Write() races with
      // cancellation is preserved while still recording the stall.
      .WillOnce([] {
        auto stream = std::make_unique<MockAsyncInsertStream>();
        EXPECT_CALL(*stream, Start).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Write).WillOnce([] {
          return make_ready_future(true);
        });
        EXPECT_CALL(*stream, Cancel).Times(::testing::AtLeast(1));
        EXPECT_CALL(*stream, Finish).WillOnce([] {
          google::storage::v2::WriteObjectResponse resp;
          resp.mutable_resource()->set_name("finalized-object");
          return make_ready_future(make_status_or(std::move(resp)));
        });
        return stream;
      });

  EXPECT_THAT(conn->InsertObject({google::storage::v2::WriteObjectRequest{},
                                  storage::WritePayload("data"), opts})
                  .get(),
              StatusIs(StatusCode::kDeadlineExceeded));
  StatusOr<google::storage::v2::Object> finalized =
      conn->InsertObject({google::storage::v2::WriteObjectRequest{},
                          storage::WritePayload("data"), opts})
          .get();
  ASSERT_STATUS_OK(finalized);
  EXPECT_EQ(finalized->name(), "finalized-object");
  ASSERT_EQ(recorded.size(), 2U);
  for (std::pair<double, std::map<std::string, std::string>> const& entry :
       recorded) {
    EXPECT_THAT(entry.first, DoubleNear(10.0, 1e-9));
    EXPECT_EQ(entry.second.at("gcp.storage.operation"), "WriteObject");
    EXPECT_EQ(entry.second.at("rpc.method"),
              "google.storage.v2.Storage/WriteObject");
  }
}

TEST_F(AsyncConnectionImplTest, StallDurationRecordedAcrossRetries) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::storage::testing::MockAsyncObjectMediaStream;
  using ::google::cloud::testing_util::MockCompletionQueueImpl;
  using ::google::cloud::testing_util::MockHistogram;
  using ::testing::_;
  using ::testing::DoubleNear;
  using ::testing::StrictMock;

  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(6.0, 1e-9), _, _))
      .Times(2)
      .WillRepeatedly([](double,
                         opentelemetry::common::KeyValueIterable const& kv,
                         opentelemetry::context::Context const&) {
        std::map<std::string, std::string> const attrs =
            ExtractStringMetricAttrs(kv);
        EXPECT_EQ(attrs.at("gcp.storage.operation"), "ReadObject");
        EXPECT_EQ(attrs.at("rpc.method"),
                  "google.storage.v2.Storage/ReadObject");
      });
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "private.googleapis.com");

  auto mock = std::make_shared<MockStorageStub>();
  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillRepeatedly([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  CompletionQueue cq(mock_cq);
  Options const opts = TestOptions(
      Options{}
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(1).clone())
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(6)));
  std::shared_ptr<storage::AsyncConnection> conn =
      MakeAsyncConnection(cq, mock, opts, debug_metrics);

  EXPECT_CALL(*mock, AsyncReadObject).Times(2).WillRepeatedly([] {
    return MakeStalledStream<MockAsyncObjectMediaStream>(
        Status(StatusCode::kUnavailable, "stalled"));
  });
  EXPECT_THAT(
      conn->ReadObjectRange({google::storage::v2::ReadObjectRequest{}, opts})
          .get(),
      StatusIs(StatusCode::kUnavailable));

  // StartResumableWrite runs GrpcSetupOption once per attempt across retries
  // and passes unstripped options (retaining GrpcSetupOption) to the stub.
  auto retry_stub = std::make_shared<MockStorageStub>();
  int seen_options_with_setup = 0;
  EXPECT_CALL(*retry_stub, AsyncStartResumableWrite)
      .Times(2)
      .WillRepeatedly(
          [&seen_options_with_setup](
              CompletionQueue&, std::shared_ptr<grpc::ClientContext> const&,
              google::cloud::internal::ImmutableOptions const& call_opts,
              google::storage::v2::StartResumableWriteRequest const&) {
            if (call_opts->has<google::cloud::internal::GrpcSetupOption>()) {
              ++seen_options_with_setup;
            }
            return make_ready_future(
                StatusOr<google::storage::v2::StartResumableWriteResponse>(
                    Status(StatusCode::kUnavailable, "retry")));
          });
  std::shared_ptr<storage::AsyncConnection> retry_conn =
      MakeAsyncConnection(cq, retry_stub, opts, debug_metrics);
  int setup_calls = 0;
  EXPECT_THAT(
      retry_conn
          ->StartUnbufferedUpload(
              {google::storage::v2::StartResumableWriteRequest{},
               Options(opts).set<google::cloud::internal::GrpcSetupOption>(
                   [&setup_calls](grpc::ClientContext&) { ++setup_calls; })})
          .get(),
      StatusIs(StatusCode::kUnavailable));
  EXPECT_EQ(setup_calls, 2);
  EXPECT_EQ(seen_options_with_setup, 2);
}

TEST_F(AsyncConnectionImplTest, StallDurationRecordedForUnaryControlRpcs) {
  using ::google::cloud::storage::testing::ExtractContextMarker;
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::testing_util::MockCompletionQueueImpl;
  using ::google::cloud::testing_util::MockHistogram;
  using ::testing::_;
  using ::testing::DoubleNear;
  using ::testing::Pair;
  using ::testing::StrictMock;
  using ::testing::UnorderedElementsAre;

  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::map<std::string, std::string> start_attrs;
  std::map<std::string, std::string> query_attrs;
  EXPECT_CALL(*stall_hist, Record(DoubleNear(30.0, 1e-9), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{81});
        start_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillOnce([](double, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {})
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractContextMarker(ctx), std::int64_t{82});
        query_attrs = ExtractStringMetricAttrs(kv);
      })
      .WillOnce([](double, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {});
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "private.googleapis.com");

  AsyncSequencer<bool> sequencer;
  auto mock = std::make_shared<MockStorageStub>();
  using StartResp = StatusOr<google::storage::v2::StartResumableWriteResponse>;
  using QueryResp = StatusOr<google::storage::v2::QueryWriteStatusResponse>;
  std::chrono::system_clock::time_point observed_start_deadline;
  EXPECT_CALL(*mock, AsyncStartResumableWrite)
      .WillOnce([&sequencer] {
        return sequencer.PushBack("StartResumableWrite").then([](auto) {
          return StartResp(Status(StatusCode::kDeadlineExceeded, "timed out"));
        });
      })
      .WillOnce([] {
        return make_ready_future(
            StartResp(Status(StatusCode::kDeadlineExceeded, "unchanged")));
      })
      .WillOnce([] {
        return make_ready_future(
            StartResp(Status(StatusCode::kUnavailable, "try-again")));
      })
      .WillRepeatedly(
          [&observed_start_deadline](
              CompletionQueue&,
              std::shared_ptr<grpc::ClientContext> const& context,
              google::cloud::internal::ImmutableOptions const&,
              google::storage::v2::StartResumableWriteRequest const&) {
            observed_start_deadline = context->deadline();
            return make_ready_future(
                StartResp(Status(StatusCode::kDeadlineExceeded, "skipped")));
          });
  std::chrono::system_clock::time_point observed_query_deadline;
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce([&sequencer] {
        return sequencer.PushBack("QueryWriteStatus").then([](auto) {
          return QueryResp(Status(StatusCode::kDeadlineExceeded, "timed out"));
        });
      })
      .WillOnce([] {
        return make_ready_future(
            QueryResp(Status(StatusCode::kDeadlineExceeded, "unchanged")));
      })
      .WillOnce([] {
        return make_ready_future(
            QueryResp(Status(StatusCode::kUnavailable, "try-again")));
      })
      .WillRepeatedly([&observed_query_deadline](
                          CompletionQueue&,
                          std::shared_ptr<grpc::ClientContext> const& context,
                          google::cloud::internal::ImmutableOptions const&,
                          google::storage::v2::QueryWriteStatusRequest const&) {
        observed_query_deadline = context->deadline();
        return make_ready_future(
            QueryResp(Status(StatusCode::kDeadlineExceeded, "skipped")));
      });

  Options const base = TestOptions(
      Options{}
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(0).clone())
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(30)));
  CompletionQueue cq(std::make_shared<MockCompletionQueueImpl>());
  std::shared_ptr<storage::AsyncConnection> conn =
      MakeAsyncConnection(cq, mock, base, debug_metrics);

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
      pending_start;
  {
    auto token = opentelemetry::context::RuntimeContext::Attach(
        opentelemetry::context::Context("trace_marker", std::int64_t{81}));
    pending_start = conn->StartUnbufferedUpload(
        {google::storage::v2::StartResumableWriteRequest{}, base});
  }
  auto start_step = sequencer.PopFrontWithName();
  ASSERT_EQ(start_step.second, "StartResumableWrite");
  start_step.first.set_value(true);
  EXPECT_THAT(pending_start.get(), StatusIs(StatusCode::kDeadlineExceeded));

  // Metadata-only callback leaves deadline unchanged -> still records 30.0s,
  // and `GrpcSetupOption` runs only once per attempt (not once in
  // `AsyncRetryLoop` and again in `ApplyUnaryStallDeadline`).
  int setup_calls = 0;
  EXPECT_THAT(
      conn->StartUnbufferedUpload(
              {google::storage::v2::StartResumableWriteRequest{},
               Options(base).set<google::cloud::internal::GrpcSetupOption>(
                   [&setup_calls](grpc::ClientContext& c) {
                     ++setup_calls;
                     c.AddMetadata("x-test", "1");
                   })})
          .get(),
      StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_EQ(setup_calls, 1);
  EXPECT_THAT(conn->StartUnbufferedUpload(
                      {google::storage::v2::StartResumableWriteRequest{}, base})
                  .get(),
              StatusIs(StatusCode::kUnavailable));
  for (std::chrono::seconds timeout :
       {std::chrono::seconds(0), std::chrono::seconds(-1)}) {
    EXPECT_THAT(conn->StartUnbufferedUpload(
                        {google::storage::v2::StartResumableWriteRequest{},
                         Options(base).set<storage::TransferStallTimeoutOption>(
                             timeout)})
                    .get(),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  for (std::chrono::system_clock::time_point deadline :
       {std::chrono::system_clock::now() + std::chrono::hours(1),
        std::chrono::system_clock::now() + std::chrono::seconds(1),
        std::chrono::system_clock::time_point::max()}) {
    observed_start_deadline = std::chrono::system_clock::time_point{};
    EXPECT_THAT(
        conn->StartUnbufferedUpload(
                {google::storage::v2::StartResumableWriteRequest{},
                 Options(base).set<google::cloud::internal::GrpcSetupOption>(
                     [deadline](grpc::ClientContext& c) {
                       c.set_deadline(deadline);
                     })})
            .get(),
        StatusIs(StatusCode::kDeadlineExceeded));
    EXPECT_EQ(observed_start_deadline, deadline);
  }

  future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
      pending_query;
  {
    auto token = opentelemetry::context::RuntimeContext::Attach(
        opentelemetry::context::Context("trace_marker", std::int64_t{82}));
    pending_query = conn->ResumeUnbufferedUpload(
        {google::storage::v2::QueryWriteStatusRequest{}, base});
  }
  auto query_step = sequencer.PopFrontWithName();
  ASSERT_EQ(query_step.second, "QueryWriteStatus");
  query_step.first.set_value(true);
  EXPECT_THAT(pending_query.get(), StatusIs(StatusCode::kDeadlineExceeded));

  // Metadata-only poll callback leaves deadline unchanged -> still records.
  EXPECT_THAT(
      conn->ResumeUnbufferedUpload(
              {google::storage::v2::QueryWriteStatusRequest{},
               Options(base).set<google::cloud::internal::GrpcSetupPollOption>(
                   [](grpc::ClientContext& c) {
                     c.AddMetadata("x-test", "1");
                   })})
          .get(),
      StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(conn->ResumeUnbufferedUpload(
                      {google::storage::v2::QueryWriteStatusRequest{}, base})
                  .get(),
              StatusIs(StatusCode::kUnavailable));
  for (std::chrono::seconds timeout :
       {std::chrono::seconds(0), std::chrono::seconds(-1)}) {
    EXPECT_THAT(conn->ResumeUnbufferedUpload(
                        {google::storage::v2::QueryWriteStatusRequest{},
                         Options(base).set<storage::TransferStallTimeoutOption>(
                             timeout)})
                    .get(),
                StatusIs(StatusCode::kDeadlineExceeded));
  }
  for (std::chrono::system_clock::time_point deadline :
       {std::chrono::system_clock::now() + std::chrono::hours(1),
        std::chrono::system_clock::now() + std::chrono::seconds(1),
        std::chrono::system_clock::time_point::max()}) {
    observed_query_deadline = std::chrono::system_clock::time_point{};
    EXPECT_THAT(conn->ResumeUnbufferedUpload(
                        {google::storage::v2::QueryWriteStatusRequest{},
                         Options(base)
                             .set<google::cloud::internal::GrpcSetupPollOption>(
                                 [deadline](grpc::ClientContext& c) {
                                   c.set_deadline(deadline);
                                 })})
                    .get(),
                StatusIs(StatusCode::kDeadlineExceeded));
    EXPECT_EQ(observed_query_deadline, deadline);
  }
  // Finite deadline set earlier via `GrpcSetupOption` (in `AsyncRetryLoop`) is
  // preserved unchanged by `ApplyUnaryRpcDeadline` and records no stall.
  for (std::chrono::system_clock::time_point deadline :
       {std::chrono::system_clock::now() + std::chrono::seconds(5),
        std::chrono::system_clock::now() + std::chrono::hours(1)}) {
    observed_query_deadline = std::chrono::system_clock::time_point{};
    EXPECT_THAT(
        conn->ResumeUnbufferedUpload(
                {google::storage::v2::QueryWriteStatusRequest{},
                 Options(base).set<google::cloud::internal::GrpcSetupOption>(
                     [deadline](grpc::ClientContext& c) {
                       c.set_deadline(deadline);
                     })})
            .get(),
        StatusIs(StatusCode::kDeadlineExceeded));
    EXPECT_EQ(observed_query_deadline, deadline);
  }

  // Null debug_metrics ignores kDeadlineExceeded on both unary RPCs.
  std::shared_ptr<storage::AsyncConnection> null_conn =
      MakeAsyncConnection(cq, mock, base);
  EXPECT_THAT(null_conn
                  ->StartUnbufferedUpload(
                      {google::storage::v2::StartResumableWriteRequest{}, base})
                  .get(),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(null_conn
                  ->ResumeUnbufferedUpload(
                      {google::storage::v2::QueryWriteStatusRequest{}, base})
                  .get(),
              StatusIs(StatusCode::kDeadlineExceeded));

  std::string const expected_version =
      absl::StrCat(version_major(), ".", version_minor(), ".", version_patch());
  EXPECT_THAT(
      start_attrs,
      UnorderedElementsAre(
          Pair("gcp.client.version", expected_version),
          Pair("gcp.client.artifact", "google-cloud-cpp"),
          Pair("gcp.client.service", "storage"),
          Pair("server.address", "private.googleapis.com"),
          Pair("rpc.system.name", "grpc"),
          Pair("gcp.storage.operation", "WriteObject"),
          Pair("rpc.method", "google.storage.v2.Storage/StartResumableWrite"),
          Pair("network.path", "unknown")));
  EXPECT_THAT(
      query_attrs,
      UnorderedElementsAre(
          Pair("gcp.client.version", expected_version),
          Pair("gcp.client.artifact", "google-cloud-cpp"),
          Pair("gcp.client.service", "storage"),
          Pair("server.address", "private.googleapis.com"),
          Pair("rpc.system.name", "grpc"),
          Pair("gcp.storage.operation", "WriteObject"),
          Pair("rpc.method", "google.storage.v2.Storage/QueryWriteStatus"),
          Pair("network.path", "unknown")));
}

TEST_F(AsyncConnectionImplTest, LoopbackPeerRecordsCloudpathNetworkPath) {
  using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
  using ::google::cloud::storage::testing::MakeStallDebugRequestMetrics;
  using ::google::cloud::storage::testing::MockAsyncObjectMediaStream;
  using ::google::cloud::testing_util::MockCompletionQueueImpl;
  using ::google::cloud::testing_util::MockHistogram;
  using ::testing::_;
  using ::testing::DoubleNear;
  using ::testing::StrictMock;

  grpc::ServerBuilder builder;
  grpc::AsyncGenericService generic_service;
  builder.RegisterAsyncGenericService(&generic_service);
  int selected_port = 0;
  builder.AddListeningPort("localhost:0", grpc::InsecureServerCredentials(),
                           &selected_port);
  std::unique_ptr<grpc::ServerCompletionQueue> srv_cq =
      builder.AddCompletionQueue();
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);

  struct ServerCall {
    grpc::GenericServerContext ctx;
    grpc::GenericServerAsyncReaderWriter stream{&ctx};
    int finish_tag = 0;
  };
  std::array<ServerCall, 2> calls;
  for (ServerCall& call : calls) {
    generic_service.RequestCall(&call.ctx, &call.stream, srv_cq.get(),
                                srv_cq.get(), &call);
  }
  std::thread srv_thread([&] {
    void* tag = nullptr;
    bool ok = false;
    while (srv_cq->Next(&tag, &ok)) {
      if (!ok) continue;
      for (ServerCall& call : calls) {
        if (tag == &call) {
          call.stream.Finish(grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED,
                                          "server deadline"),
                             &call.finish_tag);
          break;
        }
      }
    }
  });
  struct ServerGuard {
    grpc::Server* server;
    grpc::ServerCompletionQueue* cq;
    std::thread* thread;
    ~ServerGuard() {
      server->Shutdown();
      cq->Shutdown();
      if (thread->joinable()) thread->join();
    }
  } const server_guard{server.get(), srv_cq.get(), &srv_thread};

  std::shared_ptr<grpc::Channel> channel =
      grpc::CreateChannel("localhost:" + std::to_string(selected_port),
                          grpc::InsecureChannelCredentials());
  if (!channel->WaitForConnected(std::chrono::system_clock::now() +
                                 std::chrono::seconds(10))) {
    GTEST_SKIP();
  }

  auto populate_peer = [&channel](grpc::ClientContext& ctx) {
    grpc::GenericStub generic(channel);
    grpc::ByteBuffer req;
    grpc::ByteBuffer resp;
    grpc::CompletionQueue cli_cq;
    auto call = generic.PrepareUnaryCall(&ctx, "/test/Call", req, &cli_cq);
    call->StartCall();
    grpc::Status status;
    int finish_tag = 0;
    call->Finish(&resp, &status, &finish_tag);
    void* tag = nullptr;
    bool ok = false;
    cli_cq.Next(&tag, &ok);
    call.reset();
    cli_cq.Shutdown();
    while (cli_cq.Next(&tag, &ok)) {
    }
  };

  std::vector<std::string> recorded_paths;
  auto stall_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*stall_hist, Record(DoubleNear(30.0, 1e-9), _, _))
      .Times(2)
      .WillRepeatedly([&](double,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        recorded_paths.push_back(ExtractStringMetricAttrs(kv)["network.path"]);
      });
  std::shared_ptr<DebugRequestMetrics> debug_metrics =
      MakeStallDebugRequestMetrics(std::move(stall_hist),
                                   "private.googleapis.com");

  auto mock = std::make_shared<MockStorageStub>();
  EXPECT_CALL(*mock, AsyncQueryWriteStatus)
      .WillOnce([&](CompletionQueue&,
                    std::shared_ptr<grpc::ClientContext> const& ctx,
                    google::cloud::internal::ImmutableOptions const&,
                    google::storage::v2::QueryWriteStatusRequest const&) {
        populate_peer(*ctx);
        return make_ready_future(
            StatusOr<google::storage::v2::QueryWriteStatusResponse>(
                Status(StatusCode::kDeadlineExceeded, "timed out")));
      });
  EXPECT_CALL(*mock, AsyncReadObject)
      .WillOnce([&](CompletionQueue const&,
                    std::shared_ptr<grpc::ClientContext> const& ctx,
                    google::cloud::internal::ImmutableOptions const&,
                    google::storage::v2::ReadObjectRequest const&) {
        populate_peer(*ctx);
        return MakeStalledStream<MockAsyncObjectMediaStream>(
            Status(StatusCode::kCancelled, "stalled"));
      });

  auto mock_cq = std::make_shared<MockCompletionQueueImpl>();
  EXPECT_CALL(*mock_cq, MakeRelativeTimer).WillRepeatedly([] {
    return make_ready_future(make_status_or(std::chrono::system_clock::now()));
  });
  CompletionQueue cq(mock_cq);
  Options const opts = TestOptions(
      Options{}
          .set<storage::AsyncRetryPolicyOption>(
              storage::LimitedErrorCountAsyncRetryPolicy(0).clone())
          .set<storage::TransferStallTimeoutOption>(std::chrono::seconds(30))
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(30))
          .set<storage::DownloadStallMinimumRateOption>(0));
  std::shared_ptr<storage::AsyncConnection> conn =
      MakeAsyncConnection(cq, mock, opts, debug_metrics);
  EXPECT_THAT(conn->ResumeUnbufferedUpload(
                      {google::storage::v2::QueryWriteStatusRequest{}, opts})
                  .get(),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(
      conn->ReadObjectRange({google::storage::v2::ReadObjectRequest{}, opts})
          .get(),
      StatusIs(StatusCode::kCancelled));
  EXPECT_THAT(recorded_paths, ::testing::ElementsAre("cloudpath", "cloudpath"));

  // Negative stall timeout with large min rate must clamp to 0 (no wraparound).
  EXPECT_CALL(*mock, AsyncReadObject).WillOnce([] {
    auto stream = std::make_unique<MockAsyncObjectMediaStream>();
    EXPECT_CALL(*stream, Start).WillOnce([] {
      return make_ready_future(false);
    });
    EXPECT_CALL(*stream, Finish).WillOnce([] {
      return make_ready_future(Status(StatusCode::kCancelled, "done"));
    });
    return stream;
  });
  Options const neg_opts =
      Options(opts)
          .set<storage::DownloadStallTimeoutOption>(std::chrono::seconds(-1))
          .set<storage::DownloadStallMinimumRateOption>(
              2 * google::storage::v2::ServiceConstants::MAX_READ_CHUNK_BYTES);
  EXPECT_THAT(conn->ReadObjectRange(
                      {google::storage::v2::ReadObjectRequest{}, neg_opts})
                  .get(),
              StatusIs(StatusCode::kCancelled));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

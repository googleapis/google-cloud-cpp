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

// Getting vcpkg, cmake, and opentelemetry to actually build with the STL
// enabled is more trouble than it's worth for these unit tests.
#if !defined(_WIN32) && !defined(__MACH__)
#ifdef GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS

#include "google/cloud/bigtable/internal/table_schema_metrics.h"
#include "google/cloud/bigtable/options.h"
#include "google/cloud/bigtable/version.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/opentelemetry_attributes.h"
#include "google/cloud/testing_util/validate_metadata.h"
#include "absl/strings/escaping.h"
#include "google/bigtable/v2/peer_info.pb.h"
#include <gmock/gmock.h>
#include <opentelemetry/context/runtime_context.h>
#include <cstdint>
#include <memory>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::FakeSteadyClock;
using ::google::cloud::testing_util::MakeAttributesMap;
using ::google::cloud::testing_util::MockCounter;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::MockMeter;
using ::google::cloud::testing_util::MockMeterProvider;
using ::google::cloud::testing_util::SetServerMetadata;

using ::testing::A;
using ::testing::Eq;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

TEST(LabelMap, IntoLabelMap) {
  TableResourceLabels r{"my-project", "my-instance", "my-table", "my-cluster",
                        "my-zone"};
  TableDataLabels d{"my-method",     "my-streaming",   "my-client-name",
                    "my-client-uid", "my-app-profile", "my-status"};
  auto label_map = IntoLabelMap(r, d);
  EXPECT_THAT(
      label_map,
      UnorderedElementsAre(
          Pair("project_id", "my-project"), Pair("instance", "my-instance"),
          Pair("table", "my-table"), Pair("cluster", "my-cluster"),
          Pair("zone", "my-zone"), Pair("method", "my-method"),
          Pair("streaming", "my-streaming"),
          Pair("client_name", "my-client-name"),
          Pair("client_uid", "my-client-uid"),
          Pair("app_profile", "my-app-profile"), Pair("status", "my-status")));
}

TEST(LabelMap, IntoLabelMapWithDefaults) {
  TableResourceLabels r{"my-project", "my-instance", "my-table", "", ""};
  TableDataLabels d{"my-method",     "my-streaming",   "my-client-name",
                    "my-client-uid", "my-app-profile", "my-status"};
  auto label_map = IntoLabelMap(r, d);
  EXPECT_THAT(
      label_map,
      UnorderedElementsAre(
          Pair("project_id", "my-project"), Pair("instance", "my-instance"),
          Pair("table", "my-table"), Pair("cluster", "<unspecified>"),
          Pair("zone", "global"), Pair("method", "my-method"),
          Pair("streaming", "my-streaming"),
          Pair("client_name", "my-client-name"),
          Pair("client_uid", "my-client-uid"),
          Pair("app_profile", "my-app-profile"), Pair("status", "my-status")));
}

TEST(GetResponseParamsFromMetadata, NonEmptyHeader) {
  google::bigtable::v2::ResponseParams expected_response_params;
  expected_response_params.set_cluster_id("my-cluster");
  expected_response_params.set_zone_id("my-zone");
  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  server_metadata.trailers.emplace(
      "x-goog-ext-425905942-bin", expected_response_params.SerializeAsString());
  SetServerMetadata(client_context, server_metadata);

  auto result = GetResponseParamsFromTrailingMetadata(client_context);
  ASSERT_TRUE(result);
  EXPECT_THAT(result->cluster_id(), Eq("my-cluster"));
  EXPECT_THAT(result->zone_id(), Eq("my-zone"));
}

TEST(GetResponseParamsFromMetadata, EmptyHeader) {
  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  SetServerMetadata(client_context, server_metadata);

  auto result = GetResponseParamsFromTrailingMetadata(client_context);
  EXPECT_FALSE(result);
}

struct CreateServerMetadataOptions {
  bool include_peer_info = true;
  bool include_response_params = true;
};

// Helper function to create server metadata by populating the initial and
// trailers based on the options.
void CreateServerMetadata(grpc::ClientContext& client_context,
                          CreateServerMetadataOptions const& options =
                              CreateServerMetadataOptions{}) {
  RpcMetadata server_metadata;
  if (options.include_peer_info) {
    google::bigtable::v2::PeerInfo peer_info;
    peer_info.set_transport_type(
        google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS);
    peer_info.set_application_frontend_region("my-region");
    peer_info.set_application_frontend_subzone("my-subzone");
    server_metadata.headers.emplace(
        "bigtable-peer-info",
        absl::WebSafeBase64Escape(peer_info.SerializeAsString()));
  }
  if (options.include_response_params) {
    google::bigtable::v2::ResponseParams expected_response_params;
    expected_response_params.set_cluster_id("my-cluster");
    expected_response_params.set_zone_id("my-zone");
    server_metadata.trailers.emplace(
        "x-goog-ext-425905942-bin",
        expected_response_params.SerializeAsString());
  }

  SetServerMetadata(client_context, server_metadata);
}

TEST(GetPeerInfoFromMetadata, NonEmptyHeaderInitial) {
  grpc::ClientContext client_context;
  CreateServerMetadata(client_context,
                       CreateServerMetadataOptions{true, false});

  auto result = GetPeerInfoFromServerMetadata(client_context);
  ASSERT_TRUE(result);
  EXPECT_THAT(result->transport_type(),
              Eq(google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS));
  EXPECT_THAT(result->application_frontend_region(), Eq("my-region"));
  EXPECT_THAT(result->application_frontend_subzone(), Eq("my-subzone"));
}

TEST(GetPeerInfoFromMetadata, NonEmptyHeaderTrailers) {
  grpc::ClientContext client_context;
  google::bigtable::v2::PeerInfo peer_info;
  peer_info.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS);
  peer_info.set_application_frontend_region("my-region");
  peer_info.set_application_frontend_subzone("my-subzone");
  RpcMetadata server_metadata;
  // Set the trailers instead of headers to test that the function handles
  // both.
  server_metadata.trailers.emplace(
      "bigtable-peer-info",
      absl::WebSafeBase64Escape(peer_info.SerializeAsString()));
  SetServerMetadata(client_context, server_metadata);

  auto result = GetPeerInfoFromServerMetadata(client_context);
  ASSERT_TRUE(result);
  EXPECT_THAT(result->transport_type(),
              Eq(google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS));
  EXPECT_THAT(result->application_frontend_region(), Eq("my-region"));
  EXPECT_THAT(result->application_frontend_subzone(), Eq("my-subzone"));
}

TEST(GetPeerInfoFromMetadata, EmptyHeader) {
  grpc::ClientContext client_context;
  // The server metadata is empty when both options are false.
  CreateServerMetadata(client_context,
                       CreateServerMetadataOptions{false, false});

  EXPECT_THAT(GetPeerInfoFromServerMetadata(client_context), Eq(std::nullopt));
}

TEST(GetPeerInfoFromMetadata, EmptyStringInitial) {
  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("bigtable-peer-info", "");
  SetServerMetadata(client_context, server_metadata);

  auto result = GetPeerInfoFromServerMetadata(client_context);
  ASSERT_TRUE(result);
  EXPECT_THAT(result->transport_type(),
              Eq(google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_UNKNOWN));
  EXPECT_THAT(result->application_frontend_region(), Eq(""));
  EXPECT_THAT(result->application_frontend_subzone(), Eq(""));
}

TEST(GetPeerInfoFromMetadata, EmptyStringTrailers) {
  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  server_metadata.trailers.emplace("bigtable-peer-info", "");
  SetServerMetadata(client_context, server_metadata);

  auto result = GetPeerInfoFromServerMetadata(client_context);
  ASSERT_TRUE(result);
  EXPECT_THAT(result->transport_type(),
              Eq(google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_UNKNOWN));
  EXPECT_THAT(result->application_frontend_region(), Eq(""));
  EXPECT_THAT(result->application_frontend_subzone(), Eq(""));
}

TEST(GetPeerInfoFromMetadata, InvalidBase64Initial) {
  {
    grpc::ClientContext client_context;
    RpcMetadata server_metadata;
    server_metadata.headers.emplace("bigtable-peer-info", "invalid-base64!");
    SetServerMetadata(client_context, server_metadata);

    EXPECT_THAT(GetPeerInfoFromServerMetadata(client_context),
                Eq(std::nullopt));
  }
  {
    grpc::ClientContext client_context;
    RpcMetadata server_metadata;
    server_metadata.headers.emplace("bigtable-peer-info",
                                    "invalid+websafe/base64");
    SetServerMetadata(client_context, server_metadata);

    EXPECT_THAT(GetPeerInfoFromServerMetadata(client_context),
                Eq(std::nullopt));
  }
}

TEST(GetPeerInfoFromMetadata, InvalidBase64Trailers) {
  {
    grpc::ClientContext client_context;
    RpcMetadata server_metadata;
    server_metadata.trailers.emplace("bigtable-peer-info", "invalid-base64!");
    SetServerMetadata(client_context, server_metadata);

    EXPECT_THAT(GetPeerInfoFromServerMetadata(client_context),
                Eq(std::nullopt));
  }
  {
    grpc::ClientContext client_context;
    RpcMetadata server_metadata;
    server_metadata.trailers.emplace("bigtable-peer-info",
                                     "invalid+websafe/base64");
    SetServerMetadata(client_context, server_metadata);

    EXPECT_THAT(GetPeerInfoFromServerMetadata(client_context),
                Eq(std::nullopt));
  }
}

void SetClusterZone(grpc::ClientContext& client_context) {
  CreateServerMetadata(client_context,
                       CreateServerMetadataOptions{false, true});
}

TEST(OperationLatencyTest, FirstAttemptSuccess) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(10.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("operation_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  OperationLatency operation_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = operation_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(OperationLatencyTest, ThirdAttemptSuccess) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(20.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("operation_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  OperationLatency operation_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = operation_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());

  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(
      otel_context, client_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});

  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(
      otel_context, client_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});

  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});

  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(OperationLatencyTest, UsesDefaultClusterAndZone) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(10.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("streaming", "my-streaming"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("operation_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  OperationLatency operation_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = operation_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(OperationLatencyTest, KeepsStickyClusterAndZoneAcrossFailedRetry) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(15.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("operation_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  OperationLatency operation_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  std::unique_ptr<TableSchemaMetric> clone =
      operation_latency.clone(resource_labels, data_labels);

  grpc::ClientContext attempt_1_context;
  SetClusterZone(attempt_1_context);
  grpc::ClientContext attempt_2_context;

  opentelemetry::context::Context otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(
      otel_context, attempt_1_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(
      otel_context, attempt_2_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kUnavailable,
                                                    "unavailable"}});
}

TEST(OperationLatencyTest, OnDoneWithoutPreCallDoesNotRecord) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .Times(0);

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("operation_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  OperationLatency operation_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = operation_latency.clone(resource_labels, data_labels);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(std::chrono::steady_clock::time_point{} +
                 std::chrono::hours(100));
  clone->OnDone(otel_context,
                {clock->Now(), Status{StatusCode::kPermissionDenied, "fail"}});
}

TEST(AttemptLatencyTest, NoRetry) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.234));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("attempt_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  AttemptLatency attempt_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = attempt_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(AttemptLatencyTest, ThreeAttempts) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(2.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(3.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("attempt_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  AttemptLatency attempt_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = attempt_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(1));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(2));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(3));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(AttemptLatencyTest, UsesDefaultClusterAndZone) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.234));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("streaming", "my-streaming"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("attempt_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  AttemptLatency attempt_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = attempt_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(AttemptLatencyTest, ResetsClusterAndZoneWhenResponseParamsMissingOnRetry) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(2.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("streaming", "my-streaming"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("attempt_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  AttemptLatency attempt_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  std::unique_ptr<TableSchemaMetric> clone =
      attempt_latency.clone(resource_labels, data_labels);

  grpc::ClientContext attempt_1_context;
  SetClusterZone(attempt_1_context);
  grpc::ClientContext attempt_2_context;

  opentelemetry::context::Context otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(1));
  clone->PostCall(
      otel_context, attempt_1_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(2));
  clone->PostCall(
      otel_context, attempt_2_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
}

TEST(AttemptLatency2Test, NoRetry) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.234));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile"),
                Pair("transport_type", "transport_type_direct_access"),
                Pair("transport_region", "my-region"),
                Pair("transport_subzone", "my-subzone")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("attempt_latencies2"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  AttemptLatency2 attempt_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = attempt_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  CreateServerMetadata(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(AttemptLatency2Test, ThreeAttempts) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile"),
                Pair("transport_type", "transport_type_direct_access"),
                Pair("transport_region", "my-region"),
                Pair("transport_subzone", "my-subzone")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(2.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile"),
                Pair("transport_type", "transport_type_direct_access"),
                Pair("transport_region", "my-region"),
                Pair("transport_subzone", "my-subzone")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(3.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile"),
                Pair("transport_type", "transport_type_direct_access"),
                Pair("transport_region", "my-region"),
                Pair("transport_subzone", "my-subzone")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("attempt_latencies2"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  AttemptLatency2 attempt_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = attempt_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  CreateServerMetadata(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(1));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(2));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(3));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(AttemptLatency2Test, UsesDefaultClusterAndZone) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.234));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("streaming", "my-streaming"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile"),
                Pair("transport_type", "transport_type_direct_access"),
                Pair("transport_region", "my-region"),
                Pair("transport_subzone", "my-subzone")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("attempt_latencies2"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  AttemptLatency2 attempt_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = attempt_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  CreateServerMetadata(client_context,
                       CreateServerMetadataOptions{true, false});

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(AttemptLatency2Test,
     ResetsClusterAndZoneWhenResponseParamsMissingOnRetry) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile"),
                Pair("transport_type", "transport_type_direct_access"),
                Pair("transport_region", "my-region"),
                Pair("transport_subzone", "my-subzone")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(2.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("streaming", "my-streaming"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile"),
                Pair("transport_type", "transport_type_unknown"),
                Pair("transport_region", ""), Pair("transport_subzone", "")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("attempt_latencies2"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  AttemptLatency2 attempt_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  std::unique_ptr<TableSchemaMetric> clone =
      attempt_latency.clone(resource_labels, data_labels);

  grpc::ClientContext attempt_1_context;
  CreateServerMetadata(attempt_1_context);
  grpc::ClientContext attempt_2_context;
  SetServerMetadata(attempt_2_context, RpcMetadata{});

  opentelemetry::context::Context otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(1));
  clone->PostCall(
      otel_context, attempt_1_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(2));
  clone->PostCall(
      otel_context, attempt_2_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
}

TEST(RetryCountTest, NoRetry) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("retry_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  RetryCount retry_count("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = retry_count.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(RetryCountTest, ThreeAttempts) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(2));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("retry_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  RetryCount retry_count("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = retry_count.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::microseconds(1));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::microseconds(2));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->PreCall(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::microseconds(3));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(RetryCountTest, UsesDefaultClusterAndZone) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("retry_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  RetryCount retry_count("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = retry_count.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(100));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(FirstResponseLatency, Success) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(2.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("first_response_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  FirstResponseLatency first_response_latency("my-instrument-scope",
                                              mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = first_response_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  // Verify that only the first response is recorded.
  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(2));
  clone->ElementDelivery(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->ElementDelivery(otel_context, {clock->Now(), false});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(FirstResponseLatency, NoDataReceived) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .Times(0);

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("first_response_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  FirstResponseLatency first_response_latency("my-instrument-scope",
                                              mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = first_response_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  // ElementDelivery is not called.
  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->PostCall(
      otel_context, client_context,
      {clock->Now(), Status{StatusCode::kDeadlineExceeded, "timeout"}});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->OnDone(
      otel_context,
      {clock->Now(), Status{StatusCode::kDeadlineExceeded, "timeout"}});
}

TEST(FirstResponseLatency, ElementDeliveryWithoutPreCallDoesNotRecord) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .Times(0);

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("first_response_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  FirstResponseLatency first_response_latency("my-instrument-scope",
                                              mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  std::unique_ptr<TableSchemaMetric> clone =
      first_response_latency.clone(resource_labels, data_labels);

  opentelemetry::context::Context otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();
  clock->SetTime(std::chrono::steady_clock::time_point{} +
                 std::chrono::hours(100));

  clone->ElementDelivery(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(FirstResponseLatency, UsesDefaultClusterAndZone) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(2.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("first_response_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  FirstResponseLatency first_response_latency("my-instrument-scope",
                                              mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = first_response_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->PreCall(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(2));
  clone->ElementDelivery(otel_context, {clock->Now(), true});
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(GetServerLatencyFromInitialMetadata, NonEmptyHeader) {
  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("server-timing", "gfet4t7; dur=10.5");
  SetServerMetadata(client_context, server_metadata);

  auto result = GetServerLatencyFromInitialMetadata(client_context);
  ASSERT_TRUE(result);
  EXPECT_THAT(result, Eq(10.5));
}

TEST(GetServerLatencyFromInitialMetadata, EmptyHeader) {
  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  SetServerMetadata(client_context, server_metadata);

  auto result = GetServerLatencyFromInitialMetadata(client_context);
  EXPECT_FALSE(result);
}

TEST(GetServerLatencyFromInitialMetadata, MultipleDurValuesInHeader) {
  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("server-timing",
                                  " gfet4t7; dur=2.1, gcp; dur=123");
  SetServerMetadata(client_context, server_metadata);

  auto result = GetServerLatencyFromInitialMetadata(client_context);
  ASSERT_TRUE(result);
  EXPECT_THAT(result, Eq(2.1));
}

TEST(GetServerLatencyFromInitialMetadata, NoGfePresent) {
  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("server-timing", "gcp; dur=123");
  SetServerMetadata(client_context, server_metadata);

  auto result = GetServerLatencyFromInitialMetadata(client_context);
  EXPECT_FALSE(result);
}

TEST(ServerLatency, SingleSuccess) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(15.013));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("server_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ServerLatency server_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = server_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  google::bigtable::v2::ResponseParams response_params;
  response_params.set_cluster_id("my-cluster");
  response_params.set_zone_id("my-zone");
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("server-timing", "gfet4t7; dur=15.013");
  server_metadata.trailers.emplace("x-goog-ext-425905942-bin",
                                   response_params.SerializeAsString());
  SetServerMetadata(client_context, server_metadata);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(ServerLatency, UsesDefaultClusterAndZone) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(15.013));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("streaming", "my-streaming"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });
  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("server_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ServerLatency server_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = server_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("server-timing", "gfet4t7; dur=15.013");
  SetServerMetadata(client_context, server_metadata);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  clone->PostCall(
      otel_context, client_context,
      {std::chrono::steady_clock::now(), Status{StatusCode::kOk, "ok"}});
}

TEST(ServerLatency, TwoAttempts) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(15.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "OK"), Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(10.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "DEADLINE_EXCEEDED"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("server_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ServerLatency server_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = server_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  google::bigtable::v2::ResponseParams response_params;
  response_params.set_cluster_id("my-cluster");
  response_params.set_zone_id("my-zone");
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("server-timing", "gfet4t7; dur=15");
  server_metadata.trailers.emplace("x-goog-ext-425905942-bin",
                                   response_params.SerializeAsString());
  SetServerMetadata(client_context, server_metadata);

  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  grpc::ClientContext client_context_two;
  RpcMetadata server_metadata_two;
  server_metadata_two.headers.emplace("server-timing", "gfet4t7; dur=10");
  server_metadata_two.trailers.emplace("x-goog-ext-425905942-bin",
                                       response_params.SerializeAsString());
  SetServerMetadata(client_context_two, server_metadata_two);
  clone->PostCall(
      otel_context, client_context_two,
      {clock->Now(), Status{StatusCode::kDeadlineExceeded, "timeout"}});
}

TEST(ServerLatency, NoServerTiming) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .Times(0);

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("server_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ServerLatency server_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = server_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(ServerLatency, ResetsClusterAndZoneWhenResponseParamsMissingOnRetry) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(15.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("streaming", "my-streaming"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(10.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("streaming", "my-streaming"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("server_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ServerLatency server_latency("my-instrument-scope", mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  std::unique_ptr<TableSchemaMetric> clone =
      server_latency.clone(resource_labels, data_labels);

  grpc::ClientContext attempt_1_context;
  google::bigtable::v2::ResponseParams response_params;
  response_params.set_cluster_id("my-cluster");
  response_params.set_zone_id("my-zone");
  RpcMetadata metadata_1;
  metadata_1.headers.emplace("server-timing", "gfet4t7; dur=15");
  metadata_1.trailers.emplace("x-goog-ext-425905942-bin",
                              response_params.SerializeAsString());
  SetServerMetadata(attempt_1_context, metadata_1);

  grpc::ClientContext attempt_2_context;
  RpcMetadata metadata_2;
  metadata_2.headers.emplace("server-timing", "gfet4t7; dur=10");
  SetServerMetadata(attempt_2_context, metadata_2);

  opentelemetry::context::Context otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clone->PostCall(
      otel_context, attempt_1_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PostCall(
      otel_context, attempt_2_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
}

TEST(IsConnectivityErrorTest, ThreeSignalRule) {
  {
    grpc::ClientContext empty_context;
    SetServerMetadata(empty_context, RpcMetadata{});
    EXPECT_FALSE(
        IsConnectivityError(Status{StatusCode::kOk, "ok"}, empty_context));
    EXPECT_FALSE(IsConnectivityError(
        Status{StatusCode::kDeadlineExceeded, "timeout"}, empty_context));
    EXPECT_TRUE(IsConnectivityError(
        Status{StatusCode::kUnavailable, "unavailable"}, empty_context));
  }
  {
    grpc::ClientContext gfe_context;
    RpcMetadata metadata;
    metadata.headers.emplace("server-timing", "gfet4t7; dur=15");
    SetServerMetadata(gfe_context, metadata);
    EXPECT_FALSE(IsConnectivityError(
        Status{StatusCode::kUnavailable, "unavailable"}, gfe_context));
  }
  {
    grpc::ClientContext peer_info_header_context;
    CreateServerMetadata(peer_info_header_context,
                         CreateServerMetadataOptions{true, false});
    EXPECT_FALSE(
        IsConnectivityError(Status{StatusCode::kUnavailable, "unavailable"},
                            peer_info_header_context));
  }
  {
    grpc::ClientContext peer_info_trailer_context;
    google::bigtable::v2::PeerInfo peer_info;
    peer_info.set_transport_type(
        google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS);
    RpcMetadata metadata;
    metadata.trailers.emplace(
        "bigtable-peer-info",
        absl::WebSafeBase64Escape(peer_info.SerializeAsString()));
    SetServerMetadata(peer_info_trailer_context, metadata);
    EXPECT_FALSE(
        IsConnectivityError(Status{StatusCode::kUnavailable, "unavailable"},
                            peer_info_trailer_context));
  }
  {
    grpc::ClientContext invalid_peer_info_context;
    RpcMetadata metadata;
    metadata.headers.emplace("bigtable-peer-info", "invalid-base64!");
    SetServerMetadata(invalid_peer_info_context, metadata);
    EXPECT_TRUE(
        IsConnectivityError(Status{StatusCode::kUnavailable, "unavailable"},
                            invalid_peer_info_context));
  }
  {
    grpc::ClientContext response_params_context;
    SetClusterZone(response_params_context);
    EXPECT_FALSE(
        IsConnectivityError(Status{StatusCode::kUnavailable, "unavailable"},
                            response_params_context));
  }
}

TEST(ConnectivityErrorCount, MissingResourceLabels) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .Times(4)
      .WillRepeatedly(
          [](std::uint64_t value,
             opentelemetry::common::KeyValueIterable const& attributes,
             opentelemetry::context::Context const&) {
            EXPECT_THAT(value, Eq(0));
            EXPECT_THAT(
                MakeAttributesMap(attributes),
                UnorderedElementsAre(
                    Pair("project_id", "my-project-id"),
                    Pair("instance", "my-instance"),
                    Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                    Pair("zone", "global"), Pair("method", "my-method"),
                    Pair("status", "OK"), Pair("client_name", "my-client-name"),
                    Pair("client_uid", "my-client-uid"),
                    Pair("app_profile", "my-app-profile")));
          });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("connectivity_error_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ConnectivityErrorCount connectivity_error_count("my-instrument-scope",
                                                  mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = connectivity_error_count.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("server-timing", "gfet4t7; dur=15");
  SetServerMetadata(client_context, server_metadata);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(ConnectivityErrorCount, Success) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("connectivity_error_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ConnectivityErrorCount connectivity_error_count("my-instrument-scope",
                                                  mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = connectivity_error_count.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  google::bigtable::v2::ResponseParams response_params;
  response_params.set_cluster_id("my-cluster");
  response_params.set_zone_id("my-zone");
  RpcMetadata server_metadata;
  server_metadata.headers.emplace("server-timing", "gfet4t7; dur=15");
  server_metadata.trailers.emplace("x-goog-ext-425905942-bin",
                                   response_params.SerializeAsString());
  SetServerMetadata(client_context, server_metadata);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(ConnectivityErrorCount, OkAndMissingServerTiming) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("connectivity_error_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ConnectivityErrorCount connectivity_error_count("my-instrument-scope",
                                                  mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = connectivity_error_count.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();
  clone->PostCall(otel_context, client_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(ConnectivityErrorCount, DeadlineExceededAndMissingServerTiming) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"),
                Pair("status", "DEADLINE_EXCEEDED"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("connectivity_error_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ConnectivityErrorCount connectivity_error_count("my-instrument-scope",
                                                  mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = connectivity_error_count.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();
  clone->PostCall(
      otel_context, client_context,
      {clock->Now(), Status{StatusCode::kDeadlineExceeded, "timeout"}});
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}

TEST(ConnectivityErrorCount, ConnectivityErrorWithoutServerSignals) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("connectivity_error_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ConnectivityErrorCount connectivity_error_count("my-instrument-scope",
                                                  mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  std::unique_ptr<TableSchemaMetric> clone =
      connectivity_error_count.clone(resource_labels, data_labels);

  grpc::ClientContext empty_context;
  SetServerMetadata(empty_context, RpcMetadata{});
  opentelemetry::context::Context otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();
  clone->PostCall(
      otel_context, empty_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kUnavailable,
                                                    "unavailable"}});
}

TEST(ConnectivityErrorCount, ErrorWithServerSignalsNotCounted) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"), Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("status", "DEADLINE_EXCEEDED"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("connectivity_error_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ConnectivityErrorCount connectivity_error_count("my-instrument-scope",
                                                  mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  std::unique_ptr<TableSchemaMetric> clone =
      connectivity_error_count.clone(resource_labels, data_labels);

  grpc::ClientContext gfe_context;
  RpcMetadata gfe_metadata;
  gfe_metadata.headers.emplace("server-timing", "gfet4t7; dur=15");
  SetServerMetadata(gfe_context, gfe_metadata);

  grpc::ClientContext peer_info_context;
  CreateServerMetadata(peer_info_context,
                       CreateServerMetadataOptions{true, false});

  grpc::ClientContext response_params_context;
  SetClusterZone(response_params_context);

  grpc::ClientContext empty_context;
  SetServerMetadata(empty_context, RpcMetadata{});

  opentelemetry::context::Context otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clone->PostCall(
      otel_context, gfe_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PostCall(
      otel_context, peer_info_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PostCall(
      otel_context, response_params_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PostCall(
      otel_context, empty_context,
      {clock->Now(), Status{StatusCode::kDeadlineExceeded, "timeout"}});
  clone->OnDone(
      otel_context,
      {clock->Now(), Status{StatusCode::kDeadlineExceeded, "timeout"}});
}

TEST(ConnectivityErrorCount,
     MultiAttemptRetryRecordsPerAttemptAndResetsClusterZone) {
  auto mock_counter = std::make_unique<MockCounter<std::uint64_t>>();
  EXPECT_CALL(*mock_counter,
              Add(A<std::uint64_t>(),
                  A<opentelemetry::common::KeyValueIterable const&>(),
                  A<opentelemetry::context::Context const&>()))
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "cluster-1"),
                Pair("table", "my-table"), Pair("zone", "zone-1"),
                Pair("method", "my-method"), Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"),
                Pair("cluster", "<unspecified>"), Pair("table", "my-table"),
                Pair("zone", "global"), Pair("method", "my-method"),
                Pair("status", "UNAVAILABLE"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](std::uint64_t value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "cluster-2"),
                Pair("table", "my-table"), Pair("zone", "zone-2"),
                Pair("method", "my-method"), Pair("status", "OK"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateUInt64Counter)
      .WillOnce([mock = std::move(mock_counter)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("connectivity_error_count"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ConnectivityErrorCount connectivity_error_count("my-instrument-scope",
                                                  mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  std::unique_ptr<TableSchemaMetric> clone =
      connectivity_error_count.clone(resource_labels, data_labels);

  grpc::ClientContext attempt_1_context;
  SetServerMetadata(attempt_1_context, RpcMetadata{});

  grpc::ClientContext attempt_2_context;
  google::bigtable::v2::ResponseParams params_1;
  params_1.set_cluster_id("cluster-1");
  params_1.set_zone_id("zone-1");
  RpcMetadata metadata_2;
  metadata_2.trailers.emplace("x-goog-ext-425905942-bin",
                              params_1.SerializeAsString());
  SetServerMetadata(attempt_2_context, metadata_2);

  grpc::ClientContext attempt_3_context;
  SetServerMetadata(attempt_3_context, RpcMetadata{});

  grpc::ClientContext attempt_4_context;
  google::bigtable::v2::PeerInfo peer_info;
  peer_info.set_transport_type(
      google::bigtable::v2::PeerInfo::TRANSPORT_TYPE_DIRECT_ACCESS);
  google::bigtable::v2::ResponseParams params_2;
  params_2.set_cluster_id("cluster-2");
  params_2.set_zone_id("zone-2");
  RpcMetadata metadata_4;
  metadata_4.headers.emplace(
      "bigtable-peer-info",
      absl::WebSafeBase64Escape(peer_info.SerializeAsString()));
  metadata_4.trailers.emplace("x-goog-ext-425905942-bin",
                              params_2.SerializeAsString());
  SetServerMetadata(attempt_4_context, metadata_4);

  opentelemetry::context::Context otel_context =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clone->PostCall(
      otel_context, attempt_1_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PostCall(
      otel_context, attempt_2_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PostCall(
      otel_context, attempt_3_context,
      {clock->Now(), Status{StatusCode::kUnavailable, "unavailable"}});
  clone->PostCall(otel_context, attempt_4_context,
                  {clock->Now(), Status{StatusCode::kOk, "ok"}});
  clone->OnDone(otel_context, {clock->Now(), Status{StatusCode::kOk, "ok"}});
}
TEST(ApplicationBlockingLatency, Success) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.234));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("application_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ApplicationBlockingLatency application_blocking_latency("my-instrument-scope",
                                                          mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = application_blocking_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->ElementDelivery(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::microseconds(1234));
  clone->ElementRequest(otel_context, {clock->Now()});
  clone->PostCall(otel_context, client_context, {clock->Now(), Status{}});
  clone->OnDone(otel_context, {clock->Now(), Status{}});
}

TEST(ApplicationBlockingLatency, StreamingData) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(1.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      })
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(5.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("application_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ApplicationBlockingLatency application_blocking_latency("my-instrument-scope",
                                                          mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = application_blocking_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->ElementDelivery(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(1));
  clone->ElementRequest(otel_context, {clock->Now()});
  clock->AdvanceTime(std::chrono::milliseconds(10));
  clone->ElementDelivery(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(5));
  clone->ElementRequest(otel_context, {clock->Now()});
  clone->PostCall(otel_context, client_context, {clock->Now(), Status{}});
  clone->OnDone(otel_context, {clock->Now(), Status{}});
}

TEST(ApplicationBlockingLatency, ElementRequestBeforeElementDeliveryIgnored) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value,
                   opentelemetry::common::KeyValueIterable const& attributes,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(7.0));
        EXPECT_THAT(
            MakeAttributesMap(attributes),
            UnorderedElementsAre(
                Pair("project_id", "my-project-id"),
                Pair("instance", "my-instance"), Pair("cluster", "my-cluster"),
                Pair("table", "my-table"), Pair("zone", "my-zone"),
                Pair("method", "my-method"),
                Pair("client_name", "my-client-name"),
                Pair("client_uid", "my-client-uid"),
                Pair("app_profile", "my-app-profile")));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("application_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view scope,
                    opentelemetry::nostd::string_view scope_version,
                    opentelemetry::nostd::string_view) mutable {
#endif
        EXPECT_THAT(scope, Eq("my-instrument-scope"));
        EXPECT_THAT(scope_version, Eq("v1"));
        return mock_meter;
      });

  ApplicationBlockingLatency application_blocking_latency("my-instrument-scope",
                                                          mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = application_blocking_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::time_point{} +
                 std::chrono::hours(100));
  // Initial ElementRequest before any ElementDelivery must not record uptime.
  clone->ElementRequest(otel_context, {clock->Now()});
  clock->AdvanceTime(std::chrono::milliseconds(3));
  clone->ElementDelivery(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(7));
  clone->ElementRequest(otel_context, {clock->Now()});
  // Consecutive ElementRequest without an intervening ElementDelivery must be
  // ignored.
  clock->AdvanceTime(std::chrono::milliseconds(9));
  clone->ElementRequest(otel_context, {clock->Now()});
  clone->ElementDelivery(otel_context, {clock->Now(), false});
  clone->PostCall(otel_context, client_context, {clock->Now(), Status{}});
  clone->OnDone(otel_context, {clock->Now(), Status{}});
}

TEST(ApplicationBlockingLatency, OnDoneClearsPendingLatencies) {
  auto mock_histogram = std::make_unique<MockHistogram<double>>();
  EXPECT_CALL(
      *mock_histogram,
      Record(A<double>(), A<opentelemetry::common::KeyValueIterable const&>(),
             A<opentelemetry::context::Context const&>()))
      .WillOnce([](double value, opentelemetry::common::KeyValueIterable const&,
                   opentelemetry::context::Context const&) {
        EXPECT_THAT(value, Eq(4.0));
      });

  opentelemetry::nostd::shared_ptr<MockMeter> mock_meter =
      std::make_shared<MockMeter>();
  EXPECT_CALL(*mock_meter, CreateDoubleHistogram)
      .WillOnce([mock = std::move(mock_histogram)](
                    opentelemetry::nostd::string_view name,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
        EXPECT_THAT(name, Eq("application_latencies"));
        return std::move(mock);
      });

  opentelemetry::nostd::shared_ptr<MockMeterProvider> mock_provider =
      std::make_shared<MockMeterProvider>();
  EXPECT_CALL(*mock_provider, GetMeter)
#if OPENTELEMETRY_ABI_VERSION_NO >= 2
      .WillOnce([&](opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view,
                    opentelemetry::common::KeyValueIterable const*) mutable {
#else
      .WillOnce([&](opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view,
                    opentelemetry::nostd::string_view) mutable {
#endif
        return mock_meter;
      });

  ApplicationBlockingLatency application_blocking_latency("my-instrument-scope",
                                                          mock_provider);
  TableResourceLabels resource_labels{"my-project-id", "my-instance",
                                      "my-table", "", ""};
  TableDataLabels data_labels{"my-method",      "my-streaming",
                              "my-client-name", "my-client-uid",
                              "my-app-profile", ""};
  auto clone = application_blocking_latency.clone(resource_labels, data_labels);

  grpc::ClientContext client_context;
  SetClusterZone(client_context);
  auto otel_context = opentelemetry::context::RuntimeContext::GetCurrent();
  auto clock = std::make_shared<FakeSteadyClock>();

  clock->SetTime(std::chrono::steady_clock::now());
  clone->ElementDelivery(otel_context, {clock->Now(), true});
  clock->AdvanceTime(std::chrono::milliseconds(4));
  clone->ElementRequest(otel_context, {clock->Now()});
  clone->PostCall(otel_context, client_context, {clock->Now(), Status{}});
  clone->OnDone(otel_context, {clock->Now(), Status{}});
  // A subsequent OnDone must not re-emit previously recorded samples.
  clone->OnDone(otel_context, {clock->Now(), Status{}});
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_BIGTABLE_WITH_OTEL_METRICS
#endif  // !defined(_WIN32) && !defined(__APPLE_)

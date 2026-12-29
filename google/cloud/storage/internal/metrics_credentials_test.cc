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

#include "google/cloud/storage/internal/metrics_credentials.h"
#include "google/cloud/storage/testing/metrics_test_utils.h"
#include "google/cloud/common_options.h"
#include "google/cloud/internal/oauth2_api_key_credentials.h"
#include "google/cloud/internal/oauth2_cached_credentials.h"
#include "google/cloud/internal/oauth2_decorate_credentials.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/mock_opentelemetry_metrics.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/cloud/version.h"
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/metrics/meter_provider.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/nostd/variant.h>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::testing::ExtractStringMetricAttrs;
using ::google::cloud::testing_util::FakeSteadyClock;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::MockHistogram;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::DoubleNear;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::Ge;
using ::testing::Pair;
using ::testing::ResultOf;
using ::testing::Return;
using ::testing::StrictMock;
using ::testing::UnorderedElementsAre;

class MockCredentials : public oauth2_internal::Credentials {
 public:
  MOCK_METHOD(StatusOr<AccessToken>, GetToken,
              (std::chrono::system_clock::time_point), (override));
  MOCK_METHOD(StatusOr<std::vector<std::uint8_t>>, SignBlob,
              (std::optional<std::string> const&, std::string const&),
              (const, override));
  MOCK_METHOD(std::string, AccountEmail, (), (const, override));
  MOCK_METHOD(std::string, KeyId, (), (const, override));
  MOCK_METHOD(StatusOr<std::string>, universe_domain, (), (const, override));
  MOCK_METHOD(StatusOr<std::string>, universe_domain, (Options const&),
              (const, override));
  MOCK_METHOD(StatusOr<std::string>, project_id, (), (const, override));
  MOCK_METHOD(StatusOr<std::string>, project_id, (Options const&),
              (const, override));
  MOCK_METHOD(StatusOr<rest_internal::HttpHeader>, AllowedLocations,
              (std::chrono::system_clock::time_point, std::string_view),
              (override));
  MOCK_METHOD(AllowedLocationsRequestType, AllowedLocationsRequest, (),
              (const, override));
};

std::string ExpectedVersion() {
  return std::to_string(google::cloud::version_major()) + "." +
         std::to_string(google::cloud::version_minor()) + "." +
         std::to_string(google::cloud::version_patch());
}

std::int64_t ExtractMarker(opentelemetry::context::Context const& ctx) {
  opentelemetry::context::ContextValue const val = ctx.GetValue("trace_marker");
  auto const* marker = opentelemetry::nostd::get_if<std::int64_t>(&val);
  return marker ? *marker : 0;
}

std::shared_ptr<DebugRequestMetrics> MakeRecorderWithAuthHistogram(
    std::unique_ptr<StrictMock<MockHistogram<double>>> auth_hist) {
  return std::make_shared<DebugRequestMetrics>(
      storage::testing::MakeProviderWithAuthHistogram(std::move(auth_hist)),
      "storage.googleapis.com");
}

TEST(MetricsCredentialsTest, FactoryReturnsImplWhenImplOrMetricsNull) {
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  auto clock = std::make_shared<FakeSteadyClock>();
  auto metrics = std::make_shared<DebugRequestMetrics>(
      opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>{},
      "storage.googleapis.com");

  EXPECT_EQ(MakeMetricsCredentials(mock, nullptr), mock);
  EXPECT_EQ(MakeMetricsCredentials(mock, nullptr, clock), mock);
  EXPECT_EQ(MakeMetricsCredentials(nullptr, metrics), nullptr);
  EXPECT_EQ(MakeMetricsCredentials(nullptr, metrics, clock), nullptr);
}

TEST(MetricsCredentialsTest, RecordsSuccessfulRefreshDurationAndContext) {
  std::map<std::string, std::string> recorded_attrs;
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.042, 1e-6), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 77);
        recorded_attrs = ExtractStringMetricAttrs(kv);
      });

  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  AccessToken const expected{"test-token", now + std::chrono::hours(1)};
  EXPECT_CALL(*mock, GetToken(now))
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::milliseconds(42));
        return StatusOr<AccessToken>(expected);
      });

  std::shared_ptr<oauth2_internal::Credentials> const creds =
      MakeMetricsCredentials(mock, metrics, clock);
  opentelemetry::context::Context const active_ctx =
      opentelemetry::context::RuntimeContext::GetCurrent().SetValue(
          "trace_marker", std::int64_t{77});
  opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const token =
      opentelemetry::context::RuntimeContext::Attach(active_ctx);

  StatusOr<AccessToken> const actual = creds->GetToken(now);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(*actual, expected);
  EXPECT_THAT(
      recorded_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ExpectedVersion()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "OK")));
}

TEST(MetricsCredentialsTest, IgnoresFastSuccessfulCacheHitBelowOneMillisecond) {
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  AccessToken const expected{"cached-token", now + std::chrono::hours(1)};
  EXPECT_CALL(*mock, GetToken(now))
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::microseconds(500));
        return StatusOr<AccessToken>(expected);
      });

  std::shared_ptr<oauth2_internal::Credentials> const creds =
      MakeMetricsCredentials(mock, metrics, clock);
  StatusOr<AccessToken> const actual = creds->GetToken(now);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(*actual, expected);
}

TEST(MetricsCredentialsTest, RecordsFastFailedRefreshWithClassifiedErrorType) {
  std::map<std::string, std::string> unavailable_attrs;
  std::map<std::string, std::string> timeout_attrs;
  std::map<std::string, std::string> cancelled_attrs;
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.0002, 1e-6), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 85);
        unavailable_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.15, 1e-6), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 85);
        timeout_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.003, 1e-6), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 85);
        cancelled_attrs = ExtractStringMetricAttrs(kv);
      });

  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  EXPECT_CALL(*mock, GetToken(now))
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::microseconds(200));
        return Status(StatusCode::kUnavailable, "metadata server unavailable");
      })
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::milliseconds(150));
        return Status(StatusCode::kDeadlineExceeded,
                      "CURL error [28]=Timeout was reached");
      })
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::milliseconds(3));
        return Status(StatusCode::kCancelled, "caller cancelled");
      });

  std::shared_ptr<oauth2_internal::Credentials> const creds =
      MakeMetricsCredentials(mock, metrics, clock);
  opentelemetry::context::Context const active_ctx =
      opentelemetry::context::RuntimeContext::GetCurrent().SetValue(
          "trace_marker", std::int64_t{85});
  opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const token =
      opentelemetry::context::RuntimeContext::Attach(active_ctx);
  EXPECT_THAT(creds->GetToken(now), StatusIs(StatusCode::kUnavailable));
  EXPECT_THAT(creds->GetToken(now), StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(creds->GetToken(now), StatusIs(StatusCode::kCancelled));

  EXPECT_THAT(
      unavailable_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ExpectedVersion()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "AUTHENTICATION_ERROR")));
  EXPECT_THAT(
      timeout_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ExpectedVersion()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "TIMEOUT")));
  EXPECT_THAT(
      cancelled_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ExpectedVersion()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "CANCELLED")));
}

TEST(MetricsCredentialsTest, AuthenticationHeadersRecordsRefreshDuration) {
  std::map<std::string, std::string> recorded_attrs;
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.01, 1e-6), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 91);
        recorded_attrs = ExtractStringMetricAttrs(kv);
      });

  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  EXPECT_CALL(*mock, GetToken(now))
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::milliseconds(10));
        return AccessToken{"bearer-val", now + std::chrono::hours(1)};
      });
  EXPECT_CALL(*mock, AllowedLocations(now, "https://storage.googleapis.com"))
      .WillOnce(Return(
          rest_internal::HttpHeader{"x-allowed-locations", "us-central1"}));

  std::shared_ptr<oauth2_internal::Credentials> const creds =
      MakeMetricsCredentials(mock, metrics, clock);
  opentelemetry::context::Context const active_ctx =
      opentelemetry::context::RuntimeContext::GetCurrent().SetValue(
          "trace_marker", std::int64_t{91});
  opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const token =
      opentelemetry::context::RuntimeContext::Attach(active_ctx);

  StatusOr<std::vector<rest_internal::HttpHeader>> const headers =
      creds->AuthenticationHeaders(now, "https://storage.googleapis.com");
  ASSERT_STATUS_OK(headers);
  EXPECT_THAT(
      *headers,
      ElementsAre(
          rest_internal::HttpHeader{"authorization", "Bearer bearer-val"},
          rest_internal::HttpHeader{"x-allowed-locations", "us-central1"}));
  EXPECT_THAT(
      recorded_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ExpectedVersion()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "OK")));
}

TEST(MetricsCredentialsTest, AuthorizationRecordsFailedRefresh) {
  std::map<std::string, std::string> unauth_attrs;
  std::map<std::string, std::string> timeout_attrs;
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.0005, 1e-6), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 103);
        unauth_attrs = ExtractStringMetricAttrs(kv);
      });
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.05, 1e-6), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const& ctx) {
        EXPECT_EQ(ExtractMarker(ctx), 103);
        timeout_attrs = ExtractStringMetricAttrs(kv);
      });

  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  EXPECT_CALL(*mock, GetToken(now))
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::microseconds(500));
        return Status(StatusCode::kUnauthenticated, "token exchange failed");
      })
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::milliseconds(50));
        return Status(StatusCode::kDeadlineExceeded,
                      "timeout [5s] while waiting for token");
      });

  std::shared_ptr<oauth2_internal::Credentials> const creds =
      MakeMetricsCredentials(mock, metrics, clock);
  opentelemetry::context::Context const active_ctx =
      opentelemetry::context::RuntimeContext::GetCurrent().SetValue(
          "trace_marker", std::int64_t{103});
  opentelemetry::nostd::unique_ptr<opentelemetry::context::Token> const token =
      opentelemetry::context::RuntimeContext::Attach(active_ctx);

  EXPECT_THAT(creds->Authorization(now),
              StatusIs(StatusCode::kUnauthenticated));
  EXPECT_THAT(creds->Authorization(now),
              StatusIs(StatusCode::kDeadlineExceeded));
  EXPECT_THAT(unauth_attrs, UnorderedElementsAre(
                                Pair("gcp.client.version", ExpectedVersion()),
                                Pair("gcp.client.artifact", "google-cloud-cpp"),
                                Pair("gcp.client.service", "storage"),
                                Pair("error.type", "AUTHENTICATION_ERROR")));
  EXPECT_THAT(
      timeout_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ExpectedVersion()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "TIMEOUT")));
}

TEST(MetricsCredentialsTest, BelowCachedCredentialsOnlyCountsActualRefreshes) {
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.015, 1e-6), _, _)).Times(1);
  EXPECT_CALL(*auth_hist, Record(DoubleNear(0.025, 1e-6), _, _)).Times(1);

  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const t0 =
      std::chrono::system_clock::now();
  std::chrono::system_clock::time_point const t1 =
      t0 + std::chrono::seconds(10);
  std::chrono::system_clock::time_point const t2 = t0 + std::chrono::hours(2);
  AccessToken const first_token{"token-1", t0 + std::chrono::hours(1)};
  AccessToken const second_token{"token-2", t2 + std::chrono::hours(1)};

  EXPECT_CALL(*mock, GetToken(t0))
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::milliseconds(15));
        return StatusOr<AccessToken>(first_token);
      });
  EXPECT_CALL(*mock, GetToken(t2))
      .WillOnce([&](std::chrono::system_clock::time_point) {
        clock->AdvanceTime(std::chrono::milliseconds(25));
        return StatusOr<AccessToken>(second_token);
      });

  oauth2_internal::CachedCredentials cached(
      MakeMetricsCredentials(mock, metrics, clock));

  // Initial miss refreshes and records 15ms.
  EXPECT_THAT(cached.GetToken(t0), IsOkAndHolds(first_token));
  // Cache hit does not invoke inner refresh credentials or record metrics.
  EXPECT_THAT(cached.GetToken(t1), IsOkAndHolds(first_token));
  // Post-expiration miss refreshes and records 25ms.
  EXPECT_THAT(cached.GetToken(t2), IsOkAndHolds(second_token));
}

TEST(MetricsCredentialsTest, ForwardsAllNonTokenMethods) {
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  std::vector<std::uint8_t> const signature{1, 2, 3};
  EXPECT_CALL(*mock, SignBlob(std::make_optional(std::string("svc@example")),
                              "payload"))
      .WillOnce(Return(signature));
  EXPECT_CALL(*mock, AccountEmail()).WillOnce(Return("svc@example"));
  EXPECT_CALL(*mock, KeyId()).WillOnce(Return("key-123"));
  Options const options = Options{}.set<AuthorityOption>("example.com");
  auto has_authority = ResultOf(
      "AuthorityOption",
      [](Options const& o) { return o.get<AuthorityOption>(); }, "example.com");
  EXPECT_CALL(*mock, universe_domain())
      .WillOnce(Return(StatusOr<std::string>("googleapis.com")));
  EXPECT_CALL(*mock, universe_domain(has_authority))
      .WillOnce(Return(StatusOr<std::string>("example.com")));
  EXPECT_CALL(*mock, project_id())
      .WillOnce(Return(StatusOr<std::string>("proj-1")));
  EXPECT_CALL(*mock, project_id(has_authority))
      .WillOnce(Return(StatusOr<std::string>("proj-2")));
  EXPECT_CALL(*mock, AllowedLocations(now, "https://storage.googleapis.com"))
      .WillOnce(Return(rest_internal::HttpHeader{"x-allowed-locations", "us"}));
  EXPECT_CALL(*mock, AllowedLocationsRequest())
      .WillOnce(Return(oauth2_internal::ServiceAccountAllowedLocationsRequest{
          "svc@example"}));

  std::shared_ptr<oauth2_internal::Credentials> const creds =
      MakeMetricsCredentials(mock, metrics, clock);

  StatusOr<std::vector<std::uint8_t>> const signed_blob =
      creds->SignBlob("svc@example", "payload");
  ASSERT_STATUS_OK(signed_blob);
  EXPECT_THAT(*signed_blob, ElementsAreArray(signature));
  EXPECT_EQ(creds->AccountEmail(), "svc@example");
  EXPECT_EQ(creds->KeyId(), "key-123");
  EXPECT_THAT(creds->universe_domain(), IsOkAndHolds("googleapis.com"));
  EXPECT_THAT(creds->universe_domain(options), IsOkAndHolds("example.com"));
  EXPECT_THAT(creds->project_id(), IsOkAndHolds("proj-1"));
  EXPECT_THAT(creds->project_id(options), IsOkAndHolds("proj-2"));
  EXPECT_THAT(
      creds->AllowedLocations(now, "https://storage.googleapis.com"),
      IsOkAndHolds(rest_internal::HttpHeader{"x-allowed-locations", "us"}));
  oauth2_internal::Credentials::AllowedLocationsRequestType const req =
      creds->AllowedLocationsRequest();
  ASSERT_TRUE(std::holds_alternative<
              oauth2_internal::ServiceAccountAllowedLocationsRequest>(req));
  EXPECT_EQ(
      std::get<oauth2_internal::ServiceAccountAllowedLocationsRequest>(req)
          .service_account_email,
      "svc@example");
}

TEST(MetricsCredentialsTest, TwoArgFactoryUsesRealSteadyClock) {
  std::map<std::string, std::string> recorded_attrs;
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(Ge(0.0), _, _))
      .WillOnce([&](double, opentelemetry::common::KeyValueIterable const& kv,
                    opentelemetry::context::Context const&) {
        recorded_attrs = ExtractStringMetricAttrs(kv);
      });

  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  EXPECT_CALL(*mock, GetToken(now))
      .WillOnce(Return(Status(StatusCode::kUnauthenticated, "invalid grant")));

  std::shared_ptr<oauth2_internal::Credentials> const creds =
      MakeMetricsCredentials(mock, metrics);
  EXPECT_THAT(creds->GetToken(now), StatusIs(StatusCode::kUnauthenticated));
  EXPECT_THAT(
      recorded_attrs,
      UnorderedElementsAre(Pair("gcp.client.version", ExpectedVersion()),
                           Pair("gcp.client.artifact", "google-cloud-cpp"),
                           Pair("gcp.client.service", "storage"),
                           Pair("error.type", "AUTHENTICATION_ERROR")));
}

TEST(MetricsCredentialsTest, DirectConstructionHandlesNullMetricsAndClock) {
  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  AccessToken const expected{"token-ok", now + std::chrono::hours(1)};
  EXPECT_CALL(*mock, GetToken(now))
      .WillOnce(Return(expected))
      .WillOnce(Return(expected));

  MetricsCredentials no_metrics(mock, nullptr, nullptr);
  EXPECT_THAT(no_metrics.GetToken(now), IsOkAndHolds(expected));
  EXPECT_THAT(no_metrics.Authorization(now),
              IsOkAndHolds(rest_internal::HttpHeader{"authorization",
                                                     "Bearer token-ok"}));
  MetricsCredentials api_key_no_metrics(
      std::make_shared<oauth2_internal::ApiKeyCredentials>("test-api-key"),
      nullptr, nullptr);
  EXPECT_THAT(api_key_no_metrics.Authorization(now),
              IsOkAndHolds(
                  rest_internal::HttpHeader{"x-goog-api-key", "test-api-key"}));

  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  EXPECT_CALL(*auth_hist, Record(Ge(0.0), _, _)).Times(1);
  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  EXPECT_CALL(*mock, GetToken(now))
      .WillOnce(Return(Status(StatusCode::kUnavailable, "retry")));

  MetricsCredentials default_clock(mock, metrics, nullptr);
  EXPECT_THAT(default_clock.GetToken(now), StatusIs(StatusCode::kUnavailable));
}

TEST(MetricsCredentialsTest, PreservesCustomAuthorizationHeader) {
  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();
  auto api_key =
      std::make_shared<oauth2_internal::ApiKeyCredentials>("test-api-key");
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();

  std::shared_ptr<oauth2_internal::Credentials> const creds =
      MakeMetricsCredentials(api_key, metrics, clock);
  EXPECT_THAT(creds->Authorization(now),
              IsOkAndHolds(
                  rest_internal::HttpHeader{"x-goog-api-key", "test-api-key"}));
  EXPECT_THAT(
      creds->AuthenticationHeaders(now, "https://storage.googleapis.com"),
      IsOkAndHolds(ElementsAre(
          rest_internal::HttpHeader{"x-goog-api-key", "test-api-key"})));
}

TEST(MetricsCredentialsTest, WithAuthRefreshMetricsDecoratesBelowCache) {
  int existing_decorator_calls = 0;
  Options const existing_opts =
      Options{}
          .set<UserProjectOption>("keep-proj")
          .set<oauth2_internal::RefreshCredentialsDecoratorOption>(
              [&](std::shared_ptr<oauth2_internal::Credentials> impl) {
                ++existing_decorator_calls;
                return impl;
              });
  Options const unchanged = WithAuthRefreshMetrics(existing_opts, nullptr);
  EXPECT_EQ(unchanged.get<UserProjectOption>(), "keep-proj");
  ASSERT_TRUE(
      unchanged.has<oauth2_internal::RefreshCredentialsDecoratorOption>());
  auto passthrough_mock = std::make_shared<StrictMock<MockCredentials>>();
  EXPECT_CALL(*passthrough_mock, AllowedLocationsRequest)
      .WillRepeatedly(
          Return(oauth2_internal::Credentials::AllowedLocationsRequestType{}));
  (void)oauth2_internal::Decorate(
      passthrough_mock, oauth2_internal::HttpClientFactory{}, unchanged);
  EXPECT_EQ(existing_decorator_calls, 1);

  auto auth_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::vector<double> recorded_durations;
  std::vector<std::map<std::string, std::string>> recorded_attrs;
  EXPECT_CALL(*auth_hist, Record(_, _, _))
      .Times(2)
      .WillRepeatedly([&](double value,
                          opentelemetry::common::KeyValueIterable const& kv,
                          opentelemetry::context::Context const&) {
        recorded_durations.push_back(value);
        recorded_attrs.push_back(ExtractStringMetricAttrs(kv));
      });
  std::shared_ptr<DebugRequestMetrics> const metrics =
      MakeRecorderWithAuthHistogram(std::move(auth_hist));
  auto clock = std::make_shared<FakeSteadyClock>();

  auto mock = std::make_shared<StrictMock<MockCredentials>>();
  EXPECT_CALL(*mock, AllowedLocationsRequest)
      .WillRepeatedly(
          Return(oauth2_internal::Credentials::AllowedLocationsRequestType{}));
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  AccessToken const token1{"tok-1", now + std::chrono::hours(1)};
  AccessToken const token2{"tok-2", now + std::chrono::hours(3)};
  EXPECT_CALL(*mock, GetToken(now)).WillOnce([&](auto) {
    clock->AdvanceTime(std::chrono::milliseconds(15));
    return StatusOr<AccessToken>(token1);
  });
  EXPECT_CALL(*mock, GetToken(now + std::chrono::hours(2))).WillOnce([&](auto) {
    clock->AdvanceTime(std::chrono::milliseconds(25));
    return StatusOr<AccessToken>(token2);
  });

  Options const opts = WithAuthRefreshMetrics(Options{}, metrics, clock);
  ASSERT_TRUE(opts.has<oauth2_internal::RefreshCredentialsDecoratorOption>());
  std::shared_ptr<oauth2_internal::Credentials> const decorated =
      oauth2_internal::Decorate(mock, oauth2_internal::HttpClientFactory{},
                                opts);

  EXPECT_THAT(decorated->GetToken(now), IsOkAndHolds(token1));
  // Cached hit must not invoke MetricsCredentials or record another sample.
  EXPECT_THAT(decorated->GetToken(now + std::chrono::minutes(1)),
              IsOkAndHolds(token1));
  // Post-expiry refresh records a second sample.
  EXPECT_THAT(decorated->GetToken(now + std::chrono::hours(2)),
              IsOkAndHolds(token2));

  ASSERT_EQ(recorded_durations.size(), 2U);
  EXPECT_THAT(recorded_durations[0], DoubleNear(0.015, 1e-9));
  EXPECT_THAT(recorded_durations[1], DoubleNear(0.025, 1e-9));
  EXPECT_EQ(recorded_attrs[0]["error.type"], "OK");
  EXPECT_EQ(recorded_attrs[1]["error.type"], "OK");

  // Exercise the 2-arg WithAuthRefreshMetrics(Options, metrics) overload.
  auto real_clock_hist = std::make_unique<StrictMock<MockHistogram<double>>>();
  std::map<std::string, std::string> err_attrs;
  EXPECT_CALL(*real_clock_hist, Record(Ge(0.0), _, _))
      .WillOnce([&err_attrs](double,
                             opentelemetry::common::KeyValueIterable const& kv,
                             opentelemetry::context::Context const&) {
        err_attrs = ExtractStringMetricAttrs(kv);
      });
  std::shared_ptr<DebugRequestMetrics> const real_clock_metrics =
      MakeRecorderWithAuthHistogram(std::move(real_clock_hist));
  auto err_mock = std::make_shared<StrictMock<MockCredentials>>();
  EXPECT_CALL(*err_mock, AllowedLocationsRequest)
      .WillRepeatedly(
          Return(oauth2_internal::Credentials::AllowedLocationsRequestType{}));
  EXPECT_CALL(*err_mock, GetToken(now))
      .WillOnce(Return(Status(StatusCode::kUnauthenticated, "invalid")));
  Options const two_arg_opts =
      WithAuthRefreshMetrics(Options{}, real_clock_metrics);
  ASSERT_TRUE(
      two_arg_opts.has<oauth2_internal::RefreshCredentialsDecoratorOption>());
  std::shared_ptr<oauth2_internal::Credentials> const two_arg_decorated =
      oauth2_internal::Decorate(err_mock, oauth2_internal::HttpClientFactory{},
                                two_arg_opts);
  EXPECT_THAT(two_arg_decorated->GetToken(now),
              StatusIs(StatusCode::kUnauthenticated));
  EXPECT_EQ(err_attrs["error.type"], "AUTHENTICATION_ERROR");
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

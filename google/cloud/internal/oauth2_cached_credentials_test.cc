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

#include "google/cloud/internal/oauth2_cached_credentials.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_credential_constants.h"
#include "google/cloud/testing_util/chrono_output.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace oauth2_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::internal::UnavailableError;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::ElementsAreArray;
using ::testing::Return;

class MockCredentials : public Credentials {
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
};

TEST(CachedCredentials, GetTokenUncached) {
  auto mock = std::make_shared<MockCredentials>();
  auto const now = std::chrono::system_clock::now();
  auto const tp = now + std::chrono::seconds(123);
  auto const expected = AccessToken{"test-token", now + std::chrono::hours(1)};
  EXPECT_CALL(*mock, GetToken(tp)).WillOnce(Return(expected));
  CachedCredentials tested(mock);
  auto actual = tested.GetToken(tp);
  ASSERT_STATUS_OK(actual);
  EXPECT_EQ(*actual, expected);
}

TEST(CachedCredentials, GetTokenReuseWhileNotExpired) {
  auto mock = std::make_shared<MockCredentials>();
  auto const now = std::chrono::system_clock::now();
  auto const expected = AccessToken{"test-token", now + std::chrono::hours(1)};
  EXPECT_CALL(*mock, GetToken).WillOnce(Return(expected));
  CachedCredentials tested(mock);
  auto const stop =
      expected.expiration - GoogleOAuthAccessTokenExpirationSlack();
  for (auto tp = now; tp < stop; tp += std::chrono::seconds(5)) {
    auto actual = tested.GetToken(tp);
    ASSERT_STATUS_OK(actual)
        << "now=" << now << ", expected=" << expected << ", tp=" << tp;
    EXPECT_EQ(*actual, expected)
        << "now=" << now << ", expected=" << expected << ", tp=" << tp;
  }
}

TEST(CachedCredentials, GetTokenExpiredRefresh) {
  auto mock = std::make_shared<MockCredentials>();
  auto const now = std::chrono::system_clock::now();
  auto const tp1 = now;
  auto const e1 = AccessToken{"test-token", now + std::chrono::hours(1)};
  auto const tp2 = now + std::chrono::hours(1) + std::chrono::minutes(1);
  auto const e2 = AccessToken{"test-token", now + std::chrono::hours(2)};
  EXPECT_CALL(*mock, GetToken(tp1)).WillOnce(Return(e1));
  EXPECT_CALL(*mock, GetToken(tp2)).WillOnce(Return(e2));
  CachedCredentials tested(mock);
  auto a1 = tested.GetToken(tp1);
  ASSERT_STATUS_OK(a1);
  EXPECT_EQ(*a1, e1);

  auto a2 = tested.GetToken(tp2);
  ASSERT_STATUS_OK(a2);
  EXPECT_EQ(*a2, e2);
}

TEST(CachedCredentials, GetTokenExpiringReuseOnError) {
  auto mock = std::make_shared<MockCredentials>();
  auto const now = std::chrono::system_clock::now();
  auto const tp1 = now;
  auto const e1 = AccessToken{"test-token", now + std::chrono::hours(1)};
  auto const tp2 = e1.expiration - GoogleOAuthAccessTokenExpirationSlack() +
                   std::chrono::seconds(1);
  EXPECT_CALL(*mock, GetToken(tp1)).WillOnce(Return(e1));
  EXPECT_CALL(*mock, GetToken(tp2))
      .WillOnce(Return(UnavailableError("try-again")));
  CachedCredentials tested(mock);
  auto a1 = tested.GetToken(tp1);
  ASSERT_STATUS_OK(a1);
  EXPECT_EQ(*a1, e1);

  auto a2 = tested.GetToken(tp2);
  ASSERT_STATUS_OK(a2);
  EXPECT_EQ(*a2, e1);
}

TEST(CachedCredentials, GetTokenExpiredWithError) {
  auto mock = std::make_shared<MockCredentials>();
  auto const now = std::chrono::system_clock::now();
  auto const e1 = AccessToken{"test-token", now + std::chrono::hours(1)};
  auto const tp1 = now;
  auto const tp2 = e1.expiration + std::chrono::seconds(1);
  EXPECT_CALL(*mock, GetToken(tp1)).WillOnce(Return(e1));
  EXPECT_CALL(*mock, GetToken(tp2))
      .WillOnce(Return(UnavailableError("try-again")));
  CachedCredentials tested(mock);
  auto a1 = tested.GetToken(tp1);
  ASSERT_STATUS_OK(a1);
  EXPECT_EQ(*a1, e1);

  auto a2 = tested.GetToken(tp2);
  EXPECT_THAT(a2, StatusIs(StatusCode::kUnavailable));
}

TEST(CachedCredentials, SignBlob) {
  auto mock = std::make_shared<MockCredentials>();
  auto const expected = std::vector<std::uint8_t>{1, 2, 3};
  EXPECT_CALL(*mock, SignBlob(std::make_optional(std::string("test-account")),
                              "test-blob"))
      .WillOnce(Return(expected));
  CachedCredentials tested(mock);
  auto actual = tested.SignBlob("test-account", "test-blob");
  ASSERT_STATUS_OK(actual);
  EXPECT_THAT(*actual, ElementsAreArray(expected));
}

TEST(CachedCredentials, AccountEmail) {
  auto mock = std::make_shared<MockCredentials>();
  EXPECT_CALL(*mock, AccountEmail).WillOnce(Return("test-account-email"));
  CachedCredentials tested(mock);
  EXPECT_EQ(tested.AccountEmail(), "test-account-email");
}

TEST(CachedCredentials, KeyId) {
  auto mock = std::make_shared<MockCredentials>();
  EXPECT_CALL(*mock, KeyId).WillOnce(Return("test-key-id"));
  CachedCredentials tested(mock);
  EXPECT_EQ(tested.KeyId(), "test-key-id");
}

TEST(CachedCredentials, UniverseDomain) {
  auto mock = std::make_shared<MockCredentials>();
  EXPECT_CALL(*mock, universe_domain())
      .WillOnce(Return(StatusOr<std::string>("test-ud.net")));
  CachedCredentials tested(mock);
  EXPECT_THAT(tested.universe_domain(), IsOkAndHolds("test-ud.net"));
}

TEST(CachedCredentials, UniverseDomainWithOptions) {
  auto mock = std::make_shared<MockCredentials>();
  EXPECT_CALL(*mock, universe_domain(_))
      .WillOnce(Return(StatusOr<std::string>("test-ud.net")));
  CachedCredentials tested(mock);
  EXPECT_THAT(tested.universe_domain(Options{}), IsOkAndHolds("test-ud.net"));
}

TEST(CachedCredentials, ProjectId) {
  auto mock = std::make_shared<MockCredentials>();
  EXPECT_CALL(*mock, project_id())
      .WillOnce(Return(StatusOr<std::string>("test-project-id")));
  CachedCredentials tested(mock);
  EXPECT_THAT(tested.project_id(), IsOkAndHolds("test-project-id"));
}

TEST(CachedCredentials, ProjectIdWithOptions) {
  auto mock = std::make_shared<MockCredentials>();
  EXPECT_CALL(*mock, project_id(_))
      .WillOnce(Return(StatusOr<std::string>("test-project-id")));
  CachedCredentials tested(mock);
  EXPECT_THAT(tested.project_id(Options{}), IsOkAndHolds("test-project-id"));
}

TEST(CachedCredentials, ObserverInvokedOnlyOnActualRefreshes) {
  auto mock = std::make_shared<MockCredentials>();
  auto clock = std::make_shared<testing_util::FakeSteadyClock>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  AccessToken const tok1{"tok-1", now + std::chrono::hours(1)};
  AccessToken const tok2{"tok-2", now + std::chrono::hours(3)};
  std::chrono::system_clock::time_point const soft_expiry =
      tok1.expiration - GoogleOAuthAccessTokenExpirationSlack() +
      std::chrono::seconds(1);
  std::chrono::system_clock::time_point const hard_expiry =
      tok1.expiration + std::chrono::seconds(1);
  std::chrono::system_clock::time_point const refreshed_tp =
      tok1.expiration + std::chrono::seconds(2);

  EXPECT_CALL(*mock, GetToken(now)).WillOnce([&](auto) {
    clock->AdvanceTime(std::chrono::milliseconds(15));
    return StatusOr<AccessToken>(tok1);
  });
  EXPECT_CALL(*mock, GetToken(soft_expiry)).WillOnce([&](auto) {
    clock->AdvanceTime(std::chrono::milliseconds(25));
    return StatusOr<AccessToken>(UnavailableError("soft-expiry-failure"));
  });
  EXPECT_CALL(*mock, GetToken(hard_expiry)).WillOnce([&](auto) {
    clock->AdvanceTime(std::chrono::milliseconds(35));
    return StatusOr<AccessToken>(UnavailableError("hard-expiry-failure"));
  });
  EXPECT_CALL(*mock, GetToken(refreshed_tp)).WillOnce([&](auto) {
    clock->AdvanceTime(std::chrono::milliseconds(45));
    return StatusOr<AccessToken>(tok2);
  });

  struct Observation {
    StatusCode code;
    std::chrono::steady_clock::duration elapsed;
  };
  std::vector<Observation> observed;
  CachedCredentials tested(
      mock,
      [&](Status const& status, std::chrono::steady_clock::duration elapsed) {
        observed.push_back(Observation{status.code(), elapsed});
      },
      clock);

  // Initial refresh.
  EXPECT_THAT(tested.GetToken(now), IsOkAndHolds(tok1));
  // Cache hit does not invoke observer.
  EXPECT_THAT(tested.GetToken(now + std::chrono::minutes(1)),
              IsOkAndHolds(tok1));
  // Soft-expiry failure still notifies observer even though cached token is
  // returned.
  EXPECT_THAT(tested.GetToken(soft_expiry), IsOkAndHolds(tok1));
  // Hard-expiry failure notifies observer and returns error.
  EXPECT_THAT(tested.GetToken(hard_expiry), StatusIs(StatusCode::kUnavailable));
  // Successful refresh after expiry.
  EXPECT_THAT(tested.GetToken(refreshed_tp), IsOkAndHolds(tok2));

  ASSERT_EQ(observed.size(), 4U);
  EXPECT_EQ(observed[0].code, StatusCode::kOk);
  EXPECT_EQ(observed[0].elapsed, std::chrono::milliseconds(15));
  EXPECT_EQ(observed[1].code, StatusCode::kUnavailable);
  EXPECT_EQ(observed[1].elapsed, std::chrono::milliseconds(25));
  EXPECT_EQ(observed[2].code, StatusCode::kUnavailable);
  EXPECT_EQ(observed[2].elapsed, std::chrono::milliseconds(35));
  EXPECT_EQ(observed[3].code, StatusCode::kOk);
  EXPECT_EQ(observed[3].elapsed, std::chrono::milliseconds(45));
}

TEST(CachedCredentials, ObserverRunsAfterReleasingCacheLock) {
  auto mock = std::make_shared<MockCredentials>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  AccessToken const tok{"tok-1", now + std::chrono::hours(1)};
  EXPECT_CALL(*mock, GetToken(now)).WillOnce(Return(tok));

  CachedCredentials* tested_ptr = nullptr;
  bool reentrant_hit_succeeded = false;
  CachedCredentials tested(
      mock, [&](Status const&, std::chrono::steady_clock::duration) {
        // Re-entering GetToken() for a cache hit must not deadlock.
        StatusOr<AccessToken> reentrant =
            tested_ptr->GetToken(now + std::chrono::seconds(1));
        reentrant_hit_succeeded = reentrant.ok() && *reentrant == tok;
      });
  tested_ptr = &tested;

  EXPECT_THAT(tested.GetToken(now), IsOkAndHolds(tok));
  EXPECT_TRUE(reentrant_hit_succeeded);
}

TEST(CachedCredentials, ObserverNotInvokedForMutexWaiter) {
  auto mock = std::make_shared<MockCredentials>();
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  AccessToken const tok{"tok-1", now + std::chrono::hours(1)};

  promise<void> refresh_started;
  future<void> refresh_started_fut = refresh_started.get_future();
  promise<void> release_refresh;
  future<void> release_refresh_fut = release_refresh.get_future();

  EXPECT_CALL(*mock, GetToken(now)).WillOnce([&](auto) {
    refresh_started.set_value();
    release_refresh_fut.get();
    return StatusOr<AccessToken>(tok);
  });

  std::atomic<int> observer_calls{0};
  std::atomic<StatusCode> observed_code{StatusCode::kUnknown};
  CachedCredentials tested(
      mock,
      [&](Status const& status, std::chrono::steady_clock::duration elapsed) {
        EXPECT_GE(elapsed, std::chrono::steady_clock::duration::zero());
        observed_code.store(status.code());
        observer_calls.fetch_add(1);
      });

  StatusOr<AccessToken> result_1;
  std::thread t1([&] { result_1 = tested.GetToken(now); });
  refresh_started_fut.get();

  promise<void> waiter_started;
  future<void> waiter_started_fut = waiter_started.get_future();
  StatusOr<AccessToken> result_2;
  std::thread t2([&] {
    waiter_started.set_value();
    result_2 = tested.GetToken(now);
  });
  waiter_started_fut.get();
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  release_refresh.set_value();
  t1.join();
  t2.join();

  EXPECT_THAT(result_1, IsOkAndHolds(tok));
  EXPECT_THAT(result_2, IsOkAndHolds(tok));
  EXPECT_EQ(observer_calls.load(), 1);
  EXPECT_EQ(observed_code.load(), StatusCode::kOk);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace oauth2_internal
}  // namespace cloud
}  // namespace google

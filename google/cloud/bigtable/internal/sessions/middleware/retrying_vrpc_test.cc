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

#include "google/cloud/bigtable/internal/sessions/middleware/retrying_vrpc.h"
#include "google/cloud/bigtable/internal/sessions/middleware/retry_oracle.h"
#include "google/cloud/bigtable/internal/sessions/session/session_state.h"
#include "google/cloud/bigtable/internal/sessions/session/write_status.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/bigtable/v2/session.pb.h"
#include <gmock/gmock.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace middleware {
namespace {

using ::google::bigtable::v2::VirtualRpcResponse;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::StatusIs;
using session::AttemptOutcomeState;

void RunImmediately(std::chrono::nanoseconds /*delay*/,
                    std::function<void()> const& task) {
  task();
}

// --- RetryOracle ------------------------------------------------------------

TEST(RetryOracleTest, FourStateOutcomes) {
  constexpr std::chrono::milliseconds kBudget{500};

  RetryDecision const rejected = EvaluateRetryOracle(
      AttemptOutcomeState::kRejected, /*is_idempotent=*/true,
      /*server_retry_delay=*/std::chrono::milliseconds(0),
      /*attempt_number=*/1, kBudget);
  EXPECT_FALSE(rejected.should_retry);

  RetryDecision const uncommitted = EvaluateRetryOracle(
      AttemptOutcomeState::kUncommitted, /*is_idempotent=*/false,
      /*server_retry_delay=*/std::nullopt, /*attempt_number=*/1, kBudget);
  EXPECT_TRUE(uncommitted.should_retry);
  EXPECT_EQ(uncommitted.backoff_delay, std::chrono::nanoseconds::zero());

  RetryDecision const transport_non_idem = EvaluateRetryOracle(
      AttemptOutcomeState::kTransportFailure, /*is_idempotent=*/false,
      /*server_retry_delay=*/std::nullopt, /*attempt_number=*/1, kBudget);
  EXPECT_FALSE(transport_non_idem.should_retry);

  RetryDecision const transport_idem = EvaluateRetryOracle(
      AttemptOutcomeState::kTransportFailure, /*is_idempotent=*/true,
      /*server_retry_delay=*/std::nullopt, /*attempt_number=*/2, kBudget);
  EXPECT_TRUE(transport_idem.should_retry);
  EXPECT_EQ(transport_idem.backoff_delay, std::chrono::nanoseconds::zero());

  RetryDecision const server_no_info = EvaluateRetryOracle(
      AttemptOutcomeState::kServerResult, /*is_idempotent=*/true,
      /*server_retry_delay=*/std::nullopt, /*attempt_number=*/1, kBudget);
  EXPECT_FALSE(server_no_info.should_retry);

  RetryDecision const server_non_idem = EvaluateRetryOracle(
      AttemptOutcomeState::kServerResult, /*is_idempotent=*/false,
      /*server_retry_delay=*/std::chrono::milliseconds(25),
      /*attempt_number=*/1, kBudget);
  EXPECT_FALSE(server_non_idem.should_retry);

  RetryDecision const server_with_info = EvaluateRetryOracle(
      AttemptOutcomeState::kServerResult, /*is_idempotent=*/true,
      /*server_retry_delay=*/std::chrono::milliseconds(25),
      /*attempt_number=*/2, kBudget);
  EXPECT_TRUE(server_with_info.should_retry);
  EXPECT_EQ(server_with_info.backoff_delay, std::chrono::milliseconds(25));

  RetryDecision const server_zero = EvaluateRetryOracle(
      AttemptOutcomeState::kServerResult, /*is_idempotent=*/true,
      /*server_retry_delay=*/std::chrono::nanoseconds::zero(),
      /*attempt_number=*/1, kBudget);
  EXPECT_TRUE(server_zero.should_retry);
  EXPECT_EQ(server_zero.backoff_delay, std::chrono::nanoseconds::zero());
}

TEST(RetryOracleTest, AttemptCapDeadlineBoundariesAndOverflowSafety) {
  constexpr std::chrono::nanoseconds kMinNs = (std::chrono::nanoseconds::min)();
  constexpr std::chrono::nanoseconds kMaxNs = (std::chrono::nanoseconds::max)();
  constexpr std::chrono::nanoseconds kMargin = kMinRetryDeadlineMargin;

  // Attempt cap.
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kUncommitted, true,
                                   std::nullopt, kMaxRetryOracleAttempts,
                                   std::chrono::seconds(1))
                   .should_retry);
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kUncommitted, true,
                                   std::nullopt, kMaxRetryOracleAttempts + 1,
                                   std::chrono::seconds(1))
                   .should_retry);

  // Remaining deadline boundary (`remaining > 1ms`).
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kUncommitted, true,
                                   std::nullopt, 1, kMinNs)
                   .should_retry);
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kUncommitted, true,
                                   std::nullopt, 1,
                                   std::chrono::nanoseconds::zero())
                   .should_retry);
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kUncommitted, true,
                                   std::nullopt, 1, kMargin)
                   .should_retry);
  EXPECT_TRUE(EvaluateRetryOracle(AttemptOutcomeState::kUncommitted, true,
                                  std::nullopt, 1,
                                  kMargin + std::chrono::nanoseconds(1))
                  .should_retry);

  // Server delay boundary (`remaining - delay > 1ms`).
  constexpr std::chrono::milliseconds kDelay{10};
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kServerResult, true,
                                   kDelay, 1, kDelay + kMargin)
                   .should_retry);
  EXPECT_TRUE(
      EvaluateRetryOracle(AttemptOutcomeState::kServerResult, true, kDelay, 1,
                          kDelay + kMargin + std::chrono::nanoseconds(1))
          .should_retry);

  // Negative and extreme server delays do not overflow or grant retries.
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kServerResult, true,
                                   std::chrono::nanoseconds(-1), 1, kMaxNs)
                   .should_retry);
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kServerResult, true,
                                   kMinNs, 1, kMaxNs)
                   .should_retry);
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kServerResult, true,
                                   kMaxNs, 1, kMinNs)
                   .should_retry);
  EXPECT_FALSE(EvaluateRetryOracle(AttemptOutcomeState::kServerResult, true,
                                   kMaxNs, 1, kMaxNs)
                   .should_retry);
  EXPECT_TRUE(EvaluateRetryOracle(
                  AttemptOutcomeState::kServerResult, true,
                  kMaxNs - kMargin - std::chrono::nanoseconds(1), 1, kMaxNs)
                  .should_retry);
}

// --- RetryingVRpc -----------------------------------------------------------

TEST(RetryingVRpcTest, CompletesImmediatelyOnSuccess) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    cb(VirtualRpcResponse());
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, IsOk());
      },
      RetryingVRpc::Options{3, true, {}}, nullptr);

  EXPECT_EQ(factory_calls, 1);
  EXPECT_TRUE(cb_invoked);
}

TEST(RetryingVRpcTest, CompletesImmediatelyOnNonRetryableError) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    cb(google::cloud::internal::InvalidArgumentError("Bad request format",
                                                     GCP_ERROR_INFO()));
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, StatusIs(StatusCode::kInvalidArgument));
      },
      RetryingVRpc::Options{3, true, {}}, nullptr);

  EXPECT_EQ(factory_calls, 1);
  EXPECT_TRUE(cb_invoked);
}

TEST(RetryingVRpcTest, RetriesOnRetryableErrorsUpToMaxAttempts) {
  int factory_calls = 0;
  std::vector<std::chrono::nanoseconds> scheduled_delays;

  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    if (factory_calls < 3) {
      cb(google::cloud::internal::UnavailableError("Connection contended",
                                                   GCP_ERROR_INFO()));
    } else {
      cb(VirtualRpcResponse());
    }
  };

  auto scheduler = [&](std::chrono::nanoseconds delay,
                       std::function<void()> const& task) {
    scheduled_delays.push_back(delay);
    task();
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, IsOk());
      },
      RetryingVRpc::Options{3, true, {}}, scheduler);

  EXPECT_EQ(factory_calls, 3);
  EXPECT_TRUE(cb_invoked);
  ASSERT_EQ(scheduled_delays.size(), 2);
  // Full jitter: attempt n waits in [0, min(1s, 10ms * 2^(n-1))).
  EXPECT_GE(scheduled_delays[0], std::chrono::nanoseconds::zero());
  EXPECT_LT(scheduled_delays[0], std::chrono::milliseconds(10));
  EXPECT_GE(scheduled_delays[1], std::chrono::nanoseconds::zero());
  EXPECT_LT(scheduled_delays[1], std::chrono::milliseconds(20));
}

TEST(RetryingVRpcTest, ExhaustsAttemptsAndReturnsLastError) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    cb(google::cloud::internal::ResourceExhaustedError("Capacity saturated",
                                                       GCP_ERROR_INFO()));
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, StatusIs(StatusCode::kResourceExhausted));
      },
      RetryingVRpc::Options{3, true, {}}, RunImmediately);

  EXPECT_EQ(factory_calls, 3);
  EXPECT_TRUE(cb_invoked);
}

TEST(RetryingVRpcTest, RespectsLowerMaxAttemptsWithoutCallingHooksOnLast) {
  for (int max_attempts : {0, 1, 2}) {
    int factory_calls = 0;
    int on_failure_calls = 0;
    int next_backoff_calls = 0;
    RetryingVRpc::Options opts;
    opts.max_attempts = max_attempts;
    opts.policy.on_failure = [&](google::cloud::Status const&) {
      ++on_failure_calls;
      return true;
    };
    opts.policy.next_backoff = [&]() {
      ++next_backoff_calls;
      return std::chrono::milliseconds(5);
    };

    RetryingVRpc::Execute(
        [&](RetryingVRpc::GenericCallback const& cb) {
          ++factory_calls;
          cb(google::cloud::internal::UnavailableError("transient",
                                                       GCP_ERROR_INFO()));
        },
        [](google::cloud::StatusOr<VirtualRpcResponse> const&) {}, opts,
        RunImmediately);

    int const expected_attempts = max_attempts <= 1 ? 1 : max_attempts;
    EXPECT_EQ(factory_calls, expected_attempts)
        << "max_attempts=" << max_attempts;
    EXPECT_EQ(on_failure_calls, expected_attempts - 1)
        << "max_attempts=" << max_attempts;
    EXPECT_EQ(next_backoff_calls, expected_attempts - 1)
        << "max_attempts=" << max_attempts;
  }
}

TEST(RetryingVRpcTest, SynchronousFallbackWhenSchedulerIsNull) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    if (factory_calls < 3) {
      cb(google::cloud::internal::UnavailableError("Transient socket error",
                                                   GCP_ERROR_INFO()));
    } else {
      cb(VirtualRpcResponse());
    }
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, IsOk());
      },
      RetryingVRpc::Options{3, true, {}}, nullptr);

  EXPECT_EQ(factory_calls, 3);
  EXPECT_TRUE(cb_invoked);
}

TEST(RetryingVRpcTest, PoolRejectedIsNeverRetried) {
  int factory_calls = 0;
  int on_failure_calls = 0;
  int next_backoff_calls = 0;
  RetryingVRpc::Options opts;
  opts.is_idempotent = true;
  opts.policy.on_failure = [&](google::cloud::Status const&) {
    ++on_failure_calls;
    return true;
  };
  opts.policy.next_backoff = [&]() {
    ++next_backoff_calls;
    return std::chrono::milliseconds(5);
  };

  google::cloud::Status final_status;
  RetryingVRpc::Execute(
      [&](RetryingVRpc::GenericCallback const& cb) {
        ++factory_calls;
        google::cloud::Status status =
            google::cloud::internal::ResourceExhaustedError("Pool queue full",
                                                            GCP_ERROR_INFO());
        MarkPoolRejected(status);
        cb(std::move(status));
      },
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        final_status = resp.status();
      },
      opts, RunImmediately);

  EXPECT_EQ(factory_calls, 1);
  EXPECT_EQ(on_failure_calls, 0);
  EXPECT_EQ(next_backoff_calls, 0);
  EXPECT_THAT(final_status, StatusIs(StatusCode::kResourceExhausted));
  EXPECT_TRUE(IsPoolRejected(final_status));
  EXPECT_TRUE(IsWriteUncommitted(final_status));
}

TEST(RetryingVRpcTest, NonIdempotentNoRetryIfMightHaveLeftClient) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    cb(google::cloud::internal::UnavailableError(
        "Connection dropped after write completed", GCP_ERROR_INFO()));
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, StatusIs(StatusCode::kUnavailable));
      },
      RetryingVRpc::Options{3, false, {}}, nullptr);

  EXPECT_EQ(factory_calls, 1);
  EXPECT_TRUE(cb_invoked);
}

TEST(RetryingVRpcTest, NonIdempotentRetriesIfWriteUncommitted) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    if (factory_calls < 3) {
      google::cloud::Status status = google::cloud::internal::UnavailableError(
          "Write failed pre-socket", GCP_ERROR_INFO());
      MarkWriteUncommitted(status);
      cb(std::move(status));
    } else {
      cb(VirtualRpcResponse());
    }
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, IsOk());
      },
      RetryingVRpc::Options{3, false, {}}, RunImmediately);

  EXPECT_EQ(factory_calls, 3);
  EXPECT_TRUE(cb_invoked);
}

TEST(RetryingVRpcTest,
     IdempotentRetriesOnServerErrorWithRetryInfoAndHonorsServerDelay) {
  int factory_calls = 0;
  std::vector<std::chrono::nanoseconds> scheduled_delays;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    if (factory_calls == 1) {
      google::cloud::Status status = google::cloud::internal::UnavailableError(
          "Server overloaded", GCP_ERROR_INFO());
      MarkServerResult(status);
      SetServerRetryDelay(status, std::chrono::milliseconds(35));
      cb(std::move(status));
    } else {
      cb(VirtualRpcResponse());
    }
  };

  auto scheduler = [&](std::chrono::nanoseconds delay,
                       std::function<void()> const& task) {
    scheduled_delays.push_back(delay);
    task();
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, IsOk());
      },
      RetryingVRpc::Options{3, true, {}}, scheduler);

  EXPECT_EQ(factory_calls, 2);
  EXPECT_TRUE(cb_invoked);
  ASSERT_EQ(scheduled_delays.size(), 1);
  EXPECT_EQ(scheduled_delays[0], std::chrono::milliseconds(35));
}

TEST(RetryingVRpcTest, ServerRetryDelayIgnoredWhenNotServerResult) {
  int factory_calls = 0;
  std::vector<std::chrono::nanoseconds> scheduled_delays;
  RetryingVRpc::Execute(
      [&](RetryingVRpc::GenericCallback const& cb) {
        if (++factory_calls == 1) {
          google::cloud::Status status =
              google::cloud::internal::UnavailableError("transport drop",
                                                        GCP_ERROR_INFO());
          SetServerRetryDelay(status, std::chrono::seconds(30));
          cb(std::move(status));
        } else {
          cb(VirtualRpcResponse());
        }
      },
      [](google::cloud::StatusOr<VirtualRpcResponse> const&) {},
      RetryingVRpc::Options{3, true, {}},
      [&](std::chrono::nanoseconds delay, std::function<void()> const& task) {
        scheduled_delays.push_back(delay);
        task();
      });

  EXPECT_EQ(factory_calls, 2);
  for (std::chrono::nanoseconds delay : scheduled_delays) {
    EXPECT_LT(delay, RetryingVRpc::kInitialBackoff);
  }
}

TEST(RetryingVRpcTest,
     NonIdempotentDoesNotRetryOnServerErrorEvenWithRetryInfo) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    google::cloud::Status status = google::cloud::internal::UnavailableError(
        "Server overloaded", GCP_ERROR_INFO());
    MarkServerResult(status);
    SetServerRetryDelay(status, std::chrono::milliseconds(35));
    cb(std::move(status));
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, StatusIs(StatusCode::kUnavailable));
      },
      RetryingVRpc::Options{3, false, {}}, RunImmediately);

  EXPECT_EQ(factory_calls, 1);
  EXPECT_TRUE(cb_invoked);
}

TEST(RetryingVRpcTest, NonIdempotentDoesNotRetryOnServerErrorWithoutRetryInfo) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    google::cloud::Status status = google::cloud::internal::UnavailableError(
        "Server error without retry", GCP_ERROR_INFO());
    MarkServerResult(status);
    cb(std::move(status));
  };

  bool cb_invoked = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        cb_invoked = true;
        EXPECT_THAT(resp, StatusIs(StatusCode::kUnavailable));
      },
      RetryingVRpc::Options{3, false, {}}, RunImmediately);

  EXPECT_EQ(factory_calls, 1);
  EXPECT_TRUE(cb_invoked);
}

// --- Backoff math -----------------------------------------------------------

TEST(RetryingVRpcBackoffTest, FirstTurnoverIsFastAndJittered) {
  for (double u : {0.0, 0.25, 0.5, 0.999}) {
    std::chrono::nanoseconds const d = RetryingVRpc::ComputeBackoff(
        1, /*session_turnover=*/true, std::chrono::nanoseconds::zero(), u);
    EXPECT_GE(d, std::chrono::nanoseconds::zero());
    EXPECT_LT(d, RetryingVRpc::kMaxTurnoverDelay);
  }
  // Jitter spreads callers so a shared GoAway wave does not retry in lockstep.
  EXPECT_NE(RetryingVRpc::ComputeBackoff(1, true,
                                         std::chrono::nanoseconds::zero(), 0.1),
            RetryingVRpc::ComputeBackoff(
                1, true, std::chrono::nanoseconds::zero(), 0.9));
}

TEST(RetryingVRpcBackoffTest, RepeatedTurnoverFallsBackToExponential) {
  std::chrono::nanoseconds const d = RetryingVRpc::ComputeBackoff(
      2, /*session_turnover=*/true, std::chrono::nanoseconds::zero(), 0.999);
  EXPECT_GT(d, RetryingVRpc::kMaxTurnoverDelay);
  EXPECT_LT(d, std::chrono::milliseconds(20));
}

TEST(RetryingVRpcBackoffTest, ExponentialCapIsTruncatedAtMax) {
  for (int attempt = 1; attempt <= 40; ++attempt) {
    std::chrono::nanoseconds const d = RetryingVRpc::ComputeBackoff(
        attempt, false, std::chrono::nanoseconds::zero(), 0.999999);
    EXPECT_LT(d, RetryingVRpc::kMaxBackoff) << "attempt=" << attempt;
    EXPECT_GE(d, std::chrono::nanoseconds::zero());
  }
  // Cap doubles: attempt 3 -> 40ms.
  EXPECT_LT(RetryingVRpc::ComputeBackoff(
                3, false, std::chrono::nanoseconds::zero(), 0.999),
            std::chrono::milliseconds(40));
  EXPECT_GT(RetryingVRpc::ComputeBackoff(
                3, false, std::chrono::nanoseconds::zero(), 0.999),
            std::chrono::milliseconds(39));
}

TEST(RetryingVRpcBackoffTest, PolicyDelayIsUsedAsCap) {
  std::chrono::nanoseconds const d = RetryingVRpc::ComputeBackoff(
      1, false, std::chrono::milliseconds(500), 0.5);
  EXPECT_EQ(d, std::chrono::milliseconds(250));
}

TEST(RetryingVRpcBackoffTest, ExtremeInputsAreClampedWithoutOverflow) {
  constexpr std::chrono::nanoseconds kZero = std::chrono::nanoseconds::zero();
  constexpr std::chrono::nanoseconds kMaxNs = (std::chrono::nanoseconds::max)();
  EXPECT_EQ(RetryingVRpc::ComputeBackoff(1, false, kZero, -1.0), kZero);
  EXPECT_EQ(RetryingVRpc::ComputeBackoff(
                1, false, kZero, std::numeric_limits<double>::quiet_NaN()),
            kZero);
  EXPECT_LT(RetryingVRpc::ComputeBackoff(1, false, kZero, 5.0),
            std::chrono::milliseconds(10));
  EXPECT_EQ(RetryingVRpc::ComputeBackoff((std::numeric_limits<int>::min)(),
                                         false, kZero, 0.5),
            std::chrono::milliseconds(5));
  std::chrono::nanoseconds const huge =
      RetryingVRpc::ComputeBackoff(1, false, kMaxNs, std::nextafter(1.0, 0.0));
  EXPECT_GE(huge, kZero);
  EXPECT_LT(huge, kMaxNs);
}

// --- Stop conditions --------------------------------------------------------

TEST(RetryingVRpcTest, ExpiredAndMinDeadlinesStopRetries) {
  for (std::chrono::system_clock::time_point deadline :
       {std::chrono::system_clock::now() - std::chrono::seconds(1),
        (std::chrono::system_clock::time_point::min)()}) {
    int factory_calls = 0;
    RetryingVRpc::Options opts;
    opts.policy.deadline = deadline;
    google::cloud::Status final_status;
    RetryingVRpc::Execute(
        [&](RetryingVRpc::GenericCallback const& cb) {
          ++factory_calls;
          cb(google::cloud::internal::UnavailableError("transient",
                                                       GCP_ERROR_INFO()));
        },
        [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
          final_status = r.status();
        },
        opts, RunImmediately);
    EXPECT_EQ(factory_calls, 1);
    EXPECT_THAT(final_status, StatusIs(StatusCode::kUnavailable));
  }
}

TEST(RetryingVRpcTest, ServerRetryDelayMustFitDeadlineUnlessUnbounded) {
  // Delay exceeds remaining deadline: do not retry.
  {
    int factory_calls = 0;
    RetryingVRpc::Options opts;
    opts.policy.deadline =
        std::chrono::system_clock::now() + std::chrono::milliseconds(50);
    RetryingVRpc::Execute(
        [&](RetryingVRpc::GenericCallback const& cb) {
          ++factory_calls;
          google::cloud::Status status =
              google::cloud::internal::UnavailableError("slow down",
                                                        GCP_ERROR_INFO());
          MarkServerResult(status);
          SetServerRetryDelay(status, std::chrono::seconds(5));
          cb(std::move(status));
        },
        [](google::cloud::StatusOr<VirtualRpcResponse> const&) {}, opts,
        RunImmediately);
    EXPECT_EQ(factory_calls, 1);
  }
  // Unbounded deadline (`time_point::max()`): no artificial 1-hour clamp.
  {
    int factory_calls = 0;
    std::vector<std::chrono::nanoseconds> delays;
    RetryingVRpc::Execute(
        [&](RetryingVRpc::GenericCallback const& cb) {
          if (++factory_calls == 1) {
            google::cloud::Status status =
                google::cloud::internal::UnavailableError("long backoff",
                                                          GCP_ERROR_INFO());
            MarkServerResult(status);
            SetServerRetryDelay(status, std::chrono::hours(2));
            cb(std::move(status));
          } else {
            cb(VirtualRpcResponse());
          }
        },
        [](google::cloud::StatusOr<VirtualRpcResponse> const&) {},
        RetryingVRpc::Options{},
        [&](std::chrono::nanoseconds d, std::function<void()> const& t) {
          delays.push_back(d);
          t();
        });
    EXPECT_EQ(factory_calls, 2);
    ASSERT_EQ(delays.size(), 1);
    EXPECT_EQ(delays[0], std::chrono::hours(2));
  }
}

TEST(RetryingVRpcTest, UserRetryPolicyCanStopRetries) {
  int factory_calls = 0;
  int policy_calls = 0;
  int backoff_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    cb(google::cloud::internal::UnavailableError("transient",
                                                 GCP_ERROR_INFO()));
  };
  RetryingVRpc::Options opts;
  opts.policy.on_failure = [&](google::cloud::Status const&) {
    return ++policy_calls < 2;  // allow exactly one retry
  };
  opts.policy.next_backoff = [&]() {
    ++backoff_calls;
    return std::chrono::milliseconds(5);
  };
  RetryingVRpc::Execute(
      factory, [](google::cloud::StatusOr<VirtualRpcResponse> const&) {}, opts,
      RunImmediately);
  EXPECT_EQ(factory_calls, 2);
  EXPECT_EQ(policy_calls, 2);
  EXPECT_EQ(backoff_calls, 1);
}

TEST(RetryingVRpcTest, UserBackoffPolicyIsConsulted) {
  int backoff_calls = 0;
  std::vector<std::chrono::nanoseconds> delays;
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    if (++factory_calls < 3) {
      cb(google::cloud::internal::UnavailableError("transient",
                                                   GCP_ERROR_INFO()));
    } else {
      cb(VirtualRpcResponse());
    }
  };
  RetryingVRpc::Options opts;
  opts.policy.next_backoff = [&]() -> std::chrono::nanoseconds {
    ++backoff_calls;
    return std::chrono::milliseconds(4);
  };
  RetryingVRpc::Execute(
      factory, [](google::cloud::StatusOr<VirtualRpcResponse> const&) {}, opts,
      [&](std::chrono::nanoseconds d, std::function<void()> const& t) {
        delays.push_back(d);
        t();
      });
  EXPECT_EQ(backoff_calls, 2);
  for (std::chrono::nanoseconds d : delays) {
    EXPECT_LT(d, std::chrono::milliseconds(4));
  }
}

TEST(RetryingVRpcTest, FirstTurnoverSkipsUserBackoffPolicy) {
  int backoff_calls = 0;
  int factory_calls = 0;
  std::vector<std::chrono::nanoseconds> delays;
  RetryingVRpc::Options opts;
  opts.policy.next_backoff = [&]() -> std::chrono::nanoseconds {
    ++backoff_calls;
    return std::chrono::milliseconds(500);
  };
  RetryingVRpc::Execute(
      [&](RetryingVRpc::GenericCallback const& cb) {
        if (++factory_calls < 3) {
          google::cloud::Status s = google::cloud::internal::UnavailableError(
              "session rotated", GCP_ERROR_INFO());
          MarkSessionTurnover(s);
          cb(std::move(s));
        } else {
          cb(VirtualRpcResponse());
        }
      },
      [](google::cloud::StatusOr<VirtualRpcResponse> const&) {}, opts,
      [&](std::chrono::nanoseconds d, std::function<void()> const& t) {
        delays.push_back(d);
        t();
      });
  EXPECT_EQ(factory_calls, 3);
  // First turnover uses kMaxTurnoverDelay without advancing next_backoff;
  // second turnover consults next_backoff.
  EXPECT_EQ(backoff_calls, 1);
  ASSERT_EQ(delays.size(), 2);
  EXPECT_LT(delays[0], RetryingVRpc::kMaxTurnoverDelay);
  EXPECT_LT(delays[1], std::chrono::milliseconds(500));
}

TEST(RetryingVRpcTest, DeadlineExceededRetriedOnlyBeforeOperationDeadline) {
  // Per-attempt timeout with plenty of operation budget left: retry.
  {
    int calls = 0;
    auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
      if (++calls < 2) {
        cb(google::cloud::internal::DeadlineExceededError("attempt timeout",
                                                          GCP_ERROR_INFO()));
      } else {
        cb(VirtualRpcResponse());
      }
    };
    RetryingVRpc::Options opts;
    opts.policy.deadline =
        std::chrono::system_clock::now() + std::chrono::seconds(30);
    bool ok = false;
    RetryingVRpc::Execute(
        factory,
        [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
          ok = r.ok();
        },
        opts, RunImmediately);
    EXPECT_EQ(calls, 2);
    EXPECT_TRUE(ok);
  }
  // Operation deadline already passed: surface DEADLINE_EXCEEDED immediately.
  {
    int calls = 0;
    auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
      ++calls;
      cb(google::cloud::internal::DeadlineExceededError("user deadline",
                                                        GCP_ERROR_INFO()));
    };
    RetryingVRpc::Options opts;
    opts.policy.deadline =
        std::chrono::system_clock::now() - std::chrono::milliseconds(1);
    google::cloud::Status final_status;
    RetryingVRpc::Execute(
        factory,
        [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
          final_status = r.status();
        },
        opts, RunImmediately);
    EXPECT_EQ(calls, 1);
    EXPECT_THAT(final_status, StatusIs(StatusCode::kDeadlineExceeded));
  }
}

TEST(RetryingVRpcTest, RetryAmplificationIsBoundedByOracleCap) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    google::cloud::Status s = google::cloud::internal::UnavailableError(
        "session closed", GCP_ERROR_INFO());
    MarkSessionTurnover(s);
    cb(std::move(s));
  };
  RetryingVRpc::Options opts;
  opts.max_attempts = 10;  // capped by kMaxRetryOracleAttempts
  opts.policy.on_failure = [](google::cloud::Status const&) { return true; };
  std::shared_ptr<RetryingVRpc> loop = RetryingVRpc::Execute(
      factory, [](google::cloud::StatusOr<VirtualRpcResponse> const&) {}, opts,
      RunImmediately);
  EXPECT_EQ(factory_calls, kMaxRetryOracleAttempts);
  EXPECT_EQ(loop->attempts_started(), factory_calls);
}

// --- Lifecycle, cancellation, and edge cases --------------------------------

TEST(RetryingVRpcTest, CallbackInvokedExactlyOnceUnderCancelRace) {
  for (int iter = 0; iter < 100; ++iter) {
    std::atomic<int> callbacks{0};
    RetryingVRpc::GenericCallback pending;
    std::mutex mu;
    auto factory = [&](RetryingVRpc::GenericCallback cb) {
      std::lock_guard<std::mutex> l(mu);
      pending = std::move(cb);
    };
    std::shared_ptr<RetryingVRpc> loop = RetryingVRpc::Execute(
        factory,
        [&](google::cloud::StatusOr<VirtualRpcResponse> const&) {
          ++callbacks;
        },
        RetryingVRpc::Options{},
        [](std::chrono::nanoseconds, std::function<void()> const& t) { t(); });
    RetryingVRpc::GenericCallback cb;
    {
      std::lock_guard<std::mutex> l(mu);
      cb = std::move(pending);
    }
    bool const fail_attempt = (iter % 2) == 1;
    std::thread completer([&] {
      if (fail_attempt) {
        cb(google::cloud::internal::UnavailableError("transient",
                                                     GCP_ERROR_INFO()));
      } else {
        cb(VirtualRpcResponse());
      }
    });
    std::thread canceller([&] { loop->Cancel(); });
    completer.join();
    canceller.join();
    EXPECT_EQ(callbacks.load(), 1) << "iter=" << iter;
  }
}

TEST(RetryingVRpcTest, CancelBeforeStartMarksWriteUncommitted) {
  int factory_calls = 0;
  google::cloud::Status final_status;
  std::shared_ptr<RetryingVRpc> loop = RetryingVRpc::Create(
      [&](RetryingVRpc::GenericCallback const&) { ++factory_calls; },
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
        final_status = r.status();
      },
      RetryingVRpc::Options{}, nullptr);
  loop->Cancel();
  loop->StartAttempt();
  EXPECT_EQ(factory_calls, 0);
  EXPECT_EQ(loop->attempts_started(), 0);
  EXPECT_THAT(final_status, StatusIs(StatusCode::kCancelled));
  EXPECT_TRUE(IsWriteUncommitted(final_status));
}

TEST(RetryingVRpcTest, CancelBeforeRetryStopsLoop) {
  int factory_calls = 0;
  std::function<void()> scheduled;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    google::cloud::Status status = google::cloud::internal::UnavailableError(
        "transient", GCP_ERROR_INFO());
    MarkServerResult(status);
    SetServerRetryDelay(status, std::chrono::milliseconds(100));
    cb(std::move(status));
  };
  google::cloud::Status final_status;
  std::shared_ptr<RetryingVRpc> loop = RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
        final_status = r.status();
      },
      RetryingVRpc::Options{},
      [&](std::chrono::nanoseconds, std::function<void()> t) {
        scheduled = std::move(t);
      });
  ASSERT_NE(scheduled, nullptr);
  loop->Cancel();
  scheduled();
  EXPECT_EQ(factory_calls, 1);
  EXPECT_THAT(final_status, StatusIs(StatusCode::kCancelled));
  EXPECT_FALSE(IsWriteUncommitted(final_status));
}

TEST(RetryingVRpcTest, DestroyedLoopFulfillsWithUnavailable) {
  // Never started -> marked write-uncommitted.
  {
    google::cloud::Status final_status;
    {
      std::shared_ptr<RetryingVRpc> loop = RetryingVRpc::Create(
          [](RetryingVRpc::GenericCallback const&) {},
          [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
            final_status = r.status();
          },
          RetryingVRpc::Options{}, nullptr);
    }
    EXPECT_THAT(final_status, StatusIs(StatusCode::kUnavailable));
    EXPECT_TRUE(IsWriteUncommitted(final_status));
  }
  // Started and factory dropped the callback -> not marked write-uncommitted.
  {
    google::cloud::Status final_status;
    {
      std::shared_ptr<RetryingVRpc> loop = RetryingVRpc::Execute(
          [](RetryingVRpc::GenericCallback const&) {},
          [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
            final_status = r.status();
          },
          RetryingVRpc::Options{}, nullptr);
    }
    EXPECT_THAT(final_status, StatusIs(StatusCode::kUnavailable));
    EXPECT_FALSE(IsWriteUncommitted(final_status));
  }
}

TEST(RetryingVRpcTest, NullFactoryAndNullCallbackHandledSafely) {
  google::cloud::Status final_status;
  std::shared_ptr<RetryingVRpc> loop = RetryingVRpc::Execute(
      nullptr,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
        final_status = r.status();
      },
      RetryingVRpc::Options{}, nullptr);
  EXPECT_EQ(loop->attempts_started(), 0);
  EXPECT_THAT(final_status, StatusIs(StatusCode::kInvalidArgument));
  EXPECT_TRUE(IsWriteUncommitted(final_status));

  // Null callback must not crash on either null factory or normal completion.
  RetryingVRpc::Execute(nullptr, nullptr, RetryingVRpc::Options{}, nullptr);
  RetryingVRpc::Execute(
      [](RetryingVRpc::GenericCallback const& cb) { cb(VirtualRpcResponse()); },
      nullptr, RetryingVRpc::Options{}, nullptr);
}

TEST(RetryingVRpcTest, DuplicateAttemptCallbackAndDuplicateStartAreIgnored) {
  int factory_calls = 0;
  int user_callbacks = 0;
  int scheduled_calls = 0;
  RetryingVRpc::GenericCallback first_cb;
  std::function<void()> scheduled;

  std::shared_ptr<RetryingVRpc> loop = RetryingVRpc::Execute(
      [&](RetryingVRpc::GenericCallback cb) {
        ++factory_calls;
        if (factory_calls == 1) {
          first_cb = std::move(cb);
        } else {
          cb(VirtualRpcResponse());
        }
      },
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& r) {
        ++user_callbacks;
        EXPECT_THAT(r, IsOk());
      },
      RetryingVRpc::Options{},
      [&](std::chrono::nanoseconds, std::function<void()> t) {
        ++scheduled_calls;
        scheduled = std::move(t);
      });

  // Calling StartAttempt() while attempt 1 is in flight is ignored.
  loop->StartAttempt();
  EXPECT_EQ(factory_calls, 1);

  google::cloud::Status retryable =
      google::cloud::internal::UnavailableError("transient", GCP_ERROR_INFO());
  MarkServerResult(retryable);
  SetServerRetryDelay(retryable, std::chrono::milliseconds(10));
  first_cb(retryable);
  // Duplicate completion of attempt 1 must not schedule another retry or
  // complete the user callback.
  first_cb(retryable);
  first_cb(google::cloud::internal::InvalidArgumentError("stale duplicate",
                                                         GCP_ERROR_INFO()));
  EXPECT_EQ(scheduled_calls, 1);
  EXPECT_EQ(user_callbacks, 0);

  ASSERT_NE(scheduled, nullptr);
  scheduled();
  EXPECT_EQ(factory_calls, 2);
  EXPECT_EQ(user_callbacks, 1);
}

TEST(RetryingVRpcTest, UncommittedAbortedCancelledAndInternalAreRetried) {
  for (google::cloud::Status const& base_err :
       {google::cloud::internal::AbortedError("session aborted pre-write",
                                              GCP_ERROR_INFO()),
        google::cloud::internal::CancelledError("stream cancelled pre-write",
                                                GCP_ERROR_INFO()),
        google::cloud::internal::InternalError("stream reset pre-write",
                                               GCP_ERROR_INFO())}) {
    int factory_calls = 0;
    auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
      if (++factory_calls == 1) {
        google::cloud::Status status = base_err;
        MarkWriteUncommitted(status);
        cb(std::move(status));
      } else {
        cb(VirtualRpcResponse());
      }
    };

    bool ok = false;
    RetryingVRpc::Execute(
        factory,
        [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
          ok = resp.ok();
        },
        RetryingVRpc::Options{3, false, {}}, RunImmediately);
    EXPECT_EQ(factory_calls, 2) << base_err;
    EXPECT_TRUE(ok) << base_err;
  }
}

TEST(RetryingVRpcTest, ServerResultWithRetryInfoOnAbortedAndInternalIsRetried) {
  for (google::cloud::Status const& base_err :
       {google::cloud::internal::AbortedError("tablet abort with retry_info",
                                              GCP_ERROR_INFO()),
        google::cloud::internal::InternalError(
            "transient internal with retry_info", GCP_ERROR_INFO())}) {
    int factory_calls = 0;
    std::vector<std::chrono::nanoseconds> delays;
    auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
      if (++factory_calls == 1) {
        google::cloud::Status status = base_err;
        MarkServerResult(status);
        SetServerRetryDelay(status, std::chrono::milliseconds(25));
        cb(std::move(status));
      } else {
        cb(VirtualRpcResponse());
      }
    };

    bool ok = false;
    RetryingVRpc::Execute(
        factory,
        [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
          ok = resp.ok();
        },
        RetryingVRpc::Options{3, true, {}},
        [&](std::chrono::nanoseconds d, std::function<void()> const& task) {
          delays.push_back(d);
          task();
        });
    EXPECT_EQ(factory_calls, 2) << base_err;
    EXPECT_TRUE(ok) << base_err;
    ASSERT_EQ(delays.size(), 1);
    EXPECT_EQ(delays[0], std::chrono::milliseconds(25));
  }
}

TEST(RetryingVRpcTest,
     ServerResultWithoutRetryInfoIsNotRetriedEvenOnUnavailable) {
  int factory_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    ++factory_calls;
    google::cloud::Status status = google::cloud::internal::UnavailableError(
        "Server ErrorResponse without RetryInfo", GCP_ERROR_INFO());
    MarkServerResult(status);
    cb(std::move(status));
  };

  google::cloud::Status final_status;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        final_status = resp.status();
      },
      RetryingVRpc::Options{3, true, {}}, RunImmediately);
  EXPECT_EQ(factory_calls, 1);
  EXPECT_THAT(final_status, StatusIs(StatusCode::kUnavailable));
}

TEST(RetryingVRpcTest,
     ZeroDurationServerRetryDelayHonoredWithoutClientBackoff) {
  int factory_calls = 0;
  int backoff_policy_calls = 0;
  int scheduler_calls = 0;
  auto factory = [&](RetryingVRpc::GenericCallback const& cb) {
    if (++factory_calls == 1) {
      google::cloud::Status status = google::cloud::internal::UnavailableError(
          "Immediate retry requested by server", GCP_ERROR_INFO());
      MarkServerResult(status);
      SetServerRetryDelay(status, std::chrono::nanoseconds::zero());
      cb(std::move(status));
    } else {
      cb(VirtualRpcResponse());
    }
  };

  RetryingVRpc::Options opts;
  opts.max_attempts = 3;
  opts.is_idempotent = true;
  opts.policy.next_backoff = [&]() -> std::chrono::nanoseconds {
    ++backoff_policy_calls;
    return std::chrono::milliseconds(500);
  };

  bool ok = false;
  RetryingVRpc::Execute(
      factory,
      [&](google::cloud::StatusOr<VirtualRpcResponse> const& resp) {
        ok = resp.ok();
      },
      opts,
      [&](std::chrono::nanoseconds, std::function<void()> const& task) {
        ++scheduler_calls;
        task();
      });

  EXPECT_EQ(factory_calls, 2);
  EXPECT_TRUE(ok);
  EXPECT_EQ(backoff_policy_calls, 0);
  EXPECT_EQ(scheduler_calls, 0);
}

}  // namespace
}  // namespace middleware
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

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
#include "google/cloud/bigtable/internal/sessions/logging_helper.h"
#include "google/cloud/bigtable/internal/sessions/middleware/retry_oracle.h"
#include "google/cloud/bigtable/internal/sessions/session/session_state.h"
#include "google/cloud/bigtable/internal/sessions/session/write_status.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/random.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "absl/strings/str_cat.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <utility>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace middleware {
namespace {

struct ClassifiedOutcome {
  session::AttemptOutcomeState state =
      session::AttemptOutcomeState::kServerResult;
  std::optional<std::chrono::nanoseconds> server_retry_delay;
};

bool IsRetryableTransportStatus(google::cloud::Status const& status,
                                bool has_remaining_deadline) {
  google::cloud::StatusCode const code = status.code();
  if (code == google::cloud::StatusCode::kUnavailable ||
      code == google::cloud::StatusCode::kResourceExhausted) {
    return true;
  }
  // DEADLINE_EXCEEDED is only retryable while the operation deadline still has
  // room: it then denotes a per-attempt timeout, not user deadline expiry.
  if (code == google::cloud::StatusCode::kDeadlineExceeded) {
    return has_remaining_deadline;
  }
  return false;
}

ClassifiedOutcome ClassifyOutcome(google::cloud::Status const& status,
                                  bool has_remaining_deadline) {
  // Check pool rejection before write-uncommitted because `MarkPoolRejected`
  // also sets the write-uncommitted payload.
  if (IsPoolRejected(status)) {
    return {session::AttemptOutcomeState::kRejected, std::nullopt};
  }
  if (IsWriteUncommitted(status)) {
    return {session::AttemptOutcomeState::kUncommitted, std::nullopt};
  }
  if (IsServerResult(status)) {
    return {session::AttemptOutcomeState::kServerResult,
            GetServerRetryDelay(status)};
  }
  if (IsRetryableTransportStatus(status, has_remaining_deadline)) {
    return {session::AttemptOutcomeState::kTransportFailure, std::nullopt};
  }
  return {session::AttemptOutcomeState::kServerResult, std::nullopt};
}

std::chrono::nanoseconds RemainingDeadline(
    std::chrono::system_clock::time_point deadline) {
  constexpr std::chrono::system_clock::time_point kMaxTime =
      (std::chrono::system_clock::time_point::max)();
  constexpr std::chrono::nanoseconds kMaxNs = (std::chrono::nanoseconds::max)();
  if (deadline == kMaxTime) return kMaxNs;
  std::chrono::system_clock::time_point const now =
      std::chrono::system_clock::now();
  if (deadline <= now) return std::chrono::nanoseconds::zero();
  constexpr std::chrono::system_clock::duration kMaxClockDuration =
      std::chrono::duration_cast<std::chrono::system_clock::duration>(kMaxNs);
  std::chrono::system_clock::duration const diff = deadline - now;
  if (diff >= kMaxClockDuration) return kMaxNs;
  return std::chrono::duration_cast<std::chrono::nanoseconds>(diff);
}

std::chrono::nanoseconds ApplyFullJitter(std::chrono::nanoseconds cap,
                                         double unit_random) {
  if (std::isnan(unit_random) || unit_random < 0.0) unit_random = 0.0;
  if (unit_random >= 1.0) unit_random = 0.999999;
  using Rep = std::chrono::nanoseconds::rep;
  constexpr auto kMaxRep =
      static_cast<double>((std::chrono::nanoseconds::max)().count());
  std::chrono::nanoseconds const max_result = cap - std::chrono::nanoseconds(1);
  double const scaled = static_cast<double>(cap.count()) * unit_random;
  if (scaled >= kMaxRep) return max_result;
  return (std::min)(std::chrono::nanoseconds(static_cast<Rep>(scaled)),
                    max_result);
}

}  // namespace

std::shared_ptr<RetryingVRpc> RetryingVRpc::Create(
    OperationFactory factory, GenericCallback user_callback, Options options,
    ScheduleFn scheduler) {
  return std::shared_ptr<RetryingVRpc>(
      new RetryingVRpc(std::move(factory), std::move(user_callback),
                       std::move(options), std::move(scheduler)));
}

std::shared_ptr<RetryingVRpc> RetryingVRpc::Execute(
    OperationFactory factory, GenericCallback user_callback, Options options,
    ScheduleFn scheduler) {
  ::google::cloud::bigtable_internal::sessions::internal::LogVerbose(
      2, "RetryingVRpc",
      absl::StrCat(
          "Execute - Provisioning retry pipeline, max_attempts: ",
          options.max_attempts,
          ", idempotent: ", options.is_idempotent ? "true" : "false",
          ", has_scheduler: ", scheduler != nullptr ? "true" : "false"));
  std::shared_ptr<RetryingVRpc> interceptor =
      Create(std::move(factory), std::move(user_callback), std::move(options),
             std::move(scheduler));
  interceptor->StartAttempt();
  return interceptor;
}

RetryingVRpc::RetryingVRpc(OperationFactory factory,
                           GenericCallback user_callback, Options options,
                           ScheduleFn scheduler)
    : factory_(std::move(factory)),
      user_callback_(std::move(user_callback)),
      options_(std::move(options)),
      scheduler_(std::move(scheduler)) {}

RetryingVRpc::~RetryingVRpc() {
  if (!fulfilled_) {
    Fulfill(google::cloud::internal::UnavailableError(
        "Retry loop terminated before completion", GCP_ERROR_INFO()));
  }
}

void RetryingVRpc::Cancel() {
  cancelled_.store(true, std::memory_order_release);
  Fulfill(google::cloud::internal::CancelledError(
      "Retry loop cancelled by user", GCP_ERROR_INFO()));
}

void RetryingVRpc::Fulfill(
    google::cloud::StatusOr<google::bigtable::v2::VirtualRpcResponse> result) {
  GenericCallback cb;
  OperationFactory factory_to_drop;
  ScheduleFn scheduler_to_drop;
  bool never_started = false;
  {
    std::lock_guard<std::mutex> l(mu_);
    if (fulfilled_) return;
    fulfilled_ = true;
    never_started = current_attempt_.load(std::memory_order_acquire) == 0;
    cb = std::move(user_callback_);
    // Break any reference cycles where `factory_` or `scheduler_` captures a
    // `shared_ptr<RetryingVRpc>` back to `this`.
    factory_to_drop = std::move(factory_);
    scheduler_to_drop = std::move(scheduler_);
  }
  if (cb == nullptr) return;
  if (!result.ok() && never_started) {
    google::cloud::Status status = std::move(result).status();
    MarkWriteUncommitted(status);
    cb(std::move(status));
    return;
  }
  cb(std::move(result));
}

void RetryingVRpc::StartAttempt() {
  OperationFactory factory;
  int attempt = 0;
  bool was_cancelled = false;
  {
    std::lock_guard<std::mutex> l(mu_);
    if (fulfilled_) return;
    was_cancelled = cancelled_.load(std::memory_order_acquire);
    if (!was_cancelled) {
      if (current_attempt_.load(std::memory_order_relaxed) !=
          completed_attempt_.load(std::memory_order_acquire)) {
        return;
      }
      factory = factory_;
      if (factory != nullptr) {
        attempt = current_attempt_.fetch_add(1, std::memory_order_acq_rel) + 1;
      }
    }
  }
  if (was_cancelled) {
    Fulfill(google::cloud::internal::CancelledError(
        "Retry loop cancelled by user", GCP_ERROR_INFO()));
    return;
  }
  if (factory == nullptr) {
    Fulfill(google::cloud::internal::InvalidArgumentError(
        "Virtual RPC operation factory must not be null", GCP_ERROR_INFO()));
    return;
  }

  ::google::cloud::bigtable_internal::sessions::internal::LogVerbose(
      2, "RetryingVRpc",
      absl::StrCat("StartAttempt - Initiating attempt: ", attempt, "/",
                   options_.max_attempts));

  auto interceptor_cb =
      [self = shared_from_this(), attempt](
          google::cloud::StatusOr<google::bigtable::v2::VirtualRpcResponse>
              resp) { self->HandleAttemptResult(attempt, std::move(resp)); };

  factory(std::move(interceptor_cb));
}

std::chrono::nanoseconds RetryingVRpc::ComputeBackoff(
    int attempt, bool session_turnover, std::chrono::nanoseconds policy_delay,
    double unit_random) {
  // A session turnover (GoAway / local close / transport EOF) on the first
  // failure is re-routed almost immediately to another session. The small
  // jitter prevents every client hit by the same GoAway wave from retrying
  // in lockstep. Repeated turnovers fall through to regular backoff so a
  // sustained backend outage cannot produce a tight retry loop.
  if (session_turnover && attempt <= 1) {
    return ApplyFullJitter(kMaxTurnoverDelay, unit_random);
  }
  std::chrono::nanoseconds cap = policy_delay;
  if (cap <= std::chrono::nanoseconds::zero()) {
    int const shift = attempt <= 1 ? 0 : (std::min)(attempt - 1, 16);
    cap = (std::min)(kMaxBackoff, kInitialBackoff * (std::int64_t{1} << shift));
  }
  return ApplyFullJitter(cap, unit_random);
}

int RetryingVRpc::attempts_started() const {
  return current_attempt_.load(std::memory_order_acquire);
}

std::optional<std::chrono::nanoseconds> RetryingVRpc::SelectRetryDelay(
    int attempt, google::cloud::Status const& status) const {
  if (attempt >= options_.max_attempts) return std::nullopt;
  std::chrono::nanoseconds const remaining =
      RemainingDeadline(options_.policy.deadline);
  ClassifiedOutcome const outcome =
      ClassifyOutcome(status, remaining > std::chrono::nanoseconds::zero());
  RetryDecision const decision =
      EvaluateRetryOracle(outcome.state, options_.is_idempotent,
                          outcome.server_retry_delay, attempt, remaining);
  if (!decision.should_retry) return std::nullopt;
  if (options_.policy.on_failure != nullptr &&
      !options_.policy.on_failure(status)) {
    return std::nullopt;
  }
  if (outcome.state == session::AttemptOutcomeState::kServerResult) {
    return decision.backoff_delay;
  }
  bool const turnover = IsSessionTurnover(status);
  bool const fast_turnover = turnover && attempt <= 1;
  std::chrono::nanoseconds const policy_delay =
      (!fast_turnover && options_.policy.next_backoff != nullptr)
          ? options_.policy.next_backoff()
          : std::chrono::nanoseconds::zero();
  thread_local google::cloud::internal::DefaultPRNG gen =
      google::cloud::internal::MakeDefaultPRNG();
  double const unit = std::uniform_real_distribution<double>(0.0, 1.0)(gen);
  std::chrono::nanoseconds const delay =
      ComputeBackoff(attempt, turnover, policy_delay, unit);
  // `decision.should_retry` guarantees `remaining > kMinRetryDeadlineMargin`,
  // so this subtraction cannot overflow.
  if (delay >= remaining - kMinRetryDeadlineMargin) return std::nullopt;
  return delay;
}

void RetryingVRpc::HandleAttemptResult(
    int attempt,
    google::cloud::StatusOr<google::bigtable::v2::VirtualRpcResponse> result) {
  int expected = attempt - 1;
  if (!completed_attempt_.compare_exchange_strong(expected, attempt,
                                                  std::memory_order_acq_rel)) {
    return;
  }

  ::google::cloud::bigtable_internal::sessions::internal::LogVerbose(
      2, "RetryingVRpc",
      absl::StrCat(
          "HandleAttemptResult - Attempt ", attempt,
          " completed, ok: ", result.ok() ? "true" : "false",
          ", code: ", google::cloud::StatusCodeToString(result.status().code()),
          ", message: ", result.status().message()));

  if (result.ok()) {
    Fulfill(std::move(result));
    return;
  }
  if (cancelled_.load(std::memory_order_acquire)) {
    Fulfill(google::cloud::internal::CancelledError(
        "Retry loop cancelled by user", GCP_ERROR_INFO()));
    return;
  }

  google::cloud::Status const& status = result.status();
  std::optional<std::chrono::nanoseconds> const delay =
      SelectRetryDelay(attempt, status);
  if (!delay.has_value()) {
    ::google::cloud::bigtable_internal::sessions::internal::LogVerboseWarning(
        2, "RetryingVRpc",
        absl::StrCat("HandleAttemptResult - Terminating retry loop, code: ",
                     google::cloud::StatusCodeToString(status.code()),
                     ", message: ", status.message()));
    Fulfill(std::move(result));
    return;
  }

  ::google::cloud::bigtable_internal::sessions::internal::LogVerbose(
      2, "RetryingVRpc",
      absl::StrCat("HandleAttemptResult - Attempt failed with retryable error; "
                   "scheduling retry in ns: ",
                   delay->count()));

  ScheduleFn scheduler;
  {
    std::lock_guard<std::mutex> l(mu_);
    if (fulfilled_) return;
    scheduler = scheduler_;
  }
  if (scheduler != nullptr && *delay > std::chrono::nanoseconds::zero()) {
    scheduler(*delay, [self = shared_from_this()]() { self->StartAttempt(); });
  } else {
    StartAttempt();
  }
}

}  // namespace middleware
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_RETRYING_VRPC_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_RETRYING_VRPC_H

#include "google/cloud/bigtable/internal/sessions/middleware/retry_oracle.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include "google/bigtable/v2/session.pb.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace middleware {

/// Executes outbound virtual RPCs with four-state retry evaluation
/// (`EvaluateRetryOracle`), attempt caps, deadline-fit checks, and jittered
/// backoff.
class RetryingVRpc : public std::enable_shared_from_this<RetryingVRpc> {
 public:
  using GenericCallback = std::function<void(
      google::cloud::StatusOr<google::bigtable::v2::VirtualRpcResponse>)>;

  /// Factory function invoking a single virtual RPC attempt.
  using OperationFactory = std::function<void(GenericCallback)>;

  /// Schedules a callback to run after the specified positive delay.
  using ScheduleFn =
      std::function<void(std::chrono::nanoseconds, std::function<void()>)>;

  /// Per-call retry policy supplied by callers. All fields are optional;
  /// defaults apply jittered exponential backoff and no overall deadline.
  struct CallPolicy {
    /// Absolute deadline for the whole operation (all attempts + backoff).
    std::chrono::system_clock::time_point deadline =
        (std::chrono::system_clock::time_point::max)();
    /// User retry policy hook. Called on each retryable failure that has not
    /// yet exhausted the attempt cap; returning false stops retrying (e.g., a
    /// cloned `DataRetryPolicy::OnFailure`).
    std::function<bool(google::cloud::Status const&)> on_failure;
    /// User backoff hook returning the next (pre-jitter) delay (e.g., a cloned
    /// `BackoffPolicy::OnCompletion`). When unset (or returning <= 0), the
    /// built-in truncated exponential backoff is used. Skipped when honoring a
    /// server-supplied `RetryInfo` delay or on a first-attempt session turnover
    /// fast re-route.
    std::function<std::chrono::nanoseconds()> next_backoff;
  };

  /// Configuration for a single `RetryingVRpc` execution.
  struct Options {
    /// Maximum number of attempts (including the initial attempt). Effective
    /// attempts are capped at `std::min(max_attempts, kMaxRetryOracleAttempts)`
    /// by `EvaluateRetryOracle`; values <= 1 execute a single attempt without
    /// retrying.
    int max_attempts = kMaxRetryOracleAttempts;
    bool is_idempotent = true;
    CallPolicy policy;
  };

  /// Built-in backoff parameters (used when `CallPolicy::next_backoff` is unset
  /// or returns a non-positive duration).
  static constexpr std::chrono::nanoseconds kInitialBackoff =
      std::chrono::milliseconds(10);
  static constexpr std::chrono::nanoseconds kMaxBackoff =
      std::chrono::seconds(1);
  /// Upper bound on the jittered fast re-route delay after a first-attempt
  /// session turnover.
  static constexpr std::chrono::nanoseconds kMaxTurnoverDelay =
      std::chrono::milliseconds(2);

  /// Computes the delay in `[0, cap)` before the next attempt. Exposed for
  /// testing. @p attempt is the 1-based number of the attempt that just failed.
  /// @p unit_random supplies the jitter and is clamped to `[0, 1)` (`NaN` maps
  /// to `0.0`).
  static std::chrono::nanoseconds ComputeBackoff(
      int attempt, bool session_turnover, std::chrono::nanoseconds policy_delay,
      double unit_random);

  /// Number of attempts started so far. Exposed for testing.
  int attempts_started() const;

  /// Creates a retrying interceptor pipeline without starting it.
  static std::shared_ptr<RetryingVRpc> Create(OperationFactory factory,
                                              GenericCallback user_callback,
                                              Options options,
                                              ScheduleFn scheduler);

  /// Creates and immediately starts a retrying interceptor pipeline.
  static std::shared_ptr<RetryingVRpc> Execute(OperationFactory factory,
                                               GenericCallback user_callback,
                                               Options options,
                                               ScheduleFn scheduler);

  /// Completes `user_callback` with `UNAVAILABLE` if the loop is destroyed
  /// before completion (marked write-uncommitted if no attempt was started).
  ~RetryingVRpc();

  /// Starts the next attempt (callers of `Create()` should invoke this once to
  /// begin the initial attempt). If the factory is null, completes
  /// `user_callback` with `INVALID_ARGUMENT` marked write-uncommitted.
  void StartAttempt();

  /// Cancels the retry loop and completes `user_callback` with `CANCELLED` if
  /// not already fulfilled (marked write-uncommitted if no attempt was
  /// started).
  void Cancel();

 private:
  RetryingVRpc(OperationFactory factory, GenericCallback user_callback,
               Options options, ScheduleFn scheduler);

  void HandleAttemptResult(
      int attempt,
      google::cloud::StatusOr<google::bigtable::v2::VirtualRpcResponse> result);
  std::optional<std::chrono::nanoseconds> SelectRetryDelay(
      int attempt, google::cloud::Status const& status) const;
  void Fulfill(
      google::cloud::StatusOr<google::bigtable::v2::VirtualRpcResponse> result);

  OperationFactory factory_;
  GenericCallback user_callback_;
  Options options_;
  ScheduleFn scheduler_;

  std::atomic<int> current_attempt_{0};
  std::atomic<int> completed_attempt_{0};
  std::atomic<bool> cancelled_{false};
  std::mutex mu_;
  bool fulfilled_ = false;
};

}  // namespace middleware
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_RETRYING_VRPC_H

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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_RETRY_ORACLE_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_RETRY_ORACLE_H

#include "google/cloud/bigtable/internal/sessions/session/session_state.h"
#include "google/cloud/version.h"
#include <chrono>
#include <optional>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace middleware {

/// Hard upper bound on total virtual RPC attempts (including the initial
/// attempt) permitted by `EvaluateRetryOracle`.
inline constexpr int kMaxRetryOracleAttempts = 3;

/// Minimum remaining operation deadline required after any retry delay before
/// dispatching another attempt (`remaining_deadline - delay > 1ms`).
inline constexpr std::chrono::milliseconds kMinRetryDeadlineMargin{1};

/// Four-state retry oracle decision for a virtual RPC attempt.
struct RetryDecision {
  bool should_retry = false;
  std::chrono::nanoseconds backoff_delay = std::chrono::nanoseconds::zero();
};

/// Evaluates whether a virtual RPC attempt should be retried based on the
/// four-state outcome classification (`kUncommitted`, `kTransportFailure`,
/// `kServerResult`, `kRejected`), request idempotency, optional server
/// `RetryInfo.retry_delay`, the 1-based @p attempt_number against
/// `kMaxRetryOracleAttempts`, and the deadline-fit check
/// (`remaining_deadline - delay > kMinRetryDeadlineMargin`).
///
/// For `kServerResult`, a retry is granted only when @p is_idempotent is true
/// and @p server_retry_delay holds a non-negative delay that fits within
/// @p remaining_deadline minus `kMinRetryDeadlineMargin`. For `kUncommitted`
/// and `kTransportFailure`, `backoff_delay` is zero and the caller applies
/// client-side backoff (and verifies that the chosen delay fits in
/// @p remaining_deadline).
inline RetryDecision EvaluateRetryOracle(
    session::AttemptOutcomeState outcome_state, bool is_idempotent,
    std::optional<std::chrono::nanoseconds> server_retry_delay,
    int attempt_number, std::chrono::nanoseconds remaining_deadline) {
  constexpr std::chrono::nanoseconds kZero = std::chrono::nanoseconds::zero();
  if (attempt_number >= kMaxRetryOracleAttempts ||
      remaining_deadline <= kMinRetryDeadlineMargin) {
    return {false, kZero};
  }

  switch (outcome_state) {
    case session::AttemptOutcomeState::kRejected:
      // Pool-level rejection (queue full, pool closed, terminal handshake
      // error, or circuit breaker open) -> never retry in RetryingVRpc.
      return {false, kZero};

    case session::AttemptOutcomeState::kUncommitted:
      // Rejected by a session before leaving the client -> safe to retry
      // regardless of idempotency while deadline budget remains.
      return {true, kZero};

    case session::AttemptOutcomeState::kTransportFailure:
      // Written to wire, no server response (e.g., missed heartbeat or EOF) ->
      // retry only if the operation is idempotent.
      return {is_idempotent, kZero};

    case session::AttemptOutcomeState::kServerResult:
      // Server returned ErrorResponse -> retry only if the operation is
      // idempotent, a non-negative RetryInfo delay is present, and the delay
      // fits strictly within `remaining_deadline - kMinRetryDeadlineMargin`.
      // Non-idempotent writes must never be retried after leaving the client,
      // even when the server attaches RetryInfo on a transient error.
      if (!is_idempotent || !server_retry_delay.has_value() ||
          *server_retry_delay < kZero) {
        return {false, kZero};
      }
      // `remaining_deadline > kMinRetryDeadlineMargin` holds above, so this
      // subtraction cannot overflow.
      if (*server_retry_delay < remaining_deadline - kMinRetryDeadlineMargin) {
        return {true, *server_retry_delay};
      }
      return {false, kZero};
  }
  return {false, kZero};
}

}  // namespace middleware
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_MIDDLEWARE_RETRY_ORACLE_H

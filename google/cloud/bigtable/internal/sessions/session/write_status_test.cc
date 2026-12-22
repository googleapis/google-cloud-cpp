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

#include "google/cloud/bigtable/internal/sessions/session/write_status.h"
#include "google/cloud/bigtable/internal/sessions/session/session_state.h"
#include "google/cloud/bigtable/internal/sessions/telemetry/debug_snapshot.h"
#include "google/cloud/status.h"
#include <gtest/gtest.h>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

TEST(WriteStatusTest, OkStatusIsNoOp) {
  Status ok;
  MarkWriteUncommitted(ok);
  MarkWriteCompleted(ok);
  MarkPoolRejected(ok);
  MarkSessionTurnover(ok);
  MarkServerResult(ok);
  SetServerRetryDelay(ok, std::chrono::milliseconds(50));
  EXPECT_FALSE(IsWriteUncommitted(ok));
  EXPECT_FALSE(IsWriteCompleted(ok));
  EXPECT_FALSE(IsPoolRejected(ok));
  EXPECT_FALSE(IsSessionTurnover(ok));
  EXPECT_FALSE(IsServerResult(ok));
  EXPECT_EQ(GetServerRetryDelay(ok), std::nullopt);
}

TEST(WriteStatusTest, MarkersAndRetryDelayRoundTrip) {
  Status err(StatusCode::kUnavailable, "transient");
  EXPECT_FALSE(IsWriteUncommitted(err));
  EXPECT_FALSE(IsWriteCompleted(err));
  EXPECT_FALSE(IsPoolRejected(err));
  EXPECT_FALSE(IsSessionTurnover(err));
  EXPECT_FALSE(IsServerResult(err));
  EXPECT_EQ(GetServerRetryDelay(err), std::nullopt);

  MarkWriteUncommitted(err);
  EXPECT_TRUE(IsWriteUncommitted(err));
  EXPECT_FALSE(IsWriteCompleted(err));
  EXPECT_EQ(google::cloud::internal::GetPayload(err, kWriteStatusPayloadUrl),
            "0");

  MarkWriteCompleted(err);
  EXPECT_FALSE(IsWriteUncommitted(err));
  EXPECT_TRUE(IsWriteCompleted(err));
  EXPECT_EQ(google::cloud::internal::GetPayload(err, kWriteStatusPayloadUrl),
            "1");

  MarkPoolRejected(err);
  EXPECT_TRUE(IsPoolRejected(err));
  EXPECT_TRUE(IsWriteUncommitted(err));
  EXPECT_EQ(google::cloud::internal::GetPayload(err, kWriteStatusPayloadUrl),
            "0");

  MarkSessionTurnover(err);
  EXPECT_TRUE(IsSessionTurnover(err));

  MarkServerResult(err);
  EXPECT_TRUE(IsServerResult(err));

  std::chrono::nanoseconds const delay(123456789);
  SetServerRetryDelay(err, delay);
  EXPECT_EQ(GetServerRetryDelay(err), delay);

  google::cloud::internal::SetPayload(err, kServerRetryDelayPayloadUrl,
                                      "not-a-number");
  EXPECT_EQ(GetServerRetryDelay(err), std::nullopt);
}

TEST(WriteStatusTest, RetryDelayEdgeCases) {
  Status err(StatusCode::kUnavailable, "transient");

  // Zero delay is accepted and round-trips.
  SetServerRetryDelay(err, std::chrono::nanoseconds::zero());
  EXPECT_EQ(GetServerRetryDelay(err), std::chrono::nanoseconds::zero());

  // Negative delay passed to SetServerRetryDelay is ignored (does not overwrite
  // a valid delay or set a new payload).
  SetServerRetryDelay(err, std::chrono::nanoseconds(-1));
  EXPECT_EQ(GetServerRetryDelay(err), std::chrono::nanoseconds::zero());

  Status neg_err(StatusCode::kUnavailable, "negative");
  SetServerRetryDelay(neg_err, std::chrono::nanoseconds(-500));
  EXPECT_EQ(GetServerRetryDelay(neg_err), std::nullopt);

  // Raw negative payload is rejected.
  google::cloud::internal::SetPayload(neg_err, kServerRetryDelayPayloadUrl,
                                      "-100");
  EXPECT_EQ(GetServerRetryDelay(neg_err), std::nullopt);

  // Empty payload is rejected.
  google::cloud::internal::SetPayload(neg_err, kServerRetryDelayPayloadUrl, "");
  EXPECT_EQ(GetServerRetryDelay(neg_err), std::nullopt);

  // Overflowing payloads (past INT64_MAX / below INT64_MIN) are rejected.
  google::cloud::internal::SetPayload(neg_err, kServerRetryDelayPayloadUrl,
                                      "9223372036854775808");
  EXPECT_EQ(GetServerRetryDelay(neg_err), std::nullopt);
  google::cloud::internal::SetPayload(neg_err, kServerRetryDelayPayloadUrl,
                                      "-9223372036854775809");
  EXPECT_EQ(GetServerRetryDelay(neg_err), std::nullopt);

  // Max int64 nanoseconds round-trips cleanly.
  std::chrono::nanoseconds const max_delay(
      std::numeric_limits<std::int64_t>::max());
  SetServerRetryDelay(neg_err, max_delay);
  EXPECT_EQ(GetServerRetryDelay(neg_err), max_delay);
}

TEST(WriteStatusTest, SessionStateAndDebugSnapshotShareLifecycleEnum) {
  static_assert(std::is_same<session::SessionLifecycleState,
                             telemetry::SessionLifecycleState>::value,
                "SessionLifecycleState must be shared across namespaces");
  EXPECT_EQ(session::SessionLifecycleState::kConnecting,
            telemetry::SessionLifecycleState::kConnecting);
  EXPECT_NE(session::AttemptOutcomeState::kUncommitted,
            session::AttemptOutcomeState::kRejected);
  telemetry::SessionSnapshot const snapshot;
  EXPECT_EQ(snapshot.state, session::SessionLifecycleState::kConnecting);
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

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
#include "google/cloud/status.h"
#include <gtest/gtest.h>
#include <chrono>
#include <optional>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace {

TEST(WriteStatusTest, OkStatusIsNoOp) {
  Status ok;
  MarkPoolRejected(ok);
  MarkSessionTurnover(ok);
  MarkServerResult(ok);
  SetServerRetryDelay(ok, std::chrono::milliseconds(50));
  EXPECT_FALSE(IsPoolRejected(ok));
  EXPECT_FALSE(IsSessionTurnover(ok));
  EXPECT_FALSE(IsServerResult(ok));
  EXPECT_EQ(GetServerRetryDelay(ok), std::nullopt);
}

TEST(WriteStatusTest, MarkersAndRetryDelayRoundTrip) {
  Status err(StatusCode::kUnavailable, "transient");
  EXPECT_FALSE(IsPoolRejected(err));
  EXPECT_FALSE(IsSessionTurnover(err));
  EXPECT_FALSE(IsServerResult(err));
  EXPECT_EQ(GetServerRetryDelay(err), std::nullopt);

  MarkPoolRejected(err);
  EXPECT_TRUE(IsPoolRejected(err));
  EXPECT_EQ(google::cloud::internal::GetPayload(err, kWriteStatusPayloadUrl),
            "0");

  MarkSessionTurnover(err);
  EXPECT_TRUE(IsSessionTurnover(err));

  MarkServerResult(err);
  EXPECT_TRUE(IsServerResult(err));

  auto const delay = std::chrono::nanoseconds(123456789);
  SetServerRetryDelay(err, delay);
  EXPECT_EQ(GetServerRetryDelay(err), delay);

  google::cloud::internal::SetPayload(err, kServerRetryDelayPayloadUrl,
                                      "not-a-number");
  EXPECT_EQ(GetServerRetryDelay(err), std::nullopt);
}

TEST(WriteStatusTest, SessionStateReexportsLifecycleEnum) {
  EXPECT_EQ(session::SessionLifecycleState::kConnecting,
            telemetry::SessionLifecycleState::kConnecting);
  EXPECT_EQ(session::AttemptOutcomeState::kRejected,
            telemetry::AttemptOutcomeState::kRejected);
}

}  // namespace
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

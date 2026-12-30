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

#include "google/cloud/bigtable/internal/sessions/middleware/cancellable_vrpc.h"
#include "google/cloud/bigtable/internal/sessions/session/write_status.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/bigtable/v2/session.pb.h"
#include <gmock/gmock.h>
#include <chrono>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace middleware {
namespace {

using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::StatusIs;
using ::testing::Eq;

TEST(CancellableVRpcTest, ProceedsDownstreamWhenDeadlineIsMax) {
  bool operation_invoked = false;
  bool callback_invoked = false;
  constexpr std::chrono::system_clock::time_point kMaxDeadline =
      (std::chrono::system_clock::time_point::max)();

  CancellableVRpc::Intercept(
      kMaxDeadline,
      [&](CancellableVRpc::GenericCallback const& cb) {
        operation_invoked = true;
        google::bigtable::v2::VirtualRpcResponse response;
        response.set_rpc_id(42);
        cb(response);
      },
      [&](google::cloud::StatusOr<
          google::bigtable::v2::VirtualRpcResponse> const& resp) {
        callback_invoked = true;
        ASSERT_THAT(resp, IsOk());
        EXPECT_THAT(resp->rpc_id(), Eq(42));
      });

  EXPECT_TRUE(operation_invoked);
  EXPECT_TRUE(callback_invoked);
}

TEST(CancellableVRpcTest, ProceedsDownstreamWhenDeadlineInFuture) {
  bool operation_invoked = false;
  bool callback_invoked = false;
  std::chrono::system_clock::time_point const deadline =
      std::chrono::system_clock::now() + std::chrono::minutes(1);

  CancellableVRpc::Intercept(
      deadline,
      [&](CancellableVRpc::GenericCallback const& cb) {
        operation_invoked = true;
        cb(google::cloud::internal::UnavailableError("transient",
                                                     GCP_ERROR_INFO()));
      },
      [&](google::cloud::StatusOr<
          google::bigtable::v2::VirtualRpcResponse> const& resp) {
        callback_invoked = true;
        EXPECT_THAT(resp, StatusIs(StatusCode::kUnavailable, "transient"));
      });

  EXPECT_TRUE(operation_invoked);
  EXPECT_TRUE(callback_invoked);
}

TEST(CancellableVRpcTest, ShortCircuitsWhenDeadlineExpired) {
  std::chrono::system_clock::time_point const expired_deadlines[] = {
      std::chrono::system_clock::now() - std::chrono::seconds(5),
      (std::chrono::system_clock::time_point::min)(),
  };
  for (std::chrono::system_clock::time_point const deadline :
       expired_deadlines) {
    bool operation_invoked = false;
    bool callback_invoked = false;

    CancellableVRpc::Intercept(
        deadline,
        [&](CancellableVRpc::GenericCallback const&) {
          operation_invoked = true;
        },
        [&](google::cloud::StatusOr<
            google::bigtable::v2::VirtualRpcResponse> const& resp) {
          callback_invoked = true;
          EXPECT_THAT(resp, StatusIs(StatusCode::kDeadlineExceeded));
          EXPECT_TRUE(IsWriteUncommitted(resp.status()));
          EXPECT_FALSE(IsWriteCompleted(resp.status()));
        });

    EXPECT_FALSE(operation_invoked);
    EXPECT_TRUE(callback_invoked);
  }
}

TEST(CancellableVRpcTest, ExpiredDeadlineWithNullCallbackDoesNotInvokeOp) {
  bool operation_invoked = false;
  std::chrono::system_clock::time_point const deadline =
      std::chrono::system_clock::now() - std::chrono::seconds(5);

  CancellableVRpc::Intercept(
      deadline,
      [&](CancellableVRpc::GenericCallback const&) {
        operation_invoked = true;
      },
      nullptr);

  EXPECT_FALSE(operation_invoked);
}

TEST(CancellableVRpcTest, NullOperationCompletesCallbackWithInvalidArgument) {
  bool callback_invoked = false;
  constexpr std::chrono::system_clock::time_point kMaxDeadline =
      (std::chrono::system_clock::time_point::max)();

  CancellableVRpc::Intercept(
      kMaxDeadline, nullptr,
      [&](google::cloud::StatusOr<
          google::bigtable::v2::VirtualRpcResponse> const& resp) {
        callback_invoked = true;
        EXPECT_THAT(resp, StatusIs(StatusCode::kInvalidArgument));
        EXPECT_TRUE(IsWriteUncommitted(resp.status()));
      });

  EXPECT_TRUE(callback_invoked);

  // Also safe when both operation and callback are null.
  CancellableVRpc::Intercept(kMaxDeadline, nullptr, nullptr);
}

TEST(CancellableVRpcTest, ExpiredDeadlineTakesPrecedenceOverNullOperation) {
  bool callback_invoked = false;
  std::chrono::system_clock::time_point const deadline =
      std::chrono::system_clock::now() - std::chrono::seconds(5);

  CancellableVRpc::Intercept(
      deadline, nullptr,
      [&](google::cloud::StatusOr<
          google::bigtable::v2::VirtualRpcResponse> const& resp) {
        callback_invoked = true;
        EXPECT_THAT(resp, StatusIs(StatusCode::kDeadlineExceeded));
        EXPECT_TRUE(IsWriteUncommitted(resp.status()));
      });

  EXPECT_TRUE(callback_invoked);
}

}  // namespace
}  // namespace middleware
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

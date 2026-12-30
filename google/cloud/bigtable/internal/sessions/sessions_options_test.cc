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

#include "google/cloud/bigtable/internal/sessions/sessions_options.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/internal/populate_common_options.h"
#include "google/cloud/testing_util/scoped_log.h"
#include "google/bigtable/v2/feature_flags.pb.h"
#include "google/bigtable/v2/session.pb.h"
#include <gmock/gmock.h>
#include <grpcpp/client_context.h>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::testing::Eq;
using ::testing::IsEmpty;

TEST(SessionsOptionsTest, PopulateAndCheckExpectedOptions) {
  testing_util::ScopedLog log;
  bool hook_called = false;
  google::bigtable::v2::FeatureFlags feature_flags;
  feature_flags.set_reverse_scans(true);

  Options opts;
  opts.set<SessionsInitialPoolSizeOption>(8)
      .set<SessionsMaxQueuedCallsOption>(256)
      .set<SessionsKeepaliveMultiplierOption>(3.5)
      .set<SessionsMetadataHookOption>(
          [&hook_called](::grpc::ClientContext&) { hook_called = true; })
      .set<SessionsCompletionQueueOption>(CompletionQueue{})
      .set<SessionsNumShardsOption>(16)
      .set<SessionsMaxSessionsOption>(128)
      .set<SessionsClientSideMetricsEnabledOption>(true)
      .set<SessionsOpenAuthorizedViewPermissionOption>(
          google::bigtable::v2::OpenAuthorizedViewRequest::PERMISSION_READ)
      .set<SessionsOpenMaterializedViewPermissionOption>(
          google::bigtable::v2::OpenMaterializedViewRequest::PERMISSION_READ)
      .set<SessionsFeatureFlagsOption>(feature_flags);

  google::cloud::internal::CheckExpectedOptions<SessionsOptionList>(opts,
                                                                    "test");
  EXPECT_THAT(log.ExtractLines(), IsEmpty());
  EXPECT_THAT(opts.get<SessionsInitialPoolSizeOption>(), Eq(8));
  EXPECT_THAT(opts.get<SessionsMaxQueuedCallsOption>(), Eq(256));
  EXPECT_THAT(opts.get<SessionsKeepaliveMultiplierOption>(), Eq(3.5));
  ASSERT_TRUE(opts.has<SessionsMetadataHookOption>());
  ::grpc::ClientContext ctx;
  opts.get<SessionsMetadataHookOption>()(ctx);
  EXPECT_TRUE(hook_called);
  EXPECT_TRUE(opts.has<SessionsCompletionQueueOption>());
  EXPECT_THAT(opts.get<SessionsNumShardsOption>(), Eq(16));
  EXPECT_THAT(opts.get<SessionsMaxSessionsOption>(), Eq(128));
  EXPECT_TRUE(opts.get<SessionsClientSideMetricsEnabledOption>());
  EXPECT_THAT(
      opts.get<SessionsOpenAuthorizedViewPermissionOption>(),
      Eq(google::bigtable::v2::OpenAuthorizedViewRequest::PERMISSION_READ));
  EXPECT_THAT(
      opts.get<SessionsOpenMaterializedViewPermissionOption>(),
      Eq(google::bigtable::v2::OpenMaterializedViewRequest::PERMISSION_READ));
  EXPECT_TRUE(opts.get<SessionsFeatureFlagsOption>().reverse_scans());
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

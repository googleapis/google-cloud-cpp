// Copyright 2023 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "google/cloud/storage/internal/async/default_options.h"

// TODO(v-pratap): Remove this when EnableMD5ValidationOption and
// EnableCrc32cValidationOption are removed.
#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/storage/async/idempotency_policy.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/internal/async/options.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/common_options.h"
#include <gmock/gmock.h>
#include <chrono>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::Not;
using ::testing::NotNull;

TEST(DefaultOptionsAsync, BufferedWaterMarks) {
  auto const options = DefaultOptionsAsync({});
  auto const lwm = options.get<storage::BufferedUploadLwmOption>();
  auto const hwm = options.get<storage::BufferedUploadHwmOption>();
  EXPECT_GE(lwm, 256 * 1024);
  EXPECT_LT(lwm, hwm);
}

TEST(DefaultOptionsAsync, Endpoint) {
  auto const options = DefaultOptionsAsync({});
  // We use EndpointOption as a canary to test that most options are set.
  EXPECT_TRUE(options.has<EndpointOption>());
  EXPECT_THAT(options.get<EndpointOption>(), Not(IsEmpty()));
}

TEST(DefaultOptionsAsync, ResumePolicy) {
  auto const options = DefaultOptionsAsync({});
  // Verify the ResumePolicyOption is set and it creates valid policies.
  EXPECT_TRUE(options.has<storage::ResumePolicyOption>());
  auto factory = options.get<storage::ResumePolicyOption>();
  EXPECT_TRUE(static_cast<bool>(factory));
  auto policy = factory();
  EXPECT_THAT(policy, NotNull());
}

TEST(DefaultOptionsAsync, IdempotencyPolicy) {
  auto const options = DefaultOptionsAsync({});
  // Verify the AsyncIdempotencyPolicyOption is set and it creates valid
  // policies.
  EXPECT_TRUE(options.has<storage::AsyncIdempotencyPolicyOption>());
  auto factory = options.get<storage::AsyncIdempotencyPolicyOption>();
  EXPECT_TRUE(static_cast<bool>(factory));
  auto policy = factory();
  EXPECT_THAT(policy, NotNull());
}

TEST(DefaultOptionsAsync, Hashes) {
  auto const options = DefaultOptionsAsync({});
  EXPECT_TRUE(options.get<storage::EnableCrc32cValidationOption>());
  EXPECT_FALSE(options.get<storage::EnableMD5ValidationOption>());
  EXPECT_FALSE(options.has<storage::UseCrc32cValueOption>());
  EXPECT_FALSE(options.has<storage::UseMD5ValueOption>());
}

TEST(DefaultOptionsAsync, Adjust) {
  auto const options =
      DefaultOptionsAsync(Options{}
                              .set<storage::BufferedUploadLwmOption>(16 * 1024)
                              .set<storage::BufferedUploadHwmOption>(8 * 1024));
  auto const lwm = options.get<storage::BufferedUploadLwmOption>();
  auto const hwm = options.get<storage::BufferedUploadHwmOption>();
  EXPECT_GE(lwm, 256 * 1024);
  EXPECT_LT(lwm, hwm);
}

TEST(DefaultOptionsAsync, MaximumRangeSizeOption) {
  // TODO(15340): This change is causing performance regression. We need to
  // revisit it after benchmarking our code.
  GTEST_SKIP();
  auto const options = DefaultOptionsAsync({});
  auto const max_range_size_option =
      options.get<storage::MaximumRangeSizeOption>();
  EXPECT_EQ(max_range_size_option, 128 * 1024 * 1024L);
}

TEST(DefaultOptionsAsync, EnableMultiStreamOptimizationOption) {
  auto const options = DefaultOptionsAsync({});
  EXPECT_TRUE(options.get<storage::EnableMultiStreamOptimizationOption>());

  auto const updated_options = DefaultOptionsAsync(
      Options{}.set<storage::EnableMultiStreamOptimizationOption>(false));
  EXPECT_FALSE(
      updated_options.get<storage::EnableMultiStreamOptimizationOption>());
}

TEST(DefaultOptionsAsync, OTelSpanEnrichmentOption) {
  auto const options = DefaultOptionsAsync({});
  EXPECT_TRUE(options.get<
              google::cloud::storage_experimental::OTelSpanEnrichmentOption>());

  auto const updated_options = DefaultOptionsAsync(
      Options{}
          .set<google::cloud::storage_experimental::OTelSpanEnrichmentOption>(
              false));
  EXPECT_FALSE(
      updated_options.get<
          google::cloud::storage_experimental::OTelSpanEnrichmentOption>());
}

/// @test Verifies `DefaultOptionsAsync()` inherits `MaxReadHedgesOption`
/// defaulting to 1 and preserves explicit caller overrides.
TEST(DefaultOptionsAsync, ReadHedgingDefaults) {
  Options const defaults = DefaultOptionsAsync({});
  EXPECT_FALSE(defaults.get<storage_experimental::EnableReadHedgingOption>());
  EXPECT_THAT(defaults.get<storage_experimental::MaxReadHedgesOption>(), Eq(1));
  EXPECT_THAT(defaults.get<storage_experimental::ReadHedgeDelayOption>(),
              Eq(std::chrono::milliseconds(500)));

  Options const overridden = DefaultOptionsAsync(
      Options{}.set<storage_experimental::MaxReadHedgesOption>(3));
  EXPECT_THAT(overridden.get<storage_experimental::MaxReadHedgesOption>(),
              Eq(3));
}

TEST(DefaultOptionsAsync, BoundedMultiStreamDefaultsAndOverrides) {
  Options const defaults = DefaultOptionsAsync({});
  EXPECT_EQ(defaults.get<storage_experimental::MaxStreamsPerDescriptorOption>(),
            4);
  EXPECT_EQ(defaults.get<storage_experimental::BidiStreamBudgetOption>(), 64);
  EXPECT_EQ(
      defaults.get<storage_experimental::IdleSecondaryStreamTimeoutOption>(),
      std::chrono::seconds(15));
  EXPECT_EQ(defaults.get<MultiStreamScaleOutRangeThresholdOption>(), 4);
  EXPECT_EQ(defaults.get<MultiStreamScaleOutBytesThresholdOption>(),
            16 * 1024 * 1024L);

  Options const custom = DefaultOptionsAsync(
      Options{}
          .set<storage_experimental::MaxStreamsPerDescriptorOption>(8)
          .set<storage_experimental::BidiStreamBudgetOption>(128)
          .set<storage_experimental::IdleSecondaryStreamTimeoutOption>(
              std::chrono::seconds(30))
          .set<MultiStreamScaleOutRangeThresholdOption>(2)
          .set<MultiStreamScaleOutBytesThresholdOption>(8 * 1024 * 1024L));
  EXPECT_EQ(custom.get<storage_experimental::MaxStreamsPerDescriptorOption>(),
            8);
  EXPECT_EQ(custom.get<storage_experimental::BidiStreamBudgetOption>(), 128);
  EXPECT_EQ(
      custom.get<storage_experimental::IdleSecondaryStreamTimeoutOption>(),
      std::chrono::seconds(30));
  EXPECT_EQ(custom.get<MultiStreamScaleOutRangeThresholdOption>(), 2);
  EXPECT_EQ(custom.get<MultiStreamScaleOutBytesThresholdOption>(),
            8 * 1024 * 1024L);
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google
#include "google/cloud/internal/diagnostics_pop.inc"

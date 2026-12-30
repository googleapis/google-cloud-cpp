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

#include "google/cloud/bigtable/options.h"
#include "google/cloud/grpc_options.h"
#include "google/cloud/internal/populate_common_options.h"
#include "google/cloud/options.h"
#include "google/cloud/testing_util/fake_clock.h"
#include "google/cloud/testing_util/scoped_log.h"
#include <gmock/gmock.h>
#include <chrono>
#include <memory>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::bigtable::DeadlineOption;
using ::google::cloud::internal::GrpcSetupOption;
using ::google::cloud::testing_util::FakeSystemClock;
using ::testing::Eq;
using ::testing::IsEmpty;

TEST(MergeOptions, ConnectionDeadlineOption) {
  FakeSystemClock clock;
  clock.SetTime(std::chrono::system_clock::now());
  auto now_fn = [&] { return clock.Now(); };

  auto connection_opts = Options{}.set<DeadlineOption>(std::chrono::seconds(1));
  Options client_opts;

  // Merge in a deadline. This should populate the GrpcSetupOption with a call
  // to ClientContext::set_deadline
  auto merged_client_opts =
      MergeOptions(std::move(client_opts), std::move(connection_opts), now_fn);

  ASSERT_TRUE(merged_client_opts.has<GrpcSetupOption>());
  grpc::ClientContext context;
  merged_client_opts.get<GrpcSetupOption>()(context);
  EXPECT_THAT(context.deadline() - clock.Now(), Eq(std::chrono::seconds(1)));
}

TEST(MergeOptions, ClientOverridesDeadlineOption) {
  FakeSystemClock clock;
  clock.SetTime(std::chrono::system_clock::now());
  auto now_fn = [&] { return clock.Now(); };

  auto connection_opts = Options{}.set<DeadlineOption>(std::chrono::seconds(1));
  auto client_opts = Options{}.set<DeadlineOption>(std::chrono::seconds(2));

  // Merge in a deadline. This should populate the GrpcSetupOption with a call
  // to ClientContext::set_deadline
  auto merged_client_opts =
      MergeOptions(std::move(client_opts), std::move(connection_opts), now_fn);

  ASSERT_TRUE(merged_client_opts.has<GrpcSetupOption>());
  grpc::ClientContext context;
  merged_client_opts.get<GrpcSetupOption>()(context);
  EXPECT_THAT(context.deadline() - clock.Now(), Eq(std::chrono::seconds(2)));
}

TEST(MergeOptions, CallOverridesAllOtherDeadlineOption) {
  FakeSystemClock clock;
  clock.SetTime(std::chrono::system_clock::now());
  auto now_fn = [&] { return clock.Now(); };

  auto connection_opts = Options{}.set<DeadlineOption>(std::chrono::seconds(1));
  auto client_opts = Options{}.set<DeadlineOption>(std::chrono::seconds(2));

  // Merge in a deadline. This should populate the GrpcSetupOption with a call
  // to ClientContext::set_deadline
  auto merged_client_opts =
      MergeOptions(std::move(client_opts), std::move(connection_opts), now_fn);

  auto call_opts = Options{}.set<DeadlineOption>(std::chrono::seconds(5));

  auto merged_call_opts =
      MergeOptions(std::move(call_opts), std::move(merged_client_opts), now_fn);

  ASSERT_TRUE(merged_call_opts.has<GrpcSetupOption>());
  grpc::ClientContext context;
  merged_call_opts.get<GrpcSetupOption>()(context);
  EXPECT_THAT(context.deadline() - clock.Now(), Eq(std::chrono::seconds(5)));
}

TEST(MergeOptions, OnlyDeadlineOptionSupersedesGrpcSetupOptionDeadline) {
  FakeSystemClock clock;
  clock.SetTime(std::chrono::system_clock::now());
  auto now_fn = [&] { return clock.Now(); };

  auto setup_fn = [&](grpc::ClientContext& context) {
    EXPECT_THAT(context.compression_algorithm(), Eq(GRPC_COMPRESS_NONE));
    // compression_algorithm is set to verify the non-deadline aspects of the
    // GrpcSetupOption are preserved.
    context.set_compression_algorithm(GRPC_COMPRESS_GZIP);
    context.set_deadline(now_fn() + std::chrono::seconds(10));
  };

  auto connection_opts = Options{}.set<GrpcSetupOption>(setup_fn);
  Options client_opts;

  auto merged_client_opts =
      MergeOptions(std::move(client_opts), std::move(connection_opts), now_fn);
  {
    ASSERT_TRUE(merged_client_opts.has<GrpcSetupOption>());
    grpc::ClientContext context;
    merged_client_opts.get<GrpcSetupOption>()(context);
    EXPECT_THAT(context.compression_algorithm(), Eq(GRPC_COMPRESS_GZIP));
    EXPECT_THAT(context.deadline() - clock.Now(), Eq(std::chrono::seconds(10)));
  }

  connection_opts =
      Options{}.set<GrpcSetupOption>(setup_fn).set<DeadlineOption>(
          std::chrono::seconds(1));
  client_opts = Options{};

  // Merge in a deadline. This should populate the GrpcSetupOption with a call
  // to ClientContext::set_deadline after calling the GrpcSetupOption function.
  merged_client_opts =
      MergeOptions(std::move(client_opts), std::move(connection_opts), now_fn);

  ASSERT_TRUE(merged_client_opts.has<GrpcSetupOption>());
  grpc::ClientContext context;
  merged_client_opts.get<GrpcSetupOption>()(context);
  EXPECT_THAT(context.compression_algorithm(), Eq(GRPC_COMPRESS_GZIP));
  EXPECT_THAT(context.deadline() - clock.Now(), Eq(std::chrono::seconds(1)));
}

TEST(MergeOptions, ClientDeadlineOptionCallGrpcSetupOption) {
  FakeSystemClock clock;
  clock.SetTime(std::chrono::system_clock::now());
  auto now_fn = [&] { return clock.Now(); };

  auto setup_fn = [&](grpc::ClientContext& context) {
    EXPECT_THAT(context.compression_algorithm(), Eq(GRPC_COMPRESS_NONE));
    // compression_algorithm is set to verify the non-deadline aspects of the
    // GrpcSetupOption are preserved.
    context.set_compression_algorithm(GRPC_COMPRESS_GZIP);
    context.set_deadline(now_fn() + std::chrono::seconds(10));
  };

  auto call_setup_fn = [&](grpc::ClientContext& context) {
    EXPECT_THAT(context.compression_algorithm(), Eq(GRPC_COMPRESS_NONE));
    context.set_compression_algorithm(GRPC_COMPRESS_DEFLATE);
  };

  auto connection_opts = Options{}.set<GrpcSetupOption>(setup_fn);
  auto client_opts = Options{}.set<DeadlineOption>(std::chrono::seconds(5));
  auto call_opts = Options{}.set<GrpcSetupOption>(call_setup_fn);

  auto merged_client_opts =
      MergeOptions(std::move(client_opts), std::move(connection_opts), now_fn);
  auto merged_call_opts =
      MergeOptions(std::move(call_opts), std::move(merged_client_opts), now_fn);

  ASSERT_TRUE(merged_call_opts.has<GrpcSetupOption>());
  grpc::ClientContext context;
  merged_call_opts.get<GrpcSetupOption>()(context);
  EXPECT_THAT(context.compression_algorithm(), Eq(GRPC_COMPRESS_DEFLATE));
  EXPECT_THAT(context.deadline() - clock.Now(), Eq(std::chrono::seconds(5)));
}

TEST(OptionsTest, EnableSessionsOptionInDataPolicyOptionList) {
  testing_util::ScopedLog log;
  auto opts = Options{}.set<bigtable::experimental::EnableSessionsOption>(true);
  google::cloud::internal::CheckExpectedOptions<bigtable::DataPolicyOptionList>(
      opts, "test");
  EXPECT_THAT(log.ExtractLines(), IsEmpty());
  EXPECT_TRUE(opts.get<bigtable::experimental::EnableSessionsOption>());
}

TEST(MergeOptions, NonPositiveDeadlineClampsToEpoch) {
  auto const modern_now =
      std::chrono::system_clock::time_point{std::chrono::seconds(1700000000)};
  auto const epoch = std::chrono::system_clock::time_point{};

  struct TestCase {
    std::chrono::system_clock::time_point now;
    std::chrono::milliseconds deadline;
  };
  TestCase const cases[] = {
      {modern_now, std::chrono::milliseconds::zero()},
      {modern_now, std::chrono::milliseconds(-1)},
      {modern_now, std::chrono::milliseconds::min()},
      {epoch, std::chrono::milliseconds::zero()},
      {epoch, std::chrono::milliseconds(-500)},
      {epoch, std::chrono::seconds(-1)},
      {epoch - std::chrono::seconds(10), std::chrono::seconds(-1)},
  };

  for (auto const& tc : cases) {
    SCOPED_TRACE(testing::Message()
                 << "now=" << tc.now.time_since_epoch().count()
                 << ", deadline=" << tc.deadline.count());
    auto now_fn = [now = tc.now] { return now; };
    auto merged = MergeOptions(Options{}.set<DeadlineOption>(tc.deadline),
                               Options{}, now_fn);
    ASSERT_TRUE(merged.has<GrpcSetupOption>());
    grpc::ClientContext context;
    merged.get<GrpcSetupOption>()(context);
    EXPECT_THAT(context.deadline(), Eq(epoch));
    EXPECT_THAT(context.raw_deadline().tv_sec, Eq(0));
    EXPECT_THAT(context.raw_deadline().tv_nsec, Eq(0));
  }
}

TEST(MergeOptions, ClampsDeadlineNearAndAboveMax) {
  using ms = std::chrono::milliseconds;
  using us = std::chrono::microseconds;
  auto const modern_now =
      std::chrono::system_clock::time_point{std::chrono::seconds(1700000000)};
  auto const max_tp = std::chrono::system_clock::time_point::max();

  struct TestCase {
    std::chrono::system_clock::time_point now;
    std::chrono::milliseconds deadline;
    std::chrono::system_clock::time_point expected;
  };
  TestCase const cases[] = {
      {modern_now, ms::max(), max_tp},
      {max_tp - ms(10), ms(10), max_tp},
      {max_tp - ms(10), ms(11), max_tp},
      {max_tp - us(500), ms(1), max_tp},
      {max_tp - us(1500), ms(1), max_tp - us(500)},
      {max_tp, ms(1), max_tp},
  };

  for (auto const& tc : cases) {
    SCOPED_TRACE(testing::Message()
                 << "now=" << tc.now.time_since_epoch().count()
                 << ", deadline=" << tc.deadline.count());
    auto now_fn = [now = tc.now] { return now; };
    auto merged = MergeOptions(Options{}.set<DeadlineOption>(tc.deadline),
                               Options{}, now_fn);
    ASSERT_TRUE(merged.has<GrpcSetupOption>());
    grpc::ClientContext context;
    merged.get<GrpcSetupOption>()(context);
    EXPECT_THAT(context.deadline(), Eq(tc.expected));
  }
}

TEST(MergeOptions, PreEpochClockWithPositiveDeadline) {
  using ms = std::chrono::milliseconds;
  using sec = std::chrono::seconds;
  auto const epoch = std::chrono::system_clock::time_point{};
  auto const min_tp = std::chrono::system_clock::time_point::min();
  auto const max_tp = std::chrono::system_clock::time_point::max();
  auto const max_from_epoch =
      std::chrono::duration_cast<std::chrono::milliseconds>(max_tp - epoch);

  struct TestCase {
    std::chrono::system_clock::time_point now;
    std::chrono::milliseconds deadline;
    std::chrono::system_clock::time_point expected;
  };
  TestCase const cases[] = {
      {epoch - sec(10), sec(3), epoch},
      {epoch - ms(500), ms(200), epoch},
      {epoch - sec(10), sec(15), epoch + sec(5)},
      {epoch - sec(10), ms::max(), max_tp},
      {min_tp, sec(10), epoch},
      {min_tp, max_from_epoch + sec(10), (min_tp + max_from_epoch) + sec(10)},
      {min_tp, ms::max(), max_tp},
  };

  for (auto const& tc : cases) {
    SCOPED_TRACE(testing::Message()
                 << "now=" << tc.now.time_since_epoch().count()
                 << ", deadline=" << tc.deadline.count());
    auto now_fn = [now = tc.now] { return now; };
    auto merged = MergeOptions(Options{}.set<DeadlineOption>(tc.deadline),
                               Options{}, now_fn);
    ASSERT_TRUE(merged.has<GrpcSetupOption>());
    grpc::ClientContext context;
    merged.get<GrpcSetupOption>()(context);
    EXPECT_THAT(context.deadline(), Eq(tc.expected));
  }
}

TEST(MergeOptions, ClampingPreservesExistingGrpcSetupOptionAndChaining) {
  auto const modern_now =
      std::chrono::system_clock::time_point{std::chrono::seconds(1700000000)};
  auto const epoch = std::chrono::system_clock::time_point{};
  auto const max_tp = std::chrono::system_clock::time_point::max();
  auto now_fn = [modern_now] { return modern_now; };

  auto setup_fn = [&](grpc::ClientContext& context) {
    context.set_compression_algorithm(GRPC_COMPRESS_GZIP);
    context.set_deadline(modern_now + std::chrono::seconds(10));
  };

  struct TestCase {
    std::chrono::milliseconds deadline;
    std::chrono::system_clock::time_point expected;
  };
  TestCase const cases[] = {
      {std::chrono::milliseconds::min(), epoch},
      {std::chrono::seconds(-1), epoch},
      {std::chrono::milliseconds::max(), max_tp},
  };

  for (auto const& tc : cases) {
    SCOPED_TRACE(testing::Message() << "deadline=" << tc.deadline.count());
    auto merged =
        MergeOptions(Options{}.set<DeadlineOption>(tc.deadline),
                     Options{}.set<GrpcSetupOption>(setup_fn), now_fn);
    ASSERT_TRUE(merged.has<GrpcSetupOption>());
    grpc::ClientContext context;
    merged.get<GrpcSetupOption>()(context);
    EXPECT_THAT(context.compression_algorithm(), Eq(GRPC_COMPRESS_GZIP));
    EXPECT_THAT(context.deadline(), Eq(tc.expected));
  }

  // Chained MergeOptions: outer valid deadline overrides inner extreme
  // deadline without evaluating overflowing arithmetic in the inner callback.
  auto inner = MergeOptions(
      Options{}.set<DeadlineOption>(std::chrono::milliseconds::max()),
      Options{}.set<GrpcSetupOption>(setup_fn), now_fn);
  auto outer =
      MergeOptions(Options{}.set<DeadlineOption>(std::chrono::seconds(5)),
                   std::move(inner), now_fn);
  ASSERT_TRUE(outer.has<GrpcSetupOption>());
  grpc::ClientContext context;
  outer.get<GrpcSetupOption>()(context);
  EXPECT_THAT(context.compression_algorithm(), Eq(GRPC_COMPRESS_GZIP));
  EXPECT_THAT(context.deadline(), Eq(modern_now + std::chrono::seconds(5)));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

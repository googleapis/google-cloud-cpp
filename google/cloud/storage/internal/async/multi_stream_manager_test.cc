// Copyright 2025 Google LLC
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

#include "google/cloud/storage/internal/async/multi_stream_manager.h"
#include <gmock/gmock.h>
#include <memory>
#include <unordered_map>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

struct FakeRange {
  bool done = false;
  bool IsDone() const { return done; }
};

struct FakeStream : public StreamBase {
  void Cancel() override { ++cancelled; }
  int cancelled = 0;
  bool write_pending = false;
};

using Manager = MultiStreamManager<FakeStream, FakeRange>;

struct MultiStreamManagerTest : public ::testing::Test {
  static Manager MakeManager() {
    return Manager([] { return std::make_shared<FakeStream>(); });
  }
};

}  // namespace

TEST(MultiStreamManagerTest, ConstructsWithFactoryAndHasOneStream) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  EXPECT_FALSE(mgr.Empty());
  EXPECT_EQ(mgr.Size(), 1U);
  auto it = mgr.GetFirstStream();
  ASSERT_TRUE(it->stream);
}

TEST(MultiStreamManagerTest, ConstructsWithInitialStream) {
  auto initial = std::make_shared<FakeStream>();
  Manager mgr([] { return nullptr; }, initial);
  EXPECT_EQ(mgr.Size(), 1U);
  auto it = mgr.GetFirstStream();
  EXPECT_EQ(it->stream, initial);
}

TEST(MultiStreamManagerTest, AddStreamAppendsAndGetFirstReturnsNew) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto s = std::make_shared<FakeStream>();
  auto it = mgr.AddStream(s);
  EXPECT_EQ(mgr.Size(), 2U);
  EXPECT_EQ(it->stream.get(), s.get());
  auto it_first = mgr.GetFirstStream();
  EXPECT_EQ(it_first->stream.get(), s.get());
}

TEST(MultiStreamManagerTest, GetLeastBusyPrefersFewestActiveRanges) {
  auto mgr = MultiStreamManagerTest::MakeManager();

  // The manager starts with an initial stream (size 0).
  // We must make it "busy" so it doesn't win the comparison against our test
  // streams.
  auto it_init = mgr.GetFirstStream();
  it_init->active_ranges.emplace(999, std::make_shared<FakeRange>());
  it_init->active_ranges.emplace(998, std::make_shared<FakeRange>());

  auto s1 = std::make_shared<FakeStream>();
  auto s2 = std::make_shared<FakeStream>();
  auto it1 = mgr.AddStream(s1);
  auto it2 = mgr.AddStream(s2);

  // s1 has 2 ranges.
  it1->active_ranges.emplace(1, std::make_shared<FakeRange>());
  it1->active_ranges.emplace(2, std::make_shared<FakeRange>());

  // s2 has 1 range.
  it2->active_ranges.emplace(3, std::make_shared<FakeRange>());

  auto it_least = mgr.GetLeastBusyStream();

  // Expect it2 (1 range) over it1 (2 ranges) and it_init (2 ranges).
  EXPECT_EQ(it_least, it2);
  EXPECT_EQ(it_least->active_ranges.size(), 1U);
}

/// @test Verifies that GetLeastBusyStream with a predicate filters candidates
/// based on the provided predicate, correctly returning End() if no stream
/// matches or the least busy stream among those that satisfy the predicate.
TEST(MultiStreamManagerTest, GetLeastBusyStreamWithPredicate) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  mgr.GetFirstStream()->stream->write_pending = true;

  auto s1 = std::make_shared<FakeStream>();
  auto s2 = std::make_shared<FakeStream>();
  mgr.AddStream(s1);
  auto it2 = mgr.AddStream(s2);

  // s1 has 0 ranges, but write_pending = true.
  s1->write_pending = true;
  // s2 has 1 range, write_pending = false.
  s2->write_pending = false;
  it2->active_ranges.emplace(1, std::make_shared<FakeRange>());

  // Predicate filtering out write_pending streams selects s2 even though it has
  // more ranges than s1.
  auto it_pred = mgr.GetLeastBusyStream([](Manager::Stream const& s) {
    return s.stream != nullptr && !s.stream->write_pending;
  });
  EXPECT_THAT(it_pred, ::testing::Eq(it2));

  // If predicate matches no stream, returns End().
  auto it_none =
      mgr.GetLeastBusyStream([](Manager::Stream const&) { return false; });
  EXPECT_THAT(it_none, ::testing::Eq(mgr.End()));
}

TEST(MultiStreamManagerTest, CleanupDoneRangesRemovesFinished) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto it = mgr.GetFirstStream();
  auto r1 = std::make_shared<FakeRange>();
  r1->done = false;
  auto r2 = std::make_shared<FakeRange>();
  r2->done = true;
  auto r3 = std::make_shared<FakeRange>();
  r3->done = true;
  it->active_ranges.emplace(1, r1);
  it->active_ranges.emplace(2, r2);
  it->active_ranges.emplace(3, r3);
  mgr.CleanupDoneRanges(it);
  EXPECT_EQ(it->active_ranges.size(), 1U);
  EXPECT_TRUE(it->active_ranges.count(1));
}

TEST(MultiStreamManagerTest, RemoveStreamAndExtractRangesReturnsActiveRanges) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto it = mgr.GetFirstStream();
  auto r1 = std::make_shared<FakeRange>();
  auto r2 = std::make_shared<FakeRange>();
  it->active_ranges.emplace(11, r1);
  it->active_ranges.emplace(22, r2);

  std::unordered_map<std::int64_t, std::shared_ptr<FakeRange>> extracted =
      mgr.RemoveStreamAndExtractRanges(it);
  EXPECT_TRUE(mgr.Empty());
  EXPECT_EQ(mgr.Size(), 0U);
  EXPECT_THAT(extracted, UnorderedElementsAre(Pair(11, r1), Pair(22, r2)));
}

/// @test Verify `GetStreams()` returns every managed stream and leaves them in
/// place.
TEST(MultiStreamManagerTest, GetStreamsReturnsAllStreamsAndKeepsThem) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  std::shared_ptr<FakeStream> const initial = mgr.GetFirstStream()->stream;
  auto s1 = std::make_shared<FakeStream>();
  auto s2 = std::make_shared<FakeStream>();
  mgr.AddStream(s1);
  mgr.AddStream(s2);

  std::vector<std::shared_ptr<FakeStream>> const streams = mgr.GetStreams();

  EXPECT_THAT(streams, UnorderedElementsAre(initial, s1, s2));
  EXPECT_EQ(mgr.Size(), 3U);
  EXPECT_THAT(mgr.GetStreams(), UnorderedElementsAre(initial, s1, s2));
}

/// @test Verify `GetStreams()` skips null stream entries.
TEST(MultiStreamManagerTest, GetStreamsSkipsNullStreams) {
  auto initial = std::make_shared<FakeStream>();
  Manager mgr([] { return nullptr; }, initial);
  mgr.AddStream(nullptr);

  std::vector<std::shared_ptr<FakeStream>> const streams = mgr.GetStreams();

  EXPECT_THAT(streams, UnorderedElementsAre(initial));
  EXPECT_EQ(mgr.Size(), 2U);
}

/// @test Verify `GetStreams()` returns an empty vector when no streams remain.
TEST(MultiStreamManagerTest, GetStreamsReturnsEmptyWhenNoStreamsRemain) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  mgr.RemoveStreamAndExtractRanges(mgr.GetFirstStream());
  ASSERT_TRUE(mgr.Empty());

  EXPECT_THAT(mgr.GetStreams(), ::testing::IsEmpty());
}

/// @test Verify `TakeActiveRanges()` returns the active ranges from all
/// streams.
TEST(MultiStreamManagerTest, TakeActiveRangesReturnsRangesOfAllStreams) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  auto r1 = std::make_shared<FakeRange>();
  auto r2 = std::make_shared<FakeRange>();
  auto r3 = std::make_shared<FakeRange>();
  mgr.GetFirstStream()->active_ranges.emplace(11, r1);
  auto second = mgr.AddStream(std::make_shared<FakeStream>());
  second->active_ranges.emplace(22, r2);
  second->active_ranges.emplace(33, r3);

  std::vector<std::shared_ptr<FakeRange>> const ranges = mgr.TakeActiveRanges();

  EXPECT_THAT(ranges, ::testing::UnorderedElementsAre(r1, r2, r3));
}

/// @test Verify `TakeActiveRanges()` detaches the active ranges and leaves all
/// streams in place.
TEST(MultiStreamManagerTest, TakeActiveRangesDetachesRangesAndKeepsStreams) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  auto r1 = std::make_shared<FakeRange>();
  auto r2 = std::make_shared<FakeRange>();
  auto first = mgr.GetFirstStream();
  first->active_ranges.emplace(11, r1);
  auto second = mgr.AddStream(std::make_shared<FakeStream>());
  second->active_ranges.emplace(22, r2);

  (void)mgr.TakeActiveRanges();

  EXPECT_EQ(mgr.Size(), 2U);
  EXPECT_THAT(first->active_ranges, ::testing::IsEmpty());
  EXPECT_THAT(second->active_ranges, ::testing::IsEmpty());
  EXPECT_THAT(mgr.TakeActiveRanges(), ::testing::IsEmpty());
}

/// @test Verify `TakeActiveRanges()` returns an empty vector when no stream
/// has active ranges.
TEST(MultiStreamManagerTest, TakeActiveRangesReturnsEmptyWithoutRanges) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  mgr.AddStream(std::make_shared<FakeStream>());

  EXPECT_THAT(mgr.TakeActiveRanges(), ::testing::IsEmpty());
}

/// @test Verify `TakeActiveRanges()` returns an empty vector when no streams
/// remain.
TEST(MultiStreamManagerTest, TakeActiveRangesReturnsEmptyWhenNoStreamsRemain) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  mgr.RemoveStreamAndExtractRanges(mgr.GetFirstStream());
  ASSERT_TRUE(mgr.Empty());

  EXPECT_THAT(mgr.TakeActiveRanges(), ::testing::IsEmpty());
}

TEST(MultiStreamManagerTest, ReuseIdleStreamToFrontMovesElement) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  // Capture the factory-created stream pointer (initial element)
  auto* factory_ptr = mgr.GetFirstStream()->stream.get();
  auto s1 = std::make_shared<FakeStream>();
  mgr.AddStream(s1);
  bool moved = mgr.ReuseIdleStreamToFront([](Manager::Stream const& s) {
    auto* fs = s.stream.get();
    return fs != nullptr && s.active_ranges.empty() && !fs->write_pending;
  });
  EXPECT_TRUE(moved);
  auto it_first = mgr.GetFirstStream();
  // After move, the s1 stream should be first
  EXPECT_EQ(it_first->stream.get(), s1.get());
  EXPECT_NE(it_first->stream.get(), factory_ptr);
}

TEST(MultiStreamManagerTest,
     ReuseIdleStreamAlreadyAtFrontReturnsTrueWithoutMove) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  // The manager starts with one stream. It is the first stream, and it is idle.
  auto initial_first = mgr.GetFirstStream();
  bool reused = mgr.ReuseIdleStreamToFront(
      [](Manager::Stream const& s) { return s.active_ranges.empty(); });
  EXPECT_TRUE(reused);
  // Pointer should remain the same (it was already at the front)
  EXPECT_EQ(mgr.GetFirstStream(), initial_first);
}

TEST(MultiStreamManagerTest, ReuseIdleStreamDoesNotMoveWhenWritePending) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto* factory_ptr = mgr.GetFirstStream()->stream.get();
  // Mark factory stream as not reusable
  mgr.GetFirstStream()->stream->write_pending = true;
  auto s1 = std::make_shared<FakeStream>();
  s1->write_pending = true;  // also mark appended stream as not reusable
  mgr.AddStream(s1);
  bool moved = mgr.ReuseIdleStreamToFront([](Manager::Stream const& s) {
    auto* fs = s.stream.get();
    return fs != nullptr && s.active_ranges.empty() && !fs->write_pending;
  });
  EXPECT_FALSE(moved);
  auto it_first = mgr.GetFirstStream();
  EXPECT_EQ(it_first->stream.get(), s1.get());
  EXPECT_NE(it_first->stream.get(), factory_ptr);
}

TEST(MultiStreamManagerTest, MoveActiveRangesTransfersAllEntries) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto s1 = std::make_shared<FakeStream>();
  auto s2 = std::make_shared<FakeStream>();
  auto it1 = mgr.AddStream(s1);
  auto it2 = mgr.AddStream(s2);
  it1->active_ranges.emplace(101, std::make_shared<FakeRange>());
  it1->active_ranges.emplace(202, std::make_shared<FakeRange>());
  ASSERT_EQ(it1->active_ranges.size(), 2U);
  ASSERT_TRUE(it2->active_ranges.empty());
  mgr.MoveActiveRanges(it1, it2);
  EXPECT_TRUE(it1->active_ranges.empty());
  EXPECT_EQ(it2->active_ranges.size(), 2U);
  EXPECT_TRUE(it2->active_ranges.count(101));
  EXPECT_TRUE(it2->active_ranges.count(202));
}

TEST(MultiStreamManagerTest, GetFirstStreamReflectsFrontReuse) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto s1 = std::make_shared<FakeStream>();
  mgr.AddStream(s1);
  EXPECT_EQ(mgr.GetFirstStream()->stream.get(), s1.get());
  bool moved = mgr.ReuseIdleStreamToFront([](Manager::Stream const& s) {
    return s.stream != nullptr && s.active_ranges.empty();
  });
  EXPECT_TRUE(moved);
  auto it_first = mgr.GetFirstStream();
  EXPECT_EQ(it_first->stream.get(), s1.get());
}

TEST(MultiStreamManagerTest, EmptyAndSizeTransitions) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  EXPECT_FALSE(mgr.Empty());
  EXPECT_EQ(mgr.Size(), 1U);
  auto it = mgr.GetFirstStream();
  mgr.RemoveStreamAndExtractRanges(it);
  EXPECT_TRUE(mgr.Empty());
  EXPECT_EQ(mgr.Size(), 0U);
  auto s = std::make_shared<FakeStream>();
  mgr.AddStream(s);
  EXPECT_FALSE(mgr.Empty());
  EXPECT_EQ(mgr.Size(), 1U);
}

TEST(MultiStreamManagerTest, FindTracksStreamMembership) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto it1 = mgr.GetFirstStream();
  auto s1 = it1->stream;
  EXPECT_NE(mgr.Find(s1), mgr.End());

  auto s2 = std::make_shared<FakeStream>();
  mgr.AddStream(s2);
  EXPECT_NE(mgr.Find(s1), mgr.End());
  EXPECT_NE(mgr.Find(s2), mgr.End());

  mgr.RemoveStreamAndExtractRanges(it1);
  EXPECT_EQ(mgr.Find(s1), mgr.End());
  EXPECT_NE(mgr.Find(s2), mgr.End());
}

TEST(MultiStreamManagerTest, FindByRangeIdTracksActiveRangesAcrossStreams) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto it1 = mgr.GetFirstStream();
  it1->active_ranges.emplace(1, std::make_shared<FakeRange>());
  it1->active_ranges.emplace(2, std::make_shared<FakeRange>());

  auto it2 = mgr.AddStream(std::make_shared<FakeStream>());
  it2->active_ranges.emplace(3, std::make_shared<FakeRange>());

  EXPECT_EQ(mgr.FindByRangeId(1), it1);
  EXPECT_EQ(mgr.FindByRangeId(2), it1);
  EXPECT_EQ(mgr.FindByRangeId(3), it2);
  EXPECT_EQ(mgr.FindByRangeId(999), mgr.End());

  mgr.RemoveStreamAndExtractRanges(it1);
  EXPECT_EQ(mgr.FindByRangeId(1), mgr.End());
  EXPECT_EQ(mgr.FindByRangeId(3), it2);
}

/// @test Verifies RemoveStreamsAndExtractRangesIf leaves streams and ranges
/// untouched when no stream matches (including on an empty manager).
TEST(MultiStreamManagerTest, RemoveStreamsAndExtractRangesIfNoMatch) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto it = mgr.GetFirstStream();
  auto r1 = std::make_shared<FakeRange>();
  it->active_ranges.emplace(1, r1);

  std::unordered_map<std::int64_t, std::shared_ptr<FakeRange>> extracted =
      mgr.RemoveStreamsAndExtractRangesIf(
          [](Manager::Stream const&) { return false; });
  EXPECT_THAT(extracted, IsEmpty());
  EXPECT_THAT(mgr.Size(), Eq(std::size_t{1}));
  EXPECT_THAT(it->active_ranges, UnorderedElementsAre(Pair(1, r1)));

  // Also verify empty manager returns an empty map cleanly.
  mgr.RemoveStreamAndExtractRanges(it);
  EXPECT_TRUE(mgr.Empty());
  std::unordered_map<std::int64_t, std::shared_ptr<FakeRange>> from_empty =
      mgr.RemoveStreamsAndExtractRangesIf(
          [](Manager::Stream const&) { return true; });
  EXPECT_THAT(from_empty, IsEmpty());
  EXPECT_TRUE(mgr.Empty());
}

/// @test Verifies RemoveStreamsAndExtractRangesIf removes only matching
/// streams (including those with zero, one, or multiple active ranges),
/// returns their extracted ranges, and handles removing all streams.
TEST(MultiStreamManagerTest, RemoveStreamsAndExtractRangesIfPartialAndAll) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto it0 = mgr.GetFirstStream();
  auto r0 = std::make_shared<FakeRange>();
  it0->active_ranges.emplace(10, r0);

  auto s1 = std::make_shared<FakeStream>();
  s1->write_pending = true;
  auto it1 = mgr.AddStream(s1);
  auto r1 = std::make_shared<FakeRange>();
  auto r2 = std::make_shared<FakeRange>();
  it1->active_ranges.emplace(20, r1);
  it1->active_ranges.emplace(30, r2);

  // Matching stream with zero active ranges is also removed cleanly.
  auto s2 = std::make_shared<FakeStream>();
  s2->write_pending = true;
  mgr.AddStream(s2);

  // Second matching stream with an active range verifies ranges are merged
  // across matching streams rather than overwritten.
  auto s3 = std::make_shared<FakeStream>();
  s3->write_pending = true;
  auto it3 = mgr.AddStream(s3);
  auto r3 = std::make_shared<FakeRange>();
  it3->active_ranges.emplace(40, r3);

  std::unordered_map<std::int64_t, std::shared_ptr<FakeRange>> extracted =
      mgr.RemoveStreamsAndExtractRangesIf([](Manager::Stream const& s) {
        return s.stream != nullptr && s.stream->write_pending;
      });
  EXPECT_THAT(extracted,
              UnorderedElementsAre(Pair(20, r1), Pair(30, r2), Pair(40, r3)));
  EXPECT_THAT(mgr.Size(), Eq(std::size_t{1}));
  EXPECT_EQ(mgr.Find(s1), mgr.End());
  EXPECT_EQ(mgr.Find(s2), mgr.End());
  EXPECT_EQ(mgr.Find(s3), mgr.End());
  EXPECT_THAT(it0->active_ranges, UnorderedElementsAre(Pair(10, r0)));

  // Removing all remaining streams leaves the manager empty.
  std::unordered_map<std::int64_t, std::shared_ptr<FakeRange>> remaining =
      mgr.RemoveStreamsAndExtractRangesIf(
          [](Manager::Stream const&) { return true; });
  EXPECT_THAT(remaining, UnorderedElementsAre(Pair(10, r0)));
  EXPECT_TRUE(mgr.Empty());
  EXPECT_THAT(mgr.Size(), Eq(std::size_t{0}));
}

/// @test Verifies CountIf counts zero, subset, and all matching streams,
/// including on an empty manager.
TEST(MultiStreamManagerTest, CountIf) {
  auto mgr = MultiStreamManagerTest::MakeManager();
  auto s1 = std::make_shared<FakeStream>();
  s1->write_pending = true;
  mgr.AddStream(s1);
  auto s2 = std::make_shared<FakeStream>();
  s2->write_pending = true;
  mgr.AddStream(s2);

  EXPECT_THAT(mgr.CountIf([](Manager::Stream const&) { return false; }),
              Eq(std::size_t{0}));
  EXPECT_THAT(mgr.CountIf([](Manager::Stream const& s) {
    return s.stream != nullptr && s.stream->write_pending;
  }),
              Eq(std::size_t{2}));
  EXPECT_THAT(mgr.CountIf([](Manager::Stream const&) { return true; }),
              Eq(mgr.Size()));

  mgr.RemoveStreamsAndExtractRangesIf(
      [](Manager::Stream const&) { return true; });
  EXPECT_THAT(mgr.CountIf([](Manager::Stream const&) { return true; }),
              Eq(std::size_t{0}));
}

TEST(MultiStreamManagerTest, UnreadByteAccountingAndSaturatingSubtraction) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  auto it = mgr.GetFirstStream();
  auto r1 = std::make_shared<FakeRange>();
  auto r2 = std::make_shared<FakeRange>();

  mgr.AddRange(it, 1, r1, 1024);
  mgr.AddRange(it, 2, r2, 4096);
  EXPECT_EQ(it->total_unread_bytes, 5120);
  EXPECT_EQ(mgr.UnreadBytesForRange(it, 1), 1024);
  EXPECT_EQ(mgr.UnreadBytesForRange(it, 2), 4096);

  // Saturating subtraction: receiving more bytes than tracked clamps to 0.
  mgr.RecordBytesReceived(it, 1, 2000);
  EXPECT_EQ(mgr.UnreadBytesForRange(it, 1), 0);
  EXPECT_EQ(it->total_unread_bytes, 4096);

  mgr.RecordBytesReceived(it, 2, 1096);
  EXPECT_EQ(mgr.UnreadBytesForRange(it, 2), 3000);
  EXPECT_EQ(it->total_unread_bytes, 3000);

  // Marking range 2 done and cleaning up restores total_unread_bytes to 0.
  r1->done = true;
  r2->done = true;
  mgr.CleanupDoneRanges(it);
  EXPECT_EQ(it->total_unread_bytes, 0);
  EXPECT_TRUE(it->range_unread_bytes.empty());
}

TEST(MultiStreamManagerTest, GetLeastLoadedStreamIsSlotFirstThenUnreadBytes) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  auto it0 = mgr.GetFirstStream();
  auto it1 = mgr.AddStream(std::make_shared<FakeStream>());
  auto it2 = mgr.AddStream(std::make_shared<FakeStream>());

  // it0: 1 x 128 MiB (unsaturated slot, high byte load)
  mgr.AddRange(it0, 1, std::make_shared<FakeRange>(), 128 * 1024 * 1024L);
  // it1: 3 x 1 MiB (unsaturated slot, low byte load)
  mgr.AddRange(it1, 2, std::make_shared<FakeRange>(), 1 * 1024 * 1024L);
  mgr.AddRange(it1, 3, std::make_shared<FakeRange>(), 1 * 1024 * 1024L);
  mgr.AddRange(it1, 4, std::make_shared<FakeRange>(), 1 * 1024 * 1024L);
  // it2: 4 x 1 KiB (slot-saturated at M=4 despite tiny bytes)
  mgr.AddRange(it2, 5, std::make_shared<FakeRange>(), 1024);
  mgr.AddRange(it2, 6, std::make_shared<FakeRange>(), 1024);
  mgr.AddRange(it2, 7, std::make_shared<FakeRange>(), 1024);
  mgr.AddRange(it2, 8, std::make_shared<FakeRange>(), 1024);

  auto const always = [](Manager::Stream const&) { return true; };
  // Prefers unsaturated it1 (3 MiB) over unsaturated it0 (128 MiB) and
  // slot-saturated it2 (4 KiB, 4 ranges >= 4).
  EXPECT_EQ(mgr.GetLeastLoadedStream(always, 4), it1);

  // Once it1 also reaches 4 ranges, it0 (only unsaturated stream) wins over
  // slot-saturated streams.
  mgr.AddRange(it1, 9, std::make_shared<FakeRange>(), 1 * 1024 * 1024L);
  EXPECT_EQ(mgr.GetLeastLoadedStream(always, 4), it0);

  // When all streams are slot-saturated, lowest unread bytes wins (it2).
  mgr.AddRange(it0, 10, std::make_shared<FakeRange>(), 1024);
  mgr.AddRange(it0, 11, std::make_shared<FakeRange>(), 1024);
  mgr.AddRange(it0, 12, std::make_shared<FakeRange>(), 1024);
  EXPECT_EQ(mgr.GetLeastLoadedStream(always, 4), it2);
}

TEST(MultiStreamManagerTest, EraseRangeAndMoveActiveRangesMaintainUnreadBytes) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  auto it1 = mgr.GetFirstStream();
  auto it2 = mgr.AddStream(std::make_shared<FakeStream>());

  mgr.AddRange(it1, 10, std::make_shared<FakeRange>(), 5000);
  mgr.AddRange(it1, 20, std::make_shared<FakeRange>(), 3000);
  Manager::EraseRange(it1, 10);
  EXPECT_EQ(it1->total_unread_bytes, 3000);

  mgr.MoveActiveRanges(it1, it2);
  EXPECT_EQ(it1->total_unread_bytes, 0);
  EXPECT_EQ(it2->total_unread_bytes, 3000);
  EXPECT_EQ(mgr.UnreadBytesForRange(it2, 20), 3000);

  // Moving onto the same stream is a no-op.
  mgr.MoveActiveRanges(it2, it2);
  EXPECT_EQ(it2->total_unread_bytes, 3000);
  EXPECT_EQ(mgr.UnreadBytesForRange(it2, 20), 3000);
}

TEST(MultiStreamManagerTest, UnreadByteEdgeCasesAndOverflowSaturation) {
  Manager mgr = MultiStreamManagerTest::MakeManager();
  auto it = mgr.GetFirstStream();

  // Negative unread_bytes clamps to 0; unknown range queries return 0.
  mgr.AddRange(it, 1, std::make_shared<FakeRange>(), -100);
  EXPECT_EQ(it->total_unread_bytes, 0);
  EXPECT_EQ(mgr.UnreadBytesForRange(it, 1), 0);
  EXPECT_EQ(mgr.UnreadBytesForRange(it, 999), 0);

  // Replacing an existing range ID updates total_unread_bytes without
  // double-counting.
  mgr.AddRange(it, 1, std::make_shared<FakeRange>(), 4096);
  EXPECT_EQ(it->total_unread_bytes, 4096);
  mgr.AddRange(it, 1, std::make_shared<FakeRange>(), 1024);
  EXPECT_EQ(it->total_unread_bytes, 1024);

  // Non-positive or unknown-range RecordBytesReceived calls are no-ops.
  mgr.RecordBytesReceived(it, 1, 0);
  mgr.RecordBytesReceived(it, 1, -50);
  mgr.RecordBytesReceived(it, 999, 512);
  EXPECT_EQ(it->total_unread_bytes, 1024);

  // Saturating addition prevents signed int64_t overflow.
  auto constexpr kMax = (std::numeric_limits<std::int64_t>::max)();
  mgr.AddRange(it, 2, std::make_shared<FakeRange>(), kMax - 500);
  EXPECT_EQ(it->total_unread_bytes, kMax);
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

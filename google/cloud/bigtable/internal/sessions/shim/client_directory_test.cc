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

#include "google/cloud/bigtable/internal/sessions/shim/client_directory.h"
#include <gmock/gmock.h>
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace shim {
namespace {

using ::testing::ElementsAre;
using IntEntry = ClientDirectory<int>::Entry;

TEST(ClientDirectoryTest, InsertFindAndDefaultAppProfileNormalization) {
  ClientDirectory<int> dir;
  EXPECT_EQ(dir.max_entries(), ClientDirectory<int>::kDefaultMaxEntries);
  EXPECT_EQ(dir.size(), 0U);
  EXPECT_EQ(dir.Find("t1", 1, "default"), nullptr);
  EXPECT_EQ(dir.Find("t1", 1, ""), nullptr);

  IntEntry const* e1 = dir.Insert("t1", 1, 42, "");
  ASSERT_NE(e1, nullptr);
  EXPECT_EQ(e1->table_name, "t1");
  EXPECT_EQ(e1->app_profile_id, "default");
  EXPECT_EQ(e1->permission, 1);
  EXPECT_EQ(e1->value, 42);

  EXPECT_EQ(dir.Find("t1", 1, "default"), e1);
  EXPECT_EQ(dir.Find("t1", 1, ""), e1);
  EXPECT_EQ(dir.Find("t1", 2, "default"), nullptr);
  EXPECT_EQ(dir.Find("t1", 1, "other"), nullptr);
  EXPECT_EQ(dir.Find("t2", 1, "default"), nullptr);
}

TEST(ClientDirectoryTest, DistinguishesAppProfilesAndPermissions) {
  ClientDirectory<int> dir;
  IntEntry const* ea = dir.Insert("t1", 1, 100, "profile-a");
  IntEntry const* eb = dir.Insert("t1", 1, 200, "profile-b");
  IntEntry const* ec = dir.Insert("t1", 2, 300, "profile-a");
  ASSERT_NE(ea, nullptr);
  ASSERT_NE(eb, nullptr);
  ASSERT_NE(ec, nullptr);

  EXPECT_EQ(dir.Find("t1", 1, "profile-a"), ea);
  EXPECT_EQ(dir.Find("t1", 1, "profile-b"), eb);
  EXPECT_EQ(dir.Find("t1", 2, "profile-a"), ec);
  EXPECT_EQ(dir.Find("t1", 1, "default"), nullptr);
}

TEST(ClientDirectoryTest, RejectsDuplicateKeysAfterNormalization) {
  ClientDirectory<int> dir;
  IntEntry const* e1 = dir.Insert("t1", 1, 42, "");
  ASSERT_NE(e1, nullptr);

  EXPECT_EQ(dir.Insert("t1", 1, 99, "default"), nullptr);
  EXPECT_EQ(dir.Insert("t1", 1, 100, ""), nullptr);
  EXPECT_EQ(dir.size(), 1U);

  IntEntry const* found = dir.Find("t1", 1, "default");
  ASSERT_EQ(found, e1);
  EXPECT_EQ(found->value, 42);
}

TEST(ClientDirectoryTest, EnforcesBoundedMaxEntriesCap) {
  ClientDirectory<int> zero_dir(/*max_entries=*/0);
  EXPECT_EQ(zero_dir.max_entries(), 0U);
  EXPECT_EQ(zero_dir.Insert("t0", 1, 0, "default"), nullptr);
  EXPECT_EQ(zero_dir.size(), 0U);
  EXPECT_EQ(zero_dir.Find("t0", 1, "default"), nullptr);

  ClientDirectory<int> dir(/*max_entries=*/4);
  for (int i = 0; i < 4; ++i) {
    ASSERT_NE(dir.Insert("table-" + std::to_string(i), 1, i, "default"),
              nullptr);
  }
  EXPECT_EQ(dir.size(), 4U);
  EXPECT_EQ(dir.Insert("table-overflow", 1, 99, "default"), nullptr);
  EXPECT_EQ(dir.size(), 4U);
}

TEST(ClientDirectoryTest, GrowthPreservesEntryPointersAndLoadFactor) {
  ClientDirectory<int> dir;
  std::size_t const initial_capacity = dir.capacity();
  constexpr int kCount = 64;
  std::vector<IntEntry const*> inserted;
  inserted.reserve(kCount);
  for (int i = 0; i < kCount; ++i) {
    IntEntry const* e = dir.Insert("t-" + std::to_string(i), i % 3, i, "prof");
    ASSERT_NE(e, nullptr);
    inserted.push_back(e);
    EXPECT_LE(dir.size() * 2, dir.capacity());
  }
  EXPECT_GT(dir.capacity(), initial_capacity);
  for (int i = 0; i < kCount; ++i) {
    EXPECT_EQ(dir.Find("t-" + std::to_string(i), i % 3, "prof"),
              inserted[static_cast<std::size_t>(i)]);
  }
}

TEST(ClientDirectoryTest, ForEachClearAndReuse) {
  ClientDirectory<int> dir;
  std::size_t const initial_capacity = dir.capacity();
  for (int i = 0; i < 20; ++i) {
    ASSERT_NE(dir.Insert("t-" + std::to_string(i), 1, i, "default"), nullptr);
  }
  EXPECT_GT(dir.capacity(), initial_capacity);

  std::vector<int> first_three;
  std::size_t visited = 0;
  dir.ForEach([&](IntEntry const& entry) {
    if (visited < 3) first_three.push_back(entry.value);
    ++visited;
  });
  EXPECT_EQ(visited, 20U);
  EXPECT_THAT(first_three, ElementsAre(0, 1, 2));

  dir.Clear();
  EXPECT_EQ(dir.size(), 0U);
  EXPECT_EQ(dir.capacity(), initial_capacity);
  EXPECT_EQ(dir.Find("t-0", 1, "default"), nullptr);

  IntEntry const* reinserted = dir.Insert("t-0", 1, 777, "default");
  ASSERT_NE(reinserted, nullptr);
  EXPECT_EQ(dir.size(), 1U);
  EXPECT_EQ(dir.Find("t-0", 1, "default"), reinserted);
  EXPECT_EQ(reinserted->value, 777);
}

TEST(ClientDirectoryTest, SupportsMoveOnlyValues) {
  ClientDirectory<std::unique_ptr<int>> dir;
  ClientDirectory<std::unique_ptr<int>>::Entry const* e =
      dir.Insert("t1", 1, std::make_unique<int>(7), "default");
  ASSERT_NE(e, nullptr);
  ASSERT_NE(e->value, nullptr);
  EXPECT_EQ(*e->value, 7);
}

void RunReader(ClientDirectory<int> const& dir,
               std::vector<std::string> const& keys, std::atomic<int>& started,
               std::atomic<bool> const& stop) {
  started.fetch_add(1, std::memory_order_release);
  while (!stop.load(std::memory_order_acquire)) {
    for (std::size_t i = 0; i < keys.size(); ++i) {
      IntEntry const* e = dir.Find(keys[i], 1, "prof");
      if (e != nullptr) {
        EXPECT_EQ(e->value, static_cast<int>(i) * 10);
      }
    }
    EXPECT_GE(dir.capacity(), 16U);
  }
}

TEST(ClientDirectoryTest, ConcurrentReadersWhileGrowingNeverCrashOrCorrupt) {
  constexpr std::size_t kCount = 128;
  constexpr int kReaders = 4;
  std::vector<std::string> keys;
  keys.reserve(kCount);
  for (std::size_t i = 0; i < kCount; ++i) {
    keys.push_back("t-" + std::to_string(i));
  }

  ClientDirectory<int> dir;
  std::atomic<int> started{0};
  std::atomic<bool> stop{false};
  std::vector<std::thread> readers;
  readers.reserve(kReaders);
  for (int r = 0; r < kReaders; ++r) {
    readers.emplace_back([&] { RunReader(dir, keys, started, stop); });
  }
  while (started.load(std::memory_order_acquire) < kReaders) {
    std::this_thread::yield();
  }

  // Use EXPECT_NE so a failure still stops and joins all reader threads.
  for (std::size_t i = 0; i < kCount; ++i) {
    EXPECT_NE(dir.Insert(keys[i], 1, static_cast<int>(i) * 10, "prof"),
              nullptr);
  }
  stop.store(true, std::memory_order_release);
  for (std::thread& t : readers) t.join();

  EXPECT_EQ(dir.size(), kCount);
  for (std::size_t i = 0; i < kCount; ++i) {
    IntEntry const* e = dir.Find(keys[i], 1, "prof");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->value, static_cast<int>(i) * 10);
  }
}

}  // namespace
}  // namespace shim
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

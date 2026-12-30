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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_SHIM_CLIENT_DIRECTORY_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_SHIM_CLIENT_DIRECTORY_H

#include "google/cloud/version.h"
#include <atomic>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace bigtable_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace sessions {
namespace shim {

/// Per-connection bounded directory mapping
/// `{table_name, app_profile_id, permission}` to a `Value` (such as the
/// session client shards serving that key).
///
/// `Find()` is wait-free on platforms with lock-free pointer atomics (no locks,
/// no allocations, no atomic read-modify-write operations, and bounded linear
/// probing because every published table stays at load factor <= 0.5). Empty
/// `app_profile_id` values are normalized to `"default"` on both `Find()` and
/// `Insert()`.
///
/// `Insert()` requires externally serialized writers and enforces a bounded
/// `max_entries()` cap (defaulting to `kDefaultMaxEntries = 256`), returning
/// `nullptr` when full or when the key is already present so callers can fall
/// back cleanly. Entries are heap-allocated and immutable once published, and
/// retired hash tables from geometric doublings are retained (totaling
/// `O(max_entries)` slots) until `Clear()` or destruction so concurrent
/// `Find()` calls remain safe without reclamation synchronization. Callers
/// must ensure `Value` is safe for concurrent `const` reads once inserted.
template <typename Value>
class ClientDirectory {
 public:
  static constexpr std::size_t kDefaultMaxEntries = 256;

  /// Immutable entry stored in the directory.
  struct Entry {
    std::string table_name;
    std::string app_profile_id;
    int permission = 0;
    Value value{};
    std::size_t hash = 0;
  };

  /// Constructs a directory capped at `kDefaultMaxEntries`.
  ClientDirectory() : ClientDirectory(kDefaultMaxEntries) {}

  /// Constructs a directory capped at `max_entries`.
  explicit ClientDirectory(std::size_t max_entries)
      : max_entries_(max_entries) {
    Publish(kInitialCapacity);
  }

  ClientDirectory(ClientDirectory const&) = delete;
  ClientDirectory& operator=(ClientDirectory const&) = delete;

  /// Looks up `{table_name, app_profile_id, permission}`, normalizing an empty
  /// `app_profile_id` to `"default"`.
  ///
  /// Safe to call concurrently with other `Find()`, `Insert()`, `ForEach()`,
  /// `size()`, and `capacity()` calls, but not with `Clear()`. Returns a
  /// pointer valid until `Clear()` or destruction, or `nullptr` when absent.
  Entry const* Find(std::string_view table_name, int permission,
                    std::string_view app_profile_id) const {
    if (app_profile_id.empty()) app_profile_id = kDefaultAppProfileId;
    std::size_t const h = Hash(table_name, app_profile_id, permission);
    Table const* t = current_.load(std::memory_order_acquire);
    return FindInTable(*t, table_name, permission, app_profile_id, h);
  }

  /// Inserts a new entry, normalizing an empty `app_profile_id` to `"default"`.
  ///
  /// Safe to call concurrently with `Find()` and `capacity()`; callers must
  /// serialize `Insert()` with other `Insert()`, `ForEach()`, `size()`, and
  /// `Clear()` calls. Returns a pointer to the newly inserted entry (valid
  /// until `Clear()` or destruction), or `nullptr` if `size() >= max_entries()`
  /// or an entry with the same normalized key is already present.
  Entry const* Insert(std::string table_name, int permission,
                      std::string app_profile_id, Value value) {
    if (entries_.size() >= max_entries_) return nullptr;
    if (app_profile_id.empty()) app_profile_id = kDefaultAppProfileId;
    std::size_t const h = Hash(table_name, app_profile_id, permission);
    if (FindInTable(*live_, table_name, permission, app_profile_id, h) !=
        nullptr) {
      return nullptr;
    }
    if (entries_.size() >= live_->capacity / 2) {
      if (live_->capacity > (std::numeric_limits<std::size_t>::max)() / 2) {
        return nullptr;
      }
      Publish(live_->capacity * 2);
    }
    auto entry = std::make_unique<Entry const>(
        Entry{std::move(table_name), std::move(app_profile_id), permission,
              std::move(value), h});
    Entry const* raw = entry.get();
    entries_.push_back(std::move(entry));
    Place(*live_, raw);
    return raw;
  }

  /// Visits every entry (as `Entry const&`) in insertion order. Safe to call
  /// concurrently with `Find()` and `capacity()`; callers must serialize it
  /// with `Insert()` and `Clear()`.
  template <typename F>
  void ForEach(F&& f) const {
    for (std::unique_ptr<Entry const> const& e : entries_) f(*e);
  }

  /// Returns the number of stored entries. Callers must serialize it with
  /// `Insert()` and `Clear()`.
  std::size_t size() const { return entries_.size(); }

  /// Returns the configured maximum number of entries.
  std::size_t max_entries() const { return max_entries_; }

  /// Returns the number of hash slots in the live table. Safe to call
  /// concurrently with `Find()` and `Insert()`, but not with `Clear()`.
  std::size_t capacity() const {
    return current_.load(std::memory_order_acquire)->capacity;
  }

  /// Drops every entry and retired hash table, resetting capacity to the
  /// initial size and invalidating all previously returned `Entry const*`
  /// pointers. Requires exclusive access: must not run concurrently with any
  /// other method, including `Find()` or `capacity()`.
  void Clear() {
    auto fresh = std::make_unique<Table>(kInitialCapacity);
    Table* raw = fresh.get();
    std::vector<std::unique_ptr<Table>> next_tables;
    next_tables.push_back(std::move(fresh));
    live_ = raw;
    current_.store(raw, std::memory_order_release);
    tables_.swap(next_tables);
    entries_.clear();
  }

 private:
  static constexpr std::size_t kInitialCapacity = 16;
  static_assert(kInitialCapacity >= 2 &&
                    (kInitialCapacity & (kInitialCapacity - 1)) == 0,
                "kInitialCapacity must be a power of two >= 2");
  static constexpr std::string_view kDefaultAppProfileId = "default";

  struct Table {
    explicit Table(std::size_t cap)
        : slots(std::make_unique<std::atomic<Entry const*>[]>(cap)),
          capacity(cap),
          mask(cap - 1) {
      for (std::size_t i = 0; i < capacity; ++i) {
        slots[i].store(nullptr, std::memory_order_relaxed);
      }
    }
    std::unique_ptr<std::atomic<Entry const*>[]> slots;
    std::size_t capacity;
    std::size_t mask;
  };

  static std::size_t HashCombine(std::size_t seed, std::size_t value) {
    constexpr std::size_t kGoldenRatio =
        sizeof(std::size_t) >= 8
            ? static_cast<std::size_t>(0x9e3779b97f4a7c15ULL)
            : static_cast<std::size_t>(0x9e3779b9U);
    return seed ^ (value + kGoldenRatio + (seed << 6U) + (seed >> 2U));
  }

  static std::size_t Hash(std::string_view table_name,
                          std::string_view app_profile_id, int permission) {
    std::size_t h = std::hash<std::string_view>{}(table_name);
    h = HashCombine(h, std::hash<std::string_view>{}(app_profile_id));
    h = HashCombine(h, std::hash<int>{}(permission));
    return h;
  }

  static Entry const* FindInTable(Table const& t, std::string_view table_name,
                                  int permission,
                                  std::string_view app_profile_id,
                                  std::size_t hash) {
    for (std::size_t i = hash & t.mask;; i = (i + 1) & t.mask) {
      Entry const* e = t.slots[i].load(std::memory_order_acquire);
      if (e == nullptr) return nullptr;
      if (e->hash == hash && e->permission == permission &&
          e->table_name == table_name && e->app_profile_id == app_profile_id) {
        return e;
      }
    }
  }

  static void Place(Table& t, Entry const* e) {
    for (std::size_t i = e->hash & t.mask;; i = (i + 1) & t.mask) {
      if (t.slots[i].load(std::memory_order_relaxed) == nullptr) {
        t.slots[i].store(e, std::memory_order_release);
        return;
      }
    }
  }

  void Publish(std::size_t capacity) {
    auto t = std::make_unique<Table>(capacity);
    for (std::unique_ptr<Entry const> const& e : entries_) Place(*t, e.get());
    Table* raw = t.get();
    tables_.push_back(std::move(t));
    live_ = raw;
    current_.store(raw, std::memory_order_release);
  }

  std::size_t max_entries_;
  std::atomic<Table const*> current_{nullptr};
  Table* live_ = nullptr;
  std::vector<std::unique_ptr<Table>> tables_;
  std::vector<std::unique_ptr<Entry const>> entries_;
};

}  // namespace shim
}  // namespace sessions
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace bigtable_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_BIGTABLE_INTERNAL_SESSIONS_SHIM_CLIENT_DIRECTORY_H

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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_MULTI_STREAM_MANAGER_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_MULTI_STREAM_MANAGER_H

#include "google/cloud/version.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

// Defines the interface contract that any stream type (e.g., ReadStream,
// WriteStream) managed by MultiStreamManager must implement. This explicit base
// class ensures we have a clear, enforceable interface for cancelling managed
// streams.
class StreamBase {
 public:
  virtual ~StreamBase() = default;
  virtual void Cancel() = 0;
};

// Manages a collection of streams.
//
// This class implements the "Subsequent Stream" logic where idle streams
// are moved to the front of the queue for reuse.
//
// THREAD SAFETY:
// This class is NOT thread-safe. The owner (e.g. ObjectDescriptorImpl
// or AsyncWriterImpl etc) must serialize access, typically by holding
// an external mutex while calling these methods.
//
// EXAMPLE USAGE:
//   class MyOwner {
//     std::mutex mu_;
//     MultiStreamManager<MyStream, MyRange> manager_;
//
//     void StartRead() {
//        std::unique_lock<std::mutex> lk(mu_);
//        auto it = manager_.GetLeastLoadedStream(
//            [](auto const&) { return true; }, 4);
//     }
//   };
template <typename StreamT, typename RangeT>
class MultiStreamManager {
 public:
  struct ActiveRange {
    std::shared_ptr<RangeT> range;
    // Remaining unread bytes for this range, maintained incrementally under
    // the owner's mutex so selection never acquires per-range locks.
    std::int64_t unread_bytes = 0;
  };

  struct Stream {
    std::shared_ptr<StreamT> stream;
    std::unordered_map<std::int64_t, ActiveRange> active_ranges;
    std::int64_t total_unread_bytes = 0;
  };

  using StreamIterator = typename std::list<Stream>::iterator;
  using ConstStreamIterator = typename std::list<Stream>::const_iterator;
  using StreamFactory = std::function<std::shared_ptr<StreamT>()>;

  // Constructor creates the first stream using the factory immediately.
  explicit MultiStreamManager(StreamFactory stream_factory)
      : stream_factory_(std::move(stream_factory)) {
    streams_.emplace_back(Stream{stream_factory_(), {}, 0});
  }

  // Constructor accepts an already-created initial stream.
  // This is required by ObjectDescriptorImpl which receives an OpenStream.
  MultiStreamManager(StreamFactory stream_factory,
                     std::shared_ptr<StreamT> initial_stream)
      : stream_factory_(std::move(stream_factory)) {
    streams_.emplace_back(Stream{std::move(initial_stream), {}, 0});
  }

  StreamIterator GetFirstStream() {
    if (streams_.empty()) return streams_.end();
    return streams_.begin();
  }

  // Adds or replaces an active range and updates the stream's tracked
  // unread-byte load using saturating arithmetic.
  void AddRange(StreamIterator it, std::int64_t id,
                std::shared_ptr<RangeT> range, std::int64_t unread_bytes) {
    std::int64_t const clamped = (std::max)(std::int64_t{0}, unread_bytes);
    auto existing = it->active_ranges.find(id);
    if (existing != it->active_ranges.end()) {
      std::int64_t const prev = existing->second.unread_bytes;
      existing->second.range = std::move(range);
      existing->second.unread_bytes = clamped;
      AdjustUnreadBytes(*it, prev, clamped);
      return;
    }
    it->active_ranges.emplace(id, ActiveRange{std::move(range), clamped});
    AddUnreadBytes(*it, clamped);
  }

  // Updates the tracked unread-byte estimate for an existing active range.
  void UpdateRangeUnreadBytes(StreamIterator it, std::int64_t id,
                              std::int64_t unread_bytes) {
    auto existing = it->active_ranges.find(id);
    if (existing == it->active_ranges.end()) return;
    std::int64_t const prev = existing->second.unread_bytes;
    std::int64_t const clamped = (std::max)(std::int64_t{0}, unread_bytes);
    existing->second.unread_bytes = clamped;
    AdjustUnreadBytes(*it, prev, clamped);
  }

  // Subtracts received payload bytes from a range's tracked unread backlog
  // using saturating arithmetic.
  void RecordBytesReceived(StreamIterator it, std::int64_t id,
                           std::int64_t bytes) {
    if (bytes <= 0) return;
    auto range_it = it->active_ranges.find(id);
    if (range_it == it->active_ranges.end()) return;
    std::int64_t const delta = (std::min)(bytes, range_it->second.unread_bytes);
    if (delta == 0) return;
    range_it->second.unread_bytes -= delta;
    DeductUnreadBytes(*it, delta);
  }

  // Removes one range and deducts its remaining tracked unread bytes.
  static void EraseRange(StreamIterator it, std::int64_t id) {
    auto range_it = it->active_ranges.find(id);
    if (range_it == it->active_ranges.end()) return;
    std::int64_t const removed = range_it->second.unread_bytes;
    it->active_ranges.erase(range_it);
    if (it->active_ranges.empty()) {
      it->total_unread_bytes = 0;
      return;
    }
    DeductUnreadBytes(*it, removed);
  }

  // Returns an iterator to the least-loaded stream matching @p pred, ordered by
  // the tuple:
  //   (range_saturation_threshold > 0 &&
  //        active_ranges >= range_saturation_threshold,
  //    total_unread_bytes,
  //    active_ranges)
  // Strict less-than prefers earlier streams on exact ties.
  template <typename Pred>
  StreamIterator GetLeastLoadedStream(Pred pred,
                                      std::size_t range_saturation_threshold) {
    if (streams_.empty()) return streams_.end();
    auto best_it = streams_.end();
    auto best_key =
        std::make_tuple(true, (std::numeric_limits<std::int64_t>::max)(),
                        (std::numeric_limits<std::size_t>::max)());

    for (auto it = streams_.begin(); it != streams_.end(); ++it) {
      if (!pred(*it)) continue;
      std::size_t const ranges = it->active_ranges.size();
      bool const slot_saturated = range_saturation_threshold > 0 &&
                                  ranges >= range_saturation_threshold;
      auto const key =
          std::make_tuple(slot_saturated, it->total_unread_bytes, ranges);
      if (best_it == streams_.end() || key < best_key) {
        best_it = it;
        best_key = key;
        if (!slot_saturated && it->total_unread_bytes == 0 && ranges == 0) {
          return best_it;
        }
      }
    }
    return best_it;
  }

  StreamIterator AddStream(std::shared_ptr<StreamT> stream) {
    streams_.emplace_front(Stream{std::move(stream), {}, 0});
    return streams_.begin();
  }

  // Returns a snapshot of every non-null managed stream, leaving the streams
  // in place so callers can invoke operations such as `Cancel()` after
  // releasing their external mutex.
  std::vector<std::shared_ptr<StreamT>> GetStreams() const {
    std::vector<std::shared_ptr<StreamT>> streams;
    streams.reserve(streams_.size());
    for (Stream const& s : streams_) {
      if (s.stream) streams.push_back(s.stream);
    }
    return streams;
  }

  std::unordered_map<std::int64_t, ActiveRange> RemoveStreamAndExtractRanges(
      StreamIterator it) {
    std::unordered_map<std::int64_t, ActiveRange> ranges =
        std::move(it->active_ranges);
    streams_.erase(it);
    return ranges;
  }

  // Detaches and returns the active ranges of every stream, so the caller can
  // notify them after releasing its mutex.
  //
  // Unlike `RemoveStreamAndExtractRanges()`, this leaves the streams in place.
  std::vector<std::shared_ptr<RangeT>> TakeActiveRanges() {
    std::vector<std::shared_ptr<RangeT>> ranges;
    for (Stream& stream : streams_) {
      for (auto& [id, entry] : stream.active_ranges) {
        ranges.push_back(std::move(entry.range));
      }
      stream.active_ranges.clear();
      stream.total_unread_bytes = 0;
    }
    return ranges;
  }

  template <typename Pred>
  std::unordered_map<std::int64_t, ActiveRange> RemoveStreamsAndExtractRangesIf(
      Pred pred) {
    std::unordered_map<std::int64_t, ActiveRange> ranges;
    for (auto it = streams_.begin(); it != streams_.end();) {
      if (!pred(*it)) {
        ++it;
        continue;
      }
      for (auto& [id, entry] : it->active_ranges) {
        ranges.emplace(id, std::move(entry));
      }
      it = streams_.erase(it);
    }
    return ranges;
  }

  void MoveActiveRanges(StreamIterator from, StreamIterator to) {
    if (from == to) return;
    to->active_ranges = std::move(from->active_ranges);
    to->total_unread_bytes = from->total_unread_bytes;
    from->active_ranges.clear();
    from->total_unread_bytes = 0;
  }

  void CleanupDoneRanges(StreamIterator it) {
    auto constexpr kMax = (std::numeric_limits<std::int64_t>::max)();
    bool const was_saturated = it->total_unread_bytes == kMax;
    bool removed_any = false;
    auto& active_ranges = it->active_ranges;
    for (auto i = active_ranges.begin(); i != active_ranges.end();) {
      if (i->second.range->IsDone()) {
        std::int64_t const removed = i->second.unread_bytes;
        i = active_ranges.erase(i);
        removed_any = true;
        if (!was_saturated) {
          it->total_unread_bytes = removed >= it->total_unread_bytes
                                       ? 0
                                       : it->total_unread_bytes - removed;
        }
      } else {
        ++i;
      }
    }
    if (active_ranges.empty()) {
      it->total_unread_bytes = 0;
    } else if (was_saturated && removed_any) {
      RecomputeTotalUnreadBytes(*it);
    }
  }

  template <typename Pred>
  bool ReuseIdleStreamToFront(Pred pred) {
    for (auto it = streams_.begin(); it != streams_.end(); ++it) {
      if (!pred(*it)) continue;

      // If the idle stream is already at the front, we don't
      // need to move it. Otherwise splice to the front in O(1).
      if (it != streams_.begin()) {
        streams_.splice(streams_.begin(), streams_, it);
      }
      return true;
    }
    return false;
  }

  StreamIterator Find(std::shared_ptr<StreamT> const& target) {
    for (auto it = streams_.begin(); it != streams_.end(); ++it) {
      if (it->stream == target) return it;
    }
    return streams_.end();
  }

  StreamIterator FindByRangeId(std::int64_t id) {
    for (auto it = streams_.begin(); it != streams_.end(); ++it) {
      if (it->active_ranges.count(id) != 0) return it;
    }
    return streams_.end();
  }

  bool Empty() const { return streams_.empty(); }
  StreamIterator End() { return streams_.end(); }
  ConstStreamIterator End() const { return streams_.end(); }
  std::size_t Size() const { return streams_.size(); }

  template <typename Pred>
  std::size_t CountIf(Pred pred) const {
    std::size_t count = 0;
    for (Stream const& s : streams_) {
      if (pred(s)) ++count;
    }
    return count;
  }

 private:
  static void AddUnreadBytes(Stream& s, std::int64_t delta) {
    auto constexpr kMax = (std::numeric_limits<std::int64_t>::max)();
    s.total_unread_bytes = delta >= kMax - s.total_unread_bytes
                               ? kMax
                               : s.total_unread_bytes + delta;
  }

  static void RecomputeTotalUnreadBytes(Stream& s) {
    s.total_unread_bytes = 0;
    for (auto const& [id, entry] : s.active_ranges) {
      AddUnreadBytes(s, entry.unread_bytes);
    }
  }

  static void DeductUnreadBytes(Stream& s, std::int64_t delta) {
    auto constexpr kMax = (std::numeric_limits<std::int64_t>::max)();
    if (s.total_unread_bytes == kMax) {
      RecomputeTotalUnreadBytes(s);
      return;
    }
    s.total_unread_bytes =
        delta >= s.total_unread_bytes ? 0 : s.total_unread_bytes - delta;
  }

  static void AdjustUnreadBytes(Stream& s, std::int64_t prev,
                                std::int64_t next) {
    auto constexpr kMax = (std::numeric_limits<std::int64_t>::max)();
    if (s.total_unread_bytes == kMax) {
      RecomputeTotalUnreadBytes(s);
      return;
    }
    DeductUnreadBytes(s, prev);
    AddUnreadBytes(s, next);
  }

  std::list<Stream> streams_;
  StreamFactory stream_factory_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_MULTI_STREAM_MANAGER_H

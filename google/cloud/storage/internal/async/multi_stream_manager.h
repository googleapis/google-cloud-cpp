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
#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <memory>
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
//        auto it = manager_.GetLeastBusyStream();
//     }
//   };
template <typename StreamT, typename RangeT>
class MultiStreamManager {
 public:
  struct Stream {
    std::shared_ptr<StreamT> stream;
    std::unordered_map<std::int64_t, std::shared_ptr<RangeT>> active_ranges;
  };

  using StreamIterator = typename std::list<Stream>::iterator;
  using ConstStreamIterator = typename std::list<Stream>::const_iterator;
  using StreamFactory = std::function<std::shared_ptr<StreamT>()>;

  // Constructor creates the first stream using the factory immediately.
  explicit MultiStreamManager(StreamFactory stream_factory)
      : stream_factory_(std::move(stream_factory)) {
    streams_.emplace_back(Stream{stream_factory_(), {}});
  }

  // Constructor accepts an already-created initial stream.
  // This is required by ObjectDescriptorImpl which receives an OpenStream.
  MultiStreamManager(StreamFactory stream_factory,
                     std::shared_ptr<StreamT> initial_stream)
      : stream_factory_(std::move(stream_factory)) {
    streams_.emplace_back(Stream{std::move(initial_stream), {}});
  }

  StreamIterator GetFirstStream() {
    if (streams_.empty()) return streams_.end();
    return streams_.begin();
  }

  // Returns an iterator to the stream with the fewest active ranges matching
  // the given predicate. Returns End() if no stream satisfies the predicate.
  // Strict less-than ensures stability by preferring earlier (older) streams if
  // tied.
  template <typename Pred>
  StreamIterator GetLeastBusyStream(Pred pred) {
    if (streams_.empty()) return streams_.end();
    auto least_busy_stream_it = streams_.end();
    // Track min_ranges to avoid calling .size() repeatedly.
    std::size_t min_ranges = (std::numeric_limits<std::size_t>::max)();

    for (auto it = streams_.begin(); it != streams_.end(); ++it) {
      if (!pred(*it)) continue;
      std::size_t const size = it->active_ranges.size();
      // Strict less-than ensures stability (preferring older streams if tied).
      if (size < min_ranges) {
        least_busy_stream_it = it;
        min_ranges = size;
        if (min_ranges == 0) return least_busy_stream_it;
      }
    }
    return least_busy_stream_it;
  }

  // Overload of `GetLeastBusyStream` without predicate that selects the stream
  // with the fewest active ranges across all managed streams.
  StreamIterator GetLeastBusyStream() {
    return GetLeastBusyStream([](Stream const&) { return true; });
  }

  StreamIterator AddStream(std::shared_ptr<StreamT> stream) {
    streams_.emplace_front(Stream{std::move(stream), {}});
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

  std::unordered_map<std::int64_t, std::shared_ptr<RangeT>>
  RemoveStreamAndExtractRanges(StreamIterator it) {
    std::unordered_map<std::int64_t, std::shared_ptr<RangeT>> ranges =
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
      for (auto& [id, range] : stream.active_ranges) {
        ranges.push_back(std::move(range));
      }
      stream.active_ranges.clear();
    }
    return ranges;
  }

  template <typename Pred>
  std::unordered_map<std::int64_t, std::shared_ptr<RangeT>>
  RemoveStreamsAndExtractRangesIf(Pred pred) {
    std::unordered_map<std::int64_t, std::shared_ptr<RangeT>> ranges;
    for (auto it = streams_.begin(); it != streams_.end();) {
      if (!pred(*it)) {
        ++it;
        continue;
      }
      for (auto& [id, range] : it->active_ranges) {
        ranges.emplace(id, std::move(range));
      }
      it = streams_.erase(it);
    }
    return ranges;
  }

  void MoveActiveRanges(StreamIterator from, StreamIterator to) {
    to->active_ranges = std::move(from->active_ranges);
  }

  void CleanupDoneRanges(StreamIterator it) {
    auto& active_ranges = it->active_ranges;
    for (auto i = active_ranges.begin(); i != active_ranges.end();) {
      if (i->second->IsDone()) {
        i = active_ranges.erase(i);
      } else {
        ++i;
      }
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
  std::list<Stream> streams_;
  StreamFactory stream_factory_;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_MULTI_STREAM_MANAGER_H

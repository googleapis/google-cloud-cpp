// Copyright 2026 Google LLC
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

#include "google/cloud/storage/async/object_responses.h"
#include "google/cloud/storage/hashing_options.h"
#include "google/cloud/storage/internal/async/read_range.h"
#include "google/cloud/storage/internal/crc32c.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/hash_function_impl.h"
#include "google/cloud/storage/internal/hash_validator.h"
#include "google/cloud/storage/internal/hash_validator_impl.h"
#include "google/cloud/storage/internal/hash_values.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/detect_sanitizers.h"
#include "google/cloud/future.h"
#include "google/cloud/status.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/cord.h"
#include "absl/strings/str_join.h"
#include "google/storage/v2/storage.pb.h"
#include <gmock/gmock.h>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <numeric>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::ReadPayload;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AnyOf;
using ::testing::IsEmpty;
using ::testing::StartsWith;
using ::testing::VariantWith;

std::int64_t constexpr kReadId = 7;
int constexpr kChunkCount = 16;
// Not zero, so offsets in the range and offsets in the object differ.
std::int64_t constexpr kRangeOffset = 1000;
// Orders of magnitude longer than a correct download takes, even under a
// sanitizer, so only a `Read()` that never completes reaches it.
auto constexpr kWatchdog = std::chrono::seconds(30);

enum class Consumer {
  // The test thread blocks on each `Read()`.
  kBlocking,
  // Each `Read()` is issued from the continuation of the previous one. This is
  // how applications use `AsyncReader`, and it makes `Read()` re-enter the
  // range from the thread that is delivering data to it.
  kChained,
};

enum class RangeLimit {
  kBounded,
  // Passes `std::nullopt` as `requested_length`, matching a read-to-end
  // request (`length == 0`) from `ObjectDescriptorImpl`.
  kUnbounded,
};

enum class ConsumerStart {
  // Starts draining right after the producer is released.
  kConcurrent,
  // Arms the first chained `Read()` before releasing the producer, so `wait_`
  // is set before chunk 0 arrives and the first continuation runs inside
  // `ReadRange::Notify()`. Only valid with `Consumer::kChained`.
  kBeforeProducer,
  // Waits at the rendezvous for `event.chunk_index` before calling `Read()`,
  // so earlier chunks buffer in `payload_` first.
  kAtRendezvous,
};

std::string ToString(Consumer consumer) {
  return consumer == Consumer::kBlocking ? "Blocking" : "Chained";
}

std::ostream& operator<<(std::ostream& os, Consumer consumer) {
  return os << ToString(consumer);
}

// The number of ranges each test downloads. A range gives the threads a single
// chance to race, so each test needs many ranges. Sanitizers slow the threads
// down several times over, hence the smaller count.
int RangesPerTest() {
#ifdef GOOGLE_CLOUD_CPP_HAVE_SANITIZER
  return 25;
#else
  return 200;
#endif  // GOOGLE_CLOUD_CPP_HAVE_SANITIZER
}

/// The data a stream delivers for one range.
struct Delivery {
  // The offset of the range in the object.
  std::int64_t offset;
  std::vector<std::string> chunks;
  // The chunk delivered with a CRC32C that does not match its content, if any.
  std::optional<int> corrupt_chunk_index;
  bool is_transcoded = false;
  std::optional<std::int64_t> object_size;
};

// The contents depend on the position and the chunks differ in size, so a
// dropped, duplicated, or reordered chunk changes what the consumer receives.
Delivery MakeDelivery(std::int64_t offset) {
  Delivery delivery{offset, {}, std::nullopt, false, std::nullopt};
  delivery.chunks.reserve(kChunkCount);
  for (int i = 0; i != kChunkCount; ++i) {
    std::string chunk(static_cast<std::size_t>(16 + (7 * i)), ' ');
    for (char& c : chunk) c = static_cast<char>('a' + (offset++ % 26));
    delivery.chunks.push_back(std::move(chunk));
  }
  return delivery;
}

std::string RangeContents(Delivery const& delivery) {
  return absl::StrJoin(delivery.chunks, "");
}

std::size_t SizeOfChunksBefore(Delivery const& delivery, int chunk_index) {
  return std::accumulate(
      delivery.chunks.begin(), delivery.chunks.begin() + chunk_index,
      std::size_t{0},
      [](std::size_t sum, std::string const& c) { return sum + c.size(); });
}

// Returns a CRC32C checksum guaranteed not to match @p contents.
std::string MismatchedCrc32cChecksum(std::string contents) {
  if (contents.empty()) return storage::ComputeCrc32cChecksum("x");
  contents[0] = static_cast<char>(contents[0] ^ 1);
  return storage::ComputeCrc32cChecksum(contents);
}

// What `ObjectDescriptorImpl` creates before it has the object metadata: a
// range that validates the CRC32C of each chunk, and nothing else.
std::shared_ptr<ReadRange> MakeRange(Delivery const& delivery,
                                     RangeLimit range_limit) {
  std::optional<std::int64_t> requested_length;
  if (range_limit == RangeLimit::kBounded) {
    requested_length =
        static_cast<std::int64_t>(RangeContents(delivery).size());
  }
  return std::make_shared<ReadRange>(
      delivery.offset, requested_length,
      std::make_shared<storage::internal::Crc32cMessageHashFunction>(
          storage::internal::CreateNullHashFunction()),
      storage::internal::CreateNullHashValidator(), "test-bucket",
      "test-object");
}

// A range with both per-chunk and full-object CRC32C validation enabled from
// construction, matching `ObjectDescriptorImpl::Read()` for a full-object read
// once object metadata is available.
std::shared_ptr<ReadRange> MakeFullObjectValidationRange(
    Delivery const& delivery, std::string const& expected_crc32c) {
  auto validator = std::make_unique<storage::internal::Crc32cHashValidator>();
  validator->ProcessHashValues(
      storage::internal::HashValues{expected_crc32c, {}});
  return std::make_shared<ReadRange>(
      delivery.offset,
      static_cast<std::int64_t>(RangeContents(delivery).size()),
      std::make_shared<storage::internal::Crc32cMessageHashFunction>(
          std::make_unique<storage::internal::Crc32cHashFunction>()),
      std::move(validator), "test-bucket", "test-object");
}

// Pre-allocated arguments for `EnableFullObjectValidation()`, built before the
// rendezvous so allocations and hashing do not skew the race against
// `OnRead()`.
struct FullObjectUpgrade {
  std::shared_ptr<storage::internal::HashFunction> hash_function;
  std::unique_ptr<storage::internal::HashValidator> hash_validator;
  std::int64_t object_size;
};

std::shared_ptr<FullObjectUpgrade> PrepareFullObjectUpgrade(
    std::string const& expected_crc32c, std::int64_t object_size) {
  auto validator = std::make_unique<storage::internal::Crc32cHashValidator>();
  validator->ProcessHashValues(
      storage::internal::HashValues{expected_crc32c, {}});
  return std::make_shared<FullObjectUpgrade>(FullObjectUpgrade{
      std::make_shared<storage::internal::Crc32cMessageHashFunction>(
          std::make_unique<storage::internal::Crc32cHashFunction>()),
      std::move(validator), object_size});
}

google::storage::v2::ObjectRangeData MakeRangeData(std::string const& content,
                                                   std::int64_t offset,
                                                   bool range_end,
                                                   bool valid_checksum) {
  google::storage::v2::ObjectRangeData data;
  SetContent(*data.mutable_checksummed_data(), absl::Cord(content));
  std::uint32_t const crc32c = storage_internal::Crc32c(content);
  data.mutable_checksummed_data()->set_crc32c(valid_checksum ? crc32c
                                                             : ~crc32c);
  google::storage::v2::ReadRange& read_range = *data.mutable_read_range();
  read_range.set_read_id(kReadId);
  read_range.set_read_offset(offset);
  read_range.set_read_length(static_cast<std::int64_t>(content.size()));
  data.set_range_end(range_end);
  return data;
}

void WaitUntilSet(std::atomic<bool> const& flag) {
  while (!flag.load()) std::this_thread::yield();
}

void WaitForRendezvous(std::atomic<int>& arrived, int participants) {
  arrived.fetch_add(1);
  while (arrived.load() < participants) std::this_thread::yield();
}

struct ProduceResult {
  std::size_t accepted_bytes = 0;
  // True if `OnRead()` accepted a chunk after rejecting an earlier one.
  bool accepted_after_reject = false;
};

/**
 * Delivers the chunks in @p delivery to @p range and summarizes what the range
 * accepted.
 *
 * The chunks come from one thread, in order, as they do from a stream in
 * `ObjectDescriptorImpl`. That class can deliver a chunk to a range that has
 * just finished, so this keeps delivering after the range rejects a chunk.
 * Calls @p before_chunk with the index of each chunk after preparing its
 * message and right before calling `OnRead()`.
 */
ProduceResult Produce(ReadRange& range, Delivery const& delivery,
                      std::function<void(int)> const& before_chunk) {
  ProduceResult result;
  bool rejected = false;
  std::int64_t offset = delivery.offset;
  for (int i = 0; i != kChunkCount; ++i) {
    std::string const& chunk = delivery.chunks[i];
    // Build the message before the rendezvous so `OnRead()` starts immediately
    // when the producer wakes, without extra work skewing the race.
    google::storage::v2::ObjectRangeData data =
        MakeRangeData(chunk, offset, /*range_end=*/i + 1 == kChunkCount,
                      /*valid_checksum=*/delivery.corrupt_chunk_index != i);
    before_chunk(i);
    bool const accepted = range.OnRead(std::move(data), delivery.is_transcoded,
                                       delivery.object_size);
    if (accepted) {
      if (rejected) result.accepted_after_reject = true;
      result.accepted_bytes += chunk.size();
    } else {
      rejected = true;
    }
    offset += static_cast<std::int64_t>(chunk.size());
  }
  return result;
}

struct Snapshot {
  bool done;
  std::optional<google::storage::v2::ReadRange> resume_range;
};

Snapshot TakeSnapshot(ReadRange const& range) {
  // `FindViolation()` relies on this order: a range that was done before the
  // call to `RangeForResume()` must not be resumed.
  bool const done = range.IsDone();
  return Snapshot{done, range.RangeForResume(kReadId)};
}

// Returns what is wrong with observing @p next after @p prev, if anything.
// @p end is the offset of the first byte after the delivered data.
std::string FindViolation(Snapshot const& prev, Snapshot const& next,
                          std::int64_t end, RangeLimit range_limit) {
  if (prev.done && !next.done) return "IsDone() went back to false";
  if (!next.resume_range) {
    if (!prev.resume_range && !next.done) {
      return "RangeForResume() returned none while IsDone() remained false";
    }
    return {};
  }
  if (next.done) return "RangeForResume() returned a range that was done";
  if (!prev.resume_range) return "RangeForResume() returned a range after none";
  google::storage::v2::ReadRange const& next_range = *next.resume_range;
  if (next_range.read_offset() < prev.resume_range->read_offset()) {
    return "RangeForResume() moved backwards";
  }
  if (next_range.read_offset() > end) {
    return "RangeForResume() moved past the end of the range";
  }
  switch (range_limit) {
    case RangeLimit::kBounded:
      // The offset and remaining length change together, so a snapshot that
      // does not add up to the end of the range saw one without the other. A
      // bounded resume range must stay positive; 0 means read-to-EOF.
      if (next_range.read_length() <= 0 ||
          next_range.read_offset() + next_range.read_length() != end) {
        return "RangeForResume() returned an invalid offset or length";
      }
      break;
    case RangeLimit::kUnbounded:
      if (next_range.read_length() != 0) {
        return "RangeForResume() returned a non-zero length for an unbounded "
               "range";
      }
      break;
  }
  return {};
}

/**
 * Polls the accessors `ObjectDescriptorImpl` calls on a range from other
 * threads, until @p stop is set.
 *
 * Takes an initial snapshot before setting @p ready, so the caller can hold
 * the producer until the observer has verified the active initial state.
 * Returns the first inconsistency observed, or an empty string.
 */
std::string Observe(ReadRange const& range, std::int64_t end,
                    RangeLimit range_limit, std::atomic<bool>& ready,
                    std::atomic<bool> const& go,
                    std::atomic<bool> const& stop) {
  Snapshot prev = TakeSnapshot(range);
  ready.store(true);
  if (prev.done) return "IsDone() was true before any data arrived";
  if (!prev.resume_range) {
    return "RangeForResume() returned none before any data arrived";
  }
  std::string initial_violation = FindViolation(prev, prev, end, range_limit);
  if (!initial_violation.empty()) return initial_violation;
  WaitUntilSet(go);
  for (;;) {
    // Read `stop` first, so the last snapshot is taken after the consumer
    // received the final status.
    bool const last_pass = stop.load();
    Snapshot next = TakeSnapshot(range);
    std::string violation = FindViolation(prev, next, end, range_limit);
    if (!violation.empty() || last_pass) return violation;
    prev = std::move(next);
    std::this_thread::yield();
  }
}

void Append(std::string& contents, ReadPayload const& payload) {
  for (std::string_view chunk : payload.contents()) contents.append(chunk);
}

struct DrainState {
  std::string contents;
  // Populated inside `DrainChained()`'s terminal `Status` continuation, which
  // re-enters `ReadRange` to verify the notify path unlocked `mu_`.
  bool checked_terminal_reentry = false;
  bool terminal_saw_done = false;
  bool terminal_saw_no_resume = false;
  // Optional hook invoked once inside `DrainChained()` on the first payload.
  std::function<void(ReadRange&)> on_first_payload;
  bool invoked_on_first_payload = false;
  std::thread::id producer_thread_id;
  bool on_first_payload_ran_on_producer = false;
};

future<Status> DrainChained(std::weak_ptr<ReadRange> const& weak_range,
                            std::shared_ptr<DrainState> const& state) {
  std::shared_ptr<ReadRange> range = weak_range.lock();
  if (!range) return make_ready_future(Status{});
  return range->Read().then(
      [weak_range, state](future<ReadRange::ReadResponse> f) {
        // Lock before `f.get()`: if a watchdog timeout drops `range` while a
        // promise is unsatisfied, `~promise()` abandons it, and calling
        // `f.get()` would hit `ThrowDelegate` under `-fno-exceptions`.
        std::shared_ptr<ReadRange> locked = weak_range.lock();
        if (!locked) return make_ready_future(Status{});
        ReadRange::ReadResponse response = f.get();
        if (auto const* status = std::get_if<Status>(&response)) {
          state->checked_terminal_reentry = true;
          state->terminal_saw_done = locked->IsDone();
          state->terminal_saw_no_resume =
              !locked->RangeForResume(kReadId).has_value();
          return make_ready_future(*status);
        }
        Append(state->contents, std::get<ReadPayload>(response));
        if (state->on_first_payload && !state->invoked_on_first_payload) {
          state->invoked_on_first_payload = true;
          state->on_first_payload_ran_on_producer =
              (std::this_thread::get_id() == state->producer_thread_id);
          state->on_first_payload(*locked);
        }
        return DrainChained(weak_range, state);
      });
}

// Reads @p range until it returns a `Status`, recording payloads and terminal
// re-entry checks in @p state. Returns no status if a `Read()` does not
// complete in time.
std::optional<Status> Drain(Consumer consumer,
                            std::shared_ptr<ReadRange> const& range,
                            std::shared_ptr<DrainState> const& state) {
  if (consumer == Consumer::kChained) {
    future<Status> done = DrainChained(range, state);
    if (done.wait_for(kWatchdog) != std::future_status::ready) return {};
    return done.get();
  }
  for (;;) {
    future<ReadRange::ReadResponse> pending = range->Read();
    if (pending.wait_for(kWatchdog) != std::future_status::ready) return {};
    ReadRange::ReadResponse response = pending.get();
    if (auto const* status = std::get_if<Status>(&response)) return *status;
    Append(state->contents, std::get<ReadPayload>(response));
  }
}

/// Something other threads do to a range while a chunk is delivered to it.
struct RacingEvent {
  // The index of the chunk whose delivery the actions race with. Must be in
  // `[0, kChunkCount)` when `actions` is non-empty.
  int chunk_index = 0;
  // Nothing races with the delivery if this is empty.
  std::vector<std::function<void(ReadRange&)>> actions;
};

struct Outcome {
  // Empty if a `Read()` did not complete before the watchdog expired.
  std::optional<Status> status;
  // The data the consumer received before `status`.
  std::string contents;
  // The size of the chunks `ReadRange::OnRead()` reported as accepted.
  std::size_t accepted_bytes = 0;
  bool accepted_after_reject = false;
  bool checked_terminal_reentry = false;
  bool terminal_saw_done = false;
  bool terminal_saw_no_resume = false;
  bool on_first_payload_ran_on_producer = false;
  std::string observer_violation;
};

/**
 * Downloads one range with each role on its own thread.
 *
 * The calling thread consumes the range, starting according to
 * @p consumer_start. One thread delivers the data, one polls the state of the
 * range, and one thread per action in @p event runs it concurrently with the
 * targeted chunk. When @p consumer is `kChained` and @p on_first_payload is
 * non-empty, it runs inside the first `ReadPayload` continuation. The threads
 * use `ReadRange` as `ObjectDescriptorImpl` does: at most one `Read()` is
 * pending, and one thread delivers the data.
 */
Outcome Download(Consumer consumer, ConsumerStart consumer_start,
                 std::shared_ptr<ReadRange> const& range,
                 Delivery const& delivery, RangeLimit range_limit,
                 RacingEvent const& event,
                 std::function<void(ReadRange&)> on_first_payload) {
  std::int64_t const end =
      delivery.offset +
      static_cast<std::int64_t>(RangeContents(delivery).size());
  Outcome outcome;
  ProduceResult produce_result;
  std::atomic<bool> observer_ready{false};
  std::atomic<bool> go{false};
  std::atomic<bool> stop{false};
  // The producer, any event threads, and (under `kAtRendezvous`) the consumer
  // meet before `event.chunk_index`, so they start together without waiting for
  // one another to finish.
  int const participants =
      1 + static_cast<int>(event.actions.size()) +
      (consumer_start == ConsumerStart::kAtRendezvous ? 1 : 0);
  std::atomic<int> arrived{0};

  std::thread producer([&] {
    WaitUntilSet(go);
    produce_result = Produce(*range, delivery, [&](int chunk_index) {
      if (participants == 1 || chunk_index != event.chunk_index) return;
      WaitForRendezvous(arrived, participants);
    });
  });
  std::thread observer([&] {
    outcome.observer_violation =
        Observe(*range, end, range_limit, observer_ready, go, stop);
  });
  std::vector<std::thread> event_threads;
  event_threads.reserve(event.actions.size());
  for (std::function<void(ReadRange&)> const& action : event.actions) {
    std::function<void(ReadRange&)> const* action_ptr = &action;
    event_threads.emplace_back([&, action_ptr] {
      WaitForRendezvous(arrived, participants);
      (*action_ptr)(*range);
    });
  }

  auto drain_state = std::make_shared<DrainState>();
  drain_state->on_first_payload = std::move(on_first_payload);
  drain_state->producer_thread_id = producer.get_id();

  WaitUntilSet(observer_ready);
  if (consumer_start == ConsumerStart::kBeforeProducer) {
    EXPECT_EQ(consumer, Consumer::kChained);
    // Arm `wait_` before releasing the producer so chunk 0 triggers
    // `ReadRange::Notify()` on the producer thread instead of buffering.
    future<Status> done = DrainChained(range, drain_state);
    go.store(true);
    if (done.wait_for(kWatchdog) == std::future_status::ready) {
      outcome.status = done.get();
    }
  } else {
    go.store(true);
    if (consumer_start == ConsumerStart::kAtRendezvous) {
      WaitForRendezvous(arrived, participants);
    }
    outcome.status = Drain(consumer, range, drain_state);
  }
  stop.store(true);
  producer.join();
  observer.join();
  for (std::thread& thread : event_threads) thread.join();
  outcome.accepted_bytes = produce_result.accepted_bytes;
  outcome.accepted_after_reject = produce_result.accepted_after_reject;
  outcome.contents = std::move(drain_state->contents);
  outcome.checked_terminal_reentry = drain_state->checked_terminal_reentry;
  outcome.terminal_saw_done = drain_state->terminal_saw_done;
  outcome.terminal_saw_no_resume = drain_state->terminal_saw_no_resume;
  outcome.on_first_payload_ran_on_producer =
      drain_state->on_first_payload_ran_on_producer;
  return outcome;
}

Outcome Download(Consumer consumer, std::shared_ptr<ReadRange> const& range,
                 Delivery const& delivery, RangeLimit range_limit,
                 RacingEvent const& event) {
  return Download(consumer, ConsumerStart::kConcurrent, range, delivery,
                  range_limit, event, /*on_first_payload=*/{});
}

// Verifies what holds for every download, whatever happened to the range.
// Requires `outcome.status` to have a value.
void ExpectConsistentDownload(Consumer consumer, Outcome const& outcome,
                              ReadRange& range, std::string const& expected) {
  EXPECT_THAT(outcome.observer_violation, IsEmpty());
  EXPECT_FALSE(outcome.accepted_after_reject);
  if (consumer == Consumer::kChained) {
    EXPECT_TRUE(outcome.checked_terminal_reentry);
    EXPECT_TRUE(outcome.terminal_saw_done);
    EXPECT_TRUE(outcome.terminal_saw_no_resume);
  }
  // Together these show the consumer received exactly the chunks the range
  // accepted: none missing, duplicated, or out of order.
  EXPECT_THAT(expected, StartsWith(outcome.contents));
  EXPECT_EQ(outcome.contents.size(), outcome.accepted_bytes);
  EXPECT_TRUE(range.IsDone());
  EXPECT_FALSE(range.RangeForResume(kReadId).has_value());
  // A finished range keeps returning its final status.
  EXPECT_THAT(range.Read().get(),
              VariantWith<Status>(StatusIs(outcome.status->code())));
}

class ReadRangeMultiThreadedTest : public ::testing::TestWithParam<Consumer> {};

/// @test A consumer that races with the delivery of the data receives all of
/// it, in order, followed by an OK status, while another thread polls the
/// state of the range.
TEST_P(ReadRangeMultiThreadedTest, ConsumerReceivesAllData) {
  Delivery const delivery = MakeDelivery(kRangeOffset);
  std::string const expected = RangeContents(delivery);

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kBounded);
    Outcome const outcome =
        Download(GetParam(), range, delivery, RangeLimit::kBounded,
                 /*event=*/RacingEvent{});
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(GetParam(), outcome, *range, expected);
    EXPECT_THAT(*outcome.status, IsOk());
    EXPECT_EQ(outcome.contents.size(), expected.size());
  }
}

/// @test An unbounded (read-to-end) range finishes only on `range_end`, keeps
/// `read_length == 0` in `RangeForResume()` while active, and delivers all data
/// in order followed by an OK status.
TEST_P(ReadRangeMultiThreadedTest, ConsumerReceivesAllDataForUnboundedRange) {
  Delivery const delivery = MakeDelivery(kRangeOffset);
  std::string const expected = RangeContents(delivery);

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kUnbounded);
    Outcome const outcome =
        Download(GetParam(), range, delivery, RangeLimit::kUnbounded,
                 /*event=*/RacingEvent{});
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(GetParam(), outcome, *range, expected);
    EXPECT_THAT(*outcome.status, IsOk());
    EXPECT_EQ(outcome.contents.size(), expected.size());
  }
}

/// @test Upgrading a range to full-object validation while its first chunk is
/// delivered either applies to all the data or to none of it.
TEST_P(ReadRangeMultiThreadedTest, EnableFullObjectValidationIsAllOrNothing) {
  // Full-object validation only applies to ranges that start at offset 0.
  Delivery const delivery = MakeDelivery(/*offset=*/0);
  std::string const expected = RangeContents(delivery);
  // This is the checksum of the whole range. A range that hashes only some of
  // its chunks with the new function fails the download.
  std::string const expected_crc32c = storage::ComputeCrc32cChecksum(expected);
  auto const object_size = static_cast<std::int64_t>(expected.size());

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kBounded);
    std::shared_ptr<FullObjectUpgrade> upgrade =
        PrepareFullObjectUpgrade(expected_crc32c, object_size);
    // The upgrade is ignored once the range has data, so it can only race with
    // the first chunk.
    RacingEvent const event{/*chunk_index=*/0, {[upgrade](ReadRange& r) {
                              r.EnableFullObjectValidation(
                                  std::move(upgrade->hash_function),
                                  std::move(upgrade->hash_validator),
                                  /*is_transcoded=*/false,
                                  upgrade->object_size);
                            }}};
    Outcome const outcome =
        Download(GetParam(), range, delivery, RangeLimit::kBounded, event);
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(GetParam(), outcome, *range, expected);
    EXPECT_THAT(*outcome.status, IsOk());
    EXPECT_EQ(outcome.contents.size(), expected.size());
  }
}

/// @test Racing `EnableFullObjectValidation()` against `OnFinish()` and the
/// first chunk either ends with the cancellation or completes with a valid
/// full-object download.
TEST_P(ReadRangeMultiThreadedTest,
       EnableFullObjectValidationRacesWithFinishBeforeData) {
  Delivery const delivery = MakeDelivery(/*offset=*/0);
  std::string const expected = RangeContents(delivery);
  std::string const expected_crc32c = storage::ComputeCrc32cChecksum(expected);
  auto const object_size = static_cast<std::int64_t>(expected.size());

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kBounded);
    std::shared_ptr<FullObjectUpgrade> upgrade =
        PrepareFullObjectUpgrade(expected_crc32c, object_size);
    // Matches `ObjectDescriptorReader::Cancel()` racing with
    // `ObjectDescriptorImpl::EnablePendingFullObjectValidation()` before data
    // arrives.
    RacingEvent const event{
        /*chunk_index=*/0,
        {[upgrade](ReadRange& r) {
           r.EnableFullObjectValidation(std::move(upgrade->hash_function),
                                        std::move(upgrade->hash_validator),
                                        /*is_transcoded=*/false,
                                        upgrade->object_size);
         },
         [](ReadRange& r) {
           r.OnFinish(Status(StatusCode::kCancelled, "cancelled"));
         }}};
    Outcome const outcome =
        Download(GetParam(), range, delivery, RangeLimit::kBounded, event);
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(GetParam(), outcome, *range, expected);
    EXPECT_THAT(*outcome.status,
                AnyOf(IsOk(), StatusIs(StatusCode::kCancelled)));
    EXPECT_EQ(outcome.status->ok(), outcome.contents.size() == expected.size());
  }
}

/// @test A full-object checksum mismatch transitions atomically to `kDataLoss`
/// under `mu_`: neither the consumer nor a racing `OnFinish()` observes `OK`.
TEST_P(ReadRangeMultiThreadedTest, FullObjectChecksumMismatchEndsWithDataLoss) {
  Delivery delivery = MakeDelivery(/*offset=*/0);
  std::string const expected = RangeContents(delivery);
  delivery.is_transcoded = false;
  delivery.object_size = static_cast<std::int64_t>(expected.size());
  std::string const wrong_crc32c = MismatchedCrc32cChecksum(expected);
  // Race `OnFinish()` against the final chunk so it competes with the
  // `Status{}`-to-`DataLossError` transition in `OnRead()`.
  RacingEvent const error{kChunkCount - 1, {[](ReadRange& range) {
                            range.OnFinish(TransientError());
                          }}};

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeFullObjectValidationRange(delivery, wrong_crc32c);
    Outcome const outcome =
        Download(GetParam(), range, delivery, RangeLimit::kBounded, error);
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(GetParam(), outcome, *range, expected);
    EXPECT_THAT(*outcome.status, AnyOf(StatusIs(StatusCode::kDataLoss),
                                       StatusIs(TransientError().code())));
    if (outcome.status->code() == StatusCode::kDataLoss) {
      EXPECT_EQ(outcome.contents.size(), expected.size());
    } else {
      EXPECT_EQ(outcome.contents.size(),
                SizeOfChunksBefore(delivery, kChunkCount - 1));
    }
  }
}

/// @test A transcoded full-object download whose received size differs from
/// `object_size` bypasses full-object checksum mismatch and finishes OK even
/// when `EnableFullObjectValidation()` races with the first chunk.
TEST_P(ReadRangeMultiThreadedTest,
       TranscodedFullObjectDownloadBypassesChecksumMismatch) {
  Delivery delivery = MakeDelivery(/*offset=*/0);
  std::string const expected = RangeContents(delivery);
  // A received size different from `object_size` indicates server-side
  // decompression occurred, so full-object checksum validation is skipped.
  auto const object_size = static_cast<std::int64_t>(expected.size()) + 1;
  delivery.is_transcoded = true;
  delivery.object_size = object_size;
  std::string const wrong_crc32c = MismatchedCrc32cChecksum(expected);

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    // Start with full-object validation enabled so the checksum-mismatch
    // bypass runs even when `OnRead()` beats `EnableFullObjectValidation()`.
    std::shared_ptr<ReadRange> range =
        MakeFullObjectValidationRange(delivery, wrong_crc32c);
    std::shared_ptr<FullObjectUpgrade> upgrade =
        PrepareFullObjectUpgrade(wrong_crc32c, object_size);
    RacingEvent const event{/*chunk_index=*/0, {[upgrade](ReadRange& r) {
                              r.EnableFullObjectValidation(
                                  std::move(upgrade->hash_function),
                                  std::move(upgrade->hash_validator),
                                  /*is_transcoded=*/true, upgrade->object_size);
                            }}};
    Outcome const outcome =
        Download(GetParam(), range, delivery, RangeLimit::kBounded, event);
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(GetParam(), outcome, *range, expected);
    EXPECT_THAT(*outcome.status, IsOk());
    EXPECT_EQ(outcome.contents.size(), expected.size());
  }
}

/// @test Holding back the first `Read()` until mid-range forces multiple
/// chunks to buffer in `payload_`, then races `Read()` against `OnRead()` and
/// `OnFinish()`.
TEST_P(ReadRangeMultiThreadedTest,
       DelayedConsumerDrainsBufferedDataAndRacesWithFinish) {
  int constexpr kRendezvousChunk = kChunkCount / 2;
  Delivery const delivery = MakeDelivery(kRangeOffset);
  std::string const expected = RangeContents(delivery);
  RacingEvent const error{kRendezvousChunk, {[](ReadRange& range) {
                            range.OnFinish(TransientError());
                          }}};

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kBounded);
    Outcome const outcome =
        Download(GetParam(), ConsumerStart::kAtRendezvous, range, delivery,
                 RangeLimit::kBounded, error, /*on_first_payload=*/{});
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(GetParam(), outcome, *range, expected);
    EXPECT_THAT(*outcome.status,
                AnyOf(IsOk(), StatusIs(TransientError().code())));
    EXPECT_EQ(outcome.status->ok(), outcome.contents.size() == expected.size());
    EXPECT_GE(outcome.contents.size(),
              SizeOfChunksBefore(delivery, kRendezvousChunk));
  }
}

INSTANTIATE_TEST_SUITE_P(Consumers, ReadRangeMultiThreadedTest,
                         ::testing::Values(Consumer::kBlocking,
                                           Consumer::kChained),
                         [](::testing::TestParamInfo<Consumer> const& info) {
                           return ToString(info.param);
                         });

// The second parameter is the index of the chunk the test targets.
class ReadRangeMultiThreadedChunkTest
    : public ::testing::TestWithParam<std::tuple<Consumer, int>> {};

/// @test An error that ends the range while a chunk is delivered either wins,
/// and the consumer receives the chunks accepted before it and then the error,
/// or loses to the last chunk, and the download completes.
TEST_P(ReadRangeMultiThreadedChunkTest,
       FinishWithErrorDeliversAcceptedDataThenStatus) {
  Consumer const consumer = std::get<0>(GetParam());
  int const chunk_index = std::get<1>(GetParam());
  Delivery const delivery = MakeDelivery(kRangeOffset);
  std::string const expected = RangeContents(delivery);
  // A failed stream and `ObjectDescriptorReader::Cancel()` end a range this
  // way, from a thread other than the one delivering its data.
  RacingEvent const error{chunk_index, {[](ReadRange& range) {
                            range.OnFinish(TransientError());
                          }}};

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kBounded);
    Outcome const outcome =
        Download(consumer, range, delivery, RangeLimit::kBounded, error);
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(consumer, outcome, *range, expected);
    // The error ends the range, unless the range accepted its last chunk
    // first: then the download is complete and the error is ignored.
    EXPECT_THAT(*outcome.status,
                AnyOf(IsOk(), StatusIs(TransientError().code())));
    EXPECT_EQ(outcome.status->ok(), outcome.contents.size() == expected.size());
    // The range accepted the earlier chunks before the error was raised.
    EXPECT_GE(outcome.contents.size(),
              SizeOfChunksBefore(delivery, chunk_index));
  }
}

/// @test Concurrent `OnFinish()` calls from different threads settle on one
/// terminal status: whichever finishes the range first (a cancellation, a
/// stream error, or the final chunk) wins, and later calls do not overwrite it.
TEST_P(ReadRangeMultiThreadedChunkTest,
       ConcurrentFinishCallsSettleOnOneStatus) {
  Consumer const consumer = std::get<0>(GetParam());
  int const chunk_index = std::get<1>(GetParam());
  Delivery const delivery = MakeDelivery(kRangeOffset);
  std::string const expected = RangeContents(delivery);
  // `ObjectDescriptorReader::Cancel()` and a failing stream or eviction can
  // both call `OnFinish()` on the same range from different threads.
  RacingEvent const concurrent_finishes{
      chunk_index,
      {[](ReadRange& range) {
         range.OnFinish(Status(StatusCode::kCancelled, "cancelled"));
       },
       [](ReadRange& range) { range.OnFinish(TransientError()); }}};

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kBounded);
    Outcome const outcome = Download(consumer, range, delivery,
                                     RangeLimit::kBounded, concurrent_finishes);
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(consumer, outcome, *range, expected);
    EXPECT_THAT(*outcome.status, AnyOf(IsOk(), StatusIs(StatusCode::kCancelled),
                                       StatusIs(TransientError().code())));
    EXPECT_EQ(outcome.status->ok(), outcome.contents.size() == expected.size());
    EXPECT_GE(outcome.contents.size(),
              SizeOfChunksBefore(delivery, chunk_index));
  }
}

/// @test A chunk that fails CRC32C validation ends the range: the consumer
/// receives the chunks before it and then the error, and no later chunk.
TEST_P(ReadRangeMultiThreadedChunkTest,
       ChecksumMismatchEndsRangeAtCorruptChunk) {
  Consumer const consumer = std::get<0>(GetParam());
  int const chunk_index = std::get<1>(GetParam());
  Delivery delivery = MakeDelivery(kRangeOffset);
  delivery.corrupt_chunk_index = chunk_index;
  std::string const expected = RangeContents(delivery);

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kBounded);
    Outcome const outcome =
        Download(consumer, range, delivery, RangeLimit::kBounded,
                 /*event=*/RacingEvent{});
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(consumer, outcome, *range, expected);
    EXPECT_THAT(*outcome.status, StatusIs(StatusCode::kInvalidArgument));
    EXPECT_EQ(outcome.contents.size(),
              SizeOfChunksBefore(delivery, chunk_index));
  }
}

// The first and last chunks are the boundaries: before the first the range has
// no data, and the last completes the range.
INSTANTIATE_TEST_SUITE_P(
    ConsumersAndChunks, ReadRangeMultiThreadedChunkTest,
    ::testing::Combine(::testing::Values(Consumer::kBlocking,
                                         Consumer::kChained),
                       ::testing::Values(0, kChunkCount / 2, kChunkCount - 1)),
    [](::testing::TestParamInfo<std::tuple<Consumer, int>> const& info) {
      return ToString(std::get<0>(info.param)) + "AtChunk" +
             std::to_string(std::get<1>(info.param));
    });

/// @test Calling `OnFinish()` re-entrantly from inside a `ReadPayload`
/// continuation (as `~AsyncReader()` does when a reader is dropped mid-range
/// inside `.then()`) runs inside `ReadRange::Notify()` without deadlocking,
/// rejects subsequent chunks, and returns the cancellation status.
TEST(ReadRangeMultiThreadedReentrancyTest, CancelFromReadPayloadContinuation) {
  Delivery const delivery = MakeDelivery(kRangeOffset);
  std::string const expected = RangeContents(delivery);
  auto const cancel = [](ReadRange& range) {
    range.OnFinish(Status(StatusCode::kCancelled, "cancelled"));
  };

  for (int i = 0; i != RangesPerTest(); ++i) {
    SCOPED_TRACE("range " + std::to_string(i));
    std::shared_ptr<ReadRange> range =
        MakeRange(delivery, RangeLimit::kBounded);
    Outcome const outcome = Download(
        Consumer::kChained, ConsumerStart::kBeforeProducer, range, delivery,
        RangeLimit::kBounded, /*event=*/RacingEvent{}, cancel);
    ASSERT_TRUE(outcome.status.has_value()) << "a Read() did not complete";
    ExpectConsistentDownload(Consumer::kChained, outcome, *range, expected);
    EXPECT_TRUE(outcome.on_first_payload_ran_on_producer);
    EXPECT_THAT(*outcome.status, StatusIs(StatusCode::kCancelled));
    // `cancel` runs synchronously inside `Notify()` during chunk 0's
    // `OnRead()`, so every later chunk is rejected.
    EXPECT_EQ(outcome.contents.size(), delivery.chunks.front().size());
  }
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

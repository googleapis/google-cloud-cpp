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
#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/hashing_options.h"
#include "google/cloud/storage/internal/async/read_payload_impl.h"
#include "google/cloud/storage/internal/async/reader_connection_resume.h"
#include "google/cloud/storage/internal/hash_function_impl.h"
#include "google/cloud/storage/internal/hash_validator_impl.h"
#include "google/cloud/storage/internal/hash_values.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/detect_sanitizers.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/rpc_metadata.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/storage/v2/storage.pb.h"
#include <gmock/gmock.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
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

using ::google::cloud::storage::AsyncReaderConnection;
using ::google::cloud::storage::ReadPayload;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AnyOf;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::IsEmpty;
using ::testing::Optional;
using ::testing::Pair;
using ::testing::Pointee;
using ::testing::UnorderedElementsAre;
using ::testing::UnorderedElementsAreArray;

using ReadResponse = AsyncReaderConnection::ReadResponse;
using OpenResult = StatusOr<std::unique_ptr<AsyncReaderConnection>>;

std::string_view constexpr kBucketName = "projects/_/buckets/test-bucket";
std::string_view constexpr kObjectName = "test-object";
std::string_view constexpr kConnectionIdHeader = "x-fake-connection-id";
std::string_view constexpr kGenerationTrailer = "x-fake-object-generation";
std::int64_t constexpr kObjectGeneration = 12345;
std::size_t constexpr kCompletionThreads = 2;
int constexpr kChunkCount = 16;
// Prime chunk lengths keep boundaries uneven across reconnects (sum = 1030).
std::array<std::size_t, kChunkCount> constexpr kChunkSizes = {
    17, 29, 43, 59, 71, 83, 97, 109, 31, 47, 61, 73, 89, 101, 53, 67};
// Long enough that only a genuine deadlock or lost wakeup trips it, even under
// a sanitizer.
auto constexpr kWatchdog = std::chrono::seconds(30);

#ifdef GOOGLE_CLOUD_CPP_HAVE_SANITIZER
int constexpr kSteadyIterations = 10;
// Divisible by 2 and 3 so every cancel sub-mode runs the same number of times.
int constexpr kCancelIterations = 12;
#else
int constexpr kSteadyIterations = 24;
int constexpr kCancelIterations = 18;
#endif

enum class CompletionMode {
  // Fake opens and reads complete through a background `CompletionQueue`.
  kCompletionQueue,
  // Non-held fake opens and reads complete synchronously on the caller thread,
  // exercising inline re-entrancy inside `promise::set_value()` and `.then()`.
  kInline,
};

std::ostream& operator<<(std::ostream& os, CompletionMode mode) {
  switch (mode) {
    case CompletionMode::kCompletionQueue:
      return os << "CompletionQueue";
    case CompletionMode::kInline:
      return os << "Inline";
  }
  return os << "Unknown";
}

enum class ConsumerMode {
  // Consumer blocks on each `Read()` future before issuing the next one.
  kBlocking,
  // Each `Read()` is issued from the `.then()` continuation of the previous
  // one, matching `AsyncReader` usage.
  kChained,
};

std::ostream& operator<<(std::ostream& os, ConsumerMode mode) {
  switch (mode) {
    case ConsumerMode::kBlocking:
      return os << "Blocking";
    case ConsumerMode::kChained:
      return os << "Chained";
  }
  return os << "Unknown";
}

enum class CancelPhase {
  kBeforeFirstRead,
  kDuringInitialOpen,
  kDuringActiveRead,
  kDuringTransientError,
  kDuringReconnectOpen,
  kAfterCompletion,
};

std::ostream& operator<<(std::ostream& os, CancelPhase phase) {
  switch (phase) {
    case CancelPhase::kBeforeFirstRead:
      return os << "BeforeFirstRead";
    case CancelPhase::kDuringInitialOpen:
      return os << "DuringInitialOpen";
    case CancelPhase::kDuringActiveRead:
      return os << "DuringActiveRead";
    case CancelPhase::kDuringTransientError:
      return os << "DuringTransientError";
    case CancelPhase::kDuringReconnectOpen:
      return os << "DuringReconnectOpen";
    case CancelPhase::kAfterCompletion:
      return os << "AfterCompletion";
  }
  return os << "Unknown";
}

enum class FailureMode {
  kPermanentInitialOpen,
  kPermanentReconnectOpen,
  kResumePolicyExhausted,
};

std::ostream& operator<<(std::ostream& os, FailureMode mode) {
  switch (mode) {
    case FailureMode::kPermanentInitialOpen:
      return os << "PermanentInitialOpen";
    case FailureMode::kPermanentReconnectOpen:
      return os << "PermanentReconnectOpen";
    case FailureMode::kResumePolicyExhausted:
      return os << "ResumePolicyExhausted";
  }
  return os << "Unknown";
}

enum class HeldOpenCancelBehavior {
  // Cancelling a held open fails it with `kCancelled`.
  kReturnCancelled,
  // Cancelling a held open still resolves it with a live connection, modeling
  // an RPC whose headers arrived as `Cancel()` raced with it so `OnResume()`
  // must cancel and drain the connection (and proving `mu_` is unlocked across
  // `open.cancel()`).
  kReturnConnection,
};

std::ostream& operator<<(std::ostream& os, HeldOpenCancelBehavior behavior) {
  switch (behavior) {
    case HeldOpenCancelBehavior::kReturnCancelled:
      return os << "ReturnCancelled";
    case HeldOpenCancelBehavior::kReturnConnection:
      return os << "ReturnConnection";
  }
  return os << "Unknown";
}

struct ObjectFixture {
  std::string contents;
  std::string crc32c;
  std::array<std::int64_t, kChunkCount> offsets{};
  std::int64_t size = 0;
};

ObjectFixture const& GetObjectFixture() {
  static ObjectFixture const kFixture = [] {
    ObjectFixture f;
    std::int64_t offset = 0;
    for (int i = 0; i != kChunkCount; ++i) {
      f.offsets[static_cast<std::size_t>(i)] = offset;
      offset += static_cast<std::int64_t>(kChunkSizes[i]);
    }
    f.size = offset;
    f.contents.resize(static_cast<std::size_t>(f.size));
    // Non-periodic byte sequence avoids accidental prefix collisions across
    // chunks if a reconnect skips or repeats bytes.
    for (std::size_t i = 0; i != f.contents.size(); ++i) {
      std::size_t const v = (i * 31 + (i / 29) * 17 + (i / 131)) % 26;
      f.contents[i] = static_cast<char>('a' + v);
    }
    f.crc32c = storage::ComputeCrc32cChecksum(f.contents);
    return f;
  }();
  return kFixture;
}

std::string ExpectedPrefix(int chunk_count) {
  if (chunk_count <= 0) return {};
  ObjectFixture const& fixture = GetObjectFixture();
  if (chunk_count >= kChunkCount) return fixture.contents;
  return fixture.contents.substr(
      0, static_cast<std::size_t>(
             fixture.offsets[static_cast<std::size_t>(chunk_count)]));
}

google::storage::v2::Object MakeObjectMetadata() {
  google::storage::v2::Object metadata;
  metadata.set_bucket(std::string(kBucketName));
  metadata.set_name(std::string(kObjectName));
  metadata.set_generation(kObjectGeneration);
  metadata.set_size(GetObjectFixture().size);
  return metadata;
}

// Spins until `done()` returns true. Returns false if `stopped()` returns true
// first or `timeout` expires. The loop takes no lock, so waiting adds no mutex
// happens-before edge between the threads under test.
template <typename Done, typename Stopped>
bool WaitUntil(Done const& done, Stopped const& stopped,
               std::chrono::milliseconds timeout) {
  auto const deadline = std::chrono::steady_clock::now() + timeout;
  while (!done()) {
    if (stopped()) return false;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    std::this_thread::yield();
  }
  return true;
}

bool WaitUntilTrue(std::atomic<bool> const& flag,
                   std::chrono::milliseconds timeout) {
  return WaitUntil([&flag] { return flag.load(std::memory_order_acquire); },
                   [] { return false; }, timeout);
}

bool WaitUntilTrueOrStop(std::atomic<bool> const& flag,
                         std::atomic<bool> const& stop,
                         std::chrono::milliseconds timeout) {
  return WaitUntil([&flag] { return flag.load(std::memory_order_acquire); },
                   [&stop] { return stop.load(std::memory_order_acquire); },
                   timeout);
}

// Lock-free two-thread rendezvous so racing threads enter their target calls
// together without introducing a mutex happens-before edge before the race.
struct Rendezvous {
  std::atomic<int> arrived{0};

  bool Arrive(std::atomic<bool> const& stop,
              std::chrono::milliseconds timeout) {
    arrived.fetch_add(1, std::memory_order_acq_rel);
    return WaitUntil(
        [this] { return arrived.load(std::memory_order_acquire) >= 2; },
        [&stop] { return stop.load(std::memory_order_acquire); }, timeout);
  }
};

std::optional<int> ParsePositiveInt(std::string_view text) {
  if (text.empty() || text.size() > 6) return std::nullopt;
  int value = 0;
  for (char ch : text) {
    if (ch < '0' || ch > '9') return std::nullopt;
    value = (value * 10) + (ch - '0');
  }
  if (value <= 0) return std::nullopt;
  return value;
}

struct FaultPlan {
  // 1-based open number -> error returned by `Open()`.
  std::vector<std::pair<int, Status>> open_failures;
  // 1-based connection id -> number of chunks delivered before returning
  // `TransientError()` (0 fails the connection's first `Read()`).
  std::vector<std::pair<int, int>> read_failures;
  // Optional object CRC32C advertised in metadata on every connection instead
  // of the fixture checksum (payload bytes stay unchanged).
  std::optional<std::string> crc32c_override;
  // Optional 1-based open number to hold pending until cancelled or released.
  std::optional<int> hold_open;
  HeldOpenCancelBehavior hold_open_cancel =
      HeldOpenCancelBehavior::kReturnCancelled;
  // Optional hook invoked synchronously inside `Open()` before the open future
  // is returned to `Reconnect()`, so tests can race `Cancel()` ahead of
  // `TrackPendingOpen()`.
  std::function<void(int open_id)> on_open_invoked;
  // Optional hook invoked synchronously at the start of
  // `FakeConnection::Cancel()`, so tests can call back into the connection
  // under test while it is cancelling the underlying connection.
  std::function<void()> on_connection_cancel;
  // Optional `{1-based connection id, 0-based chunk index}` to hold pending
  // until cancelled or released.
  std::optional<std::pair<int, int>> hold_read;
  // When true, `FakeConnection::Cancel()` does not complete a held read so
  // `ReleaseHeldRead()` can still deliver a planned `TransientError()` after
  // `Cancel()` has run, exercising `OnRead(error)` observing `cancelled_`.
  bool hold_read_ignores_cancel = false;
};

std::optional<Status> FindOpenFailure(FaultPlan const& plan, int open_id) {
  for (auto const& [id, status] : plan.open_failures) {
    if (id == open_id) return status;
  }
  return std::nullopt;
}

std::optional<int> FindReadFailure(FaultPlan const& plan, int connection_id) {
  for (auto const& [id, chunks_before_error] : plan.read_failures) {
    if (id == connection_id) return chunks_before_error;
  }
  return std::nullopt;
}

int ChunkIndexForOffset(std::int64_t offset) {
  ObjectFixture const& fixture = GetObjectFixture();
  if (offset == fixture.size) return kChunkCount;
  for (int i = 0; i != kChunkCount; ++i) {
    if (fixture.offsets[static_cast<std::size_t>(i)] == offset) return i;
  }
  return -1;
}

class FakeReadObjectService
    : public std::enable_shared_from_this<FakeReadObjectService> {
 public:
  // `cq` must be set in `CompletionMode::kCompletionQueue` and empty in
  // `kInline`, where nothing is scheduled.
  FakeReadObjectService(
      std::optional<CompletionQueue> cq, CompletionMode mode, FaultPlan plan,
      std::shared_ptr<storage::internal::HashFunction> hash_function)
      : cq_(std::move(cq)),
        mode_(mode),
        plan_(std::move(plan)),
        hash_function_(std::move(hash_function)) {
    // Without a queue `Schedule()` runs inline, which would silently turn a
    // `kCompletionQueue` test into an inline one.
    if (cq_.has_value() != (mode_ == CompletionMode::kCompletionQueue)) {
      violations_.emplace_back("completion queue does not match the mode");
    }
  }

  void ReleaseCompletionQueue() {
    std::optional<CompletionQueue> cq;
    {
      std::scoped_lock<std::mutex> lk(mu_);
      cq = std::move(cq_);
      cq_.reset();
    }
  }

  future<OpenResult> Open(storage::Generation generation,
                          std::int64_t received_bytes);

  bool WaitForHeldOpen(std::atomic<bool> const& stop,
                       std::chrono::milliseconds timeout) const {
    return WaitUntilTrueOrStop(held_open_reached_, stop, timeout);
  }

  bool WaitForHeldOpen(std::chrono::milliseconds timeout) const {
    return WaitUntilTrue(held_open_reached_, timeout);
  }

  bool WaitForHeldRead(std::atomic<bool> const& stop,
                       std::chrono::milliseconds timeout) const {
    return WaitUntilTrueOrStop(held_read_reached_, stop, timeout);
  }

  // Releases a held open with its planned result (connection or configured open
  // failure) if it has not already been completed by cancellation.
  void ReleaseHeldOpen();

  // Releases a held read with its next planned payload or status if it has not
  // already been completed by cancellation.
  void ReleaseHeldRead();

  // Ensures no held promise can remain unsatisfied after a test failure.
  void ReleaseAllHeld() {
    ReleaseHeldOpen();
    ReleaseHeldRead();
  }

  bool WaitForNoInFlightCallbacks(std::chrono::milliseconds timeout) const {
    return WaitUntil(
        [this] {
          return in_flight_callbacks_.load(std::memory_order_acquire) == 0;
        },
        [] { return false; }, timeout);
  }

  int OpenCount() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return open_count_;
  }

  int OpenCancelCount() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return open_cancel_count_;
  }

  std::vector<int> ConnectionsDrainedAfterCancel() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return drained_after_cancel_;
  }

  // Connection ids in the order `FakeConnection::Cancel()` was called.
  std::vector<int> ConnectionsCancelled() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return cancelled_connections_;
  }

  std::vector<std::string> ContractViolations() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return violations_;
  }

 private:
  struct ConnectionState;
  struct OpenState;
  class FakeConnection;

  template <typename Functor>
  void Schedule(Functor&& fn) {
    std::optional<CompletionQueue> cq;
    {
      std::scoped_lock<std::mutex> lk(mu_);
      cq = cq_;
    }
    // Always run the functor even after `ReleaseCompletionQueue()` so queued
    // promises are never abandoned under `-fno-exceptions`.
    if (!cq) return std::forward<Functor>(fn)();
    in_flight_callbacks_.fetch_add(1, std::memory_order_acq_rel);
    std::shared_ptr<FakeReadObjectService> self = shared_from_this();
    internal::RunAsyncOrInline(*cq, [self = std::move(self),
                                     fn = std::forward<Functor>(fn)]() mutable {
      struct DecrementGuard {
        std::atomic<int>& count;
        ~DecrementGuard() { count.fetch_sub(1, std::memory_order_release); }
      } guard{self->in_flight_callbacks_};
      std::move(fn)();
    });
  }

  void RecordViolation(std::string message) {
    std::scoped_lock<std::mutex> lk(mu_);
    RecordViolationLocked(std::move(message));
  }

  void RecordViolationLocked(std::string message) {
    violations_.push_back(std::move(message));
  }

  OpenResult MakeOpenResult(int connection_id, std::int64_t start_offset);
  void CompleteOpen(std::shared_ptr<OpenState> const& open_state,
                    bool from_cancel, bool invoke_inline);
  void DeliverPendingRead(std::shared_ptr<ConnectionState> const& state,
                          bool invoke_inline, bool ignore_cancel);
  ReadResponse BuildNextReadResultLocked(ConnectionState& state,
                                         bool ignore_cancel);

  mutable std::mutex mu_;
  std::optional<CompletionQueue> cq_;
  CompletionMode const mode_;
  FaultPlan const plan_;
  std::shared_ptr<storage::internal::HashFunction> const hash_function_;
  int open_count_ = 0;
  int open_cancel_count_ = 0;
  std::vector<int> drained_after_cancel_;
  std::vector<int> cancelled_connections_;
  std::int64_t current_offset_ = 0;
  std::shared_ptr<OpenState> held_open_;
  std::shared_ptr<ConnectionState> held_read_;
  std::atomic<bool> held_open_reached_{false};
  std::atomic<bool> held_read_reached_{false};
  std::atomic<int> in_flight_callbacks_{0};
  std::vector<std::string> violations_;
};

struct FakeReadObjectService::OpenState {
  int const open_id;
  std::int64_t const start_offset;
  std::mutex mu;
  std::optional<promise<OpenResult>> pending_promise;

  OpenState(int id, std::int64_t offset) : open_id(id), start_offset(offset) {}
};

struct FakeReadObjectService::ConnectionState {
  int const id;
  std::optional<int> const chunks_before_error;
  std::mutex mu;
  int next_chunk;
  int chunks_delivered = 0;
  bool read_pending = false;
  bool holding_read = false;
  bool finished = false;
  bool cancelled = false;
  std::optional<promise<ReadResponse>> pending_read;

  ConnectionState(int conn_id, int initial_chunk, std::optional<int> fail_after)
      : id(conn_id),
        chunks_before_error(fail_after),
        next_chunk(initial_chunk) {}
};

class FakeReadObjectService::FakeConnection : public AsyncReaderConnection {
 public:
  FakeConnection(std::shared_ptr<FakeReadObjectService> service,
                 std::shared_ptr<ConnectionState> state)
      : service_(std::move(service)), state_(std::move(state)) {}

  void Cancel() override {
    {
      std::scoped_lock<std::mutex> lk(service_->mu_);
      service_->cancelled_connections_.push_back(state_->id);
    }
    if (service_->plan_.on_connection_cancel) {
      service_->plan_.on_connection_cancel();
    }
    bool skip_delivery = false;
    {
      std::scoped_lock<std::mutex> lk(state_->mu);
      state_->cancelled = true;
      skip_delivery =
          service_->plan_.hold_read_ignores_cancel && state_->holding_read;
    }
    if (skip_delivery) return;
    service_->DeliverPendingRead(
        state_, /*invoke_inline=*/service_->mode_ == CompletionMode::kInline,
        /*ignore_cancel=*/false);
  }

  future<ReadResponse> Read() override {
    bool should_hold = false;
    {
      std::scoped_lock<std::mutex> lk(state_->mu);
      if (state_->read_pending) {
        service_->RecordViolation("concurrent Read() on connection " +
                                  std::to_string(state_->id));
      }
      if (state_->finished) {
        service_->RecordViolation(
            "Read() after terminal Status on connection " +
            std::to_string(state_->id));
      }
      state_->read_pending = true;
      if (!state_->cancelled && service_->plan_.hold_read.has_value() &&
          service_->plan_.hold_read->first == state_->id &&
          service_->plan_.hold_read->second == state_->next_chunk) {
        should_hold = true;
      }
    }

    if (should_hold) {
      promise<ReadResponse> p;
      future<ReadResponse> result = p.get_future();
      bool already_cancelled = false;
      {
        std::scoped_lock<std::mutex> lk(state_->mu);
        state_->pending_read = std::move(p);
        state_->holding_read = true;
        already_cancelled =
            state_->cancelled && !service_->plan_.hold_read_ignores_cancel;
      }
      if (already_cancelled) {
        service_->DeliverPendingRead(
            state_,
            /*invoke_inline=*/service_->mode_ == CompletionMode::kInline,
            /*ignore_cancel=*/false);
        return result;
      }
      {
        std::scoped_lock<std::mutex> lk(service_->mu_);
        service_->held_read_ = state_;
      }
      service_->held_read_reached_.store(true, std::memory_order_release);
      return result;
    }

    if (service_->mode_ == CompletionMode::kInline) {
      ReadResponse response;
      {
        std::scoped_lock<std::mutex> lk(state_->mu);
        state_->read_pending = false;
        response = service_->BuildNextReadResultLocked(*state_,
                                                       /*ignore_cancel=*/false);
      }
      return make_ready_future(std::move(response));
    }

    promise<ReadResponse> p;
    future<ReadResponse> result = p.get_future();
    {
      std::scoped_lock<std::mutex> lk(state_->mu);
      state_->pending_read = std::move(p);
    }
    std::shared_ptr<FakeReadObjectService> service = service_;
    std::shared_ptr<ConnectionState> state = state_;
    service_->Schedule(
        [service = std::move(service), state = std::move(state)]() {
          service->DeliverPendingRead(state, /*invoke_inline=*/true,
                                      /*ignore_cancel=*/false);
        });
    return result;
  }

  RpcMetadata GetRequestMetadata() override {
    return RpcMetadata{
        {{std::string(kConnectionIdHeader), std::to_string(state_->id)}},
        {{std::string(kGenerationTrailer), std::to_string(kObjectGeneration)}}};
  }

 private:
  std::shared_ptr<FakeReadObjectService> service_;
  std::shared_ptr<ConnectionState> state_;
};

OpenResult FakeReadObjectService::MakeOpenResult(int connection_id,
                                                 std::int64_t start_offset) {
  std::optional<Status> open_error = FindOpenFailure(plan_, connection_id);
  if (open_error.has_value()) return *open_error;
  int const start_chunk = ChunkIndexForOffset(start_offset);
  if (start_chunk < 0) {
    RecordViolation("resume offset " + std::to_string(start_offset) +
                    " did not match a chunk boundary");
    return internal::InvalidArgumentError("invalid resume offset",
                                          GCP_ERROR_INFO());
  }
  auto state = std::make_shared<ConnectionState>(
      connection_id, start_chunk, FindReadFailure(plan_, connection_id));
  return std::unique_ptr<AsyncReaderConnection>(
      std::make_unique<FakeConnection>(shared_from_this(), std::move(state)));
}

future<OpenResult> FakeReadObjectService::Open(storage::Generation generation,
                                               std::int64_t received_bytes) {
  int open_id = 0;
  std::int64_t start_offset = 0;
  {
    std::scoped_lock<std::mutex> lk(mu_);
    open_id = ++open_count_;
    if (received_bytes < 0) {
      RecordViolationLocked("negative received_bytes " +
                            std::to_string(received_bytes));
    } else {
      current_offset_ += received_bytes;
    }
    start_offset = current_offset_;
    if (start_offset > GetObjectFixture().size) {
      RecordViolationLocked("resume offset " + std::to_string(start_offset) +
                            " exceeded object size");
    }
    if (start_offset == 0) {
      if (generation.has_value()) {
        RecordViolationLocked("unexpected generation before metadata delivery");
      }
    } else if (generation.value_or(0) != kObjectGeneration) {
      RecordViolationLocked("missing or wrong generation on resume");
    }
  }

  if (plan_.on_open_invoked) plan_.on_open_invoked(open_id);

  bool const hold = plan_.hold_open.has_value() && *plan_.hold_open == open_id;
  if (!hold && mode_ == CompletionMode::kInline) {
    return make_ready_future(MakeOpenResult(open_id, start_offset));
  }

  auto open_state = std::make_shared<OpenState>(open_id, start_offset);
  // Capture `weak_ptr` so the promise cancel callback never forms a reference
  // cycle with `open_state->pending_promise`.
  std::weak_ptr<FakeReadObjectService> weak_service = shared_from_this();
  std::weak_ptr<OpenState> weak_open = open_state;
  promise<OpenResult> p([weak_service = std::move(weak_service),
                         weak_open = std::move(weak_open)] {
    std::shared_ptr<FakeReadObjectService> service = weak_service.lock();
    std::shared_ptr<OpenState> state = weak_open.lock();
    if (!service || !state) return;
    {
      std::scoped_lock<std::mutex> lk(service->mu_);
      ++service->open_cancel_count_;
    }
    service->CompleteOpen(
        state, /*from_cancel=*/true,
        /*invoke_inline=*/service->mode_ == CompletionMode::kInline);
  });
  future<OpenResult> result = p.get_future();
  {
    std::scoped_lock<std::mutex> lk(open_state->mu);
    open_state->pending_promise = std::move(p);
  }

  if (hold) {
    {
      std::scoped_lock<std::mutex> lk(mu_);
      held_open_ = open_state;
    }
    held_open_reached_.store(true, std::memory_order_release);
    return result;
  }

  std::shared_ptr<FakeReadObjectService> service = shared_from_this();
  Schedule([service = std::move(service), open_state = std::move(open_state)] {
    service->CompleteOpen(open_state, /*from_cancel=*/false,
                          /*invoke_inline=*/true);
  });
  return result;
}

void FakeReadObjectService::ReleaseHeldOpen() {
  std::shared_ptr<OpenState> open_state;
  {
    std::scoped_lock<std::mutex> lk(mu_);
    open_state = std::move(held_open_);
  }
  if (!open_state) return;
  CompleteOpen(open_state, /*from_cancel=*/false,
               /*invoke_inline=*/mode_ == CompletionMode::kInline);
}

void FakeReadObjectService::ReleaseHeldRead() {
  std::shared_ptr<ConnectionState> state;
  {
    std::scoped_lock<std::mutex> lk(mu_);
    state = std::move(held_read_);
  }
  if (!state) return;
  DeliverPendingRead(state, /*invoke_inline=*/mode_ == CompletionMode::kInline,
                     /*ignore_cancel=*/plan_.hold_read_ignores_cancel);
}

void FakeReadObjectService::CompleteOpen(
    std::shared_ptr<OpenState> const& open_state, bool from_cancel,
    bool invoke_inline) {
  std::optional<promise<OpenResult>> pending;
  {
    std::scoped_lock<std::mutex> lk(open_state->mu);
    if (!open_state->pending_promise.has_value()) return;
    pending = std::move(open_state->pending_promise);
    open_state->pending_promise.reset();
  }

  OpenResult outcome =
      (from_cancel &&
       plan_.hold_open_cancel == HeldOpenCancelBehavior::kReturnCancelled)
          ? OpenResult(
                internal::CancelledError("open cancelled", GCP_ERROR_INFO()))
          : MakeOpenResult(open_state->open_id, open_state->start_offset);

  if (invoke_inline) {
    pending->set_value(std::move(outcome));
    return;
  }
  Schedule([p = std::move(*pending), outcome = std::move(outcome)]() mutable {
    p.set_value(std::move(outcome));
  });
}

ReadResponse FakeReadObjectService::BuildNextReadResultLocked(
    ConnectionState& state, bool ignore_cancel) {
  if (!ignore_cancel && state.cancelled) {
    state.finished = true;
    // Record that this cancelled connection delivered a terminal `Read()`
    // status so held-open cancel tests can verify `OnResume()` drained it.
    std::scoped_lock<std::mutex> lk(mu_);
    drained_after_cancel_.push_back(state.id);
    return ReadResponse(
        internal::CancelledError("read cancelled", GCP_ERROR_INFO()));
  }
  if (state.chunks_before_error.has_value() &&
      state.chunks_delivered >= *state.chunks_before_error) {
    state.finished = true;
    return ReadResponse(TransientError());
  }
  if (state.next_chunk >= kChunkCount) {
    state.finished = true;
    return ReadResponse(Status{});
  }

  ObjectFixture const& fixture = GetObjectFixture();
  auto const chunk_idx = static_cast<std::size_t>(state.next_chunk);
  std::int64_t const chunk_offset = fixture.offsets[chunk_idx];
  std::size_t const chunk_size = kChunkSizes[chunk_idx];
  std::string data = fixture.contents.substr(
      static_cast<std::size_t>(chunk_offset), chunk_size);
  Status hash_status = hash_function_->Update(chunk_offset, data);
  if (!hash_status.ok()) {
    RecordViolation("HashFunction::Update failed: " + hash_status.message());
  }

  ReadPayload payload = ReadPayloadImpl::Make(std::move(data));
  payload.set_offset(chunk_offset);
  if (state.chunks_delivered == 0) {
    payload.set_metadata(MakeObjectMetadata());
    ReadPayloadImpl::SetObjectHashes(
        payload, storage::internal::HashValues{
                     plan_.crc32c_override.value_or(fixture.crc32c), {}});
  }
  ++state.next_chunk;
  ++state.chunks_delivered;
  return ReadResponse(std::move(payload));
}

void FakeReadObjectService::DeliverPendingRead(
    std::shared_ptr<ConnectionState> const& state, bool invoke_inline,
    bool ignore_cancel) {
  std::optional<promise<ReadResponse>> pending;
  ReadResponse response;
  {
    std::scoped_lock<std::mutex> lk(state->mu);
    if (!state->pending_read.has_value()) return;
    pending = std::move(state->pending_read);
    state->pending_read.reset();
    state->read_pending = false;
    state->holding_read = false;
    response = BuildNextReadResultLocked(*state, ignore_cancel);
  }

  if (invoke_inline) {
    pending->set_value(std::move(response));
    return;
  }
  Schedule([p = std::move(*pending), response = std::move(response)]() mutable {
    p.set_value(std::move(response));
  });
}

struct MetadataObservation {
  int polls = 0;
  bool saw_non_empty = false;
  int max_connection_id = 0;
  std::string violation;
};

void CheckObservedMetadata(RpcMetadata const& metadata,
                           int max_expected_connections,
                           MetadataObservation& obs) {
  ++obs.polls;
  if (metadata.headers.empty() && metadata.trailers.empty()) {
    if (obs.saw_non_empty && obs.violation.empty()) {
      obs.violation = "GetRequestMetadata() reverted to empty";
    }
    return;
  }
  obs.saw_non_empty = true;
  auto const header_it =
      metadata.headers.find(std::string(kConnectionIdHeader));
  auto const trailer_it =
      metadata.trailers.find(std::string(kGenerationTrailer));
  if (header_it == metadata.headers.end() ||
      trailer_it == metadata.trailers.end()) {
    if (obs.violation.empty()) obs.violation = "incomplete RpcMetadata";
    return;
  }
  if (trailer_it->second != std::to_string(kObjectGeneration) &&
      obs.violation.empty()) {
    obs.violation = "unexpected generation trailer: " + trailer_it->second;
  }
  std::optional<int> const conn_id = ParsePositiveInt(header_it->second);
  if (!conn_id.has_value() || *conn_id > max_expected_connections) {
    if (obs.violation.empty()) {
      obs.violation = "unexpected connection id header: " + header_it->second;
    }
    return;
  }
  if (*conn_id < obs.max_connection_id && obs.violation.empty()) {
    obs.violation = "connection id moved backwards from " +
                    std::to_string(obs.max_connection_id) + " to " +
                    std::to_string(*conn_id);
    return;
  }
  obs.max_connection_id = *conn_id;
}

MetadataObservation ObserveRequestMetadata(
    AsyncReaderConnectionResume& connection,
    std::atomic<bool>& observer_started, std::atomic<bool> const& stop,
    std::atomic<int>& max_observed_connection_id,
    int max_expected_connections) {
  MetadataObservation obs;
  bool notified_started = false;
  int last_published_id = 0;
  for (;;) {
    // Read `stop` before polling so a final snapshot is always taken after the
    // download finishes, even if the observer was descheduled during `kInline`.
    bool const stopping = stop.load(std::memory_order_acquire);
    CheckObservedMetadata(connection.GetRequestMetadata(),
                          max_expected_connections, obs);
    if (obs.max_connection_id > last_published_id) {
      last_published_id = obs.max_connection_id;
      max_observed_connection_id.store(last_published_id,
                                       std::memory_order_release);
    }
    if (!notified_started) {
      // Signal only after the first poll completes so `WaitUntilStarted()`
      // proves the observer has entered `GetRequestMetadata()`.
      notified_started = true;
      observer_started.store(true, std::memory_order_release);
    }
    if (stopping) break;
    std::this_thread::yield();
  }
  return obs;
}

class MetadataObserverGuard {
 public:
  MetadataObserverGuard(AsyncReaderConnectionResume& connection,
                        int max_expected_connections)
      : thread_([this, &connection, max_expected_connections] {
          obs_ = ObserveRequestMetadata(connection, started_, stop_,
                                        max_observed_connection_id_,
                                        max_expected_connections);
        }) {}

  ~MetadataObserverGuard() { StopAndJoin(); }

  MetadataObserverGuard(MetadataObserverGuard const&) = delete;
  MetadataObserverGuard& operator=(MetadataObserverGuard const&) = delete;

  bool WaitUntilStarted(std::chrono::milliseconds timeout) {
    return WaitUntilTrue(started_, timeout);
  }

  bool WaitForConnectionId(int expected_id, std::atomic<bool> const& stop,
                           std::chrono::milliseconds timeout) const {
    return WaitUntil(
        [this, expected_id] {
          return max_observed_connection_id_.load(std::memory_order_acquire) >=
                 expected_id;
        },
        [this, &stop] {
          return stop.load(std::memory_order_acquire) ||
                 stop_.load(std::memory_order_acquire);
        },
        timeout);
  }

  MetadataObservation const& StopAndJoin() {
    stop_.store(true, std::memory_order_release);
    if (thread_.joinable()) thread_.join();
    return obs_;
  }

 private:
  std::atomic<bool> started_{false};
  std::atomic<bool> stop_{false};
  std::atomic<int> max_observed_connection_id_{0};
  MetadataObservation obs_;
  std::thread thread_;
};

struct DrainOutcome {
  std::string contents;
  std::optional<Status> status;
  int payloads = 0;
  bool ran_off_caller_thread = false;
};

void AppendPayload(ReadPayload const& payload, std::string& out) {
  for (std::string_view piece : payload.contents()) {
    out.append(piece.data(), piece.size());
  }
}

struct DrainHooks {
  std::function<void(int payload_index)> on_payload;
  std::atomic<bool>* first_read_returned = nullptr;
  // Invoked once on the caller thread right after the first `Read()`
  // continuation is attached in `ConsumerMode::kChained`.
  std::function<void()> after_first_then;
};

DrainOutcome DrainBlocking(
    std::shared_ptr<AsyncReaderConnectionResume> const& connection,
    DrainHooks const& hooks) {
  DrainOutcome outcome;
  bool notified_first_read = false;
  for (;;) {
    future<ReadResponse> pending = connection->Read();
    if (!notified_first_read && hooks.first_read_returned != nullptr) {
      notified_first_read = true;
      hooks.first_read_returned->store(true, std::memory_order_release);
    }
    if (pending.wait_for(kWatchdog) != std::future_status::ready) {
      return outcome;
    }
    ReadResponse response = pending.get();
    if (auto* status = std::get_if<Status>(&response)) {
      outcome.status = std::move(*status);
      return outcome;
    }
    ReadPayload const& payload = std::get<ReadPayload>(response);
    AppendPayload(payload, outcome.contents);
    int const idx = outcome.payloads++;
    if (hooks.on_payload) hooks.on_payload(idx);
  }
}

struct ChainedDrainState {
  std::weak_ptr<AsyncReaderConnectionResume> connection;
  std::thread::id caller_thread;
  std::function<void(int payload_index)> on_payload;
  std::atomic<bool>* first_read_returned = nullptr;
  std::function<void()> after_first_then;
  bool notified_first_read = false;
  DrainOutcome outcome;
  promise<void> done;
};

void DrainChainedStep(std::shared_ptr<ChainedDrainState> state) {
  std::shared_ptr<AsyncReaderConnectionResume> connection =
      state->connection.lock();
  if (!connection) {
    state->done.set_value();
    return;
  }
  future<ReadResponse> next = connection->Read();
  if (!state->notified_first_read && state->first_read_returned != nullptr) {
    state->notified_first_read = true;
    state->first_read_returned->store(true, std::memory_order_release);
  }
  std::function<void()> after_first_then =
      std::exchange(state->after_first_then, {});
  next.then([state = std::move(state)](future<ReadResponse> f) mutable {
    // Check lifetime before `f.get()` so an abandoned promise during watchdog
    // teardown does not invoke `ThrowDelegate()` under `-fno-exceptions`.
    std::shared_ptr<AsyncReaderConnectionResume> connection =
        state->connection.lock();
    if (!connection) return;
    if (std::this_thread::get_id() != state->caller_thread) {
      state->outcome.ran_off_caller_thread = true;
    }
    ReadResponse response = f.get();
    if (auto* status = std::get_if<Status>(&response)) {
      // The payload branch re-enters through the next `Read()`. Re-enter here
      // too, so a regression that delivers a terminal status while holding
      // `mu_` deadlocks here.
      connection->GetRequestMetadata();
      state->outcome.status = std::move(*status);
      state->done.set_value();
      return;
    }
    ReadPayload const& payload = std::get<ReadPayload>(response);
    AppendPayload(payload, state->outcome.contents);
    int const idx = state->outcome.payloads++;
    if (state->on_payload) state->on_payload(idx);
    DrainChainedStep(std::move(state));
  });
  if (after_first_then) after_first_then();
}

DrainOutcome DrainChained(
    std::shared_ptr<AsyncReaderConnectionResume> const& connection,
    DrainHooks hooks) {
  auto state = std::make_shared<ChainedDrainState>();
  state->connection = connection;
  state->caller_thread = std::this_thread::get_id();
  state->on_payload = std::move(hooks.on_payload);
  state->first_read_returned = hooks.first_read_returned;
  state->after_first_then = std::move(hooks.after_first_then);
  future<void> done = state->done.get_future();
  DrainChainedStep(state);
  if (done.wait_for(kWatchdog) != std::future_status::ready) {
    return DrainOutcome{};
  }
  done.get();
  return std::move(state->outcome);
}

DrainOutcome Drain(
    ConsumerMode consumer_mode,
    std::shared_ptr<AsyncReaderConnectionResume> const& connection,
    DrainHooks hooks) {
  switch (consumer_mode) {
    case ConsumerMode::kBlocking:
      return DrainBlocking(connection, hooks);
    case ConsumerMode::kChained:
      return DrainChained(connection, std::move(hooks));
  }
  return DrainOutcome{};
}

// Background threads for `CompletionMode::kCompletionQueue`. In `kInline` the
// fake never schedules work, so no queue and no thread is created.
class CompletionThreads {
 public:
  explicit CompletionThreads(CompletionMode mode) {
    if (mode == CompletionMode::kCompletionQueue) {
      threads_.emplace(kCompletionThreads);
    }
  }

  std::optional<CompletionQueue> cq() const {
    if (!threads_.has_value()) return std::nullopt;
    return threads_->cq();
  }

  void Shutdown() {
    if (threads_.has_value()) threads_->Shutdown();
  }

 private:
  std::optional<internal::AutomaticallyCreatedBackgroundThreads> threads_;
};

struct ResumeHarness {
  std::shared_ptr<FakeReadObjectService> service;
  std::shared_ptr<AsyncReaderConnectionResume> connection;

  // Reads the whole object.
  ResumeHarness(std::optional<CompletionQueue> cq, CompletionMode mode,
                FaultPlan plan,
                std::unique_ptr<storage::ResumePolicy> resume_policy)
      : ResumeHarness(std::move(cq), mode, std::move(plan),
                      std::move(resume_policy),
                      /*requested_length=*/std::nullopt) {}

  ResumeHarness(std::optional<CompletionQueue> cq, CompletionMode mode,
                FaultPlan plan,
                std::unique_ptr<storage::ResumePolicy> resume_policy,
                std::optional<std::int64_t> requested_length) {
    auto hash_function =
        std::make_shared<storage::internal::Crc32cHashFunction>();
    auto hash_validator =
        std::make_unique<storage::internal::Crc32cHashValidator>();
    service = std::make_shared<FakeReadObjectService>(
        std::move(cq), mode, std::move(plan), hash_function);
    std::shared_ptr<FakeReadObjectService> factory_service = service;
    AsyncReaderConnectionFactory factory =
        [factory_service = std::move(factory_service)](
            storage::Generation generation, std::int64_t received_bytes) {
          return factory_service->Open(std::move(generation), received_bytes);
        };
    connection = std::make_shared<AsyncReaderConnectionResume>(
        std::move(resume_policy), std::move(hash_function),
        std::move(hash_validator), std::move(factory), requested_length,
        std::string(kBucketName), std::string(kObjectName));
  }

  ~ResumeHarness() {
    if (service) service->ReleaseAllHeld();
  }

  void FinishAndVerifyClean() {
    service->ReleaseAllHeld();
    EXPECT_TRUE(service->WaitForNoInFlightCallbacks(kWatchdog));
    service->ReleaseCompletionQueue();
    EXPECT_THAT(service->ContractViolations(), IsEmpty());
  }
};

class AsyncReaderConnectionResumeMultiThreadedTest
    : public ::testing::TestWithParam<
          std::tuple<CompletionMode, ConsumerMode>> {};

/// @test Verify concurrent `Read()` and `GetRequestMetadata()` deliver exact
/// full-object bytes and CRC32C validation with no faults.
TEST_P(AsyncReaderConnectionResumeMultiThreadedTest,
       DownloadCompletesWithExactDataAndMetadata) {
  auto const [completion_mode, consumer_mode] = GetParam();
  ObjectFixture const& fixture = GetObjectFixture();
  CompletionThreads bg(completion_mode);
  bool saw_off_caller_callback = false;

  for (int iter = 0; iter != kSteadyIterations; ++iter) {
    bool const controlled_chained_open =
        iter == 0 && consumer_mode == ConsumerMode::kChained;
    FaultPlan plan;
    if (controlled_chained_open) plan.hold_open = 1;
    ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                          storage::LimitedErrorCountResumePolicy(3)());

    MetadataObserverGuard observer(*harness.connection,
                                   /*max_expected_connections=*/1);
    ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

    DrainHooks hooks;
    if (controlled_chained_open) {
      // Release open 1 on the caller thread only after `.then()` attaches so
      // `kCompletionQueue` deterministically runs the continuation on a
      // background thread instead of inline from an already-ready future, while
      // `kInline` stays on the caller thread.
      hooks.after_first_then = [service = harness.service] {
        service->ReleaseHeldOpen();
      };
    }
    DrainOutcome outcome =
        Drain(consumer_mode, harness.connection, std::move(hooks));
    MetadataObservation const& obs = observer.StopAndJoin();

    if (!outcome.status.has_value()) harness.connection->Cancel();
    harness.FinishAndVerifyClean();

    ASSERT_THAT(outcome.status, Optional(IsOk())) << "iteration " << iter;
    EXPECT_EQ(outcome.contents, fixture.contents) << "iteration " << iter;
    EXPECT_EQ(outcome.payloads, kChunkCount) << "iteration " << iter;
    EXPECT_EQ(harness.service->OpenCount(), 1) << "iteration " << iter;
    EXPECT_GT(obs.polls, 0);
    EXPECT_TRUE(obs.saw_non_empty) << "iteration " << iter;
    EXPECT_EQ(obs.max_connection_id, 1) << "iteration " << iter;
    EXPECT_THAT(obs.violation, IsEmpty());

    RpcMetadata const final_meta = harness.connection->GetRequestMetadata();
    EXPECT_THAT(
        final_meta.headers,
        UnorderedElementsAre(Pair(std::string(kConnectionIdHeader), "1")));
    EXPECT_THAT(final_meta.trailers,
                UnorderedElementsAre(Pair(std::string(kGenerationTrailer),
                                          std::to_string(kObjectGeneration))));
    if (controlled_chained_open) {
      EXPECT_EQ(outcome.ran_off_caller_thread,
                completion_mode == CompletionMode::kCompletionQueue);
    }
    saw_off_caller_callback =
        saw_off_caller_callback || outcome.ran_off_caller_thread;
  }
  bg.Shutdown();

  if (consumer_mode == ConsumerMode::kChained) {
    EXPECT_EQ(saw_off_caller_callback,
              completion_mode == CompletionMode::kCompletionQueue);
  }
}

/// @test Verify concurrent `Read()`, transient errors across multiple
/// reconnects, and `GetRequestMetadata()` polling deliver exact bytes and pass
/// end-to-end CRC32C validation.
TEST_P(AsyncReaderConnectionResumeMultiThreadedTest,
       ReconnectsAcrossTransientErrorsAndDeliversExactData) {
  auto const [completion_mode, consumer_mode] = GetParam();
  ObjectFixture const& fixture = GetObjectFixture();
  CompletionThreads bg(completion_mode);

  for (int iter = 0; iter != kSteadyIterations; ++iter) {
    FaultPlan plan;
    int expected_opens = 0;
    if (iter % 2 == 0) {
      // Fail before metadata delivery (0 chunks), then mid-download twice.
      plan.read_failures = {{1, 0}, {2, 3}, {3, 5}};
      expected_opens = 4;
    } else {
      // Include back-to-back zero-byte failure on connection 2 so `open_id_`
      // advances across consecutive reconnects.
      plan.read_failures = {{1, 2}, {2, 0}, {3, 6}, {4, 4}};
      expected_opens = 5;
    }

    ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                          storage::LimitedErrorCountResumePolicy(6)());

    MetadataObserverGuard observer(*harness.connection, expected_opens);
    ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

    DrainOutcome outcome = Drain(consumer_mode, harness.connection, {});
    MetadataObservation const& obs = observer.StopAndJoin();

    if (!outcome.status.has_value()) harness.connection->Cancel();
    harness.FinishAndVerifyClean();

    ASSERT_THAT(outcome.status, Optional(IsOk())) << "iteration " << iter;
    EXPECT_EQ(outcome.contents, fixture.contents) << "iteration " << iter;
    EXPECT_EQ(outcome.payloads, kChunkCount) << "iteration " << iter;
    EXPECT_EQ(harness.service->OpenCount(), expected_opens)
        << "iteration " << iter;
    EXPECT_GT(obs.polls, 0);
    EXPECT_TRUE(obs.saw_non_empty) << "iteration " << iter;
    EXPECT_EQ(obs.max_connection_id, expected_opens) << "iteration " << iter;
    EXPECT_THAT(obs.violation, IsEmpty());

    RpcMetadata const final_meta = harness.connection->GetRequestMetadata();
    EXPECT_THAT(final_meta.headers,
                UnorderedElementsAre(Pair(std::string(kConnectionIdHeader),
                                          std::to_string(expected_opens))));
  }
  bg.Shutdown();
}

/// @test Verify `GetRequestMetadata()` observes connection 1 before a reconnect
/// open completes and connection 2 while connection 2 is actively reading.
TEST_P(AsyncReaderConnectionResumeMultiThreadedTest,
       MetadataObserverSeesConnectionTransitionAcrossReconnect) {
  auto const [completion_mode, consumer_mode] = GetParam();
  ObjectFixture const& fixture = GetObjectFixture();
  FaultPlan plan;
  plan.read_failures = {{1, 3}};
  plan.hold_open = 2;
  plan.hold_read = std::make_pair(2, 4);

  CompletionThreads bg(completion_mode);
  ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                        storage::LimitedErrorCountResumePolicy(3)());
  MetadataObserverGuard observer(*harness.connection,
                                 /*max_expected_connections=*/2);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  std::atomic<bool> stop_coordinator{false};
  bool saw_conn1_before_reconnect = false;
  bool saw_conn2_during_read = false;
  std::thread coordinator([&] {
    if (!harness.service->WaitForHeldOpen(stop_coordinator, kWatchdog)) return;
    saw_conn1_before_reconnect =
        observer.WaitForConnectionId(1, stop_coordinator, kWatchdog);
    if (!saw_conn1_before_reconnect) return;
    harness.service->ReleaseHeldOpen();
    if (!harness.service->WaitForHeldRead(stop_coordinator, kWatchdog)) return;
    saw_conn2_during_read =
        observer.WaitForConnectionId(2, stop_coordinator, kWatchdog);
    if (!saw_conn2_during_read) return;
    harness.service->ReleaseHeldRead();
  });

  DrainOutcome outcome = Drain(consumer_mode, harness.connection, {});
  stop_coordinator.store(true, std::memory_order_release);
  coordinator.join();
  MetadataObservation const& obs = observer.StopAndJoin();
  if (!outcome.status.has_value()) harness.connection->Cancel();
  harness.FinishAndVerifyClean();
  bg.Shutdown();

  EXPECT_TRUE(saw_conn1_before_reconnect);
  EXPECT_TRUE(saw_conn2_during_read);
  ASSERT_THAT(outcome.status, Optional(IsOk()));
  EXPECT_EQ(outcome.contents, fixture.contents);
  EXPECT_EQ(outcome.payloads, kChunkCount);
  EXPECT_EQ(harness.service->OpenCount(), 2);
  EXPECT_EQ(obs.max_connection_id, 2);
  EXPECT_THAT(obs.violation, IsEmpty());
}

/// @test Verify a resumed download delivers all bytes and fails at EOF with
/// `kInvalidArgument` when the advertised object CRC32C mismatches the data,
/// while `GetRequestMetadata()` polls concurrently.
TEST_P(AsyncReaderConnectionResumeMultiThreadedTest,
       ChecksumMismatchAfterReconnectReturnsInvalidArgument) {
  auto const [completion_mode, consumer_mode] = GetParam();
  ObjectFixture const& fixture = GetObjectFixture();
  FaultPlan plan;
  plan.read_failures = {{1, 3}};
  plan.crc32c_override = storage::ComputeCrc32cChecksum("different object");
  ASSERT_NE(*plan.crc32c_override, fixture.crc32c);

  CompletionThreads bg(completion_mode);
  ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                        storage::LimitedErrorCountResumePolicy(1)());
  MetadataObserverGuard observer(*harness.connection,
                                 /*max_expected_connections=*/2);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  DrainOutcome outcome = Drain(consumer_mode, harness.connection, {});
  MetadataObservation const& obs = observer.StopAndJoin();
  if (!outcome.status.has_value()) harness.connection->Cancel();
  harness.FinishAndVerifyClean();
  bg.Shutdown();

  EXPECT_EQ(harness.service->OpenCount(), 2);
  EXPECT_EQ(obs.max_connection_id, 2);
  EXPECT_THAT(obs.violation, IsEmpty());
  EXPECT_EQ(outcome.contents, fixture.contents);
  EXPECT_THAT(outcome.status,
              Optional(StatusIs(StatusCode::kInvalidArgument,
                                HasSubstr("mismatched checksums"))));
}

/// @test Verify a bounded read that reconnects counts the bytes delivered by
/// every connection: once the requested length has arrived, a transient error
/// ends the download with OK instead of opening another connection.
TEST_P(AsyncReaderConnectionResumeMultiThreadedTest,
       BoundedReadCompletesAcrossReconnectWithoutExtraOpen) {
  auto const [completion_mode, consumer_mode] = GetParam();
  int constexpr kRequestedChunks = 6;
  std::string const expected = ExpectedPrefix(kRequestedChunks);
  FaultPlan plan;
  // Each connection delivers 3 chunks and then fails, so neither connection
  // alone reaches the requested length.
  plan.read_failures = {{1, 3}, {2, 3}};

  CompletionThreads bg(completion_mode);
  ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                        storage::LimitedErrorCountResumePolicy(3)(),
                        static_cast<std::int64_t>(expected.size()));
  MetadataObserverGuard observer(*harness.connection,
                                 /*max_expected_connections=*/2);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  DrainOutcome outcome = Drain(consumer_mode, harness.connection, {});
  MetadataObservation const& obs = observer.StopAndJoin();
  if (!outcome.status.has_value()) harness.connection->Cancel();
  harness.FinishAndVerifyClean();
  bg.Shutdown();

  ASSERT_THAT(outcome.status, Optional(IsOk()));
  EXPECT_EQ(outcome.payloads, kRequestedChunks);
  EXPECT_EQ(outcome.contents, expected);
  EXPECT_EQ(harness.service->OpenCount(), 2);
  EXPECT_EQ(obs.max_connection_id, 2);
  EXPECT_THAT(obs.violation, IsEmpty());
}

INSTANTIATE_TEST_SUITE_P(
    AllModes, AsyncReaderConnectionResumeMultiThreadedTest,
    ::testing::Combine(::testing::Values(CompletionMode::kCompletionQueue,
                                         CompletionMode::kInline),
                       ::testing::Values(ConsumerMode::kBlocking,
                                         ConsumerMode::kChained)),
    [](auto const& info) {
      return ::testing::PrintToString(std::get<0>(info.param)) + "_" +
             ::testing::PrintToString(std::get<1>(info.param));
    });

class AsyncReaderConnectionResumeCancelTest
    : public ::testing::TestWithParam<
          std::tuple<CompletionMode, ConsumerMode, CancelPhase>> {};

void RunBeforeFirstReadCancel(std::optional<CompletionQueue> const& cq,
                              CompletionMode completion_mode,
                              ConsumerMode consumer_mode, int iter) {
  ObjectFixture const& fixture = GetObjectFixture();
  ResumeHarness harness(cq, completion_mode, FaultPlan{},
                        storage::LimitedErrorCountResumePolicy(3)());

  MetadataObserverGuard observer(*harness.connection,
                                 /*max_expected_connections=*/1);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  // Even iterations cancel deterministically before `Read()` starts (proving
  // the factory is never called). Odd iterations race `Cancel()` directly
  // against the first `Read()` at a lock-free rendezvous, where no underlying
  // connection exists yet to mask missing `mu_` synchronization on
  // `cancelled_`.
  bool const race_first_read = (iter % 2 == 1);
  DrainOutcome outcome;
  if (!race_first_read) {
    std::thread canceller([&] { harness.connection->Cancel(); });
    canceller.join();
    outcome = Drain(consumer_mode, harness.connection, {});
  } else {
    Rendezvous race;
    std::atomic<bool> stop_helpers{false};
    std::thread canceller([&] {
      if (!race.Arrive(stop_helpers, kWatchdog)) return;
      harness.connection->Cancel();
    });
    if (race.Arrive(stop_helpers, kWatchdog)) {
      outcome = Drain(consumer_mode, harness.connection, {});
    }
    stop_helpers.store(true, std::memory_order_release);
    canceller.join();
  }
  MetadataObservation const& obs = observer.StopAndJoin();
  if (!outcome.status.has_value()) harness.connection->Cancel();
  harness.FinishAndVerifyClean();

  ASSERT_TRUE(outcome.status.has_value()) << "iteration " << iter;
  EXPECT_EQ(fixture.contents.substr(0, outcome.contents.size()),
            outcome.contents)
      << "iteration " << iter;
  if (!race_first_read) {
    EXPECT_THAT(*outcome.status, StatusIs(StatusCode::kCancelled))
        << "iteration " << iter;
    EXPECT_THAT(outcome.contents, IsEmpty()) << "iteration " << iter;
    EXPECT_EQ(harness.service->OpenCount(), 0) << "iteration " << iter;
    EXPECT_FALSE(obs.saw_non_empty);
  } else if (outcome.status->ok()) {
    EXPECT_EQ(outcome.contents, fixture.contents) << "iteration " << iter;
    EXPECT_EQ(harness.service->OpenCount(), 1) << "iteration " << iter;
  } else {
    EXPECT_THAT(*outcome.status, StatusIs(StatusCode::kCancelled))
        << "iteration " << iter;
    EXPECT_LE(harness.service->OpenCount(), 1) << "iteration " << iter;
  }
  EXPECT_GT(obs.polls, 0);
  EXPECT_THAT(obs.violation, IsEmpty());
}

void VerifyHeldOpenCancelOutcome(DrainOutcome const& outcome,
                                 FakeReadObjectService const& service,
                                 MetadataObservation const& obs,
                                 int target_open, bool race_release,
                                 bool cancel_returns_connection) {
  ObjectFixture const& fixture = GetObjectFixture();
  ASSERT_TRUE(outcome.status.has_value());
  EXPECT_EQ(service.OpenCount(), target_open);
  if (outcome.status->ok()) {
    EXPECT_TRUE(race_release);
    EXPECT_EQ(outcome.contents, fixture.contents);
  } else {
    EXPECT_THAT(*outcome.status, StatusIs(StatusCode::kCancelled));
  }
  if (!race_release) {
    int const expected_payloads = target_open == 2 ? 3 : 0;
    EXPECT_EQ(outcome.payloads, expected_payloads);
    EXPECT_EQ(outcome.contents, ExpectedPrefix(expected_payloads));
    EXPECT_EQ(service.OpenCancelCount(), 1);
    if (cancel_returns_connection) {
      EXPECT_THAT(service.ConnectionsDrainedAfterCancel(),
                  ElementsAre(target_open));
    } else {
      EXPECT_THAT(service.ConnectionsDrainedAfterCancel(), IsEmpty());
    }
    // Shows the re-entrant cancel hook ran at each expected call site:
    // `State::Cancel()` cancels the failed connection 1 of a reconnect, and
    // `OnResume()` cancels a connection returned by the cancelled open, in
    // either order.
    std::vector<int> expected_cancelled;
    if (target_open == 2) expected_cancelled.push_back(1);
    if (cancel_returns_connection) expected_cancelled.push_back(target_open);
    EXPECT_THAT(service.ConnectionsCancelled(),
                UnorderedElementsAreArray(expected_cancelled));
  } else {
    EXPECT_EQ(fixture.contents.substr(0, outcome.contents.size()),
              outcome.contents);
  }
  EXPECT_GT(obs.polls, 0);
  EXPECT_THAT(obs.violation, IsEmpty());
}

// Returns a `FaultPlan::on_connection_cancel` hook that calls back into the
// connection under test. `GetRequestMetadata()` acquires `mu_`, so the hook
// deadlocks if the caller of `impl->Cancel()` still holds that mutex.
std::function<void()> ReenterOnConnectionCancel(
    std::shared_ptr<std::weak_ptr<AsyncReaderConnectionResume>> connection) {
  return [connection = std::move(connection)] {
    if (std::shared_ptr<AsyncReaderConnectionResume> conn =
            connection->lock()) {
      conn->GetRequestMetadata();
    }
  };
}

void RunHeldOpenCancel(std::optional<CompletionQueue> const& cq,
                       CompletionMode completion_mode,
                       ConsumerMode consumer_mode, bool reconnect_open,
                       int iter) {
  FaultPlan plan;
  int const target_open = reconnect_open ? 2 : 1;
  plan.hold_open = target_open;
  if (reconnect_open) plan.read_failures = {{1, 3}};

  // Rotate through three cancel/open interleavings:
  //   0: Cancel aborts held open (`kCancelled`).
  //   1: Cancel races against `ReleaseHeldOpen()` at a lock-free rendezvous.
  //   2: Cancel triggers open completion with a live connection so `OnResume()`
  //      must unlock, cancel, and drain it.
  bool const race_release = (iter % 3 == 1);
  bool const cancel_returns_connection = (iter % 3 == 2);
  if (cancel_returns_connection) {
    plan.hold_open_cancel = HeldOpenCancelBehavior::kReturnConnection;
  }
  // The connection under test cancels an underlying connection in two places:
  // `State::Cancel()` (the failed connection of a reconnect) and `OnResume()`
  // (a connection returned by the cancelled open). Both must release `mu_`
  // first.
  auto weak_connection =
      std::make_shared<std::weak_ptr<AsyncReaderConnectionResume>>();
  plan.on_connection_cancel = ReenterOnConnectionCancel(weak_connection);

  ResumeHarness harness(cq, completion_mode, std::move(plan),
                        storage::LimitedErrorCountResumePolicy(3)());
  *weak_connection = harness.connection;

  MetadataObserverGuard observer(*harness.connection, target_open);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  Rendezvous race;
  std::atomic<bool> release_ready{false};
  std::atomic<bool> stop_helpers{false};
  std::atomic<bool> first_read_returned{false};
  // For non-racing initial opens, wait until `Read()` returns so
  // `TrackPendingOpen()` has stored `pending_open_` before `Cancel()` runs,
  // ensuring `State::Cancel()` itself cancels the open (and releases `mu_`).
  bool const wait_for_tracked_open = !reconnect_open && !race_release;
  std::thread releaser;
  if (race_release) {
    releaser = std::thread([&] {
      if (!WaitUntilTrueOrStop(release_ready, stop_helpers, kWatchdog)) return;
      if (!race.Arrive(stop_helpers, kWatchdog)) return;
      harness.service->ReleaseHeldOpen();
    });
  }

  std::thread canceller([&] {
    if (!harness.service->WaitForHeldOpen(stop_helpers, kWatchdog)) return;
    if (wait_for_tracked_open &&
        !WaitUntilTrueOrStop(first_read_returned, stop_helpers, kWatchdog)) {
      return;
    }
    if (race_release) {
      release_ready.store(true, std::memory_order_release);
      if (!race.Arrive(stop_helpers, kWatchdog)) return;
    }
    harness.connection->Cancel();
  });

  DrainOutcome outcome =
      Drain(consumer_mode, harness.connection,
            DrainHooks{/*on_payload=*/{},
                       wait_for_tracked_open ? &first_read_returned : nullptr,
                       /*after_first_then=*/{}});
  stop_helpers.store(true, std::memory_order_release);
  canceller.join();
  if (releaser.joinable()) releaser.join();
  MetadataObservation const& obs = observer.StopAndJoin();

  if (!outcome.status.has_value()) harness.connection->Cancel();
  harness.FinishAndVerifyClean();

  SCOPED_TRACE("iteration " + std::to_string(iter));
  VerifyHeldOpenCancelOutcome(outcome, *harness.service, obs, target_open,
                              race_release, cancel_returns_connection);
}

void RunActiveReadCancel(std::optional<CompletionQueue> const& cq,
                         CompletionMode completion_mode,
                         ConsumerMode consumer_mode, int iter) {
  ObjectFixture const& fixture = GetObjectFixture();
  FaultPlan plan;
  plan.hold_read = std::make_pair(1, 4);
  bool const race_release = (iter % 2 == 1);

  ResumeHarness harness(cq, completion_mode, std::move(plan),
                        storage::LimitedErrorCountResumePolicy(3)());

  MetadataObserverGuard observer(*harness.connection,
                                 /*max_expected_connections=*/1);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  Rendezvous race;
  std::atomic<bool> release_ready{false};
  std::atomic<bool> stop_helpers{false};
  std::thread releaser;
  if (race_release) {
    releaser = std::thread([&] {
      if (!WaitUntilTrueOrStop(release_ready, stop_helpers, kWatchdog)) return;
      if (!race.Arrive(stop_helpers, kWatchdog)) return;
      harness.service->ReleaseHeldRead();
    });
  }

  std::thread canceller([&] {
    if (!harness.service->WaitForHeldRead(stop_helpers, kWatchdog)) return;
    if (race_release) {
      release_ready.store(true, std::memory_order_release);
      if (!race.Arrive(stop_helpers, kWatchdog)) return;
    }
    harness.connection->Cancel();
  });

  DrainOutcome outcome = Drain(consumer_mode, harness.connection, {});
  stop_helpers.store(true, std::memory_order_release);
  canceller.join();
  if (releaser.joinable()) releaser.join();
  MetadataObservation const& obs = observer.StopAndJoin();

  if (!outcome.status.has_value()) harness.connection->Cancel();
  harness.FinishAndVerifyClean();

  ASSERT_TRUE(outcome.status.has_value()) << "iteration " << iter;
  EXPECT_EQ(harness.service->OpenCount(), 1) << "iteration " << iter;
  if (outcome.status->ok()) {
    EXPECT_TRUE(race_release) << "iteration " << iter;
    EXPECT_EQ(outcome.contents, fixture.contents) << "iteration " << iter;
  } else {
    EXPECT_THAT(*outcome.status, StatusIs(StatusCode::kCancelled))
        << "iteration " << iter;
    if (!race_release) {
      EXPECT_EQ(outcome.payloads, 4) << "iteration " << iter;
      EXPECT_EQ(outcome.contents, ExpectedPrefix(4)) << "iteration " << iter;
    } else {
      EXPECT_EQ(fixture.contents.substr(0, outcome.contents.size()),
                outcome.contents)
          << "iteration " << iter;
    }
  }
  EXPECT_GT(obs.polls, 0);
  EXPECT_TRUE(obs.saw_non_empty) << "iteration " << iter;
  EXPECT_EQ(obs.max_connection_id, 1) << "iteration " << iter;
  EXPECT_THAT(obs.violation, IsEmpty());
}

void VerifyTransientErrorCancelOutcome(DrainOutcome const& outcome,
                                       FakeReadObjectService const& service,
                                       MetadataObservation const& obs,
                                       bool deterministic_post_cancel_error,
                                       int iter) {
  ObjectFixture const& fixture = GetObjectFixture();
  ASSERT_TRUE(outcome.status.has_value()) << "iteration " << iter;
  if (deterministic_post_cancel_error) {
    // `Cancel()` completed before `TransientError()` arrived, so `OnRead()`
    // must observe `cancelled_` and stop without opening connection 2.
    EXPECT_THAT(*outcome.status, StatusIs(TransientError().code()))
        << "iteration " << iter;
    EXPECT_EQ(outcome.payloads, 4) << "iteration " << iter;
    EXPECT_EQ(outcome.contents, ExpectedPrefix(4)) << "iteration " << iter;
    EXPECT_EQ(service.OpenCount(), 1) << "iteration " << iter;
  } else {
    EXPECT_LE(service.OpenCount(), 2) << "iteration " << iter;
    if (outcome.status->ok()) {
      EXPECT_EQ(outcome.contents, fixture.contents) << "iteration " << iter;
    } else {
      EXPECT_EQ(fixture.contents.substr(0, outcome.contents.size()),
                outcome.contents)
          << "iteration " << iter;
      EXPECT_THAT(*outcome.status, AnyOf(StatusIs(StatusCode::kCancelled),
                                         StatusIs(TransientError().code())))
          << "iteration " << iter;
    }
  }
  EXPECT_GT(obs.polls, 0);
  EXPECT_TRUE(obs.saw_non_empty) << "iteration " << iter;
  EXPECT_THAT(obs.violation, IsEmpty());
}

void RunTransientErrorCancel(std::optional<CompletionQueue> const& cq,
                             CompletionMode completion_mode,
                             ConsumerMode consumer_mode, int iter) {
  bool const deterministic_post_cancel_error = (iter % 2 == 0);
  FaultPlan plan;
  plan.read_failures = {{1, 4}};
  plan.hold_read = std::make_pair(1, 4);
  plan.hold_read_ignores_cancel = deterministic_post_cancel_error;

  ResumeHarness harness(cq, completion_mode, std::move(plan),
                        storage::LimitedErrorCountResumePolicy(3)());

  MetadataObserverGuard observer(
      *harness.connection,
      /*max_expected_connections=*/deterministic_post_cancel_error ? 1 : 2);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  Rendezvous race;
  std::atomic<bool> release_ready{false};
  std::atomic<bool> stop_helpers{false};
  std::thread releaser;
  if (!deterministic_post_cancel_error) {
    releaser = std::thread([&] {
      if (!WaitUntilTrueOrStop(release_ready, stop_helpers, kWatchdog)) return;
      if (!race.Arrive(stop_helpers, kWatchdog)) return;
      harness.service->ReleaseHeldRead();
    });
  }

  std::thread canceller([&] {
    if (!harness.service->WaitForHeldRead(stop_helpers, kWatchdog)) return;
    if (deterministic_post_cancel_error) {
      harness.connection->Cancel();
      harness.service->ReleaseHeldRead();
      return;
    }
    release_ready.store(true, std::memory_order_release);
    if (!race.Arrive(stop_helpers, kWatchdog)) return;
    harness.connection->Cancel();
  });

  DrainOutcome outcome = Drain(consumer_mode, harness.connection, {});
  stop_helpers.store(true, std::memory_order_release);
  canceller.join();
  if (releaser.joinable()) releaser.join();
  MetadataObservation const& obs = observer.StopAndJoin();

  if (!outcome.status.has_value()) harness.connection->Cancel();
  harness.FinishAndVerifyClean();

  VerifyTransientErrorCancelOutcome(outcome, *harness.service, obs,
                                    deterministic_post_cancel_error, iter);
}

void RunAfterCompletionCancel(std::optional<CompletionQueue> const& cq,
                              CompletionMode completion_mode,
                              ConsumerMode consumer_mode, int iter) {
  ObjectFixture const& fixture = GetObjectFixture();
  ResumeHarness harness(cq, completion_mode, FaultPlan{},
                        storage::LimitedErrorCountResumePolicy(3)());

  MetadataObserverGuard observer(*harness.connection,
                                 /*max_expected_connections=*/1);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  DrainOutcome outcome = Drain(consumer_mode, harness.connection, {});
  std::thread canceller([&] { harness.connection->Cancel(); });
  canceller.join();
  MetadataObservation const& obs = observer.StopAndJoin();
  harness.FinishAndVerifyClean();

  ASSERT_THAT(outcome.status, Optional(IsOk())) << "iteration " << iter;
  EXPECT_EQ(outcome.contents, fixture.contents) << "iteration " << iter;
  EXPECT_EQ(harness.service->OpenCount(), 1) << "iteration " << iter;
  EXPECT_GT(obs.polls, 0);
  EXPECT_TRUE(obs.saw_non_empty) << "iteration " << iter;
  EXPECT_EQ(obs.max_connection_id, 1) << "iteration " << iter;
  EXPECT_THAT(obs.violation, IsEmpty());
}

/// @test Verify concurrent `Cancel()` across every connection lifecycle phase
/// terminates cleanly without hanging, resuming after cancellation, or
/// corrupting returned data.
TEST_P(AsyncReaderConnectionResumeCancelTest, CancelAtPhaseTerminatesCleanly) {
  auto const [completion_mode, consumer_mode, phase] = GetParam();
  CompletionThreads bg(completion_mode);
  for (int iter = 0; iter != kCancelIterations; ++iter) {
    switch (phase) {
      case CancelPhase::kBeforeFirstRead:
        RunBeforeFirstReadCancel(bg.cq(), completion_mode, consumer_mode, iter);
        break;
      case CancelPhase::kDuringInitialOpen:
        RunHeldOpenCancel(bg.cq(), completion_mode, consumer_mode,
                          /*reconnect_open=*/false, iter);
        break;
      case CancelPhase::kDuringActiveRead:
        RunActiveReadCancel(bg.cq(), completion_mode, consumer_mode, iter);
        break;
      case CancelPhase::kDuringTransientError:
        RunTransientErrorCancel(bg.cq(), completion_mode, consumer_mode, iter);
        break;
      case CancelPhase::kDuringReconnectOpen:
        RunHeldOpenCancel(bg.cq(), completion_mode, consumer_mode,
                          /*reconnect_open=*/true, iter);
        break;
      case CancelPhase::kAfterCompletion:
        RunAfterCompletionCancel(bg.cq(), completion_mode, consumer_mode, iter);
        break;
    }
    if (::testing::Test::HasFatalFailure()) break;
  }
  bg.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(
    AllPhases, AsyncReaderConnectionResumeCancelTest,
    ::testing::Combine(::testing::Values(CompletionMode::kCompletionQueue,
                                         CompletionMode::kInline),
                       ::testing::Values(ConsumerMode::kBlocking,
                                         ConsumerMode::kChained),
                       ::testing::Values(CancelPhase::kBeforeFirstRead,
                                         CancelPhase::kDuringInitialOpen,
                                         CancelPhase::kDuringActiveRead,
                                         CancelPhase::kDuringTransientError,
                                         CancelPhase::kDuringReconnectOpen,
                                         CancelPhase::kAfterCompletion)),
    [](auto const& info) {
      return ::testing::PrintToString(std::get<0>(info.param)) + "_" +
             ::testing::PrintToString(std::get<1>(info.param)) + "_" +
             ::testing::PrintToString(std::get<2>(info.param));
    });

class AsyncReaderConnectionResumeFailureTest
    : public ::testing::TestWithParam<
          std::tuple<CompletionMode, ConsumerMode, FailureMode>> {};

/// @test Verify permanent factory failures and exhausted resume policies stop
/// cleanly while `GetRequestMetadata()` polls concurrently.
TEST_P(AsyncReaderConnectionResumeFailureTest,
       StopsOnPermanentFailureAndExhaustedResumePolicy) {
  auto const [completion_mode, consumer_mode, failure_mode] = GetParam();
  CompletionThreads bg(completion_mode);

  for (int iter = 0; iter != kSteadyIterations; ++iter) {
    FaultPlan plan;
    StatusCode expected_code = StatusCode::kUnknown;
    int expected_opens = 0;
    int expected_live_connections = 0;
    int expected_payloads = 0;
    switch (failure_mode) {
      case FailureMode::kPermanentInitialOpen:
        plan.open_failures = {{1, PermanentError()}};
        expected_code = PermanentError().code();
        expected_opens = 1;
        expected_live_connections = 0;
        expected_payloads = 0;
        break;
      case FailureMode::kPermanentReconnectOpen:
        plan.read_failures = {{1, 3}};
        plan.open_failures = {{2, PermanentError()}};
        expected_code = PermanentError().code();
        expected_opens = 2;
        expected_live_connections = 1;
        expected_payloads = 3;
        break;
      case FailureMode::kResumePolicyExhausted:
        plan.read_failures = {{1, 2}, {2, 2}, {3, 2}};
        expected_code = TransientError().code();
        expected_opens = 3;
        expected_live_connections = 3;
        expected_payloads = 6;
        break;
    }

    ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                          storage::LimitedErrorCountResumePolicy(2)());

    MetadataObserverGuard observer(*harness.connection,
                                   expected_live_connections);
    ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

    DrainOutcome outcome = Drain(consumer_mode, harness.connection, {});
    MetadataObservation const& obs = observer.StopAndJoin();

    if (!outcome.status.has_value()) harness.connection->Cancel();
    harness.FinishAndVerifyClean();

    ASSERT_THAT(outcome.status, Optional(StatusIs(expected_code)))
        << "iteration " << iter;
    EXPECT_EQ(outcome.payloads, expected_payloads) << "iteration " << iter;
    EXPECT_EQ(outcome.contents, ExpectedPrefix(expected_payloads))
        << "iteration " << iter;
    EXPECT_EQ(harness.service->OpenCount(), expected_opens)
        << "iteration " << iter;
    EXPECT_GT(obs.polls, 0);
    EXPECT_THAT(obs.violation, IsEmpty());
    if (expected_live_connections == 0) {
      EXPECT_FALSE(obs.saw_non_empty) << "iteration " << iter;
    } else {
      EXPECT_TRUE(obs.saw_non_empty) << "iteration " << iter;
      EXPECT_EQ(obs.max_connection_id, expected_live_connections)
          << "iteration " << iter;
    }
  }
  bg.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(
    AllFailures, AsyncReaderConnectionResumeFailureTest,
    ::testing::Combine(::testing::Values(CompletionMode::kCompletionQueue,
                                         CompletionMode::kInline),
                       ::testing::Values(ConsumerMode::kBlocking,
                                         ConsumerMode::kChained),
                       ::testing::Values(FailureMode::kPermanentInitialOpen,
                                         FailureMode::kPermanentReconnectOpen,
                                         FailureMode::kResumePolicyExhausted)),
    [](auto const& info) {
      return ::testing::PrintToString(std::get<0>(info.param)) + "_" +
             ::testing::PrintToString(std::get<1>(info.param)) + "_" +
             ::testing::PrintToString(std::get<2>(info.param));
    });

class AsyncReaderConnectionResumeOpenCancelTest
    : public ::testing::TestWithParam<
          std::tuple<CompletionMode, HeldOpenCancelBehavior>> {};

/// @test Verify cancelling the `Read()` future triggers `CancelPendingOpen()`
/// without holding `mu_` across `open.cancel()`.
TEST_P(AsyncReaderConnectionResumeOpenCancelTest,
       CancelReadFutureStopsPendingOpen) {
  auto const [completion_mode, cancel_behavior] = GetParam();
  ObjectFixture const& fixture = GetObjectFixture();
  CompletionThreads bg(completion_mode);

  FaultPlan plan;
  plan.hold_open = 1;
  plan.hold_open_cancel = cancel_behavior;
  ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                        storage::LimitedErrorCountResumePolicy(3)());

  MetadataObserverGuard observer(
      *harness.connection,
      cancel_behavior == HeldOpenCancelBehavior::kReturnCancelled ? 0 : 1);
  ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

  future<ReadResponse> first = harness.connection->Read();
  ASSERT_TRUE(harness.service->WaitForHeldOpen(kWatchdog));

  std::thread canceller([&] { first.cancel(); });
  canceller.join();

  ASSERT_EQ(first.wait_for(kWatchdog), std::future_status::ready);
  ReadResponse first_response = first.get();

  if (cancel_behavior == HeldOpenCancelBehavior::kReturnCancelled) {
    EXPECT_THAT(std::get_if<Status>(&first_response),
                Pointee(StatusIs(StatusCode::kCancelled)));
  } else {
    // Cancelling the future does not set `cancelled_`, so a connection that
    // raced ahead delivers the object normally.
    std::string contents;
    ASSERT_TRUE(std::holds_alternative<ReadPayload>(first_response));
    AppendPayload(std::get<ReadPayload>(first_response), contents);
    DrainOutcome rest = Drain(ConsumerMode::kBlocking, harness.connection, {});
    ASSERT_THAT(rest.status, Optional(IsOk()));
    contents.append(rest.contents);
    EXPECT_EQ(contents, fixture.contents);
  }
  MetadataObservation const& obs = observer.StopAndJoin();
  EXPECT_EQ(harness.service->OpenCancelCount(), 1);
  EXPECT_GT(obs.polls, 0);
  EXPECT_THAT(obs.violation, IsEmpty());
  harness.FinishAndVerifyClean();
  bg.Shutdown();
}

/// @test Verify `Cancel()` racing inside `reader_factory_()` before
/// `TrackPendingOpen()` stores `pending_open_` cancels the open with `mu_`
/// released.
TEST_P(AsyncReaderConnectionResumeOpenCancelTest,
       CancelDuringFactoryInvocationStopsOpenInTrackPendingOpen) {
  auto const [completion_mode, cancel_behavior] = GetParam();
  CompletionThreads bg(completion_mode);

  auto weak_connection =
      std::make_shared<std::weak_ptr<AsyncReaderConnectionResume>>();
  FaultPlan plan;
  plan.hold_open = 1;
  plan.hold_open_cancel = cancel_behavior;
  plan.on_open_invoked = [weak_connection](int) {
    if (std::shared_ptr<AsyncReaderConnectionResume> conn =
            weak_connection->lock()) {
      conn->Cancel();
    }
  };

  ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                        storage::LimitedErrorCountResumePolicy(3)());
  *weak_connection = harness.connection;

  DrainOutcome outcome = Drain(ConsumerMode::kBlocking, harness.connection, {});
  harness.FinishAndVerifyClean();
  bg.Shutdown();

  ASSERT_THAT(outcome.status, Optional(StatusIs(StatusCode::kCancelled)));
  EXPECT_EQ(harness.service->OpenCancelCount(), 1);
  EXPECT_THAT(outcome.contents, IsEmpty());
  if (cancel_behavior == HeldOpenCancelBehavior::kReturnConnection) {
    EXPECT_THAT(harness.service->ConnectionsDrainedAfterCancel(),
                ElementsAre(1));
  }
}

INSTANTIATE_TEST_SUITE_P(
    AllOpenCancelModes, AsyncReaderConnectionResumeOpenCancelTest,
    ::testing::Combine(
        ::testing::Values(CompletionMode::kCompletionQueue,
                          CompletionMode::kInline),
        ::testing::Values(HeldOpenCancelBehavior::kReturnCancelled,
                          HeldOpenCancelBehavior::kReturnConnection)),
    [](auto const& info) {
      return ::testing::PrintToString(std::get<0>(info.param)) + "_" +
             ::testing::PrintToString(std::get<1>(info.param));
    });

class AsyncReaderConnectionResumeCompletionModeTest
    : public ::testing::TestWithParam<CompletionMode> {};

/// @test Verify calling `Cancel()` re-entrantly from a chained `ReadPayload`
/// continuation terminates cleanly with `kCancelled` and exact prefix bytes.
TEST_P(AsyncReaderConnectionResumeCompletionModeTest,
       CancelFromReadPayloadContinuation) {
  CompletionMode const completion_mode = GetParam();
  CompletionThreads bg(completion_mode);

  for (int iter = 0; iter != kCancelIterations; ++iter) {
    ResumeHarness harness(bg.cq(), completion_mode, FaultPlan{},
                          storage::LimitedErrorCountResumePolicy(3)());
    std::weak_ptr<AsyncReaderConnectionResume> weak_connection =
        harness.connection;
    DrainOutcome outcome = Drain(
        ConsumerMode::kChained, harness.connection,
        DrainHooks{[weak_connection](int payload_index) {
                     if (payload_index != 0) return;
                     if (std::shared_ptr<AsyncReaderConnectionResume> conn =
                             weak_connection.lock()) {
                       conn->Cancel();
                     }
                   },
                   /*first_read_returned=*/nullptr,
                   /*after_first_then=*/{}});
    if (!outcome.status.has_value()) harness.connection->Cancel();
    harness.FinishAndVerifyClean();

    ASSERT_THAT(outcome.status, Optional(StatusIs(StatusCode::kCancelled)))
        << "iteration " << iter;
    EXPECT_EQ(outcome.payloads, 1) << "iteration " << iter;
    EXPECT_EQ(outcome.contents, ExpectedPrefix(1)) << "iteration " << iter;
    EXPECT_EQ(harness.service->OpenCount(), 1) << "iteration " << iter;
  }
  bg.Shutdown();
}

/// @test Verify `future<ReadResponse>::cancel()` (`CancelPendingOpen()`)
/// racing against `Cancel()` synchronizes access to `pending_open_` under
/// `mu_` and cancels the held open cleanly.
TEST_P(AsyncReaderConnectionResumeCompletionModeTest,
       CancelReadFutureRacesWithConnectionCancel) {
  CompletionMode const completion_mode = GetParam();
  CompletionThreads bg(completion_mode);

  for (int iter = 0; iter != kCancelIterations; ++iter) {
    FaultPlan plan;
    plan.hold_open = 1;
    if (iter % 2 == 1) {
      plan.hold_open_cancel = HeldOpenCancelBehavior::kReturnConnection;
    }
    ResumeHarness harness(bg.cq(), completion_mode, std::move(plan),
                          storage::LimitedErrorCountResumePolicy(3)());

    MetadataObserverGuard observer(*harness.connection,
                                   /*max_expected_connections=*/1);
    ASSERT_TRUE(observer.WaitUntilStarted(kWatchdog));

    future<ReadResponse> pending = harness.connection->Read();
    ASSERT_TRUE(harness.service->WaitForHeldOpen(kWatchdog));

    Rendezvous race;
    std::atomic<bool> stop_helpers{false};
    std::thread future_canceller([&] {
      if (!race.Arrive(stop_helpers, kWatchdog)) return;
      pending.cancel();
    });
    std::thread conn_canceller([&] {
      if (!race.Arrive(stop_helpers, kWatchdog)) return;
      harness.connection->Cancel();
    });
    future_canceller.join();
    conn_canceller.join();

    ASSERT_EQ(pending.wait_for(kWatchdog), std::future_status::ready)
        << "iteration " << iter;
    ReadResponse first = pending.get();
    std::optional<Status> terminal;
    if (auto* status = std::get_if<Status>(&first)) {
      terminal = std::move(*status);
    } else {
      // Only an odd iteration returns a connection from the cancelled open. If
      // `pending.cancel()` won before `Cancel()` set `cancelled_`, `OnResume()`
      // read the first chunk before `Cancel()` cancelled the connection;
      // draining must immediately hit `kCancelled` with no further payloads.
      EXPECT_EQ(iter % 2, 1) << "iteration " << iter;
      std::string first_contents;
      AppendPayload(std::get<ReadPayload>(first), first_contents);
      EXPECT_EQ(first_contents, ExpectedPrefix(1)) << "iteration " << iter;
      DrainOutcome rest =
          Drain(ConsumerMode::kBlocking, harness.connection, {});
      EXPECT_EQ(rest.payloads, 0) << "iteration " << iter;
      terminal = rest.status;
    }
    MetadataObservation const& obs = observer.StopAndJoin();
    harness.FinishAndVerifyClean();

    ASSERT_TRUE(terminal.has_value()) << "iteration " << iter;
    EXPECT_THAT(*terminal, StatusIs(StatusCode::kCancelled))
        << "iteration " << iter;
    EXPECT_EQ(harness.service->OpenCancelCount(), 1) << "iteration " << iter;
    EXPECT_GT(obs.polls, 0);
    EXPECT_THAT(obs.violation, IsEmpty());
  }
  bg.Shutdown();
}

INSTANTIATE_TEST_SUITE_P(AllCompletionModes,
                         AsyncReaderConnectionResumeCompletionModeTest,
                         ::testing::Values(CompletionMode::kCompletionQueue,
                                           CompletionMode::kInline),
                         [](auto const& info) {
                           return ::testing::PrintToString(info.param);
                         });

/// @test Verify an outer inline `Reconnect()` returning after a nested
/// `Reconnect()` does not overwrite `pending_open_` in `TrackPendingOpen()`.
TEST(AsyncReaderConnectionResumeInlineReconnectTest,
     CancelDuringConsecutiveInlineReconnectStopsLatestOpen) {
  FaultPlan plan;
  // Open 1 completes inline with a connection whose first `Read()` fails
  // inline, triggering open 2 (held) before open 1's `TrackPendingOpen()` runs.
  plan.read_failures = {{1, 0}};
  plan.hold_open = 2;
  ResumeHarness harness(/*cq=*/std::nullopt, CompletionMode::kInline,
                        std::move(plan),
                        storage::LimitedErrorCountResumePolicy(3)());

  future<ReadResponse> pending = harness.connection->Read();
  ASSERT_TRUE(harness.service->WaitForHeldOpen(kWatchdog));

  harness.connection->Cancel();
  // Check cancellation immediately so a regression that overwrote
  // `pending_open_` fails without waiting out the full watchdog.
  EXPECT_EQ(harness.service->OpenCancelCount(), 1);
  if (harness.service->OpenCancelCount() == 0) {
    harness.service->ReleaseHeldOpen();
  }

  ASSERT_EQ(pending.wait_for(kWatchdog), std::future_status::ready);
  ReadResponse response = pending.get();
  EXPECT_THAT(std::get_if<Status>(&response),
              Pointee(StatusIs(StatusCode::kCancelled)));
  EXPECT_EQ(harness.service->OpenCount(), 2);
  harness.FinishAndVerifyClean();
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

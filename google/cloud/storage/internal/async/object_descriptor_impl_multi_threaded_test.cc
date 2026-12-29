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

#include "google/cloud/storage/async/object_descriptor_connection.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/reader_connection.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/internal/async/object_descriptor_impl.h"
#include "google/cloud/storage/internal/async/open_stream.h"
#include "google/cloud/storage/internal/crc32c.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/grpc/object_metadata_parser.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/storage/testing/detect_sanitizers.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/background_threads_impl.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "absl/strings/cord.h"
#include "absl/strings/match.h"
#include "google/storage/v2/storage.pb.h"
#include <gmock/gmock.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::AsyncReaderConnection;
using ::google::cloud::storage::ObjectDescriptorConnection;
using ::google::cloud::storage::ReadPayload;
using ::google::cloud::testing_util::IsOk;
using ::testing::IsEmpty;
using ::testing::NotNull;
using ::testing::Optional;

using Request = google::storage::v2::BidiReadObjectRequest;
using Response = google::storage::v2::BidiReadObjectResponse;

// Names exceed SSO capacity on libstdc++ and libc++, so concurrent updates to
// `metadata_` and `read_object_spec_` exercise heap allocation/deallocation.
std::string_view constexpr kBucketName =
    "projects/_/buckets/test-bucket-long-non-sso-name";
std::string_view constexpr kObjectName =
    "test-object-with-long-non-sso-allocated-name";
std::string_view constexpr kReadHandlePrefix = "read-handle-non-sso-payload-";
std::string_view constexpr kFirstUpdateReadHandle =
    "read-handle-non-sso-payload-1-1";
std::int64_t constexpr kObjectGeneration = 42;
std::int64_t constexpr kObjectSize = 4096;
// date -u +%s --date=2023-11-14T22:13:20Z
std::int64_t constexpr kBaseFinalizeSeconds = 1700000000;
std::int64_t constexpr kFirstUpdateMetadataSeconds =
    kBaseFinalizeSeconds + 1001;
// Minimum chunk length emitted by `FakeBidiReadService`. Seed reads smaller
// than this finish in a single chunk (`range_end == true`).
std::int64_t constexpr kMinChunkLength = 47;
std::int64_t constexpr kSeedSingleChunkBytes = 32;
static_assert(kSeedSingleChunkBytes < kMinChunkLength);
// Orders of magnitude longer than a healthy run takes, even under a sanitizer,
// so only a hung `Read()` or stuck stream teardown hits it.
auto constexpr kWatchdog = std::chrono::seconds(30);
std::size_t constexpr kCompletionThreads = 4;
int constexpr kMaxChunksPerResponse = 3;
// Caps synchronous `Read()` -> `OnRead()` -> `DoRead()` and
// `Write()` -> `OnWrite()` -> `Flush()` -> `Write()` recursion in inline mode
// so stack depth stays bounded under sanitizers and small thread stacks while
// still exercising inline re-entrancy on most responses.
int constexpr kMaxInlineReads = 4;
int constexpr kMaxInlineWrites = 4;

enum class CompletionMode {
  // Stream operations complete asynchronously on `CompletionQueue` threads.
  kCompletionQueue,
  // Stream operations complete inline on the caller's thread (with a recursion
  // cap on consecutive `Read()` and `Write()` completions).
  kInline,
};

std::string ToString(CompletionMode mode) {
  return mode == CompletionMode::kCompletionQueue ? "CompletionQueue"
                                                  : "Inline";
}

std::ostream& operator<<(std::ostream& os, CompletionMode mode) {
  return os << ToString(mode);
}

// Sanitizer builds use fewer threads and iterations to stay within CI timeouts.
int WorkerThreadCount() {
#ifdef GOOGLE_CLOUD_CPP_HAVE_SANITIZER
  return 4;
#else
  return 8;
#endif  // GOOGLE_CLOUD_CPP_HAVE_SANITIZER
}

int ReadsPerThread() {
#ifdef GOOGLE_CLOUD_CPP_HAVE_SANITIZER
  return 16;
#else
  return 64;
#endif  // GOOGLE_CLOUD_CPP_HAVE_SANITIZER
}

// Deterministic byte at `offset`. Prime multipliers avoid short repeating
// periods that could hide dropped, duplicated, or shifted chunks.
char ByteAt(std::int64_t offset) {
  return static_cast<char>('!' + (((offset * 37) + ((offset / 89) * 13)) % 89));
}

std::string MakeObjectContents() {
  std::string contents(static_cast<std::size_t>(kObjectSize), ' ');
  for (std::int64_t i = 0; i != kObjectSize; ++i) {
    contents[static_cast<std::size_t>(i)] = ByteAt(i);
  }
  return contents;
}

struct ResolvedRange {
  std::int64_t offset;
  std::int64_t length;
};

// Resolves a GCS `BidiReadObject` range request against `object_size`:
// negative offsets read from EOF, and `length == 0` reads through EOF.
ResolvedRange ResolveRange(std::int64_t offset, std::int64_t length,
                           std::int64_t object_size) {
  std::int64_t start = offset;
  if (offset < 0) start = (std::max)(std::int64_t{0}, object_size + offset);
  std::int64_t remaining = (std::max)(std::int64_t{0}, object_size - start);
  if (length > 0) remaining = (std::min)(remaining, length);
  return ResolvedRange{start, remaining};
}

std::string ExpectedSlice(std::string const& contents,
                          ObjectDescriptorConnection::ReadParams params) {
  ResolvedRange const resolved =
      ResolveRange(params.start, params.length, kObjectSize);
  return contents.substr(static_cast<std::size_t>(resolved.offset),
                         static_cast<std::size_t>(resolved.length));
}

class FakeBidiReadService
    : public std::enable_shared_from_this<FakeBidiReadService> {
 public:
  FakeBidiReadService(CompletionQueue cq, CompletionMode mode)
      : mode_(mode),
        contents_(MakeObjectContents()),
        object_crc32c_(storage_internal::Crc32c(contents_)),
        object_md5_(storage_internal::ComputeMD5Hash(contents_)),
        cq_(std::move(cq)) {}

  std::string const& contents() const { return contents_; }

  OpenStreamResult OpenInitial() { return CreateOpenStream(Request{}); }

  // Holds or releases responses on the initial stream without blocking any
  // thread. Used to guarantee stream 1 is busy when seeding a multi-stream
  // open and subsequent placeholder read.
  void SetHoldInitialStreamReads(bool hold) {
    std::shared_ptr<StreamState> state;
    {
      std::scoped_lock<std::mutex> lk(mu_);
      state = initial_stream_state_.lock();
    }
    if (!state) return;

    std::optional<promise<std::optional<Response>>> woken_read;
    std::optional<Response> woken_response;
    {
      std::scoped_lock<std::mutex> lk(state->mu);
      state->hold_reads = hold;
      if (!hold && !state->cancelled && state->pending_read.has_value() &&
          !state->ranges.empty()) {
        woken_read = std::move(state->pending_read);
        state->pending_read.reset();
        woken_response = BuildNextResponseLocked(*state);
        if (mode_ == CompletionMode::kInline) {
          state->read_pending = false;
          state->consecutive_inline_reads = 1;
        }
      }
    }
    if (!woken_read.has_value()) return;
    if (mode_ == CompletionMode::kInline) {
      woken_read->set_value(std::move(woken_response));
      return;
    }
    WakeReadAsync(std::move(state), std::move(*woken_read),
                  std::move(woken_response));
  }

  future<StatusOr<OpenStreamResult>> Open(Request request) {
    ValidateSpec(request);
    if (mode_ == CompletionMode::kInline) {
      return make_ready_future(
          StatusOr<OpenStreamResult>(CreateOpenStream(request)));
    }
    {
      std::scoped_lock<std::mutex> lk(mu_);
      ++active_opens_;
    }
    promise<StatusOr<OpenStreamResult>> p;
    future<StatusOr<OpenStreamResult>> f = p.get_future();
    std::weak_ptr<FakeBidiReadService> weak = weak_from_this();
    Schedule([weak = std::move(weak), request = std::move(request),
              p = std::move(p)]() mutable {
      std::shared_ptr<FakeBidiReadService> self = weak.lock();
      if (!self) {
        p.set_value(Status(StatusCode::kCancelled, "service torn down"));
        return;
      }
      OpenStreamResult result = self->CreateOpenStream(request);
      p.set_value(std::move(result));
      std::scoped_lock<std::mutex> lk(self->mu_);
      --self->active_opens_;
      self->cv_.notify_all();
    });
    return f;
  }

  // Blocks until the initial stream has registered at least `expected_ranges`
  // ranges via `Write()`, or until `timeout` expires.
  bool WaitForInitialStreamRegisteredRanges(std::size_t expected_ranges,
                                            std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, timeout, [this, expected_ranges] {
      return initial_stream_registered_ranges_ >= expected_ranges;
    });
  }

  // Blocks until every in-flight `Open()` has completed and run its
  // continuation, or until `timeout` expires.
  bool WaitForPendingOpens(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, timeout, [this] { return active_opens_ == 0; });
  }

  // Blocks until every in-flight `Open()` completes and every opened stream
  // finishes `Finish()`, or until `timeout` expires.
  bool WaitForAllStreamsFinished(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, timeout, [this] {
      return active_opens_ == 0 && unfinished_streams_ == 0;
    });
  }

  // Drops the `CompletionQueue` handle after shutting down the background
  // threads so any tasks left behind on a watchdog timeout cannot form a
  // reference cycle.
  void ReleaseCompletionQueue() {
    std::optional<CompletionQueue> dropped;
    {
      std::scoped_lock<std::mutex> lk(mu_);
      dropped.swap(cq_);
    }
  }

  std::vector<std::string> ContractViolations() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return violations_;
  }

  int OpenedStreamCount() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return next_stream_id_;
  }

  int PiggybackedOpenCount() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return piggybacked_opens_;
  }

  int StreamsThatServedRangesCount() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return streams_with_served_ranges_;
  }

  int MaxRangesPerResponse() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return max_ranges_per_response_;
  }

  std::optional<std::string> FirstSubsequentOpenReadHandle() const {
    std::scoped_lock<std::mutex> lk(mu_);
    return first_subsequent_open_read_handle_;
  }

 private:
  struct ActiveRange {
    std::int64_t read_id;
    std::int64_t next_offset;
    std::int64_t remaining;
    int chunks_sent = 0;
  };

  // Shared state for one stream. Held by `std::shared_ptr` so completion-queue
  // tasks never capture a raw `FakeBidiReadStream*`.
  //
  // Lock ordering: always acquire `StreamState::mu` before
  // `FakeBidiReadService::mu_`, never the reverse. Release both before
  // satisfying any promise or scheduling on `cq_`.
  struct StreamState {
    explicit StreamState(int id) : stream_id(id) {}

    int const stream_id;
    std::mutex mu;
    bool write_pending = false;
    bool read_pending = false;
    bool finish_called = false;
    bool cancelled = false;
    bool hold_reads = false;
    bool served_any_range = false;
    int consecutive_inline_reads = 0;
    int consecutive_inline_writes = 0;
    int response_seq = 0;
    int max_ranges_emitted = 0;
    std::size_t next_range_index = 0;
    std::deque<ActiveRange> ranges;
    std::optional<promise<std::optional<Response>>> pending_read;
  };

  template <typename Functor>
  void Schedule(Functor&& fn) {
    std::optional<CompletionQueue> cq;
    {
      std::scoped_lock<std::mutex> lk(mu_);
      cq = cq_;
    }
    // These callbacks satisfy promises even when teardown races with dispatch.
    if (!cq) return std::forward<Functor>(fn)();
    internal::RunAsyncOrInline(*cq, std::forward<Functor>(fn));
  }

  void WakeReadAsync(std::shared_ptr<StreamState> state,
                     promise<std::optional<Response>> p,
                     std::optional<Response> response) {
    Schedule([state = std::move(state), p = std::move(p),
              response = std::move(response)]() mutable {
      bool cancelled = false;
      {
        std::scoped_lock<std::mutex> lk(state->mu);
        state->read_pending = false;
        cancelled = state->cancelled;
      }
      if (cancelled) {
        p.set_value(std::nullopt);
      } else {
        p.set_value(std::move(response));
      }
    });
  }

  class FakeBidiReadStream : public OpenStream::StreamingRpc {
   public:
    FakeBidiReadStream(std::shared_ptr<FakeBidiReadService> service,
                       std::shared_ptr<StreamState> state, CompletionMode mode)
        : service_(std::move(service)), state_(std::move(state)), mode_(mode) {}

    void Cancel() override {
      std::optional<promise<std::optional<Response>>> read_to_cancel;
      {
        std::scoped_lock<std::mutex> lk(state_->mu);
        state_->cancelled = true;
        if (state_->pending_read.has_value()) {
          read_to_cancel = std::move(state_->pending_read);
          state_->pending_read.reset();
          if (mode_ == CompletionMode::kInline) state_->read_pending = false;
        }
      }
      if (!read_to_cancel.has_value()) return;
      if (mode_ == CompletionMode::kInline) {
        read_to_cancel->set_value(std::nullopt);
        return;
      }
      service_->WakeReadAsync(state_, std::move(*read_to_cancel), std::nullopt);
    }

    future<bool> Start() override {
      service_->RecordViolation("unexpected Start() on stream " +
                                std::to_string(state_->stream_id));
      return make_ready_future(false);
    }

    future<bool> StartWithCorkedInitialMetadata() override {
      service_->RecordViolation(
          "unexpected StartWithCorkedInitialMetadata() on stream " +
          std::to_string(state_->stream_id));
      return make_ready_future(false);
    }

    future<bool> WritesDone() override {
      service_->RecordViolation("unexpected WritesDone() on stream " +
                                std::to_string(state_->stream_id));
      return make_ready_future(false);
    }

    future<bool> Write(Request const& request, grpc::WriteOptions) override {
      std::optional<promise<std::optional<Response>>> woken_read;
      std::optional<Response> woken_response;
      bool inline_write = false;
      {
        std::scoped_lock<std::mutex> lk(state_->mu);
        CheckWriteContractLocked(request);
        state_->write_pending = true;
        if (!state_->cancelled) {
          service_->RegisterRangesLocked(*state_, request);
          if (state_->pending_read.has_value() && !state_->ranges.empty() &&
              !state_->hold_reads) {
            woken_read = std::move(state_->pending_read);
            state_->pending_read.reset();
            woken_response = service_->BuildNextResponseLocked(*state_);
            if (mode_ == CompletionMode::kInline) {
              state_->read_pending = false;
              state_->consecutive_inline_reads = 1;
            }
          }
        }
        if (mode_ == CompletionMode::kInline &&
            state_->consecutive_inline_writes < kMaxInlineWrites) {
          ++state_->consecutive_inline_writes;
          inline_write = true;
        } else {
          state_->consecutive_inline_writes = 0;
        }
      }

      if (woken_read.has_value()) {
        if (mode_ == CompletionMode::kInline) {
          woken_read->set_value(std::move(woken_response));
        } else {
          service_->WakeReadAsync(state_, std::move(*woken_read),
                                  std::move(woken_response));
        }
      }

      if (inline_write) {
        bool ok = false;
        {
          std::scoped_lock<std::mutex> lk(state_->mu);
          state_->write_pending = false;
          ok = !state_->cancelled;
        }
        return make_ready_future(ok);
      }

      promise<bool> p;
      future<bool> f = p.get_future();
      std::shared_ptr<StreamState> state = state_;
      service_->Schedule(
          [state = std::move(state), p = std::move(p)]() mutable {
            bool ok = false;
            {
              std::scoped_lock<std::mutex> lk(state->mu);
              state->write_pending = false;
              ok = !state->cancelled;
            }
            p.set_value(ok);
          });
      return f;
    }

    future<std::optional<Response>> Read() override {
      std::optional<Response> ready_response;
      bool cancelled = false;
      bool dispatch_async = false;
      promise<std::optional<Response>> async_promise{null_promise_t{}};
      future<std::optional<Response>> async_future;
      {
        std::scoped_lock<std::mutex> lk(state_->mu);
        CheckReadContractLocked();
        if (state_->cancelled) {
          cancelled = true;
          if (mode_ == CompletionMode::kCompletionQueue) {
            state_->read_pending = true;
            dispatch_async = true;
            async_promise = promise<std::optional<Response>>{};
            async_future = async_promise.get_future();
          }
        } else if (state_->ranges.empty() || state_->hold_reads) {
          // Park until `Write()`, `SetHoldInitialStreamReads(false)`, or
          // `Cancel()` wakes the pending read.
          state_->read_pending = true;
          state_->consecutive_inline_reads = 0;
          promise<std::optional<Response>> p;
          future<std::optional<Response>> f = p.get_future();
          state_->pending_read = std::move(p);
          return f;
        } else {
          ready_response = service_->BuildNextResponseLocked(*state_);
          if (mode_ == CompletionMode::kInline &&
              state_->consecutive_inline_reads < kMaxInlineReads) {
            ++state_->consecutive_inline_reads;
          } else {
            state_->consecutive_inline_reads = 0;
            state_->read_pending = true;
            dispatch_async = true;
            async_promise = promise<std::optional<Response>>{};
            async_future = async_promise.get_future();
          }
        }
      }

      if (!dispatch_async) {
        if (cancelled) return make_ready_future(std::optional<Response>{});
        return make_ready_future(std::move(ready_response));
      }

      service_->WakeReadAsync(state_, std::move(async_promise),
                              std::move(ready_response));
      return async_future;
    }

    future<Status> Finish() override {
      Status final_status;
      {
        std::scoped_lock<std::mutex> lk(state_->mu);
        CheckFinishContractLocked();
        state_->finish_called = true;
        final_status = state_->cancelled
                           ? Status(StatusCode::kCancelled, "stream cancelled")
                           : Status{};
      }

      if (mode_ == CompletionMode::kInline) {
        service_->OnStreamFinished(state_);
        return make_ready_future(std::move(final_status));
      }

      promise<Status> p;
      future<Status> f = p.get_future();
      std::weak_ptr<FakeBidiReadService> weak_service = service_;
      std::shared_ptr<StreamState> state = state_;
      service_->Schedule([weak_service = std::move(weak_service),
                          state = std::move(state), p = std::move(p),
                          status = std::move(final_status)]() mutable {
        p.set_value(std::move(status));
        if (std::shared_ptr<FakeBidiReadService> service =
                weak_service.lock()) {
          service->OnStreamFinished(state);
        }
      });
      return f;
    }

   private:
    void CheckWriteContractLocked(Request const& request) {
      if (request.read_ranges().empty()) {
        service_->RecordViolation("empty Write() on stream " +
                                  std::to_string(state_->stream_id));
      }
      if (state_->write_pending) {
        service_->RecordViolation("concurrent Write() on stream " +
                                  std::to_string(state_->stream_id));
      }
      if (state_->finish_called) {
        service_->RecordViolation("Write() after Finish() on stream " +
                                  std::to_string(state_->stream_id));
      }
    }

    void CheckReadContractLocked() {
      if (state_->read_pending) {
        service_->RecordViolation("concurrent Read() on stream " +
                                  std::to_string(state_->stream_id));
      }
      if (state_->finish_called) {
        service_->RecordViolation("Read() after Finish() on stream " +
                                  std::to_string(state_->stream_id));
      }
    }

    void CheckFinishContractLocked() {
      if (state_->finish_called) {
        service_->RecordViolation("Finish() called more than once on stream " +
                                  std::to_string(state_->stream_id));
      }
      if (state_->read_pending) {
        service_->RecordViolation(
            "Finish() called with Read() pending on stream " +
            std::to_string(state_->stream_id));
      }
      if (state_->write_pending) {
        service_->RecordViolation(
            "Finish() called with Write() pending on stream " +
            std::to_string(state_->stream_id));
      }
    }

    std::shared_ptr<FakeBidiReadService> service_;
    std::shared_ptr<StreamState> state_;
    CompletionMode mode_;
  };

  google::storage::v2::Object MakeMetadata(int seq) const {
    google::storage::v2::Object metadata;
    metadata.set_bucket(std::string(kBucketName));
    metadata.set_name(std::string(kObjectName));
    metadata.set_generation(kObjectGeneration);
    metadata.set_size(kObjectSize);
    metadata.mutable_finalize_time()->set_seconds(kBaseFinalizeSeconds + seq);
    metadata.mutable_checksums()->set_crc32c(object_crc32c_);
    metadata.mutable_checksums()->set_md5_hash(object_md5_);
    return metadata;
  }

  static std::string MakeReadHandle(int stream_id, int seq) {
    return std::string(kReadHandlePrefix) + std::to_string(stream_id) + "-" +
           std::to_string(seq);
  }

  void ValidateSpec(Request const& request) {
    if (!request.has_read_object_spec()) {
      RecordViolation("Open() missing read_object_spec");
      return;
    }
    google::storage::v2::BidiReadObjectSpec const& spec =
        request.read_object_spec();
    if (spec.bucket() != kBucketName || spec.object() != kObjectName ||
        spec.generation() != kObjectGeneration) {
      RecordViolation("Open() received unexpected read_object_spec: bucket=" +
                      spec.bucket() + ", object=" + spec.object() +
                      ", generation=" + std::to_string(spec.generation()));
      return;
    }
    std::string const& handle = spec.read_handle().handle();
    if (!absl::StartsWith(handle, kReadHandlePrefix)) {
      RecordViolation("Open() received unexpected read_handle: " + handle);
      return;
    }
    std::scoped_lock<std::mutex> lk(mu_);
    if (!first_subsequent_open_read_handle_.has_value()) {
      first_subsequent_open_read_handle_ = handle;
    }
  }

  OpenStreamResult CreateOpenStream(Request const& request) {
    int stream_id = 0;
    {
      std::scoped_lock<std::mutex> lk(mu_);
      stream_id = ++next_stream_id_;
      ++unfinished_streams_;
    }
    auto state = std::make_shared<StreamState>(stream_id);
    if (!request.read_ranges().empty()) {
      {
        std::scoped_lock<std::mutex> lk(mu_);
        ++piggybacked_opens_;
      }
      std::scoped_lock<std::mutex> lk(state->mu);
      RegisterRangesLocked(*state, request);
    }
    if (stream_id == 1) {
      std::scoped_lock<std::mutex> lk(mu_);
      initial_stream_state_ = state;
    }

    Response first_response;
    *first_response.mutable_metadata() = MakeMetadata(stream_id);
    first_response.mutable_read_handle()->set_handle(
        MakeReadHandle(stream_id, 0));

    auto rpc = std::make_unique<FakeBidiReadStream>(shared_from_this(),
                                                    std::move(state), mode_);
    return OpenStreamResult{std::make_shared<OpenStream>(std::move(rpc)),
                            std::move(first_response)};
  }

  void RegisterRangesLocked(StreamState& state, Request const& request) {
    std::size_t registered_count = 0;
    for (google::storage::v2::ReadRange const& read_range :
         request.read_ranges()) {
      if (read_range.read_id() <= 0) {
        RecordViolation("non-positive read_id " +
                        std::to_string(read_range.read_id()));
        continue;
      }
      if (read_range.read_length() < 0 ||
          read_range.read_offset() >= kObjectSize) {
        RecordViolation("out-of-bounds ReadRange for read_id " +
                        std::to_string(read_range.read_id()));
        continue;
      }
      {
        std::scoped_lock<std::mutex> lk(mu_);
        auto [it, inserted] =
            live_read_ids_.emplace(read_range.read_id(), state.stream_id);
        if (!inserted) {
          violations_.push_back("duplicate live read_id " +
                                std::to_string(read_range.read_id()) +
                                " on streams " + std::to_string(it->second) +
                                " and " + std::to_string(state.stream_id));
        }
      }
      ResolvedRange const resolved = ResolveRange(
          read_range.read_offset(), read_range.read_length(), kObjectSize);
      state.ranges.push_back(ActiveRange{read_range.read_id(), resolved.offset,
                                         resolved.length, 0});
      ++registered_count;
    }
    if (state.stream_id == 1 && registered_count > 0) {
      std::scoped_lock<std::mutex> lk(mu_);
      initial_stream_registered_ranges_ += registered_count;
      cv_.notify_all();
    }
  }

  static int CountDistinctReadIds(Response const& response) {
    int distinct = 0;
    for (int i = 0; i != response.object_data_ranges_size(); ++i) {
      std::int64_t const id =
          response.object_data_ranges(i).read_range().read_id();
      bool seen = false;
      for (int j = 0; j != i; ++j) {
        if (response.object_data_ranges(j).read_range().read_id() == id) {
          seen = true;
          break;
        }
      }
      if (!seen) ++distinct;
    }
    return distinct;
  }

  Response BuildNextResponseLocked(StreamState& state) {
    Response response;
    int const seq = ++state.response_seq;
    // Send updated non-SSO metadata and read handles on the first response
    // (for deterministic update checks) and periodically thereafter so
    // `OnRead()` overwrites `metadata_` and `read_object_spec_` under load.
    if (seq == 1 || seq % 4 == 0) {
      *response.mutable_metadata() =
          MakeMetadata((state.stream_id * 1000) + seq);
      response.mutable_read_handle()->set_handle(
          MakeReadHandle(state.stream_id, seq));
    }

    int const range_count = static_cast<int>(state.ranges.size());
    int const chunks_to_emit = (std::min)(kMaxChunksPerResponse, range_count);
    bool first_served_on_stream = false;
    if (chunks_to_emit > 0 && !state.served_any_range) {
      state.served_any_range = true;
      first_served_on_stream = true;
    }

    std::vector<std::int64_t> finished_ids;
    for (int emitted = 0; emitted != chunks_to_emit && !state.ranges.empty();
         ++emitted) {
      if (state.next_range_index >= state.ranges.size()) {
        state.next_range_index = 0;
      }
      ActiveRange& active = state.ranges[state.next_range_index];
      // Vary chunk sizes deterministically across ranges to exercise arbitrary
      // split boundaries.
      std::int64_t const desired_chunk_length =
          kMinChunkLength +
          (((active.read_id * 19) + (active.chunks_sent * 29)) % 137);
      std::int64_t const chunk_length =
          (std::min)(desired_chunk_length, active.remaining);
      std::string_view const slice(
          contents_.data() + static_cast<std::size_t>(active.next_offset),
          static_cast<std::size_t>(chunk_length));

      google::storage::v2::ObjectRangeData& data =
          *response.add_object_data_ranges();
      SetContent(*data.mutable_checksummed_data(), absl::Cord(slice));
      data.mutable_checksummed_data()->set_crc32c(
          storage_internal::Crc32c(slice));
      google::storage::v2::ReadRange& read_range = *data.mutable_read_range();
      read_range.set_read_id(active.read_id);
      read_range.set_read_offset(active.next_offset);
      read_range.set_read_length(chunk_length);

      active.next_offset += chunk_length;
      active.remaining -= chunk_length;
      ++active.chunks_sent;
      bool const range_end = active.remaining == 0;
      data.set_range_end(range_end);

      if (range_end) {
        finished_ids.push_back(active.read_id);
        state.ranges.erase(state.ranges.begin() +
                           static_cast<std::ptrdiff_t>(state.next_range_index));
      } else {
        ++state.next_range_index;
      }
    }

    int const distinct_ranges = CountDistinctReadIds(response);
    bool new_max_ranges = false;
    if (distinct_ranges > state.max_ranges_emitted) {
      state.max_ranges_emitted = distinct_ranges;
      new_max_ranges = true;
    }

    if (first_served_on_stream || !finished_ids.empty() || new_max_ranges) {
      std::scoped_lock<std::mutex> lk(mu_);
      if (first_served_on_stream) ++streams_with_served_ranges_;
      max_ranges_per_response_ =
          (std::max)(max_ranges_per_response_, distinct_ranges);
      for (std::int64_t id : finished_ids) live_read_ids_.erase(id);
    }
    return response;
  }

  void RecordViolation(std::string message) {
    std::scoped_lock<std::mutex> lk(mu_);
    violations_.push_back(std::move(message));
  }

  void OnStreamFinished(std::shared_ptr<StreamState> const& state) {
    std::vector<std::int64_t> remaining_ids;
    {
      std::scoped_lock<std::mutex> lk(state->mu);
      for (ActiveRange const& active : state->ranges) {
        remaining_ids.push_back(active.read_id);
      }
      state->ranges.clear();
    }
    std::scoped_lock<std::mutex> lk(mu_);
    for (std::int64_t id : remaining_ids) live_read_ids_.erase(id);
    --unfinished_streams_;
    cv_.notify_all();
  }

  CompletionMode mode_;
  std::string contents_;
  std::uint32_t object_crc32c_;
  std::string object_md5_;

  mutable std::mutex mu_;
  std::optional<CompletionQueue> cq_;
  std::weak_ptr<StreamState> initial_stream_state_;
  std::condition_variable cv_;
  int next_stream_id_ = 0;
  int piggybacked_opens_ = 0;
  int active_opens_ = 0;
  int unfinished_streams_ = 0;
  int streams_with_served_ranges_ = 0;
  int max_ranges_per_response_ = 0;
  std::size_t initial_stream_registered_ranges_ = 0;
  std::optional<std::string> first_subsequent_open_read_handle_;
  std::unordered_map<std::int64_t, int> live_read_ids_;
  std::vector<std::string> violations_;
};

void Append(std::string& contents, ReadPayload const& payload) {
  for (std::string_view chunk : payload.contents()) contents.append(chunk);
}

std::string CheckMetadata(
    std::optional<google::storage::v2::Object> const& metadata) {
  if (!metadata.has_value()) return "metadata() returned empty after Start()";
  if (metadata->bucket() != kBucketName) return "metadata().bucket() mismatch";
  if (metadata->name() != kObjectName) return "metadata().name() mismatch";
  if (metadata->generation() != kObjectGeneration) {
    return "metadata().generation() mismatch";
  }
  if (metadata->size() != kObjectSize) return "metadata().size() mismatch";
  if (metadata->finalize_time().seconds() < kBaseFinalizeSeconds) {
    return "metadata().finalize_time() before base timestamp";
  }
  return {};
}

std::string CheckDescriptorReentry(ObjectDescriptorImpl const& descriptor) {
  if (!descriptor.IsOpen()) return "IsOpen() returned false during callback";
  std::string metadata_error = CheckMetadata(descriptor.metadata());
  if (!metadata_error.empty()) return metadata_error;
  if (descriptor.StreamSize() == 0) {
    return "StreamSize() returned 0 during callback";
  }
  return {};
}

struct ReaderDrainResult {
  std::optional<Status> status;
  std::string contents;
  int payload_reentry_count = 0;
  int status_reentry_count = 0;
  std::string reentry_error;
};

ReaderDrainResult DrainBlocking(AsyncReaderConnection& reader) {
  ReaderDrainResult result;
  for (;;) {
    future<AsyncReaderConnection::ReadResponse> pending = reader.Read();
    if (pending.wait_for(kWatchdog) != std::future_status::ready) return result;
    AsyncReaderConnection::ReadResponse response = pending.get();
    if (auto const* status = std::get_if<Status>(&response)) {
      result.status = *status;
      return result;
    }
    Append(result.contents, std::get<ReadPayload>(response));
  }
}

struct ChainedDrainState {
  explicit ChainedDrainState(std::thread::id caller) : caller_thread(caller) {}

  std::thread::id caller_thread;
  std::string contents;
  int payload_reentry_count = 0;
  int status_reentry_count = 0;
  bool payload_ran_off_caller_thread = false;
  bool status_ran_off_caller_thread = false;
  std::string reentry_error;
  std::optional<ObjectDescriptorConnection::ReadParams> nested_range;
  std::unique_ptr<AsyncReaderConnection> nested_reader;
};

future<Status> DrainChainedStep(
    std::weak_ptr<AsyncReaderConnection> const& weak_reader,
    std::weak_ptr<ObjectDescriptorImpl> const& weak_descriptor,
    std::shared_ptr<ChainedDrainState> const& state) {
  std::shared_ptr<AsyncReaderConnection> reader = weak_reader.lock();
  if (!reader) return make_ready_future(Status{});
  return reader->Read().then(
      [weak_reader, weak_descriptor,
       state](future<AsyncReaderConnection::ReadResponse> f) {
        // Lock before `f.get()`: if a watchdog timeout drops the reader while a
        // promise is unsatisfied, calling `f.get()` would hit `ThrowDelegate`
        // under `-fno-exceptions`.
        std::shared_ptr<AsyncReaderConnection> reader = weak_reader.lock();
        if (!reader) return make_ready_future(Status{});
        AsyncReaderConnection::ReadResponse response = f.get();
        auto const* status = std::get_if<Status>(&response);
        bool const off_caller_thread =
            std::this_thread::get_id() != state->caller_thread;
        // Re-enter `ObjectDescriptorImpl` from both payload and terminal
        // continuations so inline deliveries from `OnRead()` confirm `mu_` was
        // released before notifying `ReadRange`.
        if (std::shared_ptr<ObjectDescriptorImpl> descriptor =
                weak_descriptor.lock()) {
          if (status != nullptr) {
            ++state->status_reentry_count;
            state->status_ran_off_caller_thread =
                state->status_ran_off_caller_thread || off_caller_thread;
          } else {
            ++state->payload_reentry_count;
            state->payload_ran_off_caller_thread =
                state->payload_ran_off_caller_thread || off_caller_thread;
            // Register a new range while OnRead() is dispatching the original
            // batch. Waiting here would block delivery of the next response.
            if (state->nested_range && state->payload_reentry_count == 1) {
              state->nested_reader = descriptor->Read(*state->nested_range);
            }
          }
          if (state->reentry_error.empty()) {
            state->reentry_error = CheckDescriptorReentry(*descriptor);
          }
        }
        if (status != nullptr) return make_ready_future(*status);
        Append(state->contents, std::get<ReadPayload>(response));
        return DrainChainedStep(weak_reader, weak_descriptor, state);
      });
}

ReaderDrainResult DrainChained(
    std::shared_ptr<AsyncReaderConnection> const& reader,
    std::shared_ptr<ObjectDescriptorImpl> const& descriptor) {
  auto state = std::make_shared<ChainedDrainState>(std::this_thread::get_id());
  future<Status> done = DrainChainedStep(reader, descriptor, state);
  ReaderDrainResult result;
  if (done.wait_for(kWatchdog) != std::future_status::ready) return result;
  result.status = done.get();
  result.contents = std::move(state->contents);
  result.payload_reentry_count = state->payload_reentry_count;
  result.status_reentry_count = state->status_reentry_count;
  result.reentry_error = std::move(state->reentry_error);
  return result;
}

ObjectDescriptorConnection::ReadParams MakeReadParams(int thread_id,
                                                      int iteration) {
  int const pattern = (thread_id + iteration) % 5;
  switch (pattern) {
    case 0:
      // Full-object bounded read (triggers full-object CRC32C validation).
      return ObjectDescriptorConnection::ReadParams{0, kObjectSize};
    case 1:
      // Full-object unbounded read (`length == 0`).
      return ObjectDescriptorConnection::ReadParams{0, 0};
    case 2: {
      // Bounded interior sub-range.
      std::int64_t const offset =
          1 + (((thread_id * 313) + (iteration * 197)) % (kObjectSize - 600));
      std::int64_t const length =
          200 + (((thread_id * 71) + (iteration * 53)) % 400);
      return ObjectDescriptorConnection::ReadParams{offset, length};
    }
    case 3: {
      // Unbounded suffix read (`length == 0`).
      std::int64_t const offset =
          (kObjectSize / 2) +
          (((thread_id * 173) + (iteration * 89)) % ((kObjectSize / 2) - 250));
      return ObjectDescriptorConnection::ReadParams{offset, 0};
    }
    default: {
      // ReadLast() returns the whole object at and beyond its size.
      if (iteration == 2) return {-kObjectSize, 0};
      if (iteration == 4) return {-kObjectSize - 1, 0};
      // Shorter tails alternate between unbounded and capped reads.
      std::int64_t const tail_bytes =
          300 + (((thread_id * 97) + (iteration * 61)) % 600);
      std::int64_t const length_limit =
          (iteration % 2 == 0) ? 0 : (tail_bytes / 2);
      return ObjectDescriptorConnection::ReadParams{-tail_bytes, length_limit};
    }
  }
}

void WaitUntilSet(std::atomic<bool> const& flag) {
  while (!flag.load(std::memory_order_acquire)) std::this_thread::yield();
}

// Polls `StreamSize()` and `metadata()` while workers run. Kept separate from
// `ObserveIsOpen()` so mutex acquisitions here do not create happens-before
// edges that could hide a missing lock in `IsOpen()` under ThreadSanitizer.
std::string ObserveMetadataAndStreams(ObjectDescriptorImpl const& descriptor,
                                      bool multi_stream,
                                      std::atomic<bool>& ready,
                                      std::atomic<bool> const& go,
                                      std::atomic<bool> const& stop) {
  std::size_t previous_stream_count = descriptor.StreamSize();
  std::string initial_metadata_error = CheckMetadata(descriptor.metadata());
  ready.store(true, std::memory_order_release);
  if (previous_stream_count != 1) return "initial StreamSize() was not 1";
  if (!initial_metadata_error.empty()) return initial_metadata_error;

  WaitUntilSet(go);
  for (;;) {
    bool const last_pass = stop.load(std::memory_order_acquire);
    std::size_t const stream_count = descriptor.StreamSize();
    if (!multi_stream && stream_count != 1) {
      return "StreamSize() changed from 1 with multi-stream disabled";
    }
    if (multi_stream && stream_count < previous_stream_count) {
      return "StreamSize() decreased during steady multi-stream run";
    }
    previous_stream_count = stream_count;
    std::string metadata_error = CheckMetadata(descriptor.metadata());
    if (!metadata_error.empty()) return metadata_error;
    if (last_pass) return {};
    std::this_thread::yield();
  }
}

// Polls only `IsOpen()` through both the worker loop and `Cancel()`, exiting
// only once `IsOpen()` returns false (or the watchdog expires). Because this
// thread acquires no other descriptor lock and reads no atomic released after
// `Cancel()`, ThreadSanitizer reports a race if `IsOpen()` drops `mu_`.
std::string ObserveIsOpen(ObjectDescriptorImpl const& descriptor,
                          std::atomic<bool>& ready, std::atomic<bool> const& go,
                          std::atomic<bool> const& cancel_started) {
  bool const initially_open = descriptor.IsOpen();
  ready.store(true, std::memory_order_release);
  if (!initially_open) return "IsOpen() was false before workers started";
  WaitUntilSet(go);

  std::chrono::steady_clock::time_point cancel_deadline;
  bool cancel_seen = false;
  for (;;) {
    bool const open = descriptor.IsOpen();
    if (!open) {
      if (!cancel_started.load(std::memory_order_acquire)) {
        return "IsOpen() returned false before Cancel() started";
      }
      for (int i = 0; i != 8; ++i) {
        if (descriptor.IsOpen()) {
          return "IsOpen() returned true after returning false";
        }
      }
      return {};
    }
    if (cancel_started.load(std::memory_order_acquire)) {
      if (!cancel_seen) {
        cancel_seen = true;
        cancel_deadline = std::chrono::steady_clock::now() + kWatchdog;
      } else if (std::chrono::steady_clock::now() >= cancel_deadline) {
        return "IsOpen() stayed true after Cancel()";
      }
    }
    std::this_thread::yield();
  }
}

std::string RunSingleRead(
    std::shared_ptr<ObjectDescriptorImpl> const& descriptor,
    std::string const& expected_contents, int thread_id, int iteration) {
  // Call `MakeSubsequentStream()` before `Read()` (matching `ObjectDescriptor`)
  // in both single-stream and multi-stream modes so the disabled-option guard
  // and concurrent opening-placeholder routing are both exercised under load.
  if ((thread_id + iteration) % 4 == 0) descriptor->MakeSubsequentStream();

  ObjectDescriptorConnection::ReadParams const params =
      MakeReadParams(thread_id, iteration);
  std::unique_ptr<AsyncReaderConnection> reader = descriptor->Read(params);
  if (!reader) return "Read() returned null reader";

  bool const use_chained = (iteration % 2 == 1);
  ReaderDrainResult result;
  if (use_chained) {
    std::shared_ptr<AsyncReaderConnection> shared_reader(std::move(reader));
    result = DrainChained(shared_reader, descriptor);
  } else {
    result = DrainBlocking(*reader);
  }

  if (!result.status.has_value()) {
    return "reader Read() timed out at thread " + std::to_string(thread_id) +
           " iter " + std::to_string(iteration);
  }
  if (!result.status->ok()) {
    return "reader failed with " + result.status->message() + " at thread " +
           std::to_string(thread_id) + " iter " + std::to_string(iteration);
  }
  if (use_chained && !result.reentry_error.empty()) return result.reentry_error;
  if (use_chained &&
      (result.payload_reentry_count == 0 || result.status_reentry_count != 1)) {
    return "chained callbacks did not re-enter on both payload and status";
  }
  // Check the tail boundary independently of the fake's ResolveRange().
  std::string const expected =
      params.start <= -kObjectSize && params.length == 0
          ? expected_contents
          : ExpectedSlice(expected_contents, params);
  if (result.contents != expected) {
    return "data mismatch at thread " + std::to_string(thread_id) + " iter " +
           std::to_string(iteration) + ": got " +
           std::to_string(result.contents.size()) + " bytes, expected " +
           std::to_string(expected.size());
  }
  return {};
}

std::string RunReadWorker(
    std::shared_ptr<ObjectDescriptorImpl> const& descriptor,
    std::string const& expected_contents, int thread_id, int reads_per_thread,
    std::atomic<bool> const& go) {
  WaitUntilSet(go);
  for (int i = 0; i != reads_per_thread; ++i) {
    std::string error =
        RunSingleRead(descriptor, expected_contents, thread_id, i);
    if (!error.empty()) return error;
    if ((thread_id + i) % 3 == 0) {
      if (!descriptor->IsOpen()) {
        return "IsOpen() returned false during worker loop";
      }
      std::string metadata_error = CheckMetadata(descriptor->metadata());
      if (!metadata_error.empty()) return metadata_error;
      if (descriptor->StreamSize() == 0) {
        return "StreamSize() returned 0 during worker loop";
      }
    }
  }
  return {};
}

std::string DrainSeedRead(AsyncReaderConnection& reader,
                          std::string const& expected_contents) {
  ReaderDrainResult result = DrainBlocking(reader);
  if (!result.status.has_value()) return "seed Read() timed out";
  if (!result.status->ok()) {
    return "seed Read() failed with " + result.status->message();
  }
  if (result.contents != expected_contents) {
    return "seed Read() data mismatch: got " +
           std::to_string(result.contents.size()) + " bytes, expected " +
           std::to_string(expected_contents.size());
  }
  return {};
}

// Release the hold even when a fatal seed assertion skips the worker phase.
class InitialStreamReadHoldGuard {
 public:
  explicit InitialStreamReadHoldGuard(FakeBidiReadService& service)
      : service_(service) {
    service_.SetHoldInitialStreamReads(true);
  }
  ~InitialStreamReadHoldGuard() { Release(); }

  InitialStreamReadHoldGuard(InitialStreamReadHoldGuard const&) = delete;
  InitialStreamReadHoldGuard& operator=(InitialStreamReadHoldGuard const&) =
      delete;

  void Release() {
    if (!held_) return;
    held_ = false;
    service_.SetHoldInitialStreamReads(false);
  }

 private:
  FakeBidiReadService& service_;
  bool held_ = true;
};

// Deterministically delivers one multi-range response on stream 1 before
// workers start, proving:
// 1. Both payload and terminal `.then()` continuations re-enter the descriptor
//    during `DeliverRangeData()` rather than from pre-buffered data.
// 2. `OnRead()` dispatches multiple distinct `read_id`s from a single response.
// 3. `OnRead()` applies metadata and read-handle updates beyond `Start()`.
void VerifySeedDeliveryPhase(
    CompletionMode mode, FakeBidiReadService& service,
    std::shared_ptr<ObjectDescriptorImpl> const& descriptor) {
  InitialStreamReadHoldGuard hold(service);
  auto chained_reader = std::shared_ptr<AsyncReaderConnection>(
      descriptor->Read({0, kSeedSingleChunkBytes}));
  ASSERT_THAT(chained_reader, NotNull());
  std::unique_ptr<AsyncReaderConnection> second_reader =
      descriptor->Read({kSeedSingleChunkBytes, kSeedSingleChunkBytes});
  ASSERT_THAT(second_reader, NotNull());
  ASSERT_TRUE(service.WaitForInitialStreamRegisteredRanges(2, kWatchdog))
      << "initial stream did not register both seed ranges";

  auto chained_state =
      std::make_shared<ChainedDrainState>(std::this_thread::get_id());
  std::int64_t constexpr kNestedOffset = 2 * kSeedSingleChunkBytes;
  chained_state->nested_range = ObjectDescriptorConnection::ReadParams{
      kNestedOffset, kSeedSingleChunkBytes};
  future<Status> chained_done =
      DrainChainedStep(chained_reader, descriptor, chained_state);
  // Stream 1 is still held, so `ReadRange::Read()` must have parked `wait_`
  // rather than firing either continuation synchronously from buffered data.
  EXPECT_EQ(chained_state->payload_reentry_count, 0);
  EXPECT_EQ(chained_state->status_reentry_count, 0);

  hold.Release();
  if (mode == CompletionMode::kInline) {
    EXPECT_EQ(chained_done.wait_for(std::chrono::seconds(0)),
              std::future_status::ready)
        << "inline delivery did not complete chained seed read synchronously";
  }
  ASSERT_EQ(chained_done.wait_for(kWatchdog), std::future_status::ready)
      << "chained seed Read() timed out";
  EXPECT_THAT(chained_done.get(), IsOk());
  EXPECT_EQ(chained_state->contents,
            service.contents().substr(0, kSeedSingleChunkBytes));
  EXPECT_THAT(chained_state->reentry_error, IsEmpty());
  EXPECT_EQ(chained_state->payload_reentry_count, 1);
  EXPECT_EQ(chained_state->status_reentry_count, 1);
  bool const expect_background = mode == CompletionMode::kCompletionQueue;
  EXPECT_EQ(chained_state->payload_ran_off_caller_thread, expect_background);
  EXPECT_EQ(chained_state->status_ran_off_caller_thread, expect_background);

  ASSERT_THAT(DrainSeedRead(*second_reader,
                            service.contents().substr(kSeedSingleChunkBytes,
                                                      kSeedSingleChunkBytes)),
              IsEmpty());
  EXPECT_GE(service.MaxRangesPerResponse(), 2);
  ASSERT_THAT(chained_state->nested_reader, NotNull());
  std::string const nested_contents =
      service.contents().substr(kNestedOffset, kSeedSingleChunkBytes);
  ASSERT_THAT(DrainSeedRead(*chained_state->nested_reader, nested_contents),
              IsEmpty());

  std::optional<google::storage::v2::Object> const updated_metadata =
      descriptor->metadata();
  ASSERT_TRUE(updated_metadata.has_value());
  EXPECT_EQ(updated_metadata->finalize_time().seconds(),
            kFirstUpdateMetadataSeconds);
}

void RunConcurrentReadsAndCancel(
    bool multi_stream, std::shared_ptr<FakeBidiReadService> const& service,
    std::shared_ptr<ObjectDescriptorImpl> const& descriptor) {
  std::atomic<bool> metadata_observer_ready{false};
  std::atomic<bool> is_open_observer_ready{false};
  std::atomic<bool> go{false};
  std::atomic<bool> stop_metadata{false};
  std::atomic<bool> cancel_started{false};
  std::string metadata_observer_violation;
  std::string is_open_observer_violation;

  std::thread metadata_observer([&] {
    metadata_observer_violation = ObserveMetadataAndStreams(
        *descriptor, multi_stream, metadata_observer_ready, go, stop_metadata);
  });
  std::thread is_open_observer([&] {
    is_open_observer_violation =
        ObserveIsOpen(*descriptor, is_open_observer_ready, go, cancel_started);
  });

  WaitUntilSet(metadata_observer_ready);
  WaitUntilSet(is_open_observer_ready);

  // Deterministically saturate stream 1 so the 5th read triggers a piggybacked
  // secondary `Open()` carrying the updated read handle, and also exercise an
  // explicit `MakeSubsequentStream()` call while streams are held busy.
  std::vector<std::unique_ptr<AsyncReaderConnection>> seed_readers;
  if (multi_stream) {
    seed_readers.reserve(6);
    service->SetHoldInitialStreamReads(true);
    for (int i = 0; i < 4; ++i) {
      seed_readers.push_back(descriptor->Read({0, kObjectSize}));
    }
    // 5th read saturates stream 1 and opens stream 2 via piggybacked Open().
    seed_readers.push_back(descriptor->Read({0, kObjectSize}));
    EXPECT_THAT(service->FirstSubsequentOpenReadHandle(),
                Optional(std::string(kFirstUpdateReadHandle)));
    descriptor->MakeSubsequentStream();
    seed_readers.push_back(descriptor->Read({0, kObjectSize}));
    service->SetHoldInitialStreamReads(false);
  }

  int const worker_count = WorkerThreadCount();
  int const reads_per_thread = ReadsPerThread();
  std::vector<std::string> worker_errors(
      static_cast<std::size_t>(worker_count));
  std::vector<std::thread> workers;
  workers.reserve(static_cast<std::size_t>(worker_count));
  for (int worker_id = 0; worker_id != worker_count; ++worker_id) {
    workers.emplace_back([&, worker_id] {
      worker_errors[static_cast<std::size_t>(worker_id)] = RunReadWorker(
          descriptor, service->contents(), worker_id, reads_per_thread, go);
    });
  }
  go.store(true, std::memory_order_release);
  for (auto& seed_reader : seed_readers) {
    EXPECT_THAT(DrainSeedRead(*seed_reader, service->contents()), IsEmpty());
  }
  for (std::thread& worker : workers) worker.join();
  EXPECT_TRUE(service->WaitForPendingOpens(kWatchdog))
      << "pending Open() did not complete after workers finished";
  stop_metadata.store(true, std::memory_order_release);
  metadata_observer.join();

  EXPECT_THAT(metadata_observer_violation, IsEmpty());
  for (int worker_id = 0; worker_id != worker_count; ++worker_id) {
    EXPECT_THAT(worker_errors[static_cast<std::size_t>(worker_id)], IsEmpty())
        << "worker " << worker_id;
  }
  if (multi_stream) {
    EXPECT_GE(descriptor->StreamSize(), std::size_t{2});
    EXPECT_GE(service->OpenedStreamCount(), 2);
    EXPECT_GE(service->PiggybackedOpenCount(), 1);
    EXPECT_GE(service->StreamsThatServedRangesCount(), 2);
  } else {
    EXPECT_EQ(descriptor->StreamSize(), std::size_t{1});
    EXPECT_EQ(service->OpenedStreamCount(), 1);
    EXPECT_EQ(service->StreamsThatServedRangesCount(), 1);
    std::optional<google::storage::v2::Object> const final_metadata =
        descriptor->metadata();
    EXPECT_TRUE(final_metadata.has_value());
    if (final_metadata.has_value()) {
      EXPECT_GT(final_metadata->finalize_time().seconds(),
                kFirstUpdateMetadataSeconds);
    }
  }

  cancel_started.store(true, std::memory_order_release);
  descriptor->Cancel();
  is_open_observer.join();
  EXPECT_THAT(is_open_observer_violation, IsEmpty());
}

void RunSteadyStateTest(CompletionMode mode, bool multi_stream) {
  internal::AutomaticallyCreatedBackgroundThreads bg(kCompletionThreads);
  auto service = std::make_shared<FakeBidiReadService>(bg.cq(), mode);

  Options options;
  options.set<storage::EnableMultiStreamOptimizationOption>(multi_stream);
  options.set<storage::DownloadChecksumValidationOption>(
      storage::ChecksumAlgorithm::kCrc32c);

  google::storage::v2::BidiReadObjectSpec spec;
  spec.set_bucket(std::string(kBucketName));
  spec.set_object(std::string(kObjectName));
  spec.set_generation(kObjectGeneration);

  OpenStreamResult initial = service->OpenInitial();
  std::shared_ptr<OpenStream> initial_stream = std::move(initial.stream);
  Response initial_response = std::move(initial.first_response);
  auto descriptor = std::make_shared<ObjectDescriptorImpl>(
      bg.cq(), storage::LimitedErrorCountResumePolicy(0)(),
      [service](Request request) { return service->Open(std::move(request)); },
      std::move(spec), std::move(initial_stream), std::move(options),
      [] { return true; });
  descriptor->Start(std::move(initial_response));

  VerifySeedDeliveryPhase(mode, *service, descriptor);
  if (::testing::Test::HasFatalFailure()) {
    descriptor->Cancel();
  } else {
    RunConcurrentReadsAndCancel(multi_stream, service, descriptor);
  }
  EXPECT_FALSE(descriptor->IsOpen());
  descriptor.reset();

  EXPECT_TRUE(service->WaitForAllStreamsFinished(kWatchdog))
      << "not all streams completed Finish() after Cancel()";
  // An inline Finish() can signal completion before its callback returns.
  bg.Shutdown();
  service->ReleaseCompletionQueue();
  EXPECT_THAT(service->ContractViolations(), IsEmpty());
}

class ObjectDescriptorImplMultiThreadedTest
    : public ::testing::TestWithParam<CompletionMode> {};

/// @test Concurrent ranged, full-object, and tail reads on a single stream
/// deliver exact bytes without races while `MakeSubsequentStream()` stays a
/// no-op and `metadata()`, `IsOpen()`, and `StreamSize()` run concurrently.
TEST_P(ObjectDescriptorImplMultiThreadedTest,
       SingleStreamReadsDeliverExactData) {
  RunSteadyStateTest(GetParam(), /*multi_stream=*/false);
}

/// @test Concurrent reads and `MakeSubsequentStream()` calls open and use
/// multiple streams concurrently, delivering exact bytes with a monotonic
/// stream count and clean teardown of all opened streams.
TEST_P(ObjectDescriptorImplMultiThreadedTest,
       MultiStreamReadsDeliverExactData) {
  RunSteadyStateTest(GetParam(), /*multi_stream=*/true);
}

INSTANTIATE_TEST_SUITE_P(
    CompletionModes, ObjectDescriptorImplMultiThreadedTest,
    ::testing::Values(CompletionMode::kCompletionQueue,
                      CompletionMode::kInline),
    [](::testing::TestParamInfo<CompletionMode> const& info) {
      return ToString(info.param);
    });

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

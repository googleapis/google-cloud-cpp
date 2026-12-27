// Copyright 2024 Google LLC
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

#include "google/cloud/storage/internal/async/object_descriptor_impl.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/internal/async/checksum_helpers.h"
#include "google/cloud/storage/internal/async/handle_redirect_error.h"
#include "google/cloud/storage/internal/async/multi_stream_manager.h"
#include "google/cloud/storage/internal/async/object_descriptor_reader_tracing.h"
#include "google/cloud/storage/internal/async/options.h"
#include "google/cloud/storage/internal/async/read_range.h"
#include "google/cloud/storage/internal/grpc/object_metadata_parser.h"
#include "google/cloud/storage/internal/grpc/scale_stall_timeout.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/hash_function_impl.h"
#include "google/cloud/storage/internal/hash_validator.h"
#include "google/cloud/storage/internal/hash_validator_impl.h"
#include "google/cloud/storage/internal/hash_values.h"
#include "google/cloud/storage/internal/retry_logging.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/grpc_error_delegate.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/opentelemetry.h"
#include "google/rpc/status.pb.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

namespace {

// Close a stream that was opened but will not be used. `OpenStream::Cancel()`
// cancels the RPC and calls `Finish()` once no operations are pending, so the
// call completes instead of being abandoned.
void CloseUnusedStream(StatusOr<OpenStreamResult> const& result) {
  if (result && result->stream) result->stream->Cancel();
}

// Cancel an open whose result will not be used, and close the stream if it
// opens anyway. Must be invoked without holding any lock the continuations of
// @p pending acquire: both `cancel()` and `then()` may run them inline.
void CancelUnusedOpen(future<StatusOr<OpenStreamResult>> pending) {
  if (!pending.valid()) return;
  pending.cancel();
  pending.then(
      [](future<StatusOr<OpenStreamResult>> f) { CloseUnusedStream(f.get()); });
}

std::chrono::milliseconds SanitizeMinStallTimeout(
    StallRecoveryConfig const& config) {
  if (config.min_stall_timeout <= std::chrono::milliseconds(0) ||
      config.bucket_delay == nullptr) {
    return std::chrono::milliseconds(0);
  }
  return (std::min)(DynamicDelay::kHardMaxDelay, config.min_stall_timeout);
}

std::shared_ptr<DynamicDelay> SelectBucketDelay(
    std::chrono::milliseconds min_stall_timeout,
    std::shared_ptr<DynamicDelay> bucket_delay) {
  if (min_stall_timeout <= std::chrono::milliseconds(0)) return nullptr;
  return bucket_delay;
}

std::shared_ptr<google::cloud::internal::SteadyClock> MakeStallRecoveryClock(
    std::shared_ptr<DynamicDelay> const& bucket_delay,
    std::shared_ptr<google::cloud::internal::SteadyClock> clock) {
  if (bucket_delay == nullptr) return nullptr;
  if (clock != nullptr) return clock;
  return std::make_shared<google::cloud::internal::SteadyClock>();
}

enum class InitialReadRangesCacheStatus {
  kNone,
  kMiss,
  kHit,
  kEvicted,
};

std::string_view CacheStatusToString(InitialReadRangesCacheStatus status) {
  switch (status) {
    case InitialReadRangesCacheStatus::kHit:
      return "HIT";
    case InitialReadRangesCacheStatus::kEvicted:
      return "EVICTED";
    case InitialReadRangesCacheStatus::kMiss:
      return "MISS";
    case InitialReadRangesCacheStatus::kNone:
      return "";
  }
  return "INVALID_STATUS";
}

// Calculate the download limit (number of bytes to read) based on GCS range
// read semantics:
// 1. If `length < 0`, the range is invalid and the service rejects it with
//    `OUT_OF_RANGE`. Keep `length` as is, so a resume sends the same range
//    instead of turning it into a full-object or tail read.
// 2. If `start < 0`, this is a tail read starting `|start|` bytes before EOF
//    (clamping `INT64_MIN` to `INT64_MAX` to avoid signed overflow). If
//    `length > 0`, read at most `min(length, |start|)` bytes; otherwise read
//    through EOF (`|start|` bytes).
// 3. If `start >= 0` and `length > 0`, this is a bounded range request. The
//    limit is `length`.
// 4. Otherwise (`start >= 0` and `length == 0`), the read is unbounded (read to
//    end of object) and the limit is unset (`std::nullopt`).
std::optional<std::int64_t> NormalizeReadLimit(std::int64_t start,
                                               std::int64_t length) {
  if (length < 0) return length;
  if (start < 0) {
    std::int64_t const tail =
        start == (std::numeric_limits<std::int64_t>::min)()
            ? (std::numeric_limits<std::int64_t>::max)()
            : -start;
    if (length > 0) return (std::min)(length, tail);
    return tail;
  }
  if (length > 0) return length;
  return std::nullopt;
}

// Full-object checksum validation (both CRC32C and MD5) is only supported for
// full-object reads (starting at offset 0 and reading the entire object) of
// finalized objects.
//
// For unfinalized objects, full-object checksum validation is bypassed
// because the object size and checksums can dynamically change as data is
// appended, while chunk-level CRC32C validation continues to protect data on
// the wire.
//
// Note that MD5 validation is not supported for partial/ranged reads because
// GCS does not compute or send chunk-level MD5 checksums (unlike CRC32C,
// which is validated per-chunk on the gRPC layer).
bool IsFullObjectRead(google::storage::v2::Object const& metadata,
                      std::int64_t offset, std::int64_t length) {
  return metadata.has_finalize_time() && offset == 0 &&
         (length == 0 || length >= metadata.size());
}

bool MatchReadRangeErrors(
    MultiStreamManager<ReadStream, ReadRange>::Stream& stream_entry,
    google::storage::v2::BidiReadObjectError const& error,
    std::vector<std::pair<std::int64_t, Status>>& notify) {
  bool matched = false;
  for (auto const& re : error.read_range_errors()) {
    if (stream_entry.active_ranges.count(re.read_id()) != 0) {
      notify.emplace_back(re.read_id(), MakeStatusFromRpcError(re.status()));
      matched = true;
    } else if (stream_entry.stream->cancelled_read_ids.erase(re.read_id()) !=
               0) {
      matched = true;
    }
  }
  return matched;
}

bool IsQueuedRange(ReadStream const& rs, std::int64_t id) {
  auto const& queued = rs.next_request.read_ranges();
  return std::any_of(queued.begin(), queued.end(),
                     [id](google::storage::v2::ReadRange const& r) {
                       return r.read_id() == id;
                     });
}

bool IsIdleEstablishedStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  ReadStream const* rs = s.stream.get();
  return rs != nullptr && s.active_ranges.empty() &&
         rs->cancelled_read_ids.empty() && !rs->write_pending &&
         !rs->resuming && !rs->finish_pending && !rs->opening;
}

constexpr std::array<int, 3> kStallBackoffMultipliers = {1, 2, 4};

}  // namespace

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactory make_stream,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok)
    : ObjectDescriptorImpl(std::move(cq), std::move(resume_policy),
                           std::move(make_stream), std::move(read_object_spec),
                           std::move(stream), std::move(options),
                           std::move(transport_ok), StallRecoveryConfig{}) {}

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactory make_stream,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok, StallRecoveryConfig stall_recovery)
    // Empty clean-resume and subsequent-stream factories fall back to
    // `make_stream` so every open behaves the same way.
    : ObjectDescriptorImpl(
          std::move(cq), std::move(resume_policy),
          [&make_stream] {
            OpenStreamFactories factories;
            factories.make_stream = std::move(make_stream);
            return factories;
          }(),
          std::move(read_object_spec), std::move(stream), std::move(options),
          std::move(transport_ok), std::move(stall_recovery)) {}

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactories factories,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok)
    : ObjectDescriptorImpl(std::move(cq), std::move(resume_policy),
                           std::move(factories), std::move(read_object_spec),
                           std::move(stream), std::move(options),
                           std::move(transport_ok), StallRecoveryConfig{}) {}

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactories factories,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok, StallRecoveryConfig stall_recovery)
    : cq_(std::move(cq)),
      resume_policy_prototype_(std::move(resume_policy)),
      make_stream_(std::move(factories.make_stream)),
      make_clean_resume_stream_(std::move(factories.make_clean_resume_stream)),
      make_subsequent_stream_(std::move(factories.make_subsequent_stream)),
      read_object_spec_(std::move(read_object_spec)),
      options_(std::move(options)),
      has_initial_read_ranges_(options_.has<ReadRangesOption>()),
      transport_ok_(std::move(transport_ok)),
      download_stall_timeout_(ScaleDownloadStallTimeout(options_)),
      min_stall_timeout_(SanitizeMinStallTimeout(stall_recovery)),
      bucket_delay_(SelectBucketDelay(min_stall_timeout_,
                                      std::move(stall_recovery.bucket_delay))),
      clock_(MakeStallRecoveryClock(bucket_delay_,
                                    std::move(stall_recovery.clock))) {
  auto initial_read_stream = std::make_shared<ReadStream>(
      std::move(stream), resume_policy_prototype_->clone());
  // Notify the resume policy that the initial stream was established
  // successfully.
  initial_read_stream->resume_policy->OnStartSuccess();
  stream_manager_ = std::make_unique<StreamManager>(
      []() -> std::shared_ptr<ReadStream> { return nullptr; },  // NOLINT
      std::move(initial_read_stream));
  // Initialize the pacing limit from options if configured.
  if (options_.has<PreWarmBufferLimitOption>()) {
    max_prewarmed_buffer_size_ = options_.get<PreWarmBufferLimitOption>();
  }
  // If pre-warmed ranges are specified, initialize their `ReadRange` objects,
  // register them as active on the initial stream, and cache them.
  if (options_.has<ReadRangesOption>()) {
    auto const& ranges = options_.get<ReadRangesOption>();
    auto it = stream_manager_->GetFirstStream();
    if (it != stream_manager_->End()) {
      auto deduped_ranges = DeduplicateRanges(ranges);
      pending_metadata_ranges_.reserve(deduped_ranges.size());
      for (auto const& dr : deduped_ranges) {
        auto range_key = std::make_pair(dr.config.offset, dr.config.length);
        // Object metadata is not available until `Start()` processes the first
        // response, so wire per-chunk CRC32C validation immediately and upgrade
        // qualifying full-object ranges once `metadata_` arrives in `OnRead()`.
        auto range = std::make_shared<ReadRange>(
            dr.config.offset,
            NormalizeReadLimit(dr.config.offset, dr.config.length),
            CreateHashFunction(/*is_full_read=*/false),
            storage::internal::CreateNullHashValidator(),
            read_object_spec_.bucket(), read_object_spec_.object());
        // Registering on the stream allows `OnRead` to route incoming data to
        // these ranges.
        it->active_ranges.emplace(dr.read_id, range);
        if (StallRecoveryEnabled()) {
          // Do not populate `sent_at`: `OpenObject` already received
          // `first_response` before this constructor ran, so stamping `Now()`
          // here would feed ~0ns TTFB samples during `Start(first_response)`.
          it->stream->range_timings.emplace(
              dr.read_id,
              ReadStream::RangeTiming{it->stream->slow_epoch, std::nullopt});
        }
        // Cache them so subsequent `Read()` calls can claim them.
        auto [cache_it, inserted] = prewarmed_ranges_.emplace(
            range_key, PrewarmedRange{range, dr.read_id});
        // Mark them as unclaimed for pacing checks and store the iterator.
        unclaimed_ranges_.emplace(dr.read_id, UnclaimedRangeState{0, cache_it});
        pending_metadata_ranges_.push_back(
            PendingMetadataRange{dr.config.offset, dr.config.length, range});
      }
      // Ensure new dynamically requested ranges use IDs that don't conflict
      // with pre-warmed ones.
      if (!deduped_ranges.empty()) {
        read_id_generator_ = deduped_ranges.back().read_id;
      }
    }
  }
}

ObjectDescriptorImpl::~ObjectDescriptorImpl() { Cancel(); }

void ObjectDescriptorImpl::Start(
    google::storage::v2::BidiReadObjectResponse first_response) {
  std::unique_lock<std::mutex> lk(mu_);
  auto it = stream_manager_->GetFirstStream();
  if (it == stream_manager_->End()) return;
  std::shared_ptr<ReadStream> read_stream = it->stream;
  std::shared_ptr<OpenStream> current_stream = read_stream->stream;
  lk.unlock();
  OnRead(read_stream, current_stream, std::move(first_response));
}

bool ObjectDescriptorImpl::IsOpen() const {
  {
    std::scoped_lock<std::mutex> lk(mu_);
    if (cancelled_) return false;
    if (stream_manager_->Empty()) return false;
  }
  return !transport_ok_ || transport_ok_();
}

void ObjectDescriptorImpl::Cancel() {
  // An inline callback may release the last external owner before we use
  // `cq_`. In the destructor the weak pointer is already expired.
  std::shared_ptr<ObjectDescriptorImpl> const self = weak_from_this().lock();
  std::vector<std::shared_ptr<ReadStream>> streams;
  std::vector<std::shared_ptr<ReadRange>> active_ranges;
  std::unordered_map<std::int64_t, future<void>> pending_opens;
  {
    std::scoped_lock<std::mutex> lk(mu_);
    if (cancelled_) return;
    cancelled_ = true;
    if (stream_manager_) {
      // Detach all ranges (including any parked on opening placeholders) and
      // snapshot every stream before releasing `mu_`. Opening placeholders have
      // a null `OpenStream`, so `ReadStream::Cancel()` is a no-op for them.
      active_ranges = stream_manager_->TakeActiveRanges();
      streams = stream_manager_->GetStreams();
    }
    pending_opens.swap(pending_opens_);
  }
  // Cancelling a stream or an open can run a continuation that takes `mu_`.
  for (std::shared_ptr<ReadStream> const& stream : streams) {
    stream->Cancel();
  }
  for (auto& [id, open] : pending_opens) {
    if (open.valid()) open.cancel();
  }
  if (active_ranges.empty()) return;
  // Once `cancelled_` is set `OnFinish()` no longer completes ranges, and once
  // this object is destroyed no stream callback reaches it. Complete the
  // detached ranges here, or their readers wait forever.
  //
  // `RunAsyncOrInline()` and not `RunAsync()`: the latter may drop the function
  // once the completion queue is shut down, and these notifications must run.
  Status status = internal::CancelledError(
      "the ObjectDescriptor was destroyed before the read completed",
      GCP_ERROR_INFO());
  internal::RunAsyncOrInline(
      cq_, [ranges = std::move(active_ranges), status = std::move(status)] {
        for (std::shared_ptr<ReadRange> const& range : ranges) {
          range->OnFinish(status);
        }
      });
}

std::optional<google::storage::v2::Object> ObjectDescriptorImpl::metadata()
    const {
  std::unique_lock<std::mutex> lk(mu_);
  return metadata_;
}

void ObjectDescriptorImpl::TrackPendingOpen(
    future<StatusOr<OpenStreamResult>> pending, OnOpen on_open) {
  std::unique_lock<std::mutex> lk(mu_);
  if (cancelled_) {
    lk.unlock();
    CancelUnusedOpen(std::move(pending));
    return;
  }
  std::int64_t const id = ++pending_open_id_generator_;
  pending_opens_.emplace(id, future<void>{});
  // `then()` runs the continuation inline if `pending` is already satisfied,
  // and the continuation acquires `mu_`.
  lk.unlock();
  future<void> done =
      pending.then([w = WeakFromThis(), id, on_open = std::move(on_open)](
                       future<StatusOr<OpenStreamResult>> f) {
        StatusOr<OpenStreamResult> result = f.get();
        std::shared_ptr<ObjectDescriptorImpl> self = w.lock();
        if (!self) {
          CloseUnusedStream(result);
          return;
        }
        {
          std::scoped_lock<std::mutex> self_lock(self->mu_);
          self->pending_opens_.erase(id);
        }
        on_open(*self, std::move(result));
      });
  lk.lock();
  if (cancelled_) {
    // `Cancel()` ran while `mu_` was released and could not reach `done`.
    lk.unlock();
    done.cancel();
    return;
  }
  // If the entry is gone the continuation already ran.
  auto it = pending_opens_.find(id);
  if (it != pending_opens_.end()) it->second = std::move(done);
}

ObjectDescriptorImpl::StreamIterator ObjectDescriptorImpl::SelectStreamForRead(
    std::unique_lock<std::mutex> const&) {
  // Prefer an already-open idle stream (zero open RTT and zero contention).
  auto it = stream_manager_->GetLeastBusyStream(IsIdleEstablishedStream);
  if (it != stream_manager_->End()) return it;
  // Next prefer an unclaimed opening placeholder or the least-busy established
  // stream that is neither resuming, waiting on `Finish()`, nor draining
  // cancelled/evicted ranges. Once a placeholder claims its triggering range,
  // subsequent reads skip it in favor of already-open streams.
  it = stream_manager_->GetLeastBusyStream([](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && !rs->resuming && !rs->finish_pending &&
           rs->cancelled_read_ids.empty() &&
           (!rs->opening || s.active_ranges.empty());
  });
  if (it != stream_manager_->End()) return it;
  // Fall back to a non-resuming, non-finishing draining stream, then a
  // reconnecting stream, then a claimed opening placeholder, and finally any
  // remaining stream (such as a finishing stream).
  it = stream_manager_->GetLeastBusyStream([](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && !rs->opening && !rs->resuming &&
           !rs->finish_pending;
  });
  if (it != stream_manager_->End()) return it;
  it = stream_manager_->GetLeastBusyStream([](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && rs->resuming;
  });
  if (it != stream_manager_->End()) return it;
  it = stream_manager_->GetLeastBusyStream([](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && rs->opening;
  });
  if (it != stream_manager_->End()) return it;
  return stream_manager_->GetLeastBusyStream();
}

ObjectDescriptorImpl::StreamIterator
ObjectDescriptorImpl::SelectStreamForFailover(
    std::unique_lock<std::mutex> const&) {
  // Prefer an established non-resuming, non-finishing, non-draining stream,
  // then a draining established stream, then a reconnecting stream, then
  // another opening placeholder, and finally a finishing established stream.
  auto it =
      stream_manager_->GetLeastBusyStream([](StreamManager::Stream const& s) {
        ReadStream const* rs = s.stream.get();
        return rs != nullptr && !rs->opening && !rs->resuming &&
               !rs->finish_pending && rs->cancelled_read_ids.empty();
      });
  if (it != stream_manager_->End()) return it;
  it = stream_manager_->GetLeastBusyStream([](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && !rs->opening && !rs->resuming &&
           !rs->finish_pending;
  });
  if (it != stream_manager_->End()) return it;
  it = stream_manager_->GetLeastBusyStream([](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && !rs->opening && rs->resuming;
  });
  if (it != stream_manager_->End()) return it;
  it = stream_manager_->GetLeastBusyStream([](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && rs->opening;
  });
  if (it != stream_manager_->End()) return it;
  return stream_manager_->GetLeastBusyStream();
}

void ObjectDescriptorImpl::MakeSubsequentStream() {
  if (!options_.get<storage::EnableMultiStreamOptimizationOption>()) {
    // Do nothing if multi-stream optimization is disabled.
    return;
  }

  std::unique_lock<std::mutex> lk(mu_);
  // Do not open new streams if the descriptor was cancelled or all existing
  // streams have already failed permanently.
  if (cancelled_ || stream_manager_->Empty()) return;
  // Reuse an idle established stream if possible. Streams undergoing
  // reconnection (`resuming`), waiting on `Finish()` (`finish_pending`),
  // draining cancelled/evicted ranges, or still opening (`opening`) are not
  // reused here.
  if (stream_manager_->ReuseIdleStreamToFront(IsIdleEstablishedStream)) {
    return;
  }
  // Register an opening placeholder in `stream_manager_` so the triggering
  // `Read()` routes to the new stream instead of piling onto an existing busy
  // stream.
  std::shared_ptr<ReadStream> placeholder =
      std::make_shared<ReadStream>(nullptr, resume_policy_prototype_->clone());
  placeholder->opening = true;
  stream_manager_->AddStream(placeholder);

  google::storage::v2::BidiReadObjectRequest request;
  *request.mutable_read_object_spec() = read_object_spec_;
  OpenStreamFactory const* factory =
      make_subsequent_stream_ ? &make_subsequent_stream_ : &make_stream_;
  // Defensively keep `*this` alive across the factory call before calling
  // `TrackPendingOpen()`.
  std::shared_ptr<ObjectDescriptorImpl> self = shared_from_this();
  lk.unlock();

  self->TrackPendingOpen((*factory)(std::move(request)),
                         [placeholder = std::move(placeholder)](
                             ObjectDescriptorImpl& descriptor,
                             StatusOr<OpenStreamResult> stream_result) {
                           descriptor.OnSubsequentStream(
                               placeholder, std::move(stream_result));
                         });
}

void ObjectDescriptorImpl::OnSubsequentStreamFailure(
    std::unique_lock<std::mutex> lk, StreamIterator it, Status const& status) {
  std::shared_ptr<ReadStream> failed_stream = it->stream;
  std::unordered_map<std::int64_t, std::shared_ptr<ReadRange>> ranges =
      stream_manager_->RemoveStreamAndExtractRanges(it);
  std::vector<std::pair<std::int64_t, std::shared_ptr<ReadRange>>> pending;
  pending.reserve(ranges.size());
  for (auto& [id, range] : ranges) {
    if (!range->IsDone()) pending.emplace_back(id, std::move(range));
  }
  if (pending.empty()) return;

  if (stream_manager_->Empty()) {
    lk.unlock();
    for (auto& [id, range] : pending) {
      range->OnFinish(status);
    }
    return;
  }

  auto target = SelectStreamForFailover(lk);
  std::shared_ptr<ReadStream> target_stream = target->stream;
  bool const was_empty = target->active_ranges.empty();
  for (auto& [id, range] : pending) {
    target->active_ranges.emplace(id, std::move(range));
    if (StallRecoveryEnabled()) {
      target_stream->range_timings[id] =
          ReadStream::RangeTiming{target_stream->slow_epoch, std::nullopt};
    }
  }
  for (auto& rr : *failed_stream->next_request.mutable_read_ranges()) {
    if (target->active_ranges.count(rr.read_id()) != 0) {
      *target_stream->next_request.add_read_ranges() = std::move(rr);
    }
  }
  FlushAndActivateRead(std::move(lk), target_stream, was_empty);
}

void ObjectDescriptorImpl::OnSubsequentStream(
    std::shared_ptr<ReadStream> const& placeholder,
    StatusOr<OpenStreamResult> stream_result) {
  std::unique_lock<std::mutex> lk(mu_);
  auto it = stream_manager_->Find(placeholder);
  if (cancelled_ || it == stream_manager_->End()) {
    lk.unlock();
    CloseUnusedStream(stream_result);
    return;
  }

  if (!stream_result) {
    OnSubsequentStreamFailure(std::move(lk), it, stream_result.status());
    return;
  }

  placeholder->stream = std::move(stream_result->stream);
  placeholder->opening = false;
  placeholder->resume_policy->OnStartSuccess();
  std::shared_ptr<OpenStream> new_stream = placeholder->stream;
  // Flush queued ranges onto the newly opened stream before processing the
  // first response, matching `OnResume()`. `Flush()` filters out any ranges
  // cancelled while the stream was opening.
  Flush(std::move(lk), placeholder);
  OnRead(placeholder, new_stream, std::move(stream_result->first_response));
}

std::unique_ptr<storage::AsyncReaderConnection> ObjectDescriptorImpl::Read(
    ReadParams p) {
  std::optional<std::int64_t> limit = NormalizeReadLimit(p.start, p.length);

  std::unique_lock<std::mutex> lk(mu_);
  // Check if this range matches a pre-warmed range.
  auto cache_key = std::make_pair(p.start, p.length);
  auto cache_it = prewarmed_ranges_.find(cache_key);
  auto cache_status = has_initial_read_ranges_
                          ? InitialReadRangesCacheStatus::kMiss
                          : InitialReadRangesCacheStatus::kNone;

  if (cache_it != prewarmed_ranges_.end()) {
    cache_status = InitialReadRangesCacheStatus::kHit;
    // Cache hit. Claim the pre-warmed range and return it to the user.
    auto prewarmed = std::move(cache_it->second);
    prewarmed_ranges_.erase(cache_it);
    // Mark as claimed so we stop applying pacing constraints to it, and
    // reclaim the buffer budget used by this range atomically under the lock.
    auto unclaimed_it = unclaimed_ranges_.find(prewarmed.read_id);
    if (unclaimed_it != unclaimed_ranges_.end()) {
      total_prewarmed_bytes_buffered_ -= unclaimed_it->second.bytes_buffered;
      unclaimed_ranges_.erase(unclaimed_it);
    }
    std::int64_t const read_id = prewarmed.read_id;
    lk.unlock();
    return MakeReader(std::move(prewarmed.range),
                      CacheStatusToString(cache_status), read_id);
  }

  // If not hit, check if it was evicted earlier due to pacing.
  if (evicted_ranges_.erase(cache_key) != 0) {
    cache_status = InitialReadRangesCacheStatus::kEvicted;
  }

  bool const is_full_read =
      metadata_.has_value() && IsFullObjectRead(*metadata_, p.start, p.length);

  std::shared_ptr<storage::internal::HashFunction> hash_function =
      CreateHashFunction(is_full_read);
  std::unique_ptr<storage::internal::HashValidator> hash_validator =
      CreateHashValidator(is_full_read, lk);

  auto range = std::make_shared<ReadRange>(
      p.start, limit, std::move(hash_function), std::move(hash_validator),
      read_object_spec_.bucket(), read_object_spec_.object());

  // A cache hit claims an existing range, but a new range would miss the
  // cancellation notification. Preserve the existing error for no streams.
  bool const streams_empty = stream_manager_->Empty();
  if (streams_empty || cancelled_) {
    lk.unlock();
    Status status =
        streams_empty
            ? Status(StatusCode::kFailedPrecondition,
                     "Cannot read object, all streams failed")
            : internal::CancelledError(
                  "the ObjectDescriptor was cancelled before the read started",
                  GCP_ERROR_INFO());
    range->OnFinish(std::move(status));
    return MakeReader(std::move(range), CacheStatusToString(cache_status),
                      std::nullopt);
  }

  auto it = SelectStreamForRead(lk);
  std::shared_ptr<ReadStream> read_stream = it->stream;
  bool const was_empty = it->active_ranges.empty();
  std::int64_t const id = ++read_id_generator_;
  it->active_ranges.emplace(id, range);
  if (StallRecoveryEnabled()) {
    read_stream->range_timings[id] =
        ReadStream::RangeTiming{read_stream->slow_epoch, std::nullopt};
  }
  auto& read_range = *read_stream->next_request.add_read_ranges();
  read_range.set_read_id(id);
  read_range.set_read_offset(p.start);
  read_range.set_read_length(p.length);
  FlushAndActivateRead(std::move(lk), read_stream, was_empty);

  return MakeReader(std::move(range), CacheStatusToString(cache_status), id);
}

std::unique_ptr<storage::AsyncReaderConnection>
ObjectDescriptorImpl::MakeReader(std::shared_ptr<ReadRange> range,
                                 std::string_view cache_status,
                                 std::optional<std::int64_t> cancel_read_id) {
  std::function<void()> on_cancel;
  if (cancel_read_id.has_value()) {
    std::int64_t const id = *cancel_read_id;
    on_cancel = [w = WeakFromThis(), id]() {
      if (auto self = w.lock()) self->OnRangeCancelled(id);
    };
  }
  if (!internal::TracingEnabled(options_)) {
    return std::unique_ptr<storage::AsyncReaderConnection>(
        std::make_unique<ObjectDescriptorReader>(std::move(range),
                                                 std::move(on_cancel)));
  }
  return MakeTracingObjectDescriptorReader(
      std::move(range), cache_status, std::move(on_cancel),
      opentelemetry::trace::Tracer::GetCurrentSpan());
}

std::shared_ptr<storage::internal::HashFunction>
ObjectDescriptorImpl::CreateHashFunction(bool is_full_read) const {
  auto const settings = GetDownloadChecksumSettings(options_);
  auto const enable_crc32c = settings.enable_crc32c;
  auto const enable_md5 = settings.enable_md5;

  if (enable_crc32c) {
    std::unique_ptr<storage::internal::HashFunction> child;
    if (is_full_read) {
      if (enable_md5) {
        child = std::make_unique<storage::internal::CompositeFunction>(
            std::make_unique<storage::internal::Crc32cHashFunction>(),
            storage::internal::MD5HashFunction::Create());
      } else {
        child = std::make_unique<storage::internal::Crc32cHashFunction>();
      }
    } else {
      child = storage::internal::CreateNullHashFunction();
    }
    return std::make_shared<storage::internal::Crc32cMessageHashFunction>(
        std::move(child));
  }
  if (enable_md5 && is_full_read) {
    return std::shared_ptr<storage::internal::HashFunction>(
        storage::internal::MD5HashFunction::Create());
  }
  return std::shared_ptr<storage::internal::HashFunction>(
      storage::internal::CreateNullHashFunction());
}

std::unique_ptr<storage::internal::HashValidator>
ObjectDescriptorImpl::CreateHashValidator(
    bool is_full_read, std::unique_lock<std::mutex> const&) const {
  if (!is_full_read) {
    return storage::internal::CreateNullHashValidator();
  }

  auto const settings = GetDownloadChecksumSettings(options_);
  auto const enable_crc32c = settings.enable_crc32c;
  auto const enable_md5 = settings.enable_md5;

  std::unique_ptr<storage::internal::HashValidator> hash_validator;
  if (enable_crc32c && enable_md5) {
    hash_validator = std::make_unique<storage::internal::CompositeValidator>(
        std::make_unique<storage::internal::Crc32cHashValidator>(),
        std::make_unique<storage::internal::MD5HashValidator>());
  } else if (enable_crc32c) {
    hash_validator = std::make_unique<storage::internal::Crc32cHashValidator>();
  } else if (enable_md5) {
    hash_validator = std::make_unique<storage::internal::MD5HashValidator>();
  } else {
    return storage::internal::CreateNullHashValidator();
  }

  // Process the expected hashes from metadata
  storage::internal::HashValues hashes;
  if (metadata_.has_value() && metadata_->has_checksums()) {
    auto const& checksums = metadata_->checksums();
    if (checksums.has_crc32c()) {
      hashes =
          Merge(std::move(hashes),
                storage::internal::HashValues{
                    storage_internal::Crc32cFromProto(checksums.crc32c()), {}});
    }
    if (!checksums.md5_hash().empty()) {
      hashes =
          Merge(std::move(hashes),
                storage::internal::HashValues{
                    {}, storage_internal::MD5FromProto(checksums.md5_hash())});
    }
  }
  hash_validator->ProcessHashValues(hashes);
  return hash_validator;
}

void ObjectDescriptorImpl::FlushAndActivateRead(
    std::unique_lock<std::mutex> lk,
    std::shared_ptr<ReadStream> const& read_stream, bool was_empty) {
  std::shared_ptr<OpenStream> current_stream = read_stream->stream;
  // Only arm the active read timer (and refresh `stall_timer_snapshot` /
  // `read_armed_at`) when transitioning an established, live stream from idle
  // (`was_empty`) to active. When `!was_empty`, a timer is already running and
  // overwriting `stall_timer_snapshot` would break generation coalescing; when
  // `resuming` or `finish_pending`, `DoRead()` on the replacement stream will
  // arm it once established.
  bool const activate = current_stream && was_empty && !read_stream->resuming &&
                        !read_stream->finish_pending;
  std::uint64_t const sequence =
      activate ? ++read_stream->read_active_sequence : 0;
  std::optional<std::chrono::milliseconds> const read_timeout =
      activate ? EffectiveReadTimeoutLocked(*read_stream, lk) : std::nullopt;
  if (activate && StallRecoveryEnabled()) {
    read_stream->read_armed_at = clock_->Now();
  }
  Flush(std::move(lk), read_stream);
  if (activate) current_stream->SetReadActive(true, sequence, read_timeout);
}

void ObjectDescriptorImpl::Flush(
    std::unique_lock<std::mutex> lk,
    std::shared_ptr<ReadStream> const& read_stream) {
  if (!read_stream || read_stream->opening || !read_stream->stream ||
      read_stream->resuming || read_stream->finish_pending ||
      read_stream->write_pending ||
      read_stream->next_request.read_ranges().empty()) {
    return;
  }
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End()) {
    read_stream->next_request.Clear();
    return;
  }
  google::storage::v2::BidiReadObjectRequest pending;
  pending.Swap(&read_stream->next_request);
  google::storage::v2::BidiReadObjectRequest request;
  std::chrono::steady_clock::time_point const send_time =
      StallRecoveryEnabled() ? clock_->Now()
                             : std::chrono::steady_clock::time_point{};
  for (auto& range : *pending.mutable_read_ranges()) {
    std::int64_t const id = range.read_id();
    auto range_it = it->active_ranges.find(id);
    if (range_it == it->active_ranges.end() || range_it->second->IsDone()) {
      if (range_it != it->active_ranges.end())
        it->active_ranges.erase(range_it);
      read_stream->cancelled_read_ids.erase(id);
      read_stream->range_timings.erase(id);
      continue;
    }
    // Stamp every flushed range (even on multiplexed streams) so perpetually
    // multiplexed workloads still receive decay samples; queuing behind an
    // earlier range on the same stream intentionally includes stream headway.
    if (StallRecoveryEnabled()) {
      read_stream->range_timings[id].sent_at = send_time;
    }
    *request.add_read_ranges() = std::move(range);
  }
  if (request.read_ranges().empty()) {
    if (!it->active_ranges.empty()) return;
    if (MaybeCancelDrainingStream(lk, it)) return;
    // Every queued range was cancelled before it was sent, and no other range
    // is in flight. No write or `Read()` completion follows, so mark the
    // pending `Read()` idle here.
    read_stream->read_armed_at.reset();
    std::uint64_t const sequence = ++read_stream->read_active_sequence;
    std::shared_ptr<OpenStream> current_stream = read_stream->stream;
    lk.unlock();
    current_stream->SetReadActive(false, sequence);
    return;
  }

  read_stream->write_pending = true;

  // Assign CurrentStream to a temporary variable to prevent
  // lifetime extension which can cause the lock to be held until the
  // end of the block.
  std::shared_ptr<OpenStream> current_stream = read_stream->stream;
  lk.unlock();
  current_stream->Write(std::move(request))
      .then([w = WeakFromThis(), read_stream, current_stream](auto f) {
        if (auto self = w.lock()) {
          self->OnWrite(read_stream, current_stream, f.get());
        }
      });
}

void ObjectDescriptorImpl::OnWrite(
    std::shared_ptr<ReadStream> const& read_stream,
    std::shared_ptr<OpenStream> const& stream, bool ok) {
  std::unique_lock<std::mutex> lk(mu_);
  // Discard callbacks from stale or removed streams (e.g. if the stream was
  // replaced during reconnection or removed after an error).
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream ||
      it->stream->stream != stream) {
    return;
  }
  if (!ok) return DoFinish(std::move(lk), read_stream, stream);
  it->stream->write_pending = false;
  Flush(std::move(lk), read_stream);
}

std::optional<std::chrono::milliseconds>
ObjectDescriptorImpl::EffectiveReadTimeoutLocked(
    ReadStream& rs, std::unique_lock<std::mutex> const&) {
  static_assert(kStallBackoffMultipliers.size() ==
                    static_cast<std::size_t>(kMaxStallBackoffLevel),
                "kStallBackoffMultipliers size must match "
                "kMaxStallBackoffLevel");
  if (!StallRecoveryEnabled()) return std::nullopt;
  // Always refresh the raw bucket delay + generation snapshot (even at
  // `kMaxStallBackoffLevel`) so `OnRead()`'s near-miss check compares against
  // a fresh bucket delay and generation rather than a stale `{0ms, 0}` entry.
  rs.stall_timer_snapshot = bucket_delay_->GetSnapshot();
  if (rs.stall_backoff_level >= kMaxStallBackoffLevel) {
    return download_stall_timeout_;
  }
  std::chrono::milliseconds const effective_floor =
      (std::max)(min_stall_timeout_, rs.stall_timer_snapshot.delay);
  int const multiplier = kStallBackoffMultipliers[static_cast<std::size_t>(
      rs.stall_backoff_level)];
  std::chrono::milliseconds const scaled = effective_floor * multiplier;
  if (download_stall_timeout_ > std::chrono::milliseconds(0)) {
    return (std::min)(download_stall_timeout_, scaled);
  }
  return (std::min)(DynamicDelay::kHardMaxDelay, scaled);
}

void ObjectDescriptorImpl::DoRead(
    std::unique_lock<std::mutex> lk,
    std::shared_ptr<ReadStream> const& read_stream) {
  // `Cancel()` releases `mu_` before it cancels this stream.
  if (cancelled_ || !read_stream || read_stream->read_pending) return;
  read_stream->read_pending = true;
  // Without active ranges, the `Read()` waits for server-initiated messages,
  // such as a stream close or a new read handle, and must not time out.
  auto it = stream_manager_->Find(read_stream);
  bool const active =
      it != stream_manager_->End() && !it->active_ranges.empty();
  std::uint64_t const sequence = ++read_stream->read_active_sequence;
  std::optional<std::chrono::milliseconds> const read_timeout =
      active ? EffectiveReadTimeoutLocked(*read_stream, lk) : std::nullopt;
  if (StallRecoveryEnabled()) {
    if (active) {
      read_stream->read_armed_at = clock_->Now();
    } else {
      read_stream->read_armed_at.reset();
    }
  }

  // Assign CurrentStream to a temporary variable to prevent
  // lifetime extension which can cause the lock to be held until the
  // end of the block.
  std::shared_ptr<OpenStream> current_stream = read_stream->stream;
  lk.unlock();
  current_stream->SetReadActive(active, sequence, read_timeout);
  current_stream->Read().then(
      [w = WeakFromThis(), read_stream, current_stream](auto f) {
        if (auto self = w.lock()) {
          self->OnRead(read_stream, current_stream, f.get());
        }
      });
}

ObjectDescriptorImpl::ResponseMetadata
ObjectDescriptorImpl::ApplyResponseMetadataLocked(
    google::storage::v2::BidiReadObjectResponse& response,
    std::unique_lock<std::mutex> const& lk) {
  bool const first_metadata = !metadata_.has_value() && response.has_metadata();
  if (response.has_metadata()) {
    metadata_ = std::move(*response.mutable_metadata());
  }
  ResponseMetadata meta;
  if (metadata_.has_value()) {
    meta.is_transcoded = metadata_->content_encoding() == "gzip";
    meta.object_size = metadata_->size();
  }
  if (first_metadata) {
    EnablePendingFullObjectValidation(lk, meta.is_transcoded, meta.object_size);
  }
  if (response.has_read_handle()) {
    *read_object_spec_.mutable_read_handle() =
        std::move(*response.mutable_read_handle());
  }
  return meta;
}

ObjectDescriptorImpl::StallRecoveryFeedback
ObjectDescriptorImpl::CollectStallRecoveryFeedbackLocked(
    ReadStream& rs, google::storage::v2::BidiReadObjectResponse const& response,
    std::unique_lock<std::mutex> const&) const {
  StallRecoveryFeedback feedback;
  if (!StallRecoveryEnabled() || response.object_data_ranges().empty()) {
    return feedback;
  }
  std::chrono::steady_clock::time_point const now = clock_->Now();
  if (rs.read_armed_at.has_value()) {
    std::chrono::steady_clock::time_point const armed_at = *rs.read_armed_at;
    rs.read_armed_at.reset();
    // Compare against this descriptor's level-0 effective floor so a higher
    // per-call floor never ratchets the shared bucket delay on healthy chunks
    // below the caller's configured floor.
    std::chrono::milliseconds const threshold =
        (std::max)(min_stall_timeout_, rs.stall_timer_snapshot.delay);
    if (now >= armed_at && (now - armed_at) > threshold) {
      feedback.near_miss_generation =
          rs.stall_timer_snapshot.increase_generation;
    }
  }
  if (rs.range_timings.empty()) return feedback;
  for (auto const& range_data : response.object_data_ranges()) {
    std::int64_t const id = range_data.read_range().read_id();
    auto timing_it = rs.range_timings.find(id);
    if (timing_it == rs.range_timings.end() ||
        !timing_it->second.sent_at.has_value()) {
      continue;
    }
    std::chrono::steady_clock::time_point const sent_at =
        *timing_it->second.sent_at;
    timing_it->second.sent_at.reset();
    if (now < sent_at) continue;
    std::chrono::nanoseconds const sample =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - sent_at);
    if (!feedback.first_ttfb_sample.has_value()) {
      feedback.first_ttfb_sample = sample;
    } else {
      feedback.extra_ttfb_samples.push_back(sample);
    }
  }
  return feedback;
}

void ObjectDescriptorImpl::ApplyStallRecoveryFeedback(
    StallRecoveryFeedback const& feedback) const {
  if (!StallRecoveryEnabled()) return;
  if (feedback.first_ttfb_sample.has_value()) {
    bucket_delay_->Update(*feedback.first_ttfb_sample);
    for (std::chrono::nanoseconds const sample : feedback.extra_ttfb_samples) {
      bucket_delay_->Update(sample);
    }
  }
  if (feedback.near_miss_generation.has_value()) {
    bucket_delay_->IncreaseIfAtGeneration(*feedback.near_miss_generation);
  }
}

ObjectDescriptorImpl::DeliveredBatch
ObjectDescriptorImpl::DeliverResponseRanges(
    std::shared_ptr<ReadStream> const& read_stream,
    std::shared_ptr<OpenStream> const& stream,
    google::storage::v2::BidiReadObjectResponse& response,
    std::unordered_map<std::int64_t, std::shared_ptr<ReadRange>> const&
        active_ranges,
    ResponseMetadata const& meta, bool track_clean_bytes) {
  DeliveredBatch batch;
  for (auto& range_data : *response.mutable_object_data_ranges()) {
    std::int64_t const id = range_data.read_range().read_id();
    std::size_t const chunk_size =
        range_data.checksummed_data().content().size();
    if (range_data.range_end()) batch.ended_ids.push_back(id);
    auto const l = active_ranges.find(id);
    if (l == active_ranges.end()) continue;
    bool delivered_clean = false;
    bool* delivered_clean_ptr = track_clean_bytes ? &delivered_clean : nullptr;
    if (!DeliverRangeData(read_stream, stream, id, l->second,
                          std::move(range_data), meta.is_transcoded,
                          meta.object_size, delivered_clean_ptr)) {
      break;
    }
    if (delivered_clean) batch.batch_bytes += chunk_size;
  }
  return batch;
}

void ObjectDescriptorImpl::RecordCleanBackoffProgressLocked(
    ReadStream& rs, bool clean_range_done, std::size_t batch_bytes,
    std::unique_lock<std::mutex> const&) const {
  if (!StallRecoveryEnabled() || rs.stall_backoff_level <= 0) return;
  rs.clean_bytes += batch_bytes;
  if (clean_range_done || rs.clean_bytes >= clean_bytes_for_backoff_decay_) {
    --rs.stall_backoff_level;
    rs.clean_bytes = 0;
  }
}

void ObjectDescriptorImpl::OnRead(
    std::shared_ptr<ReadStream> const& read_stream,
    std::shared_ptr<OpenStream> const& stream,
    std::optional<google::storage::v2::BidiReadObjectResponse> response) {
  std::unique_lock<std::mutex> lk(mu_);
  // Discard callbacks from stale or removed streams (e.g. if the stream was
  // replaced during reconnection or removed after an error).
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream ||
      it->stream->stream != stream) {
    return;
  }
  it->stream->read_pending = false;
  if (it->stream->finish_pending) return;

  if (!response) return DoFinish(std::move(lk), read_stream, stream);
  ResponseMetadata const meta = ApplyResponseMetadataLocked(*response, lk);
  // Sample per-range time-to-first-byte and slow-chunk near-misses before
  // unlocking to deliver chunks so slow-consumer processing time never
  // inflates the adaptive threshold.
  bool const track_clean_bytes =
      StallRecoveryEnabled() && it->stream->stall_backoff_level > 0;
  StallRecoveryFeedback const feedback =
      CollectStallRecoveryFeedbackLocked(*it->stream, *response, lk);
  auto copy = it->active_ranges;
  // Release the lock while notifying the ranges. The notifications may trigger
  // application code, and that code may callback on this class.
  lk.unlock();

  ApplyStallRecoveryFeedback(feedback);
  DeliveredBatch const batch = DeliverResponseRanges(
      read_stream, stream, *response, copy, meta, track_clean_bytes);

  lk.lock();
  auto it_final = stream_manager_->Find(read_stream);
  if (it_final == stream_manager_->End() || !it_final->stream ||
      it_final->stream->stream != stream || it_final->stream->finish_pending) {
    return;
  }
  bool const clean_range_done =
      RecordAndCleanupDoneRanges(it_final, batch.ended_ids);
  RecordCleanBackoffProgressLocked(*it_final->stream, clean_range_done,
                                   batch.batch_bytes, lk);
  if (it_final->stream->self_cancelled) {
    // `self_cancelled` already cancelled `stream`, so finish instead of issuing
    // a redundant `DoRead()`.
    return DoFinish(std::move(lk), read_stream, stream);
  }
  if (MaybeCancelDrainingStream(lk, it_final)) {
    lk.lock();
    return DoFinish(std::move(lk), read_stream, stream);
  }
  DoRead(std::move(lk), read_stream);
}

void ObjectDescriptorImpl::EnablePendingFullObjectValidation(
    std::unique_lock<std::mutex> const& lk, bool is_transcoded,
    std::optional<std::int64_t> object_size) {
  // Attach full-object checksum validation to any qualifying pre-warmed
  // ranges before dispatching chunks from this or subsequent responses.
  // Lock order is `ObjectDescriptorImpl::mu_` -> `ReadRange::mu_`, matching
  // `Resume()` and `CleanupDoneRanges()`.
  std::vector<PendingMetadataRange> pending;
  pending.swap(pending_metadata_ranges_);
  for (PendingMetadataRange const& entry : pending) {
    if (!IsFullObjectRead(*metadata_, entry.offset, entry.length)) continue;
    std::shared_ptr<ReadRange> range = entry.range.lock();
    if (!range) continue;
    range->EnableFullObjectValidation(
        CreateHashFunction(/*is_full_read=*/true),
        CreateHashValidator(/*is_full_read=*/true, lk), is_transcoded,
        object_size);
  }
}

bool ObjectDescriptorImpl::DeliverRangeData(
    std::shared_ptr<ReadStream> const& read_stream,
    std::shared_ptr<OpenStream> const& stream, std::int64_t id,
    std::shared_ptr<ReadRange> const& range,
    google::storage::v2::ObjectRangeData range_data, bool is_transcoded,
    std::optional<std::int64_t> object_size, bool* delivered_clean) {
  if (delivered_clean != nullptr) *delivered_clean = false;
  std::size_t const chunk_size = range_data.checksummed_data().content().size();

  bool evict = false;
  bool charged_pacing = false;
  std::unique_lock<std::mutex> lk(mu_);
  // Verify the stream is still active and not finishing/resuming, and the range
  // is still active and unfinished under the lock. Because `OnRead` processes
  // chunks in batches, an earlier chunk's callback can trigger `DoFinish()` or
  // `Resume()` (capturing offsets before this chunk), breach the pacing limit,
  // or fail validation.
  auto it_curr = stream_manager_->Find(read_stream);
  if (it_curr == stream_manager_->End() || !it_curr->stream ||
      it_curr->stream->stream != stream || it_curr->stream->finish_pending ||
      it_curr->stream->resuming) {
    return false;
  }
  if (it_curr->active_ranges.count(id) == 0 || range->IsDone()) {
    return true;
  }
  bool const range_end = range_data.range_end();
  bool const was_unclaimed = unclaimed_ranges_.count(id) != 0;
  evict = ApplyPacingAndCheckEviction(id, chunk_size, range_end, it_curr);
  charged_pacing = was_unclaimed && !evict;
  lk.unlock();

  if (evict) {
    // Complete the evicted range with an error.
    range->OnFinish(Status(StatusCode::kResourceExhausted,
                           "Evicted pre-warmed range due to pacing limit"));
    return true;
  }
  // Deliver data to the range. On a nonfinal chunk checksum failure, record
  // `id` as draining before notifying the reader so an inline retry avoids this
  // stream (and a sole-range stream cancels immediately).
  // TODO(#15104) - Consider returning if the range is done, and then
  // skipping CleanupDoneRanges().
  std::function<void()> before_error_notify;
  if (!range_end) {
    before_error_notify = [&] {
      std::unique_lock<std::mutex> error_lk(mu_);
      auto it_err = stream_manager_->Find(read_stream);
      if (cancelled_ || it_err == stream_manager_->End() || !it_err->stream ||
          it_err->stream->stream != stream || it_err->stream->finish_pending ||
          it_err->stream->resuming) {
        return;
      }
      auto range_it = it_err->active_ranges.find(id);
      if (range_it == it_err->active_ranges.end() ||
          IsQueuedRange(*it_err->stream, id)) {
        return;
      }
      it_err->active_ranges.erase(range_it);
      it_err->stream->range_timings.erase(id);
      it_err->stream->cancelled_read_ids.insert(id);
      MaybeCancelDrainingStream(error_lk, it_err);
    };
  }
  bool const buffered = range->OnRead(std::move(range_data), is_transcoded,
                                      object_size, before_error_notify);
  if (delivered_clean != nullptr && buffered && !range->HasError()) {
    *delivered_clean = true;
  }
  if (buffered || !charged_pacing) return true;

  // The chunk failed validation or the range finished concurrently
  // without buffering it, so refund the pacing budget if the range is
  // still unclaimed.
  lk.lock();
  auto unclaimed_it = unclaimed_ranges_.find(id);
  if (unclaimed_it != unclaimed_ranges_.end()) {
    std::size_t const refund =
        std::min(unclaimed_it->second.bytes_buffered, chunk_size);
    unclaimed_it->second.bytes_buffered -= refund;
    total_prewarmed_bytes_buffered_ -= refund;
  }
  lk.unlock();
  return true;
}

bool ObjectDescriptorImpl::RecordAndCleanupDoneRanges(
    StreamIterator it, std::vector<std::int64_t> const& ended_ids) {
  bool clean_range_done = false;
  auto& active_ranges = it->active_ranges;
  for (auto i = active_ranges.begin(); i != active_ranges.end();) {
    if (!i->second->IsDone() || IsQueuedRange(*it->stream, i->first)) {
      ++i;
      continue;
    }
    std::int64_t const id = i->first;
    bool const has_error = i->second->HasError();
    if (has_error &&
        std::find(ended_ids.begin(), ended_ids.end(), id) == ended_ids.end()) {
      it->stream->cancelled_read_ids.insert(id);
    }
    if (!has_error) {
      auto timing_it = it->stream->range_timings.find(id);
      if (timing_it != it->stream->range_timings.end() &&
          timing_it->second.epoch_at_add == it->stream->slow_epoch) {
        clean_range_done = true;
      }
    }
    it->stream->range_timings.erase(id);
    i = active_ranges.erase(i);
  }
  for (std::int64_t id : ended_ids) {
    it->stream->cancelled_read_ids.erase(id);
    it->stream->range_timings.erase(id);
  }
  return clean_range_done;
}

void ObjectDescriptorImpl::OnRangeCancelled(std::int64_t id) {
  std::unique_lock<std::mutex> lk(mu_);
  if (cancelled_) return;
  auto it = stream_manager_->FindByRangeId(id);
  if (it == stream_manager_->End() || !it->stream) return;
  auto range_it = it->active_ranges.find(id);
  if (range_it == it->active_ranges.end() || !range_it->second->IsCancelled()) {
    // Do not treat ranges completed with OK or a non-cancelled error (e.g. a
    // `Read()` continuation dropping a `range_end=true` reader before
    // `OnRead()` re-locks `mu_`) as cancelled wire transfers.
    return;
  }
  ReadStream& rs = *it->stream;
  if (rs.resuming) {
    // The stream is already reconnecting or self-cancelling; `Resume()` skips
    // done ranges and `OnResume()` installs a fresh `ReadStream`.
    return;
  }
  if (IsQueuedRange(rs, id)) {
    // Queued ranges have not been written on the wire yet; `Flush()` drops
    // them cleanly without recording `cancelled_read_ids`.
    return;
  }
  it->active_ranges.erase(range_it);
  rs.range_timings.erase(id);
  rs.cancelled_read_ids.insert(id);
  MaybeCancelDrainingStream(lk, it);
}

bool ObjectDescriptorImpl::MaybeCancelDrainingStream(
    std::unique_lock<std::mutex>& lk, StreamIterator it) {
  if (cancelled_ || it == stream_manager_->End() || !it->stream) return false;
  ReadStream& rs = *it->stream;
  if (rs.resuming || rs.self_cancelled || rs.finish_pending || !rs.stream) {
    return false;
  }
  if (!it->active_ranges.empty()) return false;
  if (!rs.next_request.read_ranges().empty()) return false;
  if (rs.cancelled_read_ids.empty()) return false;
  rs.self_cancelled = true;
  // Block `Flush()` from writing new ranges onto the dying stream and signal
  // `Read()` / `MakeSubsequentStream()` to prefer other streams while
  // cancellation completes.
  rs.resuming = true;
  // Pin `this` before unlocking: `OpenStream::Cancel()` may complete a parked
  // `Read()` inline and drop the caller's last external reference.
  std::shared_ptr<ObjectDescriptorImpl> self = shared_from_this();
  std::shared_ptr<OpenStream> current_stream = rs.stream;
  lk.unlock();
  current_stream->Cancel();
  return true;
}

bool ObjectDescriptorImpl::ApplyPacingAndCheckEviction(std::int64_t id,
                                                       std::size_t chunk_size,
                                                       bool range_end,
                                                       StreamIterator it) {
  auto unclaimed_it = unclaimed_ranges_.find(id);
  if (unclaimed_it == unclaimed_ranges_.end()) return false;

  if (total_prewarmed_bytes_buffered_ + chunk_size >
      max_prewarmed_buffer_size_) {
    // Evict the range if it exceeds the pacing limit.
    total_prewarmed_bytes_buffered_ -= unclaimed_it->second.bytes_buffered;
    // Cap tombstone set size to prevent unbounded memory growth in long-lived
    // descriptors where pre-warmed ranges are evicted but never requested.
    if (evicted_ranges_.size() < 1000) {
      evicted_ranges_.insert(unclaimed_it->second.cache_it->first);
    }
    prewarmed_ranges_.erase(unclaimed_it->second.cache_it);
    unclaimed_ranges_.erase(unclaimed_it);

    // Erasing from active_ranges ensures we ignore any subsequent GCS chunks
    // for this range. Recording nonfinal evicted IDs in `cancelled_read_ids`
    // lets error matching, stream selection, and sole-range stream cancellation
    // handle them uniformly with cancelled ranges without marking a clean
    // `range_end=true` stream as draining.
    it->active_ranges.erase(id);
    it->stream->range_timings.erase(id);
    if (!range_end) it->stream->cancelled_read_ids.insert(id);
    return true;
  }

  // Track buffered data size for pacing.
  unclaimed_it->second.bytes_buffered += chunk_size;
  total_prewarmed_bytes_buffered_ += chunk_size;
  return false;
}

void ObjectDescriptorImpl::DoFinish(
    std::unique_lock<std::mutex> lk,
    std::shared_ptr<ReadStream> const& read_stream,
    std::shared_ptr<OpenStream> const& stream) {
  // Discard finish requests if the stream was already replaced or removed.
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream ||
      it->stream->stream != stream) {
    return;
  }
  it->stream->read_pending = false;
  it->stream->finish_pending = true;
  // Assign CurrentStream to a temporary variable to prevent
  // lifetime extension which can cause the lock to be held until the
  // end of the block.
  auto current_stream = it->stream->stream;
  lk.unlock();
  auto pending = current_stream->Finish();
  if (!pending.valid()) return;
  pending.then([w = WeakFromThis(), read_stream, current_stream](auto f) {
    if (auto self = w.lock()) {
      self->OnFinish(read_stream, current_stream, f.get());
    }
  });
}

bool ObjectDescriptorImpl::HasOtherLiveStreamLocked(
    std::shared_ptr<ReadStream> const& read_stream,
    std::unique_lock<std::mutex> const&) const {
  return stream_manager_->GetLeastBusyStream(
             [&read_stream](StreamManager::Stream const& s) {
               auto const* rs = s.stream.get();
               if (rs == nullptr || s.stream == read_stream) return false;
               if (rs->self_cancelled) return true;
               return !rs->opening && !rs->finish_pending && !rs->resuming;
             }) != stream_manager_->End();
}

bool ObjectDescriptorImpl::TryHandleStallTimeout(
    std::unique_lock<std::mutex>& lk, StreamIterator it,
    std::shared_ptr<ReadStream> const& read_stream, Status const& status,
    std::optional<std::chrono::milliseconds> timed_out_delay) {
  if (!StallRecoveryEnabled() || it->stream->resuming ||
      !timed_out_delay.has_value() ||
      it->stream->stall_backoff_level >= kMaxStallBackoffLevel) {
    return false;
  }
  if (status.code() != StatusCode::kCancelled &&
      status.code() != StatusCode::kDeadlineExceeded) {
    return false;
  }
  bool const has_unfinished_range =
      std::any_of(it->active_ranges.begin(), it->active_ranges.end(),
                  [](auto const& kv) { return !kv.second->IsDone(); });
  if (!has_unfinished_range) {
    // Every active range finished or was cancelled concurrently before the
    // timeout cancellation completed; replace cleanly (or drop excess stream)
    // without charging `ResumePolicy` or bumping backoff.
    stream_manager_->CleanupDoneRanges(it);
    if (HasOtherLiveStreamLocked(read_stream, lk) &&
        it->active_ranges.empty()) {
      it->stream->next_request.Clear();
      stream_manager_->RemoveStreamAndExtractRanges(it);
      return true;
    }
    it->stream->resuming = true;
    lk.unlock();
    Resume(read_stream, Status{}, google::rpc::Status{},
           ResumeKind::kSelfCancelled);
    return true;
  }
  std::uint64_t const armed_generation =
      it->stream->stall_timer_snapshot.increase_generation;
  ++it->stream->stall_backoff_level;
  ++it->stream->slow_epoch;
  it->stream->clean_bytes = 0;
  it->stream->resuming = true;
  int const new_level = it->stream->stall_backoff_level;
  std::size_t const active_count = it->active_ranges.size();
  std::string const resource =
      RetryLogResource(read_object_spec_.bucket(), read_object_spec_.object());
  lk.unlock();
  bucket_delay_->IncreaseIfAtGeneration(armed_generation);
  std::chrono::milliseconds next_delay =
      bucket_delay_->Value(min_stall_timeout_);
  if (download_stall_timeout_ > std::chrono::milliseconds(0)) {
    next_delay = (std::min)(download_stall_timeout_, next_delay);
  }
  LogStallRecovery(resource, active_count, *timed_out_delay, new_level,
                   next_delay);
  Resume(read_stream, status, google::rpc::Status{},
         ResumeKind::kStallRecovery);
  return true;
}

void ObjectDescriptorImpl::OnFinish(
    std::shared_ptr<ReadStream> const& read_stream,
    std::shared_ptr<OpenStream> const& stream, Status const& status) {
  // Query `OpenStream` before acquiring `mu_` so `ObjectDescriptorImpl::mu_`
  // is never held while locking `OpenStream::mu_`.
  std::optional<std::chrono::milliseconds> const timed_out_delay =
      stream ? stream->ReadTimedOutDelay() : std::nullopt;
  {
    std::unique_lock<std::mutex> lk(mu_);
    // Discard callbacks if cancelled or from stale/removed streams.
    if (cancelled_) return;
    auto it = stream_manager_->Find(read_stream);
    if (it == stream_manager_->End() || !it->stream ||
        it->stream->stream != stream) {
      return;
    }
    if (it->stream->self_cancelled) {
      it->stream->self_cancelled = false;
      stream_manager_->CleanupDoneRanges(it);
      // Only drop an idle excess stream if another stream remains that is live
      // or self-cancelling (so it will re-open if it becomes the last stream).
      // A sibling in `DoFinish()` or reconnecting after a failure may fail and
      // leave the descriptor closed.
      if (HasOtherLiveStreamLocked(read_stream, lk) &&
          it->active_ranges.empty()) {
        it->stream->next_request.Clear();
        stream_manager_->RemoveStreamAndExtractRanges(it);
        return;
      }
      lk.unlock();
      return Resume(read_stream, Status{}, google::rpc::Status{},
                    ResumeKind::kSelfCancelled);
    }
    // Adaptive active-only stall recovery: when `OpenStream`'s read timer
    // cancelled this stream while unfinished ranges were waiting for bytes,
    // re-open cleanly on the 3-level backoff ladder without charging
    // `ResumePolicy`. Guard with `!resuming` so a failed `OnResume()` (which
    // delegates back here) never re-enters stall recovery, and accept
    // `kCancelled` or `kDeadlineExceeded` (matching watchdog status rewrites
    // when a late read races with cancellation) so a racing server error or
    // clean EOF is handled normally.
    if (TryHandleStallTimeout(lk, it, read_stream, status, timed_out_delay)) {
      return;
    }
  }
  auto proto_status = ExtractGrpcStatus(status);

  ResumeKind const kind = ClassifyFinish(read_stream, status, proto_status);
  if (kind != ResumeKind::kNo) {
    return Resume(read_stream, status, proto_status, kind);
  }
  std::unique_lock<std::mutex> lk(mu_);
  // Re-verify stream identity under lock because ClassifyFinish() releases and
  // re-acquires the mutex while notifying range callbacks, during which time
  // another thread or callback could have modified or replaced the stream.
  if (cancelled_) return;
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream ||
      it->stream->stream != stream) {
    return;
  }
  std::unordered_map<std::int64_t, std::shared_ptr<ReadRange>> ranges =
      stream_manager_->RemoveStreamAndExtractRanges(it);
  // Release mu_ before notifying ranges to avoid deadlocks on re-entry.
  lk.unlock();
  for (auto const& [id, range] : ranges) {
    range->OnFinish(status);
  }
}

void ObjectDescriptorImpl::Resume(
    std::shared_ptr<ReadStream> const& read_stream, Status const& status,
    google::rpc::Status const& proto_status, ResumeKind kind) {
  std::unique_lock<std::mutex> lk(mu_);
  if (cancelled_) return;
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream) return;
  // Set resuming flag to true (it may already be true if set by `OnFinish()`
  // before unlocking) to prevent any concurrent Flush() from writing to the
  // dying stream while we establish a new one.
  it->stream->resuming = true;
  it->stream->next_request.Clear();
  auto current_stream = it->stream->stream;
  // This call needs to happen inside the lock, as it may modify
  // `read_object_spec_`.
  ApplyRedirectErrors(read_object_spec_, proto_status);
  auto request = google::storage::v2::BidiReadObjectRequest{};
  *request.mutable_read_object_spec() = read_object_spec_;
  // Remove done or satisfied ranges in the same pass that builds `request` so
  // a concurrent `Cancel()` cannot leave a skipped ID in `active_ranges`.
  for (auto range_it = it->active_ranges.begin();
       range_it != it->active_ranges.end();) {
    std::optional<google::storage::v2::ReadRange> range =
        range_it->second->RangeForResume(range_it->first);
    if (!range) {
      range_it = it->active_ranges.erase(range_it);
      continue;
    }
    *request.add_read_ranges() = *std::move(range);
    ++range_it;
  }
  // Only a transient stream-level failure the resume policy agreed to retry is
  // a retry. The other ways to get here are not:
  //
  // - A stream that ends cleanly is resumed as well, because
  //   `ResumePolicy::OnFinish()` returns `kContinue` for an OK status.
  //   Reporting it would put a warning on every completed download.
  // - A per-range `BidiReadObjectError` also ends the stream, but those ranges
  //   have already been completed with their own status, which may well be
  //   permanent. The stream is re-opened to carry whatever is left, and
  //   describing that as a transient error retried would be wrong.
  // - The built-in resume policies only count failures, they return
  //   `kContinue` for a permanent error such as `PERMISSION_DENIED` too, and
  //   leave it to the retry loop inside `make_stream_` to give up on it.
  //
  // Capture the diagnostics under the lock, but emit them after releasing it:
  // `read_object_spec_` is guarded by `mu_`, while logging may be arbitrarily
  // slow and must not extend the critical section.
  bool const report =
      kind == ResumeKind::kStreamFailure && !status.ok() &&
      !storage::internal::AsyncStatusTraits::IsPermanentFailure(status);
  std::string const resource =
      report ? RetryLogResource(read_object_spec_.bucket(),
                                read_object_spec_.object())
             : std::string{};
  // The count belongs to the stream, so it reports how many times in a row
  // this reconnection has been attempted. A successful re-open installs a new
  // `ReadStream` and the next failure starts again at one.
  int const attempt = report ? ++it->stream->resume_count : 0;
  // Idle re-opens (no live ranges) that follow a clean close or a
  // self-cancelled draining stream are silent when the descriptor was given a
  // separate factory for them; see the constructor. Everything else -- this
  // failure, a per-range error, a subsequent stream, or a re-open carrying
  // queued ranges -- reports the retries it makes while reconnecting.
  OpenStreamFactory const* factory = &make_stream_;
  if ((status.ok() || kind == ResumeKind::kSelfCancelled) &&
      request.read_ranges().empty() && make_clean_resume_stream_) {
    factory = &make_clean_resume_stream_;
  }
  lk.unlock();
  if (report) LogTransientRetry("Open/resume", resource, status, attempt);
  TrackPendingOpen(
      (*factory)(std::move(request)),
      [read_stream, current_stream](ObjectDescriptorImpl& self,
                                    StatusOr<OpenStreamResult> result) {
        self.OnResume(read_stream, current_stream, std::move(result));
      });
}

void ObjectDescriptorImpl::OnResume(
    std::shared_ptr<ReadStream> const& old_read_stream,
    std::shared_ptr<OpenStream> const& old_stream,
    StatusOr<OpenStreamResult> result) {
  // `OnFinish()` discards the failure if the descriptor was cancelled.
  if (!result) {
    return OnFinish(old_read_stream, old_stream, std::move(result).status());
  }
  std::unique_lock<std::mutex> lk(mu_);
  // Discard resume responses if cancelled or if the stream entry was removed or
  // already replaced.
  auto it = stream_manager_->Find(old_read_stream);
  if (cancelled_ || it == stream_manager_->End() || !it->stream ||
      it->stream->stream != old_stream) {
    lk.unlock();
    CloseUnusedStream(result);
    return;
  }

  // Preserve any Read() range requests that arrived concurrently while the
  // reconnection was in flight.
  google::storage::v2::BidiReadObjectRequest queued_request =
      std::move(it->stream->next_request);

  // Replace the old stream with the new stream and preserve the existing
  // resume policy so failure budgets and error counts are maintained across
  // reconnects.
  std::shared_ptr<ReadStream> new_read_stream = std::make_shared<ReadStream>(
      std::move(result->stream), std::move(it->stream->resume_policy));
  new_read_stream->resume_policy->OnStartSuccess();
  new_read_stream->write_pending = false;
  new_read_stream->read_pending = false;
  new_read_stream->finish_pending = false;
  new_read_stream->resuming = false;
  new_read_stream->next_request = std::move(queued_request);
  new_read_stream->stall_backoff_level = it->stream->stall_backoff_level;
  new_read_stream->slow_epoch = it->stream->slow_epoch;
  new_read_stream->clean_bytes = it->stream->clean_bytes;
  // Copy only epochs for still-active ranges so entries pruned by
  // `CleanupDoneRanges()` never leak across reconnects. Do not populate
  // `sent_at` here: `result->first_response` already arrived, so
  // stamping `Now()` would inject ~0ns TTFB samples in `OnRead()`.
  for (auto const& [id, range] : it->active_ranges) {
    auto timing_it = it->stream->range_timings.find(id);
    if (timing_it != it->stream->range_timings.end()) {
      new_read_stream->range_timings.emplace(
          id, ReadStream::RangeTiming{timing_it->second.epoch_at_add,
                                      std::nullopt});
    }
  }

  it->stream = new_read_stream;
  std::shared_ptr<OpenStream> new_stream = new_read_stream->stream;

  // TODO(#15105) - this should be done without release the lock.
  // Flush any queued range requests onto the newly active stream.
  Flush(std::move(lk), new_read_stream);
  // Process the first response received during stream establishment.
  OnRead(new_read_stream, new_stream, std::move(result->first_response));
}

ObjectDescriptorImpl::ResumeKind ObjectDescriptorImpl::ClassifyFinish(
    std::shared_ptr<ReadStream> const& read_stream, Status const& status,
    google::rpc::Status const& proto_status) {
  std::unique_lock<std::mutex> lk(mu_);
  if (cancelled_) return ResumeKind::kNo;
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream) return ResumeKind::kNo;
  for (auto const& any : proto_status.details()) {
    auto error = google::storage::v2::BidiReadObjectError{};
    if (!any.UnpackTo(&error)) continue;

    std::vector<std::pair<std::int64_t, Status>> notify;
    if (!MatchReadRangeErrors(*it, error, notify)) continue;
    if (notify.empty()) return ResumeKind::kRangeError;

    auto copy = it->active_ranges;
    lk.unlock();
    for (auto const& p : notify) {
      auto l = copy.find(p.first);
      if (l != copy.end()) l->second->OnFinish(p.second);
    }
    lk.lock();
    // Note the resume policy is not consulted on this path: the ranges named
    // in the error have been completed with their own status, and the stream
    // is re-opened only to carry the ones that are left.
    if (cancelled_) return ResumeKind::kRangeError;
    auto it_curr = stream_manager_->Find(read_stream);
    if (it_curr == stream_manager_->End() || !it_curr->stream) {
      return ResumeKind::kRangeError;
    }
    stream_manager_->CleanupDoneRanges(it_curr);
    return ResumeKind::kRangeError;
  }
  // Pass the original status directly to the resume policy without rewriting
  // status codes (such as StatusCode::kCancelled). This allows custom resume
  // policies (e.g., detecting stall cancellations) to observe the exact failure
  // cause.
  if (it->stream->resume_policy->OnFinish(status) ==
      storage::ResumePolicy::kContinue) {
    return ResumeKind::kStreamFailure;
  }
  return ResumeKind::kNo;
}

std::size_t ObjectDescriptorImpl::StreamSize() const {
  std::scoped_lock<std::mutex> lk(mu_);
  // Count established streams only; opening placeholders remain in
  // `stream_manager_` so `Empty()` / `IsOpen()` stay true until an open fails.
  return stream_manager_->CountIf([](StreamManager::Stream const& s) {
    return s.stream && !s.stream->opening;
  });
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

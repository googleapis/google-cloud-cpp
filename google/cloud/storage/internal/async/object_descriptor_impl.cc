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

// Updates `*retry_token` under the descriptor's mutex and returns the retry
// tracking token to use for a stream resume or reopen.
std::string NextResumeToken(std::string* retry_token,
                            RetryTokenGenerator const& make_retry_token,
                            bool report) {
  if (report) {
    if (retry_token->empty() && make_retry_token) {
      *retry_token = make_retry_token();
    }
    return *retry_token;
  }
  // Drop the previous stream's token and mint a fresh ID for this reopen so a
  // failed reopen whose retry policy resumes via `OnFinish()` correlates with
  // this reopen rather than reusing the closed stream's ID or minting a third
  // ID.
  *retry_token = make_retry_token ? make_retry_token() : std::string{};
  return *retry_token;
}

future<StatusOr<OpenStreamResult>> StartResumeOpen(
    OpenStreamFactory const& make_stream,
    OpenStreamFactory const& make_clean_resume_stream,
    ResumeStreamFactory const& make_resume_stream,
    google::storage::v2::BidiReadObjectRequest request,
    std::string resume_token, bool silent_idle_reopen) {
  if (make_resume_stream && !resume_token.empty()) {
    return make_resume_stream(std::move(request), std::move(resume_token),
                              /*report_retries=*/!silent_idle_reopen);
  }
  if (silent_idle_reopen && make_clean_resume_stream) {
    return make_clean_resume_stream(std::move(request));
  }
  return make_stream(std::move(request));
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

struct RangeErrorNotification {
  std::int64_t id;
  std::shared_ptr<ReadRange> range;
  Status status;
};

bool MatchReadRangeErrors(
    MultiStreamManager<ReadStream, ReadRange>::Stream& stream_entry,
    google::storage::v2::BidiReadObjectError const& error,
    std::vector<RangeErrorNotification>& notify) {
  bool matched = false;
  for (auto const& re : error.read_range_errors()) {
    auto const range_it = stream_entry.active_ranges.find(re.read_id());
    if (range_it != stream_entry.active_ranges.end()) {
      notify.push_back(RangeErrorNotification{
          re.read_id(), range_it->second, MakeStatusFromRpcError(re.status())});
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

void SortAndUnique(std::vector<std::int64_t>& ids) {
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}

}  // namespace

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactory make_stream,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok)
    // Empty clean-resume, subsequent-stream, and retry-resume factories fall
    // back to `make_stream` so every open behaves the same way.
    : ObjectDescriptorImpl(
          std::move(cq), std::move(resume_policy),
          [&make_stream] {
            OpenStreamFactories factories;
            factories.make_stream = std::move(make_stream);
            return factories;
          }(),
          std::move(read_object_spec), std::move(stream), std::move(options),
          std::move(transport_ok)) {}

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactories factories,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok)
    : ObjectDescriptorImpl(std::move(cq), std::move(resume_policy),
                           std::move(factories), std::move(read_object_spec),
                           std::move(stream), std::move(options),
                           std::move(transport_ok), std::string{}) {}

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactories factories,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok, std::string initial_retry_token)
    : cq_(std::move(cq)),
      resume_policy_prototype_(std::move(resume_policy)),
      make_stream_(std::move(factories.make_stream)),
      make_clean_resume_stream_(std::move(factories.make_clean_resume_stream)),
      make_subsequent_stream_(std::move(factories.make_subsequent_stream)),
      make_resume_stream_(std::move(factories.make_resume_stream)),
      make_retry_token_(std::move(factories.make_retry_token)),
      read_object_spec_(std::move(read_object_spec)),
      options_(std::move(options)),
      has_initial_read_ranges_(options_.has<ReadRangesOption>()),
      transport_ok_(std::move(transport_ok)) {
  auto initial_read_stream = std::make_shared<ReadStream>(
      std::move(stream), resume_policy_prototype_->clone());
  initial_read_stream->retry_token = std::move(initial_retry_token);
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
  for (auto& [id, range] : pending) {
    target->active_ranges.emplace(id, std::move(range));
  }
  for (auto& rr : *failed_stream->next_request.mutable_read_ranges()) {
    if (target->active_ranges.count(rr.read_id()) != 0) {
      *target_stream->next_request.add_read_ranges() = std::move(rr);
    }
  }
  std::shared_ptr<OpenStream> current_stream = target_stream->stream;
  std::uint64_t const sequence =
      current_stream ? ++target_stream->read_active_sequence : 0;
  Flush(std::move(lk), target_stream);
  // If `target_stream` is an established stream, its pending `Read()` now
  // waits for data; if it is still opening, `DoRead()` arms it on open.
  if (current_stream) current_stream->SetReadActive(true, sequence);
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
  placeholder->retry_token = std::move(stream_result->retry_token);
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
    PrewarmedRange prewarmed = std::move(cache_it->second);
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
  std::int64_t const id = ++read_id_generator_;
  it->active_ranges.emplace(id, range);
  auto& read_range = *read_stream->next_request.add_read_ranges();
  read_range.set_read_id(id);
  read_range.set_read_offset(p.start);
  read_range.set_read_length(p.length);
  std::shared_ptr<OpenStream> current_stream = read_stream->stream;
  std::uint64_t const sequence =
      current_stream ? ++read_stream->read_active_sequence : 0;
  Flush(std::move(lk), read_stream);
  // Any pending `Read()` on this stream now waits for data. When `read_stream`
  // is still an opening placeholder (`current_stream == nullptr`), `DoRead()`
  // will arm it once `OnSubsequentStream()` installs the stream.
  if (current_stream) current_stream->SetReadActive(true, sequence);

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
  for (auto& range : *pending.mutable_read_ranges()) {
    std::int64_t const id = range.read_id();
    auto range_it = it->active_ranges.find(id);
    if (range_it == it->active_ranges.end() || range_it->second->IsDone()) {
      if (range_it != it->active_ranges.end())
        it->active_ranges.erase(range_it);
      read_stream->cancelled_read_ids.erase(id);
      continue;
    }
    *request.add_read_ranges() = std::move(range);
  }
  if (request.read_ranges().empty()) {
    if (!it->active_ranges.empty()) return;
    if (MaybeCancelDrainingStream(lk, it)) return;
    // Every queued range was cancelled before it was sent, and no other range
    // is in flight. No write or `Read()` completion follows, so mark the
    // pending `Read()` idle here.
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

  // Assign CurrentStream to a temporary variable to prevent
  // lifetime extension which can cause the lock to be held until the
  // end of the block.
  std::shared_ptr<OpenStream> current_stream = read_stream->stream;
  lk.unlock();
  current_stream->SetReadActive(active, sequence);
  current_stream->Read().then(
      [w = WeakFromThis(), read_stream, current_stream](auto f) {
        if (auto self = w.lock()) {
          self->OnRead(read_stream, current_stream, f.get());
        }
      });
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
  bool const first_metadata =
      !metadata_.has_value() && response->has_metadata();
  if (response->has_metadata()) {
    metadata_ = std::move(*response->mutable_metadata());
  }
  bool is_transcoded = false;
  std::optional<std::int64_t> object_size;
  if (metadata_.has_value()) {
    is_transcoded = metadata_->content_encoding() == "gzip";
    object_size = metadata_->size();
  }
  if (first_metadata) {
    EnablePendingFullObjectValidation(lk, is_transcoded, object_size);
  }
  if (response->has_read_handle()) {
    *read_object_spec_.mutable_read_handle() =
        std::move(*response->mutable_read_handle());
  }
  // Release the lock while notifying the ranges. The notifications may trigger
  // application code, and that code may callback on this class.
  lk.unlock();

  std::vector<std::int64_t> touched_ids;
  std::vector<std::int64_t> ended_ids;
  touched_ids.reserve(response->object_data_ranges_size());
  for (google::storage::v2::ObjectRangeData& range_data :
       *response->mutable_object_data_ranges()) {
    std::int64_t const id = range_data.read_range().read_id();
    touched_ids.push_back(id);
    if (range_data.range_end()) ended_ids.push_back(id);
    if (!DeliverRangeData(read_stream, stream, id, std::move(range_data),
                          is_transcoded, object_size)) {
      break;
    }
  }
  SortAndUnique(ended_ids);
  SortAndUnique(touched_ids);
  lk.lock();
  auto it_final = stream_manager_->Find(read_stream);
  if (it_final == stream_manager_->End() || !it_final->stream ||
      it_final->stream->stream != stream || it_final->stream->finish_pending) {
    return;
  }
  RecordAndCleanupDoneRanges(it_final, touched_ids, ended_ids);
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
  // `Resume()` and `RecordAndCleanupDoneRanges()`.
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
    google::storage::v2::ObjectRangeData range_data, bool is_transcoded,
    std::optional<std::int64_t> object_size) {
  std::size_t const chunk_size = range_data.checksummed_data().content().size();

  bool evict = false;
  bool charged_pacing = false;
  // Declared before `lk` so `range` is released after `mu_` unlocks.
  std::shared_ptr<ReadRange> range;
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
  auto const range_it = it_curr->active_ranges.find(id);
  if (range_it == it_curr->active_ranges.end()) return true;
  range = range_it->second;
  if (range->IsDone()) return true;
  bool const range_end = range_data.range_end();
  bool const was_unclaimed = unclaimed_ranges_.count(id) != 0;
  evict = ApplyPacingAndCheckEviction(id, chunk_size, range_end, it_curr);
  charged_pacing = was_unclaimed && !evict;
  if (!evict) ++read_stream->active_deliveries;
  lk.unlock();

  if (evict) {
    // Complete the evicted range with an error.
    range->OnFinish(Status(StatusCode::kResourceExhausted,
                           "Evicted pre-warmed range due to pacing limit"));
    return true;
  }
  ReadRange::ReadChunkResult result =
      range->ApplyReadChunk(std::move(range_data), is_transcoded, object_size);

  lk.lock();
  bool const notify_resume =
      --read_stream->active_deliveries == 0 && read_stream->resuming;
  if (!result.buffered && charged_pacing) {
    // The chunk failed validation or the range finished concurrently without
    // buffering it, so refund the pacing budget if the range is still
    // unclaimed.
    auto unclaimed_it = unclaimed_ranges_.find(id);
    if (unclaimed_it != unclaimed_ranges_.end()) {
      std::size_t const refund =
          (std::min)(unclaimed_it->second.bytes_buffered, chunk_size);
      unclaimed_it->second.bytes_buffered -= refund;
      total_prewarmed_bytes_buffered_ -= refund;
    }
  }
  // On a nonfinal chunk checksum failure, record `id` as draining before
  // notifying the reader so an inline retry avoids this stream (and a
  // sole-range stream cancels immediately).
  bool unlocked_by_cancel = false;
  if (result.checksum_error && !range_end) {
    auto it_err = stream_manager_->Find(read_stream);
    if (!cancelled_ && it_err != stream_manager_->End() && it_err->stream &&
        it_err->stream->stream == stream && !it_err->stream->finish_pending &&
        !it_err->stream->resuming) {
      auto err_range_it = it_err->active_ranges.find(id);
      if (err_range_it != it_err->active_ranges.end() &&
          !IsQueuedRange(*it_err->stream, id)) {
        it_err->active_ranges.erase(err_range_it);
        it_err->stream->cancelled_read_ids.insert(id);
        unlocked_by_cancel = MaybeCancelDrainingStream(lk, it_err);
      }
    }
  }
  if (!unlocked_by_cancel) lk.unlock();
  if (notify_resume) delivery_cv_.notify_all();
  result.Notify();
  return true;
}

void ObjectDescriptorImpl::RecordAndCleanupDoneRanges(
    StreamIterator it, std::vector<std::int64_t> const& touched_ids,
    std::vector<std::int64_t> const& ended_ids) {
  for (std::int64_t const id : touched_ids) {
    auto const range_it = it->active_ranges.find(id);
    if (range_it == it->active_ranges.end() || !range_it->second->IsDone() ||
        IsQueuedRange(*it->stream, id)) {
      continue;
    }
    if (range_it->second->HasError() &&
        !std::binary_search(ended_ids.begin(), ended_ids.end(), id)) {
      it->stream->cancelled_read_ids.insert(id);
    }
    it->active_ranges.erase(range_it);
  }
  for (std::int64_t const id : ended_ids) {
    it->stream->cancelled_read_ids.erase(id);
  }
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
  if (IsQueuedRange(rs, id)) {
    // Queued ranges have not been written on the wire yet; `Flush()` drops
    // them cleanly without recording `cancelled_read_ids`.
    return;
  }
  it->active_ranges.erase(range_it);
  rs.cancelled_read_ids.insert(id);
  if (rs.resuming) {
    // The stream is already reconnecting (or self-cancelling). Recording `id`
    // in `cancelled_read_ids` lets `OnResume()` carry it over to the
    // replacement stream if `Resume()` had already sent it in the open
    // request.
    return;
  }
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
    if (!range_end && it->stream) it->stream->cancelled_read_ids.insert(id);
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

void ObjectDescriptorImpl::OnFinish(
    std::shared_ptr<ReadStream> const& read_stream,
    std::shared_ptr<OpenStream> const& stream, Status const& status) {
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
      bool const has_other_live_stream =
          stream_manager_->GetLeastBusyStream(
              [&read_stream](StreamManager::Stream const& s) {
                auto const* rs = s.stream.get();
                return rs != nullptr && s.stream != read_stream &&
                       ((!rs->opening && !rs->finish_pending &&
                         !rs->resuming) ||
                        rs->self_cancelled);
              }) != stream_manager_->End();
      if (has_other_live_stream && it->active_ranges.empty()) {
        it->stream->next_request.Clear();
        stream_manager_->RemoveStreamAndExtractRanges(it);
        return;
      }
      lk.unlock();
      return Resume(read_stream, Status{}, google::rpc::Status{},
                    ResumeKind::kSelfCancelled);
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
  // Declared before `lk` so completed ranges erased below are released after
  // `mu_` unlocks.
  std::vector<std::shared_ptr<ReadRange>> done_ranges;
  std::unique_lock<std::mutex> lk(mu_);
  if (cancelled_) return;
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream) return;
  // Set resuming flag to true to prevent any concurrent Flush() from writing
  // to the dying stream while we establish a new one.
  it->stream->resuming = true;
  if (it->stream->active_deliveries > 0) {
    delivery_cv_.wait(
        lk, [&read_stream] { return read_stream->active_deliveries == 0; });
    if (cancelled_) return;
    it = stream_manager_->Find(read_stream);
    if (it == stream_manager_->End() || !it->stream) return;
  }
  // Clear queued requests and pre-resume cancelled IDs only after waiting for
  // in-flight deliveries: a concurrent `Read()` or failover during the wait
  // adds to both `active_ranges` and `next_request`, so it will be included in
  // `request` below and must not be flushed again in `OnResume()`. Anything
  // added after `mu_` unlocks below will be carried over in `OnResume()`.
  it->stream->next_request.Clear();
  it->stream->cancelled_read_ids.clear();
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
      done_ranges.push_back(std::move(range_it->second));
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
  bool const silent_idle_reopen =
      (status.ok() || kind == ResumeKind::kSelfCancelled) &&
      request.read_ranges().empty();
  std::string resume_token =
      NextResumeToken(&it->stream->retry_token, make_retry_token_, report);
  lk.unlock();
  done_ranges.clear();
  if (report) LogTransientRetry("Open/resume", resource, status, attempt);
  TrackPendingOpen(
      StartResumeOpen(make_stream_, make_clean_resume_stream_,
                      make_resume_stream_, std::move(request),
                      std::move(resume_token), silent_idle_reopen),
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
  new_read_stream->retry_token = std::move(result->retry_token);
  new_read_stream->resume_policy->OnStartSuccess();
  new_read_stream->write_pending = false;
  new_read_stream->read_pending = false;
  new_read_stream->finish_pending = false;
  new_read_stream->resuming = false;
  new_read_stream->next_request = std::move(queued_request);
  new_read_stream->cancelled_read_ids =
      std::move(it->stream->cancelled_read_ids);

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

    std::vector<RangeErrorNotification> notify;
    if (!MatchReadRangeErrors(*it, error, notify)) continue;
    if (notify.empty()) return ResumeKind::kRangeError;

    lk.unlock();
    for (RangeErrorNotification const& n : notify) {
      n.range->OnFinish(n.status);
    }
    lk.lock();
    // Note the resume policy is not consulted on this path: the ranges named
    // in the error have been completed with their own status, and the stream
    // is re-opened only to carry the ones that are left.
    if (cancelled_) {
      lk.unlock();
      return ResumeKind::kRangeError;
    }
    auto it_curr = stream_manager_->Find(read_stream);
    if (it_curr == stream_manager_->End() || !it_curr->stream) {
      lk.unlock();
      return ResumeKind::kRangeError;
    }
    for (RangeErrorNotification const& n : notify) {
      auto const range_it = it_curr->active_ranges.find(n.id);
      if (range_it != it_curr->active_ranges.end() &&
          range_it->second->IsDone()) {
        it_curr->active_ranges.erase(range_it);
      }
    }
    lk.unlock();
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

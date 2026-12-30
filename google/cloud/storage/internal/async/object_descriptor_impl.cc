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
#include <thread>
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
    std::unordered_map<std::int64_t,
                       MultiStreamManager<ReadStream, ReadRange>::ActiveRange>&
        active_ranges,
    std::unordered_set<std::int64_t>& cancelled_read_ids,
    google::storage::v2::BidiReadObjectError const& error,
    std::vector<RangeErrorNotification>& notify) {
  bool matched = false;
  for (auto const& re : error.read_range_errors()) {
    auto const range_it = active_ranges.find(re.read_id());
    if (range_it != active_ranges.end()) {
      notify.push_back(
          RangeErrorNotification{re.read_id(), range_it->second.range,
                                 MakeStatusFromRpcError(re.status())});
      matched = true;
    } else if (cancelled_read_ids.erase(re.read_id()) != 0) {
      matched = true;
    }
  }
  return matched;
}

bool MatchReadRangeErrors(
    MultiStreamManager<ReadStream, ReadRange>::Stream& stream_entry,
    google::storage::v2::BidiReadObjectError const& error,
    std::vector<RangeErrorNotification>& notify) {
  return MatchReadRangeErrors(stream_entry.active_ranges,
                              stream_entry.stream->cancelled_read_ids, error,
                              notify);
}

bool ExtractReadRangeErrors(
    std::unordered_map<std::int64_t,
                       MultiStreamManager<ReadStream, ReadRange>::ActiveRange>&
        ranges,
    std::unordered_set<std::int64_t>& cancelled_read_ids,
    google::rpc::Status const& proto_status,
    std::vector<RangeErrorNotification>& range_errors) {
  bool matched = false;
  for (auto const& any : proto_status.details()) {
    auto error = google::storage::v2::BidiReadObjectError{};
    if (!any.UnpackTo(&error)) continue;
    if (MatchReadRangeErrors(ranges, cancelled_read_ids, error, range_errors)) {
      matched = true;
    }
  }
  for (RangeErrorNotification const& n : range_errors) {
    ranges.erase(n.id);
  }
  return matched;
}

void NotifyRangeErrors(
    std::vector<RangeErrorNotification> const& range_errors) {
  for (RangeErrorNotification const& n : range_errors) {
    n.range->OnFinish(n.status);
  }
}

template <typename RangeContainer>
void AppendActiveRanges(
    RangeContainer& source,
    std::unordered_map<std::int64_t, MultiStreamManager<ReadStream, ReadRange>::
                                         ActiveRange> const& active_ranges,
    google::storage::v2::BidiReadObjectRequest& dest) {
  for (google::storage::v2::ReadRange& rr : source) {
    if (active_ranges.count(rr.read_id()) != 0) {
      *dest.add_read_ranges() = std::move(rr);
    }
  }
}

bool IsOpening(ReadStream const& rs) {
  return rs.lifecycle == StreamLifecycle::kOpening;
}

bool IsQueuedRange(ReadStream const& rs, std::int64_t id) {
  auto const& queued = rs.next_request.read_ranges();
  return std::any_of(queued.begin(), queued.end(),
                     [id](google::storage::v2::ReadRange const& r) {
                       return r.read_id() == id;
                     });
}

bool RemoveQueuedRange(ReadStream& rs, std::int64_t id) {
  auto* ranges = rs.next_request.mutable_read_ranges();
  bool removed = false;
  for (int i = 0; i < ranges->size();) {
    if (ranges->Get(i).read_id() == id) {
      ranges->DeleteSubrange(i, 1);
      removed = true;
    } else {
      ++i;
    }
  }
  return removed;
}

bool IsNonClosingStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  return s.stream != nullptr &&
         s.stream->lifecycle != StreamLifecycle::kClosing;
}

bool IsEstablishedLiveStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  ReadStream const* rs = s.stream.get();
  return rs != nullptr && rs->lifecycle != StreamLifecycle::kClosing &&
         !IsOpening(*rs) && !rs->finish_pending && !rs->resuming &&
         !rs->self_cancelled;
}

bool IsIdleEstablishedStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  ReadStream const* rs = s.stream.get();
  return rs != nullptr &&
         (rs->lifecycle == StreamLifecycle::kActive ||
          rs->lifecycle == StreamLifecycle::kIdle) &&
         s.active_ranges.empty() && rs->cancelled_read_ids.empty() &&
         !rs->write_pending && !rs->resuming && !rs->finish_pending;
}

bool IsHealthyOrUnclaimedOpeningStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  ReadStream const* rs = s.stream.get();
  return rs != nullptr && rs->lifecycle != StreamLifecycle::kClosing &&
         !rs->resuming && !rs->finish_pending &&
         rs->cancelled_read_ids.empty() &&
         (!IsOpening(*rs) || s.active_ranges.empty());
}

bool IsEstablishedHealthyStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  ReadStream const* rs = s.stream.get();
  return rs != nullptr &&
         (rs->lifecycle == StreamLifecycle::kActive ||
          rs->lifecycle == StreamLifecycle::kIdle) &&
         !rs->resuming && !rs->finish_pending && rs->cancelled_read_ids.empty();
}

bool IsEstablishedDrainingStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  ReadStream const* rs = s.stream.get();
  return rs != nullptr && rs->lifecycle == StreamLifecycle::kActive &&
         !rs->resuming && !rs->finish_pending;
}

bool IsResumingStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  ReadStream const* rs = s.stream.get();
  return rs != nullptr && rs->lifecycle == StreamLifecycle::kActive &&
         rs->resuming;
}

bool IsOpeningStream(
    MultiStreamManager<ReadStream, ReadRange>::Stream const& s) {
  ReadStream const* rs = s.stream.get();
  return rs != nullptr && IsOpening(*rs);
}

template <typename Manager, typename... Preds>
typename Manager::StreamIterator SelectFirstMatchingStream(
    Manager& manager, std::size_t range_threshold, Preds&&... preds) {
  auto it = manager.End();
  static_cast<void>(((it = manager.GetLeastLoadedStream(
                          std::forward<Preds>(preds), range_threshold),
                      it != manager.End()) ||
                     ...));
  return it;
}

std::size_t ComputeScaleOutRangeThreshold(Options const& options) {
  if (!options.has<MultiStreamScaleOutRangeThresholdOption>()) {
    return kDefaultMultiStreamScaleOutRangeThreshold;
  }
  return (std::max)(std::size_t{1},
                    options.get<MultiStreamScaleOutRangeThresholdOption>());
}

std::int64_t ComputeScaleOutBytesThreshold(Options const& options) {
  std::int64_t threshold = kDefaultMultiStreamScaleOutBytesThreshold;
  if (options.has<MultiStreamScaleOutBytesThresholdOption>()) {
    std::int64_t const configured =
        options.get<MultiStreamScaleOutBytesThresholdOption>();
    if (configured > 0) threshold = configured;
  }
  if (options.has<storage::MaximumRangeSizeOption>()) {
    std::int64_t const max_range =
        options.get<storage::MaximumRangeSizeOption>();
    if (max_range > 0) threshold = (std::min)(threshold, max_range);
  }
  return threshold;
}

void SortAndUnique(std::vector<std::int64_t>& ids) {
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}

// GCS BidiReadObjectRequest supports at most 100 read_ranges per message.
int constexpr kMaxRangesPerRequest = 100;
std::chrono::seconds constexpr kInitialScaleOutBackoff{1};
std::chrono::seconds constexpr kMaxScaleOutBackoff{60};
std::chrono::milliseconds constexpr kMaxIdleSweepTick{1000};
std::size_t constexpr kMinStreamsForIdlePruning = 1;

std::chrono::milliseconds IdlePressureHysteresis(
    std::chrono::milliseconds timeout) {
  return timeout > std::chrono::milliseconds{0}
             ? (std::min)(timeout, kMaxIdleSweepTick)
             : kMaxIdleSweepTick;
}

bool HasOtherEstablishedLiveStream(
    MultiStreamManager<ReadStream, ReadRange> const& stream_manager,
    std::shared_ptr<ReadStream> const& excluded) {
  return stream_manager.CountIf(
             [&excluded](MultiStreamManager<ReadStream,
                                            ReadRange>::Stream const& other) {
               return other.stream != excluded &&
                      IsEstablishedLiveStream(other);
             }) > 0;
}

// Evaluates an idle stream during an idle sweep: reactivates it if new work
// arrived, otherwise returns true when it is eligible to be pruned.
bool ShouldPruneIdleStream(
    MultiStreamManager<ReadStream, ReadRange> const& stream_manager,
    MultiStreamManager<ReadStream, ReadRange>::Stream& entry,
    internal::SteadyClock::time_point now, std::chrono::milliseconds timeout,
    bool under_pressure, std::chrono::milliseconds pressure_hysteresis,
    std::size_t remaining, bool& has_remaining_idle) {
  ReadStream& rs = *entry.stream;
  if (rs.finish_pending || rs.self_cancelled) return false;
  if (!entry.active_ranges.empty() || rs.write_pending ||
      rs.first_response_pending || !rs.next_request.read_ranges().empty() ||
      rs.resuming || !rs.cancelled_read_ids.empty()) {
    rs.lifecycle = StreamLifecycle::kActive;
    return false;
  }
  auto const idle_age = std::chrono::duration_cast<std::chrono::milliseconds>(
      now - rs.idle_since);
  bool const timed_out =
      timeout > std::chrono::milliseconds{0} && idle_age >= timeout;
  bool const pressure_prune = under_pressure && idle_age >= pressure_hysteresis;
  if (!timed_out && !pressure_prune) {
    has_remaining_idle = true;
    return false;
  }
  if (remaining <= kMinStreamsForIdlePruning) return false;
  // Do not prune an idle stream unless another established live stream exists;
  // an opening placeholder or reconnecting sibling may still fail and leave
  // the descriptor with zero streams.
  if (!HasOtherEstablishedLiveStream(stream_manager, entry.stream)) {
    has_remaining_idle = true;
    return false;
  }
  return true;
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
          std::move(transport_ok), std::shared_ptr<BidiStreamBudget>{}) {}

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactories factories,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok)
    : ObjectDescriptorImpl(
          std::move(cq), std::move(resume_policy), std::move(factories),
          std::move(read_object_spec), std::move(stream), std::move(options),
          std::move(transport_ok), std::shared_ptr<BidiStreamBudget>{}) {}

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactories factories,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok, std::string initial_retry_token)
    : ObjectDescriptorImpl(
          std::move(cq), std::move(resume_policy), std::move(factories),
          std::move(read_object_spec), std::move(stream), std::move(options),
          std::move(transport_ok), std::shared_ptr<BidiStreamBudget>{},
          std::make_shared<internal::SteadyClock>(),
          std::move(initial_retry_token)) {}

ObjectDescriptorImpl::ObjectDescriptorImpl(
    CompletionQueue cq, std::unique_ptr<storage::ResumePolicy> resume_policy,
    OpenStreamFactories factories,
    google::storage::v2::BidiReadObjectSpec read_object_spec,
    std::shared_ptr<OpenStream> stream, Options options,
    std::function<bool()> transport_ok,
    std::shared_ptr<BidiStreamBudget> budget,
    std::shared_ptr<internal::SteadyClock> clock,
    std::string initial_retry_token)
    : cq_(std::move(cq)),
      resume_policy_prototype_(std::move(resume_policy)),
      make_stream_(std::move(factories.make_stream)),
      make_clean_resume_stream_(std::move(factories.make_clean_resume_stream)),
      make_subsequent_stream_(std::move(factories.make_subsequent_stream)),
      make_resume_stream_(std::move(factories.make_resume_stream)),
      make_retry_token_(std::move(factories.make_retry_token)),
      read_object_spec_(std::move(read_object_spec)),
      options_(std::move(options)),
      max_streams_per_descriptor_(EffectiveMaxStreamsPerDescriptor(options_)),
      scale_out_range_threshold_(ComputeScaleOutRangeThreshold(options_)),
      scale_out_bytes_threshold_(ComputeScaleOutBytesThreshold(options_)),
      budget_(std::move(budget)),
      clock_(clock ? std::move(clock)
                   : std::make_shared<internal::SteadyClock>()),
      has_initial_read_ranges_(options_.has<ReadRangesOption>()),
      transport_ok_(std::move(transport_ok)) {
  auto initial_read_stream = std::make_shared<ReadStream>(
      std::move(stream), resume_policy_prototype_->clone());
  initial_read_stream->retry_token = std::move(initial_retry_token);
  if (budget_) {
    initial_read_stream->budget_lease = budget_->AcquirePrimary();
  }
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
    std::unique_lock<std::mutex> lk(mu_);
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
        std::int64_t const prewarm_unread =
            ComputeInitialUnreadBytes(dr.config.offset, dr.config.length, lk);
        stream_manager_->AddRange(it, dr.read_id, range, prewarm_unread);
        // Cache them so subsequent `Read()` calls can claim them.
        auto [cache_it, inserted] = prewarmed_ranges_.emplace(
            range_key, PrewarmedRange{range, dr.read_id});
        // Mark them as unclaimed for pacing checks and store the iterator.
        unclaimed_ranges_.emplace(dr.read_id, UnclaimedRangeState{0, cache_it});
        pending_metadata_ranges_.push_back(PendingMetadataRange{
            dr.read_id, dr.config.offset, dr.config.length, range});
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
    if (stream_manager_->CountIf(IsNonClosingStream) == 0) return false;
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
  future<void> idle_sweep_timer;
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
    idle_sweep_timer = std::move(idle_sweep_timer_);
    idle_sweep_armed_ = false;
    ++idle_sweep_epoch_;
  }
  // Cancelling a stream or an open can run a continuation that takes `mu_`.
  for (std::shared_ptr<ReadStream> const& stream : streams) {
    stream->Cancel();
  }
  if (idle_sweep_timer.valid()) idle_sweep_timer.cancel();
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
                       future<StatusOr<OpenStreamResult>> f) mutable {
        // Move `on_open` to a local so any captured `ReadStream` (and its
        // `BidiStreamBudgetLease`) is released as soon as the callback returns,
        // even if the shared future state stays alive.
        OnOpen cb = std::move(on_open);
        on_open = nullptr;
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
        cb(*self, std::move(result));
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

std::int64_t ObjectDescriptorImpl::ComputeInitialUnreadBytes(
    std::int64_t start, std::int64_t length,
    std::unique_lock<std::mutex> const&) const {
  if (length < 0) return 0;
  // Clamp against `metadata_->size()` only for finalized objects; unfinalized
  // appendable objects can grow past their open-time size.
  bool const finalized =
      metadata_.has_value() && metadata_->has_finalize_time();
  std::optional<std::int64_t> const normalized =
      NormalizeReadLimit(start, length);
  if (start < 0) {
    std::int64_t expected = normalized.value_or(0);
    if (finalized) expected = (std::min)(expected, metadata_->size());
    return (std::max)(std::int64_t{0}, expected);
  }
  if (normalized.has_value()) {
    if (finalized) {
      if (start >= metadata_->size()) return 0;
      return (std::min)(*normalized, metadata_->size() - start);
    }
    return *normalized;
  }
  // Unbounded read (`ReadFromOffset(start)`).
  if (finalized) {
    if (start >= metadata_->size()) return 0;
    return metadata_->size() - start;
  }
  return scale_out_bytes_threshold_;
}

bool ObjectDescriptorImpl::IsStreamSaturated(
    StreamManager::Stream const& s) const {
  return s.active_ranges.size() >= scale_out_range_threshold_ ||
         s.total_unread_bytes >= scale_out_bytes_threshold_;
}

bool ObjectDescriptorImpl::HasSaturatedStreamLocked(
    std::unique_lock<std::mutex> const&) const {
  return stream_manager_->CountIf([this](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && rs->lifecycle != StreamLifecycle::kClosing &&
           !rs->resuming && !rs->finish_pending && IsStreamSaturated(s);
  }) > 0;
}

bool ObjectDescriptorImpl::HasOtherLiveStreamLocked(
    std::shared_ptr<ReadStream> const& excluded,
    std::unique_lock<std::mutex> const&) const {
  return stream_manager_->CountIf([&excluded](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && s.stream != excluded &&
           rs->lifecycle != StreamLifecycle::kClosing &&
           ((!IsOpening(*rs) && !rs->finish_pending && !rs->resuming) ||
            rs->self_cancelled);
  }) > 0;
}

std::size_t ObjectDescriptorImpl::NonClosingStreamCountLocked(
    std::unique_lock<std::mutex> const&) const {
  return stream_manager_->CountIf(IsNonClosingStream);
}

google::storage::v2::BidiReadObjectSpec
ObjectDescriptorImpl::BuildReadObjectSpecLocked(
    std::unique_lock<std::mutex> const&) const {
  google::storage::v2::BidiReadObjectSpec spec = read_object_spec_;
  // A token-only `BidiReadObjectRedirectedError` can leave an empty
  // `read_handle` on `read_object_spec_`; drop it so we never transmit an empty
  // required `BidiReadHandle.handle` field.
  if (spec.has_read_handle() && spec.read_handle().handle().empty()) {
    spec.clear_read_handle();
  }
  // Pin generation whenever the caller opened without one and metadata has a
  // non-zero generation, even when a `read_handle` is set, so subsequent
  // streams and resumes never mix object versions across an overwrite.
  if (spec.generation() == 0 && metadata_.has_value() &&
      metadata_->generation() != 0) {
    spec.set_generation(metadata_->generation());
  }
  return spec;
}

bool ObjectDescriptorImpl::CanScaleOutLocked(
    std::unique_lock<std::mutex> const&) const {
  if (cancelled_ || max_streams_per_descriptor_ <= 1) return false;
  // Count every stream still owned by this descriptor (including `kOpening` and
  // `kClosing`) until `OnFinish()` completes and releases its budget lease.
  if (stream_manager_->Size() >= max_streams_per_descriptor_) return false;
  if (scale_out_backoff_ > std::chrono::seconds{0} &&
      clock_->Now() < next_scale_out_allowed_) {
    return false;
  }
  return true;
}

std::chrono::milliseconds ObjectDescriptorImpl::IdleSecondaryTimeout() const {
  if (!options_.has<storage_experimental::IdleSecondaryStreamTimeoutOption>()) {
    return kDefaultIdleSecondaryStreamTimeout;
  }
  std::chrono::milliseconds const configured =
      options_.get<storage_experimental::IdleSecondaryStreamTimeoutOption>();
  return configured > std::chrono::milliseconds{0}
             ? configured
             : std::chrono::milliseconds{0};
}

std::chrono::milliseconds ObjectDescriptorImpl::IdleSweepInterval() const {
  std::chrono::milliseconds const timeout = IdleSecondaryTimeout();
  if (timeout > std::chrono::milliseconds{0}) {
    return (std::min)(timeout, kMaxIdleSweepTick);
  }
  if (budget_) return kMaxIdleSweepTick;
  return std::chrono::milliseconds{0};
}

std::optional<ObjectDescriptorImpl::IdleSweepSchedule>
ObjectDescriptorImpl::MaybeMarkStreamIdleLocked(
    StreamIterator it, std::unique_lock<std::mutex> const& lk) {
  if (cancelled_ || it == stream_manager_->End() || !it->stream) {
    return std::nullopt;
  }
  ReadStream& rs = *it->stream;
  if (rs.lifecycle != StreamLifecycle::kActive || rs.finish_pending ||
      rs.self_cancelled || rs.resuming || rs.write_pending ||
      rs.first_response_pending || !it->active_ranges.empty() ||
      !rs.cancelled_read_ids.empty() ||
      !rs.next_request.read_ranges().empty()) {
    return std::nullopt;
  }
  rs.lifecycle = StreamLifecycle::kIdle;
  rs.idle_since = clock_->Now();

  if (idle_sweep_armed_ ||
      NonClosingStreamCountLocked(lk) <= kMinStreamsForIdlePruning) {
    return std::nullopt;
  }
  std::chrono::milliseconds const interval = IdleSweepInterval();
  if (interval <= std::chrono::milliseconds{0}) {
    return std::nullopt;
  }
  idle_sweep_armed_ = true;
  std::uint64_t const epoch = ++idle_sweep_epoch_;
  return IdleSweepSchedule{epoch, interval};
}

void ObjectDescriptorImpl::ArmIdleSweepTimer(IdleSweepSchedule schedule) {
  if (schedule.interval <= std::chrono::milliseconds{0}) return;
  // Keep `*this` alive across `MakeRelativeTimer()` in case a synchronous
  // completion cancels a stream and drops the last external reference.
  std::shared_ptr<ObjectDescriptorImpl> const self = shared_from_this();
  {
    std::scoped_lock<std::mutex> lk(mu_);
    if (cancelled_ || !idle_sweep_armed_ ||
        schedule.epoch != idle_sweep_epoch_) {
      return;
    }
    arming_idle_sweep_epoch_ = schedule.epoch;
    arming_idle_sweep_thread_ = std::this_thread::get_id();
  }
  future<void> timer =
      cq_.MakeRelativeTimer(schedule.interval)
          .then([w = WeakFromThis(), epoch = schedule.epoch](
                    future<StatusOr<std::chrono::system_clock::time_point>> f) {
            std::shared_ptr<ObjectDescriptorImpl> self = w.lock();
            if (!self) return;
            self->OnIdleSweepTimer(epoch, f.get().ok());
          });
  std::unique_lock<std::mutex> lk(mu_);
  if (arming_idle_sweep_epoch_ == schedule.epoch &&
      arming_idle_sweep_thread_ == std::this_thread::get_id()) {
    arming_idle_sweep_epoch_ = 0;
  }
  if (cancelled_ || !idle_sweep_armed_ || schedule.epoch != idle_sweep_epoch_) {
    lk.unlock();
    if (timer.valid()) timer.cancel();
    return;
  }
  idle_sweep_timer_ = std::move(timer);
}

void ObjectDescriptorImpl::OnIdleSweepTimer(std::uint64_t epoch, bool ok) {
  std::vector<std::shared_ptr<OpenStream>> to_cancel;
  std::optional<IdleSweepSchedule> next_schedule;
  {
    std::unique_lock<std::mutex> lk(mu_);
    bool const completed_inline =
        arming_idle_sweep_epoch_ == epoch &&
        arming_idle_sweep_thread_ == std::this_thread::get_id();
    if (completed_inline) arming_idle_sweep_epoch_ = 0;
    if (cancelled_ || !ok || epoch != idle_sweep_epoch_) return;
    idle_sweep_armed_ = false;
    idle_sweep_timer_ = future<void>{};

    std::size_t remaining = NonClosingStreamCountLocked(lk);
    if (remaining <= kMinStreamsForIdlePruning) return;

    auto const now = clock_->Now();
    std::chrono::milliseconds const timeout = IdleSecondaryTimeout();
    bool const under_pressure = budget_ && budget_->IsUnderPressure();
    std::chrono::milliseconds const pressure_hysteresis =
        IdlePressureHysteresis(timeout);
    bool has_remaining_idle = false;

    for (std::shared_ptr<ReadStream> const& s : stream_manager_->GetStreams()) {
      auto it = stream_manager_->Find(s);
      if (it == stream_manager_->End() || !it->stream) continue;
      ReadStream& rs = *it->stream;
      if (rs.lifecycle != StreamLifecycle::kIdle) continue;
      if (!ShouldPruneIdleStream(*stream_manager_, *it, now, timeout,
                                 under_pressure, pressure_hysteresis, remaining,
                                 has_remaining_idle)) {
        continue;
      }
      rs.lifecycle = StreamLifecycle::kClosing;
      --remaining;
      if (rs.stream) to_cancel.push_back(rs.stream);
    }

    // Do not re-arm if `MakeRelativeTimer()` completed synchronously inline;
    // otherwise a mock CQ returning a ready future would spin infinitely.
    std::chrono::milliseconds const interval = IdleSweepInterval();
    if (!completed_inline && has_remaining_idle &&
        remaining > kMinStreamsForIdlePruning &&
        interval > std::chrono::milliseconds{0}) {
      idle_sweep_armed_ = true;
      next_schedule = IdleSweepSchedule{++idle_sweep_epoch_, interval};
    }
  }
  for (std::shared_ptr<OpenStream> const& stream : to_cancel) {
    stream->Cancel();
  }
  if (next_schedule.has_value()) ArmIdleSweepTimer(*next_schedule);
}

ObjectDescriptorImpl::StreamIterator
ObjectDescriptorImpl::SelectUnsaturatedStreamForRead(
    std::unique_lock<std::mutex> const&) {
  auto is_unsaturated_healthy_or_unclaimed =
      [this](StreamManager::Stream const& s) {
        return IsHealthyOrUnclaimedOpeningStream(s) && !IsStreamSaturated(s);
      };
  auto is_unsaturated_non_draining = [this](StreamManager::Stream const& s) {
    ReadStream const* rs = s.stream.get();
    return rs != nullptr && rs->lifecycle != StreamLifecycle::kClosing &&
           !rs->resuming && !rs->finish_pending &&
           rs->cancelled_read_ids.empty() && !IsStreamSaturated(s);
  };
  return SelectFirstMatchingStream(
      *stream_manager_, scale_out_range_threshold_, IsIdleEstablishedStream,
      is_unsaturated_healthy_or_unclaimed, is_unsaturated_non_draining);
}

ObjectDescriptorImpl::StreamIterator
ObjectDescriptorImpl::SelectFallbackStreamForRead(
    std::unique_lock<std::mutex> const&) {
  // Called only after `SelectUnsaturatedStreamForRead()` returned `End()`, so
  // no idle established stream exists. Prefer an unclaimed opening placeholder
  // or healthy established stream, then draining, reconnecting, claimed
  // opening, and finally any remaining non-closing stream.
  return SelectFirstMatchingStream(
      *stream_manager_, scale_out_range_threshold_,
      IsHealthyOrUnclaimedOpeningStream, IsEstablishedDrainingStream,
      IsResumingStream, IsOpeningStream, IsNonClosingStream);
}

ObjectDescriptorImpl::StreamIterator
ObjectDescriptorImpl::SelectStreamForFailover(
    std::unique_lock<std::mutex> const&) {
  // Prefer an established healthy stream so ranges from a failed open do not
  // hop onto another opening placeholder.
  return SelectFirstMatchingStream(
      *stream_manager_, scale_out_range_threshold_, IsEstablishedHealthyStream,
      IsEstablishedDrainingStream, IsResumingStream, IsOpeningStream,
      IsNonClosingStream);
}

void ObjectDescriptorImpl::LaunchSubsequentStream(
    std::unique_lock<std::mutex> lk, BidiStreamBudgetLease lease,
    std::optional<google::storage::v2::ReadRange> initial_range,
    std::shared_ptr<ReadRange> range_state, std::int64_t unread_bytes) {
  std::shared_ptr<ReadStream> placeholder =
      std::make_shared<ReadStream>(nullptr, resume_policy_prototype_->clone());
  placeholder->lifecycle = StreamLifecycle::kOpening;
  placeholder->budget_lease = std::move(lease);

  auto it = stream_manager_->AddStream(placeholder);
  google::storage::v2::BidiReadObjectRequest request;
  *request.mutable_read_object_spec() = BuildReadObjectSpecLocked(lk);
  if (initial_range.has_value() && range_state) {
    std::int64_t const id = initial_range->read_id();
    stream_manager_->AddRange(it, id, std::move(range_state), unread_bytes);
    *request.add_read_ranges() = *initial_range;
    placeholder->opening_initial_ranges.push_back(std::move(*initial_range));
  }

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

void ObjectDescriptorImpl::MakeSubsequentStream() {
  std::unique_lock<std::mutex> lk(mu_);
  // Do not open new streams if the descriptor was cancelled or all existing
  // streams have already failed permanently.
  if (cancelled_ || NonClosingStreamCountLocked(lk) == 0) return;
  // Reuse an idle established stream if possible. Streams undergoing
  // reconnection (`resuming`) or still opening (`kOpening`) are not reused.
  if (stream_manager_->ReuseIdleStreamToFront(IsIdleEstablishedStream)) {
    return;
  }
  if (!CanScaleOutLocked(lk)) return;
  BidiStreamBudgetLease lease;
  if (budget_) {
    lease = budget_->TryAcquire();
    if (!lease.active()) return;
  }
  LaunchSubsequentStream(std::move(lk), std::move(lease), std::nullopt, nullptr,
                         0);
}

void ObjectDescriptorImpl::ReopenAfterRangeError(
    std::unique_lock<std::mutex> lk,
    std::shared_ptr<ReadStream> const& failed_stream,
    std::vector<std::pair<std::int64_t, StreamManager::ActiveRange>> pending) {
  struct SurvivingRange {
    std::int64_t id;
    StreamManager::ActiveRange entry;
    google::storage::v2::ReadRange wire_range;
  };
  std::vector<SurvivingRange> surviving;
  surviving.reserve(pending.size());
  for (auto& [id, entry] : pending) {
    auto wire_range = entry.range->RangeForResume(id);
    if (!wire_range.has_value()) continue;
    surviving.push_back(
        SurvivingRange{id, std::move(entry), std::move(*wire_range)});
  }
  if (surviving.empty()) {
    failed_stream->budget_lease.Release();
    return;
  }
  std::sort(surviving.begin(), surviving.end(),
            [](SurvivingRange const& a, SurvivingRange const& b) {
              return a.id < b.id;
            });

  std::shared_ptr<ReadStream> reopen = std::make_shared<ReadStream>(
      nullptr, std::move(failed_stream->resume_policy));
  reopen->lifecycle = StreamLifecycle::kOpening;
  reopen->budget_lease = std::move(failed_stream->budget_lease);

  auto reopen_it = stream_manager_->AddStream(reopen);
  google::storage::v2::BidiReadObjectRequest request;
  *request.mutable_read_object_spec() = BuildReadObjectSpecLocked(lk);
  for (SurvivingRange& item : surviving) {
    stream_manager_->AddRange(reopen_it, item.id, std::move(item.entry.range),
                              item.entry.unread_bytes);
    if (request.read_ranges_size() < kMaxRangesPerRequest) {
      *request.add_read_ranges() = item.wire_range;
      reopen->opening_initial_ranges.push_back(std::move(item.wire_range));
    } else {
      *reopen->next_request.add_read_ranges() = std::move(item.wire_range);
    }
  }

  std::shared_ptr<ObjectDescriptorImpl> self = shared_from_this();
  lk.unlock();
  self->TrackPendingOpen(
      make_stream_(std::move(request)),
      [reopen = std::move(reopen)](ObjectDescriptorImpl& descriptor,
                                   StatusOr<OpenStreamResult> stream_result) {
        descriptor.OnSubsequentStream(reopen, std::move(stream_result));
      });
}

void ObjectDescriptorImpl::OnSubsequentStreamFailure(
    std::unique_lock<std::mutex> lk, StreamIterator it, Status const& status) {
  std::shared_ptr<ReadStream> failed_stream = it->stream;
  std::unordered_map<std::int64_t, StreamManager::ActiveRange> ranges =
      stream_manager_->RemoveStreamAndExtractRanges(it);

  // Check for per-range `BidiReadObjectError` details before replaying
  // piggybacked ranges onto a healthy sibling stream.
  google::rpc::Status const proto_status = ExtractGrpcStatus(status);
  std::vector<RangeErrorNotification> range_errors;
  bool const matched_range_error = ExtractReadRangeErrors(
      ranges, failed_stream->cancelled_read_ids, proto_status, range_errors);

  // Per-range errors (e.g. OUT_OF_RANGE on a piggybacked range) say nothing
  // about whether the service can open a new stream, so neither advance nor
  // reset scale-out backoff.
  if (!matched_range_error) {
    scale_out_backoff_ =
        scale_out_backoff_ == std::chrono::seconds{0}
            ? kInitialScaleOutBackoff
            : (std::min)(scale_out_backoff_ * 2, kMaxScaleOutBackoff);
    next_scale_out_allowed_ = clock_->Now() + scale_out_backoff_;
  }

  std::vector<std::pair<std::int64_t, StreamManager::ActiveRange>> pending;
  pending.reserve(ranges.size());
  for (auto& [id, entry] : ranges) {
    if (!entry.range->IsDone()) pending.emplace_back(id, std::move(entry));
  }
  if (pending.empty()) {
    failed_stream->budget_lease.Release();
    lk.unlock();
    NotifyRangeErrors(range_errors);
    return;
  }

  if (NonClosingStreamCountLocked(lk) == 0) {
    if (matched_range_error) {
      ReopenAfterRangeError(std::move(lk), failed_stream, std::move(pending));
      NotifyRangeErrors(range_errors);
      return;
    }
    failed_stream->budget_lease.Release();
    lk.unlock();
    NotifyRangeErrors(range_errors);
    for (auto& [id, entry] : pending) {
      entry.range->OnFinish(status);
    }
    return;
  }

  // Release the connection budget slot immediately under `mu_` so synchronous
  // `range->OnFinish()` callbacks see the freed capacity.
  failed_stream->budget_lease.Release();
  auto target = SelectStreamForFailover(lk);
  std::shared_ptr<ReadStream> target_stream = target->stream;
  if (target_stream->lifecycle == StreamLifecycle::kIdle) {
    target_stream->lifecycle = StreamLifecycle::kActive;
  }
  for (auto& [id, entry] : pending) {
    stream_manager_->AddRange(target, id, std::move(entry.range),
                              entry.unread_bytes);
  }
  AppendActiveRanges(failed_stream->opening_initial_ranges,
                     target->active_ranges, target_stream->next_request);
  AppendActiveRanges(*failed_stream->next_request.mutable_read_ranges(),
                     target->active_ranges, target_stream->next_request);
  std::shared_ptr<OpenStream> current_stream = target_stream->stream;
  std::uint64_t const sequence =
      current_stream ? ++target_stream->read_active_sequence : 0;
  Flush(std::move(lk), target_stream);
  // If `target_stream` is an established stream, its pending `Read()` now
  // waits for data; if it is still opening, `DoRead()` arms it on open.
  if (current_stream) current_stream->SetReadActive(true, sequence);
  NotifyRangeErrors(range_errors);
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

  // Record any piggybacked initial ranges that were cancelled while opening so
  // `OnRead()` discards late server chunks cleanly.
  for (google::storage::v2::ReadRange const& rr :
       placeholder->opening_initial_ranges) {
    std::int64_t const id = rr.read_id();
    auto range_it = it->active_ranges.find(id);
    if (range_it == it->active_ranges.end() ||
        range_it->second.range->IsDone()) {
      placeholder->cancelled_read_ids.insert(id);
      StreamManager::EraseRange(it, id);
    }
  }
  placeholder->opening_initial_ranges.clear();
  stream_manager_->CleanupDoneRanges(it);

  scale_out_backoff_ = std::chrono::seconds{0};
  placeholder->stream = std::move(stream_result->stream);
  placeholder->retry_token = std::move(stream_result->retry_token);
  placeholder->resume_policy->OnStartSuccess();
  std::shared_ptr<OpenStream> new_stream = placeholder->stream;

  // Bandwidth guard: if every piggybacked range was cancelled before the open
  // finished, no other live range is bound, and another live sibling exists,
  // close this secondary stream immediately instead of draining cancelled data.
  if (it->active_ranges.empty() &&
      placeholder->next_request.read_ranges().empty() &&
      !placeholder->cancelled_read_ids.empty() &&
      HasOtherLiveStreamLocked(placeholder, lk)) {
    placeholder->lifecycle = StreamLifecycle::kClosing;
    lk.unlock();
    new_stream->Cancel();
    // Drive `Finish()` so `OnFinish()` erases the stream and releases its
    // budget lease after the underlying RPC drains.
    DoFinish(std::unique_lock<std::mutex>(mu_), placeholder, new_stream);
    return;
  }

  placeholder->lifecycle = StreamLifecycle::kActive;
  // Defer flushing queued ranges until `OnRead()` delivers `first_response`, so
  // an inline `Write()` failure cannot set `finish_pending` and discard
  // already-received piggybacked data.
  placeholder->first_response_pending = true;
  lk.unlock();
  OnRead(placeholder, new_stream, std::move(stream_result->first_response));
}

std::unique_ptr<storage::AsyncReaderConnection> ObjectDescriptorImpl::Read(
    ReadParams p) {
  // Keep `*this` alive past `LaunchSubsequentStream()` / `Flush()` through
  // `MakeReader()` even if an inline factory or write callback drops the last
  // external reference. Declared before `lk` so it destroys after `mu_`
  // unlocks.
  std::shared_ptr<ObjectDescriptorImpl> const self = shared_from_this();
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
  // cancellation notification. Preserve the existing error for no live streams.
  bool const no_live_streams = NonClosingStreamCountLocked(lk) == 0;
  if (no_live_streams || cancelled_) {
    lk.unlock();
    Status status =
        no_live_streams
            ? Status(StatusCode::kFailedPrecondition,
                     "Cannot read object, all streams failed")
            : internal::CancelledError(
                  "the ObjectDescriptor was cancelled before the read started",
                  GCP_ERROR_INFO());
    range->OnFinish(std::move(status));
    return MakeReader(std::move(range), CacheStatusToString(cache_status),
                      std::nullopt);
  }

  std::int64_t const unread_bytes =
      ComputeInitialUnreadBytes(p.start, p.length, lk);

  // Two-class selection and bounded 1-RTT scale-out:
  // 1. Prefer an idle established stream (zero open RTT), then an unclaimed
  //    opening placeholder or unsaturated established stream, then an
  //    unsaturated opening placeholder (no scale-out while any eligible stream
  //    has free capacity).
  // 2. If no eligible unsaturated stream is available and at least one
  //    non-closing, non-resuming, non-finishing stream is saturated
  //    (ranges >= N or unread_bytes >= W), try to open a secondary stream
  //    piggybacking this range in `initial_request` (1 RTT).
  // 3. Otherwise fall back to the least-loaded non-closing stream.
  auto unsaturated = SelectUnsaturatedStreamForRead(lk);
  if (unsaturated == stream_manager_->End() && CanScaleOutLocked(lk) &&
      HasSaturatedStreamLocked(lk)) {
    BidiStreamBudgetLease lease;
    if (budget_) lease = budget_->TryAcquire();
    if (!budget_ || lease.active()) {
      std::int64_t const id = ++read_id_generator_;
      google::storage::v2::ReadRange proto_range;
      proto_range.set_read_id(id);
      proto_range.set_read_offset(p.start);
      proto_range.set_read_length(p.length);
      LaunchSubsequentStream(std::move(lk), std::move(lease),
                             std::move(proto_range), range, unread_bytes);
      return MakeReader(std::move(range), CacheStatusToString(cache_status),
                        id);
    }
  }

  auto it = unsaturated != stream_manager_->End()
                ? unsaturated
                : SelectFallbackStreamForRead(lk);
  std::shared_ptr<ReadStream> read_stream = it->stream;
  if (read_stream->lifecycle == StreamLifecycle::kIdle) {
    read_stream->lifecycle = StreamLifecycle::kActive;
  }
  std::int64_t const id = ++read_id_generator_;
  stream_manager_->AddRange(it, id, range, unread_bytes);
  google::storage::v2::ReadRange& read_range =
      *read_stream->next_request.add_read_ranges();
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
  if (!read_stream || IsOpening(*read_stream) || !read_stream->stream ||
      read_stream->resuming || read_stream->finish_pending ||
      read_stream->write_pending || read_stream->first_response_pending ||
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
    if (request.read_ranges_size() >= kMaxRangesPerRequest) {
      // Keep excess ranges queued without locking `ReadRange::mu_` on every
      // batch; `OnWrite()` re-drives `Flush()` and checks liveness when ready.
      *read_stream->next_request.add_read_ranges() = std::move(range);
      continue;
    }
    std::int64_t const id = range.read_id();
    auto range_it = it->active_ranges.find(id);
    if (range_it == it->active_ranges.end() ||
        range_it->second.range->IsDone()) {
      if (range_it != it->active_ranges.end()) {
        StreamManager::EraseRange(it, id);
      }
      read_stream->cancelled_read_ids.erase(id);
      continue;
    }
    *request.add_read_ranges() = std::move(range);
  }
  if (request.read_ranges().empty()) {
    if (!it->active_ranges.empty()) return;
    if (MaybeCancelDrainingStream(lk, it)) return;
    if (!read_stream->read_pending) return;
    // Every queued range was cancelled before it was sent, and no other range
    // is in flight. No write or `Read()` completion follows, so mark the
    // pending `Read()` idle here.
    std::optional<IdleSweepSchedule> const sweep =
        MaybeMarkStreamIdleLocked(it, lk);
    std::uint64_t const sequence = ++read_stream->read_active_sequence;
    std::shared_ptr<OpenStream> current_stream = read_stream->stream;
    lk.unlock();
    current_stream->SetReadActive(false, sequence);
    if (sweep.has_value()) ArmIdleSweepTimer(*sweep);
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
  if (it->stream->next_request.read_ranges().empty()) {
    if (it->active_ranges.empty()) {
      if (MaybeCancelDrainingStream(lk, it)) return;
      if (!it->stream->read_pending) return;
      std::optional<IdleSweepSchedule> const sweep =
          MaybeMarkStreamIdleLocked(it, lk);
      std::uint64_t const sequence = ++it->stream->read_active_sequence;
      std::shared_ptr<OpenStream> current_stream = it->stream->stream;
      lk.unlock();
      current_stream->SetReadActive(false, sequence);
      if (sweep.has_value()) ArmIdleSweepTimer(*sweep);
    }
    return;
  }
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
  bool const flush_queued =
      std::exchange(read_stream->first_response_pending, false);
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
  if (flush_queued) {
    Flush(std::move(lk), read_stream);
    lk = std::unique_lock<std::mutex>(mu_);
    it_final = stream_manager_->Find(read_stream);
    if (it_final == stream_manager_->End() || !it_final->stream ||
        it_final->stream->stream != stream ||
        it_final->stream->finish_pending) {
      return;
    }
    if (it_final->stream->self_cancelled) {
      return DoFinish(std::move(lk), read_stream, stream);
    }
  }
  std::optional<IdleSweepSchedule> const sweep =
      MaybeMarkStreamIdleLocked(it_final, lk);
  DoRead(std::move(lk), read_stream);
  if (sweep.has_value()) ArmIdleSweepTimer(*sweep);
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
    // Refine the initial unread-byte estimate now that metadata (and finalized
    // size) is available, before chunks in this response deduct from it.
    auto range_stream_it = stream_manager_->FindByRangeId(entry.read_id);
    if (range_stream_it != stream_manager_->End()) {
      stream_manager_->UpdateRangeUnreadBytes(
          range_stream_it, entry.read_id,
          ComputeInitialUnreadBytes(entry.offset, entry.length, lk));
    }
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
  range = range_it->second.range;
  if (range->IsDone()) return true;
  bool const range_end = range_data.range_end();
  bool const was_unclaimed = unclaimed_ranges_.count(id) != 0;
  evict = ApplyPacingAndCheckEviction(id, chunk_size, range_end, it_curr);
  charged_pacing = was_unclaimed && !evict;
  if (!evict) {
    ++read_stream->active_deliveries;
    stream_manager_->RecordBytesReceived(it_curr, id,
                                         static_cast<std::int64_t>(chunk_size));
  }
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
  // sole-range stream cancels immediately). On a final chunk (`range_end`),
  // remove the completed range before notifying so a reentrant `Read()` sees
  // the freed slot and unread bytes instead of scaling out on stale saturation.
  bool const unlocked_by_cancel = CleanupDeliveredRangeLocked(
      lk, read_stream, stream, range, id, result.checksum_error, range_end);
  if (!unlocked_by_cancel) lk.unlock();
  if (notify_resume) delivery_cv_.notify_all();
  result.Notify();
  return true;
}

bool ObjectDescriptorImpl::CleanupDeliveredRangeLocked(
    std::unique_lock<std::mutex>& lk,
    std::shared_ptr<ReadStream> const& read_stream,
    std::shared_ptr<OpenStream> const& stream,
    std::shared_ptr<ReadRange> const& range, std::int64_t id,
    bool checksum_error, bool range_end) {
  if (!range_end && !checksum_error) return false;
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream ||
      it->stream->stream != stream || IsQueuedRange(*it->stream, id)) {
    return false;
  }
  auto range_it = it->active_ranges.find(id);
  if (range_it == it->active_ranges.end()) return false;
  if (range_end) {
    if (range_it->second.range == range) StreamManager::EraseRange(it, id);
    return false;
  }
  if (cancelled_ || it->stream->finish_pending || it->stream->resuming) {
    return false;
  }
  StreamManager::EraseRange(it, id);
  it->stream->cancelled_read_ids.insert(id);
  return MaybeCancelDrainingStream(lk, it);
}

void ObjectDescriptorImpl::RecordAndCleanupDoneRanges(
    StreamIterator it, std::vector<std::int64_t> const& touched_ids,
    std::vector<std::int64_t> const& ended_ids) {
  for (std::int64_t const id : touched_ids) {
    auto const range_it = it->active_ranges.find(id);
    if (range_it == it->active_ranges.end() ||
        !range_it->second.range->IsDone() || IsQueuedRange(*it->stream, id)) {
      continue;
    }
    if (range_it->second.range->HasError() &&
        !std::binary_search(ended_ids.begin(), ended_ids.end(), id)) {
      it->stream->cancelled_read_ids.insert(id);
    }
    StreamManager::EraseRange(it, id);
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
  if (range_it == it->active_ranges.end() ||
      !range_it->second.range->IsCancelled()) {
    // Do not treat ranges completed with OK or a non-cancelled error (e.g. a
    // `Read()` continuation dropping a `range_end=true` reader before
    // `OnRead()` re-locks `mu_`) as cancelled wire transfers.
    return;
  }
  ReadStream& rs = *it->stream;
  if (RemoveQueuedRange(rs, id)) {
    // Queued ranges have not been written on the wire yet: remove them from
    // `next_request` and clear their tracked load immediately without marking
    // `cancelled_read_ids`.
    StreamManager::EraseRange(it, id);
    if (!it->active_ranges.empty() || rs.write_pending || !rs.read_pending) {
      return;
    }
    if (MaybeCancelDrainingStream(lk, it)) return;
    std::optional<IdleSweepSchedule> const sweep =
        MaybeMarkStreamIdleLocked(it, lk);
    if (rs.stream) {
      std::uint64_t const sequence = ++rs.read_active_sequence;
      std::shared_ptr<OpenStream> current_stream = rs.stream;
      lk.unlock();
      current_stream->SetReadActive(false, sequence);
    } else {
      lk.unlock();
    }
    if (sweep.has_value()) ArmIdleSweepTimer(*sweep);
    return;
  }
  StreamManager::EraseRange(it, id);
  rs.cancelled_read_ids.insert(id);
  if (rs.resuming || !rs.read_pending) {
    // Either the stream is already reconnecting (or self-cancelling), or
    // `OnRead()` is actively delivering a batch and will invoke
    // `MaybeCancelDrainingStream()` once the batch callbacks finish.
    return;
  }
  MaybeCancelDrainingStream(lk, it);
}

bool ObjectDescriptorImpl::MaybeCancelDrainingStream(
    std::unique_lock<std::mutex>& lk, StreamIterator it) {
  if (cancelled_ || it == stream_manager_->End() || !it->stream) return false;
  ReadStream& rs = *it->stream;
  if (rs.lifecycle == StreamLifecycle::kClosing || rs.resuming ||
      rs.self_cancelled || rs.finish_pending || rs.write_pending ||
      !rs.stream) {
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
    StreamManager::EraseRange(it, id);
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
  // Discard finish requests if the stream was already replaced, removed, or
  // already finishing.
  auto it = stream_manager_->Find(read_stream);
  if (it == stream_manager_->End() || !it->stream ||
      it->stream->stream != stream || it->stream->finish_pending) {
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
    bool const closing_or_idle_secondary =
        it->stream->lifecycle == StreamLifecycle::kClosing ||
        (status.ok() && it->stream->lifecycle == StreamLifecycle::kIdle &&
         it->active_ranges.empty() &&
         HasOtherEstablishedLiveStream(*stream_manager_, read_stream));
    if (closing_or_idle_secondary) {
      // Intentionally closed or server-closed idle secondary stream: erase now
      // that the RPC finished and release the budget lease immediately before
      // notifying any ranges, without eagerly resuming.
      std::unordered_map<std::int64_t, StreamManager::ActiveRange> ranges =
          stream_manager_->RemoveStreamAndExtractRanges(it);
      read_stream->budget_lease.Release();
      lk.unlock();
      for (auto const& [id, entry] : ranges) {
        entry.range->OnFinish(status);
      }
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
        read_stream->budget_lease.Release();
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
  std::unordered_map<std::int64_t, StreamManager::ActiveRange> ranges =
      stream_manager_->RemoveStreamAndExtractRanges(it);
  // Release the connection budget slot immediately under `mu_` so inline
  // `range->OnFinish()` callbacks see the freed slot.
  read_stream->budget_lease.Release();
  // Release mu_ before notifying ranges to avoid deadlocks on re-entry.
  lk.unlock();
  for (auto const& [id, entry] : ranges) {
    entry.range->OnFinish(status);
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
  *request.mutable_read_object_spec() = BuildReadObjectSpecLocked(lk);
  // Remove done or satisfied ranges in the same pass that builds `request` so
  // a concurrent `Cancel()` cannot leave a skipped ID in `active_ranges`.
  for (auto range_it = it->active_ranges.begin();
       range_it != it->active_ranges.end();) {
    std::optional<google::storage::v2::ReadRange> range =
        range_it->second.range->RangeForResume(range_it->first);
    if (!range) {
      done_ranges.push_back(std::move(range_it->second.range));
      std::int64_t const id = range_it->first;
      ++range_it;
      StreamManager::EraseRange(it, id);
      continue;
    }
    if (request.read_ranges_size() < kMaxRangesPerRequest) {
      *request.add_read_ranges() = *std::move(range);
    } else {
      // Keep excess ranges queued in `next_request` so the resume open stays
      // within the service 100-range limit; `OnResume()` flushes them in
      // <=100-range batches.
      *it->stream->next_request.add_read_ranges() = *std::move(range);
    }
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
  new_read_stream->budget_lease = std::move(it->stream->budget_lease);
  new_read_stream->lifecycle = StreamLifecycle::kActive;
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

  // Defer flushing queued ranges until `OnRead()` delivers `first_response`, so
  // an inline `Write()` failure cannot set `finish_pending` and discard
  // already-received resumed range data.
  new_read_stream->first_response_pending = true;
  lk.unlock();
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
          range_it->second.range->IsDone()) {
        StreamManager::EraseRange(it_curr, n.id);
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
  // Count established non-closing streams only; opening placeholders remain in
  // `stream_manager_` so `Empty()` / `IsOpen()` stay true until an open fails.
  return stream_manager_->CountIf([](StreamManager::Stream const& s) {
    return s.stream && !IsOpening(*s.stream) &&
           s.stream->lifecycle != StreamLifecycle::kClosing;
  });
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

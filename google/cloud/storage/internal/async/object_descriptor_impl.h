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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OBJECT_DESCRIPTOR_IMPL_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OBJECT_DESCRIPTOR_IMPL_H

#include "google/cloud/storage/async/object_descriptor_connection.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/internal/async/dynamic_delay.h"
#include "google/cloud/storage/internal/async/multi_stream_manager.h"
#include "google/cloud/storage/internal/async/object_descriptor_reader.h"
#include "google/cloud/storage/internal/async/open_stream.h"
#include "google/cloud/storage/internal/async/read_range.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/completion_queue.h"
#include "google/cloud/future.h"
#include "google/cloud/internal/clock.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/version.h"
#include "google/storage/v2/storage.pb.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

struct ReadStream : public storage_internal::StreamBase {
  ReadStream(std::shared_ptr<OpenStream> stream,
             std::unique_ptr<storage::ResumePolicy> resume_policy)
      : stream(std::move(stream)), resume_policy(std::move(resume_policy)) {}

  void Cancel() override {
    if (stream) stream->Cancel();
  }

  std::shared_ptr<OpenStream> stream;
  std::unique_ptr<storage::ResumePolicy> resume_policy;
  google::storage::v2::BidiReadObjectRequest next_request;
  bool write_pending = false;
  bool read_pending = false;
  bool finish_pending = false;
  bool resuming = false;
  // True when `ObjectDescriptorImpl` cancelled `stream` itself to stop
  // draining cancelled or evicted ranges once no healthy active ranges remain.
  // Guarded by the descriptor's `mu_`.
  bool self_cancelled = false;
  // Orders the `OpenStream::SetReadActive()` calls, which are made without
  // holding the descriptor's `mu_`. Guarded by the descriptor's `mu_`.
  std::uint64_t read_active_sequence = 0;
  // True for a placeholder registered by `MakeSubsequentStream()` while its
  // open RPC is in flight. While `opening` is true: `stream == nullptr`,
  // `resuming == false`, `write_pending == false`, no range is on the wire,
  // and every non-done range in `active_ranges` has its original unsent entry
  // queued in `next_request` (flushed by `OnSubsequentStream()`, where
  // `Flush()` drops any ranges cancelled while opening). Guarded by `mu_`.
  bool opening = false;
  // Consecutive resume attempts for *this* stream, used only for diagnostics.
  // Guarded by the descriptor's `mu_`.
  //
  // A successful re-open builds a new `ReadStream` and calls
  // `ResumePolicy::OnStartSuccess()` on it, so the count starts over there.
  // That is the intent: the number reports how many times in a row the current
  // failure has been retried, not how many times the download has ever hiccuped
  // since it started.
  int resume_count = 0;
  // `read_id`s that finished locally with an error (e.g. cancelled, evicted,
  // or failed checksum validation) and were swept from `active_ranges` while
  // the server may still have them in flight. Cleared on `range_end`, when
  // dropped unsent in `Flush()`, or when `OnResume()` creates a new
  // `ReadStream`. Guarded by the descriptor's `mu_`.
  std::unordered_set<std::int64_t> cancelled_read_ids;

  struct RangeTiming {
    std::uint64_t epoch_at_add = 0;
    std::optional<std::chrono::steady_clock::time_point> sent_at;
  };

  // Adaptive active-only mid-stream stall recovery state. Guarded by the
  // descriptor's `mu_`.
  int stall_backoff_level = 0;
  std::uint64_t slow_epoch = 0;
  std::size_t clean_bytes = 0;
  std::optional<std::chrono::steady_clock::time_point> read_armed_at;
  std::unordered_map<std::int64_t, RangeTiming> range_timings;
  DynamicDelay::Snapshot stall_timer_snapshot;
};

struct StallRecoveryConfig {
  /// Minimum active-read stall timeout floor. `<= 0ms` (or null `bucket_delay`)
  /// disables adaptive active stall recovery.
  std::chrono::milliseconds min_stall_timeout{0};
  /// Shared per-bucket MIMD adaptive delay. Must be non-null to enable
  /// adaptive active stall recovery.
  std::shared_ptr<DynamicDelay> bucket_delay;
  /// Monotonic clock for first-byte latency sampling. Defaults to
  /// `google::cloud::internal::SteadyClock` when null.
  std::shared_ptr<google::cloud::internal::SteadyClock> clock;
};

struct OpenStreamFactories {
  OpenStreamFactory make_stream;
  OpenStreamFactory make_clean_resume_stream;
  OpenStreamFactory make_subsequent_stream;
};

class ObjectDescriptorImpl
    : public storage::ObjectDescriptorConnection,
      public std::enable_shared_from_this<ObjectDescriptorImpl> {
 public:
  /// @p cq schedules cancellation notifications for active ranges; see
  /// `Cancel()`.
  ObjectDescriptorImpl(CompletionQueue cq,
                       std::unique_ptr<storage::ResumePolicy> resume_policy,
                       OpenStreamFactory make_stream,
                       google::storage::v2::BidiReadObjectSpec read_object_spec,
                       std::shared_ptr<OpenStream> stream, Options options = {},
                       std::function<bool()> transport_ok = {});

  ObjectDescriptorImpl(CompletionQueue cq,
                       std::unique_ptr<storage::ResumePolicy> resume_policy,
                       OpenStreamFactory make_stream,
                       google::storage::v2::BidiReadObjectSpec read_object_spec,
                       std::shared_ptr<OpenStream> stream, Options options,
                       std::function<bool()> transport_ok,
                       StallRecoveryConfig stall_recovery);

  /**
   * As above, but idle re-opens (carrying no live ranges) that follow a clean
   * close or self-cancellation of a draining stream, as well as subsequent
   * multi-stream opens, may use separate factories.
   *
   * `ResumePolicy::OnFinish()` returns `kContinue` for an OK status, so a
   * stream that ends cleanly is re-opened too. That re-open routinely races
   * with descriptor teardown and fails with an internal "stream closed
   * successfully" error, which the retry policy counts as transient. Similarly,
   * replacing an idle stream self-cancelled to stop draining abandoned ranges
   * is not a transport failure. Handing those idle re-opens a factory that does
   * not report its retries keeps a download that succeeded or cleanly cancelled
   * from emitting warnings.
   *
   * Every other re-open -- a resume after a stream failure, a resume after a
   * per-range error, a re-open carrying live ranges, and the streams
   * `MakeSubsequentStream()` opens -- reports its retries so a genuine stall
   * while reconnecting is still visible. `MakeSubsequentStream()` uses
   * `factories.make_subsequent_stream` (typically bounded to a small retry cap
   * so a range parked on an opening placeholder fails over promptly to an
   * existing stream on transient open errors).
   *
   * Either `factories.make_clean_resume_stream` or
   * `factories.make_subsequent_stream` may be empty, in which case
   * `factories.make_stream` is used as fallback.
   */
  ObjectDescriptorImpl(CompletionQueue cq,
                       std::unique_ptr<storage::ResumePolicy> resume_policy,
                       OpenStreamFactories factories,
                       google::storage::v2::BidiReadObjectSpec read_object_spec,
                       std::shared_ptr<OpenStream> stream, Options options,
                       std::function<bool()> transport_ok);

  ObjectDescriptorImpl(CompletionQueue cq,
                       std::unique_ptr<storage::ResumePolicy> resume_policy,
                       OpenStreamFactories factories,
                       google::storage::v2::BidiReadObjectSpec read_object_spec,
                       std::shared_ptr<OpenStream> stream, Options options,
                       std::function<bool()> transport_ok,
                       StallRecoveryConfig stall_recovery);

  ~ObjectDescriptorImpl() override;

  // Start the read loop.
  void Start(google::storage::v2::BidiReadObjectResponse first_response);

  // Cancel the underlying RPC and stop the resume loop.
  //
  // Any unfinished ranges active when `Cancel()` runs complete with
  // `StatusCode::kCancelled`. Notifications are scheduled on the completion
  // queue rather than invoked inline because callers may destroy the descriptor
  // while holding locks needed by their continuations. Only when the completion
  // queue is already shut down are ranges notified before this function
  // returns.
  void Cancel();

  Options options() const override { return options_; }

  // Return the object metadata. This is only available after the first `Read()`
  // returns.
  std::optional<google::storage::v2::Object> metadata() const override;

  // Start a new ranged read.
  std::unique_ptr<storage::AsyncReaderConnection> Read(ReadParams p) override;

  void MakeSubsequentStream() override;

  std::size_t StreamSize() const;

  bool IsOpen() const override;

 private:
  friend struct ObjectDescriptorImplTestPeer;
  using StreamManager = MultiStreamManager<ReadStream, ReadRange>;
  using StreamIterator =
      MultiStreamManager<ReadStream, ReadRange>::StreamIterator;

  std::weak_ptr<ObjectDescriptorImpl> WeakFromThis() {
    return shared_from_this();
  }

  // Receives the result of an open tracked by `TrackPendingOpen()`, if the
  // descriptor still exists when the open completes. It may run after, or
  // concurrently with, `Cancel()`: it must check `cancelled_` under `mu_` and
  // close any stream it does not adopt.
  using OnOpen =
      std::function<void(ObjectDescriptorImpl&, StatusOr<OpenStreamResult>)>;
  // Keep @p pending reachable from `Cancel()` until it completes, then pass its
  // result to @p on_open. If the descriptor no longer exists by then, any
  // stream the open produced is closed instead. Must be invoked without holding
  // `mu_`.
  void TrackPendingOpen(future<StatusOr<OpenStreamResult>> pending,
                        OnOpen on_open);
  void OnSubsequentStream(std::shared_ptr<ReadStream> const& placeholder,
                          StatusOr<OpenStreamResult> result);
  void OnSubsequentStreamFailure(std::unique_lock<std::mutex> lk,
                                 StreamIterator it, Status const& status);
  // Selects a stream for a new range (`Read()`). Requires `stream_manager_`
  // non-empty.
  StreamIterator SelectStreamForRead(std::unique_lock<std::mutex> const&);
  // Selects a stream for ranges failing over from a failed opening placeholder,
  // preferring established streams over other opening placeholders. Requires
  // `stream_manager_` non-empty.
  StreamIterator SelectStreamForFailover(std::unique_lock<std::mutex> const&);

  void FlushAndActivateRead(std::unique_lock<std::mutex> lk,
                            std::shared_ptr<ReadStream> const& read_stream,
                            bool was_empty);
  void Flush(std::unique_lock<std::mutex> lk,
             std::shared_ptr<ReadStream> const& read_stream);
  void OnWrite(std::shared_ptr<ReadStream> const& read_stream,
               std::shared_ptr<OpenStream> const& stream, bool ok);
  void DoRead(std::unique_lock<std::mutex> lk,
              std::shared_ptr<ReadStream> const& read_stream);
  void OnRead(
      std::shared_ptr<ReadStream> const& read_stream,
      std::shared_ptr<OpenStream> const& stream,
      std::optional<google::storage::v2::BidiReadObjectResponse> response);
  void DoFinish(std::unique_lock<std::mutex> lk,
                std::shared_ptr<ReadStream> const& read_stream,
                std::shared_ptr<OpenStream> const& stream);
  void OnFinish(std::shared_ptr<ReadStream> const& read_stream,
                std::shared_ptr<OpenStream> const& stream,
                Status const& status);
  // Why a finished stream is being re-opened, as decided by
  // `ClassifyFinish()`.
  enum class ResumeKind {
    // The stream is not re-opened. The ranges are notified of the failure.
    kNo,
    // The server reported a per-range `BidiReadObjectError`. The affected
    // ranges have been completed with their own status; the stream is
    // re-opened to carry the remaining ones. The stream itself did not fail,
    // so this is not a retry.
    kRangeError,
    // The resume policy accepted the stream-level status. This is a retry when
    // the status is an error; a stream that ends cleanly lands here too,
    // because `ResumePolicy::OnFinish()` answers `kContinue` for an OK status.
    kStreamFailure,
    // `ObjectDescriptorImpl` cancelled the stream itself to stop draining
    // cancelled or evicted ranges with no healthy active ranges left. Re-open
    // cleanly without charging the resume policy or logging a transient retry.
    kSelfCancelled,
    // `OpenStream`'s active read timer fired while ranges were waiting for
    // bytes. Re-open cleanly on the bounded adaptive backoff ladder without
    // charging the resume policy.
    kStallRecovery,
  };

  static constexpr int kMaxStallBackoffLevel = 3;
  static constexpr std::size_t kCleanBytesForBackoffDecay = 64 * 1024 * 1024;

  struct ResponseMetadata {
    bool is_transcoded = false;
    std::optional<std::int64_t> object_size;
  };
  struct StallRecoveryFeedback {
    std::optional<std::chrono::nanoseconds> first_ttfb_sample;
    std::vector<std::chrono::nanoseconds> extra_ttfb_samples;
    std::optional<std::uint64_t> near_miss_generation;
  };
  struct DeliveredBatch {
    std::vector<std::int64_t> ended_ids;
    std::size_t batch_bytes = 0;
  };

  bool StallRecoveryEnabled() const { return bucket_delay_ != nullptr; }
  // Computes the read timeout to pass to `OpenStream::SetReadActive()`,
  // refreshing `rs.stall_timer_snapshot` from the raw bucket delay. Returns
  // `std::nullopt` when adaptive stall recovery is disabled (preserving
  // `OpenStream`'s default `DownloadStallTimeoutOption` timeout). Must be
  // invoked while holding `mu_`.
  std::optional<std::chrono::milliseconds> EffectiveReadTimeoutLocked(
      ReadStream& rs, std::unique_lock<std::mutex> const&);
  ResponseMetadata ApplyResponseMetadataLocked(
      google::storage::v2::BidiReadObjectResponse& response,
      std::unique_lock<std::mutex> const& lk);
  StallRecoveryFeedback CollectStallRecoveryFeedbackLocked(
      ReadStream& rs,
      google::storage::v2::BidiReadObjectResponse const& response,
      std::unique_lock<std::mutex> const&) const;
  void ApplyStallRecoveryFeedback(StallRecoveryFeedback const& feedback) const;
  DeliveredBatch DeliverResponseRanges(
      std::shared_ptr<ReadStream> const& read_stream,
      std::shared_ptr<OpenStream> const& stream,
      google::storage::v2::BidiReadObjectResponse& response,
      std::unordered_map<std::int64_t, std::shared_ptr<ReadRange>> const&
          active_ranges,
      ResponseMetadata const& meta, bool track_clean_bytes);
  void RecordCleanBackoffProgressLocked(
      ReadStream& rs, bool clean_range_done, std::size_t batch_bytes,
      std::unique_lock<std::mutex> const&) const;
  bool HasOtherLiveStreamLocked(std::shared_ptr<ReadStream> const& read_stream,
                                std::unique_lock<std::mutex> const&) const;
  // Handles an active-only read stall timeout if eligible. Returns `true` when
  // the finish was fully handled (either removing an idle excess stream or
  // unlocking `lk` and initiating `Resume()`), or `false` with `lk` still
  // locked otherwise.
  bool TryHandleStallTimeout(
      std::unique_lock<std::mutex>& lk, StreamIterator it,
      std::shared_ptr<ReadStream> const& read_stream, Status const& status,
      std::optional<std::chrono::milliseconds> timed_out_delay);

  void Resume(std::shared_ptr<ReadStream> const& read_stream,
              Status const& status, google::rpc::Status const& proto_status,
              ResumeKind kind);
  void OnResume(std::shared_ptr<ReadStream> const& old_read_stream,
                std::shared_ptr<OpenStream> const& old_stream,
                StatusOr<OpenStreamResult> result);
  ResumeKind ClassifyFinish(std::shared_ptr<ReadStream> const& read_stream,
                            Status const& status,
                            google::rpc::Status const& proto_status);
  static bool RecordAndCleanupDoneRanges(
      StreamIterator it, std::vector<std::int64_t> const& ended_ids);
  void OnRangeCancelled(std::int64_t id);
  // Cancels `it->stream->stream` (releasing `lk`) if no active or queued ranges
  // remain and at least one sent/evicted range is still draining on the wire.
  // Returns `true` (with `lk` unlocked) if it initiated cancellation, or
  // `false` (with `lk` still locked) otherwise.
  bool MaybeCancelDrainingStream(std::unique_lock<std::mutex>& lk,
                                 StreamIterator it);
  bool ApplyPacingAndCheckEviction(std::int64_t id, std::size_t chunk_size,
                                   bool range_end, StreamIterator it);
  std::unique_ptr<storage::AsyncReaderConnection> MakeReader(
      std::shared_ptr<ReadRange> range, std::string_view cache_status,
      std::optional<std::int64_t> cancel_read_id);

  // Must be invoked while holding `mu_`.
  void EnablePendingFullObjectValidation(
      std::unique_lock<std::mutex> const& lk, bool is_transcoded,
      std::optional<std::int64_t> object_size);
  // Acquires `mu_`, so it must be invoked without holding it. Returns `false`
  // if `stream` is no longer active (removed, replaced, finishing, or resuming)
  // so `OnRead()` stops delivering remaining chunks from the old batch. Sets
  // `*delivered_clean` to `true` when the chunk was delivered without eviction
  // or checksum/validation failure.
  bool DeliverRangeData(std::shared_ptr<ReadStream> const& read_stream,
                        std::shared_ptr<OpenStream> const& stream,
                        std::int64_t id,
                        std::shared_ptr<ReadRange> const& range,
                        google::storage::v2::ObjectRangeData range_data,
                        bool is_transcoded,
                        std::optional<std::int64_t> object_size,
                        bool* delivered_clean);

  std::shared_ptr<storage::internal::HashFunction> CreateHashFunction(
      bool is_full_read) const;
  // Must be invoked while holding `mu_`.
  std::unique_ptr<storage::internal::HashValidator> CreateHashValidator(
      bool is_full_read, std::unique_lock<std::mutex> const&) const;

  // Schedules cancellation notifications for active ranges in `Cancel()`.
  CompletionQueue cq_;
  std::unique_ptr<storage::ResumePolicy> resume_policy_prototype_;
  OpenStreamFactory make_stream_;
  // Used only for idle re-opens (no live ranges) of a stream that ended cleanly
  // or was self-cancelled to stop draining abandoned ranges. See the
  // constructor. May be empty, in which case `make_stream_` is used for those
  // re-opens too.
  OpenStreamFactory make_clean_resume_stream_;
  // Used only by `MakeSubsequentStream()`. May be empty, in which case
  // `make_stream_` is used.
  OpenStreamFactory make_subsequent_stream_;

  mutable std::mutex mu_;
  google::storage::v2::BidiReadObjectSpec read_object_spec_;
  std::optional<google::storage::v2::Object> metadata_;
  std::int64_t read_id_generator_ = 0;

  // Information about a pre-warmed range that has not been claimed yet.
  struct PrewarmedRange {
    std::shared_ptr<ReadRange> range;
    std::int64_t read_id;
  };
  // Cache of pre-warmed ranges, keyed by (offset, length).
  using PrewarmedRangesMap =
      std::map<std::pair<std::int64_t, std::int64_t>, PrewarmedRange>;
  PrewarmedRangesMap prewarmed_ranges_;

  struct PendingMetadataRange {
    std::int64_t offset;
    std::int64_t length;
    std::weak_ptr<ReadRange> range;
  };
  // Pre-warmed ranges created before object metadata arrives. Cleared once
  // `metadata_` is populated so full-object validation can be enabled even if
  // a range was claimed before the first metadata response.
  std::vector<PendingMetadataRange> pending_metadata_ranges_;

  struct UnclaimedRangeState {
    std::size_t bytes_buffered;
    PrewarmedRangesMap::iterator cache_it;
  };

  // Map of read_id to unclaimed range state (bytes buffered and original key).
  std::unordered_map<std::int64_t, UnclaimedRangeState> unclaimed_ranges_;
  // Set capturing tombstones for evicted pre-warmed ranges.
  std::set<std::pair<std::int64_t, std::int64_t>> evicted_ranges_;
  // Total bytes currently buffered across all unclaimed pre-warmed ranges.
  std::size_t total_prewarmed_bytes_buffered_ = 0;
  // Maximum bytes allowed to be buffered across all unclaimed pre-warmed ranges
  // before we start evicting them.
  std::size_t max_prewarmed_buffer_size_ =
      5 * 1024 * 1024;  // Default 5 MiB pacing limit

  Options options_;
  std::unique_ptr<StreamManager> stream_manager_;
  // Opens started by `MakeSubsequentStream()` or `Resume()` that have not
  // completed yet. `Cancel()` cancels them.
  std::int64_t pending_open_id_generator_ = 0;
  std::unordered_map<std::int64_t, future<void>> pending_opens_;
  bool cancelled_ = false;
  bool has_initial_read_ranges_ = false;
  std::function<bool()> transport_ok_;
  std::chrono::milliseconds const download_stall_timeout_;
  std::chrono::milliseconds const min_stall_timeout_;
  std::shared_ptr<DynamicDelay> const bucket_delay_;
  std::shared_ptr<google::cloud::internal::SteadyClock> const clock_;
  std::size_t clean_bytes_for_backoff_decay_ = kCleanBytesForBackoffDecay;
};

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_ASYNC_OBJECT_DESCRIPTOR_IMPL_H

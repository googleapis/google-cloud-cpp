// Copyright 2022 Google LLC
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

#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/storage/internal/async/connection_impl.h"
#include "google/cloud/storage/async/idempotency_policy.h"
#include "google/cloud/storage/async/options.h"
#include "google/cloud/storage/async/read_all.h"
#include "google/cloud/storage/async/reader.h"
#include "google/cloud/storage/async/resume_policy.h"
#include "google/cloud/storage/async/retry_policy.h"
#include "google/cloud/storage/internal/async/bidi_stream_budget.h"
#include "google/cloud/storage/internal/async/checksum_helpers.h"
#include "google/cloud/storage/internal/async/connection_metrics.h"
#include "google/cloud/storage/internal/async/default_options.h"
#include "google/cloud/storage/internal/async/handle_redirect_error.h"
#include "google/cloud/storage/internal/async/hedged_open_stream.h"
#include "google/cloud/storage/internal/async/insert_object.h"
#include "google/cloud/storage/internal/async/object_descriptor_impl.h"
#include "google/cloud/storage/internal/async/open_object.h"
#include "google/cloud/storage/internal/async/open_stream.h"
#include "google/cloud/storage/internal/async/options.h"
#include "google/cloud/storage/internal/async/read_payload_impl.h"
#include "google/cloud/storage/internal/async/read_range.h"
#include "google/cloud/storage/internal/async/reader_connection_impl.h"
#include "google/cloud/storage/internal/async/reader_connection_resume.h"
#include "google/cloud/storage/internal/async/rewriter_connection_impl.h"
#include "google/cloud/storage/internal/async/write_object.h"
#include "google/cloud/storage/internal/async/write_payload_impl.h"
#include "google/cloud/storage/internal/async/writer_connection_buffered.h"
#include "google/cloud/storage/internal/async/writer_connection_finalized.h"
#include "google/cloud/storage/internal/async/writer_connection_impl.h"
#include "google/cloud/storage/internal/async/writer_connection_resumed.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/crc32c.h"
#include "google/cloud/storage/internal/grpc/channel_refresh.h"
#include "google/cloud/storage/internal/grpc/configure_client_context.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/grpc/enable_metrics.h"
#include "google/cloud/storage/internal/grpc/metrics_stub.h"
#include "google/cloud/storage/internal/grpc/object_metadata_parser.h"
#include "google/cloud/storage/internal/grpc/object_request_parser.h"
#include "google/cloud/storage/internal/grpc/scale_stall_timeout.h"
#include "google/cloud/storage/internal/hash_function.h"
#include "google/cloud/storage/internal/hash_function_impl.h"
#include "google/cloud/storage/internal/hash_validator.h"
#include "google/cloud/storage/internal/hash_validator_impl.h"
#include "google/cloud/storage/internal/hedge_limiter.h"
#include "google/cloud/storage/internal/hedged_read_metrics.h"
#include "google/cloud/storage/internal/retry_logging.h"
#include "google/cloud/storage/internal/storage_stub.h"
#include "google/cloud/storage/internal/storage_stub_factory.h"
#include "google/cloud/storage/internal/tracked_features.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/internal/async_read_write_stream_timeout.h"
#include "google/cloud/internal/async_retry_loop.h"
#include "google/cloud/internal/async_streaming_read_rpc_timeout.h"
#include "google/cloud/internal/async_streaming_write_rpc_timeout.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/status_payload_keys.h"
#include <grpcpp/grpcpp.h>
#include <opentelemetry/metrics/provider.h>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <set>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

inline std::unique_ptr<storage::AsyncRetryPolicy> retry_policy(
    Options const& options) {
  return options.get<storage::AsyncRetryPolicyOption>()->clone();
}

inline std::unique_ptr<BackoffPolicy> backoff_policy(Options const& options) {
  return options.get<storage::BackoffPolicyOption>()->clone();
}

inline std::unique_ptr<storage::AsyncIdempotencyPolicy> idempotency_policy(
    Options const& options) {
  return options.get<storage::AsyncIdempotencyPolicyOption>()();
}

std::unique_ptr<storage::internal::HashFunction> CreateHashFunction(
    Options const& options,
    storage_internal::ChecksumSettings const& settings) {
  auto crc32c = std::unique_ptr<storage::internal::HashFunction>();
  auto const enable_crc32c = settings.enable_crc32c;
  auto const enable_md5 = settings.enable_md5;

  if (options.has<storage::UseCrc32cValueOption>()) {
    crc32c = std::make_unique<storage::internal::PrecomputedHashFunction>(
        storage::internal::HashValues{
            Crc32cFromProto(options.get<storage::UseCrc32cValueOption>()),
            /*.md5=*/{}});
  } else if (enable_crc32c) {
    crc32c = std::make_unique<storage::internal::Crc32cHashFunction>();
  }

  auto md5 = std::unique_ptr<storage::internal::HashFunction>();
  if (options.has<storage::UseMD5ValueOption>()) {
    md5 = std::make_unique<storage::internal::PrecomputedHashFunction>(
        storage::internal::HashValues{
            /*.crc32=*/{},
            MD5FromProto(options.get<storage::UseMD5ValueOption>())});
  } else if (enable_md5) {
    md5 = storage::internal::MD5HashFunction::Create();
  }

  if (crc32c && md5) {
    return std::make_unique<storage::internal::CompositeFunction>(
        std::move(crc32c), std::move(md5));
  }
  if (crc32c) return crc32c;
  if (md5) return md5;
  return storage::internal::CreateNullHashFunction();
}

std::unique_ptr<storage::internal::HashValidator> CreateHashValidator(
    google::storage::v2::ReadObjectRequest const& request,
    Options const& options) {
  auto const is_ranged_read =
      request.read_limit() != 0 || request.read_offset() != 0;
  if (is_ranged_read) return storage::internal::CreateNullHashValidator();

  auto const settings = GetDownloadChecksumSettings(options);
  auto const enable_crc32c = settings.enable_crc32c;
  auto const enable_md5 = settings.enable_md5;

  if (enable_crc32c && enable_md5) {
    return std::make_unique<storage::internal::CompositeValidator>(
        std::make_unique<storage::internal::Crc32cHashValidator>(),
        std::make_unique<storage::internal::MD5HashValidator>());
  }
  if (!enable_crc32c && !enable_md5) {
    return std::make_unique<storage::internal::NullHashValidator>();
  }
  if (enable_crc32c) {
    return std::make_unique<storage::internal::Crc32cHashValidator>();
  }
  return std::make_unique<storage::internal::MD5HashValidator>();
}

/// Whether the retry loop opening a bidi read stream reports its retries.
enum class OpenLogging { kEnabled, kDisabled };

// Cap retries on subsequent multi-stream opens so a range parked on an
// `opening` placeholder fails over to an existing established stream after at
// most three attempts instead of waiting through the default 15-minute retry
// budget. When each attempt fails fast, failover happens within seconds; an
// attempt that hangs is still bounded per attempt by the watchdogs set in
// `OpenObject::CreateStream()` (`DownloadStallTimeoutOption`, 120 seconds by
// default). Two retries (three attempts total) leave room for a
// `BidiReadObjectRedirectedError` redirect plus one transient failure.
int constexpr kMaxSubsequentOpenRetries = 2;

class BoundedAsyncRetryPolicy : public storage::AsyncRetryPolicy {
 public:
  BoundedAsyncRetryPolicy(std::unique_ptr<storage::AsyncRetryPolicy> primary,
                          int max_retries)
      : primary_(std::move(primary)), max_retries_(max_retries) {}

  bool OnFailure(Status const& status) override {
    if (!primary_->OnFailure(status)) return false;
    ++failure_count_;
    return !IsExhausted();
  }

  bool IsExhausted() const override {
    return failure_count_ > max_retries_ || primary_->IsExhausted();
  }

  bool IsPermanentFailure(Status const& status) const override {
    return primary_->IsPermanentFailure(status);
  }

  std::unique_ptr<storage::AsyncRetryPolicy> clone() const override {
    return std::make_unique<BoundedAsyncRetryPolicy>(primary_->clone(),
                                                     max_retries_);
  }

 private:
  std::unique_ptr<storage::AsyncRetryPolicy> primary_;
  int max_retries_;
  int failure_count_ = 0;
};

void SetRetryTrackingToken(
    Options& options, bool otel_metrics_enabled,
    google::cloud::internal::InvocationIdGenerator& generator) {
  if (!otel_metrics_enabled) return;
  SetAttemptIdempotencyToken(options, otel_metrics_enabled,
                             generator.MakeInvocationId());
}

google::cloud::internal::ImmutableOptions WithRetryTrackingToken(
    google::cloud::internal::ImmutableOptions options,
    bool otel_metrics_enabled,
    google::cloud::internal::InvocationIdGenerator& generator) {
  if (!otel_metrics_enabled) return options;
  return WithAttemptIdempotencyToken(std::move(options), otel_metrics_enabled,
                                     generator.MakeInvocationId());
}

future<StatusOr<OpenStreamResult>> RunOpenStreamAttempt(
    std::shared_ptr<StorageStub> const& stub, CompletionQueue const& cq,
    std::shared_ptr<storage::AsyncRetryPolicy> const& retry,
    std::shared_ptr<storage::BackoffPolicy> const& backoff,
    google::cloud::internal::ImmutableOptions const& current,
    bool otel_metrics_enabled,
    std::shared_ptr<google::cloud::internal::InvocationIdGenerator> const&
        id_generator,
    char const* function_name, OpenLogging logging, std::uint32_t features,
    google::storage::v2::BidiReadObjectRequest request,
    std::string resume_token) {
  struct DummyRequest {};

  std::string resource =
      logging == OpenLogging::kEnabled
          ? RetryLogResource(request.read_object_spec().bucket(),
                             request.read_object_spec().object())
          : std::string{};
  // Per-invocation stash so `StatusPayloadGrpcProto()` survives
  // `AsyncRetryLoop`'s `RetryLoopPermanentError()` /
  // `RetryLoopPolicyExhaustedError()` wrappers (which rebuild `Status`
  // without copying payloads). Overwritten on every attempt so an
  // earlier attempt's payload can never leak onto a later attempt.
  // Preserve the last attempt's gRPC status payload locally until
  // `google/cloud/internal/retry_loop_helpers.cc` propagates it.
  struct LastAttemptPayload {
    std::mutex mu;
    StatusCode code = StatusCode::kOk;
    std::optional<std::string> grpc_proto;
  };
  auto last_attempt = std::make_shared<LastAttemptPayload>();

  auto call = [stub, request = std::move(request), features, last_attempt](
                  CompletionQueue& cq,
                  std::shared_ptr<grpc::ClientContext> context,
                  google::cloud::internal::ImmutableOptions options,
                  DummyRequest const&) mutable {
    // Every stream the descriptor opens (the first one, resumes, and
    // the extra streams of the multi-stream optimization) goes through
    // this factory, so this is where the service learns which client
    // features are in play for the read. `features` is precomputed from
    // the `Open()` call's options, with `kReadHedging` set only on the
    // initial hedged `Open()` attempts.
    AddFeaturesHeader(*context, features);
    auto open = std::make_shared<OpenObject>(*stub, cq, std::move(context),
                                             std::move(options), request);
    // Extend the lifetime of the coroutine until it finishes.
    return open->Call().then([open, &request, last_attempt](auto f) mutable {
      open.reset();
      auto response = f.get();
      if (response) {
        std::scoped_lock<std::mutex> lk(last_attempt->mu);
        last_attempt->code = StatusCode::kOk;
        last_attempt->grpc_proto.reset();
        return response;
      }
      {
        std::scoped_lock<std::mutex> lk(last_attempt->mu);
        last_attempt->code = response.status().code();
        last_attempt->grpc_proto = internal::GetPayload(
            response.status(), internal::StatusPayloadGrpcProto());
      }
      ApplyRedirectErrors(*request.mutable_read_object_spec(),
                          ExtractGrpcStatus(response.status()));
      return response;
    });
  };

  // Wrapping the policy, rather than counting attempts here, means the
  // record is emitted by whichever thread the loop consults the policy
  // on, exactly once per granted retry. There is no counter shared
  // between the caller and the CompletionQueue threads to race on, and
  // the final give-up attempt stays silent.
  std::unique_ptr<google::cloud::RetryPolicy> policy = retry->clone();
  if (logging == OpenLogging::kEnabled) {
    policy = std::make_unique<LoggingRetryPolicy>(std::move(policy), "Open",
                                                  std::move(resource));
  }
  std::string token;
  if (otel_metrics_enabled) {
    token = resume_token.empty() ? id_generator->MakeInvocationId()
                                 : std::move(resume_token);
  }
  google::cloud::internal::ImmutableOptions loop_options =
      WithAttemptIdempotencyToken(current, otel_metrics_enabled, token);
  return google::cloud::internal::AsyncRetryLoop(
             std::move(policy), backoff->clone(), Idempotency::kIdempotent, cq,
             std::move(call), std::move(loop_options), DummyRequest{},
             function_name)
      .then([last_attempt, token = std::move(token)](
                future<StatusOr<OpenStreamResult>> f) mutable {
        StatusOr<OpenStreamResult> result = f.get();
        if (result) {
          if (!token.empty()) result->retry_token = std::move(token);
          return result;
        }
        Status status = std::move(result).status();
        if (!internal::GetPayload(status, internal::StatusPayloadGrpcProto())
                 .has_value()) {
          std::scoped_lock<std::mutex> lk(last_attempt->mu);
          if (last_attempt->grpc_proto.has_value() &&
              last_attempt->code == status.code()) {
            internal::SetPayload(status, internal::StatusPayloadGrpcProto(),
                                 *last_attempt->grpc_proto);
          }
        }
        return StatusOr<OpenStreamResult>(std::move(status));
      });
}

/**
 * Creates the factory that opens a bidi read stream.
 *
 * The same factory shape serves two callers, and one narrow case does not want
 * diagnostics.
 *
 * Everything a caller waits on uses an `OpenLogging::kEnabled` factory: the
 * `AsyncConnectionImpl::Open()` call itself, the descriptor's resume after a
 * stream failure or a per-range error, and the extra streams
 * `ObjectDescriptorImpl::MakeSubsequentStream()` opens. A silent retry in any
 * of those is exactly the stall worth reporting.
 *
 * The `OpenLogging::kDisabled` factory is used for idle re-opens (carrying
 * no live ranges) when `ObjectDescriptorImpl` re-opens a stream that ended
 * *cleanly* or was self-cancelled to stop draining abandoned ranges. A clean
 * close re-opens because `ResumePolicy::OnFinish()` returns `kContinue` for an
 * OK status, and that re-open routinely races with descriptor teardown and
 * fails with an internal "stream closed successfully" error, which this policy
 * counts as transient. Reporting it would put a warning on a download that in
 * fact succeeded, and there is no failure behind it (or behind an idle
 * self-cancelled draining stream) to report.
 */
OpenStreamFactory MakeOpenStreamFactory(
    std::shared_ptr<StorageStub> stub, CompletionQueue cq,
    std::shared_ptr<storage::AsyncRetryPolicy> retry,
    std::shared_ptr<storage::BackoffPolicy> backoff,
    google::cloud::internal::ImmutableOptions current,
    bool otel_metrics_enabled,
    std::shared_ptr<google::cloud::internal::InvocationIdGenerator>
        id_generator,
    char const* function_name, OpenLogging logging, std::uint32_t features) {
  return OpenStreamFactory(
      [stub = std::move(stub), cq = std::move(cq), retry = std::move(retry),
       backoff = std::move(backoff), current = std::move(current),
       otel_metrics_enabled, id_generator = std::move(id_generator),
       function_name, logging,
       features](google::storage::v2::BidiReadObjectRequest request) {
        return RunOpenStreamAttempt(stub, cq, retry, backoff, current,
                                    otel_metrics_enabled, id_generator,
                                    function_name, logging, features,
                                    std::move(request), std::string{});
      });
}

ResumeStreamFactory MakeResumeStreamFactory(
    std::shared_ptr<StorageStub> stub, CompletionQueue cq,
    std::shared_ptr<storage::AsyncRetryPolicy> retry,
    std::shared_ptr<storage::BackoffPolicy> backoff,
    google::cloud::internal::ImmutableOptions current,
    bool otel_metrics_enabled,
    std::shared_ptr<google::cloud::internal::InvocationIdGenerator>
        id_generator,
    char const* function_name, std::uint32_t features) {
  return ResumeStreamFactory(
      [stub = std::move(stub), cq = std::move(cq), retry = std::move(retry),
       backoff = std::move(backoff), current = std::move(current),
       otel_metrics_enabled, id_generator = std::move(id_generator),
       function_name, features](google::storage::v2::BidiReadObjectRequest req,
                                std::string resume_token, bool report_retries) {
        return RunOpenStreamAttempt(
            stub, cq, retry, backoff, current, otel_metrics_enabled,
            id_generator, function_name,
            report_retries ? OpenLogging::kEnabled : OpenLogging::kDisabled,
            features, std::move(req), std::move(resume_token));
      });
}

// Returns true if `CompletionQueue::MakeRelativeTimer(delay)` can form a
// representable `system_clock` deadline without overflowing signed 64-bit
// arithmetic (first converting to nanoseconds, then adding to `now()`).
bool CanFormHedgeDeadline(std::chrono::milliseconds delay) {
  // Negative delays are clamped to 0ms in `HedgedOpenStream`.
  if (delay <= std::chrono::milliseconds{0}) return true;
  auto constexpr kMaxNanosecondDelay =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::nanoseconds::max());
  if (delay > kMaxNanosecondDelay) return false;
  using std::chrono::system_clock;
  static_assert(std::ratio_less_equal<std::nano, system_clock::period>::value,
                "system_clock::duration must not be finer than nanoseconds");
  auto const d = std::chrono::duration_cast<system_clock::duration>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(delay));
  // Leave headroom so `system_clock::now() + d` cannot overflow between this
  // check and `ArmTimer()`.
  auto constexpr kLimit = system_clock::duration::max() -
                          std::chrono::duration_cast<system_clock::duration>(
                              std::chrono::hours{24});
  return system_clock::now().time_since_epoch() <= kLimit - d;
}

int MaxOpenHedges(Options const& current,
                  storage::internal::HedgeLimiter const* limiter) {
  // Hedging requires client-level enablement (`limiter != nullptr`); enabling
  // it only per call has no effect.
  if (limiter == nullptr) return 0;
  if (!current.get<storage_experimental::EnableReadHedgingOption>()) return 0;
  int const max_hedges =
      current.get<storage_experimental::MaxReadHedgesOption>();
  if (max_hedges <= 0) return 0;
  if (!CanFormHedgeDeadline(
          current.get<storage_experimental::ReadHedgeDelayOption>())) {
    return 0;
  }
  // Once the connection-wide total hedge budget is spent, no hedge can be
  // dispatched; open unhedged and omit the `kReadHedging` feature header.
  if (limiter->IsTotalBudgetSpent()) return 0;
  return max_hedges;
}

}  // namespace

AsyncConnectionImpl::AsyncConnectionImpl(
    CompletionQueue cq, std::shared_ptr<GrpcChannelRefresh> refresh,
    std::shared_ptr<StorageStub> stub, Options options)
    : AsyncConnectionImpl(std::move(cq), std::move(refresh), std::move(stub),
                          std::move(options),
                          /*otel_metrics_enabled=*/false) {
  otel_metrics_enabled_ =
      options_.get<storage_experimental::EnableOTelMetricsOption>();
}

AsyncConnectionImpl::AsyncConnectionImpl(
    CompletionQueue cq, std::shared_ptr<GrpcChannelRefresh> refresh,
    std::shared_ptr<StorageStub> stub, Options options,
    bool otel_metrics_enabled)
    : cq_(std::move(cq)),
      refresh_(std::move(refresh)),
      stub_(std::move(stub)),
      options_(std::move(options)),
      otel_metrics_enabled_(otel_metrics_enabled),
      invocation_id_generator_(
          std::make_shared<google::cloud::internal::InvocationIdGenerator>()),
      bidi_stream_budget_(BidiStreamBudget::Create(
          options_.has<storage_experimental::BidiStreamBudgetOption>()
              ? options_.get<storage_experimental::BidiStreamBudgetOption>()
              : kDefaultBidiStreamBudget)) {
  if (options_.get<storage_experimental::EnableReadHedgingOption>()) {
    double const rate_limit =
        options_.get<storage_experimental::ReadHedgeRateLimitOption>();
    std::int64_t const max_concurrent =
        options_.get<storage_experimental::MaxConcurrentHedgesOption>();
    std::int64_t const max_total =
        options_.get<storage_experimental::MaxTotalHedgesOption>();
    // Allow bursts of up to one second worth of hedges.
    hedge_limiter_ = std::make_shared<storage::internal::HedgeLimiter>(
        rate_limit, rate_limit, max_concurrent, max_total);
    hedged_read_metrics_ =
        std::make_shared<storage::internal::HedgedReadMetrics>(
            opentelemetry::metrics::Provider::GetMeterProvider());
  }
}

std::string AsyncConnectionImpl::MakeWireIdempotencyToken(Options& options) {
  std::string id = invocation_id_generator_->MakeInvocationId();
  SetAttemptIdempotencyToken(options, otel_metrics_enabled_, id);
  return id;
}

future<StatusOr<google::storage::v2::Bucket>> AsyncConnectionImpl::GetBucket(
    GetBucketParams p) {
  SetRetryTrackingToken(p.options, otel_metrics_enabled_,
                        *invocation_id_generator_);
  auto current = internal::MakeImmutableOptions(std::move(p.options));
  auto request = std::move(p.request);
  auto const idempotency = idempotency_policy(*current)->GetBucket(request);

  auto call = [stub = stub_](
                  CompletionQueue& cq,
                  std::shared_ptr<grpc::ClientContext> context,
                  google::cloud::internal::ImmutableOptions options,
                  google::storage::v2::GetBucketRequest const& request) {
    ApplyUnaryRpcDeadline(*context, *options);
    return stub->AsyncGetBucket(cq, std::move(context), std::move(options),
                                request);
  };
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  return google::cloud::internal::AsyncRetryLoop(
      std::move(retry), std::move(backoff), idempotency, cq_, std::move(call),
      std::move(current), std::move(request), __func__);
}

future<StatusOr<google::storage::v2::Object>> AsyncConnectionImpl::InsertObject(
    InsertObjectParams p) {
  std::string id = MakeWireIdempotencyToken(p.options);
  auto current = internal::MakeImmutableOptions(std::move(p.options));
  auto request = std::move(p.request);
  auto payload = std::move(p.payload);
  auto const idempotency = idempotency_policy(*current)->InsertObject(request);

  auto call = [stub = stub_, payload = std::move(payload), id = std::move(id)](
                  CompletionQueue& cq,
                  std::shared_ptr<grpc::ClientContext> context,
                  google::cloud::internal::ImmutableOptions options,
                  google::storage::v2::WriteObjectRequest const& request) {
    using StreamingRpcTimeout =
        google::cloud::internal::AsyncStreamingWriteRpcTimeout<
            google::storage::v2::WriteObjectRequest,
            google::storage::v2::WriteObjectResponse>;
    auto timeout = ScaleStallTimeout(
        options->get<storage::TransferStallTimeoutOption>(),
        options->get<storage::TransferStallMinimumRateOption>(),
        google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);

    auto hash_function =
        CreateHashFunction(*options, GetUploadChecksumSettings(*options));
    ApplyRoutingHeaders(*context, request.write_object_spec());
    AddIdempotencyToken(*context, id);
    auto rpc = stub->AsyncWriteObject(cq, std::move(context), options);
    rpc = std::make_unique<StreamingRpcTimeout>(cq, timeout, timeout,
                                                std::move(rpc));
    auto running = InsertObject::Call(
        std::move(rpc), std::move(hash_function), request,
        WritePayloadImpl::GetImpl(payload), std::move(options));
    return running->Start().then([running](auto f) mutable {
      running.reset();  // extend the life of the co-routine until it co-returns
      return f.get();
    });
  };
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  return google::cloud::internal::AsyncRetryLoop(
      std::move(retry), std::move(backoff), idempotency, cq_, std::move(call),
      std::move(current), std::move(request), __func__);
}

future<StatusOr<std::shared_ptr<storage::ObjectDescriptorConnection>>>
AsyncConnectionImpl::Open(OpenParams p) {
  auto initial_request = google::storage::v2::BidiReadObjectRequest{};
  *initial_request.mutable_read_object_spec() = p.read_spec;
  auto current = internal::MakeImmutableOptions(p.options);
  // If pre-warmed ranges are configured, populate the initial request
  // with these ranges to start downloading them as soon as the stream opens.
  if (current->has<ReadRangesOption>()) {
    auto const& ranges = current->get<ReadRangesOption>();
    for (auto const& r : DeduplicateRanges(ranges)) {
      auto* proto_range = initial_request.add_read_ranges();
      proto_range->set_read_offset(r.config.offset);
      proto_range->set_read_length(r.config.length);
      // Generate sequential IDs starting at 1. The receiver must match these.
      proto_range->set_read_id(r.read_id);
    }
  }
  // Get the policy factory and immediately create a policy.
  auto resume_policy = current->get<storage::ResumePolicyOption>()();

  std::shared_ptr<storage::AsyncRetryPolicy> retry = retry_policy(*current);
  std::shared_ptr<storage::BackoffPolicy> backoff = backoff_policy(*current);
  char const* function_name = __func__;
  bool const multistream_enabled =
      EffectiveMaxStreamsPerDescriptor(*current) > 1 &&
      (!bidi_stream_budget_ || bidi_stream_budget_->max_streams() > 1);
  std::uint32_t const base_features =
      multistream_enabled ? FeatureBit(TrackedFeature::kMultistreamInMrd) : 0;
  auto make_factory = [&](OpenLogging logging, std::uint32_t features) {
    return MakeOpenStreamFactory(
        stub_, cq_, retry, backoff, current, otel_metrics_enabled_,
        invocation_id_generator_, function_name, logging, features);
  };
  // The application is waiting on this open, so its retries are reported. This
  // unhedged factory is also passed to `ObjectDescriptorImpl` for error
  // resumes.
  OpenStreamFactory factory =
      make_factory(OpenLogging::kEnabled, base_features);
  // Subsequent multi-stream opens intersect the user's retry policy with a
  // small error-count cap so a range parked on an opening placeholder fails
  // over to an established stream promptly on transient open errors.
  auto subsequent_retry = std::make_shared<BoundedAsyncRetryPolicy>(
      retry->clone(), kMaxSubsequentOpenRetries);
  OpenStreamFactory subsequent_factory = MakeOpenStreamFactory(
      stub_, cq_, std::move(subsequent_retry), backoff, current,
      otel_metrics_enabled_, invocation_id_generator_, function_name,
      OpenLogging::kEnabled, base_features);

  int const max_hedges = MaxOpenHedges(*current, hedge_limiter_.get());
  future<StatusOr<OpenStreamResult>> pending;
  if (max_hedges > 0) {
    HedgedOpenParams const params{
        current->get<storage_experimental::ReadHedgeDelayOption>(), max_hedges};
    OpenStreamFactory hedged_factory =
        make_factory(OpenLogging::kEnabled,
                     base_features | FeatureBit(TrackedFeature::kReadHedging));
    pending = HedgedOpenStream(cq_, std::move(hedged_factory),
                               std::move(initial_request), retry, params,
                               hedge_limiter_, hedged_read_metrics_, current);
  } else {
    pending = factory(std::move(initial_request));
  }

  // Used only for idle re-opens (no live ranges) of a stream that ended
  // cleanly or was self-cancelled: see `MakeOpenStreamFactory()` and
  // `ObjectDescriptorImpl`.
  OpenStreamFactory clean_resume_factory =
      make_factory(OpenLogging::kDisabled, base_features);

  OpenStreamFactories factories;
  factories.make_stream = std::move(factory);
  factories.make_clean_resume_stream = std::move(clean_resume_factory);
  factories.make_subsequent_stream = std::move(subsequent_factory);
  if (otel_metrics_enabled_) {
    factories.make_resume_stream = MakeResumeStreamFactory(
        stub_, cq_, retry, backoff, current, otel_metrics_enabled_,
        invocation_id_generator_, function_name, base_features);
    factories.make_retry_token = [id_generator = invocation_id_generator_] {
      return id_generator->MakeInvocationId();
    };
  }
  using ReturnType = std::shared_ptr<storage::ObjectDescriptorConnection>;
  return pending.then(
      [cq = cq_, rp = std::move(resume_policy),
       factories = std::move(factories), rs = std::move(p.read_spec),
       options = std::move(p.options), refresh = refresh_,
       budget = bidi_stream_budget_](auto f) mutable -> StatusOr<ReturnType> {
        auto result = f.get();
        if (!result) return std::move(result).status();

        // The descriptor remains open if at least one gRPC channel is in a
        // functional state. We consider READY, IDLE, and CONNECTING to be
        // functional. TRANSIENT_FAILURE and SHUTDOWN are not included because
        // they indicate a definitive loss of connectivity or terminal closure.
        auto transport_ok = [refresh] {
          if (!refresh) return true;
          auto const& channels = refresh->channels();
          return std::any_of(channels.begin(), channels.end(),
                             [](auto const& channel) {
                               auto state = channel->GetState(false);
                               return state == GRPC_CHANNEL_READY ||
                                      state == GRPC_CHANNEL_IDLE ||
                                      state == GRPC_CHANNEL_CONNECTING;
                             });
        };
        auto impl = std::make_shared<ObjectDescriptorImpl>(
            std::move(cq), std::move(rp), std::move(factories), std::move(rs),
            std::move(result->stream), std::move(options),
            std::move(transport_ok), std::move(budget),
            std::make_shared<internal::SteadyClock>(),
            std::move(result->retry_token));
        impl->Start(std::move(result->first_response));
        return ReturnType(impl);
      });
}

future<StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>>
AsyncConnectionImpl::ReadObject(ReadObjectParams p) {
  using ReturnType = StatusOr<std::unique_ptr<storage::AsyncReaderConnection>>;
  SetRetryTrackingToken(p.options, otel_metrics_enabled_,
                        *invocation_id_generator_);
  auto current = internal::MakeImmutableOptions(std::move(p.options));

  // Get the policy factory and immediately create a policy.
  auto resume_policy = current->get<storage::ResumePolicyOption>()();
  // Create the hash function and validator based on the original request. Note
  // that p.request will be moved-from, so we have to do it relatively early in
  // this function.
  auto const settings = GetDownloadChecksumSettings(*current);
  auto hash_function =
      std::make_shared<storage::internal::Crc32cMessageHashFunction>(
          CreateHashFunction(*current, settings));
  auto hash_validator = CreateHashValidator(p.request, *current);

  std::optional<std::int64_t> requested_length;
  if (p.request.read_limit() > 0) {
    requested_length = p.request.read_limit();
  }
  auto bucket = p.request.bucket();
  auto object = p.request.object();

  auto connection_factory = MakeReaderConnectionFactory(
      std::move(current), std::move(p.request), hash_function);
  auto connection = std::make_unique<AsyncReaderConnectionResume>(
      std::move(resume_policy), std::move(hash_function),
      std::move(hash_validator), std::move(connection_factory),
      requested_length, std::move(bucket), std::move(object));

  return make_ready_future(ReturnType(std::move(connection)));
}

future<StatusOr<storage::ReadPayload>> AsyncConnectionImpl::ReadObjectRange(
    ReadObjectParams p) {
  return ReadObject(std::move(p))
      .then([](auto f) -> future<StatusOr<storage::ReadPayload>> {
        auto r = f.get();
        if (!r) {
          return make_ready_future(
              StatusOr<storage::ReadPayload>(std::move(r).status()));
        }
        auto token = storage_internal::MakeAsyncToken(r->get());
        return storage::ReadAll(storage::AsyncReader(*std::move(r)),
                                std::move(token));
      });
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::StartAppendableObjectUpload(AppendableUploadParams p) {
  return AppendableObjectUploadImpl(std::move(p));
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::ResumeAppendableObjectUpload(AppendableUploadParams p) {
  return AppendableObjectUploadImpl(std::move(p));
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::AppendableObjectUploadImpl(AppendableUploadParams p) {
  std::string id = MakeWireIdempotencyToken(p.options);
  auto current = internal::MakeImmutableOptions(std::move(p.options));
  auto request = p.request;
  std::shared_ptr<storage::internal::HashFunction> hash_function =
      CreateHashFunction(*current, GetUploadChecksumSettings(*current));
  auto retry =
      std::shared_ptr<storage::AsyncRetryPolicy>(retry_policy(*current));
  auto backoff =
      std::shared_ptr<storage::BackoffPolicy>(backoff_policy(*current));
  using StreamingRpcTimeout =
      google::cloud::internal::AsyncStreamingReadWriteRpcTimeout<
          google::storage::v2::BidiWriteObjectRequest,
          google::storage::v2::BidiWriteObjectResponse>;
  struct RequestPlaceholder {};

  using WriteResultFactory =
      std::function<future<StatusOr<WriteObject::WriteResult>>(
          google::storage::v2::BidiWriteObjectRequest)>;

  char const* const function_name = __func__;
  auto factory = WriteResultFactory(
      [stub = stub_, cq = cq_, retry = std::move(retry),
       backoff = std::move(backoff), current, function_name,
       // Use shared_ptr to propagate RoutingHeaderOptions across retries.
       current_routing_options = std::make_shared<RoutingHeaderOptions>(),
       id = std::move(id)](google::storage::v2::BidiWriteObjectRequest req) {
        auto call = [stub, request = std::move(req), current_routing_options,
                     id](CompletionQueue& cq,
                         std::shared_ptr<grpc::ClientContext> context,
                         google::cloud::internal::ImmutableOptions options,
                         RequestPlaceholder const&) mutable
            -> future<StatusOr<WriteObject::WriteResult>> {
          auto start_timeout = ScaleStallTimeout(
              options->get<storage::TransferStallTimeoutOption>(),
              options->get<storage::TransferStallMinimumRateOption>(),
              google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
          auto per_read_timeout = start_timeout;
          auto per_write_timeout = start_timeout;

          // Apply the routing header
          if (request.has_write_object_spec())
            ApplyRoutingHeaders(*context, request.write_object_spec(),
                                *current_routing_options);
          else
            ApplyRoutingHeaders(*context, request.append_object_spec(),
                                *current_routing_options);

          AddIdempotencyToken(*context, id);

          auto rpc = stub->AsyncBidiWriteObject(cq, std::move(context),
                                                std::move(options));
          rpc = std::make_unique<StreamingRpcTimeout>(
              cq, start_timeout, per_read_timeout, per_write_timeout,
              std::move(rpc));
          request.set_state_lookup(true);
          auto open = std::make_shared<WriteObject>(std::move(rpc), request);
          return open->Call().then(
              [open, &request, current_routing_options](auto f) mutable {
                open.reset();
                auto response = f.get();
                if (!response) {
                  google::rpc::Status grpc_status =
                      ExtractGrpcStatus(response.status());
                  // Handle redirect and get info for updating routing options.
                  BidiWriteRedirectInfo redirect_info =
                      HandleBidiWriteRedirect(request, grpc_status);

                  // Only update the routing token if the new info has a
                  // non-empty token.
                  // Otherwise, retain the existing token for subsequent
                  // retries.
                  if (!redirect_info.routing_token.empty() &&
                      current_routing_options->routing_token !=
                          redirect_info.routing_token) {
                    current_routing_options->routing_token =
                        redirect_info.routing_token;
                  }
                }
                return response;
              });
        };

        return google::cloud::internal::AsyncRetryLoop(
            retry->clone(), backoff->clone(), Idempotency::kIdempotent, cq,
            std::move(call), current, RequestPlaceholder{}, function_name);
      });

  auto pending = factory(std::move(request));
  return pending.then(
      [current, request = std::move(p.request), hash = std::move(hash_function),
       fa = std::move(factory)](auto f) mutable
      -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
        auto rpc = f.get();
        if (!rpc) return std::move(rpc).status();
        std::unique_ptr<AsyncWriterConnectionImpl> impl;
        if (rpc->first_response.has_resource()) {
          impl = std::make_unique<AsyncWriterConnectionImpl>(
              current, request, std::move(rpc->stream), hash,
              rpc->first_response.resource(), false);
        } else {
          impl = std::make_unique<AsyncWriterConnectionImpl>(
              current, request, std::move(rpc->stream), hash,
              rpc->first_response.persisted_size(), false);
        }
        return MakeWriterConnectionResumed(std::move(fa), std::move(impl),
                                           std::move(request), std::move(hash),
                                           rpc->first_response, *current);
      });
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::StartUnbufferedUpload(UploadParams p) {
  return StartUnbufferedUploadWithToken(std::move(p), std::string{});
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::StartUnbufferedUploadWithToken(UploadParams p,
                                                    std::string write_token) {
  auto current = internal::MakeImmutableOptions(std::move(p.options));

  auto response = StartResumableWrite(current, p.request);
  return response.then([w = WeakFromThis(), current = std::move(current),
                        request = std::move(p.request),
                        write_token = std::move(write_token)](auto f) mutable {
    if (auto self = w.lock()) {
      return self->StartUnbufferedUploadImpl(
          std::move(current), std::move(request), f.get(), write_token);
    }
    return make_ready_future(
        StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
            internal::CancelledError("Cannot lock self", GCP_ERROR_INFO())));
  });
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::StartBufferedUpload(UploadParams p) {
  auto current = internal::MakeImmutableOptions(p.options);
  std::string write_token = otel_metrics_enabled_
                                ? invocation_id_generator_->MakeInvocationId()
                                : std::string{};
  auto async_write_object = [c = current, start = p.request, write_token,
                             w = WeakFromThis()](
                                std::string const& upload_id) mutable {
    auto query = google::storage::v2::QueryWriteStatusRequest{};
    query.set_upload_id(upload_id);
    *query.mutable_common_object_request_params() =
        start.common_object_request_params();
    if (auto self = w.lock()) {
      return self->ResumeUpload(c, std::move(query), write_token);
    }
    return make_ready_future(
        StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>{
            internal::CancelledError("Cannot lock self", GCP_ERROR_INFO())});
  };
  auto transform = [current = std::move(current),
                    async_write_object =
                        std::move(async_write_object)](auto f) mutable
      -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
    auto w = f.get();
    if (!w) return std::move(w).status();
    auto factory = [upload_id = (*w)->UploadId(),
                    f = std::move(async_write_object)]() mutable {
      return f(upload_id);
    };
    return MakeWriterConnectionBuffered(std::move(factory), *std::move(w),
                                        *current);
  };
  return StartUnbufferedUploadWithToken(std::move(p), std::move(write_token))
      .then(std::move(transform));
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::ResumeUnbufferedUpload(ResumeUploadParams p) {
  auto current = internal::MakeImmutableOptions(std::move(p.options));
  return ResumeUpload(current, std::move(p.request), std::string{});
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::ResumeBufferedUpload(ResumeUploadParams p) {
  auto current = internal::MakeImmutableOptions(std::move(p.options));
  std::string write_token = otel_metrics_enabled_
                                ? invocation_id_generator_->MakeInvocationId()
                                : std::string{};
  // This is a factory to create unbuffered writer connections. We will call
  // it and wrap its result with a BufferedWriterConnection. Cleverly (too
  // cleverly?) this wrapper calls the factory again if it needs to resume an
  // upload.
  auto make_unbuffered = [c = current, query = std::move(p.request),
                          write_token = std::move(write_token),
                          w = WeakFromThis()]() {
    // Do not move `query` or `write_token` here; this factory is called again
    // on resumes.
    if (auto self = w.lock()) return self->ResumeUpload(c, query, write_token);
    return make_ready_future(
        StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>{
            internal::CancelledError("Cannot lock self", GCP_ERROR_INFO())});
  };

  auto f = make_unbuffered();
  return f.then([current = std::move(current),
                 make_unbuffered = std::move(make_unbuffered)](auto f) mutable
                -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
    auto w = f.get();
    if (!w) return std::move(w).status();
    return MakeWriterConnectionBuffered(std::move(make_unbuffered),
                                        *std::move(w), *current);
  });
}

future<StatusOr<google::storage::v2::Object>>
AsyncConnectionImpl::ComposeObject(ComposeObjectParams p) {
  std::string id = MakeWireIdempotencyToken(p.options);
  auto current = internal::MakeImmutableOptions(std::move(p.options));
  auto const idempotency =
      idempotency_policy(*current)->ComposeObject(p.request);
  auto call = [stub = stub_, id = std::move(id)](
                  CompletionQueue& cq,
                  std::shared_ptr<grpc::ClientContext> context,
                  google::cloud::internal::ImmutableOptions options,
                  google::storage::v2::ComposeObjectRequest const& request) {
    ApplyUnaryRpcDeadline(*context, *options);
    AddIdempotencyToken(*context, id);
    return stub->AsyncComposeObject(cq, std::move(context), std::move(options),
                                    request);
  };
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  return google::cloud::internal::AsyncRetryLoop(
      std::move(retry), std::move(backoff), idempotency, cq_, std::move(call),
      current, std::move(p.request), __func__);
}

future<Status> AsyncConnectionImpl::DeleteObject(DeleteObjectParams p) {
  std::string id = MakeWireIdempotencyToken(p.options);
  auto current = internal::MakeImmutableOptions(std::move(p.options));
  auto const idempotency =
      idempotency_policy(*current)->DeleteObject(p.request);
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  return google::cloud::internal::AsyncRetryLoop(
      std::move(retry), std::move(backoff), idempotency, cq_,
      [stub = stub_, id = std::move(id)](
          CompletionQueue& cq, std::shared_ptr<grpc::ClientContext> context,
          google::cloud::internal::ImmutableOptions options,
          google::storage::v2::DeleteObjectRequest const& proto) {
        ApplyUnaryRpcDeadline(*context, *options);
        AddIdempotencyToken(*context, id);
        return stub->AsyncDeleteObject(cq, std::move(context),
                                       std::move(options), proto);
      },
      std::move(current), std::move(p.request), __func__);
}

std::shared_ptr<storage::AsyncRewriterConnection>
AsyncConnectionImpl::RewriteObject(RewriteObjectParams p) {
  auto current = internal::MakeImmutableOptions(std::move(p.options));

  return std::make_shared<RewriterConnectionImpl>(
      cq_, stub_, std::move(current), std::move(p.request),
      otel_metrics_enabled_);
}

AsyncReaderConnectionFactory AsyncConnectionImpl::MakeReaderConnectionFactory(
    google::cloud::internal::ImmutableOptions current,
    google::storage::v2::ReadObjectRequest request,
    std::shared_ptr<storage::internal::HashFunction> hash_function) {
  using StreamingRpc = google::cloud::internal::AsyncStreamingReadRpc<
      google::storage::v2::ReadObjectResponse>;
  using StreamingRpcTimeout =
      google::cloud::internal::AsyncStreamingReadRpcTimeout<
          google::storage::v2::ReadObjectResponse>;

  // The bucket and object do not change across resumes, so format the resource
  // once.
  std::string const resource =
      RetryLogResource(request.bucket(), request.object());

  auto make_rpc = [stub = stub_](
                      CompletionQueue& cq,
                      std::shared_ptr<grpc::ClientContext> context,
                      google::cloud::internal::ImmutableOptions options,
                      google::storage::v2::ReadObjectRequest const& proto)
      -> future<StatusOr<std::unique_ptr<StreamingRpc>>> {
    auto timeout = ScaleStallTimeout(
        options->get<storage::DownloadStallTimeoutOption>(),
        options->get<storage::DownloadStallMinimumRateOption>(),
        google::storage::v2::ServiceConstants::MAX_READ_CHUNK_BYTES);
    auto rpc = stub->AsyncReadObject(cq, std::move(context), std::move(options),
                                     proto);
    rpc = std::make_unique<StreamingRpcTimeout>(cq, timeout, timeout,
                                                std::move(rpc));
    auto start = rpc->Start();
    return start.then([rpc = std::move(rpc)](auto f) mutable {
      if (f.get()) return make_ready_future(make_status_or(std::move(rpc)));
      auto pending = rpc->Finish();
      return pending.then([rpc = std::move(rpc)](auto f) mutable {
        // Extend the lifetime until Finish() completes, but not any longer.
        rpc.reset();
        auto status = f.get();
        return StatusOr<std::unique_ptr<StreamingRpc>>(std::move(status));
      });
    });
  };

  google::cloud::internal::ImmutableOptions loop_options =
      current->has<GrpcAttemptIdempotencyTokenOption>()
          ? current
          : WithRetryTrackingToken(current, otel_metrics_enabled_,
                                   *invocation_id_generator_);
  auto const* caller = __func__;
  return [caller, cq = cq_, current = std::move(current),
          loop_options = std::move(loop_options), resource,
          make_rpc = std::move(make_rpc),
          hash_function = std::move(hash_function),
          request = std::move(request)](storage::Generation generation,
                                        std::int64_t received_bytes) mutable {
    UpdateGeneration(request, std::move(generation));
    UpdateReadRange(request, received_bytes);

    // Make this mutable, because it is called only once and we can
    // `std::move()` the captured values.
    auto transform = [current, hash_function](auto f) mutable
        -> StatusOr<std::unique_ptr<storage::AsyncReaderConnection>> {
      auto rpc = f.get();
      if (!rpc) return std::move(rpc).status();
      return std::unique_ptr<storage::AsyncReaderConnection>(
          std::make_unique<AsyncReaderConnectionImpl>(
              std::move(current), *std::move(rpc), std::move(hash_function)));
    };

    auto retry = retry_policy(*current);
    auto backoff = backoff_policy(*current);
    // A fresh decorator per retry loop, so the attempt numbering restarts with
    // the loop and nothing is shared across threads.
    // Do not use `std::move()` for the captured variables, as we need to keep
    // such variables valid for all factory invocations.
    return google::cloud::internal::AsyncRetryLoop(
               std::make_unique<LoggingRetryPolicy>(
                   std::move(retry), "ReadObject/open", resource),
               std::move(backoff), Idempotency::kIdempotent, cq, make_rpc,
               loop_options, request, caller)
        .then(std::move(transform));
  };
}

future<StatusOr<google::storage::v2::StartResumableWriteResponse>>
AsyncConnectionImpl::StartResumableWrite(
    internal::ImmutableOptions current,
    google::storage::v2::StartResumableWriteRequest request) {
  // Starting an upload is always idempotent. The side-effects, if any, are not
  // observable. That is, calling the RPC twice creates two upload sessions, but
  // there is no query, list, or any other RPC that can help you detect if the
  // first call ever happened. Not even billing, the upload id is free and
  // automatically garbage collected.
  auto const idempotency = Idempotency::kIdempotent;
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  return google::cloud::internal::AsyncRetryLoop(
      std::move(retry), std::move(backoff), idempotency, cq_,
      [stub = stub_](
          CompletionQueue& cq, std::shared_ptr<grpc::ClientContext> context,
          google::cloud::internal::ImmutableOptions options,
          google::storage::v2::StartResumableWriteRequest const& proto) {
        ApplyUnaryRpcDeadline(*context, *options);
        internal::ConfigureContext(*context, *options);
        return stub->AsyncStartResumableWrite(cq, std::move(context),
                                              std::move(options), proto);
      },
      WithRetryTrackingToken(std::move(current), otel_metrics_enabled_,
                             *invocation_id_generator_),
      std::move(request), __func__);
}

future<StatusOr<google::storage::v2::QueryWriteStatusResponse>>
AsyncConnectionImpl::QueryWriteStatus(
    internal::ImmutableOptions current,
    google::storage::v2::QueryWriteStatusRequest request) {
  // Starting a new upload is always idempotent. Any side-effects of early
  // attempts are not observable.
  auto const idempotency = Idempotency::kIdempotent;
  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  return google::cloud::internal::AsyncRetryLoop(
      std::move(retry), std::move(backoff), idempotency, cq_,
      [stub = stub_](
          CompletionQueue& cq, std::shared_ptr<grpc::ClientContext> context,
          google::cloud::internal::ImmutableOptions options,
          google::storage::v2::QueryWriteStatusRequest const& proto) {
        ApplyUnaryRpcDeadline(*context, *options);
        google::cloud::internal::ConfigurePollContext(*context, *options);
        return stub->AsyncQueryWriteStatus(cq, std::move(context),
                                           std::move(options), proto);
      },
      WithRetryTrackingToken(std::move(current), otel_metrics_enabled_,
                             *invocation_id_generator_),
      std::move(request), __func__);
}

// Combines a call to QueryWriteStatus and creates an unbuffered upload.
future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::ResumeUpload(
    internal::ImmutableOptions current,
    google::storage::v2::QueryWriteStatusRequest query,
    std::string write_token) {
  auto response = QueryWriteStatus(current, query);
  return response.then([w = WeakFromThis(), c = std::move(current),
                        q = std::move(query),
                        write_token = std::move(write_token)](auto f) mutable {
    if (auto self = w.lock()) {
      return self->ResumeUnbufferedUploadImpl(std::move(c), std::move(q),
                                              f.get(), write_token);
    }
    return make_ready_future(
        StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
            internal::CancelledError("Cannot lock self", GCP_ERROR_INFO())));
  });
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::StartUnbufferedUploadImpl(
    internal::ImmutableOptions current,
    google::storage::v2::StartResumableWriteRequest request,
    StatusOr<google::storage::v2::StartResumableWriteResponse> response,
    std::string_view write_token) {
  if (!response) {
    return make_ready_future(
        StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
            std::move(response).status()));
  }
  auto hash_function =
      CreateHashFunction(*current, GetUploadChecksumSettings(*current));
  auto configure =
      [current, upload = response->upload_id()](grpc::ClientContext& context) {
        ApplyResumableUploadRoutingHeader(context, upload);
      };

  auto proto = google::storage::v2::BidiWriteObjectRequest{};
  proto.set_upload_id(*response->mutable_upload_id());
  *proto.mutable_common_object_request_params() =
      std::move(*request.mutable_common_object_request_params());

  return UnbufferedUploadImpl(std::move(current), std::move(configure),
                              std::move(proto), std::move(hash_function), 0,
                              write_token);
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::ResumeUnbufferedUploadImpl(
    internal::ImmutableOptions current,
    google::storage::v2::QueryWriteStatusRequest query,
    StatusOr<google::storage::v2::QueryWriteStatusResponse> response,
    std::string_view write_token) {
  if (!response) {
    return make_ready_future(
        StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
            std::move(response).status()));
  }
  if (response->has_resource()) {
    return make_ready_future(
        StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>(
            std::make_unique<AsyncWriterConnectionFinalized>(
                std::move(*query.mutable_upload_id()),
                std::move(*response->mutable_resource()))));
  }

  // In most cases computing a hash for a resumed upload is not feasible. We
  // lack the data to initialize the hash functions. The one exception is when
  // the upload resumes from the beginning of the file.
  auto hash_function = storage::internal::CreateNullHashFunction();
  if (response->persisted_size() == 0) {
    hash_function =
        CreateHashFunction(*current, GetUploadChecksumSettings(*current));
  }
  auto configure =
      [current, upload_id = query.upload_id()](grpc::ClientContext& context) {
        internal::ConfigureContext(context, *current);
        ApplyResumableUploadRoutingHeader(context, upload_id);
      };
  auto proto = google::storage::v2::BidiWriteObjectRequest{};
  proto.set_upload_id(std::move(*query.mutable_upload_id()));
  *proto.mutable_common_object_request_params() =
      std::move(*query.mutable_common_object_request_params());
  return UnbufferedUploadImpl(std::move(current), std::move(configure),
                              std::move(proto), std::move(hash_function),
                              response->persisted_size(), write_token);
}

future<StatusOr<std::unique_ptr<storage::AsyncWriterConnection>>>
AsyncConnectionImpl::UnbufferedUploadImpl(
    internal::ImmutableOptions current,
    std::function<void(grpc::ClientContext&)> configure_context,
    google::storage::v2::BidiWriteObjectRequest request,
    std::shared_ptr<storage::internal::HashFunction> hash_function,
    std::int64_t persisted_size, std::string_view write_token) {
  using StreamingRpc = AsyncWriterConnectionImpl::StreamingRpc;
  using StreamingRpcTimeout =
      google::cloud::internal::AsyncStreamingReadWriteRpcTimeout<
          google::storage::v2::BidiWriteObjectRequest,
          google::storage::v2::BidiWriteObjectResponse>;
  struct RequestPlaceholder {};

  auto call = [stub = stub_, configure_context = std::move(configure_context)](
                  CompletionQueue& cq,
                  std::shared_ptr<grpc::ClientContext> context,
                  google::cloud::internal::ImmutableOptions options,
                  RequestPlaceholder const&)
      -> future<StatusOr<std::unique_ptr<StreamingRpc>>> {
    configure_context(*context);
    auto timeout = ScaleStallTimeout(
        options->get<storage::TransferStallTimeoutOption>(),
        options->get<storage::TransferStallMinimumRateOption>(),
        google::storage::v2::ServiceConstants::MAX_WRITE_CHUNK_BYTES);
    auto rpc =
        stub->AsyncBidiWriteObject(cq, std::move(context), std::move(options));
    rpc = std::make_unique<StreamingRpcTimeout>(cq, timeout, timeout, timeout,
                                                std::move(rpc));
    auto start = rpc->Start();
    return start.then([rpc = std::move(rpc)](auto f) mutable {
      if (f.get()) return make_ready_future(make_status_or(std::move(rpc)));
      auto pending = rpc->Finish();
      return pending.then([rpc = std::move(rpc)](auto f) mutable {
        // Extend the lifetime until Finish() completes, but not any longer.
        rpc.reset();
        auto status = f.get();
        return StatusOr<std::unique_ptr<StreamingRpc>>(std::move(status));
      });
    });
  };

  auto transform = [current, request = std::move(request), persisted_size,
                    hash = std::move(hash_function)](auto f) mutable
      -> StatusOr<std::unique_ptr<storage::AsyncWriterConnection>> {
    auto rpc = f.get();
    if (!rpc) return std::move(rpc).status();
    return std::unique_ptr<storage::AsyncWriterConnection>(
        std::make_unique<AsyncWriterConnectionImpl>(
            current, std::move(request), *std::move(rpc), std::move(hash),
            persisted_size, true));
  };

  auto retry = retry_policy(*current);
  auto backoff = backoff_policy(*current);
  google::cloud::internal::ImmutableOptions loop_options =
      write_token.empty()
          ? WithRetryTrackingToken(std::move(current), otel_metrics_enabled_,
                                   *invocation_id_generator_)
          : WithAttemptIdempotencyToken(std::move(current),
                                        otel_metrics_enabled_, write_token);
  return google::cloud::internal::AsyncRetryLoop(
             std::move(retry), std::move(backoff), Idempotency::kIdempotent,
             cq_, std::move(call), std::move(loop_options),
             RequestPlaceholder{}, __func__)
      .then(std::move(transform));
}

std::shared_ptr<storage::AsyncConnection> MakeAsyncConnection(
    CompletionQueue cq, Options options) {
  options = DefaultOptionsAsync(std::move(options));
  opentelemetry::nostd::shared_ptr<opentelemetry::metrics::MeterProvider>
      provider = EnableGrpcMetrics(options);
  StandardOperationMetrics metrics =
      AttachGrpcStandardOperationMetrics(options, std::move(provider));
  bool const otel_metrics_enabled = OTelMetricsEnabled(options);
  auto p = CreateStorageStub(cq, options);
  // Neither option is read after `CreateStorageStub()`; drop them so
  // `AsyncClient` does not copy them onto every per-RPC `Options` snapshot.
  options.unset<StandardOperationMetricsOption>();
  options.unset<OTelMeterProviderOption>();
  // `AsyncClient` wraps the returned connection in `AsyncConnectionTracing`,
  // so metrics sit inside tracing and capture the active operation span.
  return MakeMetricsAsyncConnection(
      std::make_shared<AsyncConnectionImpl>(
          std::move(cq), std::move(p.first), std::move(p.second),
          std::move(options), otel_metrics_enabled),
      std::move(metrics.operation_metrics), std::move(metrics.payload_metrics));
}

std::shared_ptr<storage::AsyncConnection> MakeAsyncConnection(
    CompletionQueue cq, std::shared_ptr<StorageStub> stub, Options options) {
  return std::make_shared<AsyncConnectionImpl>(
      std::move(cq), std::shared_ptr<GrpcChannelRefresh>{}, std::move(stub),
      std::move(options));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

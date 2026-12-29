// Copyright 2026 Google LLC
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

#include "google/cloud/storage/internal/rest/metrics_rest_client.h"
#include "google/cloud/storage/internal/attempt_metrics.h"
#include "google/cloud/storage/internal/attempt_timing_metrics.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/http_attempt_timing_metrics.h"
#include "google/cloud/storage/internal/metrics_error_type.h"
#include "google/cloud/storage/internal/network_metrics.h"
#include "google/cloud/storage/internal/server_unreached_metrics.h"
#include "google/cloud/storage/retry_policy.h"
#include "google/cloud/internal/algorithm.h"
#include "google/cloud/internal/http_header.h"
#include "google/cloud/internal/http_payload.h"
#include "google/cloud/internal/rest_context.h"
#include "google/cloud/internal/rest_request.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "absl/strings/match.h"
#include "absl/types/span.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

constexpr std::string_view kCloudPath = "cloudpath";
constexpr std::string_view kUploadTemplate = "/upload/storage/v1/b/{bucket}/o";
constexpr std::size_t kMaxTrackedRetryTokens = 1024;
constexpr std::size_t kMaxErrorBodyBytes = 512;

bool HasQueryParameterValue(rest_internal::RestRequest const& request,
                            std::string const& name, std::string_view value) {
  return google::cloud::internal::Contains(request.GetQueryParameter(name),
                                           value);
}

bool HasPayloadBytes(std::vector<absl::Span<char const>> const& payload) {
  return std::any_of(payload.begin(), payload.end(),
                     [](absl::Span<char const> s) { return !s.empty(); });
}

struct RouteRule {
  std::string_view url_template;
  std::string_view method;  // Empty matches any HTTP method.
  std::string_view operation;
};

constexpr RouteRule kRouteRules[] = {
    {"/download/storage/v1/b/{bucket}/o/{object}", "", "ReadObject"},
    {"/storage/v1/b", "GET", "ListBuckets"},
    {"/storage/v1/b", "POST", "CreateBucket"},
    {"/storage/v1/b/{bucket}", "GET", "GetBucket"},
    {"/storage/v1/b/{bucket}", "DELETE", "DeleteBucket"},
    {"/storage/v1/b/{bucket}", "PUT", "UpdateBucket"},
    {"/storage/v1/b/{bucket}", "PATCH", "UpdateBucket"},
    {"/storage/v1/b/{bucket}/iam", "GET", "GetIamPolicy"},
    {"/storage/v1/b/{bucket}/iam", "PUT", "SetIamPolicy"},
    {"/storage/v1/b/{bucket}/iam/testPermissions", "", "TestIamPermissions"},
    {"/storage/v1/b/{bucket}/lockRetentionPolicy", "",
     "LockBucketRetentionPolicy"},
    {"/storage/v1/b/{bucket}/o", "", "ListObjects"},
    {"/storage/v1/b/{bucket}/o/{object}", "DELETE", "DeleteObject"},
    {"/storage/v1/b/{bucket}/o/{object}", "PUT", "UpdateObject"},
    {"/storage/v1/b/{bucket}/o/{object}", "PATCH", "UpdateObject"},
    {"/storage/v1/b/{bucket}/o/{object}/compose", "", "ComposeObject"},
    {"/storage/v1/b/{bucket}/o/{object}/rewriteTo/b/{bucket}/o/{object}", "",
     "RewriteObject"},
    {"/storage/v1/b/{bucket}/o/{object}/copyTo/b/{bucket}/o/{object}", "",
     "RewriteObject"},
    {"/storage/v1/b/{bucket}/o/{object}/moveTo/o/{object}", "", "MoveObject"},
    {"/storage/v1/b/{bucket}/o/{object}/restore", "", "RestoreObject"},
    {"/storage/v1/b/{bucket}/acl", "GET", "ListBucketAcl"},
    {"/storage/v1/b/{bucket}/acl", "POST", "CreateBucketAcl"},
    {"/storage/v1/b/{bucket}/acl/{entity}", "GET", "GetBucketAcl"},
    {"/storage/v1/b/{bucket}/acl/{entity}", "DELETE", "DeleteBucketAcl"},
    {"/storage/v1/b/{bucket}/acl/{entity}", "PUT", "UpdateBucketAcl"},
    {"/storage/v1/b/{bucket}/acl/{entity}", "PATCH", "UpdateBucketAcl"},
    {"/storage/v1/b/{bucket}/defaultObjectAcl", "GET", "ListDefaultObjectAcl"},
    {"/storage/v1/b/{bucket}/defaultObjectAcl", "POST",
     "CreateDefaultObjectAcl"},
    {"/storage/v1/b/{bucket}/defaultObjectAcl/{entity}", "GET",
     "GetDefaultObjectAcl"},
    {"/storage/v1/b/{bucket}/defaultObjectAcl/{entity}", "DELETE",
     "DeleteDefaultObjectAcl"},
    {"/storage/v1/b/{bucket}/defaultObjectAcl/{entity}", "PUT",
     "UpdateDefaultObjectAcl"},
    {"/storage/v1/b/{bucket}/defaultObjectAcl/{entity}", "PATCH",
     "UpdateDefaultObjectAcl"},
    {"/storage/v1/b/{bucket}/o/{object}/acl", "GET", "ListObjectAcl"},
    {"/storage/v1/b/{bucket}/o/{object}/acl", "POST", "CreateObjectAcl"},
    {"/storage/v1/b/{bucket}/o/{object}/acl/{entity}", "GET", "GetObjectAcl"},
    {"/storage/v1/b/{bucket}/o/{object}/acl/{entity}", "DELETE",
     "DeleteObjectAcl"},
    {"/storage/v1/b/{bucket}/o/{object}/acl/{entity}", "PUT",
     "UpdateObjectAcl"},
    {"/storage/v1/b/{bucket}/o/{object}/acl/{entity}", "PATCH",
     "UpdateObjectAcl"},
    {"/storage/v1/b/{bucket}/notificationConfigs", "GET", "ListNotifications"},
    {"/storage/v1/b/{bucket}/notificationConfigs", "POST",
     "CreateNotification"},
    {"/storage/v1/b/{bucket}/notificationConfigs/{notification}", "GET",
     "GetNotification"},
    {"/storage/v1/b/{bucket}/notificationConfigs/{notification}", "DELETE",
     "DeleteNotification"},
    {"/storage/v1/projects/{project}/hmacKeys", "GET", "ListHmacKeys"},
    {"/storage/v1/projects/{project}/hmacKeys", "POST", "CreateHmacKey"},
    {"/storage/v1/projects/{project}/hmacKeys/{accessId}", "GET", "GetHmacKey"},
    {"/storage/v1/projects/{project}/hmacKeys/{accessId}", "DELETE",
     "DeleteHmacKey"},
    {"/storage/v1/projects/{project}/hmacKeys/{accessId}", "PUT",
     "UpdateHmacKey"},
    {"/storage/v1/projects/{project}/serviceAccount", "", "GetServiceAccount"},
};

std::string_view InferStorageOperation(
    std::string_view method, std::string_view url_template,
    rest_internal::RestRequest const& request, bool is_resumable_session) {
  if (url_template == kUploadTemplate || is_resumable_session) {
    return method == "DELETE" ? "CancelResumableWrite" : "WriteObject";
  }
  if (url_template == "/storage/v1/b/{bucket}/o/{object}" && method == "GET") {
    return HasQueryParameterValue(request, "alt", "media") ? "ReadObject"
                                                           : "GetObject";
  }
  auto const* it =
      std::find_if(std::begin(kRouteRules), std::end(kRouteRules),
                   [&](RouteRule const& rule) {
                     return rule.url_template == url_template &&
                            (rule.method.empty() || rule.method == method);
                   });
  return it != std::end(kRouteRules) ? it->operation : "Unknown";
}

bool HasStorageServerHeader(
    std::multimap<std::string, std::string> const& headers) {
  return std::any_of(headers.begin(), headers.end(), [](auto const& entry) {
    return absl::EqualsIgnoreCase(entry.first, "x-guploader-uploadid") ||
           absl::EqualsIgnoreCase(entry.first, "x-goog-gfe-service-time");
  });
}

bool IsProvenPreResponseError(std::string_view error_type,
                              bool connect_phase_error) {
  return error_type == "DNS_FAILURE" || error_type == "TLS_FAILURE" ||
         connect_phase_error;
}

bool IsRetryableFailure(Status const& status) {
  return !status.ok() &&
         !storage::internal::StatusTraits::IsPermanentFailure(status);
}

void RecordHttpNetworkTimings(NetworkMetrics const& network_metrics,
                              rest_internal::RestContext const& context,
                              std::string_view error_type,
                              bool connect_phase_error,
                              opentelemetry::context::Context const& ctx) {
  std::optional<std::chrono::microseconds> const dns =
      context.namelookup_time();
  std::optional<std::chrono::microseconds> const connect =
      context.connect_time();
  std::optional<std::chrono::microseconds> const appconnect =
      context.appconnect_time();
  auto constexpr kZero = std::chrono::microseconds::zero();
  // On reused pooled connections libcurl reports `connect_time == 0` while
  // occasionally reporting a tiny non-zero `namelookup_time` for cache lookup.
  // Without `CURLINFO_NUM_CONNECTS`, post-connect errors (including timeouts)
  // on reused connections share that shape, so only `connect_phase_error`
  // keeps DNS when `connect_time <= 0` (at the cost of skipping DNS on an
  // ambiguous mid-TCP-connect timeout).
  if (!connect_phase_error && connect.has_value() && *connect <= kZero) return;

  if (error_type == "DNS_FAILURE") return;
  std::chrono::microseconds const dns_elapsed =
      dns.has_value() && *dns > kZero ? *dns : kZero;
  if (dns_elapsed > kZero) {
    network_metrics.RecordHttpDnsLookupDuration(dns_elapsed, ctx);
  }

  if (connect_phase_error || !connect.has_value()) return;
  if (*connect >= dns_elapsed) {
    network_metrics.RecordHttpTcpConnectDuration(kCloudPath,
                                                 *connect - dns_elapsed, ctx);
  }

  if (error_type == "TLS_FAILURE" || !appconnect.has_value() ||
      *appconnect <= kZero) {
    return;
  }
  if (*appconnect >= *connect) {
    network_metrics.RecordHttpTlsHandshakeDuration(kCloudPath,
                                                   *appconnect - *connect, ctx);
  }
}

std::string ComputeHttpStatusErrorType(std::string_view method,
                                       rest_internal::HttpStatusCode code,
                                       std::string_view url_template,
                                       std::string body,
                                       bool is_resumable_session) {
  if (code >= rest_internal::kMinSuccess &&
      code < rest_internal::kMinNotSuccess) {
    return "OK";
  }
  if (url_template == kUploadTemplate || is_resumable_session) {
    if (method == "PUT" && code == rest_internal::kResumeIncomplete) {
      return "OK";
    }
    if (method == "DELETE" && code == rest_internal::kClientClosedRequest) {
      return "OK";
    }
  }
  return ComputeErrorType(rest_internal::AsStatus(code, std::move(body)));
}

std::string ExtractIdempotencyToken(rest_internal::RestContext const& context) {
  rest_internal::HttpHeader const header =
      context.GetHeader("x-goog-gcs-idempotency-token");
  if (header.EmptyValues()) return {};
  return header.values().front();
}

/// Bounded O(1) thread-safe map tracking the prior failed attempt's
/// `error.type` keyed by `x-goog-gcs-idempotency-token` so retries emit the
/// triggering failure reason.
///
/// Note: requests that do not carry a shared `x-goog-gcs-idempotency-token`
/// across retries (such as resumable `UploadChunk` calls and mid-stream
/// `ReadObject` resumes via `RetryObjectReadSource::MakeChild()`), or retries
/// after a failure treated as transient only by a custom `RetryPolicy` (since
/// `IsRetryableFailure()` uses `StatusTraits`), are not tracked here.
class HttpRetryTracker {
 public:
  std::optional<std::string> TakePriorFailure(std::string const& token) {
    if (token.empty()) return std::nullopt;
    std::lock_guard<std::mutex> const lk(mu_);
    auto it = index_.find(token);
    if (it == index_.end()) return std::nullopt;
    std::string reason = std::move(it->second->second);
    entries_.erase(it->second);
    index_.erase(it);
    return reason;
  }

  void RecordOutcome(std::string const& token, std::string_view error_type,
                     bool is_retryable_failure) {
    if (token.empty()) return;
    std::lock_guard<std::mutex> const lk(mu_);
    auto it = index_.find(token);
    if (it != index_.end()) {
      entries_.erase(it->second);
      index_.erase(it);
    }
    if (!is_retryable_failure || error_type == "OK") return;
    entries_.emplace_back(token, std::string(error_type));
    auto list_it = std::prev(entries_.end());
    index_.emplace(list_it->first, list_it);
    while (entries_.size() > kMaxTrackedRetryTokens) {
      index_.erase(entries_.front().first);
      entries_.pop_front();
    }
  }

 private:
  using EntryList = std::list<std::pair<std::string, std::string>>;
  std::mutex mu_;
  EntryList entries_;
  std::unordered_map<std::string, EntryList::iterator> index_;
};

bool HasAnyStandardRecorder(RestAttemptMetricsConfig const& config) {
  return config.attempt_metrics != nullptr ||
         config.attempt_timing_metrics != nullptr ||
         config.http_attempt_timing_metrics != nullptr ||
         config.server_unreached_metrics != nullptr;
}

struct HttpAttemptState {
  RestAttemptMetricsConfig config;
  std::shared_ptr<HttpRetryTracker> retry_tracker;
  std::string_view method;
  std::string url_template;
  std::string_view operation;
  std::string idempotency_token;
  std::string initial_error_type;
  bool initial_is_retryable = false;
  rest_internal::HttpStatusCode raw_status_code = rest_internal::kOk;
  std::int64_t http_status_code = 0;
  bool server_reached = true;
  bool is_resumable_session = false;
  std::chrono::steady_clock::time_point start;
  opentelemetry::context::Context ctx;
  bool recorded = false;
  bool active_request = false;

  ~HttpAttemptState() { DecrementActiveOnce(); }

  void DecrementActiveOnce() {
    if (!active_request) return;
    active_request = false;
    config.debug_request_metrics->DecrementHttpActiveRequests(operation, ctx);
  }

  bool HasStandardRecorders() const { return HasAnyStandardRecorder(config); }

  void RecordOnce(std::string_view final_error_type,
                  bool is_retryable_failure) {
    if (recorded) return;
    recorded = true;
    if (!HasStandardRecorders()) {
      DecrementActiveOnce();
      return;
    }
    std::chrono::steady_clock::duration const elapsed =
        std::chrono::steady_clock::now() - start;
    if (config.http_attempt_timing_metrics) {
      config.http_attempt_timing_metrics->RecordHttpRequestDuration(
          {method, url_template, http_status_code, final_error_type,
           kCloudPath},
          elapsed, ctx);
    }
    if (config.attempt_metrics) {
      config.attempt_metrics->RecordHttpAttempt(
          {operation, final_error_type, http_status_code, kCloudPath}, ctx);
      retry_tracker->RecordOutcome(idempotency_token, final_error_type,
                                   is_retryable_failure);
    }
    if (config.server_unreached_metrics && final_error_type != "OK" &&
        !server_reached) {
      config.server_unreached_metrics->RecordHttpServerUnreached(
          {operation, final_error_type, kCloudPath}, ctx);
    }
    DecrementActiveOnce();
  }
};

class MetricsHttpPayload : public rest_internal::HttpPayload {
 public:
  MetricsHttpPayload(std::unique_ptr<rest_internal::HttpPayload> child,
                     std::unique_ptr<HttpAttemptState> state)
      : child_(std::move(child)), state_(std::move(state)) {}

  ~MetricsHttpPayload() override { RecordWithErrorBody(); }

  bool HasUnreadData() const override {
    bool const has_unread = child_->HasUnreadData();
    if (!has_unread) state_->DecrementActiveOnce();
    return has_unread;
  }

  StatusOr<std::size_t> Read(absl::Span<char> buffer) override {
    StatusOr<std::size_t> result = child_->Read(buffer);
    if (!state_->HasStandardRecorders()) {
      if (!result || *result == 0 || !child_->HasUnreadData()) {
        state_->RecordOnce("OK", /*is_retryable_failure=*/false);
      }
      return result;
    }
    if (!result) {
      if (state_->initial_error_type != "OK") {
        RecordWithErrorBody();
      } else {
        state_->RecordOnce(ComputeErrorType(result.status()),
                           IsRetryableFailure(result.status()));
      }
    } else {
      if (state_->initial_error_type != "OK" && *result > 0 &&
          error_body_.size() < kMaxErrorBodyBytes) {
        std::size_t const to_copy =
            (std::min)(*result, kMaxErrorBodyBytes - error_body_.size());
        error_body_.append(buffer.data(), to_copy);
      }
      if (*result == 0 || !child_->HasUnreadData()) {
        RecordWithErrorBody();
      }
    }
    return result;
  }

  std::multimap<std::string, std::string> DebugHeaders() const override {
    return child_->DebugHeaders();
  }

 private:
  void RecordWithErrorBody() {
    if (state_->recorded) return;
    if (state_->initial_error_type != "OK" && !error_body_.empty()) {
      std::string const body_error_type = ComputeHttpStatusErrorType(
          state_->method, state_->raw_status_code, state_->url_template,
          std::move(error_body_), state_->is_resumable_session);
      if (body_error_type == "CHECKSUM_MISMATCH") {
        state_->RecordOnce(body_error_type, state_->initial_is_retryable);
        return;
      }
    }
    state_->RecordOnce(state_->initial_error_type,
                       state_->initial_is_retryable);
  }

  std::unique_ptr<rest_internal::HttpPayload> child_;
  std::unique_ptr<HttpAttemptState> state_;
  std::string error_body_;
};

class MetricsRestResponse : public rest_internal::RestResponse {
 public:
  MetricsRestResponse(std::unique_ptr<rest_internal::RestResponse> child,
                      std::unique_ptr<HttpAttemptState> state)
      : child_(std::move(child)), state_(std::move(state)) {}

  ~MetricsRestResponse() override {
    if (state_) {
      state_->RecordOnce(state_->initial_error_type,
                         state_->initial_is_retryable);
    }
  }

  rest_internal::HttpStatusCode StatusCode() const override {
    return child_->StatusCode();
  }

  std::multimap<std::string, std::string> Headers() const override {
    return child_->Headers();
  }

  std::unique_ptr<rest_internal::HttpPayload> ExtractPayload() && override {
    std::unique_ptr<HttpAttemptState> state = std::move(state_);
    std::unique_ptr<rest_internal::HttpPayload> payload =
        std::move(*child_).ExtractPayload();
    if (!state) return payload;
    if (!payload) {
      state->RecordOnce(state->initial_error_type, state->initial_is_retryable);
      return nullptr;
    }
    return std::make_unique<MetricsHttpPayload>(std::move(payload),
                                                std::move(state));
  }

 private:
  std::unique_ptr<rest_internal::RestResponse> child_;
  std::unique_ptr<HttpAttemptState> state_;
};

class MetricsRestClient : public rest_internal::RestClient {
 public:
  MetricsRestClient(std::shared_ptr<rest_internal::RestClient> child,
                    RestAttemptMetricsConfig config)
      : child_(std::move(child)),
        config_(std::move(config)),
        retry_tracker_(std::make_shared<HttpRetryTracker>()) {}

  StatusOr<std::unique_ptr<rest_internal::RestResponse>> Delete(
      rest_internal::RestContext& context,
      rest_internal::RestRequest const& request) override {
    return Execute("DELETE", /*has_request_body=*/false, context, request,
                   [&] { return child_->Delete(context, request); });
  }

  StatusOr<std::unique_ptr<rest_internal::RestResponse>> Get(
      rest_internal::RestContext& context,
      rest_internal::RestRequest const& request) override {
    return Execute("GET", /*has_request_body=*/false, context, request,
                   [&] { return child_->Get(context, request); });
  }

  StatusOr<std::unique_ptr<rest_internal::RestResponse>> Patch(
      rest_internal::RestContext& context,
      rest_internal::RestRequest const& request,
      std::vector<absl::Span<char const>> const& payload) override {
    return Execute("PATCH", HasPayloadBytes(payload), context, request,
                   [&] { return child_->Patch(context, request, payload); });
  }

  StatusOr<std::unique_ptr<rest_internal::RestResponse>> Post(
      rest_internal::RestContext& context,
      rest_internal::RestRequest const& request,
      std::vector<absl::Span<char const>> const& payload) override {
    return Execute("POST", HasPayloadBytes(payload), context, request,
                   [&] { return child_->Post(context, request, payload); });
  }

  StatusOr<std::unique_ptr<rest_internal::RestResponse>> Post(
      rest_internal::RestContext& context,
      rest_internal::RestRequest const& request,
      std::vector<std::pair<std::string, std::string>> const& form_data)
      override {
    return Execute("POST", !form_data.empty(), context, request,
                   [&] { return child_->Post(context, request, form_data); });
  }

  StatusOr<std::unique_ptr<rest_internal::RestResponse>> Put(
      rest_internal::RestContext& context,
      rest_internal::RestRequest const& request,
      std::vector<absl::Span<char const>> const& payload) override {
    return Execute("PUT", HasPayloadBytes(payload), context, request,
                   [&] { return child_->Put(context, request, payload); });
  }

 private:
  template <typename Fn>
  StatusOr<std::unique_ptr<rest_internal::RestResponse>> Execute(
      std::string_view method, bool has_request_body,
      rest_internal::RestContext& context,
      rest_internal::RestRequest const& request, Fn&& fn) {
    opentelemetry::context::Context const ctx =
        opentelemetry::context::RuntimeContext::GetCurrent();
    if (!HasAnyStandardRecorder(config_) && !config_.debug_request_metrics) {
      if (config_.network_metrics) {
        // Clear any timings left on a reused `RestContext` so an early failure
        // before `CurlHandle::CaptureMetadata()` cannot re-record stale
        // samples.
        context.reset_namelookup_time();
        context.reset_connect_time();
        context.reset_appconnect_time();
      }
      StatusOr<std::unique_ptr<rest_internal::RestResponse>> response =
          std::forward<Fn>(fn)();
      RecordNetworkTimingsForResponse(context, ctx, response);
      return response;
    }
    bool const is_resumable_session =
        google::cloud::internal::CurrentOptions()
            .get<ResumableUploadSessionRequestOption>();
    std::string url_template = ComputeUrlTemplate(request.path());
    std::string_view const operation = InferStorageOperation(
        method, url_template, request, is_resumable_session);
    std::string idempotency_token = ExtractIdempotencyToken(context);

    if (config_.attempt_metrics) {
      std::optional<std::string> const prior_failure =
          retry_tracker_->TakePriorFailure(idempotency_token);
      if (prior_failure.has_value()) {
        config_.attempt_metrics->RecordHttpRetry(
            {operation, *prior_failure, kCloudPath}, ctx);
      }
    }

    if (config_.network_metrics) {
      // Clear any timings left on a reused `RestContext` so an early failure
      // before `CurlHandle::CaptureMetadata()` cannot re-record stale samples.
      context.reset_namelookup_time();
      context.reset_connect_time();
      context.reset_appconnect_time();
    }
    auto state = std::make_unique<HttpAttemptState>();
    state->config = config_;
    state->retry_tracker = retry_tracker_;
    state->method = method;
    state->url_template = std::move(url_template);
    state->operation = operation;
    state->idempotency_token = std::move(idempotency_token);
    state->ctx = ctx;
    state->is_resumable_session = is_resumable_session;
    if (config_.debug_request_metrics) {
      config_.debug_request_metrics->IncrementHttpActiveRequests(
          state->operation, ctx);
      state->active_request = true;
    }
    bool const has_standard = state->HasStandardRecorders();
    std::chrono::steady_clock::time_point const start =
        has_standard ? std::chrono::steady_clock::now()
                     : std::chrono::steady_clock::time_point{};
    state->start = start;

    StatusOr<std::unique_ptr<rest_internal::RestResponse>> response =
        std::forward<Fn>(fn)();
    if (!has_standard) {
      return FinishWithoutStandardMetrics(context, ctx, std::move(state),
                                          std::move(response));
    }
    std::chrono::steady_clock::duration const headers_elapsed =
        std::chrono::steady_clock::now() - start;

    if (!response) {
      std::string const error_type = ComputeErrorType(response.status());
      bool const connect_phase_error =
          error_type == "CONNECTION_ERROR" &&
          IsConnectPhaseCurlError(response.status());
      if (config_.network_metrics) {
        RecordHttpNetworkTimings(*config_.network_metrics, context, error_type,
                                 connect_phase_error, ctx);
      }
      state->http_status_code = 0;
      state->server_reached =
          !IsProvenPreResponseError(error_type, connect_phase_error);
      state->RecordOnce(error_type, IsRetryableFailure(response.status()));
      return response;
    }
    if (!*response) {
      state->http_status_code = 0;
      state->server_reached = true;
      state->RecordOnce("OK", /*is_retryable_failure=*/false);
      return response;
    }

    if (config_.network_metrics) {
      RecordHttpNetworkTimings(*config_.network_metrics, context,
                               /*error_type=*/"",
                               /*connect_phase_error=*/false, ctx);
    }

    // For data-sending uploads (single-shot media/multipart POSTs and
    // resumable chunk PUTs), `fn()` sends the entire request body before
    // returning headers, so `headers_elapsed` includes upload transmission time
    // rather than pure post-flush TTFB. Skip upload-data TTFB until a
    // post-send timing hook is available; record TTFB for reads, metadata
    // requests, and resumable session-initiation POSTs
    // (`uploadType=resumable`). Because `start` is captured before `fn()`, any
    // synchronous credential token refresh performed inside the child client is
    // also included in `ttfb` and `http.client.request.duration` until a curl
    // timing hook is available.
    bool const is_resumable_init =
        method == "POST" &&
        HasQueryParameterValue(request, "uploadType", "resumable");
    bool const is_data_upload =
        has_request_body &&
        (state->url_template == kUploadTemplate || is_resumable_session) &&
        !is_resumable_init;
    if (config_.attempt_timing_metrics && !is_data_upload) {
      config_.attempt_timing_metrics->RecordHttpTtfb({operation, kCloudPath},
                                                     headers_elapsed, ctx);
    }

    rest_internal::HttpStatusCode const status_code = (*response)->StatusCode();
    state->raw_status_code = status_code;
    state->http_status_code = static_cast<std::int64_t>(status_code);
    state->initial_error_type = ComputeHttpStatusErrorType(
        method, status_code, state->url_template, "", is_resumable_session);
    state->initial_is_retryable =
        state->initial_error_type != "OK" &&
        IsRetryableFailure(rest_internal::AsStatus(status_code, ""));
    state->server_reached = state->initial_error_type == "OK" ||
                            HasStorageServerHeader((*response)->Headers());

    return std::unique_ptr<rest_internal::RestResponse>(
        std::make_unique<MetricsRestResponse>(*std::move(response),
                                              std::move(state)));
  }

  void RecordNetworkTimingsForResponse(
      rest_internal::RestContext const& context,
      opentelemetry::context::Context const& ctx,
      StatusOr<std::unique_ptr<rest_internal::RestResponse>> const& response)
      const {
    if (!config_.network_metrics) return;
    if (!response) {
      std::string const error_type = ComputeErrorType(response.status());
      bool const connect_phase_error =
          error_type == "CONNECTION_ERROR" &&
          IsConnectPhaseCurlError(response.status());
      RecordHttpNetworkTimings(*config_.network_metrics, context, error_type,
                               connect_phase_error, ctx);
      return;
    }
    if (*response) {
      RecordHttpNetworkTimings(*config_.network_metrics, context,
                               /*error_type=*/"",
                               /*connect_phase_error=*/false, ctx);
    }
  }

  StatusOr<std::unique_ptr<rest_internal::RestResponse>>
  FinishWithoutStandardMetrics(
      rest_internal::RestContext const& context,
      opentelemetry::context::Context const& ctx,
      std::unique_ptr<HttpAttemptState> state,
      StatusOr<std::unique_ptr<rest_internal::RestResponse>> response) const {
    RecordNetworkTimingsForResponse(context, ctx, response);
    if (!response || !*response) {
      state->RecordOnce("OK", /*is_retryable_failure=*/false);
      return response;
    }
    return std::unique_ptr<rest_internal::RestResponse>(
        std::make_unique<MetricsRestResponse>(*std::move(response),
                                              std::move(state)));
  }

  std::shared_ptr<rest_internal::RestClient> child_;
  RestAttemptMetricsConfig config_;
  std::shared_ptr<HttpRetryTracker> retry_tracker_;
};

}  // namespace

std::shared_ptr<rest_internal::RestClient> MakeMetricsRestClient(
    std::shared_ptr<rest_internal::RestClient> child,
    RestAttemptMetricsConfig config) {
  if (!child) return nullptr;
  if (!config.attempt_metrics && !config.attempt_timing_metrics &&
      !config.http_attempt_timing_metrics && !config.server_unreached_metrics &&
      !config.network_metrics && !config.debug_request_metrics) {
    return child;
  }
  return std::make_shared<MetricsRestClient>(std::move(child),
                                             std::move(config));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

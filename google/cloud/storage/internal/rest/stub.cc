// Copyright 2022 Google LLC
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

#include "google/cloud/internal/disable_deprecation_warnings.inc"
#include "google/cloud/storage/internal/rest/stub.h"
#include "google/cloud/storage/internal/bucket_access_control_parser.h"
#include "google/cloud/storage/internal/bucket_metadata_parser.h"
#include "google/cloud/storage/internal/bucket_requests.h"
#include "google/cloud/storage/internal/checksum_helpers.h"
#include "google/cloud/storage/internal/debug_request_metrics.h"
#include "google/cloud/storage/internal/generate_message_boundary.h"
#include "google/cloud/storage/internal/hmac_key_metadata_parser.h"
#include "google/cloud/storage/internal/notification_metadata_parser.h"
#include "google/cloud/storage/internal/object_access_control_parser.h"
#include "google/cloud/storage/internal/object_metadata_parser.h"
#include "google/cloud/storage/internal/object_read_streambuf.h"
#include "google/cloud/storage/internal/object_requests.h"
#include "google/cloud/storage/internal/rest/metrics_rest_client.h"
#include "google/cloud/storage/internal/rest/object_read_source.h"
#include "google/cloud/storage/internal/rest/request_builder.h"
#include "google/cloud/storage/internal/service_account_parser.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/common_options.h"
#include "google/cloud/internal/auth_header_error.h"
#include "google/cloud/internal/curl_wrappers.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/rest_encode_path.h"
#include "google/cloud/internal/rest_options.h"
#include "google/cloud/options.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/strip.h"
#include "absl/types/span.h"
#include <opentelemetry/context/runtime_context.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

namespace rest = google::cloud::rest_internal;
using ::google::cloud::internal::GetEnv;

namespace {

std::optional<google::cloud::internal::OptionsSpan>
MaybeResumableUploadSessionSpan(bool metrics_enabled, Options const& options) {
  if (!metrics_enabled ||
      google::cloud::internal::CurrentOptions()
          .get<storage_internal::ResumableUploadSessionRequestOption>()) {
    return std::nullopt;
  }
  return std::optional<google::cloud::internal::OptionsSpan>(
      std::in_place,
      Options(options)
          .set<storage_internal::ResumableUploadSessionRequestOption>(true));
}

template <typename... Pieces>
StatusOr<std::string> EncodeStoragePath(Pieces const&... pieces) {
  StatusOr<std::string> encoded = rest::EncodePath(pieces...);
  if (!encoded.ok()) return encoded;
  // `RestStub` uses relative paths without a leading '/' (recorded verbatim as
  // OpenTelemetry `url.full`).
  if (!encoded->empty() && encoded->front() == '/') encoded->erase(0, 1);
  return encoded;
}

template <typename... Pieces>
StatusOr<std::string> BucketPath(Options const& options,
                                 std::string_view bucket,
                                 Pieces const&... pieces) {
  return EncodeStoragePath("storage", options.get<TargetApiVersionOption>(),
                           "b", bucket, pieces...);
}

template <typename... Pieces>
StatusOr<std::string> ObjectPath(Options const& options,
                                 std::string_view bucket,
                                 std::string_view object,
                                 Pieces const&... pieces) {
  return BucketPath(options, bucket, "o",
                    rest::PathPiece::EncodeSlashes(object), pieces...);
}

StatusOr<std::string> UploadPath(Options const& options,
                                 std::string_view bucket) {
  return EncodeStoragePath("upload", "storage",
                           options.get<TargetApiVersionOption>(), "b", bucket,
                           "o");
}

template <typename... Pieces>
StatusOr<std::string> ProjectPath(Options const& options,
                                  std::string_view project_id,
                                  Pieces const&... pieces) {
  return EncodeStoragePath("storage", options.get<TargetApiVersionOption>(),
                           "projects", project_id, pieces...);
}

bool IsHttpError(rest::HttpStatusCode code) {
  return code >= rest::kMinNotSuccess;
}

template <typename ReturnType>
StatusOr<ReturnType> ParseFromRestResponse(
    StatusOr<std::unique_ptr<rest::RestResponse>> response,
    std::function<bool(rest::HttpStatusCode)> const& failure_predicate =
        IsHttpError) {
  if (!response.ok()) return std::move(response).status();
  if (failure_predicate((*response)->StatusCode())) {
    return rest::AsStatus(std::move(**response));
  }

  HttpResponse http_response{
      (*response)->StatusCode(), {}, (*response)->Headers()};
  auto payload = rest::ReadAll(std::move(**response).ExtractPayload());
  if (!payload.ok()) return std::move(payload).status();
  http_response.payload = std::move(*payload);
  return ReturnType::FromHttpResponse(http_response);
}

// The status for an HTTP 308 that is not the progress of an upload. It has the
// HTTP status code and no text from the response.
Status UnexpectedResumeIncomplete() {
  return rest::AsStatus(rest::HttpStatusCode::kResumeIncomplete, std::string{});
}

Status UnexpectedResumeIncomplete(std::uint64_t committed_size,
                                  UploadChunkRequest const& chunk) {
  return Status(StatusCode::kFailedPrecondition,
                absl::StrCat("Received HTTP status code: 308; committed size=",
                             committed_size, ", offset=", chunk.offset(),
                             ", payload size=", chunk.payload_size()),
                ErrorInfo{{}, {}, {{"http_status_code", "308"}}});
}

// Discards an accepted 308 body in small chunks so the connection can be reused
// without buffering the response in memory.
Status DrainPayload(std::unique_ptr<rest::HttpPayload> payload) {
  std::array<char, 4096> buffer;
  while (true) {
    StatusOr<std::size_t> n = payload->Read(absl::MakeSpan(buffer));
    if (!n.ok()) return std::move(n).status();
    if (*n == 0) return {};
  }
}

template <typename Parser>
auto CheckedFromString(StatusOr<std::unique_ptr<rest::RestResponse>> response)
    -> decltype(Parser::FromString(
        *(rest::ReadAll(std::move(**response).ExtractPayload())))) {
  if (!response.ok()) {
    return std::move(response).status();
  }
  if (IsHttpError(**response)) return rest::AsStatus(std::move(**response));
  auto payload = rest::ReadAll(std::move(**response).ExtractPayload());
  if (!payload.ok()) return std::move(payload).status();
  return Parser::FromString(*payload);
}

StatusOr<EmptyResponse> ReturnEmptyResponse(
    StatusOr<std::unique_ptr<rest::RestResponse>> response,
    std::function<bool(rest::HttpStatusCode)> const& failure_predicate =
        IsHttpError) {
  if (!response.ok()) {
    return std::move(response).status();
  }
  if (failure_predicate((*response)->StatusCode())) {
    return rest::AsStatus(std::move(**response));
  }
  return EmptyResponse{};
}

template <typename ReturnType>
StatusOr<ReturnType> CreateFromJson(
    StatusOr<std::unique_ptr<rest::RestResponse>> response) {
  if (!response.ok()) return std::move(response).status();
  if (IsHttpError(**response)) return rest::AsStatus(std::move(**response));
  auto payload = rest::ReadAll(std::move(**response).ExtractPayload());
  if (!payload.ok()) return std::move(payload).status();
  return ReturnType::CreateFromJson(*payload);
}

void AddCustomHeaders(Options const& options, RestRequestBuilder& builder) {
  if (!options.has<CustomHeadersOption>()) return;
  for (auto const& h : options.get<CustomHeadersOption>()) {
    builder.AddHeader(h.first, h.second);
  }
}

Status AddHeaders(Options const& options, RestRequestBuilder& builder) {
  AddCustomHeaders(options, builder);
  return {};
}

Status ValidateContentType(std::string_view content_type) {
  for (char ch : content_type) {
    auto const byte = static_cast<unsigned char>(ch);
    if ((byte < 0x20 && byte != '\t') || byte == 0x7F) {
      return google::cloud::internal::InvalidArgumentError(
          "Content-Type must not contain control characters other than tab",
          GCP_ERROR_INFO());
    }
  }
  return {};
}

std::optional<std::string> GetEmulator() {
  auto emulator = GetEnv("CLOUD_STORAGE_EMULATOR_ENDPOINT");
  if (emulator) return emulator;
  return GetEnv("CLOUD_STORAGE_TESTBENCH_ENDPOINT");
}

std::string RestEndpoint(Options const& options) {
  return GetEmulator().value_or(options.get<RestEndpointOption>());
}

std::string IamEndpoint(Options const& options) {
  auto emulator = GetEmulator();
  if (emulator) return *emulator + "/iamapi";
  return options.get<IamEndpointOption>();
}

Options WithoutHttpLogging(Options options) {
  if (options.has<LoggingComponentsOption>()) {
    options.lookup<LoggingComponentsOption>().erase("http");
  }
  return options;
}

std::optional<std::uint16_t> ParsePort(std::string_view port_str) {
  if (port_str.empty()) return std::nullopt;
  std::uint32_t value = 0;
  for (char const ch : port_str) {
    if (ch < '0' || ch > '9') return std::nullopt;
    value = value * 10 + static_cast<std::uint32_t>(ch - '0');
    if (value > 65535) return std::nullopt;
  }
  if (value == 0) return std::nullopt;
  return static_cast<std::uint16_t>(value);
}

struct ParsedScheme {
  std::string_view scheme;
  std::uint16_t default_port = 0;
  std::string_view rest;
};

struct ParsedHostPort {
  std::string_view host;
  std::uint16_t port = 0;
};

std::optional<ParsedScheme> ParseSchemeAndRest(std::string_view url) {
  if (absl::StartsWithIgnoreCase(url, "https://")) {
    return ParsedScheme{"https", 443, url.substr(8)};
  }
  if (absl::StartsWithIgnoreCase(url, "http://")) {
    return ParsedScheme{"http", 80, url.substr(7)};
  }
  return std::nullopt;
}

bool HasInvalidAuthorityChars(std::string_view authority) {
  return std::any_of(authority.begin(), authority.end(), [](unsigned char ch) {
    return ch <= 0x20 || ch == 0x7f || ch == '@' || ch == '\\';
  });
}

std::optional<ParsedHostPort> ParseBracketedAuthority(
    std::string_view authority, std::uint16_t default_port) {
  std::size_t const close_bracket = authority.find(']');
  if (close_bracket == std::string_view::npos || close_bracket <= 1) {
    return std::nullopt;
  }
  std::string_view const host = authority.substr(0, close_bracket + 1);
  if (absl::StrContains(host.substr(1, host.size() - 2), '[')) {
    return std::nullopt;
  }
  std::string_view const suffix = authority.substr(close_bracket + 1);
  if (suffix.empty()) return ParsedHostPort{host, default_port};
  if (suffix.front() != ':') return std::nullopt;
  std::optional<std::uint16_t> port = ParsePort(suffix.substr(1));
  if (!port) return std::nullopt;
  return ParsedHostPort{host, *port};
}

std::optional<ParsedHostPort> ParseUnbracketedAuthority(
    std::string_view authority, std::uint16_t default_port) {
  if (absl::StrContains(authority, '[') || absl::StrContains(authority, ']')) {
    return std::nullopt;
  }
  std::size_t const colon = authority.find(':');
  std::string_view const host =
      colon == std::string_view::npos ? authority : authority.substr(0, colon);
  if (host.empty()) return std::nullopt;
  if (colon == std::string_view::npos) {
    return ParsedHostPort{host, default_port};
  }
  std::optional<std::uint16_t> port = ParsePort(authority.substr(colon + 1));
  if (!port) return std::nullopt;
  return ParsedHostPort{host, *port};
}

// Parses an http:// or https:// URL into its normalized "scheme://host:port"
// origin string.
std::optional<std::string> ParseOrigin(std::string_view url) {
  std::optional<ParsedScheme> parsed_scheme = ParseSchemeAndRest(url);
  if (!parsed_scheme) return std::nullopt;

  std::size_t const authority_end = parsed_scheme->rest.find_first_of("/?#");
  std::string_view const authority =
      parsed_scheme->rest.substr(0, authority_end);
  if (authority.empty() || HasInvalidAuthorityChars(authority)) {
    return std::nullopt;
  }

  std::optional<ParsedHostPort> host_port =
      authority.front() == '['
          ? ParseBracketedAuthority(authority, parsed_scheme->default_port)
          : ParseUnbracketedAuthority(authority, parsed_scheme->default_port);
  if (!host_port) return std::nullopt;

  return absl::StrCat(parsed_scheme->scheme, "://",
                      absl::AsciiStrToLower(host_port->host), ":",
                      host_port->port);
}

// Treats a non-empty endpoint without a scheme (e.g. "localhost:9000") as
// http://, matching libcurl's default for scheme-less URLs.
std::optional<std::string> ParseEndpointOrigin(std::string_view endpoint) {
  if (endpoint.empty()) return std::nullopt;
  std::size_t const scheme_sep = endpoint.find("://");
  std::size_t const delim = endpoint.find_first_of("/?#");
  if (scheme_sep != std::string_view::npos && scheme_sep < delim) {
    return ParseOrigin(endpoint);
  }
  return ParseOrigin(absl::StrCat("http://", endpoint));
}

bool HasLineBreakOrNul(std::string_view url) {
  return std::any_of(url.begin(), url.end(), [](unsigned char ch) {
    return ch == '\r' || ch == '\n' || ch == '\0';
  });
}

std::string EffectiveStorageAuthority(Options const& options) {
  Options const resolved_options = RestStub::ResolveStorageAuthority(options);
  if (resolved_options.has<AuthorityOption>()) {
    return resolved_options.get<AuthorityOption>();
  }
  return {};
}

std::vector<std::string> ComputeAllowedUploadOrigins(Options const& options) {
  std::optional<std::string> endpoint_origin =
      ParseEndpointOrigin(RestEndpoint(options));
  if (!endpoint_origin) return {};

  std::vector<std::string> origins;
  origins.push_back(std::move(*endpoint_origin));

  std::string const authority = EffectiveStorageAuthority(options);
  if (authority.empty()) return origins;

  std::string_view const scheme =
      absl::StartsWith(origins.front(), "https://") ? "https" : "http";
  std::optional<std::string> authority_origin =
      ParseOrigin(absl::StrCat(scheme, "://", authority));
  if (authority_origin && *authority_origin != origins.front()) {
    origins.push_back(std::move(*authority_origin));
  }
  return origins;
}

// Note: `CurlRestClient` maps `CURLE_OPERATION_TIMEDOUT` (both low-speed stall
// timeouts and connect timeouts) as well as pre-request credential refresh
// timeouts to `StatusCode::kDeadlineExceeded` without structured metadata
// separating them, so any `kDeadlineExceeded` returned by `RestClient` is
// attributed to the configured stall timeout when positive.
void MaybeRecordHttpStall(
    std::shared_ptr<storage_internal::DebugRequestMetrics> const& debug_metrics,
    Status const& status, std::chrono::seconds stall_timeout,
    std::string_view operation, std::string_view rpc_method) {
  if (!debug_metrics || status.code() != StatusCode::kDeadlineExceeded ||
      stall_timeout <= std::chrono::seconds::zero()) {
    return;
  }
  debug_metrics->RecordHttpStallDuration(
      {operation, rpc_method, "cloudpath"}, stall_timeout,
      opentelemetry::context::RuntimeContext::GetCurrent());
}

}  // namespace

// Validates that an absolute resumable upload session URL matches the
// precomputed REST endpoint origin (or resolved storage authority with matching
// scheme). Relative session paths are permitted.
Status RestStub::ValidateUploadSessionUrl(
    std::string_view upload_session_url) const {
  if (HasLineBreakOrNul(upload_session_url)) {
    return google::cloud::internal::InvalidArgumentError(
        "upload session URL contains invalid line break or NUL characters",
        GCP_ERROR_INFO());
  }
  if (absl::StartsWith(upload_session_url, "//")) {
    return google::cloud::internal::InvalidArgumentError(
        "upload session URL must not use a protocol-relative authority",
        GCP_ERROR_INFO());
  }
  if (!ParseSchemeAndRest(upload_session_url)) {
    std::size_t const scheme_sep = upload_session_url.find("://");
    std::size_t const delim = upload_session_url.find_first_of("/?#");
    if (scheme_sep != std::string_view::npos && scheme_sep < delim) {
      return google::cloud::internal::InvalidArgumentError(
          "upload session URL uses an unsupported scheme", GCP_ERROR_INFO());
    }
    return Status{};
  }

  std::optional<std::string> session_origin = ParseOrigin(upload_session_url);
  if (!session_origin) {
    return google::cloud::internal::InvalidArgumentError(
        "malformed upload session URL", GCP_ERROR_INFO());
  }

  if (allowed_upload_origins_.empty()) {
    return google::cloud::internal::InvalidArgumentError(
        "upload session URL cannot be validated without a valid REST endpoint",
        GCP_ERROR_INFO());
  }
  if (std::find(allowed_upload_origins_.begin(), allowed_upload_origins_.end(),
                *session_origin) != allowed_upload_origins_.end()) {
    return Status{};
  }

  return google::cloud::internal::InvalidArgumentError(
      "upload session URL origin does not match configured endpoint",
      GCP_ERROR_INFO());
}

// An HTTP 308 reply to a resumable upload request reports how many bytes the
// service has committed. The upload always continues on the session URL, so
// the reply is progress only when it is consistent with that session and, for
// a request that sent data, with the bytes in that request.
StatusOr<QueryResumableUploadResponse> RestStub::ParseUploadResponse(
    StatusOr<std::unique_ptr<rest::RestResponse>> response,
    UploadChunkRequest const* chunk) const {
  if (!response.ok() ||
      (*response)->StatusCode() != rest::HttpStatusCode::kResumeIncomplete) {
    return ParseFromRestResponse<QueryResumableUploadResponse>(
        std::move(response));
  }

  std::multimap<std::string, std::string> headers = (*response)->Headers();
  bool has_location = false;
  for (auto const& [name, value] : headers) {
    if (name != "location") continue;
    has_location = true;
    // Return without reading the payload: a reply that points away from the
    // session is not a result of this upload.
    if (!ValidateUploadSessionUrl(value).ok()) {
      return UnexpectedResumeIncomplete();
    }
  }

  // The request that finalizes an upload has no data left to send, so it
  // either completes the upload or fails, regardless of Range or payload.
  if (chunk != nullptr && chunk->last_chunk() && chunk->payload_size() == 0) {
    return UnexpectedResumeIncomplete();
  }

  // HTTP 308 replies carry progress in headers only. Validate them before
  // reading the payload so a body read error does not turn a rejected 308 into
  // a retryable error.
  StatusOr<QueryResumableUploadResponse> result =
      QueryResumableUploadResponse::FromHttpResponse(
          HttpResponse{rest::HttpStatusCode::kResumeIncomplete, std::string{},
                       std::move(headers)});
  if (!result.ok()) return result;

  // Without a `Range` nothing is known to be committed. A final chunk needs
  // progress or metadata, and a `Location` header without `Range` is not
  // evidence of upload progress even on an allowed origin.
  if (chunk != nullptr && !result->committed_size.has_value() &&
      (chunk->last_chunk() || has_location)) {
    return UnexpectedResumeIncomplete();
  }
  // A request that sent data must move the committed size past its offset and
  // within the uploaded bytes; a non-final empty request can only confirm its
  // offset.
  if (chunk != nullptr && result->committed_size.has_value()) {
    bool const out_of_range =
        chunk->payload_size() == 0
            ? *result->committed_size != chunk->offset()
            : (*result->committed_size <= chunk->offset() ||
               *result->committed_size - chunk->offset() >
                   chunk->payload_size());
    if (out_of_range) {
      return UnexpectedResumeIncomplete(*result->committed_size, *chunk);
    }
  }

  // Drain the body on accepted 308 replies so pooled connections can be reused.
  Status drained = DrainPayload(std::move(**response).ExtractPayload());
  if (!drained.ok()) return drained;
  return result;
}

RestStub::RestStub(Options options)
    : options_(std::move(options)),
      storage_rest_client_(rest::MakePooledRestClient(
          RestEndpoint(options_), ResolveStorageAuthority(options_))),
      iam_rest_client_(rest::MakePooledRestClient(
          IamEndpoint(options_), MakeIamRestClientOptions(options_))),
      allowed_upload_origins_(ComputeAllowedUploadOrigins(options_)) {
  rest_internal::CurlInitializeOnce(options_);
}

RestStub::RestStub(
    Options options,
    std::shared_ptr<google::cloud::rest_internal::RestClient>
        storage_rest_client,
    std::shared_ptr<google::cloud::rest_internal::RestClient> iam_rest_client)
    : RestStub(std::move(options), std::move(storage_rest_client),
               std::move(iam_rest_client), nullptr) {}

RestStub::RestStub(
    Options options,
    std::shared_ptr<google::cloud::rest_internal::RestClient>
        storage_rest_client,
    std::shared_ptr<google::cloud::rest_internal::RestClient> iam_rest_client,
    std::shared_ptr<storage_internal::DebugRequestMetrics> debug_metrics)
    : options_(std::move(options)),
      storage_rest_client_(std::move(storage_rest_client)),
      iam_rest_client_(std::move(iam_rest_client)),
      allowed_upload_origins_(ComputeAllowedUploadOrigins(options_)),
      debug_metrics_(std::move(debug_metrics)) {
  rest_internal::CurlInitializeOnce(options_);
}

Options RestStub::ResolveStorageAuthority(Options const& options) {
  auto endpoint = RestEndpoint(options);
  if (options.has<AuthorityOption>() ||
      !absl::StrContains(endpoint, "googleapis.com")) {
    return options;
  }
  return Options(options).set<AuthorityOption>("storage.googleapis.com");
}

Options RestStub::ResolveIamAuthority(Options const& options) {
  auto endpoint = IamEndpoint(options);
  if (options.has<AuthorityOption>() ||
      !absl::StrContains(endpoint, "googleapis.com")) {
    return options;
  }
  return Options(options).set<AuthorityOption>("iamcredentials.googleapis.com");
}

Options RestStub::MakeIamRestClientOptions(Options const& options) {
  return WithoutHttpLogging(ResolveIamAuthority(options));
}

std::string RestStub::ResolveRestEndpoint(Options const& options) {
  return RestEndpoint(options);
}

std::string RestStub::ResolveIamEndpoint(Options const& options) {
  return IamEndpoint(options);
}

Options RestStub::options() const { return options_; }

StatusOr<ListBucketsResponse> RestStub::ListBuckets(
    rest_internal::RestContext& context, Options const& options,
    ListBucketsRequest const& request) {
  StatusOr<std::string> path =
      EncodeStoragePath("storage", options.get<TargetApiVersionOption>(), "b");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddQueryParameter("project", request.project_id());
  if (!request.page_token().empty()) {
    builder.AddQueryParameter("pageToken", request.page_token());
  }
  builder.AddQueryParameter(
      "returnPartialSuccess",
      (request.return_partial_success() ? "true" : "false"));
  return ParseFromRestResponse<ListBucketsResponse>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<BucketMetadata> RestStub::CreateBucket(
    rest_internal::RestContext& context, Options const& options,
    CreateBucketRequest const& request) {
  StatusOr<std::string> path =
      EncodeStoragePath("storage", options.get<TargetApiVersionOption>(), "b");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddQueryParameter("project", request.project_id());
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.json_payload();
  auto response = CheckedFromString<BucketMetadataParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(payload)}));
  // GCS returns a 409 when buckets already exist:
  //     https://cloud.google.com/storage/docs/json_api/v1/status-codes#409-conflict
  // This seems to be the only case where kAlreadyExists is a better match
  // for 409 than kAborted.
  if (!response && response.status().code() == StatusCode::kAborted) {
    return google::cloud::internal::AlreadyExistsError(
        response.status().message(), response.status().error_info());
  }
  return response;
}

StatusOr<BucketMetadata> RestStub::GetBucketMetadata(
    rest_internal::RestContext& context, Options const& options,
    GetBucketMetadataRequest const& request) {
  StatusOr<std::string> path = BucketPath(options, request.bucket_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CheckedFromString<BucketMetadataParser>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<EmptyResponse> RestStub::DeleteBucket(
    rest_internal::RestContext& context, Options const& options,
    DeleteBucketRequest const& request) {
  StatusOr<std::string> path = BucketPath(options, request.bucket_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ReturnEmptyResponse(
      storage_rest_client_->Delete(context, std::move(builder).BuildRequest()));
}

StatusOr<BucketMetadata> RestStub::UpdateBucket(
    rest_internal::RestContext& context, Options const& options,
    UpdateBucketRequest const& request) {
  StatusOr<std::string> path = BucketPath(options, request.metadata().name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.json_payload();
  return CheckedFromString<BucketMetadataParser>(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(),
                                {absl::MakeConstSpan(payload)}));
}

StatusOr<BucketMetadata> RestStub::PatchBucket(
    rest_internal::RestContext& context, Options const& options,
    PatchBucketRequest const& request) {
  StatusOr<std::string> path = BucketPath(options, request.bucket());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.payload();
  return CheckedFromString<BucketMetadataParser>(
      storage_rest_client_->Patch(context, std::move(builder).BuildRequest(),
                                  {absl::MakeConstSpan(payload)}));
}

StatusOr<NativeIamPolicy> RestStub::GetNativeBucketIamPolicy(
    rest_internal::RestContext& context, Options const& options,
    GetBucketIamPolicyRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "iam");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CreateFromJson<NativeIamPolicy>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<NativeIamPolicy> RestStub::SetNativeBucketIamPolicy(
    rest_internal::RestContext& context, Options const& options,
    SetNativeBucketIamPolicyRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "iam");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto const& payload = request.json_payload();
  return CreateFromJson<NativeIamPolicy>(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(),
                                {absl::MakeConstSpan(payload)}));
}

StatusOr<TestBucketIamPermissionsResponse> RestStub::TestBucketIamPermissions(
    rest_internal::RestContext& context, Options const& options,
    TestBucketIamPermissionsRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "iam", "testPermissions");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  for (auto const& p : request.permissions()) {
    builder.AddQueryParameter("permissions", p);
  }
  request.AddOptionsToHttpRequest(builder);
  return ParseFromRestResponse<TestBucketIamPermissionsResponse>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<BucketMetadata> RestStub::LockBucketRetentionPolicy(
    rest_internal::RestContext& context, Options const& options,
    LockBucketRetentionPolicyRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "lockRetentionPolicy");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  builder.AddOption(IfMetagenerationMatch(request.metageneration()));
  return CheckedFromString<BucketMetadataParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(std::string{})}));
}

std::string RestStub::MakeBoundary() {
  std::unique_lock<std::mutex> lk(mu_);
  return GenerateMessageBoundaryCandidate(generator_);
}

StatusOr<ObjectMetadata> RestStub::InsertObjectMediaMultipart(
    rest_internal::RestContext& context, Options const& options,
    InsertObjectMediaRequest const& request) {
  StatusOr<std::string> path = UploadPath(options, request.bucket_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;

  nlohmann::json metadata = nlohmann::json::object();
  if (request.HasOption<WithObjectMetadata>()) {
    metadata = ObjectMetadataJsonForInsert(
        request.GetOption<WithObjectMetadata>().value());
  }

  std::string content_type = "application/octet-stream";
  if (request.HasOption<ContentType>()) {
    content_type = request.GetOption<ContentType>().value();
  } else if (auto const it = metadata.find("contentType");
             it != metadata.end() && it->is_string()) {
    content_type = it->get<std::string>();
  }
  Status status = ValidateContentType(content_type);
  if (!status.ok()) return status;

  AddOptionsWithSkip<RestRequestBuilder, ContentType> no_content_type{builder};
  request.ForEachOption(no_content_type);

  if (request.HasOption<UserIp>()) {
    builder.AddQueryParameter(UserIp::name(),
                              request.GetOption<UserIp>().value());
  }

  // 2. create a random separator which is unlikely to exist in the payload.
  auto const boundary = MakeBoundary();
  builder.AddHeader("content-type", "multipart/related; boundary=" + boundary);
  builder.AddQueryParameter("uploadType", "multipart");
  builder.AddQueryParameter("name", request.object_name());

  // 3. Use a std::ostringstream to compute the full payload because computing
  // the size upfront is more complicated than it is worth.
  std::ostringstream writer;

  auto const settings =
      storage::internal::GetUploadChecksumSettings(request, options);
  auto disable_md5 = storage::DisableMD5Hash(settings.md5);
  auto disable_crc32c = storage::DisableCrc32cChecksum(settings.crc32c);
  auto hash_function = storage::internal::CreateHashFunction(
      request.GetOption<storage::Crc32cChecksumValue>(), disable_crc32c,
      request.GetOption<storage::MD5HashValue>(), disable_md5);

  hash_function->Update(/*offset=*/0, request.payload());
  auto hashes = hash_function->Finish();
  if (!hashes.crc32c.empty()) metadata["crc32c"] = hashes.crc32c;
  if (!hashes.md5.empty()) metadata["md5Hash"] = hashes.md5;

  std::string crlf = "\r\n";
  std::string marker = "--" + boundary;

  // 4. Format the first part, including the separators and the headers.
  writer << marker << crlf << "content-type: application/json; charset=UTF-8"
         << crlf << crlf << metadata.dump() << crlf << marker << crlf;

  // 5. Format the second part, which includes all the contents and a final
  //    separator.
  writer << "content-type: " << content_type << crlf;

  writer << crlf;
  auto header = std::move(writer).str();
  auto trailer = crlf + marker + "--" + crlf;

  // 6. Return the results as usual.
  StatusOr<ObjectMetadata> result =
      CheckedFromString<ObjectMetadataParser>(storage_rest_client_->Post(
          context, std::move(builder).BuildRequest(),
          {absl::MakeConstSpan(header), absl::MakeConstSpan(request.payload()),
           absl::MakeConstSpan(trailer)}));
  if (!result.ok()) {
    MaybeRecordHttpStall(debug_metrics_, result.status(),
                         options.get<rest::TransferStallTimeoutOption>(),
                         "WriteObject",
                         "google.storage.v2.Storage/WriteObject");
  }
  return result;
}

StatusOr<ObjectMetadata> RestStub::InsertObjectMediaSimple(
    rest_internal::RestContext& context, Options const& options,
    InsertObjectMediaRequest const& request) {
  StatusOr<std::string> path = UploadPath(options, request.bucket_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  if (request.HasOption<ContentType>()) {
    Status status =
        ValidateContentType(request.GetOption<ContentType>().value());
    if (!status.ok()) return status;
  }
  request.AddOptionsToHttpRequest(builder);
  if (request.HasOption<UserIp>()) {
    builder.AddQueryParameter(UserIp::name(),
                              request.GetOption<UserIp>().value());
  }

  // Set the content type to a sensible value, the application can override this
  // in the options for the request.
  if (!request.HasOption<ContentType>()) {
    builder.AddHeader("Content-Type", "application/octet-stream");
  }
  builder.AddQueryParameter("uploadType", "media");
  builder.AddQueryParameter("name", request.object_name());
  StatusOr<ObjectMetadata> result = CheckedFromString<ObjectMetadataParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(request.payload())}));
  if (!result.ok()) {
    MaybeRecordHttpStall(debug_metrics_, result.status(),
                         options.get<rest::TransferStallTimeoutOption>(),
                         "WriteObject",
                         "google.storage.v2.Storage/WriteObject");
  }
  return result;
}

StatusOr<ObjectMetadata> RestStub::InsertObjectMedia(
    rest_internal::RestContext& context, Options const& options,
    InsertObjectMediaRequest const& request) {
  // If the object metadata is specified, then we need to do a multipart upload.
  if (request.HasOption<WithObjectMetadata>()) {
    return InsertObjectMediaMultipart(context, options, request);
  }

  // If the application has set an explicit hash value, or if it requires
  // computing the MD5 hash or CRC32C checksum, we need to use multipart
  // uploads.
  auto const settings =
      storage::internal::GetUploadChecksumSettings(request, options);
  if (!settings.md5 || !settings.crc32c || request.HasOption<MD5HashValue>() ||
      request.HasOption<Crc32cChecksumValue>() ||
      options.has<PrecomputedChecksumsOption>()) {
    return InsertObjectMediaMultipart(context, options, request);
  }

  // Otherwise do a simple upload.
  return InsertObjectMediaSimple(context, options, request);
}

StatusOr<ObjectMetadata> RestStub::CopyObject(
    rest_internal::RestContext& context, Options const& options,
    CopyObjectRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.source_bucket(), request.source_object(),
                 "copyTo", "b", request.destination_bucket(), "o",
                 rest::PathPiece::EncodeSlashes(request.destination_object()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  std::string json_payload("{}");
  if (request.HasOption<WithObjectMetadata>()) {
    json_payload = ObjectMetadataJsonForCopy(
                       request.GetOption<WithObjectMetadata>().value())
                       .dump();
  }

  return CheckedFromString<ObjectMetadataParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(json_payload)}));
}

StatusOr<ObjectMetadata> RestStub::GetObjectMetadata(
    rest_internal::RestContext& context, Options const& options,
    GetObjectMetadataRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CheckedFromString<ObjectMetadataParser>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<std::unique_ptr<ObjectReadSource>> RestStub::ReadObject(
    rest_internal::RestContext& context, Options const& options,
    ReadObjectRangeRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);

  builder.AddQueryParameter("alt", "media");
  Status status = storage::internal::ValidateReadLast(request);
  if (!status.ok()) return status;
  // We should not guess the intent in this case.
  if (request.HasOption<storage::ReadLast>() &&
      request.HasOption<storage::ReadRange>()) {
    return google::cloud::internal::InvalidArgumentError(
        "Cannot use ReadLast() and ReadRange() at the same time",
        GCP_ERROR_INFO());
  }
  // We should not guess the intent in this case.
  if (request.HasOption<storage::ReadLast>() &&
      request.HasOption<storage::ReadFromOffset>()) {
    return google::cloud::internal::InvalidArgumentError(
        "Cannot use ReadLast() and ReadFromOffset() at the same time",
        GCP_ERROR_INFO());
  }
  if (request.RequiresRangeHeader()) {
    builder.AddHeader("Range", request.RangeHeaderValue());
  }
  if (request.RequiresNoCache()) {
    builder.AddHeader("Cache-Control", "no-transform");
  }

  std::chrono::seconds const timeout =
      options.get<rest::DownloadStallTimeoutOption>();
  auto response =
      storage_rest_client_->Get(context, std::move(builder).BuildRequest());
  if (!response.ok()) {
    MaybeRecordHttpStall(debug_metrics_, response.status(), timeout,
                         "ReadObject", "google.storage.v2.Storage/ReadObject");
    return response.status();
  }
  if (IsHttpError(**response)) return rest::AsStatus(std::move(**response));
  std::function<void()> on_stall;
  if (debug_metrics_ && timeout > std::chrono::seconds::zero()) {
    on_stall = [metrics = debug_metrics_, timeout,
                otel_ctx =
                    opentelemetry::context::RuntimeContext::GetCurrent()]() {
      metrics->RecordHttpStallDuration(
          {"ReadObject", "google.storage.v2.Storage/ReadObject", "cloudpath"},
          timeout, otel_ctx);
    };
  }
  return std::unique_ptr<ObjectReadSource>(
      std::make_unique<RestObjectReadSource>(*std::move(response),
                                             std::move(on_stall)));
}

StatusOr<ListObjectsResponse> RestStub::ListObjects(
    rest_internal::RestContext& context, Options const& options,
    ListObjectsRequest const& request) {
  StatusOr<std::string> path = BucketPath(options, request.bucket_name(), "o");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddQueryParameter("pageToken", request.page_token());
  return ParseFromRestResponse<ListObjectsResponse>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<EmptyResponse> RestStub::DeleteObject(
    rest_internal::RestContext& context, Options const& options,
    DeleteObjectRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ReturnEmptyResponse(
      storage_rest_client_->Delete(context, std::move(builder).BuildRequest()));
}

StatusOr<ObjectMetadata> RestStub::UpdateObject(
    rest_internal::RestContext& context, Options const& options,
    UpdateObjectRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.json_payload();
  return CheckedFromString<ObjectMetadataParser>(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(),
                                {absl::MakeConstSpan(payload)}));
}

StatusOr<ObjectMetadata> RestStub::MoveObject(
    rest_internal::RestContext& context, Options const& options,
    MoveObjectRequest const& request) {
  StatusOr<std::string> path = ObjectPath(
      options, request.bucket_name(), request.source_object_name(), "moveTo",
      "o", rest::PathPiece::EncodeSlashes(request.destination_object_name()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  std::string json_payload("{}");

  return CheckedFromString<ObjectMetadataParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(json_payload)}));
}

StatusOr<ObjectMetadata> RestStub::PatchObject(
    rest_internal::RestContext& context, Options const& options,
    PatchObjectRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.payload();
  return CheckedFromString<ObjectMetadataParser>(
      storage_rest_client_->Patch(context, std::move(builder).BuildRequest(),
                                  {absl::MakeConstSpan(payload)}));
}

StatusOr<ObjectMetadata> RestStub::ComposeObject(
    rest_internal::RestContext& context, Options const& options,
    ComposeObjectRequest const& request) {
  StatusOr<std::string> path = ObjectPath(options, request.bucket_name(),
                                          request.object_name(), "compose");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.JsonPayload();
  return CheckedFromString<ObjectMetadataParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(payload)}));
}

StatusOr<RewriteObjectResponse> RestStub::RewriteObject(
    rest_internal::RestContext& context, Options const& options,
    RewriteObjectRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.source_bucket(), request.source_object(),
                 "rewriteTo", "b", request.destination_bucket(), "o",
                 rest::PathPiece::EncodeSlashes(request.destination_object()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  if (!request.rewrite_token().empty()) {
    builder.AddQueryParameter("rewriteToken", request.rewrite_token());
  }
  builder.AddHeader("Content-Type", "application/json");
  std::string json_payload("{}");
  if (request.HasOption<WithObjectMetadata>()) {
    json_payload = ObjectMetadataJsonForRewrite(
                       request.GetOption<WithObjectMetadata>().value())
                       .dump();
  }

  return ParseFromRestResponse<RewriteObjectResponse>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(json_payload)}));
}

StatusOr<ObjectMetadata> RestStub::RestoreObject(
    rest_internal::RestContext& context, Options const& options,
    RestoreObjectRequest const& request) {
  StatusOr<std::string> path = ObjectPath(options, request.bucket_name(),
                                          request.object_name(), "restore");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  builder.AddQueryParameter("generation", std::to_string(request.generation()));
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  std::string json_payload("{}");

  return CheckedFromString<ObjectMetadataParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(json_payload)}));
}

StatusOr<CreateResumableUploadResponse> RestStub::CreateResumableUpload(
    rest_internal::RestContext& context, Options const& options,
    ResumableUploadRequest const& request) {
  StatusOr<std::string> path = UploadPath(options, request.bucket_name());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;

  AddOptionsWithSkip<RestRequestBuilder, ContentType> no_content_type{builder};
  request.ForEachOption(no_content_type);
  builder.AddQueryParameter("uploadType", "resumable");
  builder.AddHeader("Content-Type", "application/json; charset=UTF-8");
  nlohmann::json resource;
  if (request.HasOption<WithObjectMetadata>()) {
    resource = ObjectMetadataJsonForInsert(
        request.GetOption<WithObjectMetadata>().value());
  }
  if (request.HasOption<ContentEncoding>()) {
    resource["contentEncoding"] = request.GetOption<ContentEncoding>().value();
  }
  if (request.HasOption<ContentType>()) {
    resource["contentType"] = request.GetOption<ContentType>().value();
  }
  if (request.HasOption<Crc32cChecksumValue>()) {
    resource["crc32c"] = request.GetOption<Crc32cChecksumValue>().value();
  }
  if (request.HasOption<MD5HashValue>()) {
    resource["md5Hash"] = request.GetOption<MD5HashValue>().value();
  }

  if (options.has<PrecomputedChecksumsOption>()) {
    auto const& checksums = options.get<PrecomputedChecksumsOption>();
    if (!request.HasOption<Crc32cChecksumValue>() &&
        !checksums.crc32c.empty()) {
      resource["crc32c"] = checksums.crc32c;
    }
    if (!request.HasOption<MD5HashValue>() && !checksums.md5.empty()) {
      resource["md5Hash"] = checksums.md5;
    }
  }

  if (resource.empty()) {
    builder.AddQueryParameter("name", request.object_name());
  } else {
    resource["name"] = request.object_name();
  }

  std::string request_payload;
  if (!resource.empty()) request_payload = resource.dump();

  StatusOr<CreateResumableUploadResponse> response =
      ParseFromRestResponse<CreateResumableUploadResponse>(
          storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                     {absl::MakeConstSpan(request_payload)}));
  if (!response.ok()) {
    MaybeRecordHttpStall(debug_metrics_, response.status(),
                         options.get<rest::TransferStallTimeoutOption>(),
                         "WriteObject",
                         "google.storage.v2.Storage/StartResumableWrite");
    return response;
  }
  Status valid = ValidateUploadSessionUrl(response->upload_id);
  if (!valid.ok()) {
    return google::cloud::internal::UnknownError(
        absl::StrCat(
            "invalid Location header in CreateResumableUpload response: ",
            valid.message()),
        GCP_ERROR_INFO());
  }
  return response;
}

StatusOr<QueryResumableUploadResponse> RestStub::QueryResumableUpload(
    rest_internal::RestContext& context, Options const& options,
    QueryResumableUploadRequest const& request) {
  Status valid = ValidateUploadSessionUrl(request.upload_session_url());
  if (!valid.ok()) return valid;
  RestRequestBuilder builder(request.upload_session_url());
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Range", "bytes */*");
  builder.AddHeader("Content-Type", "application/octet-stream");

  std::optional<google::cloud::internal::OptionsSpan> const session_span =
      MaybeResumableUploadSessionSpan(
          options_.get<storage_experimental::EnableOTelMetricsOption>(),
          options);
  StatusOr<QueryResumableUploadResponse> result = ParseUploadResponse(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(), {}),
      nullptr);
  if (!result.ok()) {
    MaybeRecordHttpStall(debug_metrics_, result.status(),
                         options.get<rest::TransferStallTimeoutOption>(),
                         "WriteObject",
                         "google.storage.v2.Storage/QueryWriteStatus");
  }
  return result;
}

StatusOr<EmptyResponse> RestStub::DeleteResumableUpload(
    rest_internal::RestContext& context, Options const& options,
    DeleteResumableUploadRequest const& request) {
  Status valid = ValidateUploadSessionUrl(request.upload_session_url());
  if (!valid.ok()) return valid;
  RestRequestBuilder builder(request.upload_session_url());
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);

  auto failure_predicate = [](rest::HttpStatusCode code) {
    return (code != rest::HttpStatusCode::kClientClosedRequest &&
            code >= rest::HttpStatusCode::kMinNotSuccess);
  };

  std::optional<google::cloud::internal::OptionsSpan> const session_span =
      MaybeResumableUploadSessionSpan(
          options_.get<storage_experimental::EnableOTelMetricsOption>(),
          options);
  return ReturnEmptyResponse(
      storage_rest_client_->Delete(context, std::move(builder).BuildRequest()),
      failure_predicate);
}

StatusOr<QueryResumableUploadResponse> RestStub::UploadChunk(
    rest_internal::RestContext& context, Options const& options,
    UploadChunkRequest const& request) {
  Status valid = ValidateUploadSessionUrl(request.upload_session_url());
  if (!valid.ok()) return valid;
  RestRequestBuilder builder(request.upload_session_url());
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Range", request.RangeHeaderValue());
  builder.AddHeader("Content-Type", "application/octet-stream");
  // We need to explicitly disable chunked transfer encoding. libcurl uses is by
  // default (at least in this case), and that wastes bandwidth as the content
  // length is known.
  builder.AddHeader("Transfer-Encoding", {});
  auto hash_function = request.hash_function_ptr();
  if (hash_function) {
    auto offset = request.offset();
    for (auto const& b : request.payload()) {
      hash_function->Update(offset, std::string_view{b.data(), b.size()});
      offset += b.size();
    }
  }
  if (request.last_chunk()) {
    auto const& hashes = request.known_object_hashes();
    if (!hashes.crc32c.empty()) {
      builder.AddHeader("x-goog-hash", "crc32c=" + hashes.crc32c);
    }
    if (!hashes.md5.empty()) {
      builder.AddHeader("x-goog-hash", "md5=" + hashes.md5);
    }
  }

  std::optional<google::cloud::internal::OptionsSpan> const session_span =
      MaybeResumableUploadSessionSpan(
          options_.get<storage_experimental::EnableOTelMetricsOption>(),
          options);
  StatusOr<QueryResumableUploadResponse> result = ParseUploadResponse(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(),
                                request.payload()),
      &request);
  if (!result.ok()) {
    MaybeRecordHttpStall(debug_metrics_, result.status(),
                         options.get<rest::TransferStallTimeoutOption>(),
                         "WriteObject",
                         "google.storage.v2.Storage/WriteObject");
  }
  return result;
}

StatusOr<ListBucketAclResponse> RestStub::ListBucketAcl(
    rest_internal::RestContext& context, Options const& options,
    ListBucketAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "acl");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ParseFromRestResponse<ListBucketAclResponse>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<BucketAccessControl> RestStub::GetBucketAcl(
    rest_internal::RestContext& context, Options const& options,
    GetBucketAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "acl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CheckedFromString<BucketAccessControlParser>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<BucketAccessControl> RestStub::CreateBucketAcl(
    rest_internal::RestContext& context, Options const& options,
    CreateBucketAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "acl");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  nlohmann::json object;
  object["entity"] = request.entity();
  object["role"] = request.role();
  auto payload = object.dump();
  return CheckedFromString<BucketAccessControlParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(payload)}));
}

StatusOr<EmptyResponse> RestStub::DeleteBucketAcl(
    rest_internal::RestContext& context, Options const& options,
    DeleteBucketAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "acl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ReturnEmptyResponse(
      storage_rest_client_->Delete(context, std::move(builder).BuildRequest()));
}

StatusOr<BucketAccessControl> RestStub::UpdateBucketAcl(
    rest_internal::RestContext& context, Options const& options,
    UpdateBucketAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "acl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  nlohmann::json object;
  object["entity"] = request.entity();
  object["role"] = request.role();
  auto payload = object.dump();
  return CheckedFromString<BucketAccessControlParser>(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(),
                                {absl::MakeConstSpan(payload)}));
}

StatusOr<BucketAccessControl> RestStub::PatchBucketAcl(
    rest_internal::RestContext& context, Options const& options,
    PatchBucketAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "acl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.payload();
  return CheckedFromString<BucketAccessControlParser>(
      storage_rest_client_->Patch(context, std::move(builder).BuildRequest(),
                                  {absl::MakeConstSpan(payload)}));
}

StatusOr<ListObjectAclResponse> RestStub::ListObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    ListObjectAclRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name(), "acl");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ParseFromRestResponse<ListObjectAclResponse>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<ObjectAccessControl> RestStub::CreateObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    CreateObjectAclRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name(), "acl");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  nlohmann::json object;
  object["entity"] = request.entity();
  object["role"] = request.role();
  auto payload = object.dump();
  return CheckedFromString<ObjectAccessControlParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(payload)}));
}

StatusOr<EmptyResponse> RestStub::DeleteObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    DeleteObjectAclRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name(), "acl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ReturnEmptyResponse(
      storage_rest_client_->Delete(context, std::move(builder).BuildRequest()));
}

StatusOr<ObjectAccessControl> RestStub::GetObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    GetObjectAclRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name(), "acl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CheckedFromString<ObjectAccessControlParser>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<ObjectAccessControl> RestStub::UpdateObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    UpdateObjectAclRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name(), "acl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  nlohmann::json object;
  object["entity"] = request.entity();
  object["role"] = request.role();
  auto payload = object.dump();
  return CheckedFromString<ObjectAccessControlParser>(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(),
                                {absl::MakeConstSpan(payload)}));
}

StatusOr<ObjectAccessControl> RestStub::PatchObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    PatchObjectAclRequest const& request) {
  StatusOr<std::string> path =
      ObjectPath(options, request.bucket_name(), request.object_name(), "acl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.payload();
  return CheckedFromString<ObjectAccessControlParser>(
      storage_rest_client_->Patch(context, std::move(builder).BuildRequest(),
                                  {absl::MakeConstSpan(payload)}));
}

StatusOr<ListDefaultObjectAclResponse> RestStub::ListDefaultObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    ListDefaultObjectAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "defaultObjectAcl");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ParseFromRestResponse<ListDefaultObjectAclResponse>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<ObjectAccessControl> RestStub::CreateDefaultObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    CreateDefaultObjectAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "defaultObjectAcl");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  nlohmann::json object;
  object["entity"] = request.entity();
  object["role"] = request.role();
  auto payload = object.dump();
  return CheckedFromString<ObjectAccessControlParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(payload)}));
}

StatusOr<EmptyResponse> RestStub::DeleteDefaultObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    DeleteDefaultObjectAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "defaultObjectAcl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ReturnEmptyResponse(
      storage_rest_client_->Delete(context, std::move(builder).BuildRequest()));
}

StatusOr<ObjectAccessControl> RestStub::GetDefaultObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    GetDefaultObjectAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "defaultObjectAcl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CheckedFromString<ObjectAccessControlParser>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<ObjectAccessControl> RestStub::UpdateDefaultObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    UpdateDefaultObjectAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "defaultObjectAcl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  nlohmann::json object;
  object["entity"] = request.entity();
  object["role"] = request.role();
  auto payload = object.dump();
  return CheckedFromString<ObjectAccessControlParser>(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(),
                                {absl::MakeConstSpan(payload)}));
}

StatusOr<ObjectAccessControl> RestStub::PatchDefaultObjectAcl(
    rest_internal::RestContext& context, Options const& options,
    PatchDefaultObjectAclRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "defaultObjectAcl",
                 rest::PathPiece::EncodeSlashes(request.entity()));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.payload();
  return CheckedFromString<ObjectAccessControlParser>(
      storage_rest_client_->Patch(context, std::move(builder).BuildRequest(),
                                  {absl::MakeConstSpan(payload)}));
}

StatusOr<ServiceAccount> RestStub::GetServiceAccount(
    rest_internal::RestContext& context, Options const& options,
    GetProjectServiceAccountRequest const& request) {
  StatusOr<std::string> path =
      ProjectPath(options, request.project_id(), "serviceAccount");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CheckedFromString<ServiceAccountParser>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<ListHmacKeysResponse> RestStub::ListHmacKeys(
    rest_internal::RestContext& context, Options const& options,
    ListHmacKeysRequest const& request) {
  StatusOr<std::string> path =
      ProjectPath(options, request.project_id(), "hmacKeys");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ParseFromRestResponse<ListHmacKeysResponse>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<CreateHmacKeyResponse> RestStub::CreateHmacKey(
    rest_internal::RestContext& context, Options const& options,
    CreateHmacKeyRequest const& request) {
  StatusOr<std::string> path =
      ProjectPath(options, request.project_id(), "hmacKeys");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddQueryParameter("serviceAccountEmail", request.service_account());
  return ParseFromRestResponse<CreateHmacKeyResponse>(
      storage_rest_client_->Post(
          context, std::move(builder).BuildRequest(),
          std::vector<std::pair<std::string, std::string>>{}));
}

StatusOr<EmptyResponse> RestStub::DeleteHmacKey(
    rest_internal::RestContext& context, Options const& options,
    DeleteHmacKeyRequest const& request) {
  StatusOr<std::string> path = ProjectPath(options, request.project_id(),
                                           "hmacKeys", request.access_id());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ReturnEmptyResponse(
      storage_rest_client_->Delete(context, std::move(builder).BuildRequest()));
}

StatusOr<HmacKeyMetadata> RestStub::GetHmacKey(
    rest_internal::RestContext& context, Options const& options,
    GetHmacKeyRequest const& request) {
  StatusOr<std::string> path = ProjectPath(options, request.project_id(),
                                           "hmacKeys", request.access_id());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CheckedFromString<HmacKeyMetadataParser>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<HmacKeyMetadata> RestStub::UpdateHmacKey(
    rest_internal::RestContext& context, Options const& options,
    UpdateHmacKeyRequest const& request) {
  StatusOr<std::string> path = ProjectPath(options, request.project_id(),
                                           "hmacKeys", request.access_id());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  nlohmann::json json_payload;
  if (!request.resource().state().empty()) {
    json_payload["state"] = request.resource().state();
  }
  if (!request.resource().etag().empty()) {
    json_payload["etag"] = request.resource().etag();
  }
  builder.AddHeader("Content-Type", "application/json");
  auto payload = json_payload.dump();
  return CheckedFromString<HmacKeyMetadataParser>(
      storage_rest_client_->Put(context, std::move(builder).BuildRequest(),
                                {absl::MakeConstSpan(payload)}));
}

StatusOr<SignBlobResponse> RestStub::SignBlob(
    rest_internal::RestContext& context, Options const& options,
    SignBlobRequest const& request) {
  StatusOr<std::string> path = EncodeStoragePath(
      "projects", "-", "serviceAccounts", request.service_account(),
      rest::PathPiece::Verb("signBlob"));
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  nlohmann::json json_payload;
  json_payload["payload"] = request.base64_encoded_blob();
  if (!request.delegates().empty()) {
    json_payload["delegates"] = request.delegates();
  }
  builder.AddHeader("Content-Type", "application/json");
  auto payload = json_payload.dump();
  rest_internal::RestContext iam_context(WithoutHttpLogging(context.options()),
                                         context.headers());
  return ParseFromRestResponse<SignBlobResponse>(
      iam_rest_client_->Post(iam_context, std::move(builder).BuildRequest(),
                             {absl::MakeConstSpan(payload)}));
}

StatusOr<ListNotificationsResponse> RestStub::ListNotifications(
    rest_internal::RestContext& context, Options const& options,
    ListNotificationsRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "notificationConfigs");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ParseFromRestResponse<ListNotificationsResponse>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<NotificationMetadata> RestStub::CreateNotification(
    rest_internal::RestContext& context, Options const& options,
    CreateNotificationRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "notificationConfigs");
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  builder.AddHeader("Content-Type", "application/json");
  auto payload = request.json_payload();
  return CheckedFromString<NotificationMetadataParser>(
      storage_rest_client_->Post(context, std::move(builder).BuildRequest(),
                                 {absl::MakeConstSpan(payload)}));
}

StatusOr<NotificationMetadata> RestStub::GetNotification(
    rest_internal::RestContext& context, Options const& options,
    GetNotificationRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "notificationConfigs",
                 request.notification_id());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return CheckedFromString<NotificationMetadataParser>(
      storage_rest_client_->Get(context, std::move(builder).BuildRequest()));
}

StatusOr<EmptyResponse> RestStub::DeleteNotification(
    rest_internal::RestContext& context, Options const& options,
    DeleteNotificationRequest const& request) {
  StatusOr<std::string> path =
      BucketPath(options, request.bucket_name(), "notificationConfigs",
                 request.notification_id());
  if (!path.ok()) return std::move(path).status();
  RestRequestBuilder builder(std::move(*path));
  auto headers = AddHeaders(options, builder);
  if (!headers.ok()) return headers;
  request.AddOptionsToHttpRequest(builder);
  return ReturnEmptyResponse(
      storage_rest_client_->Delete(context, std::move(builder).BuildRequest()));
}

std::vector<std::string> RestStub::InspectStackStructure() const {
  return {"RestStub"};
}

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

#include "google/cloud/internal/diagnostics_pop.inc"

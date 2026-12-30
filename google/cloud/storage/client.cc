// Copyright 2018 Google LLC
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
#include "google/cloud/storage/client.h"
#include "google/cloud/storage/idempotency_policy.h"
#include "google/cloud/storage/internal/base64.h"
#include "google/cloud/storage/internal/connection_factory.h"
#include "google/cloud/storage/internal/metrics_connection.h"
#include "google/cloud/storage/internal/metrics_error_type.h"
#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/options.h"
#include "google/cloud/internal/curl_handle.h"
#include "google/cloud/internal/curl_options.h"
#include "google/cloud/internal/filesystem.h"
#include "google/cloud/internal/getenv.h"
#include "google/cloud/internal/make_status.h"
#include "google/cloud/internal/oauth2_service_account_credentials.h"
#include "google/cloud/internal/opentelemetry.h"
#include "google/cloud/internal/pagination_range.h"
#include "google/cloud/internal/populate_common_options.h"
#include "google/cloud/internal/rest_options.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/internal/service_endpoint.h"
#include "google/cloud/internal/sha256_hash.h"
#include "google/cloud/internal/unified_rest_credentials.h"
#include "google/cloud/log.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/universe_domain_options.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

namespace {
class WrapRestCredentials {
 public:
  explicit WrapRestCredentials(
      std::shared_ptr<oauth2_internal::Credentials> impl)
      : impl_(std::move(impl)) {}

  StatusOr<std::vector<std::uint8_t>> SignBlob(
      SigningAccount const& signing_account, std::string const& blob) const {
    return impl_->SignBlob(signing_account.value_or(impl_->AccountEmail()),
                           blob);
  }

  std::string AccountEmail() const { return impl_->AccountEmail(); }
  std::string KeyId() const { return impl_->KeyId(); }

 private:
  std::shared_ptr<oauth2_internal::Credentials> impl_;
};

void MaybeEmplaceClientMethodSpan(
    std::optional<google::cloud::internal::OptionsSpan>& span,
    std::string_view client_method) {
  auto const& current = google::cloud::internal::CurrentOptions();
  if (!current.get<storage_internal::SuppressOperationMetricsOption>() &&
      current.has<storage_internal::StandardOperationMetricsOption>()) {
    span.emplace(
        Options(current).set<storage_internal::ClientMethodOverrideOption>(
            std::string(client_method)));
  }
}

storage_internal::StandardOperationMetrics ReadStandardOperationMetrics() {
  Options const& current = google::cloud::internal::CurrentOptions();
  // `Client::SpanOptions()` merges `connection_->options()` into
  // `CurrentOptions()`, and `StandardOperationMetricsOption` is only populated
  // when `EnableOTelMetricsOption` was enabled at client construction. Matching
  // `MetricsConnection`, only `SuppressOperationMetricsOption` suppresses
  // recording per call.
  if (current.get<storage_internal::SuppressOperationMetricsOption>() ||
      !current.has<storage_internal::StandardOperationMetricsOption>()) {
    return storage_internal::StandardOperationMetrics{};
  }
  return current.get<storage_internal::StandardOperationMetricsOption>();
}

class UploadStreamMetrics {
 public:
  UploadStreamMetrics()
      : metrics_(ReadStandardOperationMetrics()),
        recorded_(!metrics_.operation_metrics && !metrics_.payload_metrics) {
    if (!recorded_) {
      if (metrics_.operation_metrics) {
        start_ = std::chrono::steady_clock::now();
      }
      ctx_ = opentelemetry::context::RuntimeContext::GetCurrent();
    }
  }

  UploadStreamMetrics(UploadStreamMetrics const&) = delete;
  UploadStreamMetrics& operator=(UploadStreamMetrics const&) = delete;

  ~UploadStreamMetrics() {
    if (!recorded_) Record(/*status=*/nullptr);
  }

  void AddBytes(std::uint64_t n) { bytes_uploaded_ += n; }

  StatusOr<ObjectMetadata> Finish(StatusOr<ObjectMetadata> result) {
    if (!recorded_) Record(&result.status());
    return result;
  }

 private:
  void Record(Status const* status) {
    recorded_ = true;
    if (metrics_.operation_metrics) {
      auto const elapsed = std::chrono::steady_clock::now() - *start_;
      std::string const error_type =
          status == nullptr ? std::string("CANCELLED")
                            : storage_internal::ComputeErrorType(*status);
      metrics_.operation_metrics->RecordOperation(
          {"WriteObject", "Client::UploadFile",
           "google.storage.v2.Storage/WriteObject", error_type},
          elapsed, ctx_);
    }
    bool const ok = status != nullptr && status->ok();
    if (metrics_.payload_metrics && (ok || bytes_uploaded_ > 0)) {
      metrics_.payload_metrics->RecordRequestBodySize(
          {"WriteObject", "Client::UploadFile"}, bytes_uploaded_, ctx_);
    }
  }

  storage_internal::StandardOperationMetrics metrics_;
  std::uint64_t bytes_uploaded_ = 0;
  std::optional<std::chrono::steady_clock::time_point> start_;
  opentelemetry::context::Context ctx_;
  bool recorded_ = true;
};

StatusOr<ObjectMetadata> UploadStreamResumableImpl(
    internal::StorageConnection& connection, std::istream& source,
    internal::ResumableUploadRequest const& request,
    UploadStreamMetrics& upload_metrics) {
  auto response = internal::CreateOrResume(connection, request);
  if (!response) return std::move(response).status();
  if (response->metadata.has_value()) return *std::move(response->metadata);

  // How many bytes of the local file are uploaded to the GCS server.
  auto upload_id = std::move(response->upload_id);
  auto committed_size = response->committed_size;
  auto upload_limit = request.GetOption<UploadLimit>().value_or(
      (std::numeric_limits<std::uint64_t>::max)());
  // If `committed_size == upload_limit`, we will upload an empty string and
  // finalize the upload.
  if (committed_size > upload_limit) {
    return google::cloud::internal::OutOfRangeError(
        absl::StrCat("UploadLimit (", upload_limit,
                     ") is not bigger than the uploaded size (", committed_size,
                     ") on GCS server"),
        GCP_ERROR_INFO());
  }
  source.seekg(committed_size, std::ios::cur);

  // GCS requires chunks to be a multiple of 256KiB.
  auto const& current = google::cloud::internal::CurrentOptions();
  auto chunk_size = internal::UploadChunkRequest::RoundUpToQuantum(
      current.get<UploadBufferSizeOption>());

  // We iterate while `source` is good, the upload size does not reach the
  // `UploadLimit` and the retry policy has not been exhausted.
  bool reach_upload_limit = false;
  internal::ConstBufferSequence buffers(1);
  std::vector<char> buffer(chunk_size);
  std::shared_ptr<internal::HashFunction> hash_function =
      internal::CreateHashFunction(request);
  while (!source.eof() && !reach_upload_limit) {
    // Read a chunk of data from the source file.
    if (upload_limit - committed_size <= chunk_size) {
      // We don't want the `source_size` to exceed `upload_limit`.
      chunk_size = static_cast<std::size_t>(upload_limit - committed_size);
      reach_upload_limit = true;
    }
    source.read(buffer.data(), buffer.size());
    auto gcount = static_cast<std::size_t>(source.gcount());
    auto expected = committed_size + gcount;
    buffers[0] = internal::ConstBuffer{buffer.data(), gcount};
    bool const final_chunk = (gcount < buffer.size()) || reach_upload_limit;
    internal::UploadChunkRequest upload_request =
        final_chunk ? internal::UploadChunkRequest(upload_id, committed_size,
                                                   buffers, hash_function,
                                                   internal::HashValues{})
                    : internal::UploadChunkRequest(upload_id, committed_size,
                                                   buffers, hash_function);
    request.ForEachOption(internal::CopyCommonOptions(upload_request));
    auto upload = connection.UploadChunk(upload_request);
    if (!upload) return std::move(upload).status();
    if (upload->payload.has_value()) {
      upload_metrics.AddBytes(gcount);
      return *std::move(upload->payload);
    }
    auto const actual_committed_size = upload->committed_size.value_or(0);
    if (actual_committed_size != expected) {
      if (actual_committed_size > committed_size) {
        upload_metrics.AddBytes(
            (std::min)(actual_committed_size - committed_size,
                       static_cast<std::uint64_t>(gcount)));
      }
      // Defensive programming: unless there is a bug, this should be dead code.
      return google::cloud::internal::InternalError(
          absl::StrCat(
              "Mismatch in committed size expected=", expected,
              " got=", actual_committed_size,
              ". This is a bug, please report it at "
              "https://github.com/googleapis/google-cloud-cpp/issues/new"),
          GCP_ERROR_INFO());
    }

    // We only update `committed_size` when uploading is successful.
    upload_metrics.AddBytes(gcount);
    committed_size = expected;
  }
  return google::cloud::internal::InternalError(
      "Upload did not complete but source is exhausted", GCP_ERROR_INFO());
}

}  // namespace

using ::google::cloud::rest_internal::CurlHandle;

static_assert(std::is_copy_constructible<storage::Client>::value,
              "storage::Client must be constructible");
static_assert(std::is_copy_assignable<storage::Client>::value,
              "storage::Client must be assignable");

// This is the constructor used by most applications. We apply the default
// options, and then call the constructor that creates a connection.
Client::Client(Options opts)
    : Client(InternalOnly{},
             internal::DefaultOptionsWithCredentials(std::move(opts))) {}

/// Apply all decorators to @p connection, based on @p opts.
Client::Client(InternalOnly, Options const& opts,
               std::shared_ptr<internal::StorageConnection> connection)
    : Client(InternalOnlyNoDecorations{}, storage_internal::DecorateConnection(
                                              opts, std::move(connection))) {}

/// Create a connection from @p opts, applying all decorators if needed.
Client::Client(InternalOnly, Options const& opts)
    : Client(InternalOnlyNoDecorations{},
             storage_internal::MakeStorageConnection(opts)) {}

ListBucketsReader Client::ListBucketsForProjectImpl(
    internal::ListBucketsRequest const& request) {
  auto& client = connection_;
  return google::cloud::internal::MakePaginationRange<ListBucketsReader>(
      request,
      [client](internal::ListBucketsRequest const& r) {
        return client->ListBuckets(r);
      },
      [](internal::ListBucketsResponse r) { return std::move(r.items); });
}

ListBucketsReader Client::ListBucketsErrorImpl(Status status) {
  return google::cloud::internal::MakeErrorPaginationRange<ListBucketsReader>(
      std::move(status));
}

ListBucketsExtendedReader Client::ListBucketsExtendedImpl(
    internal::ListBucketsRequest const& request) {
  std::optional<google::cloud::internal::OptionsSpan> span;
  MaybeEmplaceClientMethodSpan(span, "Client::ListBucketsExtended");
  auto& client = connection_;
  return google::cloud::internal::MakePaginationRange<
      ListBucketsExtendedReader>(
      request,
      [client](internal::ListBucketsRequest const& r) {
        return client->ListBuckets(r);
      },
      [](internal::ListBucketsResponse res) {
        return std::vector<BucketsExtended>{
            BucketsExtended{std::move(res.items), std::move(res.unreachable)}};
      });
}

ListBucketsExtendedReader Client::ListBucketsExtendedErrorImpl(Status status) {
  return google::cloud::internal::MakeErrorPaginationRange<
      ListBucketsExtendedReader>(std::move(status));
}

ListObjectsReader Client::ListObjectsImpl(
    internal::ListObjectsRequest const& request) {
  auto& client = connection_;
  return google::cloud::internal::MakePaginationRange<ListObjectsReader>(
      request,
      [client](internal::ListObjectsRequest const& r) {
        return client->ListObjects(r);
      },
      [](internal::ListObjectsResponse r) { return std::move(r.items); });
}

ListObjectsAndPrefixesReader Client::ListObjectsAndPrefixesImpl(
    internal::ListObjectsRequest const& request) {
  std::optional<google::cloud::internal::OptionsSpan> span;
  MaybeEmplaceClientMethodSpan(span, "Client::ListObjectsAndPrefixes");
  return google::cloud::internal::MakePaginationRange<
      ListObjectsAndPrefixesReader>(
      request,
      [client = connection_](internal::ListObjectsRequest const& r) {
        return client->ListObjects(r);
      },
      [](internal::ListObjectsResponse r) {
        std::vector<ObjectOrPrefix> result;
        result.reserve(r.items.size() + r.prefixes.size());
        for (auto& item : r.items) {
          result.emplace_back(std::move(item));
        }
        for (auto& prefix : r.prefixes) {
          result.emplace_back(std::move(prefix));
        }
        internal::SortObjectsAndPrefixes(result);
        return result;
      });
}

ListHmacKeysReader Client::ListHmacKeysImpl(
    internal::ListHmacKeysRequest const& request) {
  return google::cloud::internal::MakePaginationRange<ListHmacKeysReader>(
      request,
      [stub = connection_](internal::ListHmacKeysRequest const& r) {
        return stub->ListHmacKeys(r);
      },
      [](internal::ListHmacKeysResponse r) { return std::move(r.items); });
}

ListHmacKeysReader Client::ListHmacKeysErrorImpl(Status status) {
  return google::cloud::internal::MakeErrorPaginationRange<ListHmacKeysReader>(
      std::move(status));
}

ObjectReadStream Client::ReadObjectImpl(
    internal::ReadObjectRangeRequest const& request) {
  auto source = connection_->ReadObject(request);
  if (!source) {
    ObjectReadStream error_stream(
        std::make_unique<internal::ObjectReadStreambuf>(
            request, std::move(source).status()));
    error_stream.setstate(std::ios::badbit | std::ios::eofbit);
    return error_stream;
  }
  auto stream =
      ObjectReadStream(std::make_unique<internal::ObjectReadStreambuf>(
          request, *std::move(source)));
  (void)stream.peek();
#if !GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  // Without exceptions the streambuf cannot report errors, so we have to
  // manually update the status bits.
  if (!stream.status().ok()) {
    stream.setstate(std::ios::badbit | std::ios::eofbit);
  }
#endif  // GOOGLE_CLOUD_CPP_HAVE_EXCEPTIONS
  return stream;
}

ObjectWriteStream Client::WriteObjectImpl(
    internal::ResumableUploadRequest const& request) {
  auto const& current = google::cloud::internal::CurrentOptions();
  storage_internal::StandardOperationMetrics upload_metrics =
      ReadStandardOperationMetrics();
  std::optional<std::chrono::steady_clock::time_point> start;
  opentelemetry::context::Context ctx;
  if (upload_metrics.operation_metrics) {
    start = std::chrono::steady_clock::now();
    ctx = opentelemetry::context::RuntimeContext::GetCurrent();
  }
  auto response = internal::CreateOrResume(*connection_, request);
  if (!response) {
    if (upload_metrics.operation_metrics) {
      upload_metrics.operation_metrics->RecordOperation(
          {"WriteObject", "Client::WriteObject",
           "google.storage.v2.Storage/WriteObject",
           storage_internal::ComputeErrorType(response.status())},
          std::chrono::steady_clock::now() - *start, ctx);
    }
    ObjectWriteStream error_stream(
        std::make_unique<internal::ObjectWriteStreambuf>(
            std::move(response).status()));
    error_stream.setstate(std::ios::badbit | std::ios::eofbit);
    error_stream.Close();
    return error_stream;
  }
  auto const buffer_size = request.GetOption<UploadBufferSize>().value_or(
      current.get<UploadBufferSizeOption>());
  internal::UploadMetricsConfig metrics_config;
  if (upload_metrics.operation_metrics || upload_metrics.payload_metrics) {
    metrics_config = {std::move(upload_metrics.operation_metrics),
                      std::move(upload_metrics.payload_metrics),
                      "Client::WriteObject", start};
  }
  // Note: `ObjectWriteStreambuf` records operation metrics on finalization
  // before `ObjectWriteStream::CloseBuf()` calls `ValidateHash()`, matching
  // `MetricsObjectReadSource`.
  return ObjectWriteStream(std::make_unique<internal::ObjectWriteStreambuf>(
      connection_, request, std::move(response->upload_id),
      response->committed_size, std::move(response->metadata), buffer_size,
      internal::CreateHashFunction(request),
      [&]() {
        auto crc = request.GetOption<Crc32cChecksumValue>().value_or("");
        auto md5 = request.GetOption<MD5HashValue>().value_or("");
        if ((crc.empty() || md5.empty()) &&
            current.has<PrecomputedChecksumsOption>()) {
          auto const& checksums = current.get<PrecomputedChecksumsOption>();
          if (crc.empty()) crc = checksums.crc32c;
          if (md5.empty()) md5 = checksums.md5;
        }
        return internal::HashValues{std::move(crc), std::move(md5)};
      }(),
      internal::CreateHashValidator(request),
      request.GetOption<AutoFinalize>().value_or(AutoFinalizeConfig::kEnabled),
      std::move(metrics_config)));
}

bool Client::UseSimpleUpload(std::string const& file_name, std::size_t& size) {
  auto status = google::cloud::internal::status(file_name);
  if (!is_regular(status)) {
    return false;
  }
  auto const fs = google::cloud::internal::file_size(file_name);
  auto const& current = google::cloud::internal::CurrentOptions();
  if (fs <= current.get<MaximumSimpleUploadSizeOption>()) {
    size = static_cast<std::size_t>(fs);
    return true;
  }
  return false;
}

StatusOr<ObjectMetadata> Client::UploadFileSimple(
    std::string const& file_name, std::size_t file_size,
    internal::InsertObjectMediaRequest request) {
  auto payload = connection_->UploadFileSimple(file_name, file_size, request);
  if (!payload) return payload.status();
  request.set_payload(*payload.value());
  std::optional<google::cloud::internal::OptionsSpan> span;
  MaybeEmplaceClientMethodSpan(span, "Client::UploadFile");
  return connection_->InsertObjectMedia(request);
}

StatusOr<ObjectMetadata> Client::UploadFileResumable(
    std::string const& file_name, internal::ResumableUploadRequest request) {
  auto source = connection_->UploadFileResumable(file_name, request);
  if (!source) return source.status();
  return UploadStreamResumable(*source.value(), request);
}

StatusOr<ObjectMetadata> Client::UploadStreamResumable(
    std::istream& source,
    internal::ResumableUploadRequest const& request) const {
  UploadStreamMetrics upload_metrics;
  return upload_metrics.Finish(
      UploadStreamResumableImpl(*connection_, source, request, upload_metrics));
}

Status Client::DownloadFileImpl(internal::ReadObjectRangeRequest const& request,
                                std::string const& file_name) {
  auto stream = [&] {
    std::optional<google::cloud::internal::OptionsSpan> span;
    MaybeEmplaceClientMethodSpan(span, "Client::DownloadToFile");
    return ReadObjectImpl(request);
  }();
  if (stream.bad()) return stream.status();
  return connection_->DownloadStreamToFile(std::move(stream), file_name,
                                           request);
}

std::string Client::SigningEmail(SigningAccount const& signing_account) const {
  if (signing_account.has_value()) {
    return signing_account.value();
  }

  // gRPC clients configured with `GrpcCredentialOption` have no
  // `UnifiedCredentialsOption`. Hold `options` locally because `options()`
  // returns by value.
  Options const options = connection_->options();
  std::shared_ptr<Credentials> const& unified =
      options.get<UnifiedCredentialsOption>();
  if (!unified) return {};
  auto const credentials =
      WrapRestCredentials(rest_internal::MapCredentials(*unified, options));
  return credentials.AccountEmail();
}

StatusOr<Client::SignBlobResponseRaw> Client::SignBlobImpl(
    SigningAccount const& signing_account, std::string const& string_to_sign) {
  // First try to sign locally when `UnifiedCredentialsOption` is present. gRPC
  // clients using `GrpcCredentialOption` can only sign using the API.
  Options const options = connection_->options();
  std::shared_ptr<Credentials> const& unified =
      options.get<UnifiedCredentialsOption>();
  if (unified) {
    auto const credentials =
        WrapRestCredentials(rest_internal::MapCredentials(*unified, options));
    StatusOr<std::vector<std::uint8_t>> signed_blob =
        credentials.SignBlob(signing_account, string_to_sign);
    if (signed_blob) {
      return SignBlobResponseRaw{credentials.KeyId(), *std::move(signed_blob)};
    }
  }

  // If signing locally fails that may be because the credentials do not
  // support signing, or because the signing account is different than the
  // credentials account. In either case, try to sign using the API.
  // In this case, however, we want to validate the signing account, because
  // otherwise the errors are almost impossible to troubleshoot.
  auto signing_email = SigningEmail(signing_account);
  if (signing_email.empty()) {
    return google::cloud::internal::InvalidArgumentError(
        "signing account cannot be empty."
        " The client library was unable to fetch a valid signing email from"
        " the configured credentials, and the application did not provide"
        " a value in the `google::cloud::storage::SigningAccount` option.",
        GCP_ERROR_INFO());
  }
  internal::SignBlobRequest sign_request(
      std::move(signing_email), internal::Base64Encode(string_to_sign), {});
  auto response = connection_->SignBlob(sign_request);
  if (!response) return response.status();
  auto decoded = internal::Base64Decode(response->signed_blob);
  if (!decoded) return std::move(decoded).status();
  return SignBlobResponseRaw{response->key_id, *std::move(decoded)};
}

StatusOr<std::string> Client::SignUrlV2(
    internal::V2SignUrlRequest const& request) {
  Status valid = request.Validate();
  if (!valid.ok()) return valid;
  SigningAccount const& signing_account = request.signing_account();
  auto signed_blob = SignBlobImpl(signing_account, request.StringToSign());
  if (!signed_blob) return std::move(signed_blob).status();

  CurlHandle curl;
  auto encoded = internal::Base64Encode(signed_blob->signed_blob);
  std::string signature = curl.MakeEscapedString(encoded).get();

  std::ostringstream os;
  os << Endpoint() << '/' << request.bucket_name();
  if (!request.object_name().empty()) {
    os << '/' << curl.MakeEscapedString(request.object_name()).get();
  }
  os << "?GoogleAccessId=" << SigningEmail(signing_account)
     << "&Expires=" << request.expiration_time_as_seconds().count()
     << "&Signature=" << signature;

  return std::move(os).str();
}

StatusOr<std::string> Client::SignUrlV4(internal::V4SignUrlRequest request) {
  auto valid = request.Validate();
  if (!valid.ok()) {
    return valid;
  }
  request.AddMissingRequiredHeaders();
  SigningAccount const& signing_account = request.signing_account();
  auto signing_email = SigningEmail(signing_account);

  auto string_to_sign = request.StringToSign(signing_email);
  auto signed_blob = SignBlobImpl(signing_account, string_to_sign);
  if (!signed_blob) {
    return signed_blob.status();
  }

  std::string signature =
      google::cloud::internal::HexEncode(signed_blob->signed_blob);
  CurlHandle curl;
  std::ostringstream os;
  os << request.HostnameWithBucket();
  for (auto& part : request.ObjectNameParts()) {
    os << '/' << curl.MakeEscapedString(part).get();
  }
  os << "?" << request.CanonicalQueryString(signing_email)
     << "&X-Goog-Signature=" << signature;

  return std::move(os).str();
}

StatusOr<PolicyDocumentResult> Client::SignPolicyDocument(
    internal::PolicyDocumentRequest const& request) {
  SigningAccount const& signing_account = request.signing_account();
  auto signing_email = SigningEmail(signing_account);

  auto string_to_sign = request.StringToSign();
  auto base64_policy = internal::Base64Encode(string_to_sign);
  auto signed_blob = SignBlobImpl(signing_account, base64_policy);
  if (!signed_blob) {
    return signed_blob.status();
  }

  return PolicyDocumentResult{
      signing_email, request.policy_document().expiration, base64_policy,
      internal::Base64Encode(signed_blob->signed_blob)};
}

StatusOr<PolicyDocumentV4Result> Client::SignPolicyDocumentV4(
    internal::PolicyDocumentV4Request request) {
  Status valid = request.Validate();
  if (!valid.ok()) return valid;
  SigningAccount const& signing_account = request.signing_account();
  auto signing_email = SigningEmail(signing_account);
  request.SetSigningEmail(signing_email);

  auto string_to_sign = request.StringToSign();
  auto escaped = internal::PostPolicyV4Escape(string_to_sign);
  if (!escaped) return escaped.status();
  auto base64_policy = internal::Base64Encode(*escaped);
  auto signed_blob = SignBlobImpl(signing_account, base64_policy);
  if (!signed_blob) {
    return signed_blob.status();
  }
  std::string signature =
      google::cloud::internal::HexEncode(signed_blob->signed_blob);
  auto required_fields = request.RequiredFormFields();
  required_fields["x-goog-signature"] = signature;
  required_fields["policy"] = base64_policy;
  return PolicyDocumentV4Result{request.Url(),
                                request.Credentials(),
                                request.ExpirationDate(),
                                base64_policy,
                                signature,
                                "GOOG4-RSA-SHA256",
                                std::move(required_fields)};
}

std::string CreateRandomPrefixName(std::string const& prefix) {
  auto constexpr kPrefixNameSize = 16;
  auto rng = google::cloud::internal::MakeDefaultPRNG();
  return prefix + google::cloud::internal::Sample(rng, kPrefixNameSize,
                                                  "abcdefghijklmnopqrstuvwxyz");
}

std::string Client::Endpoint() const {
  return connection_->options().get<RestEndpointOption>();
}

// This can be optimized to not have a lot of string copies.
// But the code is rarely used and not in any critical path.
std::string Client::EndpointAuthority() const {
  auto endpoint = Endpoint();
  auto endpoint_authority = std::string_view(endpoint);
  if (!absl::ConsumePrefix(&endpoint_authority, "https://")) {
    absl::ConsumePrefix(&endpoint_authority, "http://");
  }
  return std::string(endpoint_authority);
}

// This magic number was obtained by experimentation summarized in #2657
#ifndef GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_UPLOAD_BUFFER_SIZE
#define GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_UPLOAD_BUFFER_SIZE (8 * 1024 * 1024)
#endif  // GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_UPLOAD_BUFFER_SIZE

// This magic number was obtained by experimentation summarized in #2657
#ifndef GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_DOWNLOAD_BUFFER_SIZE
#define GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_DOWNLOAD_BUFFER_SIZE \
  (3 * 1024 * 1024 / 2)
#endif  // GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_DOWNLOAD_BUFFER_SIZE

// This is a result of experiments performed in #2657.
#ifndef GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_MAXIMUM_SIMPLE_UPLOAD_SIZE
#define GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_MAXIMUM_SIMPLE_UPLOAD_SIZE \
  (20 * 1024 * 1024L)
#endif  // GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_MAXIMUM_SIMPLE_UPLOAD_SIZE

#ifndef GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_DOWNLOAD_STALL_TIMEOUT
#define GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_DOWNLOAD_STALL_TIMEOUT 120
#endif  // GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_DOWNLOAD_STALL_TIMEOUT

// Define the defaults using a pre-processor macro, this allows the application
// developers to change the defaults for their application by compiling with
// different values.
#ifndef STORAGE_CLIENT_DEFAULT_MAXIMUM_RETRY_PERIOD
#define STORAGE_CLIENT_DEFAULT_MAXIMUM_RETRY_PERIOD std::chrono::minutes(15)
#endif  // STORAGE_CLIENT_DEFAULT_MAXIMUM_RETRY_PERIOD

#ifndef STORAGE_CLIENT_DEFAULT_INITIAL_BACKOFF_DELAY
#define STORAGE_CLIENT_DEFAULT_INITIAL_BACKOFF_DELAY std::chrono::seconds(1)
#endif  // STORAGE_CLIENT_DEFAULT_INITIAL_BACKOFF_DELAY

#ifndef STORAGE_CLIENT_DEFAULT_MAXIMUM_BACKOFF_DELAY
#define STORAGE_CLIENT_DEFAULT_MAXIMUM_BACKOFF_DELAY std::chrono::minutes(5)
#endif  // STORAGE_CLIENT_DEFAULT_MAXIMUM_BACKOFF_DELAY

#ifndef STORAGE_CLIENT_DEFAULT_BACKOFF_SCALING
#define STORAGE_CLIENT_DEFAULT_BACKOFF_SCALING 2.0
#endif  //  STORAGE_CLIENT_DEFAULT_BACKOFF_SCALING

namespace {

using ::google::cloud::internal::GetEnv;

std::optional<std::string> GetEmulator() {
  auto emulator = GetEnv("CLOUD_STORAGE_EMULATOR_ENDPOINT");
  if (emulator) return emulator;
  return GetEnv("CLOUD_STORAGE_TESTBENCH_ENDPOINT");
}

std::size_t DefaultConnectionPoolSize() {
  std::size_t nthreads = std::thread::hardware_concurrency();
  if (nthreads == 0) {
    return 4;
  }
  return 4 * nthreads;
}

template <typename Option>
void ApplyBoolEnvOption(Options& o, char const* env_var) {
  if (!o.has<Option>()) {
    o.set<Option>(false);
  }
  std::optional<std::string> const val = GetEnv(env_var);
  if (!val.has_value()) return;
  if (*val == "true") {
    o.set<Option>(true);
  } else if (*val == "false") {
    o.set<Option>(false);
  }
}

}  // namespace

namespace internal {

Options ApplyPolicy(Options opts, RetryPolicy const& p) {
  opts.set<RetryPolicyOption>(p.clone());
  return opts;
}

Options ApplyPolicy(Options opts, BackoffPolicy const& p) {
  opts.set<BackoffPolicyOption>(p.clone());
  return opts;
}

Options ApplyPolicy(Options opts, IdempotencyPolicy const& p) {
  opts.set<IdempotencyPolicyOption>(p.clone());
  return opts;
}

Options DefaultOptions(Options opts) {
  auto ud = GetEnv("GOOGLE_CLOUD_UNIVERSE_DOMAIN");
  if (ud && !ud->empty()) {
    opts.set<google::cloud::internal::UniverseDomainOption>(*std::move(ud));
  }
  auto gcs_ep = google::cloud::internal::UniverseDomainEndpoint(
      "https://storage.googleapis.com", opts);
  auto iam_ep = absl::StrCat(google::cloud::internal::UniverseDomainEndpoint(
                                 "https://iamcredentials.googleapis.com", opts),
                             "/v1");
  Options o;
  // Storage has more stringent requirements w.r.t. self-signed JWTs
  // than most services. Any scope makes the self-signed JWTs unusable with
  // storage, but they remain usable with other services. We need to disable
  // self-signed JWTs.
  o.set<oauth2_internal::DisableSelfSignedJWTOption>({})
      .set<RestEndpointOption>(std::move(gcs_ep))
      .set<IamEndpointOption>(std::move(iam_ep))
      .set<TargetApiVersionOption>("v1")
      .set<ConnectionPoolSizeOption>(DefaultConnectionPoolSize())
      .set<DownloadBufferSizeOption>(
          GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_DOWNLOAD_BUFFER_SIZE)
      .set<UploadBufferSizeOption>(
          GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_UPLOAD_BUFFER_SIZE)
      .set<MaximumSimpleUploadSizeOption>(
          GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_MAXIMUM_SIMPLE_UPLOAD_SIZE)
      .set<EnableCurlSslLockingOption>(true)
      .set<EnableCurlSigpipeHandlerOption>(true)
      .set<MaximumCurlSocketRecvSizeOption>(0)
      .set<MaximumCurlSocketSendSizeOption>(0)
      .set<TransferStallTimeoutOption>(std::chrono::seconds(
          GOOGLE_CLOUD_CPP_STORAGE_DEFAULT_DOWNLOAD_STALL_TIMEOUT))
      .set<TransferStallMinimumRateOption>(1)
      .set<DownloadStallMinimumRateOption>(1)
      .set<RetryPolicyOption>(
          LimitedTimeRetryPolicy(STORAGE_CLIENT_DEFAULT_MAXIMUM_RETRY_PERIOD)
              .clone())
      .set<BackoffPolicyOption>(
          ExponentialBackoffPolicy(STORAGE_CLIENT_DEFAULT_INITIAL_BACKOFF_DELAY,
                                   STORAGE_CLIENT_DEFAULT_MAXIMUM_BACKOFF_DELAY,
                                   STORAGE_CLIENT_DEFAULT_BACKOFF_SCALING)
              .clone())
      .set<IdempotencyPolicyOption>(AlwaysRetryIdempotencyPolicy().clone())
      .set<storage_experimental::OTelSpanEnrichmentOption>(true);

  o = google::cloud::internal::MergeOptions(std::move(opts), std::move(o));
  // If the application did not set `DownloadStallTimeoutOption` then use the
  // same value as `TransferStallTimeoutOption` (which could be the default
  // value). Some applications need tighter timeouts for downloads, but longer
  // timeouts for other transfers.
  if (!o.has<DownloadStallTimeoutOption>()) {
    o.set<DownloadStallTimeoutOption>(o.get<TransferStallTimeoutOption>());
  }

  auto emulator = GetEmulator();
  if (emulator.has_value()) {
    o.set<RestEndpointOption>(*emulator).set<IamEndpointOption>(*emulator +
                                                                "/iamapi");
  }

  if (!o.has<storage_experimental::EnableReadHedgingOption>()) {
    o.set<storage_experimental::EnableReadHedgingOption>(false);
  }
  if (!o.has<storage_experimental::ReadHedgeRateLimitOption>()) {
    o.set<storage_experimental::ReadHedgeRateLimitOption>(0.0);
  }
  if (!o.has<storage_experimental::MaxConcurrentHedgesOption>()) {
    o.set<storage_experimental::MaxConcurrentHedgesOption>(0);
  }
  if (!o.has<storage_experimental::MaxTotalHedgesOption>()) {
    o.set<storage_experimental::MaxTotalHedgesOption>(0);
  }
  if (!o.has<storage_experimental::MaximumHedgeBufferOption>()) {
    o.set<storage_experimental::MaximumHedgeBufferOption>(64 * 1024 * 1024);
  }
  if (!o.has<storage_experimental::ReadHedgeDelayOption>()) {
    o.set<storage_experimental::ReadHedgeDelayOption>(
        std::chrono::milliseconds(500));
  }
  if (!o.has<storage_experimental::MaxReadHedgesOption>()) {
    o.set<storage_experimental::MaxReadHedgesOption>(1);
  }

  auto logging = GetEnv("CLOUD_STORAGE_ENABLE_TRACING");
  if (logging) {
    for (auto c : absl::StrSplit(*logging, ',')) {
      GCP_LOG(INFO) << "Enabling logging for " << c;
      o.lookup<LoggingComponentsOption>().insert(std::string(c));
    }
  }

  auto tracing = GetEnv("GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING");
  if (tracing && !tracing->empty()) {
    o.set<OpenTelemetryTracingOption>(true);
  }

  ApplyBoolEnvOption<storage_experimental::EnableOTelMetricsOption>(
      o, "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_METRICS");
  ApplyBoolEnvOption<storage_experimental::EnableOTelDebugMetricsOption>(
      o, "GOOGLE_CLOUD_CPP_STORAGE_ENABLE_DEBUG_METRICS");

  auto project_id = GetEnv("GOOGLE_CLOUD_PROJECT");
  if (project_id.has_value()) {
    o.set<ProjectIdOption>(std::move(*project_id));
  }

  // Always apply the RestClient defaults, even if it is not in use. Now that we
  // use the low-level initialization code in
  // google/cloud/internal/curl_wrappers.cc, these are always needed.
  namespace rest = ::google::cloud::rest_internal;
  auto rest_defaults = Options{}
                           .set<rest::DownloadStallTimeoutOption>(
                               o.get<DownloadStallTimeoutOption>())
                           .set<rest::DownloadStallMinimumRateOption>(
                               o.get<DownloadStallMinimumRateOption>())
                           .set<rest::TransferStallTimeoutOption>(
                               o.get<TransferStallTimeoutOption>())
                           .set<rest::TransferStallMinimumRateOption>(
                               o.get<TransferStallMinimumRateOption>())
                           .set<rest::MaximumCurlSocketRecvSizeOption>(
                               o.get<MaximumCurlSocketRecvSizeOption>())
                           .set<rest::MaximumCurlSocketSendSizeOption>(
                               o.get<MaximumCurlSocketSendSizeOption>())
                           .set<rest::ConnectionPoolSizeOption>(
                               o.get<ConnectionPoolSizeOption>())
                           .set<rest::EnableCurlSslLockingOption>(
                               o.get<EnableCurlSslLockingOption>())
                           .set<rest::EnableCurlSigpipeHandlerOption>(
                               o.get<EnableCurlSigpipeHandlerOption>());

  // These two are not always present, but if they are, and only if they are, we
  // need to map their value to the corresponding option in `rest_internal::`.
  if (o.has<storage_experimental::HttpVersionOption>()) {
    rest_defaults.set<rest::HttpVersionOption>(
        o.get<storage_experimental::HttpVersionOption>());
  }
  if (o.has<internal::CAPathOption>()) {
    rest_defaults.set<rest::CAPathOption>(o.get<internal::CAPathOption>());
  }

  // The (experimental) connect timeout is mapped the same way.
  if (o.has<storage_experimental::HttpConnectTimeoutOption>()) {
    rest_defaults.set<rest::HttpConnectTimeoutOption>(
        o.get<storage_experimental::HttpConnectTimeoutOption>());
  }

  return google::cloud::internal::MergeOptions(std::move(o),
                                               std::move(rest_defaults));
}

Options DefaultOptionsWithCredentials(Options opts) {
  // Capture the auth options before `DefaultOptions()` adds the components in
  // `CLOUD_STORAGE_ENABLE_TRACING`. Those configure the storage client only:
  // `http` would log the OAuth token requests, and any value would replace the
  // `GOOGLE_CLOUD_CPP_ENABLE_TRACING` components used by the credentials.
  Options auth_options = google::cloud::internal::MakeAuthOptions(opts);
  opts = internal::DefaultOptions(std::move(opts));
  if (opts.has<UnifiedCredentialsOption>()) return opts;
  if (GetEmulator().has_value()) {
    // The emulator does not support authentication, use insecure (sometimes
    // called "anonymous") credentials.
    opts.set<UnifiedCredentialsOption>(
        google::cloud::MakeInsecureCredentials());
    return opts;
  }
  // `PopulateAuthOptions()` does not read
  // `GOOGLE_CLOUD_CPP_OPENTELEMETRY_TRACING`, so propagate the value set by
  // `DefaultOptions()`.
  if (opts.has<OpenTelemetryTracingOption>()) {
    auth_options.set<OpenTelemetryTracingOption>(
        opts.get<OpenTelemetryTracingOption>());
  }
  opts.set<UnifiedCredentialsOption>(
      google::cloud::MakeGoogleDefaultCredentials(std::move(auth_options)));
  return opts;
}

Client ClientImplDetails::CreateWithDecorations(
    Options const& opts, std::shared_ptr<StorageConnection> connection) {
  return Client(
      Client::InternalOnlyNoDecorations{},
      storage_internal::DecorateConnection(opts, std::move(connection)));
}

ScopedDeleter::ScopedDeleter(
    std::function<Status(std::string, std::int64_t)> df)
    : delete_fun_(std::move(df)) {}

ScopedDeleter::~ScopedDeleter() {
  if (enabled_) {
    ExecuteDelete();
  }
}

void ScopedDeleter::Add(ObjectMetadata const& object) {
  auto generation = object.generation();
  Add(std::move(object).name(), generation);
}

void ScopedDeleter::Add(std::string object_name, std::int64_t generation) {
  object_list_.emplace_back(std::move(object_name), generation);
}

Status ScopedDeleter::ExecuteDelete() {
  std::vector<std::pair<std::string, std::int64_t>> object_list;
  // make sure the dtor will not do this again
  object_list.swap(object_list_);

  // Perform deletion in reverse order. We rely on it in functions which create
  // a "lock" object - it is created as the first file and should be removed as
  // last.
  for (auto object_it = object_list.rbegin(); object_it != object_list.rend();
       ++object_it) {
    Status status = delete_fun_(std::move(object_it->first), object_it->second);
    // Fail on first error. If the service is unavailable, every deletion
    // would potentially keep retrying until the timeout passes - this would
    // take way too much time and would be pointless.
    if (!status.ok()) {
      return status;
    }
  }
  return Status();
}

}  // namespace internal

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

#include "google/cloud/internal/diagnostics_pop.inc"

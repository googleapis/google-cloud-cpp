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

#include "google/cloud/storage/internal/metrics_connection.h"
#include "google/cloud/storage/internal/http_response.h"
#include "google/cloud/storage/internal/metrics_error_type.h"
#include "google/cloud/storage/internal/object_read_source.h"
#include "google/cloud/storage/internal/payload_metrics.h"
#include "google/cloud/storage/internal/payload_object_read_source.h"
#include "google/cloud/storage/object_read_stream.h"
#include "google/cloud/internal/rest_response.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include <opentelemetry/context/context.h>
#include <opentelemetry/context/runtime_context.h>
#include <chrono>
#include <cstddef>
#include <iosfwd>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

template <typename Fn>
auto RecordCall(std::shared_ptr<OperationMetrics> const& metrics,
                std::string_view operation, std::string_view client_method,
                std::string_view rpc_method, Fn&& fn) {
  if (!metrics || google::cloud::internal::CurrentOptions()
                      .get<SuppressOperationMetricsOption>()) {
    return std::forward<Fn>(fn)();
  }
  // Pin `metrics` locally in case `fn()` drops the last reference to
  // `MetricsConnection` before returning.
  // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
  std::shared_ptr<OperationMetrics> const pinned = metrics;
  std::chrono::steady_clock::time_point const start =
      std::chrono::steady_clock::now();
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  auto result = std::forward<Fn>(fn)();
  std::chrono::steady_clock::duration const elapsed =
      std::chrono::steady_clock::now() - start;
  std::string const error_type = ComputeErrorType(result.status());
  pinned->RecordOperation({operation, client_method, rpc_method, error_type},
                          elapsed, ctx);
  return result;
}

std::string_view ResolveClientMethod(std::string_view default_method) {
  auto const& current = google::cloud::internal::CurrentOptions();
  if (current.has<ClientMethodOverrideOption>()) {
    std::string const& override_method =
        current.get<ClientMethodOverrideOption>();
    if (!override_method.empty()) return override_method;
  }
  return default_method;
}

void RecordReadObject(OperationMetrics const& metrics,
                      std::string_view client_method,
                      std::chrono::steady_clock::time_point start,
                      opentelemetry::context::Context const& ctx,
                      Status const& status) {
  std::chrono::steady_clock::duration const elapsed =
      std::chrono::steady_clock::now() - start;
  std::string const error_type = ComputeErrorType(status);
  metrics.RecordOperation({"ReadObject", client_method,
                           "google.storage.v2.Storage/ReadObject", error_type},
                          elapsed, ctx);
}

/// Wraps an `ObjectReadSource` so `ReadObject` operation metrics span the full
/// download stream lifetime (until EOF, read error, `Close()`, or destruction)
/// and are recorded at most once. Note that post-EOF checksum mismatches
/// detected higher up in `ObjectReadStreambuf` occur after EOF is already
/// recorded here (matching `TracingObjectReadSource`).
class MetricsObjectReadSource : public storage::internal::ObjectReadSource {
 public:
  MetricsObjectReadSource(
      std::shared_ptr<OperationMetrics> metrics, std::string client_method,
      std::chrono::steady_clock::time_point start,
      opentelemetry::context::Context ctx,
      std::unique_ptr<storage::internal::ObjectReadSource> child)
      : metrics_(std::move(metrics)),
        client_method_(std::move(client_method)),
        start_(start),
        ctx_(std::move(ctx)),
        child_(std::move(child)) {}

  ~MetricsObjectReadSource() override { RecordOnce(Status{}); }

  bool IsOpen() const override { return child_->IsOpen(); }

  StatusOr<storage::internal::HttpResponse> Close() override {
    StatusOr<storage::internal::HttpResponse> result = child_->Close();
    if (!result) {
      RecordOnce(result.status());
    } else if (result->status_code >=
               storage::internal::HttpStatusCode::kMinNotSuccess) {
      RecordOnce(rest_internal::AsStatus(
          static_cast<rest_internal::HttpStatusCode>(result->status_code),
          result->payload));
    } else {
      RecordOnce(Status{});
    }
    return result;
  }

  StatusOr<storage::internal::ReadSourceResult> Read(char* buf,
                                                     std::size_t n) override {
    StatusOr<storage::internal::ReadSourceResult> result = child_->Read(buf, n);
    if (!result) {
      RecordOnce(result.status());
    } else if (result->response.status_code >=
               storage::internal::HttpStatusCode::kMinNotSuccess) {
      RecordOnce(
          rest_internal::AsStatus(static_cast<rest_internal::HttpStatusCode>(
                                      result->response.status_code),
                                  result->response.payload));
    } else if (!child_->IsOpen()) {
      RecordOnce(Status{});
    }
    return result;
  }

 private:
  void RecordOnce(Status const& status) {
    if (recorded_) return;
    recorded_ = true;
    RecordReadObject(*metrics_, client_method_, start_, ctx_, status);
  }

  std::shared_ptr<OperationMetrics> metrics_;
  std::string client_method_;
  std::chrono::steady_clock::time_point start_;
  opentelemetry::context::Context ctx_;
  std::unique_ptr<storage::internal::ObjectReadSource> child_;
  bool recorded_ = false;
};

}  // namespace

MetricsConnection::MetricsConnection(std::shared_ptr<StorageConnection> impl,
                                     std::shared_ptr<OperationMetrics> metrics)
    : MetricsConnection(std::move(impl), std::move(metrics), nullptr) {}

MetricsConnection::MetricsConnection(
    std::shared_ptr<StorageConnection> impl,
    std::shared_ptr<OperationMetrics> metrics,
    std::shared_ptr<PayloadMetrics> payload_metrics)
    : impl_(std::move(impl)),
      metrics_(std::move(metrics)),
      payload_metrics_(std::move(payload_metrics)) {}

Options MetricsConnection::options() const { return impl_->options(); }

StatusOr<storage::internal::ListBucketsResponse> MetricsConnection::ListBuckets(
    storage::internal::ListBucketsRequest const& request) {
  return RecordCall(metrics_, "ListBuckets",
                    ResolveClientMethod("Client::ListBuckets"),
                    "google.storage.v2.Storage/ListBuckets",
                    [&] { return impl_->ListBuckets(request); });
}

StatusOr<storage::BucketMetadata> MetricsConnection::CreateBucket(
    storage::internal::CreateBucketRequest const& request) {
  return RecordCall(metrics_, "CreateBucket", "Client::CreateBucket",
                    "google.storage.v2.Storage/CreateBucket",
                    [&] { return impl_->CreateBucket(request); });
}

StatusOr<storage::BucketMetadata> MetricsConnection::GetBucketMetadata(
    storage::internal::GetBucketMetadataRequest const& request) {
  return RecordCall(metrics_, "GetBucket", "Client::GetBucketMetadata",
                    "google.storage.v2.Storage/GetBucket",
                    [&] { return impl_->GetBucketMetadata(request); });
}

StatusOr<storage::internal::EmptyResponse> MetricsConnection::DeleteBucket(
    storage::internal::DeleteBucketRequest const& request) {
  return RecordCall(metrics_, "DeleteBucket", "Client::DeleteBucket",
                    "google.storage.v2.Storage/DeleteBucket",
                    [&] { return impl_->DeleteBucket(request); });
}

StatusOr<storage::BucketMetadata> MetricsConnection::UpdateBucket(
    storage::internal::UpdateBucketRequest const& request) {
  return RecordCall(metrics_, "UpdateBucket", "Client::UpdateBucket",
                    "google.storage.v2.Storage/UpdateBucket",
                    [&] { return impl_->UpdateBucket(request); });
}

StatusOr<storage::BucketMetadata> MetricsConnection::PatchBucket(
    storage::internal::PatchBucketRequest const& request) {
  return RecordCall(metrics_, "UpdateBucket", "Client::PatchBucket",
                    "google.storage.v2.Storage/UpdateBucket",
                    [&] { return impl_->PatchBucket(request); });
}

StatusOr<storage::NativeIamPolicy> MetricsConnection::GetNativeBucketIamPolicy(
    storage::internal::GetBucketIamPolicyRequest const& request) {
  return RecordCall(metrics_, "GetIamPolicy",
                    "Client::GetNativeBucketIamPolicy",
                    "google.storage.v2.Storage/GetIamPolicy",
                    [&] { return impl_->GetNativeBucketIamPolicy(request); });
}

StatusOr<storage::NativeIamPolicy> MetricsConnection::SetNativeBucketIamPolicy(
    storage::internal::SetNativeBucketIamPolicyRequest const& request) {
  return RecordCall(metrics_, "SetIamPolicy",
                    "Client::SetNativeBucketIamPolicy",
                    "google.storage.v2.Storage/SetIamPolicy",
                    [&] { return impl_->SetNativeBucketIamPolicy(request); });
}

StatusOr<storage::internal::TestBucketIamPermissionsResponse>
MetricsConnection::TestBucketIamPermissions(
    storage::internal::TestBucketIamPermissionsRequest const& request) {
  return RecordCall(metrics_, "TestIamPermissions",
                    "Client::TestBucketIamPermissions",
                    "google.storage.v2.Storage/TestIamPermissions",
                    [&] { return impl_->TestBucketIamPermissions(request); });
}

StatusOr<storage::BucketMetadata> MetricsConnection::LockBucketRetentionPolicy(
    storage::internal::LockBucketRetentionPolicyRequest const& request) {
  return RecordCall(metrics_, "LockBucketRetentionPolicy",
                    "Client::LockBucketRetentionPolicy",
                    "google.storage.v2.Storage/LockBucketRetentionPolicy",
                    [&] { return impl_->LockBucketRetentionPolicy(request); });
}

StatusOr<storage::ObjectMetadata> MetricsConnection::InsertObjectMedia(
    storage::internal::InsertObjectMediaRequest const& request) {
  auto const& current = google::cloud::internal::CurrentOptions();
  if (current.get<SuppressOperationMetricsOption>()) {
    return impl_->InsertObjectMedia(request);
  }
  std::shared_ptr<OperationMetrics> const metrics = metrics_;
  std::shared_ptr<PayloadMetrics> const payload_metrics = payload_metrics_;
  if (!metrics && !payload_metrics) return impl_->InsertObjectMedia(request);
  std::string_view const client_method =
      ResolveClientMethod("Client::InsertObject");
  std::chrono::steady_clock::time_point const start =
      metrics ? std::chrono::steady_clock::now()
              : std::chrono::steady_clock::time_point{};
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  StatusOr<storage::ObjectMetadata> result = impl_->InsertObjectMedia(request);
  if (metrics) {
    std::chrono::steady_clock::duration const elapsed =
        std::chrono::steady_clock::now() - start;
    std::string const error_type = ComputeErrorType(result.status());
    metrics->RecordOperation(
        {"WriteObject", client_method, "google.storage.v2.Storage/WriteObject",
         error_type},
        elapsed, ctx);
  }
  if (payload_metrics && result.ok()) {
    payload_metrics->RecordRequestBodySize({"WriteObject", client_method},
                                           request.payload().size(), ctx);
  }
  return result;
}

StatusOr<storage::ObjectMetadata> MetricsConnection::CopyObject(
    storage::internal::CopyObjectRequest const& request) {
  return RecordCall(metrics_, "RewriteObject", "Client::CopyObject",
                    "google.storage.v2.Storage/RewriteObject",
                    [&] { return impl_->CopyObject(request); });
}

StatusOr<storage::ObjectMetadata> MetricsConnection::GetObjectMetadata(
    storage::internal::GetObjectMetadataRequest const& request) {
  return RecordCall(metrics_, "GetObject", "Client::GetObjectMetadata",
                    "google.storage.v2.Storage/GetObject",
                    [&] { return impl_->GetObjectMetadata(request); });
}

StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>>
MetricsConnection::ReadObject(
    storage::internal::ReadObjectRangeRequest const& request) {
  if (google::cloud::internal::CurrentOptions()
          .get<SuppressOperationMetricsOption>()) {
    return impl_->ReadObject(request);
  }
  std::shared_ptr<OperationMetrics> const metrics = metrics_;
  std::shared_ptr<PayloadMetrics> const payload_metrics = payload_metrics_;
  if (!metrics && !payload_metrics) return impl_->ReadObject(request);
  std::string_view const client_method =
      ResolveClientMethod("Client::ReadObject");
  std::chrono::steady_clock::time_point const start =
      metrics ? std::chrono::steady_clock::now()
              : std::chrono::steady_clock::time_point{};
  opentelemetry::context::Context const ctx =
      opentelemetry::context::RuntimeContext::GetCurrent();
  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> reader =
      impl_->ReadObject(request);
  if (!reader) {
    if (metrics) {
      RecordReadObject(*metrics, client_method, start, ctx, reader.status());
    }
    return reader;
  }
  std::unique_ptr<storage::internal::ObjectReadSource> source =
      *std::move(reader);
  if (!source) {
    if (metrics) RecordReadObject(*metrics, client_method, start, ctx, {});
    if (payload_metrics) {
      payload_metrics->RecordResponseBodySize({"ReadObject", client_method}, 0,
                                              ctx);
    }
    return source;
  }
  if (metrics) {
    source = std::make_unique<MetricsObjectReadSource>(
        metrics, std::string(client_method), start, ctx, std::move(source));
  }
  if (payload_metrics) {
    source = MakePayloadObjectReadSource(std::move(source), payload_metrics,
                                         std::string(client_method));
  }
  return source;
}

StatusOr<storage::internal::ListObjectsResponse> MetricsConnection::ListObjects(
    storage::internal::ListObjectsRequest const& request) {
  return RecordCall(metrics_, "ListObjects",
                    ResolveClientMethod("Client::ListObjects"),
                    "google.storage.v2.Storage/ListObjects",
                    [&] { return impl_->ListObjects(request); });
}

StatusOr<storage::internal::EmptyResponse> MetricsConnection::DeleteObject(
    storage::internal::DeleteObjectRequest const& request) {
  return RecordCall(metrics_, "DeleteObject", "Client::DeleteObject",
                    "google.storage.v2.Storage/DeleteObject",
                    [&] { return impl_->DeleteObject(request); });
}

StatusOr<storage::ObjectMetadata> MetricsConnection::UpdateObject(
    storage::internal::UpdateObjectRequest const& request) {
  return RecordCall(metrics_, "UpdateObject", "Client::UpdateObject",
                    "google.storage.v2.Storage/UpdateObject",
                    [&] { return impl_->UpdateObject(request); });
}

StatusOr<storage::ObjectMetadata> MetricsConnection::MoveObject(
    storage::internal::MoveObjectRequest const& request) {
  return RecordCall(metrics_, "MoveObject", "Client::MoveObject",
                    "google.storage.v2.Storage/MoveObject",
                    [&] { return impl_->MoveObject(request); });
}

StatusOr<storage::ObjectMetadata> MetricsConnection::PatchObject(
    storage::internal::PatchObjectRequest const& request) {
  return RecordCall(metrics_, "UpdateObject", "Client::PatchObject",
                    "google.storage.v2.Storage/UpdateObject",
                    [&] { return impl_->PatchObject(request); });
}

StatusOr<storage::ObjectMetadata> MetricsConnection::ComposeObject(
    storage::internal::ComposeObjectRequest const& request) {
  return RecordCall(metrics_, "ComposeObject", "Client::ComposeObject",
                    "google.storage.v2.Storage/ComposeObject",
                    [&] { return impl_->ComposeObject(request); });
}

StatusOr<storage::internal::RewriteObjectResponse>
MetricsConnection::RewriteObject(
    storage::internal::RewriteObjectRequest const& request) {
  return RecordCall(metrics_, "RewriteObject",
                    ResolveClientMethod("Client::RewriteObject"),
                    "google.storage.v2.Storage/RewriteObject",
                    [&] { return impl_->RewriteObject(request); });
}

StatusOr<storage::ObjectMetadata> MetricsConnection::RestoreObject(
    storage::internal::RestoreObjectRequest const& request) {
  return RecordCall(metrics_, "RestoreObject", "Client::RestoreObject",
                    "google.storage.v2.Storage/RestoreObject",
                    [&] { return impl_->RestoreObject(request); });
}

// Chunk-level resumable upload RPCs and local file helpers are forwarded
// without recording logical operation metrics here so multi-chunk uploads and
// file wrappers do not double-count `gcp.storage.client.operations`.
StatusOr<storage::internal::CreateResumableUploadResponse>
MetricsConnection::CreateResumableUpload(
    storage::internal::ResumableUploadRequest const& request) {
  return impl_->CreateResumableUpload(request);
}

StatusOr<storage::internal::QueryResumableUploadResponse>
MetricsConnection::QueryResumableUpload(
    storage::internal::QueryResumableUploadRequest const& request) {
  return impl_->QueryResumableUpload(request);
}

StatusOr<storage::internal::EmptyResponse>
MetricsConnection::DeleteResumableUpload(
    storage::internal::DeleteResumableUploadRequest const& request) {
  return RecordCall(metrics_, "CancelResumableWrite",
                    "Client::DeleteResumableUpload",
                    "google.storage.v2.Storage/CancelResumableWrite",
                    [&] { return impl_->DeleteResumableUpload(request); });
}

StatusOr<storage::internal::QueryResumableUploadResponse>
MetricsConnection::UploadChunk(
    storage::internal::UploadChunkRequest const& request) {
  return impl_->UploadChunk(request);
}

StatusOr<std::unique_ptr<std::string>> MetricsConnection::UploadFileSimple(
    std::string const& file_name, std::size_t file_size,
    storage::internal::InsertObjectMediaRequest& request) {
  return impl_->UploadFileSimple(file_name, file_size, request);
}

StatusOr<std::unique_ptr<std::istream>> MetricsConnection::UploadFileResumable(
    std::string const& file_name,
    storage::internal::ResumableUploadRequest& request) {
  return impl_->UploadFileResumable(file_name, request);
}

Status MetricsConnection::DownloadStreamToFile(
    storage::ObjectReadStream&& stream, std::string const& file_name,
    storage::internal::ReadObjectRangeRequest const& request) {
  return impl_->DownloadStreamToFile(std::move(stream), file_name, request);
}

StatusOr<storage::ObjectMetadata> MetricsConnection::ExecuteParallelUploadFile(
    std::vector<std::thread> threads,
    std::vector<storage::internal::ParallelUploadFileShard> shards,
    bool ignore_cleanup_failures) {
  return impl_->ExecuteParallelUploadFile(std::move(threads), std::move(shards),
                                          ignore_cleanup_failures);
}

StatusOr<storage::internal::ListBucketAclResponse>
MetricsConnection::ListBucketAcl(
    storage::internal::ListBucketAclRequest const& request) {
  return RecordCall(metrics_, "ListBucketAcl", "Client::ListBucketAcl",
                    "google.storage.v2.Storage/ListBucketAcl",
                    [&] { return impl_->ListBucketAcl(request); });
}

StatusOr<storage::BucketAccessControl> MetricsConnection::CreateBucketAcl(
    storage::internal::CreateBucketAclRequest const& request) {
  return RecordCall(metrics_, "CreateBucketAcl", "Client::CreateBucketAcl",
                    "google.storage.v2.Storage/CreateBucketAcl",
                    [&] { return impl_->CreateBucketAcl(request); });
}

StatusOr<storage::internal::EmptyResponse> MetricsConnection::DeleteBucketAcl(
    storage::internal::DeleteBucketAclRequest const& request) {
  return RecordCall(metrics_, "DeleteBucketAcl", "Client::DeleteBucketAcl",
                    "google.storage.v2.Storage/DeleteBucketAcl",
                    [&] { return impl_->DeleteBucketAcl(request); });
}

StatusOr<storage::BucketAccessControl> MetricsConnection::GetBucketAcl(
    storage::internal::GetBucketAclRequest const& request) {
  return RecordCall(metrics_, "GetBucketAcl", "Client::GetBucketAcl",
                    "google.storage.v2.Storage/GetBucketAcl",
                    [&] { return impl_->GetBucketAcl(request); });
}

StatusOr<storage::BucketAccessControl> MetricsConnection::UpdateBucketAcl(
    storage::internal::UpdateBucketAclRequest const& request) {
  return RecordCall(metrics_, "UpdateBucketAcl", "Client::UpdateBucketAcl",
                    "google.storage.v2.Storage/UpdateBucketAcl",
                    [&] { return impl_->UpdateBucketAcl(request); });
}

StatusOr<storage::BucketAccessControl> MetricsConnection::PatchBucketAcl(
    storage::internal::PatchBucketAclRequest const& request) {
  return RecordCall(metrics_, "UpdateBucketAcl", "Client::PatchBucketAcl",
                    "google.storage.v2.Storage/UpdateBucketAcl",
                    [&] { return impl_->PatchBucketAcl(request); });
}

StatusOr<storage::internal::ListObjectAclResponse>
MetricsConnection::ListObjectAcl(
    storage::internal::ListObjectAclRequest const& request) {
  return RecordCall(metrics_, "ListObjectAcl", "Client::ListObjectAcl",
                    "google.storage.v2.Storage/ListObjectAcl",
                    [&] { return impl_->ListObjectAcl(request); });
}

StatusOr<storage::ObjectAccessControl> MetricsConnection::CreateObjectAcl(
    storage::internal::CreateObjectAclRequest const& request) {
  return RecordCall(metrics_, "CreateObjectAcl", "Client::CreateObjectAcl",
                    "google.storage.v2.Storage/CreateObjectAcl",
                    [&] { return impl_->CreateObjectAcl(request); });
}

StatusOr<storage::internal::EmptyResponse> MetricsConnection::DeleteObjectAcl(
    storage::internal::DeleteObjectAclRequest const& request) {
  return RecordCall(metrics_, "DeleteObjectAcl", "Client::DeleteObjectAcl",
                    "google.storage.v2.Storage/DeleteObjectAcl",
                    [&] { return impl_->DeleteObjectAcl(request); });
}

StatusOr<storage::ObjectAccessControl> MetricsConnection::GetObjectAcl(
    storage::internal::GetObjectAclRequest const& request) {
  return RecordCall(metrics_, "GetObjectAcl", "Client::GetObjectAcl",
                    "google.storage.v2.Storage/GetObjectAcl",
                    [&] { return impl_->GetObjectAcl(request); });
}

StatusOr<storage::ObjectAccessControl> MetricsConnection::UpdateObjectAcl(
    storage::internal::UpdateObjectAclRequest const& request) {
  return RecordCall(metrics_, "UpdateObjectAcl", "Client::UpdateObjectAcl",
                    "google.storage.v2.Storage/UpdateObjectAcl",
                    [&] { return impl_->UpdateObjectAcl(request); });
}

StatusOr<storage::ObjectAccessControl> MetricsConnection::PatchObjectAcl(
    storage::internal::PatchObjectAclRequest const& request) {
  return RecordCall(metrics_, "UpdateObjectAcl", "Client::PatchObjectAcl",
                    "google.storage.v2.Storage/UpdateObjectAcl",
                    [&] { return impl_->PatchObjectAcl(request); });
}

StatusOr<storage::internal::ListDefaultObjectAclResponse>
MetricsConnection::ListDefaultObjectAcl(
    storage::internal::ListDefaultObjectAclRequest const& request) {
  return RecordCall(metrics_, "ListDefaultObjectAcl",
                    "Client::ListDefaultObjectAcl",
                    "google.storage.v2.Storage/ListDefaultObjectAcl",
                    [&] { return impl_->ListDefaultObjectAcl(request); });
}

StatusOr<storage::ObjectAccessControl>
MetricsConnection::CreateDefaultObjectAcl(
    storage::internal::CreateDefaultObjectAclRequest const& request) {
  return RecordCall(metrics_, "CreateDefaultObjectAcl",
                    "Client::CreateDefaultObjectAcl",
                    "google.storage.v2.Storage/CreateDefaultObjectAcl",
                    [&] { return impl_->CreateDefaultObjectAcl(request); });
}

StatusOr<storage::internal::EmptyResponse>
MetricsConnection::DeleteDefaultObjectAcl(
    storage::internal::DeleteDefaultObjectAclRequest const& request) {
  return RecordCall(metrics_, "DeleteDefaultObjectAcl",
                    "Client::DeleteDefaultObjectAcl",
                    "google.storage.v2.Storage/DeleteDefaultObjectAcl",
                    [&] { return impl_->DeleteDefaultObjectAcl(request); });
}

StatusOr<storage::ObjectAccessControl> MetricsConnection::GetDefaultObjectAcl(
    storage::internal::GetDefaultObjectAclRequest const& request) {
  return RecordCall(metrics_, "GetDefaultObjectAcl",
                    "Client::GetDefaultObjectAcl",
                    "google.storage.v2.Storage/GetDefaultObjectAcl",
                    [&] { return impl_->GetDefaultObjectAcl(request); });
}

StatusOr<storage::ObjectAccessControl>
MetricsConnection::UpdateDefaultObjectAcl(
    storage::internal::UpdateDefaultObjectAclRequest const& request) {
  return RecordCall(metrics_, "UpdateDefaultObjectAcl",
                    "Client::UpdateDefaultObjectAcl",
                    "google.storage.v2.Storage/UpdateDefaultObjectAcl",
                    [&] { return impl_->UpdateDefaultObjectAcl(request); });
}

StatusOr<storage::ObjectAccessControl> MetricsConnection::PatchDefaultObjectAcl(
    storage::internal::PatchDefaultObjectAclRequest const& request) {
  return RecordCall(metrics_, "UpdateDefaultObjectAcl",
                    "Client::PatchDefaultObjectAcl",
                    "google.storage.v2.Storage/UpdateDefaultObjectAcl",
                    [&] { return impl_->PatchDefaultObjectAcl(request); });
}

StatusOr<storage::ServiceAccount> MetricsConnection::GetServiceAccount(
    storage::internal::GetProjectServiceAccountRequest const& request) {
  return RecordCall(metrics_, "GetServiceAccount", "Client::GetServiceAccount",
                    "google.storage.v2.Storage/GetServiceAccount",
                    [&] { return impl_->GetServiceAccount(request); });
}

StatusOr<storage::internal::ListHmacKeysResponse>
MetricsConnection::ListHmacKeys(
    storage::internal::ListHmacKeysRequest const& request) {
  return RecordCall(metrics_, "ListHmacKeys", "Client::ListHmacKeys",
                    "google.storage.v2.Storage/ListHmacKeys",
                    [&] { return impl_->ListHmacKeys(request); });
}

StatusOr<storage::internal::CreateHmacKeyResponse>
MetricsConnection::CreateHmacKey(
    storage::internal::CreateHmacKeyRequest const& request) {
  return RecordCall(metrics_, "CreateHmacKey", "Client::CreateHmacKey",
                    "google.storage.v2.Storage/CreateHmacKey",
                    [&] { return impl_->CreateHmacKey(request); });
}

StatusOr<storage::internal::EmptyResponse> MetricsConnection::DeleteHmacKey(
    storage::internal::DeleteHmacKeyRequest const& request) {
  return RecordCall(metrics_, "DeleteHmacKey", "Client::DeleteHmacKey",
                    "google.storage.v2.Storage/DeleteHmacKey",
                    [&] { return impl_->DeleteHmacKey(request); });
}

StatusOr<storage::HmacKeyMetadata> MetricsConnection::GetHmacKey(
    storage::internal::GetHmacKeyRequest const& request) {
  return RecordCall(metrics_, "GetHmacKey", "Client::GetHmacKey",
                    "google.storage.v2.Storage/GetHmacKey",
                    [&] { return impl_->GetHmacKey(request); });
}

StatusOr<storage::HmacKeyMetadata> MetricsConnection::UpdateHmacKey(
    storage::internal::UpdateHmacKeyRequest const& request) {
  return RecordCall(metrics_, "UpdateHmacKey", "Client::UpdateHmacKey",
                    "google.storage.v2.Storage/UpdateHmacKey",
                    [&] { return impl_->UpdateHmacKey(request); });
}

// `SignBlob` calls the IAM Credentials API rather than Cloud Storage.
StatusOr<storage::internal::SignBlobResponse> MetricsConnection::SignBlob(
    storage::internal::SignBlobRequest const& request) {
  return impl_->SignBlob(request);
}

StatusOr<storage::internal::ListNotificationsResponse>
MetricsConnection::ListNotifications(
    storage::internal::ListNotificationsRequest const& request) {
  return RecordCall(metrics_, "ListNotifications", "Client::ListNotifications",
                    "google.storage.v2.Storage/ListNotifications",
                    [&] { return impl_->ListNotifications(request); });
}

StatusOr<storage::NotificationMetadata> MetricsConnection::CreateNotification(
    storage::internal::CreateNotificationRequest const& request) {
  return RecordCall(metrics_, "CreateNotification",
                    "Client::CreateNotification",
                    "google.storage.v2.Storage/CreateNotification",
                    [&] { return impl_->CreateNotification(request); });
}

StatusOr<storage::NotificationMetadata> MetricsConnection::GetNotification(
    storage::internal::GetNotificationRequest const& request) {
  return RecordCall(metrics_, "GetNotification", "Client::GetNotification",
                    "google.storage.v2.Storage/GetNotification",
                    [&] { return impl_->GetNotification(request); });
}

StatusOr<storage::internal::EmptyResponse>
MetricsConnection::DeleteNotification(
    storage::internal::DeleteNotificationRequest const& request) {
  return RecordCall(metrics_, "DeleteNotification",
                    "Client::DeleteNotification",
                    "google.storage.v2.Storage/DeleteNotification",
                    [&] { return impl_->DeleteNotification(request); });
}

std::vector<std::string> MetricsConnection::InspectStackStructure() const {
  std::vector<std::string> stack = impl_->InspectStackStructure();
  stack.emplace_back("MetricsConnection");
  return stack;
}

std::shared_ptr<storage::internal::StorageConnection> MakeMetricsConnection(
    std::shared_ptr<storage::internal::StorageConnection> impl,
    std::shared_ptr<OperationMetrics> metrics) {
  return MakeMetricsConnection(std::move(impl), std::move(metrics), nullptr);
}

std::shared_ptr<storage::internal::StorageConnection> MakeMetricsConnection(
    std::shared_ptr<storage::internal::StorageConnection> impl,
    std::shared_ptr<OperationMetrics> metrics,
    std::shared_ptr<PayloadMetrics> payload_metrics) {
  if (!impl || (!metrics && !payload_metrics)) return impl;
  return std::make_shared<MetricsConnection>(
      std::move(impl), std::move(metrics), std::move(payload_metrics));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

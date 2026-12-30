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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_CONNECTION_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_CONNECTION_H

#include "google/cloud/storage/internal/operation_metrics.h"
#include "google/cloud/storage/internal/storage_connection.h"
#include "google/cloud/storage/parallel_upload.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/options.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include <cstddef>
#include <iosfwd>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN

class PayloadMetrics;

/// Internal option set in `CurrentOptions()` (or `GetBucketParams::options` for
/// `AsyncConnectionTracing` / `AsyncMetricsConnection::GetBucket()`) for
/// synthetic background calls (such as `TracingConnection` bucket metadata
/// enrichment) so `MetricsConnection` and `AsyncMetricsConnection` do not count
/// them as user operations (or emit payload-size metrics). Attempt-level
/// transport metrics remain recorded.
struct SuppressOperationMetricsOption {
  using Type = bool;
};

/// Internal option set in `CurrentOptions()` by higher-level `Client` helpers
/// (such as `UploadFileSimple`, `DownloadFileImpl`, `ListBucketsExtendedImpl`,
/// and `ListObjectsAndPrefixesImpl`) so `MetricsConnection` tags
/// `gcp.client.method` with the public method instead of the underlying RPC
/// helper name.
struct ClientMethodOverrideOption {
  using Type = std::string;
};

/// `StorageConnection` decorator that records operation-level OpenTelemetry
/// metrics (`gcp.storage.client.operations` and `gcp.client.request.duration`)
/// using a constructor-injected `OperationMetrics` recorder, and optionally
/// `gcp.storage.client.request.body.size` (for `InsertObjectMedia`) and
/// `gcp.storage.client.response.body.size` (for `ReadObject`) via a
/// `PayloadMetrics` recorder.
///
/// For `ReadObject`, operation metrics span the full download stream lifetime
/// (from open until EOF, read error, `Close()`, or reader destruction) using
/// the `opentelemetry::context::Context` active when `ReadObject` was called.
/// Note that `Client::ReadObject()` eagerly calls `stream.peek()` (up to
/// 128 KiB), so `gcp.storage.client.response.body.size` counts bytes pulled
/// from `ObjectReadSource` (including peeked/buffered bytes), and post-EOF
/// checksum validation in `ObjectReadStreambuf` happens after EOF is recorded.
/// Resumable upload chunk RPCs, local file helpers, and IAM `SignBlob` are
/// forwarded without recording logical operation metrics here. Multi-step
/// rewrites invoked through `ObjectRewriter` suppress per-iteration
/// `RewriteObject` recording here and emit a single end-to-end operation from
/// `ObjectRewriter`. For `Client::DownloadToFile`, metrics cover only the RPC
/// read stream; local file-open, write, and close errors are not recorded as
/// operation errors.
/// While `MetricsConnection` pins its metric recorders across forwarded calls,
/// callers that may drop the last reference to `MetricsConnection`
/// synchronously inside a forwarded call must keep the underlying `impl_` alive
/// externally (matching `TracingConnection`).
class MetricsConnection : public storage::internal::StorageConnection {
 public:
  MetricsConnection(std::shared_ptr<StorageConnection> impl,
                    std::shared_ptr<OperationMetrics> metrics);
  MetricsConnection(std::shared_ptr<StorageConnection> impl,
                    std::shared_ptr<OperationMetrics> metrics,
                    std::shared_ptr<PayloadMetrics> payload_metrics);
  ~MetricsConnection() override = default;

  Options options() const override;

  StatusOr<storage::internal::ListBucketsResponse> ListBuckets(
      storage::internal::ListBucketsRequest const& request) override;
  StatusOr<storage::BucketMetadata> CreateBucket(
      storage::internal::CreateBucketRequest const& request) override;
  StatusOr<storage::BucketMetadata> GetBucketMetadata(
      storage::internal::GetBucketMetadataRequest const& request) override;
  StatusOr<storage::internal::EmptyResponse> DeleteBucket(
      storage::internal::DeleteBucketRequest const& request) override;
  StatusOr<storage::BucketMetadata> UpdateBucket(
      storage::internal::UpdateBucketRequest const& request) override;
  StatusOr<storage::BucketMetadata> PatchBucket(
      storage::internal::PatchBucketRequest const& request) override;
  StatusOr<storage::NativeIamPolicy> GetNativeBucketIamPolicy(
      storage::internal::GetBucketIamPolicyRequest const& request) override;
  StatusOr<storage::NativeIamPolicy> SetNativeBucketIamPolicy(
      storage::internal::SetNativeBucketIamPolicyRequest const& request)
      override;
  StatusOr<storage::internal::TestBucketIamPermissionsResponse>
  TestBucketIamPermissions(
      storage::internal::TestBucketIamPermissionsRequest const& request)
      override;
  StatusOr<storage::BucketMetadata> LockBucketRetentionPolicy(
      storage::internal::LockBucketRetentionPolicyRequest const& request)
      override;

  StatusOr<storage::ObjectMetadata> InsertObjectMedia(
      storage::internal::InsertObjectMediaRequest const& request) override;
  StatusOr<storage::ObjectMetadata> CopyObject(
      storage::internal::CopyObjectRequest const& request) override;
  StatusOr<storage::ObjectMetadata> GetObjectMetadata(
      storage::internal::GetObjectMetadataRequest const& request) override;
  StatusOr<std::unique_ptr<storage::internal::ObjectReadSource>> ReadObject(
      storage::internal::ReadObjectRangeRequest const& request) override;
  StatusOr<storage::internal::ListObjectsResponse> ListObjects(
      storage::internal::ListObjectsRequest const& request) override;
  StatusOr<storage::internal::EmptyResponse> DeleteObject(
      storage::internal::DeleteObjectRequest const& request) override;
  StatusOr<storage::ObjectMetadata> UpdateObject(
      storage::internal::UpdateObjectRequest const& request) override;
  StatusOr<storage::ObjectMetadata> MoveObject(
      storage::internal::MoveObjectRequest const& request) override;
  StatusOr<storage::ObjectMetadata> PatchObject(
      storage::internal::PatchObjectRequest const& request) override;
  StatusOr<storage::ObjectMetadata> ComposeObject(
      storage::internal::ComposeObjectRequest const& request) override;
  StatusOr<storage::internal::RewriteObjectResponse> RewriteObject(
      storage::internal::RewriteObjectRequest const& request) override;
  StatusOr<storage::ObjectMetadata> RestoreObject(
      storage::internal::RestoreObjectRequest const& request) override;

  StatusOr<storage::internal::CreateResumableUploadResponse>
  CreateResumableUpload(
      storage::internal::ResumableUploadRequest const& request) override;
  StatusOr<storage::internal::QueryResumableUploadResponse>
  QueryResumableUpload(
      storage::internal::QueryResumableUploadRequest const& request) override;
  StatusOr<storage::internal::EmptyResponse> DeleteResumableUpload(
      storage::internal::DeleteResumableUploadRequest const& request) override;
  StatusOr<storage::internal::QueryResumableUploadResponse> UploadChunk(
      storage::internal::UploadChunkRequest const& request) override;
  StatusOr<std::unique_ptr<std::string>> UploadFileSimple(
      std::string const& file_name, std::size_t file_size,
      storage::internal::InsertObjectMediaRequest& request) override;
  StatusOr<std::unique_ptr<std::istream>> UploadFileResumable(
      std::string const& file_name,
      storage::internal::ResumableUploadRequest& request) override;
  Status DownloadStreamToFile(
      storage::ObjectReadStream&& stream, std::string const& file_name,
      storage::internal::ReadObjectRangeRequest const& request) override;
  StatusOr<storage::ObjectMetadata> ExecuteParallelUploadFile(
      std::vector<std::thread> threads,
      std::vector<storage::internal::ParallelUploadFileShard> shards,
      bool ignore_cleanup_failures) override;

  StatusOr<storage::internal::ListBucketAclResponse> ListBucketAcl(
      storage::internal::ListBucketAclRequest const& request) override;
  StatusOr<storage::BucketAccessControl> CreateBucketAcl(
      storage::internal::CreateBucketAclRequest const& request) override;
  StatusOr<storage::internal::EmptyResponse> DeleteBucketAcl(
      storage::internal::DeleteBucketAclRequest const& request) override;
  StatusOr<storage::BucketAccessControl> GetBucketAcl(
      storage::internal::GetBucketAclRequest const& request) override;
  StatusOr<storage::BucketAccessControl> UpdateBucketAcl(
      storage::internal::UpdateBucketAclRequest const& request) override;
  StatusOr<storage::BucketAccessControl> PatchBucketAcl(
      storage::internal::PatchBucketAclRequest const& request) override;

  StatusOr<storage::internal::ListObjectAclResponse> ListObjectAcl(
      storage::internal::ListObjectAclRequest const& request) override;
  StatusOr<storage::ObjectAccessControl> CreateObjectAcl(
      storage::internal::CreateObjectAclRequest const& request) override;
  StatusOr<storage::internal::EmptyResponse> DeleteObjectAcl(
      storage::internal::DeleteObjectAclRequest const& request) override;
  StatusOr<storage::ObjectAccessControl> GetObjectAcl(
      storage::internal::GetObjectAclRequest const& request) override;
  StatusOr<storage::ObjectAccessControl> UpdateObjectAcl(
      storage::internal::UpdateObjectAclRequest const& request) override;
  StatusOr<storage::ObjectAccessControl> PatchObjectAcl(
      storage::internal::PatchObjectAclRequest const& request) override;

  StatusOr<storage::internal::ListDefaultObjectAclResponse>
  ListDefaultObjectAcl(
      storage::internal::ListDefaultObjectAclRequest const& request) override;
  StatusOr<storage::ObjectAccessControl> CreateDefaultObjectAcl(
      storage::internal::CreateDefaultObjectAclRequest const& request) override;
  StatusOr<storage::internal::EmptyResponse> DeleteDefaultObjectAcl(
      storage::internal::DeleteDefaultObjectAclRequest const& request) override;
  StatusOr<storage::ObjectAccessControl> GetDefaultObjectAcl(
      storage::internal::GetDefaultObjectAclRequest const& request) override;
  StatusOr<storage::ObjectAccessControl> UpdateDefaultObjectAcl(
      storage::internal::UpdateDefaultObjectAclRequest const& request) override;
  StatusOr<storage::ObjectAccessControl> PatchDefaultObjectAcl(
      storage::internal::PatchDefaultObjectAclRequest const& request) override;

  StatusOr<storage::ServiceAccount> GetServiceAccount(
      storage::internal::GetProjectServiceAccountRequest const& request)
      override;
  StatusOr<storage::internal::ListHmacKeysResponse> ListHmacKeys(
      storage::internal::ListHmacKeysRequest const& request) override;
  StatusOr<storage::internal::CreateHmacKeyResponse> CreateHmacKey(
      storage::internal::CreateHmacKeyRequest const& request) override;
  StatusOr<storage::internal::EmptyResponse> DeleteHmacKey(
      storage::internal::DeleteHmacKeyRequest const& request) override;
  StatusOr<storage::HmacKeyMetadata> GetHmacKey(
      storage::internal::GetHmacKeyRequest const& request) override;
  StatusOr<storage::HmacKeyMetadata> UpdateHmacKey(
      storage::internal::UpdateHmacKeyRequest const& request) override;
  StatusOr<storage::internal::SignBlobResponse> SignBlob(
      storage::internal::SignBlobRequest const& request) override;

  StatusOr<storage::internal::ListNotificationsResponse> ListNotifications(
      storage::internal::ListNotificationsRequest const& request) override;
  StatusOr<storage::NotificationMetadata> CreateNotification(
      storage::internal::CreateNotificationRequest const& request) override;
  StatusOr<storage::NotificationMetadata> GetNotification(
      storage::internal::GetNotificationRequest const& request) override;
  StatusOr<storage::internal::EmptyResponse> DeleteNotification(
      storage::internal::DeleteNotificationRequest const& request) override;

  std::vector<std::string> InspectStackStructure() const override;

 private:
  std::shared_ptr<StorageConnection> impl_;
  std::shared_ptr<OperationMetrics> metrics_;
  std::shared_ptr<PayloadMetrics> payload_metrics_;
};

/// Wraps @p impl in a `MetricsConnection` if @p impl and @p metrics are both
/// non-null; otherwise returns @p impl unchanged.
std::shared_ptr<storage::internal::StorageConnection> MakeMetricsConnection(
    std::shared_ptr<storage::internal::StorageConnection> impl,
    std::shared_ptr<OperationMetrics> metrics);

/// Wraps @p impl in a `MetricsConnection` if @p impl is non-null and at least
/// one of @p metrics or @p payload_metrics is non-null; otherwise returns
/// @p impl unchanged.
std::shared_ptr<storage::internal::StorageConnection> MakeMetricsConnection(
    std::shared_ptr<storage::internal::StorageConnection> impl,
    std::shared_ptr<OperationMetrics> metrics,
    std::shared_ptr<PayloadMetrics> payload_metrics);

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_METRICS_CONNECTION_H

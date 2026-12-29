// Copyright 2019 Google LLC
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

#ifndef GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_POLICY_DOCUMENT_REQUEST_H
#define GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_POLICY_DOCUMENT_REQUEST_H

#include "google/cloud/storage/policy_document.h"
#include "google/cloud/storage/signed_url_options.h"
#include "google/cloud/storage/version.h"
#include "google/cloud/storage/well_known_parameters.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
class Options;
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
namespace storage {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace internal {

StatusOr<std::string> PostPolicyV4Escape(std::string const& utf8_bytes);

/**
 * Creates a policy document.
 */
class PolicyDocumentRequest {
 public:
  PolicyDocumentRequest() = default;
  explicit PolicyDocumentRequest(PolicyDocument document)
      : document_(std::move(document)) {}

  PolicyDocument const& policy_document() const { return document_; }

  /**
   * Creates the string to be signed.
   *
   * @note Unlike signed URLs, policy documents are base64-encoded before
   * being signed.
   */
  std::string StringToSign() const;

  SigningAccount const& signing_account() const { return signing_account_; }
  SigningAccountDelegates const& signing_account_delegates() const {
    return signing_account_delegates_;
  }

  void SetOption(SigningAccount const& o) { signing_account_ = o; }

  void SetOption(SigningAccountDelegates const& o) {
    signing_account_delegates_ = o;
  }

  template <typename H, typename... T>
  PolicyDocumentRequest& set_multiple_options(H&& h, T&&... tail) {
    SetOption(std::forward<H>(h));
    return set_multiple_options(std::forward<T>(tail)...);
  }

  PolicyDocumentRequest& set_multiple_options() { return *this; }
  template <typename... T>
  PolicyDocumentRequest& set_multiple_options(google::cloud::Options const&&,
                                              T&&... tail) {
    return set_multiple_options(std::forward<T>(tail)...);
  }
  template <typename... T>
  PolicyDocumentRequest& set_multiple_options(google::cloud::Options const&,
                                              T&&... tail) {
    return set_multiple_options(std::forward<T>(tail)...);
  }
  template <typename... T>
  PolicyDocumentRequest& set_multiple_options(google::cloud::Options&&,
                                              T&&... tail) {
    return set_multiple_options(std::forward<T>(tail)...);
  }
  template <typename... T>
  PolicyDocumentRequest& set_multiple_options(google::cloud::Options&,
                                              T&&... tail) {
    return set_multiple_options(std::forward<T>(tail)...);
  }

 private:
  PolicyDocument document_;
  SigningAccount signing_account_;
  SigningAccountDelegates signing_account_delegates_;
};

std::ostream& operator<<(std::ostream& os, PolicyDocumentRequest const& r);

class PolicyDocumentV4Request {
 public:
  PolicyDocumentV4Request()
      : PolicyDocumentV4Request("storage.googleapis.com") {}
  explicit PolicyDocumentV4Request(std::string endpoint_authority)
      : scheme_("https"), endpoint_authority_(std::move(endpoint_authority)) {}
  PolicyDocumentV4Request(PolicyDocumentV4 document,
                          std::string endpoint_authority)
      : PolicyDocumentV4Request(std::move(endpoint_authority)) {
    document_ = std::move(document);
  }
  explicit PolicyDocumentV4Request(PolicyDocumentV4 document)
      : PolicyDocumentV4Request() {
    document_ = std::move(document);
  }

  PolicyDocumentV4 const& policy_document() const { return document_; }

  /**
   * Creates the string to be signed.
   *
   * @note Unlike signed URLs, policy documents are base64-encoded before
   * being signed.
   */
  std::string StringToSign() const;

  SigningAccount const& signing_account() const { return signing_account_; }
  SigningAccountDelegates const& signing_account_delegates() const {
    return signing_account_delegates_;
  }

  std::string endpoint_authority() const { return endpoint_authority_; }

  void SetOption(SigningAccount const& o) { signing_account_ = o; }

  void SetOption(SigningAccountDelegates const& o) {
    signing_account_delegates_ = o;
  }

  void SetOption(AddExtensionFieldOption const& o);

  void SetOption(PredefinedAcl const& o);

  void SetOption(BucketBoundHostname const& o);

  void SetOption(Scheme const& o);

  void SetOption(VirtualHostname const& o);

  template <typename H, typename... T>
  PolicyDocumentV4Request& set_multiple_options(H&& h, T&&... tail) {
    SetOption(std::forward<H>(h));
    return set_multiple_options(std::forward<T>(tail)...);
  }

  PolicyDocumentV4Request& set_multiple_options() { return *this; }
  template <typename... T>
  PolicyDocumentV4Request& set_multiple_options(google::cloud::Options const&&,
                                                T&&... tail) {
    return set_multiple_options(std::forward<T>(tail)...);
  }
  template <typename... T>
  PolicyDocumentV4Request& set_multiple_options(google::cloud::Options const&,
                                                T&&... tail) {
    return set_multiple_options(std::forward<T>(tail)...);
  }
  template <typename... T>
  PolicyDocumentV4Request& set_multiple_options(google::cloud::Options&&,
                                                T&&... tail) {
    return set_multiple_options(std::forward<T>(tail)...);
  }
  template <typename... T>
  PolicyDocumentV4Request& set_multiple_options(google::cloud::Options&,
                                                T&&... tail) {
    return set_multiple_options(std::forward<T>(tail)...);
  }

  std::chrono::system_clock::time_point ExpirationDate() const;
  std::string Url() const;
  Status Validate() const;

  void SetSigningEmail(std::string signing_email) {
    signing_email_ = std::move(signing_email);
  }

  std::string Credentials() const;

  std::map<std::string, std::string> RequiredFormFields() const;

 private:
  std::vector<PolicyDocumentCondition> GetAllConditions() const;

  PolicyDocumentV4 document_;
  SigningAccount signing_account_;
  SigningAccountDelegates signing_account_delegates_;
  std::string signing_email_;
  std::vector<std::pair<std::string, std::string>> extension_fields_;
  std::optional<std::string> bucket_bound_domain_;
  std::string scheme_;
  bool virtual_host_name_{false};
  std::string endpoint_authority_;
};

std::ostream& operator<<(std::ostream& os, PolicyDocumentV4Request const& r);

}  // namespace internal
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage
}  // namespace cloud
}  // namespace google

#endif  // GOOGLE_CLOUD_CPP_GOOGLE_CLOUD_STORAGE_INTERNAL_POLICY_DOCUMENT_REQUEST_H

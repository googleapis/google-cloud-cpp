// Copyright 2023 Google LLC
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

#include "google/cloud/internal/rest_opentelemetry.h"
#include "google/cloud/internal/opentelemetry_semantic_convention_compatibility.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <memory>
#include <string_view>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::testing_util::InstallSpanCatcher;
using ::google::cloud::testing_util::OTelAttribute;
using ::google::cloud::testing_util::SpanHasAttributes;
using ::google::cloud::testing_util::SpanHasInstrumentationScope;
using ::google::cloud::testing_util::SpanKindIsClient;
using ::google::cloud::testing_util::SpanNamed;
using ::testing::_;
using ::testing::AllOf;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::Gt;
using ::testing::Pair;

TEST(RestOpentelemetry, MakeSpanHttp) {
  namespace sc = ::opentelemetry::semconv;
  auto span_catcher = InstallSpanCatcher();

  auto constexpr kUrl = "https://storage.googleapis.com/storage/v1/b/my-bucket";
  RestRequest request(kUrl, HttpHeaders{{"empty", {}}});
  auto const secret =
      std::string{"Bearer secret-0123456789aaaaabbbbbcccccddddd"};
  ASSERT_THAT(secret.size(), Gt(static_cast<std::size_t>(32)));
  request.AddHeader("Authorization", secret);
  request.AddHeader("X-Goog-Foo", "bar");
  auto constexpr kLongValue =
      "0123456789aaaaabbbbb0123456789aaaaabbbbb0123456789aaaaabbbbb0123456789aa"
      "aaabbbbb";
  request.AddHeader("X-Goog-Bar", kLongValue);

  auto span = MakeSpanHttp(request, "GET");
  span->End();

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(
          SpanHasInstrumentationScope(), SpanKindIsClient(),
          SpanNamed("HTTP/GET"),
          SpanHasAttributes(
              OTelAttribute<std::string>(
                  sc::network::kNetworkTransport,
                  sc::network::NetworkTransportValues::kTcp),
              OTelAttribute<std::string>(sc::http::kHttpRequestMethod, "GET"),
              OTelAttribute<std::string>(sc::url::kUrlFull, kUrl),
              OTelAttribute<std::string>("http.request.header.empty", ""),
              OTelAttribute<std::string>("http.request.header.x-goog-foo",
                                         "bar"),
              OTelAttribute<std::string>("http.request.header.x-goog-bar",
                                         kLongValue),
              OTelAttribute<std::string>("http.request.header.authorization",
                                         secret.substr(0, 32))))));
}

/// @test Verify encryption key headers are formatted as [censored] on HTTP
/// spans while sibling headers and headers with no values keep their existing
/// attribute values.
TEST(RestOpentelemetry, MakeSpanHttpEncryptionKeyHeaders) {
  std::shared_ptr<testing_util::SpanCatcher> const span_catcher =
      InstallSpanCatcher();

  std::string_view constexpr kUrl =
      "https://storage.googleapis.com/storage/v1/b/my-bucket/o/my-object";
  std::string_view constexpr kKey =
      "MTIzNDU2Nzg5MDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTI=";
  std::string_view constexpr kSourceKey =
      "QUJDRDEyMzQ1Njc4OTAxMjM0NTY3ODkwMTIzNDU2Nzg=";
  std::string_view constexpr kKeySha256 =
      "dGVzdC1zaGEyNTYtaGFzaC12YWx1ZS0wMTIzNDU2Nzg5";
  std::string_view constexpr kSourceKeySha256 =
      "c291cmNlLXNoYTI1Ni1oYXNoLXZhbHVlLTAxMjM0NTY3";

  RestRequest lowercase_request(std::string{kUrl});
  lowercase_request.AddHeader("x-goog-encryption-algorithm", "AES256");
  lowercase_request.AddHeader("x-goog-encryption-key", std::string{kKey});
  lowercase_request.AddHeader("x-goog-encryption-key-sha256",
                              std::string{kKeySha256});
  lowercase_request.AddHeader("x-goog-copy-source-encryption-algorithm",
                              "AES256");
  lowercase_request.AddHeader("x-goog-copy-source-encryption-key",
                              std::string{kSourceKey});
  lowercase_request.AddHeader("x-goog-copy-source-encryption-key-sha256",
                              std::string{kSourceKeySha256});
  lowercase_request.AddHeader("x-custom-x-goog-encryption-key", "custom-value");
  MakeSpanHttp(lowercase_request, "GET")->End();

  RestRequest mixed_case_request(std::string{kUrl});
  mixed_case_request.AddHeader("X-Goog-Encryption-Key", "k");
  mixed_case_request.AddHeader("X-Goog-Copy-Source-Encryption-Key", "s");
  MakeSpanHttp(mixed_case_request, "GET")->End();

  RestRequest empty_string_request(std::string{kUrl});
  empty_string_request.AddHeader("x-goog-encryption-key", "");
  MakeSpanHttp(empty_string_request, "GET")->End();

  RestRequest no_values_request(
      std::string{kUrl}, HttpHeaders{{"x-goog-encryption-key", HttpHeader{}}});
  MakeSpanHttp(no_values_request, "GET")->End();

  EXPECT_THAT(
      span_catcher->GetSpans(),
      ElementsAre(
          SpanHasAttributes(
              OTelAttribute<std::string>(
                  "http.request.header.x-goog-encryption-algorithm", "AES256"),
              OTelAttribute<std::string>(
                  "http.request.header.x-goog-encryption-key", "[censored]"),
              OTelAttribute<std::string>(
                  "http.request.header.x-goog-encryption-key-sha256",
                  std::string{kKeySha256}),
              OTelAttribute<std::string>(
                  "http.request.header.x-goog-copy-source-encryption-algorithm",
                  "AES256"),
              OTelAttribute<std::string>(
                  "http.request.header.x-goog-copy-source-encryption-key",
                  "[censored]"),
              OTelAttribute<std::string>(
                  "http.request.header.x-goog-copy-source-encryption-key-"
                  "sha256",
                  std::string{kSourceKeySha256}),
              OTelAttribute<std::string>(
                  "http.request.header.x-custom-x-goog-encryption-key",
                  "custom-value")),
          SpanHasAttributes(
              OTelAttribute<std::string>(
                  "http.request.header.x-goog-encryption-key", "[censored]"),
              OTelAttribute<std::string>(
                  "http.request.header.x-goog-copy-source-encryption-key",
                  "[censored]")),
          SpanHasAttributes(OTelAttribute<std::string>(
              "http.request.header.x-goog-encryption-key", "[censored]")),
          SpanHasAttributes(OTelAttribute<std::string>(
              "http.request.header.x-goog-encryption-key", ""))));
}

TEST(RestOpentelemetry, InjectTraceContext) {
  auto span_catcher = InstallSpanCatcher();
  auto constexpr kUrl = "https://storage.googleapis.com/storage/v1/b/my-bucket";
  RestRequest request(kUrl, HttpHeaders{{"empty", {}}});

  auto span = MakeSpanHttp(request, "GET");
  auto scope = opentelemetry::trace::Scope(span);
  RestContext context;
  auto propagator = internal::MakePropagator();
  InjectTraceContext(context, *propagator);

  span->End();
  EXPECT_THAT(context.headers(),
              AllOf(Contains(Pair("x-cloud-trace-context", _)),
                    Contains(Pair("traceparent", _))));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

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
#include "google/cloud/internal/opentelemetry.h"
#include "google/cloud/internal/opentelemetry_semantic_convention_compatibility.h"
#include "google/cloud/internal/rest_context.h"
#include "google/cloud/internal/trace_propagator.h"
#include "google/cloud/options.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include <opentelemetry/context/propagation/global_propagator.h>
#include <opentelemetry/context/propagation/text_map_propagator.h>
#include <opentelemetry/trace/provider.h>
#include <opentelemetry/trace/span_metadata.h>
#include <opentelemetry/trace/span_startoptions.h>
#include <string_view>

namespace google {
namespace cloud {
namespace rest_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

/**
 * A [carrier] for RestClient.
 *
 * [carrier]:
 * https://opentelemetry.io/docs/reference/specification/context/api-propagators/#carrier
 */
class RestClientCarrier
    : public opentelemetry::context::propagation::TextMapCarrier {
 public:
  explicit RestClientCarrier(RestContext& context) : context_(context) {}

  // Unneeded by clients.
  opentelemetry::nostd::string_view Get(
      opentelemetry::nostd::string_view) const noexcept override {
    return "";
  }

  void Set(opentelemetry::nostd::string_view key,
           opentelemetry::nostd::string_view value) noexcept override {
    context_.AddHeader({key.data(), key.size()}, {value.data(), value.size()});
  }

 private:
  RestContext& context_;
};

bool IsCensoredHeader(std::string_view name) {
  std::string_view constexpr kEncryptionKeyHeader = "x-goog-encryption-key";
  std::string_view constexpr kCopySourceEncryptionKeyHeader =
      "x-goog-copy-source-encryption-key";
  return absl::EqualsIgnoreCase(name, kEncryptionKeyHeader) ||
         absl::EqualsIgnoreCase(name, kCopySourceEncryptionKeyHeader);
}

}  // namespace

void InjectTraceContext(
    RestContext& context,
    opentelemetry::context::propagation::TextMapPropagator& propagator) {
  auto current = opentelemetry::context::RuntimeContext::GetCurrent();
  RestClientCarrier carrier(context);
  propagator.Inject(carrier, current);
}

opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> MakeSpanHttp(
    RestRequest const& request, opentelemetry::nostd::string_view method) {
  namespace sc = opentelemetry::semconv;
  opentelemetry::trace::StartSpanOptions options;
  options.kind = opentelemetry::trace::SpanKind::kClient;
  auto span = internal::MakeSpan(
      absl::StrCat("HTTP/", std::string_view{method.data(), method.size()}),
      {{sc::network::kNetworkTransport,
        sc::network::NetworkTransportValues::kTcp},
       {sc::http::kHttpRequestMethod, method},
       {sc::url::kUrlFull, request.path()}},
      options);
  for (auto const& kv : request.headers()) {
    auto const name = absl::StrCat("http.request.header.", kv.first.name());
    if (kv.second.EmptyValues()) {
      span->SetAttribute(name, "");
      continue;
    }
    if (absl::EqualsIgnoreCase(kv.first, "authorization")) {
      span->SetAttribute(name, kv.second.values().front().substr(0, 32));
      continue;
    }
    if (IsCensoredHeader(kv.first.name())) {
      span->SetAttribute(name, "[censored]");
      continue;
    }
    span->SetAttribute(name, kv.second.values().front());
  }
  return span;
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace rest_internal
}  // namespace cloud
}  // namespace google

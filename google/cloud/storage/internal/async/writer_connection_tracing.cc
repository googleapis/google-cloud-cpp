// Copyright 2023 Google LLC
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

#include "google/cloud/storage/internal/async/writer_connection_tracing.h"
#include "google/cloud/internal/opentelemetry.h"
#include <opentelemetry/semconv/incubating/thread_attributes.h>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

namespace sc = ::opentelemetry::semconv;

class SpanState {
 public:
  explicit SpanState(
      opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span)
      : span_(std::move(span)) {}

  opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> const& span()
      const {
    return span_;
  }

  std::int64_t StartSentOp() {
    std::lock_guard<std::mutex> lk(mu_);
    ++in_flight_;
    return ++sent_count_;
  }

  std::int64_t StartRecvOp() {
    std::lock_guard<std::mutex> lk(mu_);
    ++in_flight_;
    return ++recv_count_;
  }

  void FinishOp(bool terminal, Status const& status) {
    bool should_end = false;
    Status final_status;
    {
      std::lock_guard<std::mutex> lk(mu_);
      --in_flight_;
      if (terminal || !status.ok()) {
        end_requested_ = true;
        if (end_status_.ok() && !status.ok()) end_status_ = status;
      }
      if (in_flight_ == 0 && end_requested_ && !ended_) {
        ended_ = true;
        should_end = true;
        final_status = end_status_;
      }
    }
    if (should_end) (void)internal::EndSpan(*span_, std::move(final_status));
  }

 private:
  opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> const span_;
  // Buffered and appendable/resumed writers synchronize entry points and allow
  // concurrent Write/Flush/Query/Finalize/Close calls on the outer tracing
  // wrapper.
  std::mutex mu_;
  std::int64_t sent_count_ = 0;
  std::int64_t recv_count_ = 0;
  std::int64_t in_flight_ = 0;
  bool end_requested_ = false;
  bool ended_ = false;
  Status end_status_;
};

class AsyncWriterConnectionTracing : public storage::AsyncWriterConnection {
 public:
  explicit AsyncWriterConnectionTracing(
      opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span,
      std::unique_ptr<storage::AsyncWriterConnection> impl)
      : state_(std::make_shared<SpanState>(std::move(span))),
        impl_(std::move(impl)) {}

  void Cancel() override {
    auto scope = opentelemetry::trace::Scope(state_->span());
    state_->span()->AddEvent("gl-cpp.cancel", {
                                                  {sc::thread::kThreadId,
                                                   internal::CurrentThreadId()},
                                              });
    return impl_->Cancel();
  }

  std::string UploadId() const override {
    // No tracing, this is a local call without any significant work.
    return impl_->UploadId();
  }

  std::optional<google::storage::v2::BidiWriteHandle> WriteHandle()
      const override {
    // No tracing, this is a local call without any significant work.
    return impl_->WriteHandle();
  }

  std::variant<std::int64_t, google::storage::v2::Object> PersistedState()
      const override {
    // No tracing, this is a local call without any significant work.
    return impl_->PersistedState();
  }

  future<Status> Write(storage::WritePayload p) override {
    internal::OTelScope scope(state_->span());
    auto size = static_cast<std::uint64_t>(p.size());
    std::int64_t const count = state_->StartSentOp();
    return impl_->Write(std::move(p))
        .then([count, state = state_, size](auto f) {
          state->span()->AddEvent(
              "gl-cpp.write",
              {
                  {/*sc::kRpcMessageType=*/"rpc.message.type", "SENT"},
                  {/*sc::kRpcMessageId=*/"rpc.message.id", count},
                  {sc::thread::kThreadId, internal::CurrentThreadId()},
                  {"gl-cpp.size", size},
              });
          Status status = f.get();
          state->FinishOp(false, status);
          return status;
        });
  }

  future<StatusOr<google::storage::v2::Object>> Finalize(
      storage::WritePayload p) override {
    internal::OTelScope scope(state_->span());
    auto size = static_cast<std::uint64_t>(p.size());
    std::int64_t const count = state_->StartSentOp();
    return impl_->Finalize(std::move(p))
        .then([count, state = state_, size](auto f) {
          state->span()->AddEvent(
              "gl-cpp.finalize",
              {
                  {/*sc::kRpcMessageType=*/"rpc.message.type", "SENT"},
                  {/*sc::kRpcMessageId=*/"rpc.message.id", count},
                  {sc::thread::kThreadId, internal::CurrentThreadId()},
                  {"gl-cpp.size", size},
              });
          StatusOr<google::storage::v2::Object> response = f.get();
          state->FinishOp(true, response.status());
          return response;
        });
  }

  future<Status> Flush(storage::WritePayload p) override {
    internal::OTelScope scope(state_->span());
    auto size = static_cast<std::uint64_t>(p.size());
    std::int64_t const count = state_->StartSentOp();
    return impl_->Flush(std::move(p))
        .then([count, state = state_, size](auto f) {
          state->span()->AddEvent(
              "gl-cpp.flush",
              {
                  {/*sc::kRpcMessageType=*/"rpc.message.type", "SENT"},
                  {/*sc::kRpcMessageId=*/"rpc.message.id", count},
                  {sc::thread::kThreadId, internal::CurrentThreadId()},
                  {"gl-cpp.size", size},
              });
          Status status = f.get();
          state->FinishOp(false, status);
          return status;
        });
  }

  future<Status> Close(storage::WritePayload p) override {
    internal::OTelScope scope(state_->span());
    auto size = static_cast<std::uint64_t>(p.size());
    std::int64_t const count = state_->StartSentOp();
    return impl_->Close(std::move(p))
        .then([count, state = state_, size](auto f) {
          state->span()->AddEvent(
              "gl-cpp.close",
              {
                  {/*sc::kRpcMessageType=*/"rpc.message.type", "SENT"},
                  {/*sc::kRpcMessageId=*/"rpc.message.id", count},
                  {sc::thread::kThreadId, internal::CurrentThreadId()},
                  {"gl-cpp.size", size},
              });
          Status status = f.get();
          state->FinishOp(true, status);
          return status;
        });
  }

  future<StatusOr<std::int64_t>> Query() override {
    internal::OTelScope scope(state_->span());
    std::int64_t const count = state_->StartRecvOp();
    return impl_->Query().then([count, state = state_](auto f) {
      state->span()->AddEvent(
          "gl-cpp.query",
          {
              {/*sc::kRpcMessageType=*/"rpc.message.type", "RECEIVE"},
              {/*sc::kRpcMessageId=*/"rpc.message.id", count},
              {sc::thread::kThreadId, internal::CurrentThreadId()},
          });
      StatusOr<std::int64_t> response = f.get();
      state->FinishOp(false, response.status());
      return response;
    });
  }

  RpcMetadata GetRequestMetadata() override {
    return impl_->GetRequestMetadata();
  }

 private:
  std::shared_ptr<SpanState> state_;
  std::unique_ptr<storage::AsyncWriterConnection> impl_;
};

}  // namespace

std::unique_ptr<storage::AsyncWriterConnection> MakeTracingWriterConnection(
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span,
    std::unique_ptr<storage::AsyncWriterConnection> impl) {
  return std::make_unique<AsyncWriterConnectionTracing>(std::move(span),
                                                        std::move(impl));
}

GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

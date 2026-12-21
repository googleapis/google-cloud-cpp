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
#include "google/cloud/storage/mocks/mock_async_writer_connection.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/internal/opentelemetry.h"
#include "google/cloud/opentelemetry_options.h"
#include "google/cloud/testing_util/opentelemetry_matchers.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <opentelemetry/semconv/incubating/thread_attributes.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::WritePayload;
using ::google::cloud::storage::testing::canonical_errors::PermanentError;
using ::google::cloud::storage_mocks::MockAsyncWriterConnection;
using ::google::cloud::testing_util::EventNamed;
using ::google::cloud::testing_util::InstallSpanCatcher;
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::OTelAttribute;
using ::google::cloud::testing_util::SpanEventAttributesAre;
using ::google::cloud::testing_util::SpanHasAttributes;
using ::google::cloud::testing_util::SpanHasEvents;
using ::google::cloud::testing_util::SpanHasInstrumentationScope;
using ::google::cloud::testing_util::SpanKindIsClient;
using ::google::cloud::testing_util::SpanNamed;
using ::google::cloud::testing_util::SpanWithStatus;
using ::google::cloud::testing_util::StatusIs;
using ::testing::_;
using ::testing::AllOf;
using ::testing::AnyOf;
using ::testing::ElementsAre;
using ::testing::Pair;
using ::testing::Return;
using ::testing::UnorderedElementsAre;
using ::testing::VariantWith;

auto ExpectSent(std::int64_t id, std::uint64_t size) {
  namespace sc = ::opentelemetry::semconv;
  return SpanEventAttributesAre(
      OTelAttribute<std::string>(/*sc::kRpcMessageType=*/"rpc.message.type",
                                 "SENT"),
      OTelAttribute<std::int64_t>(/*sc::kRpcMessageId=*/"rpc.message.id", id),
      OTelAttribute<std::string>(sc::thread::kThreadId, _),
      OTelAttribute<std::uint64_t>("gl-cpp.size", size));
}

auto ExpectWrite(std::int64_t id, std::uint64_t size) {
  return AllOf(EventNamed("gl-cpp.write"), ExpectSent(id, size));
}

auto ExpectFlush(std::int64_t id, std::uint64_t size) {
  return AllOf(EventNamed("gl-cpp.flush"), ExpectSent(id, size));
}

auto ExpectClose(std::int64_t id, std::uint64_t size) {
  return AllOf(EventNamed("gl-cpp.close"), ExpectSent(id, size));
}

auto ExpectFinalize(std::int64_t id, std::uint64_t size) {
  return AllOf(EventNamed("gl-cpp.finalize"), ExpectSent(id, size));
}

auto ExpectQuery(std::int64_t id) {
  namespace sc = ::opentelemetry::semconv;
  return AllOf(EventNamed("gl-cpp.query"),
               SpanEventAttributesAre(
                   OTelAttribute<std::string>(
                       /*sc::kRpcMessageType=*/"rpc.message.type", "RECEIVE"),
                   OTelAttribute<std::int64_t>(
                       /*sc::kRpcMessageId=*/"rpc.message.id", id),
                   OTelAttribute<std::string>(sc::thread::kThreadId, _)));
}

TEST(WriterConnectionTracing, FullCycle) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, UploadId).WillOnce(Return("test-upload-id"));
  EXPECT_CALL(*mock, PersistedState).WillOnce(Return(16384));
  EXPECT_CALL(*mock, Write).Times(2).WillRepeatedly([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, Flush).Times(2).WillRepeatedly([] {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, Query).Times(2).WillRepeatedly([] {
    return make_ready_future(StatusOr<std::int64_t>(1024));
  });
  EXPECT_CALL(*mock, Finalize).WillOnce([] {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });
  EXPECT_CALL(*mock, GetRequestMetadata)
      .WillOnce(Return(RpcMetadata{{{"hk0", "v0"}, {"hk1", "v1"}},
                                   {{"tk0", "v0"}, {"tk1", "v1"}}}));
  auto actual = MakeTracingWriterConnection(
      internal::MakeSpan("test-span-name"), std::move(mock));
  EXPECT_EQ(actual->UploadId(), "test-upload-id");
  EXPECT_THAT(actual->PersistedState(), VariantWith<std::int64_t>(16384));
  EXPECT_STATUS_OK(actual->Write(WritePayload{std::string(1024, 'A')}).get());
  EXPECT_STATUS_OK(actual->Flush(WritePayload{std::string(1024, 'A')}).get());
  EXPECT_STATUS_OK(actual->Query().get());
  EXPECT_STATUS_OK(actual->Write(WritePayload{std::string(2048, 'B')}).get());
  EXPECT_STATUS_OK(actual->Flush(WritePayload{std::string(2048, 'B')}).get());
  EXPECT_STATUS_OK(actual->Query().get());
  auto response = actual->Finalize({}).get();
  EXPECT_STATUS_OK(response);

  auto const metadata = actual->GetRequestMetadata();
  EXPECT_THAT(metadata.headers,
              UnorderedElementsAre(Pair("hk0", "v0"), Pair("hk1", "v1")));
  EXPECT_THAT(metadata.trailers,
              UnorderedElementsAre(Pair("tk0", "v0"), Pair("tk1", "v1")));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans, ElementsAre(AllOf(
                 SpanNamed("test-span-name"),
                 SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
                 SpanHasInstrumentationScope(), SpanKindIsClient(),
                 SpanHasEvents(
                     ExpectWrite(1, 1024), ExpectFlush(2, 1024), ExpectQuery(1),
                     ExpectWrite(3, 2048), ExpectFlush(4, 2048), ExpectQuery(2),
                     AllOf(EventNamed("gl-cpp.finalize"), ExpectSent(5, 0))))));
}

TEST(WriterConnectionTracing, FinalizeError) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Finalize).WillOnce([] {
    return make_ready_future(
        StatusOr<google::storage::v2::Object>(PermanentError()));
  });
  auto actual = MakeTracingWriterConnection(
      internal::MakeSpan("test-span-name"), std::move(mock));
  auto response = actual->Finalize(WritePayload{std::string(1024, 'A')}).get();
  EXPECT_THAT(response, StatusIs(PermanentError().code()));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(SpanNamed("test-span-name"),
                        SpanWithStatus(opentelemetry::trace::StatusCode::kError,
                                       PermanentError().message()),
                        SpanHasInstrumentationScope(), SpanKindIsClient(),
                        SpanHasEvents(AllOf(EventNamed("gl-cpp.finalize"),
                                            ExpectSent(1, 1024))))));
}

TEST(WriterConnectionTracing, WriteError) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Write).WillOnce([] {
    return make_ready_future(PermanentError());
  });
  auto actual = MakeTracingWriterConnection(
      internal::MakeSpan("test-span-name"), std::move(mock));
  auto status = actual->Write(WritePayload{std::string(1024, 'A')}).get();
  EXPECT_THAT(status, StatusIs(PermanentError().code()));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(SpanNamed("test-span-name"),
                        SpanWithStatus(opentelemetry::trace::StatusCode::kError,
                                       PermanentError().message()),
                        SpanHasInstrumentationScope(), SpanKindIsClient(),
                        SpanHasEvents(ExpectWrite(1, 1024)))));
}

TEST(WriterConnectionTracing, FlushError) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Flush).WillOnce([] {
    return make_ready_future(PermanentError());
  });
  auto actual = MakeTracingWriterConnection(
      internal::MakeSpan("test-span-name"), std::move(mock));
  auto status = actual->Flush(WritePayload{std::string(1024, 'A')}).get();
  EXPECT_THAT(status, StatusIs(PermanentError().code()));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(SpanNamed("test-span-name"),
                        SpanWithStatus(opentelemetry::trace::StatusCode::kError,
                                       PermanentError().message()),
                        SpanHasInstrumentationScope(), SpanKindIsClient(),
                        SpanHasEvents(ExpectFlush(1, 1024)))));
}

TEST(WriterConnectionTracing, QueryError) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Query).WillOnce([] {
    return make_ready_future(StatusOr<std::int64_t>(PermanentError()));
  });
  auto actual = MakeTracingWriterConnection(
      internal::MakeSpan("test-span-name"), std::move(mock));
  auto status = actual->Query().get();
  EXPECT_THAT(status, StatusIs(PermanentError().code()));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(SpanNamed("test-span-name"),
                        SpanWithStatus(opentelemetry::trace::StatusCode::kError,
                                       PermanentError().message()),
                        SpanHasInstrumentationScope(), SpanKindIsClient(),
                        SpanHasEvents(ExpectQuery(1)))));
}

TEST(WriterConnectionTracing, Cancel) {
  namespace sc = ::opentelemetry::semconv;
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Cancel).Times(1);
  EXPECT_CALL(*mock, Finalize).WillOnce([] {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });
  auto actual = MakeTracingWriterConnection(
      internal::MakeSpan("test-span-name"), std::move(mock));
  actual->Cancel();
  auto response = actual->Finalize({}).get();
  EXPECT_STATUS_OK(response);

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(
          SpanNamed("test-span-name"),
          SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
          SpanHasInstrumentationScope(), SpanKindIsClient(),
          SpanHasEvents(AllOf(EventNamed("gl-cpp.cancel"),
                              SpanEventAttributesAre(OTelAttribute<std::string>(
                                  sc::thread::kThreadId, _)))))));
}

TEST(WriterConnectionTracing, Close) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Close).WillOnce([] {
    return make_ready_future(Status{});
  });
  auto actual = MakeTracingWriterConnection(
      internal::MakeSpan("test-span-name"), std::move(mock));
  auto status = actual->Close(WritePayload{std::string(1024, 'A')}).get();
  EXPECT_STATUS_OK(status);

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(spans, ElementsAre(AllOf(
                         SpanNamed("test-span-name"),
                         SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
                         SpanHasInstrumentationScope(), SpanKindIsClient(),
                         SpanHasEvents(ExpectClose(1, 1024)))));
}

TEST(WriterConnectionTracing, CloseError) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Close).WillOnce([] {
    return make_ready_future(PermanentError());
  });
  auto actual = MakeTracingWriterConnection(
      internal::MakeSpan("test-span-name"), std::move(mock));
  auto status = actual->Close(WritePayload{std::string(1024, 'A')}).get();
  EXPECT_THAT(status, StatusIs(PermanentError().code()));

  auto spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(SpanNamed("test-span-name"),
                        SpanWithStatus(opentelemetry::trace::StatusCode::kError,
                                       PermanentError().message()),
                        SpanHasInstrumentationScope(), SpanKindIsClient(),
                        SpanHasEvents(ExpectClose(1, 1024)))));
}

enum class ConcurrentOp { kWrite, kFlush, kFinalize, kClose };

struct ConcurrentSentCase {
  std::string name;
  ConcurrentOp first;
  ConcurrentOp second;
  bool needs_finalize;
};

auto ExpectOp(ConcurrentOp op, std::int64_t id, std::uint64_t size) {
  switch (op) {
    case ConcurrentOp::kWrite:
      return ExpectWrite(id, size);
    case ConcurrentOp::kFlush:
      return ExpectFlush(id, size);
    case ConcurrentOp::kFinalize:
      return ExpectFinalize(id, size);
    case ConcurrentOp::kClose:
      return ExpectClose(id, size);
  }
  return ExpectWrite(id, size);
}

void ExpectMockOp(MockAsyncWriterConnection& mock, ConcurrentOp op, int times,
                  std::function<void()> const& rendezvous) {
  switch (op) {
    case ConcurrentOp::kWrite:
      EXPECT_CALL(mock, Write)
          .Times(times)
          .WillRepeatedly([rendezvous](WritePayload const&) {
            rendezvous();
            return make_ready_future(Status{});
          });
      break;
    case ConcurrentOp::kFlush:
      EXPECT_CALL(mock, Flush)
          .Times(times)
          .WillRepeatedly([rendezvous](WritePayload const&) {
            rendezvous();
            return make_ready_future(Status{});
          });
      break;
    case ConcurrentOp::kFinalize:
      EXPECT_CALL(mock, Finalize)
          .Times(times)
          .WillRepeatedly([rendezvous](WritePayload const&) {
            rendezvous();
            return make_ready_future(
                make_status_or(google::storage::v2::Object{}));
          });
      break;
    case ConcurrentOp::kClose:
      EXPECT_CALL(mock, Close)
          .Times(times)
          .WillRepeatedly([rendezvous](WritePayload const&) {
            rendezvous();
            return make_ready_future(Status{});
          });
      break;
  }
}

void InvokeOp(storage::AsyncWriterConnection& conn, ConcurrentOp op,
              WritePayload payload) {
  switch (op) {
    case ConcurrentOp::kWrite:
      EXPECT_STATUS_OK(conn.Write(std::move(payload)).get());
      break;
    case ConcurrentOp::kFlush:
      EXPECT_STATUS_OK(conn.Flush(std::move(payload)).get());
      break;
    case ConcurrentOp::kFinalize:
      EXPECT_STATUS_OK(conn.Finalize(std::move(payload)).get());
      break;
    case ConcurrentOp::kClose:
      EXPECT_STATUS_OK(conn.Close(std::move(payload)).get());
      break;
  }
}

class WriterConnectionTracingConcurrentTest
    : public ::testing::TestWithParam<ConcurrentSentCase> {};

TEST_P(WriterConnectionTracingConcurrentTest, ConcurrentSentOps) {
  ConcurrentSentCase const param = GetParam();
  auto span_catcher = InstallSpanCatcher();

  std::mutex mu;
  std::condition_variable cv;
  int arrived = 0;
  std::function<void()> rendezvous = [&] {
    std::unique_lock<std::mutex> lk(mu);
    ++arrived;
    cv.notify_all();
    cv.wait(lk, [&] { return arrived == 2; });
  };

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  if (param.first == param.second) {
    ExpectMockOp(*mock, param.first, 2, rendezvous);
  } else {
    ExpectMockOp(*mock, param.first, 1, rendezvous);
    ExpectMockOp(*mock, param.second, 1, rendezvous);
  }
  if (param.needs_finalize) {
    EXPECT_CALL(*mock, Finalize).WillOnce([](WritePayload const&) {
      return make_ready_future(make_status_or(google::storage::v2::Object{}));
    });
  }

  std::unique_ptr<storage::AsyncWriterConnection> actual =
      MakeTracingWriterConnection(internal::MakeSpan("test-span-name"),
                                  std::move(mock));

  std::thread t1([&] {
    InvokeOp(*actual, param.first, WritePayload{std::string(1024, 'A')});
  });
  std::thread t2([&] {
    InvokeOp(*actual, param.second, WritePayload{std::string(2048, 'B')});
  });
  t1.join();
  t2.join();

  if (param.needs_finalize) {
    StatusOr<google::storage::v2::Object> response = actual->Finalize({}).get();
    EXPECT_STATUS_OK(response);
  }

  std::vector<testing_util::SpanDataPtr> spans = span_catcher->GetSpans();
  if (param.needs_finalize) {
    EXPECT_THAT(
        spans,
        ElementsAre(AllOf(SpanNamed("test-span-name"),
                          SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
                          SpanHasInstrumentationScope(), SpanKindIsClient(),
                          AnyOf(SpanHasEvents(ExpectOp(param.first, 1, 1024),
                                              ExpectOp(param.second, 2, 2048),
                                              ExpectFinalize(3, 0)),
                                SpanHasEvents(ExpectOp(param.first, 2, 1024),
                                              ExpectOp(param.second, 1, 2048),
                                              ExpectFinalize(3, 0))))));
  } else {
    EXPECT_THAT(spans,
                ElementsAre(AllOf(
                    SpanNamed("test-span-name"),
                    SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
                    SpanHasInstrumentationScope(), SpanKindIsClient(),
                    AnyOf(SpanHasEvents(ExpectOp(param.first, 1, 1024),
                                        ExpectOp(param.second, 2, 2048)),
                          SpanHasEvents(ExpectOp(param.first, 2, 1024),
                                        ExpectOp(param.second, 1, 2048))))));
  }
}

INSTANTIATE_TEST_SUITE_P(
    WriterConnectionTracing, WriterConnectionTracingConcurrentTest,
    ::testing::Values(ConcurrentSentCase{"WriteAndFlush", ConcurrentOp::kWrite,
                                         ConcurrentOp::kFlush, true},
                      ConcurrentSentCase{"FlushAndFlush", ConcurrentOp::kFlush,
                                         ConcurrentOp::kFlush, true},
                      ConcurrentSentCase{"FinalizeAndFlush",
                                         ConcurrentOp::kFinalize,
                                         ConcurrentOp::kFlush, false},
                      ConcurrentSentCase{"CloseAndFlush", ConcurrentOp::kClose,
                                         ConcurrentOp::kFlush, false}),
    [](::testing::TestParamInfo<ConcurrentSentCase> const& info) {
      return info.param.name;
    });

TEST(WriterConnectionTracing, ConcurrentQuery) {
  auto span_catcher = InstallSpanCatcher();

  std::mutex mu;
  std::condition_variable cv;
  int arrived = 0;
  auto rendezvous = [&] {
    std::unique_lock<std::mutex> lk(mu);
    ++arrived;
    cv.notify_all();
    cv.wait(lk, [&] { return arrived == 2; });
  };

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Query)
      .WillOnce([&] {
        rendezvous();
        return make_ready_future(StatusOr<std::int64_t>(1024));
      })
      .WillOnce([&] {
        rendezvous();
        return make_ready_future(StatusOr<std::int64_t>(2048));
      });
  EXPECT_CALL(*mock, Finalize).WillOnce([](WritePayload const&) {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  std::unique_ptr<storage::AsyncWriterConnection> actual =
      MakeTracingWriterConnection(internal::MakeSpan("test-span-name"),
                                  std::move(mock));

  StatusOr<std::int64_t> r1;
  StatusOr<std::int64_t> r2;
  std::thread t1([&] { r1 = actual->Query().get(); });
  std::thread t2([&] { r2 = actual->Query().get(); });
  t1.join();
  t2.join();
  EXPECT_THAT((std::vector<StatusOr<std::int64_t>>{r1, r2}),
              UnorderedElementsAre(IsOkAndHolds(1024), IsOkAndHolds(2048)));

  StatusOr<google::storage::v2::Object> response = actual->Finalize({}).get();
  EXPECT_STATUS_OK(response);

  std::vector<testing_util::SpanDataPtr> spans = span_catcher->GetSpans();
  EXPECT_THAT(spans, ElementsAre(AllOf(
                         SpanNamed("test-span-name"),
                         SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
                         SpanHasInstrumentationScope(), SpanKindIsClient(),
                         SpanHasEvents(ExpectQuery(1), ExpectQuery(2),
                                       ExpectFinalize(1, 0)))));
}

TEST(WriterConnectionTracing, RepeatedConcurrentWriteAndFlush) {
  auto span_catcher = InstallSpanCatcher();
  constexpr int kRounds = 2000;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Write).WillRepeatedly([](WritePayload const&) {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, Flush).WillRepeatedly([](WritePayload const&) {
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, Finalize).WillOnce([](WritePayload const&) {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  std::unique_ptr<storage::AsyncWriterConnection> actual =
      MakeTracingWriterConnection(internal::MakeSpan("test-span-name"),
                                  std::move(mock));

  std::atomic<int> barrier{0};
  auto sync_round = [&barrier](int target) {
    barrier.fetch_add(1, std::memory_order_acq_rel);
    while (barrier.load(std::memory_order_acquire) < target) {
      std::this_thread::yield();
    }
  };

  std::thread t1([&] {
    for (int i = 0; i < kRounds; ++i) {
      sync_round(2 * (i + 1));
      Status status =
          (i % 2 == 0)
              ? actual->Write(WritePayload{std::string(1024, 'A')}).get()
              : actual->Flush(WritePayload{std::string(1024, 'A')}).get();
      EXPECT_STATUS_OK(status);
    }
  });
  std::thread t2([&] {
    for (int i = 0; i < kRounds; ++i) {
      sync_round(2 * (i + 1));
      Status status =
          (i % 2 == 0)
              ? actual->Flush(WritePayload{std::string(1024, 'B')}).get()
              : actual->Write(WritePayload{std::string(1024, 'B')}).get();
      EXPECT_STATUS_OK(status);
    }
  });
  t1.join();
  t2.join();

  StatusOr<google::storage::v2::Object> response = actual->Finalize({}).get();
  EXPECT_STATUS_OK(response);

  std::vector<testing_util::SpanDataPtr> spans = span_catcher->GetSpans();
  ASSERT_THAT(spans, ElementsAre(AllOf(
                         SpanNamed("test-span-name"),
                         SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
                         SpanHasInstrumentationScope(), SpanKindIsClient(),
                         SpanHasEvents(ExpectFinalize(2 * kRounds + 1, 0)))));
  EXPECT_EQ(spans[0]->GetEvents().size(),
            static_cast<std::size_t>(2 * kRounds + 1));
}

TEST(WriterConnectionTracing, WriteErrorWhileFlushInFlight) {
  auto span_catcher = InstallSpanCatcher();
  promise<Status> flush_promise;

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Write).WillOnce([](WritePayload const&) {
    return make_ready_future(PermanentError());
  });
  EXPECT_CALL(*mock, Flush).WillOnce([&](WritePayload const&) {
    return flush_promise.get_future();
  });

  std::unique_ptr<storage::AsyncWriterConnection> actual =
      MakeTracingWriterConnection(internal::MakeSpan("test-span-name"),
                                  std::move(mock));

  future<Status> flush_future =
      actual->Flush(WritePayload{std::string(2048, 'B')});
  Status write_status =
      actual->Write(WritePayload{std::string(1024, 'A')}).get();
  EXPECT_THAT(write_status, StatusIs(PermanentError().code()));
  EXPECT_THAT(span_catcher->GetSpans(), testing::IsEmpty());

  flush_promise.set_value(Status{});
  EXPECT_STATUS_OK(flush_future.get());

  std::vector<testing_util::SpanDataPtr> spans = span_catcher->GetSpans();
  EXPECT_THAT(spans,
              ElementsAre(AllOf(
                  SpanNamed("test-span-name"),
                  SpanWithStatus(opentelemetry::trace::StatusCode::kError,
                                 PermanentError().message()),
                  SpanHasInstrumentationScope(), SpanKindIsClient(),
                  SpanHasEvents(ExpectFlush(1, 2048), ExpectWrite(2, 1024)))));
}

TEST(WriterConnectionTracing, FirstErrorWinsWhenMultipleOpsFail) {
  auto span_catcher = InstallSpanCatcher();
  promise<Status> flush_promise;
  Status const write_error(StatusCode::kPermissionDenied, "write-failed");
  Status const flush_error(StatusCode::kUnavailable, "flush-failed");

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Write).WillOnce([write_error](WritePayload const&) {
    return make_ready_future(write_error);
  });
  EXPECT_CALL(*mock, Flush).WillOnce([&](WritePayload const&) {
    return flush_promise.get_future();
  });

  std::unique_ptr<storage::AsyncWriterConnection> actual =
      MakeTracingWriterConnection(internal::MakeSpan("test-span-name"),
                                  std::move(mock));

  future<Status> flush_future =
      actual->Flush(WritePayload{std::string(2048, 'B')});
  future<Status> write_future =
      actual->Write(WritePayload{std::string(1024, 'A')});
  ASSERT_TRUE(write_future.is_ready());
  EXPECT_THAT(write_future.get(),
              StatusIs(write_error.code(), write_error.message()));
  EXPECT_THAT(span_catcher->GetSpans(), testing::IsEmpty());

  flush_promise.set_value(flush_error);
  ASSERT_TRUE(flush_future.is_ready());
  EXPECT_THAT(flush_future.get(),
              StatusIs(flush_error.code(), flush_error.message()));

  std::vector<testing_util::SpanDataPtr> spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(
          SpanNamed("test-span-name"),
          SpanWithStatus(opentelemetry::trace::StatusCode::kError,
                         write_error.message()),
          SpanHasAttributes(OTelAttribute<std::string>(
              "gl-cpp.status_code", StatusCodeToString(write_error.code()))),
          SpanHasInstrumentationScope(), SpanKindIsClient(),
          SpanHasEvents(ExpectFlush(1, 2048), ExpectWrite(2, 1024)))));
}

TEST(WriterConnectionTracing, ReentrantFinalizeInWrite) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  std::unique_ptr<storage::AsyncWriterConnection> actual;
  EXPECT_CALL(*mock, Write).WillOnce([&](WritePayload const&) {
    StatusOr<google::storage::v2::Object> fin = actual->Finalize({}).get();
    EXPECT_STATUS_OK(fin);
    return make_ready_future(Status{});
  });
  EXPECT_CALL(*mock, Finalize).WillOnce([](WritePayload const&) {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  actual = MakeTracingWriterConnection(internal::MakeSpan("test-span-name"),
                                       std::move(mock));

  Status write_status =
      actual->Write(WritePayload{std::string(1024, 'A')}).get();
  EXPECT_STATUS_OK(write_status);

  std::vector<testing_util::SpanDataPtr> spans = span_catcher->GetSpans();
  EXPECT_THAT(spans,
              ElementsAre(AllOf(
                  SpanNamed("test-span-name"),
                  SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
                  SpanHasInstrumentationScope(), SpanKindIsClient(),
                  SpanHasEvents(ExpectWrite(1, 1024), ExpectFinalize(2, 0)))));
}

TEST(WriterConnectionTracing, FlushErrorAfterCloseSucceeds) {
  auto span_catcher = InstallSpanCatcher();
  promise<Status> flush_promise;
  Status const flush_error(StatusCode::kUnavailable, "flush-failed");

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  EXPECT_CALL(*mock, Flush).WillOnce([&](WritePayload const&) {
    return flush_promise.get_future();
  });
  EXPECT_CALL(*mock, Close).WillOnce([](WritePayload const&) {
    return make_ready_future(Status{});
  });

  std::unique_ptr<storage::AsyncWriterConnection> actual =
      MakeTracingWriterConnection(internal::MakeSpan("test-span-name"),
                                  std::move(mock));

  future<Status> flush_future =
      actual->Flush(WritePayload{std::string(2048, 'B')});
  future<Status> close_future =
      actual->Close(WritePayload{std::string(1024, 'A')});
  ASSERT_TRUE(close_future.is_ready());
  EXPECT_STATUS_OK(close_future.get());
  EXPECT_THAT(span_catcher->GetSpans(), testing::IsEmpty());

  flush_promise.set_value(flush_error);
  ASSERT_TRUE(flush_future.is_ready());
  EXPECT_THAT(flush_future.get(),
              StatusIs(flush_error.code(), flush_error.message()));

  std::vector<testing_util::SpanDataPtr> spans = span_catcher->GetSpans();
  EXPECT_THAT(
      spans,
      ElementsAre(AllOf(
          SpanNamed("test-span-name"),
          SpanWithStatus(opentelemetry::trace::StatusCode::kError,
                         flush_error.message()),
          SpanHasAttributes(OTelAttribute<std::string>(
              "gl-cpp.status_code", StatusCodeToString(flush_error.code()))),
          SpanHasInstrumentationScope(), SpanKindIsClient(),
          SpanHasEvents(ExpectFlush(1, 2048), ExpectClose(2, 1024)))));
}

TEST(WriterConnectionTracing, ReentrantFinalizeInQuery) {
  auto span_catcher = InstallSpanCatcher();

  auto mock = std::make_unique<MockAsyncWriterConnection>();
  std::unique_ptr<storage::AsyncWriterConnection> actual;
  EXPECT_CALL(*mock, Query).WillOnce([&] {
    future<StatusOr<google::storage::v2::Object>> fin_future =
        actual->Finalize({});
    EXPECT_TRUE(fin_future.is_ready());
    if (fin_future.is_ready()) {
      EXPECT_STATUS_OK(fin_future.get());
    }
    EXPECT_THAT(span_catcher->GetSpans(), testing::IsEmpty());
    return make_ready_future(StatusOr<std::int64_t>(1024));
  });
  EXPECT_CALL(*mock, Finalize).WillOnce([](WritePayload const&) {
    return make_ready_future(make_status_or(google::storage::v2::Object{}));
  });

  actual = MakeTracingWriterConnection(internal::MakeSpan("test-span-name"),
                                       std::move(mock));

  future<StatusOr<std::int64_t>> query_future = actual->Query();
  ASSERT_TRUE(query_future.is_ready());
  EXPECT_THAT(query_future.get(), IsOkAndHolds(1024));

  std::vector<testing_util::SpanDataPtr> spans = span_catcher->GetSpans();
  EXPECT_THAT(spans, ElementsAre(AllOf(
                         SpanNamed("test-span-name"),
                         SpanWithStatus(opentelemetry::trace::StatusCode::kOk),
                         SpanHasInstrumentationScope(), SpanKindIsClient(),
                         SpanHasEvents(ExpectFinalize(1, 0), ExpectQuery(1)))));
}

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

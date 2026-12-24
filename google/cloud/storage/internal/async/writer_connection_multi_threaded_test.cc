// Copyright 2026 Google LLC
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

#include "google/cloud/storage/internal/async/writer_connection_buffered.h"
#include "google/cloud/storage/internal/async/writer_connection_impl.h"
#include "google/cloud/storage/internal/async/writer_connection_resumed.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/hash_function_impl.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/detect_sanitizers.h"
#include "google/cloud/testing_util/status_matchers.h"
#include <gmock/gmock.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {

using ::google::cloud::storage::AsyncWriterConnection;
using ::google::cloud::storage::WritePayload;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::StatusIs;
using ConnPtr = std::unique_ptr<AsyncWriterConnection>;
using Object = google::storage::v2::Object;
using Request = google::storage::v2::BidiWriteObjectRequest;
using Response = google::storage::v2::BidiWriteObjectResponse;
using OptResp = std::optional<Response>;
using WriteRes = WriteObject::WriteResult;

auto constexpr kWatchdog = std::chrono::seconds(30);
std::size_t constexpr kChunk = 48;
#ifdef GOOGLE_CLOUD_CPP_HAVE_SANITIZER
int constexpr kRuns = 4;
std::size_t constexpr kThreads = 2;
std::size_t constexpr kWrites = 8;
#else
int constexpr kRuns = 16;
std::size_t constexpr kThreads = 4;
std::size_t constexpr kWrites = 20;
#endif  // GOOGLE_CLOUD_CPP_HAVE_SANITIZER

template <typename T>
T WaitReady(future<T> f) {
  if (f.wait_for(kWatchdog) == std::future_status::ready) return f.get();
  ADD_FAILURE() << "future timed out";
  return T(Status(StatusCode::kDeadlineExceeded, "watchdog expired"));
}
WritePayload Chunk(char c) { return WritePayload(std::string(kChunk, c)); }
Object MakeObject(std::int64_t size) {
  Object o;
  o.set_bucket("projects/_/buckets/test-bucket");
  o.set_name("test-object");
  o.set_generation(1);
  o.set_size(size);
  return o;
}
Request MakeRequest(bool appendable) {
  Request r;
  if (!appendable) {
    r.set_upload_id("test-upload-id");
    return r;
  }
  *r.mutable_write_object_spec()->mutable_resource() = MakeObject(0);
  r.mutable_write_object_spec()->set_appendable(true);
  return r;
}
struct StreamState {
  std::mutex mu;
  bool closed = false;
  Status status;
  std::deque<Response> responses;
};

struct FakeStreamServer {
  FakeStreamServer(int drops, bool drop_terminal)
      : drops_(drops), drop_terminal_(drop_terminal), worker_([this] {
          for (std::unique_lock<std::mutex> lk(mu_);;) {
            cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
            if (q_.empty()) return;
            std::function<void()> task = std::move(q_.front());
            q_.pop_front();
            lk.unlock();
            task();
            lk.lock();
          }
        }) {}
  ~FakeStreamServer() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      stop_ = true;
      cv_.notify_one();
    }
    worker_.join();
  }
  template <typename T, typename Fn>
  future<T> Post(Fn fn) {
    auto p = std::make_shared<promise<T>>();
    future<T> f = p->get_future();
    std::lock_guard<std::mutex> lk(mu_);
    q_.push_back([fn = std::move(fn), p]() mutable { p->set_value(fn()); });
    cv_.notify_one();
    return f;
  }
  bool HandleWrite(StreamState& st, Request const& req, bool last) {
    std::lock_guard<std::mutex> lk(st.mu);
    if (st.closed) return false;
    int const call = ++writes;
    bool const terminal = req.finish_write() || last;
    if (drops_ > 0 && (!terminal || drop_terminal_) &&
        (drops_ == 1 || call % 2 == 0)) {
      --drops_;
      st.closed = true;
      st.status = TransientError();
      return false;
    }
    auto const n =
        static_cast<std::int64_t>(GetContent(req.checksummed_data()).size());
    recv_ = std::max(recv_, req.write_offset() + n);
    if (terminal || req.flush() || req.state_lookup()) {
      persisted.store(recv_);
      Response& r = st.responses.emplace_back();
      if (req.finish_write())
        *r.mutable_resource() = MakeObject(recv_);
      else {
        r.set_persisted_size(recv_);
        r.mutable_write_handle()->set_handle(Handle());
      }
    }
    return true;
  }
  std::string Handle() { return "h-" + std::to_string(++hseq_); }
  std::atomic<int> writes{0};
  std::atomic<int> reconnects{0};
  std::atomic<std::int64_t> persisted{0};
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> q_;
  bool stop_ = false;
  int drops_ = 0;
  bool drop_terminal_ = false;
  std::int64_t recv_ = 0;
  int hseq_ = 0;
  std::thread worker_;
};
struct FakeStreamingRpc : AsyncWriterConnectionImpl::StreamingRpc {
  explicit FakeStreamingRpc(FakeStreamServer* s)
      : s_(s), st_(std::make_shared<StreamState>()) {}
  void Cancel() override {
    std::lock_guard<std::mutex> lk(st_->mu);
    st_->closed = true;
    if (st_->status.ok()) st_->status = Status(StatusCode::kCancelled, "c");
  }
  future<bool> Start() override { return make_ready_future(true); }
  future<bool> StartWithCorkedInitialMetadata() override {
    return make_ready_future(true);
  }
  future<bool> WritesDone() override { return make_ready_future(true); }
  RpcMetadata GetRequestMetadata() const override { return {{{"x", "1"}}, {}}; }
  future<bool> Write(Request const& req, grpc::WriteOptions w) override {
    return s_->Post<bool>([s = s_, st = st_, req, last = w.is_last_message()] {
      return s->HandleWrite(*st, req, last);
    });
  }
  future<OptResp> Read() override {
    return s_->Post<OptResp>([st = st_] {
      std::lock_guard<std::mutex> lk(st->mu);
      if (st->closed || st->responses.empty()) return OptResp{};
      Response r = std::move(st->responses.front());
      st->responses.pop_front();
      return OptResp(std::move(r));
    });
  }
  future<Status> Finish() override {
    return s_->Post<Status>([st = st_] {
      std::lock_guard<std::mutex> lk(st->mu);
      return st->status;
    });
  }
  FakeStreamServer* s_;
  std::shared_ptr<StreamState> st_;
};
ConnPtr MakeImpl(FakeStreamServer& s, internal::ImmutableOptions const& o,
                 bool appendable, bool first) {
  return std::make_unique<AsyncWriterConnectionImpl>(
      o, MakeRequest(appendable), std::make_unique<FakeStreamingRpc>(&s),
      storage::internal::CreateNullHashFunction(), s.persisted.load(), first);
}
struct Observer {
  Observer(AsyncWriterConnection& w, std::string id, std::int64_t max, bool q)
      : t_([&, id = std::move(id), max, q] { err_ = Run(w, id, max, q); }) {}
  ~Observer() { Join(); }
  std::string const& Join() {
    stop_.store(true);
    if (t_.joinable()) t_.join();
    return err_;
  }
  std::string Run(AsyncWriterConnection& w, std::string const& id,
                  std::int64_t max, bool q) {
    std::int64_t prev = 0;
    bool saw_obj = false;
    for (;;) {
      bool const last = stop_.load();
      if (w.UploadId() != id || w.GetRequestMetadata().headers.empty()) {
        return "meta";
      }
      std::variant<std::int64_t, Object> st = w.PersistedState();
      bool const obj = std::holds_alternative<Object>(st);
      std::int64_t const cur =
          obj ? std::get<Object>(st).size() : std::get<0>(st);
      if ((!obj && saw_obj) || cur < prev || cur > max) return "state";
      saw_obj = saw_obj || obj;
      prev = cur;
      (void)w.WriteHandle();
      if (q) {
        StatusOr<std::int64_t> qv = WaitReady(w.Query());
        if (!qv.ok() || *qv < 0 || *qv > max) return "query";
      }
      if (last) return {};
      std::this_thread::yield();
    }
  }
  std::atomic<bool> stop_{false};
  std::string err_;
  std::thread t_;
};

ConnPtr MakeWriter(bool resumed, FakeStreamServer& s) {
  Options opts = Options{}
                     .set<storage::BufferedUploadLwmOption>(64)
                     .set<storage::BufferedUploadHwmOption>(128);
  internal::ImmutableOptions imm = internal::MakeImmutableOptions(opts);
  if (!resumed) {
    return MakeWriterConnectionBuffered(
        [&s, imm] {
          return s.Post<StatusOr<ConnPtr>>([&s, imm] {
            ++s.reconnects;
            return StatusOr<ConnPtr>(MakeImpl(s, imm, false, false));
          });
        },
        MakeImpl(s, imm, false, false), opts);
  }
  Response first;
  *first.mutable_resource() = MakeObject(0);
  first.mutable_write_handle()->set_handle("h-0");
  return MakeWriterConnectionResumed(
      [&s](Request) {
        return s.Post<StatusOr<WriteRes>>([&s] {
          ++s.reconnects;
          WriteRes r{std::make_unique<FakeStreamingRpc>(&s), {}};
          r.first_response.set_persisted_size(s.persisted.load());
          r.first_response.mutable_write_handle()->set_handle(s.Handle());
          return StatusOr<WriteRes>(std::move(r));
        });
      },
      MakeImpl(s, imm, true, false), MakeRequest(true),
      storage::internal::CreateNullHashFunction(), first, opts);
}

TEST(AsyncWriterConnectionImplMultiThreadedTest, SerializedOpsAndStreamDrop) {
  auto const total = static_cast<std::int64_t>(kWrites * kChunk);
  internal::ImmutableOptions const imm = internal::MakeImmutableOptions({});
  for (int run = 0; run != kRuns; ++run) {
    FakeStreamServer server(0, false);
    ConnPtr w = MakeImpl(server, imm, false, true);
    Observer obs(*w, "test-upload-id", total, false);
    for (std::size_t i = 0; i != kWrites; ++i) {
      future<Status> f = i % 2 ? w->Flush(Chunk('b')) : w->Write(Chunk('a'));
      ASSERT_THAT(WaitReady(std::move(f)), IsOk());
      ASSERT_THAT(WaitReady(w->Query()), IsOk());
    }
    StatusOr<Object> obj = WaitReady(w->Finalize(WritePayload{}));
    ASSERT_THAT(obj, IsOk());
    EXPECT_EQ(obj->size(), total);
    ASSERT_TRUE(std::holds_alternative<Object>(w->PersistedState()));
    EXPECT_EQ(std::get<Object>(w->PersistedState()).size(), total);
    EXPECT_THAT(obs.Join(), testing::IsEmpty());
  }
  auto const close_total = static_cast<std::int64_t>(kChunk * 2);
  for (bool drop : {false, true}) {
    FakeStreamServer server(drop ? 1 : 0, drop);
    ConnPtr w = MakeImpl(server, imm, false, true);
    Observer obs(*w, "test-upload-id", close_total, false);
    if (drop) {
      EXPECT_THAT(WaitReady(w->Flush(Chunk('e'))),
                  StatusIs(TransientError().code()));
    } else {
      ASSERT_THAT(WaitReady(w->Write(Chunk('c'))), IsOk());
      ASSERT_THAT(WaitReady(w->Close(Chunk('d'))), IsOk());
      EXPECT_EQ(server.persisted.load(), close_total);
    }
    EXPECT_THAT(obs.Join(), testing::IsEmpty());
  }
}
struct BufferedWriterMultiThreadedTest : testing::TestWithParam<bool> {};
void RunStress(bool resumed, bool finalize, bool cancel) {
  auto const total = static_cast<std::int64_t>(kThreads * kWrites * kChunk);
  std::string const id = resumed ? "" : "test-upload-id";
  testing::Matcher<Status> const ok =
      cancel ? testing::Matcher<Status>(
                   testing::AnyOf(IsOk(), StatusIs(StatusCode::kCancelled),
                                  StatusIs(TransientError().code())))
             : testing::Matcher<Status>(IsOk());
  for (int run = 0; run != kRuns; ++run) {
    FakeStreamServer server(2, cancel);
    ConnPtr w = MakeWriter(resumed, server);
    Observer obs(*w, id, total, true);
    std::atomic<bool> done{false};
    std::thread canceller;
    if (cancel) {
      canceller = std::thread([&] {
        while (server.writes == 0 && !done) std::this_thread::yield();
        w->Cancel();
      });
    }
    std::vector<future<Status>> futs(kThreads * kWrites);
    std::vector<std::thread> workers;
    for (std::size_t t = 0; t != kThreads; ++t) {
      workers.emplace_back([&, t] {
        for (std::size_t i = 0; i != kWrites; ++i) {
          future<Status> f =
              i % 3 ? w->Write(Chunk('b')) : w->Flush(Chunk('a'));
          if (i == kWrites / 2) (void)f.wait_for(kWatchdog);
          futs[(t * kWrites) + i] = std::move(f);
          std::this_thread::yield();
        }
      });
    }
    for (std::thread& th : workers) th.join();
    done.store(true);
    if (canceller.joinable()) canceller.join();
    if (finalize) {
      StatusOr<Object> obj = WaitReady(w->Finalize(WritePayload{}));
      ASSERT_THAT(obj, IsOk());
      EXPECT_EQ(obj->size(), total);
      EXPECT_GE(server.reconnects.load(), 1);
    } else {
      EXPECT_THAT(WaitReady(w->Close(WritePayload{})), ok);
      if (!cancel) {
        EXPECT_EQ(server.persisted.load(), total);
        EXPECT_GE(server.reconnects.load(), 1);
      }
    }
    for (future<Status>& f : futs) EXPECT_THAT(WaitReady(std::move(f)), ok);
    EXPECT_THAT(obs.Join(), testing::IsEmpty());
  }
}

TEST_P(BufferedWriterMultiThreadedTest, ConcurrentWritesAndFinalize) {
  RunStress(GetParam(), true, false);
}
TEST_P(BufferedWriterMultiThreadedTest, ConcurrentWritesCloseAndCancel) {
  RunStress(GetParam(), false, false);
  RunStress(GetParam(), false, true);
}

INSTANTIATE_TEST_SUITE_P(Writers, BufferedWriterMultiThreadedTest,
                         ::testing::Bool(),
                         [](testing::TestParamInfo<bool> const& i) {
                           return i.param ? "Resumed" : "Buffered";
                         });

}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

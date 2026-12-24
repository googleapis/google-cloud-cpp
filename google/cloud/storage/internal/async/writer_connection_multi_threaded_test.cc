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

#include "google/cloud/storage/async/writer_connection.h"
#include "google/cloud/storage/internal/async/write_object.h"
#include "google/cloud/storage/internal/async/writer_connection_buffered.h"
#include "google/cloud/storage/internal/async/writer_connection_impl.h"
#include "google/cloud/storage/internal/async/writer_connection_resumed.h"
#include "google/cloud/storage/internal/crc32c.h"
#include "google/cloud/storage/internal/grpc/ctype_cord_workaround.h"
#include "google/cloud/storage/internal/hash_function_impl.h"
#include "google/cloud/storage/testing/canonical_errors.h"
#include "google/cloud/storage/testing/detect_sanitizers.h"
#include "google/cloud/future.h"
#include "google/cloud/options.h"
#include "google/cloud/rpc_metadata.h"
#include "google/cloud/status.h"
#include "google/cloud/status_or.h"
#include "google/cloud/testing_util/status_matchers.h"
#include "google/storage/v2/storage.pb.h"
#include <gmock/gmock.h>
#include <grpcpp/grpcpp.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace google {
namespace cloud {
namespace storage_internal {
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_BEGIN
namespace {
using ::google::cloud::storage::AsyncWriterConnection;
using ::google::cloud::storage::WritePayload;
using ::google::cloud::storage::internal::CreateNullHashFunction;
using ::google::cloud::storage::testing::canonical_errors::TransientError;
using ::google::cloud::testing_util::IsOk;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AnyOf;
using ::testing::Matcher;
using Clock = std::chrono::steady_clock;
using ConnPtr = std::unique_ptr<AsyncWriterConnection>;
using Object = google::storage::v2::Object;
using Request = google::storage::v2::BidiWriteObjectRequest;
using Response = google::storage::v2::BidiWriteObjectResponse;
using OptResp = std::optional<Response>;
using WriteRes = WriteObject::WriteResult;
auto constexpr kWatchdog = std::chrono::seconds(30);
std::size_t constexpr kChunk = 48;
#ifdef GOOGLE_CLOUD_CPP_HAVE_SANITIZER
std::size_t constexpr kRuns = 4, kThreads = 2, kWrites = 8;
#else
std::size_t constexpr kRuns = 16, kThreads = 4, kWrites = 20;
#endif  // GOOGLE_CLOUD_CPP_HAVE_SANITIZER
std::ptrdiff_t constexpr kExpA = kThreads * ((kWrites + 2) / 3) * kChunk;
template <typename T>
T Wait(future<T> f, Clock::time_point dl) {
  if (f.wait_until(dl) == std::future_status::ready) return f.get();
  ADD_FAILURE() << "future timed out";
  return T(Status(StatusCode::kDeadlineExceeded, "watchdog expired"));
}
WritePayload Chunk(char c) { return WritePayload(std::string(kChunk, c)); }
Object MakeObject(std::int64_t size) {
  Object o;
  o.set_bucket("projects/_/buckets/b");
  o.set_name("o");
  o.set_generation(1);
  o.set_size(size);
  return o;
}
enum class DropMode { kNone, kMid, kTerm };
struct StreamState {
  explicit StreamState(std::int64_t offset) : next_offset(offset) {}
  bool Fail(StatusCode c) {
    closed = true;
    buffered.clear();
    if (status.ok()) status = Status(c, "err");
    return false;
  }
  std::mutex mu;
  bool closed = false;
  Status status;
  std::int64_t next_offset = 0;
  std::string buffered;
  std::deque<Response> responses;
};
struct FakeStreamServer {
  explicit FakeStreamServer(DropMode m)
      : mode_(m),
        drops_(m == DropMode::kMid ? 2 : (m == DropMode::kTerm)),
        worker_([this] {
          for (std::unique_lock<std::mutex> lk(mu_);;) {
            cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
            if (q_.empty()) return;
            std::function<void()> task = std::move(q_.front());
            q_.pop_front();
            lk.unlock();
            task();
            task = nullptr;
            lk.lock();
          }
        }) {}
  ~FakeStreamServer() {
    std::unique_lock<std::mutex> lk(mu_);
    stop_ = true;
    lk.unlock();
    cv_.notify_one();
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
    bool const term = req.finish_write() || last;
    if (drops_ > 0 &&
        (mode_ == DropMode::kTerm ? term : !term && call % 2 == 0)) {
      --drops_;
      return st.Fail(TransientError().code());
    }
    if (req.write_offset() != st.next_offset)
      return st.Fail(StatusCode::kInvalidArgument);
    google::storage::v2::ChecksummedData const& cd = req.checksummed_data();
    std::string bytes(GetContent(cd));
    if (cd.has_crc32c() && cd.crc32c() != Crc32c(bytes))
      return st.Fail(StatusCode::kDataLoss);
    st.buffered.append(bytes);
    st.next_offset += static_cast<std::int64_t>(bytes.size());
    if (!term && !req.flush() && !req.state_lookup()) return true;
    std::size_t const n = term ? st.buffered.size() : st.buffered.size() / 2;
    std::lock_guard<std::mutex> dlk(mu_);
    persisted_data_.append(st.buffered, 0, n);
    st.buffered.erase(0, n);
    persisted.store(static_cast<std::int64_t>(persisted_data_.size()));
    Response& r = st.responses.emplace_back();
    if (req.finish_write())
      *r.mutable_resource() = MakeObject(persisted);
    else {
      r.set_persisted_size(persisted);
      r.mutable_write_handle()->set_handle(Handle());
    }
    return true;
  }
  std::string Handle() { return "h-" + std::to_string(++hseq_); }
  std::string PersistedData() {
    std::lock_guard<std::mutex> lk(mu_);
    return persisted_data_;
  }
  std::atomic<int> writes{0}, reconnects{0};
  std::atomic<std::int64_t> persisted{0};
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> q_;
  bool stop_ = false;
  DropMode mode_ = DropMode::kNone;
  int drops_ = 0, hseq_ = 0;
  std::string persisted_data_;
  std::thread worker_;
};
struct FakeStreamingRpc : AsyncWriterConnectionImpl::StreamingRpc {
  explicit FakeStreamingRpc(FakeStreamServer* s)
      : s_(s), st_(std::make_shared<StreamState>(s->persisted.load())) {}
  void Cancel() override {
    std::lock_guard<std::mutex> lk(st_->mu);
    st_->Fail(StatusCode::kCancelled);
  }
  future<bool> Start() override { return make_ready_future(true); }
  future<bool> StartWithCorkedInitialMetadata() override {
    return make_ready_future(true);
  }
  future<bool> WritesDone() override { return make_ready_future(true); }
  RpcMetadata GetRequestMetadata() const override { return {{{"x", "1"}}, {}}; }
  future<bool> Write(Request const& req, grpc::WriteOptions w) override {
    return s_->Post<bool>([s = s_, st = st_, req, l = w.is_last_message()] {
      return s->HandleWrite(*st, req, l);
    });
  }
  future<OptResp> Read() override {
    return s_->Post<OptResp>([st = st_] {
      std::lock_guard<std::mutex> lk(st->mu);
      if (st->closed || st->responses.empty()) return OptResp{};
      OptResp r(std::move(st->responses.front()));
      st->responses.pop_front();
      return r;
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
ConnPtr MakeImpl(FakeStreamServer& s, internal::ImmutableOptions const& o) {
  Request r;
  r.set_upload_id("u");
  return std::make_unique<AsyncWriterConnectionImpl>(
      o, std::move(r), std::make_unique<FakeStreamingRpc>(&s),
      CreateNullHashFunction(), s.persisted.load(), true);
}
struct Observer {
  Observer(AsyncWriterConnection& w, std::string id, std::int64_t max, bool res)
      : t_([&, id = std::move(id), max, res] {
          err_ = Run(w, id, max, res);
          ready_ = true;
        }) {
    while (!ready_) std::this_thread::yield();
  }
  ~Observer() { Join(); }
  std::string const& Join() {
    stop_ = true;
    if (t_.joinable()) t_.join();
    return err_;
  }
  std::string Run(AsyncWriterConnection& w, std::string const& id,
                  std::int64_t max, bool res) {
    std::int64_t prev = 0;
    bool saw_int = !res, saw_final = false;
    for (;;) {
      bool const last = stop_.load();
      if (w.UploadId() != id || w.GetRequestMetadata().headers.empty())
        return "m";
      std::variant<std::int64_t, Object> st = w.PersistedState();
      bool const obj = std::holds_alternative<Object>(st);
      std::int64_t c = obj ? std::get<Object>(st).size() : std::get<0>(st);
      if ((!obj && saw_final) || c < prev || c > max) return "state";
      saw_final |= obj && saw_int;
      saw_int |= !obj;
      prev = c;
      std::optional<google::storage::v2::BidiWriteHandle> h = w.WriteHandle();
      if ((res && !h) || (h && h->handle().empty())) return "handle";
      StatusOr<std::int64_t> qv = Wait(w.Query(), Clock::now() + kWatchdog);
      if (!qv.ok() || *qv < 0 || *qv > max) return "query";
      ready_ = true;
      if (last) return {};
      std::this_thread::yield();
    }
  }
  std::atomic<bool> ready_{false}, stop_{false};
  std::string err_;
  std::thread t_;
};
enum class Kind { kResumed, kBuffered };
enum class Term { kFinalize, kClose };
enum class Fault { kMidDrop, kTermDrop, kCancel, kRace };
ConnPtr MakeWriter(Kind kind, FakeStreamServer& s) {
  Options opts = Options{}
                     .set<storage::BufferedUploadLwmOption>(64)
                     .set<storage::BufferedUploadHwmOption>(128);
  internal::ImmutableOptions imm = internal::MakeImmutableOptions(opts);
  if (kind == Kind::kBuffered)
    return MakeWriterConnectionBuffered(
        [&s, imm] {
          return s.Post<StatusOr<ConnPtr>>([&s, imm] {
            ++s.reconnects;
            return MakeImpl(s, imm);
          });
        },
        MakeImpl(s, imm), opts);
  Response first;
  *first.mutable_resource() = MakeObject(0);
  first.mutable_write_handle()->set_handle("h-0");
  Request init;
  *init.mutable_write_object_spec()->mutable_resource() = MakeObject(0);
  init.mutable_write_object_spec()->set_appendable(true);
  return MakeWriterConnectionResumed(
      [&s](Request req) {
        return s.Post<StatusOr<WriteRes>>([&s, req = std::move(req)] {
          google::storage::v2::AppendObjectSpec const& sp =
              req.append_object_spec();
          if (sp.bucket() != "projects/_/buckets/b" || sp.object() != "o" ||
              sp.generation() != 1 || sp.write_handle().handle().empty())
            return StatusOr<WriteRes>(Status(StatusCode::kInvalidArgument, ""));
          ++s.reconnects;
          WriteRes r{std::make_unique<FakeStreamingRpc>(&s), {}};
          r.first_response.set_persisted_size(s.persisted);
          r.first_response.mutable_write_handle()->set_handle(s.Handle());
          return StatusOr<WriteRes>(std::move(r));
        });
      },
      std::make_unique<AsyncWriterConnectionImpl>(
          imm, init, std::make_unique<FakeStreamingRpc>(&s),
          CreateNullHashFunction(), first.resource(), false),
      init, CreateNullHashFunction(), first, opts);
}
TEST(AsyncWriterConnectionImplMultiThreadedTest, SerializedOpsAndStreamDrop) {
  auto const total = static_cast<std::int64_t>(kWrites * kChunk);
  auto const two = static_cast<std::int64_t>(kChunk * 2);
  internal::ImmutableOptions const imm = internal::MakeImmutableOptions({});
  std::string exp;
  for (std::size_t i = 0; i != kWrites; ++i)
    exp.append(kChunk, i % 2 ? 'b' : 'a');
  auto run_case = [&](DropMode dm, std::int64_t max, auto fn) {
    FakeStreamServer server(dm);
    ConnPtr w = MakeImpl(server, imm);
    Observer obs(*w, "u", max, false);
    fn(server, *w);
    EXPECT_THAT(obs.Join(), testing::IsEmpty());
  };
  for (std::size_t run = 0; run != kRuns; ++run) {
    Clock::time_point const dl = Clock::now() + kWatchdog;
    run_case(DropMode::kNone, total, [&](FakeStreamServer& s, auto& w) {
      for (std::size_t i = 0; i != kWrites; ++i)
        ASSERT_THAT(Wait(i % 2 ? w.Flush(Chunk('b')) : w.Write(Chunk('a')), dl),
                    IsOk());
      StatusOr<Object> o = Wait(w.Finalize(WritePayload{}), dl);
      ASSERT_THAT(o, IsOk());
      EXPECT_EQ(o->size(), total);
      EXPECT_EQ(s.PersistedData(), exp);
      ASSERT_TRUE(std::holds_alternative<Object>(w.PersistedState()));
      EXPECT_EQ(std::get<Object>(w.PersistedState()).size(), total);
    });
    run_case(DropMode::kNone, two, [&](FakeStreamServer& s, auto& w) {
      ASSERT_THAT(Wait(w.Write(Chunk('a')), dl), IsOk());
      ASSERT_THAT(Wait(w.Close(Chunk('b')), dl), IsOk());
      EXPECT_EQ(s.PersistedData(), exp.substr(0, kChunk * 2));
    });
    run_case(DropMode::kTerm, two, [&](FakeStreamServer&, auto& w) {
      ASSERT_THAT(Wait(w.Write(Chunk('c')), dl), IsOk());
      EXPECT_THAT(run % 2 ? Wait(w.Close(Chunk('d')), dl)
                          : Wait(w.Finalize(Chunk('d')), dl).status(),
                  StatusIs(TransientError().code()));
    });
    run_case(DropMode::kNone, two, [&](FakeStreamServer& s, auto& w) {
      std::thread c([&] { w.Cancel(); });
      Status st = Wait(w.Close(Chunk('e')), dl);
      c.join();
      EXPECT_THAT(st, AnyOf(IsOk(), StatusIs(StatusCode::kCancelled)));
      EXPECT_THAT(s.persisted.load(), AnyOf(0, two / 2));
      EXPECT_TRUE(!st.ok() || s.persisted == two / 2);
    });
  }
}
struct WriterConnectionMultiThreadedTest : testing::TestWithParam<Kind> {};
void RunStress(Kind kind, Term term, Fault fault) {
  bool const res = kind == Kind::kResumed;
  auto const total = static_cast<std::int64_t>(kThreads * kWrites * kChunk);
  bool const cancel = fault == Fault::kCancel || fault == Fault::kRace;
  StatusCode const kc = StatusCode::kCancelled, ku = TransientError().code();
  DropMode dm = fault == Fault::kMidDrop ? DropMode::kMid : DropMode::kNone;
  Matcher<Status> fut_ok = IsOk(), term_ok = IsOk();
  if (fault == Fault::kTermDrop) {
    dm = DropMode::kTerm;
    fut_ok = AnyOf(IsOk(), StatusIs(ku));
    term_ok = StatusIs(ku);
  } else if (cancel) {
    fut_ok = AnyOf(IsOk(), StatusIs(kc));
    term_ok = fault == Fault::kCancel ? Matcher<Status>(StatusIs(kc)) : fut_ok;
  }
  for (std::size_t run = 0; run != kRuns; ++run) {
    FakeStreamServer server(dm);
    ConnPtr w = MakeWriter(kind, server);
    Observer obs(*w, res ? "" : "u", total, res);
    std::atomic<bool> done{false};
    std::thread c;
    if (fault == Fault::kCancel)
      c = std::thread([&] {
        while (server.writes == 0 && !done) std::this_thread::yield();
        w->Cancel();
      });
    std::vector<future<Status>> futs(kThreads * kWrites);
    std::vector<std::thread> workers;
    for (std::size_t t = 0; t != kThreads; ++t)
      workers.emplace_back([&, t] {
        for (std::size_t i = 0; i != kWrites; ++i) {
          future<Status>& slot = futs[(t * kWrites) + i];
          slot = i % 3 ? w->Write(Chunk('b')) : w->Flush(Chunk('a'));
          if (i == kWrites / 2) (void)slot.wait_for(kWatchdog);
          std::this_thread::yield();
        }
      });
    for (std::thread& th : workers) th.join();
    done = true;
    if (c.joinable()) c.join();
    if (fault == Fault::kRace) c = std::thread([&] { w->Cancel(); });
    Clock::time_point const dl = Clock::now() + kWatchdog;
    StatusOr<Object> o = term == Term::kFinalize
                             ? Wait(w->Finalize(WritePayload{}), dl)
                             : StatusOr<Object>(MakeObject(0));
    Status st = term == Term::kFinalize ? o.status()
                                        : Wait(w->Close(WritePayload{}), dl);
    std::int64_t const sz =
        term == Term::kFinalize ? (o ? o->size() : 0) : server.persisted.load();
    if (c.joinable()) c.join();
    ASSERT_THAT(st, term_ok);
    if (st.ok()) {
      std::string d = server.PersistedData();
      EXPECT_EQ(sz, total);
      EXPECT_EQ(d.size(), kThreads * kWrites * kChunk);
      EXPECT_EQ(std::count(d.begin(), d.end(), 'a'), kExpA);
      EXPECT_EQ(std::count(d.begin(), d.end(), 'b'), total - kExpA);
    }
    EXPECT_EQ(server.reconnects == 0, cancel);
    for (future<Status>& f : futs) ASSERT_THAT(Wait(std::move(f), dl), fut_ok);
    EXPECT_THAT(obs.Join(), testing::IsEmpty());
  }
}
TEST_P(WriterConnectionMultiThreadedTest, ConcurrentWritesDropsAndCancel) {
  for (Term t : {Term::kFinalize, Term::kClose})
    for (Fault f :
         {Fault::kMidDrop, Fault::kTermDrop, Fault::kCancel, Fault::kRace})
      RunStress(GetParam(), t, f);
}
INSTANTIATE_TEST_SUITE_P(Writers, WriterConnectionMultiThreadedTest,
                         testing::Values(Kind::kResumed, Kind::kBuffered),
                         [](testing::TestParamInfo<Kind> const& i) {
                           return i.param == Kind::kResumed ? "Resumed"
                                                            : "Buffered";
                         });
}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

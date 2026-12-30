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
#include <string_view>
#include <thread>
#include <tuple>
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
using ::google::cloud::testing_util::IsOkAndHolds;
using ::google::cloud::testing_util::StatusIs;
using ::testing::AnyOf;
using ::testing::Eq;
using ::testing::IsEmpty;
using ::testing::Matcher;
using ::testing::Not;
using Clock = std::chrono::steady_clock;
using ConnPtr = std::unique_ptr<AsyncWriterConnection>;
using HandleProto = google::storage::v2::BidiWriteHandle;
using Object = google::storage::v2::Object;
using Request = google::storage::v2::BidiWriteObjectRequest;
using Response = google::storage::v2::BidiWriteObjectResponse;
using WriteRes = WriteObject::WriteResult;
auto constexpr kWatchdog = std::chrono::seconds(30);
std::size_t constexpr kChunk = 48;
#ifdef GOOGLE_CLOUD_CPP_HAVE_SANITIZER
std::size_t constexpr kRuns = 4, kThreads = 2, kWrites = 8;
#else
std::size_t constexpr kRuns = 16, kThreads = 4, kWrites = 20;
#endif  // GOOGLE_CLOUD_CPP_HAVE_SANITIZER
static_assert(kThreads <= 10 && kWrites <= 26, "chunk tags assume <= 10x26");
auto constexpr kTotal = static_cast<std::int64_t>(kThreads * kWrites * kChunk);
template <typename T>
T Wait(future<T> f, Clock::time_point dl) {
  if (f.wait_until(dl) == std::future_status::ready) return f.get();
  ADD_FAILURE() << "future timed out";
  return T(Status(StatusCode::kDeadlineExceeded, "watchdog expired"));
}
template <typename Fn>
struct CleanupGuard {
  explicit CleanupGuard(Fn fn) : fn_(std::move(fn)) {}
  ~CleanupGuard() { fn_(); }
  CleanupGuard(CleanupGuard const&) = delete;
  CleanupGuard& operator=(CleanupGuard const&) = delete;
  Fn fn_;
};
WritePayload Chunk(char c) { return WritePayload(std::string(kChunk, c)); }
std::string TaggedBytes(std::size_t worker, std::size_t seq) {
  char const fill = static_cast<char>('a' + ((worker * kWrites + seq) % 26));
  std::string s(kChunk, fill);
  s[0] = static_cast<char>('0' + worker);
  s[1] = static_cast<char>('A' + seq);
  return s;
}
WritePayload TaggedChunk(std::size_t worker, std::size_t seq) {
  return WritePayload(TaggedBytes(worker, seq));
}
void VerifyPerWorkerChunks(std::string const& data, std::size_t workers,
                           std::size_t writes_per_worker) {
  ASSERT_EQ(data.size(), workers * writes_per_worker * kChunk);
  std::vector<std::size_t> next_seq(workers, 0);
  for (std::size_t off = 0; off != data.size(); off += kChunk) {
    std::string_view const chunk(data.data() + off, kChunk);
    ASSERT_GE(chunk[0], '0');
    auto const w = static_cast<std::size_t>(chunk[0] - '0');
    ASSERT_LT(w, workers) << "bad worker id at offset " << off;
    std::size_t const seq = next_seq[w]++;
    ASSERT_LT(seq, writes_per_worker) << "extra chunk for worker " << w;
    EXPECT_EQ(chunk, TaggedBytes(w, seq)) << "mismatch at offset " << off;
  }
  EXPECT_THAT(next_seq, testing::Each(Eq(writes_per_worker)));
}
Object MakeObject(std::int64_t size) {
  Object o;
  o.set_bucket("projects/_/buckets/b");
  o.set_name("o");
  o.set_generation(1);
  o.set_size(size);
  return o;
}
std::string FmtHandle(int n) { return "h-" + std::to_string(1000 + n); }
Matcher<std::optional<HandleProto>> HasHandle(std::string h) {
  return testing::Optional(
      testing::Property(&HandleProto::handle, Eq(std::move(h))));
}
enum class DropMode { kNone, kMid, kTerm, kCancelDrop, kFirst, kFirstTwo };
struct StreamState {
  explicit StreamState(std::int64_t offset) : next_offset(offset) {}
  void Begin(bool& op, bool fin) {
    std::lock_guard<std::mutex> lk(mu);
    EXPECT_FALSE(op || finish_called ||
                 (fin && (write_in_flight || read_in_flight)));
    op = true;
  }
  bool Fail(StatusCode c) {
    closed = true;
    buffered.clear();
    if (status.ok()) status = Status(c, "err");
    return false;
  }
  std::mutex mu;
  bool closed = false, write_in_flight = false, read_in_flight = false,
       finish_called = false;
  Status status;
  std::int64_t next_offset = 0;
  int pending_hseq = 0;
  std::string buffered;
  std::deque<Response> responses;
};
int InitialDrops(DropMode m) {
  if (m == DropMode::kMid || m == DropMode::kFirstTwo) return 2;
  return m == DropMode::kNone ? 0 : 1;
}
struct FakeStreamServer {
  FakeStreamServer(DropMode m, std::size_t hold_chains, bool pause_factory)
      : hold_chains_(hold_chains),
        pause_factory_(pause_factory),
        mode_(m),
        drops_(InitialDrops(m)),
        worker_([this] {
          for (std::unique_lock<std::mutex> lk(mu_);;) {
            cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
            if (q_.empty()) return;
            std::function<void()> task = std::move(q_.front());
            q_.pop_front();
            busy_ = true;
            lk.unlock();
            task();
            task = nullptr;
            lk.lock();
            busy_ = false;
            if (q_.empty()) idle_cv_.notify_all();
          }
        }) {}
  ~FakeStreamServer() {
    ReleaseAll();
    std::unique_lock<std::mutex> lk(mu_);
    stop_ = true;
    lk.unlock();
    cv_.notify_one();
    worker_.join();
  }
  void ReleaseAll() {
    cancel_done = true;
    std::unique_lock<std::mutex> lk(hold_mu_);
    release_hold_ = true;
    lk.unlock();
    hold_cv_.notify_all();
  }
  void NotifyChainAttached() {
    if (hold_chains_ == 0) return;
    std::unique_lock<std::mutex> lk(hold_mu_);
    if (++attached_chains_ < hold_chains_) return;
    lk.unlock();
    hold_cv_.notify_all();
  }
  void WaitForFirstFlushRelease() {
    if (hold_chains_ == 0) return;
    std::unique_lock<std::mutex> lk(hold_mu_);
    if (first_flush_released_) return;
    first_flush_paused_ = true;
    hold_cv_.notify_all();
    if (!hold_cv_.wait_for(lk, kWatchdog, [this] {
          return release_hold_ || attached_chains_ >= hold_chains_;
        })) {
      ADD_FAILURE() << "first flush release timed out";
    }
    first_flush_released_ = true;
  }
  bool WaitUntilFirstFlushPaused(Clock::time_point dl) {
    std::unique_lock<std::mutex> lk(hold_mu_);
    return hold_cv_.wait_until(lk, dl, [this] {
      return first_flush_paused_ || release_hold_;
    }) && first_flush_paused_;
  }
  void ReleaseFirstFlush() {
    std::unique_lock<std::mutex> lk(hold_mu_);
    attached_chains_ = hold_chains_;
    lk.unlock();
    hold_cv_.notify_all();
  }
  void WaitForFactoryRelease() {
    if (!pause_factory_) return;
    std::unique_lock<std::mutex> lk(hold_mu_);
    if (factory_released_) return;
    factory_paused_ = true;
    hold_cv_.notify_all();
    if (!hold_cv_.wait_for(lk, kWatchdog, [this] {
          return release_hold_ || release_factory_;
        })) {
      ADD_FAILURE() << "factory release timed out";
    }
    factory_released_ = true;
  }
  bool WaitUntilFactoryPaused(Clock::time_point dl) {
    std::unique_lock<std::mutex> lk(hold_mu_);
    return hold_cv_.wait_until(lk, dl, [this] {
      return factory_paused_ || release_hold_;
    }) && factory_paused_;
  }
  void ReleaseFactory() {
    std::unique_lock<std::mutex> lk(hold_mu_);
    release_factory_ = true;
    lk.unlock();
    hold_cv_.notify_all();
  }
  void Drain(Clock::time_point dl) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!idle_cv_.wait_until(lk, dl, [this] { return q_.empty() && !busy_; })) {
      ADD_FAILURE() << "server worker drain timed out";
      idle_cv_.wait(lk, [this] { return q_.empty() && !busy_; });
    }
  }
  std::thread::id WorkerId() const { return worker_.get_id(); }
  template <typename T, typename Fn>
  future<T> Post(Fn fn) {
    auto p = std::make_shared<promise<T>>();
    future<T> f = p->get_future();
    std::lock_guard<std::mutex> lk(mu_);
    q_.push_back([fn = std::move(fn), p]() mutable { p->set_value(fn()); });
    cv_.notify_one();
    return f;
  }
  bool ShouldDropBeforePersist(int call, bool term) {
    bool const drop = mode_ == DropMode::kTerm
                          ? term
                          : !term && (mode_ != DropMode::kMid || call >= 2);
    if (drops_ <= (mode_ == DropMode::kMid ? 1 : 0) || !drop) return false;
    --drops_;
    if (mode_ == DropMode::kCancelDrop) dropped = true;
    return true;
  }
  bool HandleWrite(StreamState& st, Request const& req, bool last) {
    std::lock_guard<std::mutex> lk(st.mu);
    st.write_in_flight = false;
    if (st.closed) return false;
    bool const term = req.finish_write() || last;
    if (ShouldDropBeforePersist(++writes, term))
      return st.Fail(TransientError().code());
    if (req.write_offset() != st.next_offset)
      return st.Fail(StatusCode::kInvalidArgument);
    google::storage::v2::ChecksummedData const& cd = req.checksummed_data();
    std::string bytes(GetContent(cd));
    if ((!bytes.empty() && !cd.has_crc32c()) ||
        (cd.has_crc32c() && cd.crc32c() != Crc32c(bytes)))
      return st.Fail(StatusCode::kDataLoss);
    st.buffered.append(bytes);
    st.next_offset += static_cast<std::int64_t>(bytes.size());
    if (!term && !req.flush() && !req.state_lookup()) {
      if (!bytes.empty()) ++non_flush_writes;
      return true;
    }
    std::size_t n = bytes.empty() ? std::size_t{0} : st.buffered.size() / 2;
    if (term) n = st.buffered.size();
    std::lock_guard<std::mutex> dlk(mu_);
    persisted_data_.append(st.buffered, 0, n);
    st.buffered.erase(0, n);
    persisted.store(static_cast<std::int64_t>(persisted_data_.size()));
    if (mode_ == DropMode::kMid && drops_ == 1 && !term && req.flush() &&
        n > 0) {
      --drops_;
      ++partial_persist_drops;
      return st.Fail(TransientError().code());
    }
    Response& r = st.responses.emplace_back();
    if (req.finish_write()) {
      *r.mutable_resource() = MakeObject(persisted);
      return true;
    }
    r.set_persisted_size(persisted);
    if (!term) {
      st.pending_hseq = ++hseq;
      r.mutable_write_handle()->set_handle(FmtHandle(st.pending_hseq));
    }
    return true;
  }
  std::string LatestHandle() const { return FmtHandle(delivered_hseq.load()); }
  std::string PersistedData() {
    std::lock_guard<std::mutex> lk(mu_);
    return persisted_data_;
  }
  std::atomic<int> writes{0}, non_flush_writes{0}, partial_persist_drops{0},
      reconnects{0}, hseq{0}, delivered_hseq{0};
  std::atomic<std::int64_t> persisted{0};
  std::atomic<bool> dropped{false}, cancel_done{false};
  std::mutex mu_;
  std::condition_variable cv_;
  std::condition_variable idle_cv_;
  std::deque<std::function<void()>> q_;
  bool stop_ = false;
  bool busy_ = false;
  std::mutex hold_mu_;
  std::condition_variable hold_cv_;
  std::size_t const hold_chains_ = 0;
  bool const pause_factory_ = false;
  std::size_t attached_chains_ = 0;
  bool release_hold_ = false;
  bool first_flush_paused_ = false;
  bool first_flush_released_ = false;
  bool factory_paused_ = false;
  bool release_factory_ = false;
  bool factory_released_ = false;
  DropMode mode_ = DropMode::kNone;
  int drops_ = 0;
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
    st_->Begin(st_->write_in_flight, false);
    return s_->Post<bool>([s = s_, st = st_, req, l = w.is_last_message()] {
      return s->HandleWrite(*st, req, l);
    });
  }
  future<std::optional<Response>> Read() override {
    st_->Begin(st_->read_in_flight, false);
    return s_->Post<std::optional<Response>>([s = s_, st = st_] {
      bool has_response = false;
      {
        std::lock_guard<std::mutex> lk(st->mu);
        has_response = !st->closed && !st->responses.empty();
      }
      if (has_response) s->WaitForFirstFlushRelease();
      std::lock_guard<std::mutex> lk(st->mu);
      st->read_in_flight = false;
      if (st->closed || st->responses.empty()) return std::optional<Response>{};
      std::optional<Response> r(std::move(st->responses.front()));
      st->responses.pop_front();
      if (r->has_write_handle()) s->delivered_hseq = st->pending_hseq;
      return r;
    });
  }
  future<Status> Finish() override {
    st_->Begin(st_->finish_called, true);
    return s_->Post<Status>([s = s_, st = st_] {
      while (s->mode_ == DropMode::kCancelDrop && !s->cancel_done)
        std::this_thread::yield();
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
  Observer(AsyncWriterConnection& w, FakeStreamServer const& s, std::string id,
           std::int64_t max, bool res)
      : t_([&, id = std::move(id), max, res] {
          err_ = Run(w, s, id, max, res);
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
  struct State {
    std::int64_t prev = 0;
    std::string prev_h = "h-1000";
    bool saw_int = false;
    bool saw_final = false;
  };
  static std::string Step(AsyncWriterConnection& w, FakeStreamServer const& s,
                          std::string const& id, std::int64_t max, bool res,
                          State& cur) {
    if (w.UploadId() != id) return "unexpected upload id";
    std::variant<std::int64_t, Object> st = w.PersistedState();
    bool const obj = std::holds_alternative<Object>(st);
    std::int64_t const c = obj ? std::get<Object>(st).size() : std::get<0>(st);
    if (!obj && cur.saw_final) return "state reverted from Object";
    if (c < cur.prev) return "persisted state moved backwards";
    if (c > max) return "persisted state exceeded max";
    cur.saw_final |= obj && cur.saw_int;
    cur.saw_int |= !obj;
    cur.prev = c;
    std::optional<HandleProto> h = w.WriteHandle();
    if (res && !h) return "missing write handle";
    if (h) {
      if (h->handle().size() != 6 || h->handle() < cur.prev_h ||
          h->handle() > FmtHandle(s.hseq.load()))
        return "invalid or regressed write handle";
      cur.prev_h = h->handle();
    }
    future<StatusOr<std::int64_t>> q = w.Query();
    if (!q.is_ready()) return "query not ready";
    StatusOr<std::int64_t> qv = q.get();
    if (!qv.ok()) return "query failed";
    if (*qv < c || *qv > s.persisted.load()) return "query out of range";
    return {};
  }
  std::string Run(AsyncWriterConnection& w, FakeStreamServer const& s,
                  std::string const& id, std::int64_t max, bool res) {
    State cur;
    cur.saw_int = !res;
    for (;;) {
      bool const last = stop_.load();
      std::string err = Step(w, s, id, max, res, cur);
      if (!err.empty()) return err;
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
enum class Fault { kMidDrop, kTermDrop, kCancel, kCancelDrop, kRace };
using Param = std::tuple<Kind, Term, Fault>;
std::string ParamName(testing::TestParamInfo<Param> const& i) {
  auto const [k, t, f] = i.param;
  char const* const fs[] = {"MidDrop", "TermDrop", "Cancel", "CancelDrop",
                            "Race"};
  return std::string(k == Kind::kResumed ? "Resumed_" : "Buffered_") +
         (t == Term::kFinalize ? "Finalize_" : "Close_") +
         fs[static_cast<int>(f)];
}
future<Status> Chain(AsyncWriterConnection& w, future<Status> f, bool fl,
                     std::thread::id worker_tid,
                     std::atomic<int>* reentry_hits) {
  return f.then([&w, fl, worker_tid, reentry_hits](future<Status> r) {
    Status st = r.get();
    (void)w.PersistedState();
    if (!st.ok()) return make_ready_future(st);
    return w.Query().then(
        [&w, fl, worker_tid, reentry_hits](future<StatusOr<std::int64_t>> q) {
          StatusOr<std::int64_t> v = q.get();
          if (v && fl) {
            if (reentry_hits != nullptr &&
                std::this_thread::get_id() == worker_tid) {
              ++(*reentry_hits);
            }
            return w.Flush(WritePayload{});
          }
          return make_ready_future(v.status());
        });
  });
}
ConnPtr MakeWriter(Kind kind, FakeStreamServer& s) {
  Options opts = Options{}
                     .set<storage::BufferedUploadLwmOption>(64)
                     .set<storage::BufferedUploadHwmOption>(128);
  internal::ImmutableOptions imm = internal::MakeImmutableOptions(opts);
  if (kind == Kind::kBuffered)
    return MakeWriterConnectionBuffered(
        [&s, imm] {
          return s.Post<StatusOr<ConnPtr>>([&s, imm] {
            s.WaitForFactoryRelease();
            ++s.reconnects;
            return MakeImpl(s, imm);
          });
        },
        MakeImpl(s, imm), opts);
  Response first;
  *first.mutable_resource() = MakeObject(0);
  first.mutable_write_handle()->set_handle(FmtHandle(0));
  Request init;
  *init.mutable_write_object_spec()->mutable_resource() = MakeObject(0);
  init.mutable_write_object_spec()->set_appendable(true);
  return MakeWriterConnectionResumed(
      [&s](Request req) {
        return s.Post<StatusOr<WriteRes>>([&s, req = std::move(req)] {
          s.WaitForFactoryRelease();
          google::storage::v2::AppendObjectSpec const& sp =
              req.append_object_spec();
          if (sp.bucket() != "projects/_/buckets/b" || sp.object() != "o" ||
              sp.generation() != 1 ||
              sp.write_handle().handle() != s.LatestHandle())
            return StatusOr<WriteRes>(
                Status(StatusCode::kInvalidArgument, "bad resume spec"));
          ++s.reconnects;
          WriteRes r{std::make_unique<FakeStreamingRpc>(&s), {}};
          r.first_response.set_persisted_size(s.persisted);
          int const n = ++s.hseq;
          s.delivered_hseq = n;
          r.first_response.mutable_write_handle()->set_handle(FmtHandle(n));
          return StatusOr<WriteRes>(std::move(r));
        });
      },
      std::make_unique<AsyncWriterConnectionImpl>(
          imm, init, std::make_unique<FakeStreamingRpc>(&s),
          CreateNullHashFunction(), first.resource(), false),
      init, CreateNullHashFunction(), first, opts);
}
/// @test Serialized `Write()`, `Flush()`, `Finalize()`, and `Close()` calls on
/// `AsyncWriterConnectionImpl` overlap with concurrent state/query polling and
/// `Cancel()`, checking persisted bytes, handles, metadata, and drop errors.
TEST(AsyncWriterConnectionImplMultiThreadedTest, SerializedOpsAndStreamDrop) {
  auto const total = static_cast<std::int64_t>(kWrites * kChunk);
  auto const one = static_cast<std::int64_t>(kChunk);
  std::int64_t const two = one * 2;
  internal::ImmutableOptions const imm = internal::MakeImmutableOptions({});
  std::string exp;
  for (std::size_t i = 0; i != kWrites; ++i)
    exp.append(kChunk, i % 2 ? 'b' : 'a');
  auto run_case = [&](DropMode dm, std::int64_t max, auto fn) {
    FakeStreamServer server(dm, 0, false);
    ConnPtr w = MakeImpl(server, imm);
    Observer obs(*w, server, "u", max, false);
    fn(server, *w);
    EXPECT_THAT(obs.Join(), IsEmpty());
  };
  for (std::size_t run = 0; run != kRuns; ++run) {
    SCOPED_TRACE(run);
    Clock::time_point const dl = Clock::now() + kWatchdog;
    run_case(DropMode::kNone, total, [&](FakeStreamServer& s, auto& w) {
      for (std::size_t i = 0; i != kWrites; ++i)
        ASSERT_THAT(Wait(i % 2 ? w.Flush(Chunk('b')) : w.Write(Chunk('a')), dl),
                    IsOk());
      StatusOr<Object> o = Wait(w.Finalize(WritePayload{}), dl);
      ASSERT_THAT(o, IsOk());
      EXPECT_EQ(o->size(), total);
      EXPECT_EQ(s.PersistedData(), exp);
      EXPECT_THAT(w.PersistedState(),
                  testing::VariantWith<Object>(
                      testing::Property(&Object::size, Eq(total))));
      EXPECT_THAT(w.WriteHandle(), HasHandle(s.LatestHandle()));
      EXPECT_THAT(w.GetRequestMetadata().headers, Not(IsEmpty()));
    });
    run_case(DropMode::kNone, two, [&](FakeStreamServer& s, auto& w) {
      ASSERT_THAT(Wait(w.Write(Chunk('a')), dl), IsOk());
      ASSERT_THAT(Wait(w.Close(Chunk('b')), dl), IsOk());
      EXPECT_EQ(s.PersistedData(), exp.substr(0, kChunk * 2));
      EXPECT_THAT(w.GetRequestMetadata().headers, Not(IsEmpty()));
    });
    run_case(DropMode::kTerm, two, [&](FakeStreamServer&, auto& w) {
      ASSERT_THAT(Wait(w.Write(Chunk('c')), dl), IsOk());
      EXPECT_THAT(run % 2 ? Wait(w.Close(Chunk('d')), dl)
                          : Wait(w.Finalize(Chunk('d')), dl).status(),
                  StatusIs(TransientError().code()));
    });
    run_case(DropMode::kNone, one, [&](FakeStreamServer& s, auto& w) {
      std::thread c([&] { w.Cancel(); });
      Status st = Wait(w.Close(Chunk('e')), dl);
      c.join();
      EXPECT_THAT(st, AnyOf(IsOk(), StatusIs(StatusCode::kCancelled)));
      EXPECT_THAT(s.persisted.load(), AnyOf(0, one));
      if (st.ok()) {
        EXPECT_THAT(s.persisted.load(), Eq(one));
        EXPECT_THAT(w.GetRequestMetadata().headers, Not(IsEmpty()));
      }
    });
  }
}
struct ExpectedStatuses {
  Matcher<Status> write;
  Matcher<Status> flush;
  Matcher<Status> term;
};
ExpectedStatuses FaultMatchers(Fault fault) {
  StatusCode const kc = StatusCode::kCancelled;
  StatusCode const ku = TransientError().code();
  if (fault == Fault::kTermDrop) return {IsOk(), IsOk(), StatusIs(ku)};
  if (fault == Fault::kCancelDrop)
    return {AnyOf(IsOk(), StatusIs(ku)), StatusIs(ku), StatusIs(ku)};
  if (fault == Fault::kCancel)
    return {AnyOf(IsOk(), StatusIs(kc)), AnyOf(IsOk(), StatusIs(kc)),
            StatusIs(kc)};
  if (fault == Fault::kRace)
    return {AnyOf(IsOk(), StatusIs(kc)), AnyOf(IsOk(), StatusIs(kc)),
            AnyOf(IsOk(), StatusIs(kc))};
  return {IsOk(), IsOk(), IsOk()};
}
bool IsFlushOp(std::size_t i) { return i % 3 == 0; }
Matcher<int> ExpectedReconnects(Fault fault) {
  if (fault == Fault::kMidDrop) return Eq(2);
  if (fault >= Fault::kCancel) return Eq(0);
  return Eq(1);
}
std::thread StartCanceller(AsyncWriterConnection& w, FakeStreamServer& server,
                           Fault fault, std::atomic<bool> const& done) {
  if (fault != Fault::kCancel && fault != Fault::kCancelDrop) return {};
  bool const wait_drop = fault == Fault::kCancelDrop;
  return std::thread([&w, &server, &done, wait_drop] {
    while (!done &&
           !(wait_drop ? server.dropped.load() : server.writes.load() > 0)) {
      std::this_thread::yield();
    }
    w.Cancel();
    server.cancel_done = true;
  });
}
void RunWorker(AsyncWriterConnection& w, FakeStreamServer& server,
               std::size_t worker_id, std::size_t start_i, future<Status>* out,
               std::thread::id worker_tid, std::atomic<int>* reentry_hits,
               std::atomic<bool>& timed_out) {
  for (std::size_t i = start_i; i != kWrites; ++i) {
    WritePayload payload = TaggedChunk(worker_id, i);
    future<Status> f =
        i % 3 ? w.Write(std::move(payload)) : w.Flush(std::move(payload));
    out[i] = (i == 2 || i == 3)
                 ? Chain(w, std::move(f), i == 3, worker_tid, reentry_hits)
                 : std::move(f);
    if (i == 3) {
      server.NotifyChainAttached();
      if (out[i].wait_for(kWatchdog) != std::future_status::ready) {
        timed_out = true;
        return;
      }
    }
    std::this_thread::yield();
  }
}
bool RunWorkers(AsyncWriterConnection& w, FakeStreamServer& server,
                bool lead_write, std::atomic<int>* reentry_hits,
                std::vector<future<Status>>& futs) {
  std::atomic<bool> timed_out{false};
  std::vector<std::thread> workers;
  for (std::size_t t = 0; t != kThreads; ++t) {
    std::size_t const start_i = (lead_write && t == 0) ? 1 : 0;
    workers.emplace_back(RunWorker, std::ref(w), std::ref(server), t, start_i,
                         &futs[t * kWrites], server.WorkerId(), reentry_hits,
                         std::ref(timed_out));
  }
  for (std::thread& th : workers) th.join();
  return !timed_out.load();
}
std::pair<Status, std::int64_t> FinishWriter(AsyncWriterConnection& w,
                                             FakeStreamServer const& server,
                                             Term term, Clock::time_point dl) {
  if (term == Term::kFinalize) {
    StatusOr<Object> o = Wait(w.Finalize(WritePayload{}), dl);
    return {o.status(), o ? o->size() : 0};
  }
  Status st = Wait(w.Close(WritePayload{}), dl);
  return {std::move(st), server.persisted.load()};
}
void AbortStressRun(std::atomic<bool>& done, FakeStreamServer& server,
                    AsyncWriterConnection& w, std::thread& c, Observer& obs,
                    std::vector<future<Status>>& futs) {
  done = true;
  server.ReleaseAll();
  w.Cancel();
  if (c.joinable()) c.join();
  obs.Join();
  Clock::time_point const dl = Clock::now() + kWatchdog;
  for (future<Status>& f : futs)
    if (f.valid()) (void)f.wait_until(dl);
  server.Drain(dl);
}
void VerifySuccessRun(AsyncWriterConnection& w, FakeStreamServer& server,
                      std::int64_t sz, Term term, bool res,
                      std::atomic<int> const* hits) {
  EXPECT_EQ(sz, kTotal);
  if (term == Term::kFinalize) {
    EXPECT_THAT(w.PersistedState(),
                testing::VariantWith<Object>(
                    testing::Property(&Object::size, Eq(kTotal))));
  }
  VerifyPerWorkerChunks(server.PersistedData(), kThreads, kWrites);
  if (res) {
    EXPECT_THAT(w.WriteHandle(), HasHandle(server.LatestHandle()));
  }
  EXPECT_THAT(w.GetRequestMetadata().headers, Not(IsEmpty()));
  if (hits != nullptr) {
    EXPECT_GE(server.non_flush_writes.load(), 1);
    EXPECT_EQ(hits->load(), static_cast<int>(kThreads));
  }
}
void RunStressIteration(Param param, ExpectedStatuses const& matchers,
                        std::size_t run) {
  auto const [kind, term, fault] = param;
  bool const res = kind == Kind::kResumed;
  DropMode constexpr kDrops[] = {DropMode::kMid, DropMode::kTerm,
                                 DropMode::kNone, DropMode::kCancelDrop,
                                 DropMode::kNone};
  bool const check_reentry = (run == 0 && fault == Fault::kMidDrop);
  FakeStreamServer server(kDrops[static_cast<int>(fault)],
                          check_reentry ? kThreads : 0, false);
  ConnPtr w = MakeWriter(kind, server);
  Observer obs(*w, server, res ? "" : "u", kTotal, res);
  std::atomic<bool> done{false};
  std::thread c;
  std::vector<future<Status>> futs(kThreads * kWrites);
  std::atomic<int> reentry_hits{0};
  bool clean = false;
  CleanupGuard cleanup([&] {
    if (!clean) AbortStressRun(done, server, *w, c, obs, futs);
  });
  if (check_reentry) futs[0] = w->Write(TaggedChunk(0, 0));
  c = StartCanceller(*w, server, fault, done);
  std::atomic<int>* hits = check_reentry ? &reentry_hits : nullptr;
  bool const ok = RunWorkers(*w, server, check_reentry, hits, futs);
  done = true;
  if (c.joinable()) c.join();
  ASSERT_TRUE(ok) << "chained flush timed out";
  if (fault == Fault::kRace) c = std::thread([&] { w->Cancel(); });
  Clock::time_point const dl = Clock::now() + kWatchdog;
  auto const [st, sz] = FinishWriter(*w, server, term, dl);
  if (c.joinable()) c.join();
  ASSERT_THAT(st, matchers.term);
  if (st.ok()) VerifySuccessRun(*w, server, sz, term, res, hits);
  EXPECT_THAT(server.reconnects.load(), ExpectedReconnects(fault));
  EXPECT_EQ(server.partial_persist_drops.load(),
            fault == Fault::kMidDrop ? 1 : 0);
  Matcher<Status> const ok_matcher = IsOk();
  for (std::size_t idx = 0; idx != futs.size(); ++idx) {
    std::size_t const op_idx = idx % kWrites;
    bool const use_flush =
        IsFlushOp(op_idx) || (fault == Fault::kCancelDrop && op_idx >= 2);
    Matcher<Status> const& fm = use_flush ? matchers.flush : matchers.write;
    ASSERT_THAT(Wait(std::move(futs[idx]), dl), st.ok() ? ok_matcher : fm);
  }
  EXPECT_THAT(obs.Join(), IsEmpty());
  clean = true;
}
struct WriterConnectionMultiThreadedTest : testing::TestWithParam<Param> {};
/// @test Concurrent `Write()`, `Flush()`, `.then()` re-entry, state/query
/// polling, and `Cancel()` on buffered and resumed writers tolerate mid-stream
/// and terminal drops, checking per-worker chunk order, handles, and
/// reconnects.
TEST_P(WriterConnectionMultiThreadedTest, ConcurrentWritesDropsAndCancel) {
  Param const param = GetParam();
  ExpectedStatuses const matchers = FaultMatchers(std::get<Fault>(param));
  for (std::size_t run = 0; run != kRuns; ++run) {
    SCOPED_TRACE(run);
    ASSERT_NO_FATAL_FAILURE(RunStressIteration(param, matchers, run));
  }
}
INSTANTIATE_TEST_SUITE_P(
    Writers, WriterConnectionMultiThreadedTest,
    testing::Combine(testing::Values(Kind::kResumed, Kind::kBuffered),
                     testing::Values(Term::kFinalize, Term::kClose),
                     testing::Values(Fault::kMidDrop, Fault::kTermDrop,
                                     Fault::kCancel, Fault::kCancelDrop,
                                     Fault::kRace)),
    ParamName);
void RunCancelDuringPendingReconnect(Kind kind, bool fail_replay) {
  FakeStreamServer server(fail_replay ? DropMode::kFirstTwo : DropMode::kFirst,
                          fail_replay ? 0 : 1, true);
  ConnPtr w = MakeWriter(kind, server);
  std::vector<future<Status>> futs;
  bool clean = false;
  CleanupGuard cleanup([&] {
    if (clean) return;
    server.ReleaseAll();
    w->Cancel();
    Clock::time_point const cdl = Clock::now() + kWatchdog;
    for (future<Status>& f : futs)
      if (f.valid()) (void)f.wait_until(cdl);
    server.Drain(cdl);
  });
  Clock::time_point const dl = Clock::now() + kWatchdog;
  futs.push_back(w->Flush(TaggedChunk(0, 0)));
  ASSERT_TRUE(server.WaitUntilFactoryPaused(dl))
      << "reconnect factory did not pause";
  w->Cancel();
  futs.push_back(w->Write(TaggedChunk(0, 1)));
  futs.push_back(w->Write(TaggedChunk(0, 2)));
  ASSERT_FALSE(futs.front().is_ready());
  ASSERT_FALSE(futs.back().is_ready());
  int const writes_before = server.writes.load();
  server.ReleaseFactory();
  if (fail_replay) {
    StatusCode const ku = TransientError().code();
    ASSERT_THAT(Wait(std::move(futs[0]), dl), StatusIs(ku));
    ASSERT_THAT(Wait(std::move(futs[1]), dl), IsOk());
    ASSERT_THAT(Wait(std::move(futs[2]), dl), StatusIs(ku));
    EXPECT_THAT(Wait(w->Finalize(WritePayload{}), dl), StatusIs(ku));
    EXPECT_EQ(server.reconnects.load(), 1);
    EXPECT_GT(server.writes.load(), writes_before);
    EXPECT_THAT(server.PersistedData(), IsEmpty());
  } else {
    ASSERT_TRUE(server.WaitUntilFirstFlushPaused(dl))
        << "replay flush response did not pause";
    EXPECT_GT(server.writes.load(), writes_before);
    ASSERT_FALSE(futs.front().is_ready());
    ASSERT_FALSE(futs.back().is_ready());
    future<StatusOr<std::int64_t>> q_pending = w->Query();
    ASSERT_TRUE(q_pending.is_ready());
    EXPECT_THAT(q_pending.get(), IsOkAndHolds(0));
    server.ReleaseFirstFlush();
    for (future<Status>& f : futs) ASSERT_THAT(Wait(std::move(f), dl), IsOk());
    future<StatusOr<std::int64_t>> q_flushed = w->Query();
    ASSERT_TRUE(q_flushed.is_ready());
    std::int64_t const persisted = server.persisted.load();
    EXPECT_GT(persisted, 0);
    EXPECT_THAT(q_flushed.get(), IsOkAndHolds(persisted));
    StatusOr<Object> obj = Wait(w->Finalize(WritePayload{}), dl);
    ASSERT_THAT(obj, IsOk());
    auto const expected_size = static_cast<std::int64_t>(3 * kChunk);
    EXPECT_EQ(obj->size(), expected_size);
    EXPECT_THAT(w->PersistedState(),
                testing::VariantWith<Object>(
                    testing::Property(&Object::size, Eq(expected_size))));
    EXPECT_EQ(server.reconnects.load(), 1);
    VerifyPerWorkerChunks(server.PersistedData(), 1, 3);
  }
  clean = true;
}
/// @test Cancelling while the reconnect factory is paused still lets
/// `OnResume()` install the replacement stream and replay queued writes,
/// holding the pending `Flush()` until the replay is acknowledged, and
/// prevents a second reconnect if the replay fails transiently.
TEST(WriterConnectionReconnectCancelTest, CancelDuringPendingReconnect) {
  for (Kind const kind : {Kind::kResumed, Kind::kBuffered}) {
    for (bool const fail_replay : {false, true}) {
      SCOPED_TRACE(
          std::string(kind == Kind::kResumed ? "Resumed" : "Buffered") +
          (fail_replay ? "_FailReplay" : "_ReplayOk"));
      ASSERT_NO_FATAL_FAILURE(
          RunCancelDuringPendingReconnect(kind, fail_replay));
    }
  }
}
}  // namespace
GOOGLE_CLOUD_CPP_INLINE_NAMESPACE_END
}  // namespace storage_internal
}  // namespace cloud
}  // namespace google

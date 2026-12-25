// v4.14: Go coroutine parity wave G2 -- RWMutex, timers, combinators, ErrGroup
// limits/aggregation, GoOn.  SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;
using namespace uvpp;
using uvpp_test::WaitFor;

namespace {

constexpr int kPending = 1000000;

// --- RWMutex helpers ---------------------------------------------------------
Task<void> RWHoldTask(RWMutex* rw, bool writer, Event* release, std::atomic<int>* got,
                      std::atomic<int>* released) {
  auto result = writer ? co_await rw->Lock() : co_await rw->RLock();
  got->store(result ? 0 : result.error());
  if (!result) co_return;
  co_await *release;
  if (writer) {
    rw->Unlock();
  } else {
    rw->RUnlock();
  }
  released->store(1);
}

Task<void> RWCancelTask(RWMutex* rw, CancelToken token, std::atomic<int>* code) {
  auto result = co_await rw->Lock(token);
  code->store(result ? 0 : result.error());
  if (result) rw->Unlock();
}

// --- timer helpers -----------------------------------------------------------
Task<void> AfterTimedTask(std::atomic<int>* code, std::atomic<long long>* elapsed_ms) {
  const auto start = std::chrono::steady_clock::now();
  auto result = co_await After(25ms);
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
  elapsed_ms->store(elapsed.count());
  code->store(result ? 0 : result.error());
}

Task<void> AfterCancelTask(CancelToken token, std::atomic<int>* code) {
  auto result = co_await After(500ms, token);
  code->store(result ? 0 : result.error());
}

Task<void> TickerCollectTask(Ticker* ticker, std::atomic<int>* ticks, std::atomic<int>* code) {
  for (;;) {
    auto tick = co_await ticker->Tick();
    if (!tick) {
      code->store(tick.error());
      co_return;
    }
    ticks->fetch_add(1);
  }
}

// --- copy helpers ------------------------------------------------------------
struct CopyOutcome {
  std::atomic<int> code{kPending};
  std::atomic<unsigned long long> bytes{0};
  std::atomic<int> done{0};
};

Task<void> WriteAndShutdownTask(Stream* stream, std::string data) {
  auto written = co_await stream->Write(data);
  (void)written;
  co_await stream->Shutdown();
}

Task<void> CopyTask(Stream* src, Stream* dst, CopyOutcome* out) {
  auto result = co_await Copy(*src, *dst);
  out->code.store(result ? 0 : result.error());
  out->bytes.store(result ? result->bytes : 0);
  out->done.store(1);
}

Task<void> CopyNTask(Stream* src, Stream* dst, std::size_t n, CopyOutcome* out) {
  auto result = co_await CopyN(*src, *dst, n);
  out->code.store(result ? 0 : result.error());
  out->bytes.store(result ? result->bytes : 0);
  out->done.store(1);
}

Task<void> ReadOnceTask(Stream* stream, std::atomic<int>* code, std::string* text) {
  auto result = co_await stream->Read();
  if (!result) {
    code->store(result.error());
    co_return;
  }
  code->store(0);
  *text = std::move(*result);
}

// --- combinator helpers ------------------------------------------------------
Task<void> SingleflightCallerTask(Singleflight<int>* flight, std::atomic<int>* calls,
                                  std::atomic<int>* code, std::atomic<int>* value) {
  auto result = co_await flight->Do("shared", [calls]() -> Task<Result<int>> {
    calls->fetch_add(1);
    co_await SleepFor(20ms);
    co_return 7;
  });
  code->store(result ? 0 : result.error());
  value->store(result ? *result : -1);
}

Task<void> SingleflightFailureTask(Singleflight<int>* flight, std::atomic<int>* calls,
                                   std::atomic<int>* code) {
  auto result = co_await flight->Do("bad", [calls]() -> Task<Result<int>> {
    calls->fetch_add(1);
    co_await SleepFor(5ms);
    co_return Error(UV_EPERM);
  });
  code->store(result ? 0 : result.error());
}

struct DoneOutcome {
  std::atomic<int> code{kPending};
  std::atomic<int> done{0};
};

Task<void> FanInTask(Loop* loop, std::vector<Channel<int>*> inputs, Channel<int>* out,
                     DoneOutcome* done) {
  auto result = co_await FanIn(loop, std::move(inputs), *out);
  done->code.store(result ? 0 : result.error());
  done->done.store(1);
}

Task<void> FanOutTask(Channel<int>* input, std::vector<Channel<int>*> outputs,
                      DoneOutcome* done) {
  auto result = co_await FanOut(*input, std::move(outputs));
  done->code.store(result ? 0 : result.error());
  done->done.store(1);
}

Task<void> PipelineTask(Channel<int>* input, Channel<int>* output, DoneOutcome* done) {
  auto result = co_await Pipeline(*input, *output, [](int value) -> Result<int> {
    return value * 10;
  });
  done->code.store(result ? 0 : result.error());
  done->done.store(1);
}

// --- ErrGroup helpers --------------------------------------------------------
Task<void> GroupReader(JoinHandle handle, std::atomic<int>* code) {
  auto result = co_await Join(std::move(handle));
  code->store(result ? 0 : result.error());
}

Task<Result<void>> LimitedWork(std::atomic<int>* active, std::atomic<int>* max_active,
                               std::atomic<int>* finished, CancelToken token) {
  const int now = active->fetch_add(1) + 1;
  int expected = max_active->load();
  while (now > expected && !max_active->compare_exchange_weak(expected, now)) {
  }
  auto slept = co_await SleepFor(15ms, token);
  active->fetch_sub(1);
  if (!slept) {
    co_return Error(slept.error());
  }
  finished->fetch_add(1);
  co_return Result<void>{};
}

Task<Result<void>> FailingWork(int code) {
  co_await SleepFor(10ms);
  co_return Error(code);
}

}  // namespace

UVPP_TEST(go_g2, rwmutex_fifo_fairness_and_cancellation) {
  LoopThread thread("uvpp.go_g2.rwmutex");
  CHECK_EQ(thread.Start(), 0);

  RWMutex rw;
  CHECK_TRUE(rw.TryRLock());
  CHECK_TRUE(rw.TryRLock());
  CHECK_FALSE(rw.TryLock());
  bool writer_locked = true;
  CHECK_TRUE(thread.RunInLoopSync([&]() { writer_locked = rw.writer_locked(); }));
  CHECK_FALSE(writer_locked);

  Event writer_release;
  Event reader_release;
  std::atomic<int> writer_got{-1};
  std::atomic<int> reader_got{-1};
  std::atomic<int> writer_released{0};
  std::atomic<int> reader_released{0};
  UVPP_GO(thread.loop(), RWHoldTask(&rw, true, &writer_release, &writer_got, &writer_released));
  CHECK_TRUE(WaitFor([&]() { return thread.RunInLoopSync([&]() { return rw.waiters() == 1; }); }, 3s));
  UVPP_GO(thread.loop(), RWHoldTask(&rw, false, &reader_release, &reader_got, &reader_released));
  // A new reader queues behind the waiting writer (no writer starvation).
  CHECK_TRUE(WaitFor([&]() { return thread.RunInLoopSync([&]() { return rw.waiters() == 2; }); }, 3s));
  CHECK_EQ(writer_got.load(), -1);
  CHECK_EQ(reader_got.load(), -1);

  int readers_left = -1;
  CHECK_TRUE(thread.RunInLoopSync([&]() { rw.RUnlock(); readers_left = static_cast<int>(rw.readers()); }));
  CHECK_EQ(readers_left, 1);
  CHECK_EQ(writer_got.load(), -1);  // one reader still holds the lock
  bool writer_now_locked = false;
  CHECK_TRUE(thread.RunInLoopSync([&]() { rw.RUnlock(); writer_now_locked = rw.writer_locked(); }));
  CHECK_TRUE(writer_now_locked);
  CHECK_TRUE(WaitFor([&]() { return writer_got.load() != -1; }, 3s));
  CHECK_EQ(writer_got.load(), 0);
  CHECK_EQ(reader_got.load(), -1);

  CHECK_TRUE(thread.RunInLoopSync([&]() { writer_release.Set(); }));
  CHECK_TRUE(WaitFor([&]() { return reader_got.load() != -1; }, 3s));
  CHECK_EQ(reader_got.load(), 0);
  CHECK_TRUE(thread.RunInLoopSync([&]() { reader_release.Set(); }));
  CHECK_TRUE(WaitFor([&]() { return writer_released.load() == 1 && reader_released.load() == 1; }, 3s));
  bool rw_clean = false;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    rw_clean = rw.readers() == 0 && !rw.writer_locked() && rw.waiters() == 0;
  }));
  CHECK_TRUE(rw_clean);

  // Cancellation removes a queued writer without taking the lock.
  CHECK_TRUE(thread.RunInLoopSync([&]() { return rw.TryRLock(); }));
  std::unique_ptr<CancelSource> source;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    source = std::make_unique<CancelSource>(thread.loop());
  }));
  std::atomic<int> cancel_code{kPending};
  auto cancel_token = source->Token();
  UVPP_GO(thread.loop(), RWCancelTask(&rw, cancel_token, &cancel_code));
  CHECK_TRUE(WaitFor([&]() { return thread.RunInLoopSync([&]() { return rw.waiters() == 1; }); }, 3s));
  CHECK_TRUE(thread.RunInLoopSync([&]() { source->Cancel(); }));
  CHECK_TRUE(WaitFor([&]() { return cancel_code.load() != kPending; }, 3s));
  CHECK_EQ(cancel_code.load(), UV_ECANCELED);
  bool canceled_clean = false;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    rw.RUnlock();
    canceled_clean = rw.readers() == 0 && rw.waiters() == 0 && !rw.writer_locked();
  }));
  CHECK_TRUE(canceled_clean);
  CHECK_TRUE(thread.RunInLoopSync([&]() { source.reset(); }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_g2, after_afterfunc_and_ticker_reset) {
  LoopThread thread("uvpp.go_g2.timers");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> code{kPending};
  std::atomic<long long> elapsed{0};
  UVPP_GO(thread.loop(), AfterTimedTask(&code, &elapsed));
  CHECK_TRUE(WaitFor([&]() { return code.load() != kPending; }, 3s));
  CHECK_EQ(code.load(), 0);
  CHECK_TRUE(elapsed.load() >= 15);

  // Deadline timeout cancels After().
  std::shared_ptr<Deadline> deadline;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    deadline = std::make_shared<Deadline>(thread.loop(), 15ms);
  }));
  std::atomic<int> cancel_code{kPending};
  UVPP_GO(thread.loop(), AfterCancelTask(deadline->Token(), &cancel_code));
  CHECK_TRUE(WaitFor([&]() { return cancel_code.load() != kPending; }, 3s));
  CHECK_EQ(cancel_code.load(), UV_ECANCELED);
  CHECK_TRUE(thread.RunInLoopSync([&]() { deadline.reset(); }));

  std::atomic<int> fired{0};
  AfterFuncTimer timer;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    timer = AfterFunc(thread.loop(), 15ms, [&]() { fired.fetch_add(1); });
  }));
  CHECK_TRUE(WaitFor([&]() { return fired.load() == 1; }, 3s));
  CHECK_TRUE(timer.fired());
  CHECK_FALSE(timer.Stop());

  std::atomic<int> stopped_fired{0};
  AfterFuncTimer stopped;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    stopped = AfterFunc(thread.loop(), 60ms, [&]() { stopped_fired.fetch_add(1); });
  }));
  CHECK_TRUE(stopped.active());
  bool stop_result = false;
  CHECK_TRUE(thread.RunInLoopSync([&]() { stop_result = stopped.Stop(); }));
  CHECK_TRUE(stop_result);
  CHECK_FALSE(stopped.active());

  std::unique_ptr<Ticker> ticker;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    ticker = std::make_unique<Ticker>(thread.loop(), 15ms);
  }));
  std::atomic<int> ticks{0};
  std::atomic<int> tick_error{kPending};
  UVPP_GO(thread.loop(), TickerCollectTask(ticker.get(), &ticks, &tick_error));
  CHECK_TRUE(WaitFor([&]() { return ticks.load() >= 1; }, 3s));
  long long ticker_period = -1;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    ticker->Reset(25ms);
    ticker_period = ticker->period().count();
  }));
  CHECK_EQ(ticker_period, 25);
  CHECK_TRUE(WaitFor([&]() { return ticks.load() >= 2; }, 3s));
  bool ticker_stopped = false;
  CHECK_TRUE(thread.RunInLoopSync([&]() { ticker->Stop(); ticker_stopped = true; }));
  CHECK_TRUE(ticker_stopped);
  CHECK_TRUE(WaitFor([&]() { return tick_error.load() != kPending; }, 3s));
  CHECK_TRUE(thread.RunInLoopSync([&]() { ticker.reset(); }));
  CHECK_EQ(tick_error.load(), UV_EOF);
  CHECK_EQ(stopped_fired.load(), 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_g2, copy_and_copyn_preserve_surplus) {
  LoopThread thread("uvpp.go_g2.copy");
  CHECK_EQ(thread.Start(), 0);

  auto src = MockStream::CreatePair(thread.loop());
  auto dst = MockStream::CreatePair(thread.loop());
  src.server->SetReadChunk(4);
  UVPP_GO(thread.loop(), WriteAndShutdownTask(src.client.get(), "hello-copy-world"));
  CopyOutcome copy_out;
  UVPP_GO(thread.loop(), CopyTask(src.server.get(), dst.client.get(), &copy_out));
  CHECK_TRUE(WaitFor([&]() { return copy_out.done.load() == 1; }, 3s));
  CHECK_EQ(copy_out.code.load(), 0);
  CHECK_EQ(copy_out.bytes.load(), static_cast<unsigned long long>(16));
  CHECK_EQ(dst.client->written(), std::string("hello-copy-world"));

  auto src2 = MockStream::CreatePair(thread.loop());
  auto dst2 = MockStream::CreatePair(thread.loop());
  src2.server->SetReadChunk(8);
  UVPP_GO(thread.loop(), WriteAndShutdownTask(src2.client.get(), "abcdefgh"));
  CopyOutcome n_out;
  UVPP_GO(thread.loop(), CopyNTask(src2.server.get(), dst2.client.get(), 3, &n_out));
  CHECK_TRUE(WaitFor([&]() { return n_out.done.load() == 1; }, 3s));
  CHECK_EQ(n_out.code.load(), 0);
  CHECK_EQ(n_out.bytes.load(), static_cast<unsigned long long>(3));
  CHECK_EQ(dst2.client->written(), std::string("abc"));

  std::atomic<int> read_code{kPending};
  std::string left;
  UVPP_GO(thread.loop(), ReadOnceTask(src2.server.get(), &read_code, &left));
  CHECK_TRUE(WaitFor([&]() { return read_code.load() != kPending; }, 3s));
  CHECK_EQ(read_code.load(), 0);
  CHECK_EQ(left, std::string("defgh"));

  // Short source: CopyN reports UV_EOF and still copies the available prefix.
  auto src3 = MockStream::CreatePair(thread.loop());
  auto dst3 = MockStream::CreatePair(thread.loop());
  UVPP_GO(thread.loop(), WriteAndShutdownTask(src3.client.get(), "xy"));
  CopyOutcome short_out;
  UVPP_GO(thread.loop(), CopyNTask(src3.server.get(), dst3.client.get(), 5, &short_out));
  CHECK_TRUE(WaitFor([&]() { return short_out.done.load() == 1; }, 3s));
  CHECK_EQ(short_out.code.load(), UV_EOF);
  CHECK_EQ(dst3.client->written(), std::string("xy"));  // available prefix already delivered

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_g2, fan_in_fan_out_pipeline_and_singleflight) {
  LoopThread thread("uvpp.go_g2.combinators");
  CHECK_EQ(thread.Start(), 0);

  // Singleflight: three concurrent callers share one execution.
  Singleflight<int> flight;
  std::atomic<int> calls{0};
  std::atomic<int> v1{kPending};
  std::atomic<int> c1{kPending};
  std::atomic<int> c2{kPending};
  std::atomic<int> v2{kPending};
  UVPP_GO(thread.loop(), SingleflightCallerTask(&flight, &calls, &c1, &v1));
  UVPP_GO(thread.loop(), SingleflightCallerTask(&flight, &calls, &c2, &v2));
  CHECK_TRUE(WaitFor([&]() { return c1.load() != kPending && c2.load() != kPending; }, 3s));
  CHECK_EQ(calls.load(), 1);
  CHECK_EQ(c1.load(), 0);
  CHECK_EQ(c2.load(), 0);
  CHECK_EQ(v1.load(), 7);
  CHECK_EQ(v2.load(), 7);
  CHECK_EQ(flight.in_flight(), static_cast<std::size_t>(0));

  std::atomic<int> fail_calls{0};
  std::atomic<int> fail_code{kPending};
  UVPP_GO(thread.loop(), SingleflightFailureTask(&flight, &fail_calls, &fail_code));
  CHECK_TRUE(WaitFor([&]() { return fail_code.load() != kPending; }, 3s));
  CHECK_EQ(fail_code.load(), UV_EPERM);
  CHECK_EQ(fail_calls.load(), 1);

  // FanIn merges two closed channels.
  Channel<int> a(2), b(2), merged(4);
  a.TrySend(1); a.TrySend(2); a.Close();
  b.TrySend(3); b.TrySend(4); b.Close();
  DoneOutcome fanin_out;
  UVPP_GO(thread.loop(), FanInTask(thread.loop(), {&a, &b}, &merged, &fanin_out));
  CHECK_TRUE(WaitFor([&]() { return fanin_out.done.load() == 1; }, 3s));
  CHECK_EQ(fanin_out.code.load(), 0);
  CHECK_TRUE(merged.closed());
  std::vector<int> got;
  for (;;) {
    auto value = merged.TryRecv();
    if (!value) break;
    got.push_back(*value);
  }
  std::sort(got.begin(), got.end());
  CHECK_EQ(got.size(), std::size_t{4});
  CHECK_TRUE((got == std::vector<int>{1, 2, 3, 4}));

  // FanOut broadcasts one input to two outputs.
  Channel<int> input(2), out1(2), out2(2);
  input.TrySend(5); input.TrySend(6); input.Close();
  DoneOutcome fanout_out;
  UVPP_GO(thread.loop(), FanOutTask(&input, {&out1, &out2}, &fanout_out));
  CHECK_TRUE(WaitFor([&]() { return fanout_out.done.load() == 1; }, 3s));
  CHECK_EQ(fanout_out.code.load(), 0);
  CHECK_TRUE(out1.closed());
  CHECK_TRUE(out2.closed());
  for (Channel<int>* ch : {&out1, &out2}) {
    CHECK_EQ(ch->Len(), std::size_t{2});
  }
  CHECK_EQ(out1.TryRecv().value(), 5);
  CHECK_EQ(out1.TryRecv().value(), 6);
  CHECK_EQ(out2.TryRecv().value(), 5);
  CHECK_EQ(out2.TryRecv().value(), 6);

  // Pipeline maps values and closes its output at input EOF.
  Channel<int> p_in(2), p_out(2);
  p_in.TrySend(2); p_in.TrySend(3); p_in.Close();
  DoneOutcome pipe_out;
  UVPP_GO(thread.loop(), PipelineTask(&p_in, &p_out, &pipe_out));
  CHECK_TRUE(WaitFor([&]() { return pipe_out.done.load() == 1; }, 3s));
  CHECK_EQ(pipe_out.code.load(), 0);
  CHECK_TRUE(p_out.closed());
  CHECK_EQ(p_out.TryRecv().value(), 20);
  CHECK_EQ(p_out.TryRecv().value(), 30);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_g2, go_on_thread_affinity_and_join) {
  LoopThread thread("uvpp.go_g2.goon");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> ran{0};
  std::atomic<int> on_loop{0};
  JoinHandle handle = GoOn(thread.loop(), [&]() {
    on_loop.store(thread.loop()->IsLoopThread() ? 1 : 0);
    ran.store(1);
  });
  CHECK_TRUE(WaitFor([&]() { return ran.load() == 1; }, 3s));
  CHECK_EQ(on_loop.load(), 1);

  std::atomic<int> join_code{kPending};
  UVPP_GO(thread.loop(), GroupReader(std::move(handle), &join_code));
  CHECK_TRUE(WaitFor([&]() { return join_code.load() != kPending; }, 3s));
  CHECK_EQ(join_code.load(), 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_g2, errgroup_limit_and_aggregate_errors) {
  LoopThread thread("uvpp.go_g2.errgroup");
  CHECK_EQ(thread.Start(), 0);

  struct WaitDriver {
    static Task<void> Run(ErrGroup* g, std::atomic<int>* done, std::atomic<int>* code) {
      auto result = co_await *g;
      code->store(result ? 0 : result.error());
      done->store(1);
    }
  };

  // Concurrency limit is observed and every member still completes.
  {
    std::atomic<int> active{0};
    std::atomic<int> max_active{0};
    std::atomic<int> finished{0};
    std::unique_ptr<ErrGroup> group;
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      group = std::make_unique<ErrGroup>(thread.loop(), ErrGroupOptions{.limit = 2, .aggregate_errors = true});
      for (int i = 0; i < 6; ++i) {
        group->Go([&](CancelToken token) { return LimitedWork(&active, &max_active, &finished, token); });
      }
    }));
    CHECK_EQ(group->limit(), std::size_t{2});
    CHECK_EQ(group->size(), std::size_t{6});
    std::atomic<int> group_done{kPending};
    std::atomic<int> group_code{kPending};
    UVPP_GO(thread.loop(), WaitDriver::Run(group.get(), &group_done, &group_code));
    CHECK_TRUE(WaitFor([&]() { return group_done.load() != kPending; }, 5s));
    CHECK_EQ(group_code.load(), 0);
    CHECK_EQ(finished.load(), 6);
    CHECK_TRUE(max_active.load() <= 2);
    CHECK_TRUE(max_active.load() >= 1);
    CHECK_TRUE(group->errors().empty());
    CHECK_TRUE(thread.RunInLoopSync([&]() { group.reset(); }));
  }

  // Aggregate mode records every non-cancellation failure; result is the first.
  {
    std::unique_ptr<ErrGroup> failing;
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      failing = std::make_unique<ErrGroup>(thread.loop(), ErrGroupOptions{.limit = 3, .aggregate_errors = true});
      failing->Go([]() { return FailingWork(UV_EINVAL); });
      failing->Go([]() { return FailingWork(UV_EPERM); });
      failing->Go([]() { return FailingWork(UV_ENOENT); });
    }));
    std::atomic<int> fail_done{kPending};
    std::atomic<int> fail_code{kPending};
    UVPP_GO(thread.loop(), WaitDriver::Run(failing.get(), &fail_done, &fail_code));
    CHECK_TRUE(WaitFor([&]() { return fail_done.load() != kPending; }, 5s));
    CHECK_TRUE(fail_code.load() == UV_EINVAL || fail_code.load() == UV_EPERM ||
               fail_code.load() == UV_ENOENT);
    auto errors = failing->errors();
    CHECK_EQ(errors.size(), std::size_t{3});
    CHECK_TRUE(std::find(errors.begin(), errors.end(), UV_EINVAL) != errors.end());
    CHECK_TRUE(std::find(errors.begin(), errors.end(), UV_EPERM) != errors.end());
    CHECK_TRUE(std::find(errors.begin(), errors.end(), UV_ENOENT) != errors.end());
    CHECK_TRUE(thread.RunInLoopSync([&]() { failing.reset(); }));
  }

  thread.Stop();
  thread.Join();
}

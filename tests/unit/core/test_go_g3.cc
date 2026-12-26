// v4.15: Go coroutine parity wave G3 -- scheduling fairness (SchedYield),
// loop/coroutine observability, cookbook idiom semantics, loop teardown.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;
using namespace uvpp;
using uvpp_test::Guarded;
using uvpp_test::WaitFor;

namespace {

constexpr int kPending = 1000000;

Task<void> YieldingTask(Guarded<std::string>* order, std::atomic<int>* done) {
  order->with([](std::string& s) { s += "A1 "; });
  co_await SchedYield();
  order->with([](std::string& s) { s += "A2 "; });
  done->store(1);
}

Task<void> PeerTask(Guarded<std::string>* order, std::atomic<int>* done) {
  order->with([](std::string& s) { s += "B1 "; });
  co_await SchedYield();
  order->with([](std::string& s) { s += "B2 "; });
  done->store(1);
}

Task<void> BusyTask(std::atomic<int>* done) {
  const auto start = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() - start < 12ms) {
  }
  done->store(1);
  co_return;
}

Task<void> ParkTask(std::atomic<int>* done) {
  co_await SchedYield();
  auto result = co_await SleepFor(8ms);
  done->store(result ? 1 : result.error());
}

Task<void> ChannelReceiverTask(Channel<int>* channel, std::atomic<int>* done) {
  auto value = co_await channel->Recv();
  done->store(value ? *value : value.error());
}

Task<void> ChannelSenderTask(Channel<int>* channel) {
  co_await SchedYield();
  (void)co_await channel->Send(7);
}

Task<void> CancelSleepTask(std::atomic<int>* done) {
  auto result = co_await SleepFor(500ms);
  done->store(result ? 1 : result.error());
}

Task<void> ContextSelectTask(Loop* loop, std::atomic<int>* index, std::atomic<int>* timeout,
                             std::atomic<int>* done) {
  Context ctx = Context::Background().WithTimeout(loop, 12ms);
  auto chosen = co_await Select(SelectCancel(ctx.Done(), []() {}), SelectSleep(300ms, []() {}));
  index->store(chosen ? static_cast<int>(*chosen) : chosen.error());
  timeout->store(ctx.IsTimeout() ? 1 : 0);
  done->store(1);
}

Task<void> CloseReceiverTask(Channel<int>* channel, std::atomic<int>* code, std::atomic<int>* done) {
  auto value = co_await channel->Recv();
  code->store(value ? 0 : value.error());
  done->fetch_add(1);
}

Task<void> TickerDrainTask(Loop* loop, std::atomic<int>* ticks, std::atomic<int>* code,
                           std::atomic<int>* done) {
  Ticker ticker(loop, 5ms);
  for (int i = 0; i < 3; ++i) {
    auto tick = co_await ticker.Tick();
    if (!tick) {
      code->store(tick.error());
      done->store(1);
      co_return;
    }
    ticks->fetch_add(1);
  }
  ticker.Stop();
  for (;;) {
    auto tick = co_await ticker.Tick();
    if (!tick) {
      code->store(tick.error());
      break;
    }
    ticks->fetch_add(1);
  }
  done->store(1);
}

Task<Result<void>> FailingAfterDelay(std::chrono::milliseconds delay, CancelToken token) {
  auto slept = co_await SleepFor(delay, token);
  if (!slept) co_return slept;
  co_return Error(UV_EINVAL);
}

Task<Result<void>> SiblingSleepTask(std::atomic<int>* sibling, CancelToken token) {
  auto r = co_await SleepFor(500ms, token);
  sibling->store(r ? 0 : r.error());
  co_return r;
}

Task<void> ErrGroupCancelTask(Loop* loop, std::atomic<int>* group_code, std::atomic<int>* sibling_code,
                              std::atomic<int>* done) {
  ErrGroup group(loop, ErrGroupOptions{.limit = 2, .aggregate_errors = true});
  group.Go([&](CancelToken token) { return FailingAfterDelay(5ms, token); });
  group.Go([&](CancelToken token) { return SiblingSleepTask(sibling_code, token); });
  auto result = co_await group;
  group_code->store(result ? 0 : result.error());
  done->store(1);
}

Task<void> ParkOnChannel(Channel<int>* channel, std::atomic<int>* started) {
  started->fetch_add(1);
  auto value = co_await channel->Recv();
  (void)value;
}

Task<void> ParkOnSelect(std::atomic<int>* started) {
  started->fetch_add(1);
  auto chosen = co_await Select(SelectSleep(10000ms, []() {}));
  (void)chosen;
}

}  // namespace

UVPP_TEST(go_g3, sched_yield_cooperative_fairness) {
  LoopThread thread("uvpp.go_g3.yield");
  CHECK_EQ(thread.Start(), 0);
  Guarded<std::string> order;
  std::atomic<int> done_a{0};
  std::atomic<int> done_b{0};
  // Spawn both on the loop thread so their start order and yield continuations
  // are deterministic: A yields, B runs and yields, then A and B resume FIFO.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), YieldingTask(&order, &done_a));
    UVPP_GO(thread.loop(), PeerTask(&order, &done_b));
  }));
  CHECK_TRUE(WaitFor([&]() { return done_a.load() == 1 && done_b.load() == 1; }, 3s));
  const std::string sequence = order.with([](const std::string& s) { return s; });
  CHECK_EQ(sequence, std::string("A1 B1 A2 B2 "));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(go_g3, metrics_tasks_parks_cancels_wait_quantiles_and_long_task) {
  Loop::Options options;
  options.long_task_warn_threshold = 2ms;
  // This test asserts the measurements themselves, so it has to ask for them:
  // kAuto switches them off on hosts where reading the clock costs more than the
  // operation being timed (see Loop::Options::timing_metrics).
  options.timing_metrics = Loop::Options::TimingMetrics::kOn;
  LoopThread thread("uvpp.go_g3.metrics", options);
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(0);
  std::atomic<int> busy_done{0};
  std::atomic<int> park_done{0};
  std::atomic<int> recv_done{0};
  std::atomic<int> cancel_done{kPending};
  std::unique_ptr<JoinHandle> sleeping;
  std::unique_ptr<CancelSource> source;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), ParkTask(&park_done));
    UVPP_GO(thread.loop(), ChannelReceiverTask(channel.get(), &recv_done));
    UVPP_GO(thread.loop(), ChannelSenderTask(channel.get()));
    sleeping = std::make_unique<JoinHandle>(Spawn(thread.loop(), CancelSleepTask(&cancel_done)));
    sleeping->Cancel();
    source = std::make_unique<CancelSource>(thread.loop());
    source->Cancel();
  }));

  CHECK_TRUE(WaitFor([&]() {
    return park_done.load() == 1 && recv_done.load() == 7 &&
           cancel_done.load() == UV_ECANCELED;
  }, 3s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    sleeping.reset();
    source.reset();
    // Run the long CPU bound body only after the real timer waits completed:
    // libuv timers armed during this 12 ms busy slice would see a stale
    // loop->time, which is exactly why uvpp documents SchedYield() for long work.
    UVPP_GO(thread.loop(), BusyTask(&busy_done));
  }));
  CHECK_TRUE(WaitFor([&]() { return busy_done.load() == 1; }, 3s));

  Loop::Metrics metrics;
  bool metrics_ok = false;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    metrics_ok = thread.loop()->GetMetrics(&metrics) == 0;
  }));
  CHECK_TRUE(metrics_ok);
  CHECK_GE(metrics.tasks_spawned, std::uint64_t{4});
  CHECK_GE(metrics.tasks_completed, std::uint64_t{4});
  CHECK_GE(metrics.parks, std::uint64_t{4});
  CHECK_GE(metrics.cancels, std::uint64_t{2});
  CHECK_GE(metrics.wait_p50_ns, std::uint64_t{1});
  CHECK_TRUE(metrics.wait_p50_ns <= metrics.wait_p95_ns);
  CHECK_TRUE(metrics.wait_p95_ns <= metrics.wait_p99_ns);
  CHECK_GE(metrics.max_wait_ns, std::uint64_t{1000000});
  CHECK_GE(metrics.long_task_warnings, std::uint64_t{1});
  CHECK_GE(metrics.max_task_duration_ns, std::uint64_t{2000000});
  CHECK_EQ(metrics.live_coroutines, std::size_t{0});

  thread.Stop();
  thread.Join();
  channel.reset();
}

UVPP_TEST(go_g3, context_select_ticker_channel_close_semantics) {
  LoopThread thread("uvpp.go_g3.idioms");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> index{-1};
  std::atomic<int> timeout{0};
  std::atomic<int> ctx_done{0};
  UVPP_GO(thread.loop(), ContextSelectTask(thread.loop(), &index, &timeout, &ctx_done));
  CHECK_TRUE(WaitFor([&]() { return ctx_done.load() == 1; }, 3s));
  CHECK_EQ(index.load(), 0);
  CHECK_EQ(timeout.load(), 1);

  std::atomic<int> tick_count{0};
  std::atomic<int> tick_code{kPending};
  std::atomic<int> ticker_done{0};
  UVPP_GO(thread.loop(), TickerDrainTask(thread.loop(), &tick_count, &tick_code, &ticker_done));
  CHECK_TRUE(WaitFor([&]() { return ticker_done.load() == 1; }, 3s));
  CHECK_GE(tick_count.load(), 3);
  CHECK_EQ(tick_code.load(), UV_EOF);

  auto channel = std::make_shared<Channel<int>>(0);
  std::atomic<int> code{0};
  std::atomic<int> closed{0};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    for (int i = 0; i < 3; ++i) {
      UVPP_GO(thread.loop(), CloseReceiverTask(channel.get(), &code, &closed));
    }
    channel->Close();
  }));
  CHECK_TRUE(WaitFor([&]() { return closed.load() == 3; }, 3s));
  CHECK_EQ(code.load(), UV_EOF);

  std::atomic<int> group_code{kPending};
  std::atomic<int> sibling_code{kPending};
  std::atomic<int> group_done{0};
  UVPP_GO(thread.loop(), ErrGroupCancelTask(thread.loop(), &group_code, &sibling_code, &group_done));
  CHECK_TRUE(WaitFor([&]() { return group_done.load() == 1; }, 3s));
  CHECK_EQ(group_code.load(), UV_EINVAL);
  CHECK_EQ(sibling_code.load(), UV_ECANCELED);

  thread.Stop();
  thread.Join();
  channel.reset();
}

UVPP_TEST(go_g3, parked_work_loop_teardown_is_clean) {
  const std::size_t close_failures_before = Loop::CloseFailures();
  auto channel = std::make_shared<Channel<int>>(0);
  std::atomic<int> started{0};
  {
    LoopThread thread("uvpp.go_g3.teardown");
    CHECK_EQ(thread.Start(), 0);
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      UVPP_GO(thread.loop(), ParkOnChannel(channel.get(), &started));
      UVPP_GO(thread.loop(), ParkOnSelect(&started));
    }));
    CHECK_TRUE(WaitFor([&]() { return started.load() == 2; }, 3s));
    thread.Stop();
    thread.Join();
  }
  channel.reset();
  CHECK_EQ(Loop::CloseFailures(), close_failures_before);
}

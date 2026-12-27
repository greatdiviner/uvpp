// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace uvpp;
using namespace std::chrono_literals;
using uvpp_test::WaitFor;

namespace {

std::atomic<std::uint64_t> g_fake_continuous_ns{0};

Result<clock::Nanos> FakeContinuousSource() {
  return g_fake_continuous_ns.load(std::memory_order_acquire);
}

Result<clock::Nanos> FailingClockSource() { return Error(UV_EIO); }

struct ContinuousOverride {
  ContinuousOverride(std::uint64_t start_ns, Result<clock::Nanos> (*source)()) {
    g_fake_continuous_ns.store(start_ns, std::memory_order_release);
    clock::SetSourceForTest(clock_type::continuous, source);
  }
  ~ContinuousOverride() { clock::SetSourceForTest(clock_type::continuous, nullptr); }
};

void AdvanceFakeMillis(std::uint64_t ms) {
  g_fake_continuous_ns.fetch_add(ms * 1000000ULL, std::memory_order_acq_rel);
}

}  // namespace

UVPP_TEST(timer, one_shot_fires_once) {
  LoopThread thread("uvpp.timer.once");
  thread.Start();

  std::atomic<int> hits{0};
  auto timer = thread.MakeOnLoop<Timer>(thread.loop());
  CHECK_TRUE(timer != nullptr);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    timer->Start(10ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); });
  }));

  CHECK_TRUE(WaitFor([&]() { return hits.load() == 1; }, 2s));
  std::this_thread::sleep_for(60ms);
  CHECK_EQ(hits.load(), 1);
  // Handle state belongs to the loop thread: ask there instead of racing.
  bool active = true;
  CHECK_TRUE(thread.RunInLoopSync([&]() { active = timer->IsActive(); }));
  CHECK_FALSE(active);

  CHECK_TRUE(timer->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(timer, repeating_timer_and_stop) {
  LoopThread thread("uvpp.timer.repeat");
  thread.Start();

  std::atomic<int> hits{0};
  auto timer = thread.MakeOnLoop<Timer>(thread.loop());
  CHECK_TRUE(timer != nullptr);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    timer->Start(5ms, 5ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); });
  }));

  CHECK_TRUE(WaitFor([&]() { return hits.load() >= 3; }, 3s));
  bool repeating = false;
  CHECK_TRUE(thread.RunInLoopSync([&]() { repeating = timer->IsRepeating(); }));
  CHECK_TRUE(repeating);

  thread.RunInLoopSync([&]() { timer->Stop(); });
  const int snapshot = hits.load();
  std::this_thread::sleep_for(50ms);
  CHECK_EQ(hits.load(), snapshot);

  CHECK_TRUE(timer->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(timer, again_resumes_after_stop) {
  LoopThread thread("uvpp.timer.again");
  thread.Start();

  std::atomic<int> hits{0};
  auto timer = thread.MakeOnLoop<Timer>(thread.loop());
  CHECK_TRUE(timer != nullptr);

  thread.RunInLoopSync([&]() {
    timer->Start(5ms, 5ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); });
  });
  CHECK_TRUE(WaitFor([&]() { return hits.load() >= 2; }, 3s));

  thread.RunInLoopSync([&]() { timer->Stop(); });
  const int stopped_at = hits.load();
  CHECK_FALSE(timer->IsActive());

  thread.RunInLoopSync([&]() { timer->Again(); });
  CHECK_TRUE(WaitFor([&]() { return hits.load() > stopped_at + 1; }, 3s));

  CHECK_TRUE(timer->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(timer, reports_interval_and_due_time) {
  LoopThread thread("uvpp.timer.props");
  thread.Start();

  auto timer = thread.MakeOnLoop<Timer>(thread.loop());
  CHECK_TRUE(timer != nullptr);

  thread.RunInLoopSync([&]() {
    timer->Start(200ms, 100ms, []() {});
    CHECK_EQ(timer->repeat().count(), 100);
    CHECK_TRUE(timer->due_in().count() > 0);
  });

  thread.RunInLoopSync([&]() {
    timer->Stop();
    timer->SetRepeat(250ms);
    CHECK_EQ(timer->repeat().count(), 250);
  });

  CHECK_TRUE(timer->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(timer, self_closing_timer_detaches) {
  LoopThread thread("uvpp.timer.selfclose");
  thread.Start();

  std::atomic<int> hits{0};
  auto timer = thread.MakeOnLoop<Timer>(thread.loop());
  CHECK_TRUE(timer != nullptr);

  thread.RunInLoopSync([&]() {
    timer->SetSelfClosing(true);
    timer->Start(5ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); });
  });

  CHECK_TRUE(WaitFor([&]() { return hits.load() == 1; }, 2s));
  CHECK_TRUE(WaitFor([&]() { return !timer->IsOpen(); }, 2s));

  // The handle is gone, so closing again must be a harmless no-op.
  timer->Close();

  thread.Stop();
  thread.Join();
}

UVPP_TEST(timer, loop_run_after_convenience) {
  LoopThread thread("uvpp.timer.run_after");
  thread.Start();

  std::atomic<int> hits{0};
  std::shared_ptr<Timer> timer;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    timer = thread.loop()->RunAfter(5ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); });
  }));

  CHECK_TRUE(WaitFor([&]() { return hits.load() == 1; }, 2s));
  CHECK_TRUE(WaitFor([&]() { return !timer->IsOpen(); }, 2s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(timer, continuous_timer_fires_on_real_clock) {
  LoopThread thread("uvpp.timer.cont");
  thread.Start();

  std::atomic<int> hits{0};
  auto timer = thread.MakeOnLoop<Timer>(thread.loop());
  CHECK_TRUE(timer != nullptr);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(timer->Start(10ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); },
                         clock_type::continuous), 0);
    CHECK_TRUE(timer->clock() == clock_type::continuous);
  }));

  CHECK_TRUE(WaitFor([&]() { return hits.load() == 1; }, 2s));
  bool active = true;
  CHECK_TRUE(thread.RunInLoopSync([&]() { active = timer->IsActive(); }));
  CHECK_FALSE(active);

  CHECK_TRUE(timer->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(timer, continuous_options_start_again_stop_and_due_in) {
  ContinuousOverride clock_guard(100000000000ULL, &FakeContinuousSource);  // 100 s
  auto loop = Loop::Create();
  CHECK_TRUE(loop != nullptr);

  auto timer = Timer::Create(loop.get(), Timer::Options{clock_type::continuous, false});
  CHECK_TRUE(timer != nullptr);
  CHECK_TRUE(timer->clock() == clock_type::continuous);

  int hits = 0;
  CHECK_EQ(timer->Start(20s, [&]() { ++hits; }), 0);
  CHECK_EQ(timer->repeat().count(), 0);
  CHECK_EQ(timer->due_in().count(), 20000);
  CHECK_TRUE(timer->IsActive());

  loop->RunNoWait();  // clock has not moved: must not fire early
  CHECK_EQ(hits, 0);
  CHECK_TRUE(timer->IsActive());

  AdvanceFakeMillis(21000);  // jumped past the 20 s deadline
  loop->RunNoWait();         // pre-iteration compensation fires it once
  CHECK_EQ(hits, 1);
  CHECK_FALSE(timer->IsActive());
  CHECK_EQ(timer->due_in().count(), 0);
  CHECK_EQ(timer->Again(), static_cast<int>(UV_EINVAL));  // one-shot has no repeat

  CHECK_EQ(timer->Start(5s, 5s, [&]() { ++hits; }, clock_type::continuous), 0);
  CHECK_EQ(timer->repeat().count(), 5000);
  CHECK_EQ(timer->due_in().count(), 5000);
  AdvanceFakeMillis(5000);
  loop->RunNoWait();
  CHECK_EQ(hits, 2);
  CHECK_EQ(timer->due_in().count(), 5000);  // next period is in the future

  timer->Stop();
  CHECK_FALSE(timer->IsActive());
  AdvanceFakeMillis(60000);
  loop->RunNoWait();
  CHECK_EQ(hits, 2);

  CHECK_EQ(timer->Again(), 0);
  CHECK_TRUE(timer->IsActive());
  CHECK_EQ(timer->due_in().count(), 5000);
  AdvanceFakeMillis(5000);
  loop->RunNoWait();
  CHECK_EQ(hits, 3);

  timer->Close();
  loop->RunNoWait();
}

UVPP_TEST(timer, continuous_freeze_compensation_orders_and_coalesces) {
  ContinuousOverride clock_guard(100000000000ULL, &FakeContinuousSource);  // 100 s
  auto loop = Loop::Create();
  CHECK_TRUE(loop != nullptr);

  std::vector<int> order;
  int repeat_hits = 0;
  std::shared_ptr<Timer> stopped;
  std::shared_ptr<Timer> new_timer;

  Timer::Options cont{clock_type::continuous, false};
  auto early = Timer::Create(loop.get(), cont);
  auto repeat = Timer::Create(loop.get(), cont);
  auto mid = Timer::Create(loop.get(), cont);
  stopped = Timer::Create(loop.get(), cont);
  auto late = Timer::Create(loop.get(), cont);
  CHECK_TRUE(early && repeat && mid && stopped && late);

  CHECK_EQ(early->Start(20s, [&]() {
             order.push_back(1);
             stopped->Stop();  // a later due timer in the same batch must not fire
             new_timer = Timer::Create(loop.get(), cont);
             new_timer->Start(0ms, [&]() { order.push_back(5); });
           }), 0);
  CHECK_EQ(repeat->Start(30s, 10s, [&]() {
             order.push_back(2);
             ++repeat_hits;
           }), 0);
  CHECK_EQ(stopped->Start(40s, [&]() { order.push_back(99); }), 0);
  CHECK_EQ(mid->Start(50s, [&]() { order.push_back(3); }), 0);
  CHECK_EQ(late->Start(120s, [&]() { order.push_back(4); }), 0);

  loop->RunNoWait();
  CHECK_TRUE(order.empty());

  // Simulate a 30 minute device suspend: the continuous clock jumps forward
  // while no loop iteration ran.
  AdvanceFakeMillis(30ULL * 60ULL * 1000ULL);
  loop->RunNoWait();

  // Due order by deadline: early (120), repeat (130), mid (150), late (220).
  // stopped (140) was stopped by early; new_timer (deadline == now) waits for
  // the next iteration because the due list was snapshotted before callbacks.
  CHECK_EQ(order.size(), std::size_t{4});
  CHECK_EQ(order[0], 1);
  CHECK_EQ(order[1], 2);
  CHECK_EQ(order[2], 3);
  CHECK_EQ(order[3], 4);
  CHECK_EQ(repeat_hits, 1);
  CHECK_FALSE(stopped->IsActive());
  CHECK_TRUE(repeat->IsActive());
  CHECK_TRUE(new_timer != nullptr);
  CHECK_EQ(repeat->due_in().count(), 10000);  // coalesced to next future period

  loop->RunNoWait();
  CHECK_EQ(order.size(), std::size_t{5});
  CHECK_EQ(order[4], 5);

  AdvanceFakeMillis(10000);
  loop->RunNoWait();
  CHECK_EQ(repeat_hits, 2);
  CHECK_EQ(repeat->due_in().count(), 10000);

  // A long second freeze advances the repeating timer exactly once (no burst).
  AdvanceFakeMillis(60ULL * 60ULL * 1000ULL);
  loop->RunNoWait();
  CHECK_EQ(repeat_hits, 3);
  CHECK_EQ(repeat->due_in().count(), 10000);
  CHECK_EQ(order.size(), std::size_t{7});  // 1,2,3,4,5 + one "2" per repeat hit
  CHECK_EQ(order[5], 2);
  CHECK_EQ(order[6], 2);

  early->Close();
  repeat->Close();
  mid->Close();
  stopped->Close();
  late->Close();
  new_timer->Close();
  loop->RunNoWait();
}

UVPP_TEST(timer, continuous_failure_and_factory_overloads) {
  ContinuousOverride clock_guard(0, &FailingClockSource);
  auto loop = Loop::Create();
  CHECK_TRUE(loop != nullptr);

  auto timer = Timer::Create(loop.get(), Timer::Options{clock_type::continuous, false});
  CHECK_TRUE(timer != nullptr);
  CHECK_EQ(timer->Start(10ms, []() {}), static_cast<int>(UV_EIO));
  CHECK_FALSE(timer->IsActive());

  auto uptime = Timer::Create(loop.get());
  CHECK_TRUE(uptime->clock() == clock_type::uptime);
  CHECK_EQ(uptime->Start(10ms, []() {}), 0);
  uptime->Stop();

  int error = 0;
  auto failed = loop->RunAfter(5ms, []() {}, clock_type::continuous, &error);
  CHECK_TRUE(failed == nullptr);
  CHECK_EQ(error, static_cast<int>(UV_EIO));
  timer->Close();
  uptime->Close();
  loop->RunNoWait();
}

UVPP_TEST(timer, continuous_run_after_and_run_every_factories) {
  ContinuousOverride clock_guard(5000000000ULL, &FakeContinuousSource);
  auto loop = Loop::Create();
  CHECK_TRUE(loop != nullptr);

  int after_hits = 0;
  int error = -1;
  auto after = loop->RunAfter(0ms, [&]() { ++after_hits; }, clock_type::continuous, &error);
  CHECK_TRUE(after != nullptr);
  CHECK_EQ(error, 0);
  CHECK_TRUE(after->clock() == clock_type::continuous);
  loop->RunNoWait();
  CHECK_EQ(after_hits, 1);
  CHECK_FALSE(after->IsOpen());

  int every_hits = 0;
  auto every = loop->RunEvery(25ms, [&]() { ++every_hits; }, clock_type::continuous, &error);
  CHECK_TRUE(every != nullptr);
  CHECK_EQ(error, 0);
  CHECK_TRUE(every->clock() == clock_type::continuous);
  CHECK_EQ(every->repeat().count(), 25);
  CHECK_EQ(every_hits, 0);
  every->Close();
  loop->RunNoWait();
  CHECK_EQ(every_hits, 0);
}

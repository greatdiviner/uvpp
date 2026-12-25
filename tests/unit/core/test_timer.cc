// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace uvpp;
using namespace std::chrono_literals;
using uvpp_test::WaitFor;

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

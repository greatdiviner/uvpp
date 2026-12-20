// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace uvpp;
using namespace std::chrono_literals;
using uvpp_test::WaitFor;

UVPP_TEST(lifetime, dropping_a_timer_without_close_is_safe) {
  LoopThread thread("uvpp.life.drop");
  thread.Start();

  std::atomic<int> fired{0};
  std::vector<std::shared_ptr<Timer>> dropped;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    for (int i = 0; i < 100; ++i) {
      auto timer = Timer::Create(thread.loop());
      timer->Start(1ms, [&]() { fired.fetch_add(1, std::memory_order_relaxed); });
      // No Close(): the destructor has to request it.
      dropped.push_back(timer);
    }
  }));

  // Dropped on a foreign thread: the destructor has to marshal uv_close() onto
  // the loop thread and must not free the handle before libuv is done with it.
  dropped.clear();
  CHECK_TRUE(WaitFor([&]() { return thread.loop()->PendingTasks() == 0; }, 3s));

  // The loop must still be healthy afterwards.
  std::atomic<bool> alive{false};
  CHECK_TRUE(thread.Post([&]() { alive.store(thread.loop()->IsLoopThread()); }));
  CHECK_TRUE(WaitFor([&]() { return alive.load(); }, 3s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(lifetime, destroying_on_loop_thread_cancels_callback) {
  LoopThread thread("uvpp.life.cancel");
  thread.Start();

  std::atomic<int> fired{0};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto timer = Timer::Create(thread.loop());
    timer->Start(30ms, [&]() { fired.fetch_add(1, std::memory_order_relaxed); });
    // Destroyed on the loop thread: uv_close() can run right away, so the
    // pending timeout must never be delivered.
  }));

  std::this_thread::sleep_for(150ms);
  CHECK_EQ(fired.load(), 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(lifetime, close_from_foreign_thread_completes) {
  LoopThread thread("uvpp.life.foreign");
  thread.Start();

  std::atomic<int> hits{0};
  auto timer = thread.MakeOnLoop<Timer>(thread.loop());
  CHECK_TRUE(timer != nullptr);
  thread.RunInLoopSync([&]() {
    timer->Start(5ms, 5ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); });
  });
  CHECK_TRUE(WaitFor([&]() { return hits.load() > 0; }, 3s));

  // Main thread request: must be marshalled onto the loop thread.
  CHECK_TRUE(timer->CloseAndWait(2s));
  CHECK_FALSE(timer->IsOpen());

  const int snapshot = hits.load();
  std::this_thread::sleep_for(40ms);
  CHECK_EQ(hits.load(), snapshot);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(lifetime, many_handles_create_and_destroy) {
  LoopThread thread("uvpp.life.many");
  thread.Start();

  std::vector<std::shared_ptr<Timer>> timers;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    timers.reserve(2000);
    for (int i = 0; i < 2000; ++i) {
      auto timer = Timer::Create(thread.loop());
      timer->Start(50ms, []() {});
      timers.push_back(timer);
    }
    for (auto& timer : timers) {
      timer->Close();
    }
    timers.clear();
  }));

  CHECK_TRUE(WaitFor([&]() { return thread.loop()->PendingTasks() == 0; }, 3s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(lifetime, loop_teardown_closes_live_handles) {
  std::shared_ptr<Timer> timer;
  std::shared_ptr<Timer> repeating;
  std::atomic<int> hits{0};

  {
    LoopThread thread("uvpp.life.teardown");
    thread.Start();

    timer = thread.MakeOnLoop<Timer>(thread.loop());
    repeating = thread.MakeOnLoop<Timer>(thread.loop());
    CHECK_TRUE(timer != nullptr);
    CHECK_TRUE(repeating != nullptr);

    thread.RunInLoopSync([&]() {
      timer->Start(500ms, []() {});
      repeating->Start(5ms, 5ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); });
    });

    CHECK_TRUE(WaitFor([&]() { return hits.load() > 0; }, 3s));
    thread.Stop();
    thread.Join();
  }

  // The loop is gone: the wrappers must have been detached safely.
  CHECK_FALSE(timer->IsOpen());
  CHECK_FALSE(repeating->IsOpen());
  timer->Close();      // no-op
  repeating->Close();  // no-op
}

UVPP_TEST(lifetime, handle_outlives_loop_and_is_destroyed_last) {
  std::shared_ptr<Async> async;
  {
    LoopThread thread("uvpp.life.outlive");
    thread.Start();
    async = thread.MakeOnLoop<Async>(thread.loop(), []() {});
    CHECK_TRUE(async != nullptr);
    CHECK_EQ(async->Send(), 0);
    thread.Stop();
    thread.Join();
  }

  // Destroying the (already closed) wrapper after the loop died must be fine.
  async.reset();
  CHECK_TRUE(true);
}

UVPP_TEST(lifetime, rapid_create_close_cycles) {
  LoopThread thread("uvpp.life.rapid");
  thread.Start();

  std::atomic<int> ticks{0};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    for (int round = 0; round < 50; ++round) {
      auto timer = Timer::Create(thread.loop());
      timer->Start(1ms, []() {});
      auto async = Async::Create(thread.loop(), []() {});
      async->Send();
      timer->Close();
      async->Close();
    }
  }));
  CHECK_TRUE(WaitFor([&]() { return thread.loop()->PendingTasks() == 0; }, 3s));

  // The loop must have survived the churn: a fresh handle still works.
  auto probe = thread.MakeOnLoop<Timer>(thread.loop());
  CHECK_TRUE(probe != nullptr);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    probe->Start(1ms, [&]() { ticks.fetch_add(1, std::memory_order_relaxed); });
  }));
  CHECK_TRUE(WaitFor([&]() { return ticks.load() > 0; }, 3s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(loop, open_handle_count_tracks_handles) {
  auto loop = Loop::Create();
  CHECK_TRUE(loop != nullptr);

  // The internal wakeup uv_async_t is always attached, so an idle loop is 1.
  CHECK_EQ(loop->OpenHandleCount(), static_cast<std::size_t>(1));

  auto timer = loop->MakeTimer();
  CHECK_TRUE(timer != nullptr);
  CHECK_EQ(loop->OpenHandleCount(), static_cast<std::size_t>(2));

  auto async = loop->MakeAsync([]() {});
  CHECK_TRUE(async != nullptr);
  CHECK_EQ(loop->OpenHandleCount(), static_cast<std::size_t>(3));

  timer.reset();
  async.reset();

  // Closing is asynchronous: pump until libuv finished the close callbacks.
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (loop->OpenHandleCount() > 1 && std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    std::this_thread::sleep_for(1ms);
  }
  CHECK_EQ(loop->OpenHandleCount(), static_cast<std::size_t>(1));
}

UVPP_TEST(loop, clean_shutdown_is_not_counted_as_a_failure) {
  const std::size_t before = Loop::CloseFailures();

  {
    auto loop = Loop::Create();
    CHECK_TRUE(loop != nullptr);
    auto timer = loop->MakeTimer();
    CHECK_TRUE(timer != nullptr);
    CHECK_EQ(timer->Start(1ms, []() {}), 0);
    CHECK_TRUE(loop->RunOnce());
  }

  // The destructor closed the timer and the wakeup handle, so uv_loop_close()
  // must have returned 0 - anything else is a leak the runner would report.
  CHECK_EQ(Loop::CloseFailures(), before);
}

// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace uvpp;
using namespace std::chrono_literals;
using uvpp_test::WaitFor;

UVPP_TEST(loop, destroy_active_timer_before_the_loop_runs) {
  auto loop = Loop::Create();
  auto timer = Timer::Create(loop.get());
  timer->Start(50ms, []() {});
  // Destroying the only owner has to request the close even though the loop
  // never ran; the teardown of the loop finishes it.
  timer.reset();
  CHECK_TRUE(timer == nullptr);
}

UVPP_TEST(loop, executes_posted_tasks_in_order) {
  LoopThread thread("uvpp.loop.order");
  thread.Start();

  std::atomic<int> counter{0};
  std::vector<int> order;
  order.reserve(200);

  for (int i = 0; i < 200; ++i) {
    CHECK_TRUE(thread.Post([&counter, &order, i]() {
      counter.fetch_add(1, std::memory_order_relaxed);
      order.push_back(i);
    }));
  }

  CHECK_TRUE(thread.RunInLoopSync([]() {}));
  CHECK_EQ(counter.load(), 200);

  bool ordered = true;
  for (int i = 0; i < static_cast<int>(order.size()); ++i) {
    if (order[static_cast<std::size_t>(i)] != i) {
      ordered = false;
      break;
    }
  }
  CHECK_TRUE(ordered);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(loop, tasks_run_on_the_loop_thread) {
  LoopThread thread("uvpp.loop.thread");
  thread.Start();

  std::atomic<bool> ok{false};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    Loop* current = Loop::Current();
    ok.store(current == thread.loop() && current != nullptr && current->IsLoopThread());
  }));
  CHECK_TRUE(ok.load());

  // The same check from a posted (asynchronous) task.
  std::atomic<bool> async_ok{false};
  CHECK_TRUE(thread.Post([&]() { async_ok.store(thread.loop()->IsLoopThread()); }));
  CHECK_TRUE(WaitFor([&]() { return async_ok.load(); }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(loop, sync_from_loop_thread_runs_inline) {
  LoopThread thread("uvpp.loop.inline");
  thread.Start();

  std::atomic<bool> inner_ran{false};
  std::atomic<bool> returned_true{false};

  CHECK_TRUE(thread.Post([&]() {
    // Must not deadlock, and must have been executed before it returns.
    returned_true.store(thread.loop()->RunInLoopSync([&]() { inner_ran.store(true); }));
  }));

  CHECK_TRUE(WaitFor([&]() { return returned_true.load(); }));
  CHECK_TRUE(inner_ran.load());

  thread.Stop();
  thread.Join();
}

UVPP_TEST(loop, sync_times_out_while_loop_is_busy) {
  LoopThread thread("uvpp.loop.timeout");
  thread.Start();

  std::atomic<bool> busy{false};
  std::atomic<bool> release{false};

  CHECK_TRUE(thread.Post([&]() {
    busy.store(true);
    while (!release.load()) {
      std::this_thread::sleep_for(1ms);
    }
  }));

  CHECK_TRUE(WaitFor([&]() { return busy.load(); }));

  const bool executed = thread.RunInLoopSync([]() {}, 20ms);
  CHECK_FALSE(executed);

  release.store(true);
  std::this_thread::sleep_for(20ms);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(loop, stop_returns_promptly) {
  LoopThread thread("uvpp.loop.stop");
  thread.Start();
  CHECK_TRUE(WaitFor([&]() { return thread.IsRunning(); }));

  const auto begin = std::chrono::steady_clock::now();
  thread.Stop();
  thread.Join();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin);

  CHECK_TRUE(elapsed_ms.count() < 2000);
  CHECK_FALSE(thread.Post([]() {}));
}

UVPP_TEST(loop, pending_tasks_and_shutdown_post) {
  LoopThread thread("uvpp.loop.pending");
  thread.Start();

  std::atomic<bool> busy{false};
  std::atomic<bool> release{false};
  CHECK_TRUE(thread.Post([&]() {
    busy.store(true);
    while (!release.load()) {
      std::this_thread::sleep_for(1ms);
    }
  }));
  CHECK_TRUE(WaitFor([&]() { return busy.load(); }));

  for (int i = 0; i < 10; ++i) {
    CHECK_TRUE(thread.Post([]() {}));
  }
  CHECK_GE(thread.loop()->PendingTasks(), static_cast<std::size_t>(10));

  release.store(true);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(loop, manual_iteration_without_a_thread) {
  auto loop = Loop::Create();
  CHECK_FALSE(loop->IsLoopThread());

  std::atomic<int> hits{0};
  auto timer = Timer::Create(loop.get());
  timer->Start(5ms, [&]() { hits.fetch_add(1, std::memory_order_relaxed); });

  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (hits.load() == 0 && std::chrono::steady_clock::now() < deadline) {
    loop->RunNoWait();
    std::this_thread::sleep_for(1ms);
  }
  CHECK_EQ(hits.load(), 1);

  // Closing and draining manually must be enough for the handle to go away.
  timer->Close();
  for (int i = 0; i < 100 && timer->IsOpen(); ++i) {
    loop->RunNoWait();
  }
  CHECK_FALSE(timer->IsOpen());

  timer.reset();
}

UVPP_TEST(loop, cross_thread_post_after_stop_is_rejected) {
  LoopThread thread("uvpp.loop.reject");
  thread.Start();
  thread.Stop();
  thread.Join();

  CHECK_FALSE(thread.Post([]() {}));
  CHECK_TRUE(thread.loop() == nullptr);
}

UVPP_TEST(loop, run_until_idle_returns_when_nothing_is_left) {
  auto loop = Loop::Create();

  std::atomic<int> fired{0};
  // RunAfter() owns its timer until it fired, so the loop has real work and the
  // handle is gone by the time RunUntilIdle() looks for something to do.
  CHECK_TRUE(loop->RunAfter(5ms, [&]() { fired.fetch_add(1, std::memory_order_relaxed); }) != nullptr);

  CHECK_TRUE(loop->RunUntilIdle());
  CHECK_EQ(fired.load(), 1);
}

UVPP_TEST(loop, destroy_with_a_foreign_closing_handle) {
  auto loop = Loop::Create();

  // A handle uvpp does not own. Its `data` is garbage on purpose: the teardown
  // used to uv_walk() the loop and cast `data` to a HandleCore, which crashed as
  // soon as any third party shared the loop.
  auto* foreign = static_cast<uv_timer_t*>(std::malloc(sizeof(uv_timer_t)));
  CHECK_TRUE(foreign != nullptr);
  CHECK_EQ(uv_timer_init(loop->raw(), foreign), 0);
  foreign->data = reinterpret_cast<void*>(static_cast<std::uintptr_t>(1));
  // Closed but not yet reaped: it is exactly the state that made uv_walk() hand
  // a foreign handle to the destructor.
  uv_close(reinterpret_cast<uv_handle_t*>(foreign), nullptr);

  loop.reset();
  std::free(foreign);

  CHECK_EQ(Loop::CloseFailures(), 0u);
}

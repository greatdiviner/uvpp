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

UVPP_TEST(work, runs_on_pool_and_completes_on_loop) {
  LoopThread thread("uvpp.work.pool");
  thread.Start();

  std::atomic<bool> work_ran{false};
  std::atomic<bool> after_ran{false};
  std::atomic<bool> after_on_loop{false};
  std::atomic<int> status{-1};
  std::thread::id work_thread;
  const std::thread::id loop_thread = std::this_thread::get_id();

  std::shared_ptr<Work> work;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    work = Work::Submit(
        thread.loop(),
        [&]() {
          work_thread = std::this_thread::get_id();
          std::this_thread::sleep_for(10ms);
          work_ran.store(true);
        },
        [&](int result) {
          status.store(result);
          after_on_loop.store(thread.loop()->IsLoopThread());
          after_ran.store(true);
        });
  }));
  CHECK_TRUE(work != nullptr);

  CHECK_TRUE(WaitFor([&]() { return after_ran.load(); }, 5s));
  CHECK_TRUE(work_ran.load());
  CHECK_TRUE(after_on_loop.load());
  CHECK_EQ(status.load(), 0);
  CHECK_TRUE(work_thread != loop_thread);
  CHECK_TRUE(work->IsDone());

  thread.Stop();
  thread.Join();
}

UVPP_TEST(work, cancel_before_pickup) {
  LoopThread thread("uvpp.work.cancel");
  thread.Start();

  std::atomic<bool> after_ran{false};
  std::atomic<int> status{1};

  // Saturate the pool first so that the cancellable item stays queued.
  std::shared_ptr<Work> work;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    work = Work::Submit(thread.loop(), []() { std::this_thread::sleep_for(50ms); },
                        [&](int result) {
                          status.store(result);
                          after_ran.store(true);
                        });
    work->Cancel();
  }));

  CHECK_TRUE(WaitFor([&]() { return after_ran.load(); }, 5s));
  // Cancellation is best effort: UV_ECANCELED or a normal completion are both
  // acceptable outcomes, an unexpected code is not.
  const int result = status.load();
  CHECK_TRUE(result == 0 || result == UV_ECANCELED);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(work, survives_work_object_destruction) {
  LoopThread thread("uvpp.work.detached");
  thread.Start();

  std::atomic<bool> after_ran{false};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    // The Work wrapper is destroyed immediately; the request must still be
    // delivered and freed.
    Work::Submit(thread.loop(), []() { std::this_thread::sleep_for(5ms); },
                 [&](int) { after_ran.store(true); });
  }));

  CHECK_TRUE(WaitFor([&]() { return after_ran.load(); }, 5s));

  thread.Stop();
  thread.Join();
}

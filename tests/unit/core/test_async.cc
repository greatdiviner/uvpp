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

UVPP_TEST(async, wakes_the_loop_from_another_thread) {
  LoopThread thread("uvpp.async.wakeup");
  thread.Start();

  std::atomic<int> hits{0};
  std::atomic<bool> ran_on_loop{false};
  std::atomic<bool> main_thread_sent{false};
  std::thread::id callback_thread;
  std::thread::id main_thread = std::this_thread::get_id();

  auto async = thread.MakeOnLoop<Async>(thread.loop(), [&]() {
    hits.fetch_add(1, std::memory_order_relaxed);
    ran_on_loop.store(thread.loop()->IsLoopThread());
    callback_thread = std::this_thread::get_id();
  });
  CHECK_TRUE(async != nullptr);

  for (int i = 0; i < 100; ++i) {
    CHECK_EQ(async->Send(), 0);
  }
  main_thread_sent.store(true);

  CHECK_TRUE(WaitFor([&]() { return hits.load() > 0; }, 3s));
  // libuv coalesces sends, so at most one callback per send.
  CHECK_TRUE(hits.load() <= 100);
  CHECK_TRUE(ran_on_loop.load());
  CHECK_TRUE(callback_thread != main_thread);

  CHECK_TRUE(async->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(async, callback_can_be_replaced) {
  LoopThread thread("uvpp.async.replace");
  thread.Start();

  std::atomic<int> first{0};
  std::atomic<int> second{0};

  auto async = thread.MakeOnLoop<Async>(thread.loop(), [&]() { first.fetch_add(1); });
  CHECK_TRUE(async != nullptr);

  CHECK_TRUE(thread.RunInLoopSync(
      [&]() { async->SetCallback([&]() { second.fetch_add(1); }); }));

  CHECK_EQ(async->Send(), 0);
  CHECK_TRUE(WaitFor([&]() { return second.load() > 0; }, 3s));
  CHECK_EQ(first.load(), 0);

  CHECK_TRUE(async->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(async, send_after_close_is_rejected) {
  LoopThread thread("uvpp.async.closed");
  thread.Start();

  auto async = thread.MakeOnLoop<Async>(thread.loop(), []() {});
  CHECK_TRUE(async != nullptr);

  CHECK_TRUE(async->CloseAndWait());
  CHECK(async->Send() != 0);
  CHECK_FALSE(async->IsOpen());

  thread.Stop();
  thread.Join();
}

UVPP_TEST(async, pending_sends_survive_close) {
  LoopThread thread("uvpp.async.pending");
  thread.Start();

  std::atomic<int> hits{0};
  auto async = thread.MakeOnLoop<Async>(thread.loop(), [&]() { hits.fetch_add(1); });
  CHECK_TRUE(async != nullptr);

  for (int i = 0; i < 64; ++i) {
    async->Send();
  }
  // Close while sends may still be queued: must not crash, and the close must
  // complete.
  CHECK_TRUE(async->CloseAndWait());

  thread.Stop();
  thread.Join();
}

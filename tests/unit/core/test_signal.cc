// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

#if !defined(_WIN32)
#include <csignal>
#include <unistd.h>
#endif

using namespace uvpp;
using namespace std::chrono_literals;
using uvpp_test::WaitFor;

#if defined(_WIN32)

// libuv delivers signals on Windows through a console control handler, which a
// test process cannot raise without also signalling the whole console group.
// The registration / stop path is still exercised here.
UVPP_TEST(signal, start_and_stop_on_windows) {
  LoopThread thread("uvpp.signal.win");
  thread.Start();

  std::shared_ptr<Signal> signal = thread.MakeOnLoop<Signal>(thread.loop(), SIGINT,
                                                             [](int) {}, false);
  CHECK_TRUE(signal != nullptr);
  CHECK_EQ(signal->signum(), SIGINT);
  CHECK_TRUE(signal->IsActive());

  thread.RunInLoopSync([&]() { signal->Stop(); });
  CHECK_FALSE(signal->IsActive());

  CHECK_TRUE(signal->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signal, unsupported_signal_is_rejected) {
  LoopThread thread("uvpp.signal.unsupported");
  thread.Start();

  int status = 0;
  std::shared_ptr<Signal> probe;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    // SIGUSR1 does not exist on Windows.
    probe = Signal::Create(thread.loop(), 10, [](int) {}, false, &status);
  }));
  CHECK_TRUE(probe == nullptr);
  CHECK_EQ(status, UV_ENOSYS);

  thread.Stop();
  thread.Join();
}

#else

UVPP_TEST(signal, delivers_process_signal) {
  LoopThread thread("uvpp.signal.posix");
  thread.Start();

  std::atomic<int> hits{0};
  std::atomic<int> received{0};

  auto signal = thread.MakeOnLoop<Signal>(thread.loop(), SIGUSR1, [&](int signum) {
    received.store(signum);
    hits.fetch_add(1, std::memory_order_relaxed);
  });
  CHECK_TRUE(signal != nullptr);
  CHECK_TRUE(signal->IsActive());

  CHECK_EQ(::kill(::getpid(), SIGUSR1), 0);
  CHECK_TRUE(WaitFor([&]() { return hits.load() >= 1; }, 3s));
  CHECK_EQ(received.load(), SIGUSR1);

  thread.RunInLoopSync([&]() { signal->Stop(); });
  CHECK_FALSE(signal->IsActive());

  CHECK_TRUE(signal->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signal, oneshot_stops_after_first_delivery) {
  LoopThread thread("uvpp.signal.oneshot");
  thread.Start();

  std::atomic<int> hits{0};
  auto signal = thread.MakeOnLoop<Signal>(thread.loop(), SIGUSR2,
                                          [&](int) { hits.fetch_add(1); }, true);
  CHECK_TRUE(signal != nullptr);

  CHECK_EQ(::kill(::getpid(), SIGUSR2), 0);
  CHECK_TRUE(WaitFor([&]() { return hits.load() == 1; }, 3s));
  CHECK_TRUE(WaitFor(
      [&]() {
        bool active = true;
        thread.RunInLoopSync([&]() { active = signal->IsActive(); });
        return !active;
      },
      2s));

  CHECK_TRUE(signal->CloseAndWait());
  thread.Stop();
  thread.Join();
}

#endif

// Signal handling: Ctrl+C (and SIGTERM on POSIX) shut the loop down cleanly.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>

#include <uvpp/uvpp.h>

int main() {
  using namespace std::chrono_literals;

  uvpp::LoopThread loop_thread("uvpp.example.signal");
  loop_thread.Start();

  std::atomic<int> signals{0};

  loop_thread.RunInLoopSync([&]() {
    uvpp::Loop* loop = loop_thread.loop();

    loop->MakeSignal(SIGINT, [&](int signum) {
      std::printf("caught SIGINT (%d), stopping\n", signum);
      loop->Stop();
    });
#if !defined(_WIN32)
    loop->MakeSignal(SIGTERM, [&](int signum) {
      std::printf("caught SIGTERM (%d), stopping\n", signum);
      loop->Stop();
    });
#endif

    // Something to keep the loop busy and to prove it keeps running.
    loop->RunEvery(1000ms, [&]() {
      signals.fetch_add(1);
      std::printf("still alive (%d seconds), press Ctrl+C to stop\n", signals.load());
    });
  });

  std::printf("press Ctrl+C to stop\n");
  loop_thread.Stop();
  loop_thread.Join();
  std::printf("terminated cleanly\n");
  return 0;
}

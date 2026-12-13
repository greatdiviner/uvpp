// Basic timer + loop: the smallest uvpp program.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <memory>

#include <uvpp/uvpp.h>

int main() {
  using namespace std::chrono_literals;

  uvpp::LoopThread loop_thread("uvpp.example.timer");
  loop_thread.Start();

  int ticks = 0;

  // Handles must be created on the loop thread.
  loop_thread.RunInLoopSync([&]() {
    uvpp::Loop* loop = loop_thread.loop();

    // Fires once, then closes itself.
    loop->RunAfter(200ms, []() { std::printf("one-shot timer fired\n"); });

    // Repeating timer; it stops itself after 5 ticks.
    auto ticker = loop->RunEvery(100ms, [&]() {
      std::printf("tick %d\n", ++ticks);
      if (ticks == 5) {
        loop->Stop();
      }
    });
    (void)ticker;
  });

  loop_thread.Stop();
  loop_thread.Join();
  std::printf("done\n");
  return 0;
}

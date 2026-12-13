// Thread -> loop communication with uv_async, and loop -> thread with
// RunInLoopSync.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>

int main() {
  using namespace std::chrono_literals;

  uvpp::LoopThread loop_thread("uvpp.example.async");
  loop_thread.Start();

  std::atomic<int> handled{0};

  std::shared_ptr<uvpp::Async> async;
  loop_thread.RunInLoopSync([&]() {
    // The callback runs on the loop thread; the producer does not.
    int rc = 0;
    async = uvpp::Async::Create(loop_thread.loop(), [&]() {
      const int value = handled.fetch_add(1) + 1;
      if (value % 100 == 0) {
        std::printf("loop handled %d notifications\n", value);
      }
    }, &rc);
    if (!async) {
      std::printf("Async::Create failed: %s\n", uvpp::StrError(rc).c_str());
    }
  });

  // A producer thread hammering the loop. Sends are coalesced, so the loop will
  // see fewer callbacks than sends - that is expected and is exactly why the
  // callback should drain a queue rather than carry data.
  std::thread producer([&]() {
    for (int i = 0; i < 10000; ++i) {
      async->Send();
    }
  });
  producer.join();

  loop_thread.RunInLoopSync([]() { std::printf("barrier reached\n"); });

  // Ask the loop for a value, synchronously.
  std::string name;
  loop_thread.RunInLoopSync([&]() { name = "uvpp"; });
  std::printf("synchronous result: %s\n", name.c_str());

  loop_thread.Stop();
  loop_thread.Join();
  return 0;
}

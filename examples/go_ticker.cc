// Go-style Ticker cookbook: periodic ticks, slow-consumer coalescing, Stop/EOF.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::Ticker;

namespace {

Task<void> TickDemo(LoopThread* thread, std::atomic<int>* ticks, std::atomic<int>* done) {
  Ticker ticker(thread->loop(), 10ms);
  for (int i = 0; i < 3; ++i) {
    auto tick = co_await ticker.Tick();
    if (!tick) co_return;
    std::printf("tick #%d\n", ++*ticks);
  }
  ticker.Reset(5ms);
  std::printf("ticker reset to 5 ms\n");
  auto next = co_await ticker.Tick();
  if (next) ++*ticks;
  ticker.Stop();
  auto closed = co_await ticker.Tick();
  std::printf("after Stop: %s\n", closed ? "tick" : uvpp::ErrorName(closed.error()));
  done->store(1);
}

}  // namespace

int main() {
  LoopThread thread("uvpp.example.ticker");
  if (thread.Start() != 0) {
    return 1;
  }
  std::atomic<int> ticks{0};
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(), TickDemo(&thread, &ticks, &done));
  while (done.load() == 0) {
    std::this_thread::sleep_for(1ms);
  }
  thread.Stop();
  thread.Join();
  return ticks.load() == 4 ? 0 : 1;
}

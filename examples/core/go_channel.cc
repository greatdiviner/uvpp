// Go-style Channel cookbook: buffered channel, producer/consumer, close/EOF.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;
using uvpp::Channel;
using uvpp::LoopThread;
using uvpp::Task;

namespace {

Task<void> Producer(Channel<int>* jobs) {
  for (int i = 1; i <= 5; ++i) {
    co_await jobs->Send(i);
  }
  jobs->Close();
}

Task<void> Consumer(Channel<int>* jobs, std::atomic<int>* sum, std::atomic<int>* done) {
  for (;;) {
    auto value = co_await jobs->Recv();
    if (!value) {
      std::printf("consumer saw close: %d\n", value.error());
      break;
    }
    sum->fetch_add(*value);
  }
  done->store(1);
}

}  // namespace

int main() {
  LoopThread thread("uvpp.example.channel");
  if (thread.Start() != 0) {
    return 1;
  }
  Channel<int> jobs(4);
  std::atomic<int> sum{0};
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(), Producer(&jobs));
  UVPP_GO(thread.loop(), Consumer(&jobs, &sum, &done));
  while (done.load() == 0) {
    std::this_thread::sleep_for(1ms);
  }
  std::printf("channel sum=%d\n", sum.load());
  thread.Stop();
  thread.Join();
  return sum.load() == 15 ? 0 : 1;
}

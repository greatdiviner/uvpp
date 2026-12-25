// Go-style Select cookbook: race a channel receive against a timeout.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;
using uvpp::Channel;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Select;
using uvpp::SelectRecv;
using uvpp::SelectSleep;
using uvpp::Task;

namespace {

Task<void> Producer(Channel<std::string>* events) {
  co_await uvpp::SleepFor(15ms);
  co_await events->Send("ready");
}

Task<void> Waiter(Channel<std::string>* events, std::atomic<int>* chosen, std::atomic<int>* done) {
  auto index = co_await Select(
      SelectRecv<std::string>(*events, [](Result<std::string> value) {
        if (value) std::printf("select received: %s\n", value->c_str());
      }),
      SelectSleep(500ms, []() { std::printf("select timeout branch\n"); }));
  chosen->store(index ? static_cast<int>(*index) : index.error());
  done->store(1);
}

}  // namespace

int main() {
  LoopThread thread("uvpp.example.select");
  if (thread.Start() != 0) {
    return 1;
  }
  Channel<std::string> events(1);
  std::atomic<int> chosen{-1};
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(), Producer(&events));
  UVPP_GO(thread.loop(), Waiter(&events, &chosen, &done));
  while (done.load() == 0) {
    std::this_thread::sleep_for(1ms);
  }
  std::printf("chosen case=%d (0=recv, 1=sleep)\n", chosen.load());
  thread.Stop();
  thread.Join();
  return chosen.load() == 0 ? 0 : 1;
}

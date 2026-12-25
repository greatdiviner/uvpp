// Go-style Context cookbook: WithValue + WithTimeout + cancellation reason.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;
using uvpp::Context;
using uvpp::LoopThread;
using uvpp::Task;

namespace {

Task<void> Request(Context ctx, std::atomic<int>* state) {
  auto waited = co_await uvpp::SleepFor(100ms, ctx.Done());
  if (waited) {
    state->store(1);
  } else if (ctx.IsTimeout()) {
    state->store(2);
  } else {
    state->store(3);
  }
}

}  // namespace

int main() {
  LoopThread thread("uvpp.example.context");
  if (thread.Start() != 0) {
    return 1;
  }
  std::atomic<int> state{0};
  thread.RunInLoopSync([&]() {
    Context root = Context::Background().WithValue("tenant", std::string("pcdn"));
    Context request = root.WithTimeout(thread.loop(), 20ms);
    const std::string* tenant = request.Value<std::string>("tenant");
    std::printf("tenant=%s timeout_ms=20\n", tenant != nullptr ? tenant->c_str() : "(none)");
    UVPP_GO(thread.loop(), Request(request, &state));
  });
  while (state.load() == 0) {
    std::this_thread::sleep_for(1ms);
  }
  std::printf("request finished: %s\n",
              state.load() == 2 ? "deadline exceeded (UV_ETIMEDOUT)" : "unexpected");
  thread.Stop();
  thread.Join();
  return state.load() == 2 ? 0 : 1;
}

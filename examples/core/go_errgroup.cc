// Go-style ErrGroup cookbook: concurrency limit + first failure cancels siblings.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;
using uvpp::CancelToken;
using uvpp::ErrGroup;
using uvpp::ErrGroupOptions;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;

namespace {

Task<Result<void>> Work(int id, std::atomic<int>* finished) {
  co_await uvpp::SleepFor(10ms);
  finished->fetch_add(1);
  std::printf("member %d finished\n", id);
  co_return Result<void>{};
}

Task<Result<void>> Fail(int id, CancelToken token) {
  auto slept = co_await uvpp::SleepFor(5ms, token);
  if (!slept) {
    co_return slept;
  }
  std::printf("member %d failed\n", id);
  co_return uvpp::Error(UV_EINVAL);
}

Task<Result<void>> SiblingWait(CancelToken token) {
  auto r = co_await uvpp::SleepFor(200ms, token);
  std::printf("sibling stopped: %s\n", r ? "ok" : uvpp::ErrorName(r.error()));
  co_return r;
}

Task<void> RunGroup(LoopThread* thread, std::atomic<int>* finished, std::atomic<int>* done) {
  ErrGroup group(thread->loop(), ErrGroupOptions{.limit = 2, .aggregate_errors = true});
  for (int i = 0; i < 4; ++i) {
    group.Go([&, i]() { return Work(i, finished); });
  }
  auto result = co_await group;
  std::printf("batch result=%d\n", result ? 0 : result.error());

  ErrGroup failing(thread->loop(), ErrGroupOptions{.limit = 2, .aggregate_errors = true});
  failing.Go([&](CancelToken token) { return Fail(1, token); });
  failing.Go([](CancelToken token) { return SiblingWait(token); });
  auto fail_result = co_await failing;
  std::printf("failing group result=%d\n", fail_result ? 0 : fail_result.error());
  done->store(1);
}

}  // namespace

int main() {
  LoopThread thread("uvpp.example.errgroup");
  if (thread.Start() != 0) {
    return 1;
  }
  std::atomic<int> finished{0};
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(), RunGroup(&thread, &finished, &done));
  while (done.load() == 0) {
    std::this_thread::sleep_for(1ms);
  }
  thread.Stop();
  thread.Join();
  return finished.load() == 4 ? 0 : 1;
}

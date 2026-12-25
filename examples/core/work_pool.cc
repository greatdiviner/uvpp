// Thread pool work: fan out N blocking jobs, collect the results on the loop.
//
// The shape worth copying: submit from the loop thread, do the blocking part on
// a pool thread, and treat the completion callback as "we are on the loop thread
// again". The last completion owns the shutdown, so Join() is the only thing
// main() has to wait for.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

namespace {

constexpr int kJobs = 8;  // file scope: the callbacks compare against it

}  // namespace

int main() {
  using namespace std::chrono_literals;

  uvpp::LoopThread loop_thread("uvpp.example.work");
  if (loop_thread.Start() < 0) {
    std::fprintf(stderr, "could not start the loop thread\n");
    return 1;
  }

  std::atomic<int> done{0};
  std::vector<std::shared_ptr<uvpp::Work>> jobs;
  jobs.reserve(kJobs);

  loop_thread.RunInLoopSync([&]() {
    for (int i = 0; i < kJobs; ++i) {
      jobs.push_back(uvpp::Work::Submit(
          uvpp::Loop::Current(),
          [i]() {
            // Pool thread: blocking is fine here, touching the loop is not.
            std::this_thread::sleep_for(std::chrono::milliseconds(100 + 20 * i));
          },
          [&done, i](int status) {
            // Loop thread again, so Loop::Current() is the right way to reach
            // it. Do not call LoopThread::loop() here: it is null once the
            // thread has joined, and callbacks can still be drained afterwards.
            uvpp::Loop* loop = uvpp::Loop::Current();
            std::printf("job %d finished with status %d (on loop thread: %d)\n", i, status,
                        loop != nullptr && loop->IsLoopThread() ? 1 : 0);
            if (done.fetch_add(1) + 1 == kJobs) {
              loop->Stop();
            }
          }));
    }
  });

  loop_thread.Join();  // returns once the last completion stopped the loop
  std::printf("%d jobs completed\n", done.load());
  return done.load() == kJobs ? 0 : 1;
}

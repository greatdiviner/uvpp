// Thread pool work: fan out N blocking jobs, collect the results on the loop.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

int main() {
  using namespace std::chrono_literals;

  constexpr int kJobs = 8;

  uvpp::LoopThread loop_thread("uvpp.example.work");
  loop_thread.Start();

  std::atomic<int> done{0};
  std::vector<std::shared_ptr<uvpp::Work>> jobs;
  jobs.reserve(kJobs);

  loop_thread.RunInLoopSync([&]() {
    for (int i = 0; i < kJobs; ++i) {
      jobs.push_back(uvpp::Work::Submit(
          loop_thread.loop(),
          [i]() {
            // Runs on a pool thread: blocking is fine here, touching the loop
            // is not.
            std::this_thread::sleep_for(std::chrono::milliseconds(100 + 20 * i));
          },
          [&, i](int status) {
            std::printf("job %d finished with status %d (on loop thread: %d)\n", i, status,
                        loop_thread.loop()->IsLoopThread() ? 1 : 0);
            if (done.fetch_add(1) + 1 == kJobs) {
              loop_thread.loop()->Stop();
            }
          }));
    }
  });

  loop_thread.Stop();
  loop_thread.Join();
  std::printf("%d jobs completed\n", done.load());
  return 0;
}

// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace uvpp;
using namespace std::chrono_literals;
using uvpp_test::WaitFor;

UVPP_TEST(poll, reports_readable_socket) {
  uvpp_test::SocketPair pair;
  CHECK_TRUE(pair.valid());

  LoopThread thread("uvpp.poll.readable");
  thread.Start();

  std::atomic<int> hits{0};
  std::atomic<int> last_status{-1};
  std::atomic<unsigned> last_events{0};

  std::shared_ptr<Poll> poll;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    poll = Poll::FromSocket(thread.loop(), pair.read_end());
    poll->Start(Poll::kReadable, [&](int status, unsigned events) {
      last_status.store(status);
      last_events.store(events);
      hits.fetch_add(1, std::memory_order_relaxed);
    });
  }));
  CHECK_TRUE(poll != nullptr);

  CHECK_TRUE(pair.WriteOneByte());
  CHECK_TRUE(WaitFor([&]() { return hits.load() > 0; }, 3s));
  CHECK_EQ(last_status.load(), 0);
  CHECK_TRUE((last_events.load() & Poll::kReadable) != 0);

  thread.RunInLoopSync([&]() { poll->Stop(); });
  const int snapshot = hits.load();
  CHECK_TRUE(pair.WriteOneByte());
  std::this_thread::sleep_for(50ms);
  CHECK_EQ(hits.load(), snapshot);

  CHECK_TRUE(poll->CloseAndWait());
  thread.Stop();
  thread.Join();
}

UVPP_TEST(poll, event_mask_can_change) {
  uvpp_test::SocketPair pair;
  CHECK_TRUE(pair.valid());

  LoopThread thread("uvpp.poll.mask");
  thread.Start();

  std::atomic<int> readable{0};
  std::shared_ptr<Poll> poll;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    poll = Poll::FromSocket(thread.loop(), pair.read_end());
    poll->Start(Poll::kReadable, [&](int, unsigned events) {
      if ((events & Poll::kReadable) != 0) {
        readable.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }));

  CHECK_TRUE(pair.WriteOneByte());
  CHECK_TRUE(WaitFor([&]() { return readable.load() > 0; }, 3s));

  // Watch writability only: the socket stays writable, so callbacks keep coming.
  std::atomic<int> writable{0};
  thread.RunInLoopSync([&]() {
    poll->SetEvents(Poll::kWritable);
    // Replace the callback as well - Start() does both.
    poll->Start(Poll::kWritable, [&](int, unsigned events) {
      if ((events & Poll::kWritable) != 0) {
        writable.fetch_add(1, std::memory_order_relaxed);
      }
    });
  });

  CHECK_TRUE(WaitFor([&]() { return writable.load() > 0; }, 3s));

  CHECK_TRUE(poll->CloseAndWait());
  thread.Stop();
  thread.Join();
}

#if defined(_WIN32)
UVPP_TEST(poll, from_fd_is_rejected_on_windows) {
  LoopThread thread("uvpp.poll.fd");
  thread.Start();

  int status = 0;
  std::shared_ptr<Poll> poll;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    poll = Poll::FromFd(thread.loop(), 0, &status);
  }));
  // libuv on Windows can only poll sockets: report it, do not pretend.
  CHECK_TRUE(poll == nullptr);
  CHECK_EQ(status, UV_ENOSYS);

  thread.Stop();
  thread.Join();
}
#endif

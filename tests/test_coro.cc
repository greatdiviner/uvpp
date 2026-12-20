// Coroutine layer tests: Task, UVPP_GO, UVPP_DEFER, Sleep/SchedYield and the
// co_await I/O awaiters.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Pipe;
using uvpp::Task;
using uvpp::Tcp;

constexpr int kBacklog = 64;

std::string UniquePipeName(const char* tag) {
  static std::atomic<int> counter{0};
  const int seq = counter.fetch_add(1);
#if defined(_WIN32)
  const std::string base =
      std::string("uvpp-coro-") + tag + "-" + std::to_string(::_getpid()) + "-" + std::to_string(seq);
#else
  const std::string base = std::string("/tmp/uvpp-coro-") + tag + "-" +
                           std::to_string(::getpid()) + "-" + std::to_string(seq) + ".sock";
#endif
  return Pipe::Name(base);
}

void RemovePipeName(const std::string& name) {
#if !defined(_WIN32)
  std::remove(name.c_str());
#else
  (void)name;
#endif
}

// --- coroutine bodies used by the tests -------------------------------------

Task<int> Answer(int value) { co_return value * 2; }

Task<void> CountOnce(std::atomic<int>* counter) {
  counter->fetch_add(1, std::memory_order_relaxed);
  co_return;
}

/// Awaits a value producing task and a void task in sequence.
Task<void> Parent(std::atomic<int>* out) {
  const int doubled = co_await Answer(21);
  std::atomic<int> child{0};
  co_await CountOnce(&child);
  out->store(doubled + child.load(), std::memory_order_relaxed);
}

/// defer inside a coroutine: runs when the body leaves, not when it starts.
Task<void> DeferInsideCoroutine(std::atomic<int>* deferred) {
  UVPP_DEFER(deferred->fetch_add(1, std::memory_order_relaxed));
  co_await Answer(1);  // any suspension point works
  co_return;
}

/// Never finishes on its own within a test; used to prove that destroying a
/// parked frame still runs its defer blocks.
Task<void> ParkWithDefer(Loop* loop, std::atomic<int>* deferred) {
  UVPP_DEFER(deferred->fetch_add(1, std::memory_order_relaxed));
  co_await uvpp::Sleep(loop, std::chrono::seconds(30));
}

/// Awaits DeferInsideCoroutine() and only then signals completion, so the test
/// can tell "body finished" apart from "body started".
Task<void> DeferInsideCoroutineAwait(std::atomic<int>* deferred, std::atomic<int>* done) {
  co_await DeferInsideCoroutine(deferred);
  done->fetch_add(1, std::memory_order_relaxed);
}

Task<void> SleepAndReport(Loop* loop, std::atomic<int>* done, std::chrono::milliseconds* elapsed) {
  const auto start = std::chrono::steady_clock::now();
  co_await uvpp::Sleep(loop, 50ms);
  *elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start);
  done->fetch_add(1, std::memory_order_relaxed);
}

Task<void> YieldThreeTimes(Loop* loop, std::atomic<int>* steps) {
  for (int i = 0; i < 3; ++i) {
    steps->fetch_add(1, std::memory_order_relaxed);
    co_await uvpp::SchedYield(loop);
  }
}

Task<void> ReportThread(Loop* loop, std::atomic<bool>* on_loop_thread) {
  on_loop_thread->store(loop->IsLoopThread(), std::memory_order_relaxed);
  co_return;
}

/// Server side: echo everything until the peer goes away.
Task<void> EchoSession(std::shared_ptr<Tcp> connection, std::atomic<int>* sessions,
                       std::atomic<int>* finished) {
  UVPP_DEFER(finished->fetch_add(1, std::memory_order_relaxed));
  UVPP_DEFER(connection->Close());
  sessions->fetch_add(1, std::memory_order_relaxed);
  for (;;) {
    uvpp::ReadResult result = co_await uvpp::ReadFrom(connection.get());
    if (result.status != 0) {
      co_return;
    }
    const int rc = co_await uvpp::WriteTo(connection.get(), result.data);
    if (rc != 0) {
      co_return;
    }
  }
}

Task<void> PipeEchoSession(std::shared_ptr<Pipe> connection, std::atomic<int>* sessions,
                           std::atomic<int>* finished) {
  UVPP_DEFER(finished->fetch_add(1, std::memory_order_relaxed));
  UVPP_DEFER(connection->Close());
  sessions->fetch_add(1, std::memory_order_relaxed);
  for (;;) {
    uvpp::ReadResult result = co_await uvpp::ReadFrom(connection.get());
    if (result.status != 0) {
      co_return;
    }
    const int rc = co_await uvpp::WriteTo(connection.get(), result.data);
    if (rc != 0) {
      co_return;
    }
  }
}

/// Client side: connect, send, read one chunk, report. Sequential code, no
/// callbacks - which is the whole point of the coroutine layer.
Task<void> PingTcp(Loop* loop, Endpoint server, std::string* received, std::atomic<int>* status_out) {
  int create_error = 0;
  auto client = Tcp::Create(loop, &create_error);
  if (!client) {
    status_out->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  UVPP_DEFER(client->Close());

  int rc = co_await uvpp::ConnectTo(client.get(), server);
  if (rc != 0) {
    status_out->store(rc);
    co_return;
  }
  rc = co_await uvpp::WriteTo(client.get(), std::string_view("ping-coro"));
  if (rc != 0) {
    status_out->store(rc);
    co_return;
  }
  uvpp::ReadResult result = co_await uvpp::ReadFrom(client.get());
  if (result.status == 0) {
    received->append(result.data);
  }
  status_out->store(result.status);
}

Task<void> PingPipe(Loop* loop, std::string name, std::string* received,
                    std::atomic<int>* status_out) {
  int create_error = 0;
  auto client = Pipe::Create(loop, &create_error);
  if (!client) {
    status_out->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  UVPP_DEFER(client->Close());

  int rc = co_await uvpp::ConnectPipe(client.get(), name);
  if (rc != 0) {
    status_out->store(rc);
    co_return;
  }
  rc = co_await uvpp::WriteTo(client.get(), std::string_view("ping-pipe"));
  if (rc != 0) {
    status_out->store(rc);
    co_return;
  }
  uvpp::ReadResult result = co_await uvpp::ReadFrom(client.get());
  if (result.status == 0) {
    received->append(result.data);
  }
  status_out->store(result.status);
}

#if defined(UVPP_HAS_DNS)
Task<void> ResolveLocalhost(Loop* loop, std::atomic<int>* status_out, std::atomic<int>* count_out) {
  int error = 0;
  auto resolver = loop->MakeResolver(&error);
  if (!resolver) {
    status_out->store(error != 0 ? error : UV_EINVAL);
    co_return;
  }
  uvpp::ResolveResult result = co_await uvpp::Lookup(resolver.get(), "localhost", "80");
  status_out->store(result.status);
  count_out->store(static_cast<int>(result.addresses.size()));
}
#endif

}  // namespace

// --- Task semantics ---------------------------------------------------------

UVPP_TEST(coro, task_body_does_not_run_until_spawned) {
  LoopThread thread("uvpp.coro.lazy");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> ran{0};
  bool lazy = false;
  bool dropped = false;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    {
      Task<void> task = CountOnce(&ran);
      lazy = ran.load(std::memory_order_relaxed) == 0;
    }
    // Destroying an never-started task must not run it either.
    dropped = ran.load(std::memory_order_relaxed) == 0;
  }));

  CHECK_TRUE(lazy);
  CHECK_TRUE(dropped);
  CHECK_EQ(ran.load(), 0);

  UVPP_GO(thread.loop(), CountOnce(&ran));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ran.load() == 1; }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, awaited_tasks_return_values) {
  LoopThread thread("uvpp.coro.values");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> value{0};
  UVPP_GO(thread.loop(), Parent(&value));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return value.load() == 43; }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, spawn_from_another_thread_runs_on_the_loop_thread) {
  LoopThread thread("uvpp.coro.thread");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<bool> on_loop{false};
  // Posted from the test thread: must be marshalled onto the loop thread
  // before the body runs.
  UVPP_GO(thread.loop(), ReportThread(thread.loop(), &on_loop));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return on_loop.load(); }));

  thread.Stop();
  thread.Join();
}

// --- defer ------------------------------------------------------------------

UVPP_TEST(coro, defer_runs_at_scope_exit_in_reverse_order) {
  std::vector<int> order;
  {
    UVPP_DEFER(order.push_back(1));
    UVPP_DEFER(order.push_back(2));
    CHECK_EQ(order.size(), 0u);
  }
  CHECK_EQ(order.size(), 2u);
  CHECK_EQ(order[0], 2);
  CHECK_EQ(order[1], 1);
}

UVPP_TEST(coro, defer_can_be_dismissed) {
  std::vector<int> order;
  {
    auto scope = uvpp::MakeDefer([&order]() { order.push_back(7); });
    scope.Dismiss();
  }
  CHECK_EQ(order.size(), 0u);
}

UVPP_TEST(coro, defer_inside_coroutine_runs_at_completion) {
  LoopThread thread("uvpp.coro.defer");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> deferred{0};
  std::atomic<int> done{0};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    // Await the task so we know exactly when its body finished.
    UVPP_GO(thread.loop(), DeferInsideCoroutineAwait(&deferred, &done));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }));
  CHECK_EQ(deferred.load(), 1);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, destroying_a_parked_frame_runs_its_defer) {
  LoopThread thread("uvpp.coro.destroy");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> deferred{0};
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    Task<void> task = ParkWithDefer(thread.loop(), &deferred);
    Task<void>::Handle handle = task.release();
    handle.resume();  // parks in Sleep(30s)
    CHECK_EQ(deferred.load(), 0);
    handle.destroy();  // frame goes away -> defer fires, the timer is released
  }));
  CHECK_EQ(deferred.load(), 1);

  thread.Stop();
  thread.Join();
}

// --- Sleep / SchedYield -----------------------------------------------------

UVPP_TEST(coro, sleep_suspends_for_at_least_the_delay) {
  LoopThread thread("uvpp.coro.sleep");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> done{0};
  std::chrono::milliseconds elapsed{0};
  UVPP_GO(thread.loop(), SleepAndReport(thread.loop(), &done, &elapsed));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }));
  CHECK_GE(elapsed.count(), 40);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, sleep_without_a_loop_returns_immediately) {
  std::atomic<int> done{0};
  std::chrono::milliseconds elapsed{0};
  LoopThread thread("uvpp.coro.sleep.null");
  CHECK_EQ(thread.Start(), 0);
  UVPP_GO(thread.loop(), SleepAndReport(nullptr, &done, &elapsed));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }));
  CHECK(elapsed.count() < 40);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, sched_yield_gives_the_loop_a_turn) {
  LoopThread thread("uvpp.coro.yield");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> steps{0};
  int after_start = -1;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), YieldThreeTimes(thread.loop(), &steps));
    // First iteration ran inline, then the coroutine parked on SchedYield().
    after_start = steps.load();
  }));
  CHECK_EQ(after_start, 1);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return steps.load() == 3; }));

  thread.Stop();
  thread.Join();
}

// --- co_await I/O -----------------------------------------------------------

UVPP_TEST(coro, tcp_echo_over_co_await) {
  LoopThread thread("uvpp.coro.tcp");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Tcp> server;
  std::atomic<int> accepted{0};
  std::atomic<int> finished{0};
  std::atomic<int> client_status{1};
  std::string received;
  Endpoint bound;
  int create_status = 0;
  int bind_status = 1;
  int listen_status = 1;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Tcp::Create(thread.loop(), &create_status);
    CHECK_TRUE(server != nullptr);
    bind_status = server->Bind(Endpoint::LoopbackIpv4(0));
    bound = server->Local();
    listen_status = server->Listen(kBacklog, [&](int status, std::shared_ptr<Tcp> connection) {
      if (status != 0 || !connection) {
        return;
      }
      // The accepted handle is owned by the session coroutine's frame, which
      // keeps it alive for as long as the coroutine is suspended.
      UVPP_GO(thread.loop(), EchoSession(connection, &accepted, &finished));
    });
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(bind_status, 0);
  CHECK_EQ(listen_status, 0);
  CHECK(bound.port() != 0);

  UVPP_GO(thread.loop(), PingTcp(thread.loop(), bound, &received, &client_status));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return !received.empty(); }));
  CHECK_EQ(received, std::string("ping-coro"));
  CHECK_EQ(client_status.load(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return accepted.load() == 1; }));
  // The client coroutine closed its socket on exit, so the session coroutine has
  // seen UV_EOF and destroyed its frame by now - nothing is left suspended when
  // the loop goes away.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return finished.load() == 1; }));

  CHECK_TRUE(thread.RunInLoopSync([&]() { server->Close(); }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, pipe_echo_over_co_await) {
  LoopThread thread("uvpp.coro.pipe");
  CHECK_EQ(thread.Start(), 0);

  const std::string name = UniquePipeName("echo");
  std::shared_ptr<Pipe> server;
  std::atomic<int> accepted{0};
  std::atomic<int> finished{0};
  std::atomic<int> client_status{1};
  std::string received;
  int create_status = 0;
  int bind_status = 1;
  int listen_status = 1;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    server = Pipe::Create(thread.loop(), &create_status);
    CHECK_TRUE(server != nullptr);
    bind_status = server->Bind(name);
    listen_status = server->Listen(kBacklog, [&](int status, std::shared_ptr<Pipe> connection) {
      if (status != 0 || !connection) {
        return;
      }
      UVPP_GO(thread.loop(), PipeEchoSession(connection, &accepted, &finished));
    });
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(bind_status, 0);
  CHECK_EQ(listen_status, 0);

  UVPP_GO(thread.loop(), PingPipe(thread.loop(), name, &received, &client_status));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return !received.empty(); }));
  CHECK_EQ(received, std::string("ping-pipe"));
  CHECK_EQ(client_status.load(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return finished.load() == 1; }));

  CHECK_TRUE(thread.RunInLoopSync([&]() { server->Close(); }));
  RemovePipeName(name);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, connect_reports_failure_as_a_value) {
  LoopThread thread("uvpp.coro.connect.fail");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> status{1};
  std::string received;
  // Port 1 on loopback: nothing listens there, so connect fails - and the
  // coroutine keeps running with the error instead of unwinding.
  UVPP_GO(thread.loop(), PingTcp(thread.loop(), Endpoint::FromString("127.0.0.1:1"), &received, &status));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != 1; }));
  CHECK(status.load() < 0);

  thread.Stop();
  thread.Join();
}

#if defined(UVPP_HAS_DNS)
UVPP_TEST(coro, lookup_resolves_localhost) {
  LoopThread thread("uvpp.coro.dns");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> status{1};
  std::atomic<int> count{0};
  UVPP_GO(thread.loop(), ResolveLocalhost(thread.loop(), &status, &count));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != 1; }));
  CHECK_EQ(status.load(), 0);
  CHECK_GE(count.load(), 1);

  thread.Stop();
  thread.Join();
}
#endif

// Coroutine layer tests: Task, JoinHandle, TaskGroup, WhenAll/WhenAny, cancel and
// Deadline, the Go-style primitives (Channel, WaitGroup, Event, Mutex), the
// co_await I/O awaiters and the coroutine file helpers.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

#if defined(_WIN32)
#include <process.h>
#else
#include <csignal>
#include <unistd.h>
#endif

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Accept;
using uvpp::Channel;
using uvpp::Deadline;
using uvpp::Endpoint;
using uvpp::Event;
using uvpp::JoinHandle;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Mutex;
using uvpp::NextSignal;
using uvpp::Pipe;
using uvpp::Result;
using uvpp::Signal;
using uvpp::Spawn;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::WaitGroup;

/// Counters shared by the signal tests: every field stays at its initial value
/// until the coroutine reaches that step.
struct SignalReport {
  std::atomic<int> first{-1};
  std::atomic<int> second{-1};
  std::atomic<int> cancelled{0};
  std::atomic<int> closed{0};
  std::atomic<int> done{0};
};

constexpr int kBacklog = 64;

int CurrentPid() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return ::getpid();
#endif
}

std::string UniquePipeName(const char* tag) {
  static std::atomic<int> counter{0};
  const int seq = counter.fetch_add(1);
#if defined(_WIN32)
  const std::string base =
      std::string("uvpp-coro-") + tag + "-" + std::to_string(CurrentPid()) + "-" + std::to_string(seq);
#else
  const std::string base = std::string("/tmp/uvpp-coro-") + tag + "-" + std::to_string(CurrentPid()) +
                           "-" + std::to_string(seq) + ".sock";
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

/// A file name in the current directory: portable, and ListDir(".") can see it.
std::string UniqueTempFileName(const char* tag) {
  static std::atomic<int> counter{0};
  const int seq = counter.fetch_add(1);
  return std::string("uvpp-coro-") + tag + "-" + std::to_string(CurrentPid()) + "-" +
         std::to_string(seq) + ".tmp";
}

// --- plain task bodies -------------------------------------------------------

Task<int> Answer(int value) { co_return value * 2; }

Task<void> CountOnce(std::atomic<int>* counter) {
  counter->fetch_add(1, std::memory_order_relaxed);
  co_return;
}

Task<void> Parent(std::atomic<int>* out) {
  const int doubled = co_await Answer(21);
  std::atomic<int> child{0};
  co_await CountOnce(&child);
  out->store(doubled + child.load(), std::memory_order_relaxed);
}

Task<void> DeferInsideCoroutine(std::atomic<int>* deferred) {
  UVPP_DEFER(deferred->fetch_add(1, std::memory_order_relaxed));
  co_await Answer(1);
  co_return;
}

Task<void> DeferInsideCoroutineAwait(std::atomic<int>* deferred, std::atomic<int>* done) {
  co_await DeferInsideCoroutine(deferred);
  done->fetch_add(1, std::memory_order_relaxed);
}

Task<void> SleepAndReport(std::atomic<int>* done, std::chrono::milliseconds* elapsed) {
  const auto start = std::chrono::steady_clock::now();
  co_await uvpp::SleepFor(50ms);
  *elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
  done->fetch_add(1, std::memory_order_relaxed);
}

Task<void> YieldThreeTimes(std::atomic<int>* steps) {
  for (int i = 0; i < 3; ++i) {
    steps->fetch_add(1, std::memory_order_relaxed);
    co_await uvpp::SchedYield();
  }
}

Task<void> ReportThread(std::atomic<bool>* on_loop_thread) {
  Loop* loop = Loop::Current();
  on_loop_thread->store(loop != nullptr && loop->IsLoopThread(), std::memory_order_relaxed);
  co_return;
}

Task<void> Delay(std::chrono::milliseconds delay) {
  co_await uvpp::SleepFor(delay);
  co_return;
}

/// Sleeps for 30s: only cancellation or loop teardown ends it.
Task<void> ParkWithDefer(std::atomic<int>* deferred) {
  UVPP_DEFER(deferred->fetch_add(1, std::memory_order_relaxed));
  co_await uvpp::SleepFor(std::chrono::seconds(30));
}

Task<void> ShortWork(std::atomic<int>* finished) {
  UVPP_DEFER(finished->fetch_add(1, std::memory_order_relaxed));
  co_await uvpp::SleepFor(10ms);
}

// --- join / cancel -----------------------------------------------------------

Task<Result<void>> JoinWorker(std::atomic<int>* joined_out) {
  JoinHandle worker = Spawn(Loop::Current(), Delay(20ms));
  UVPP_TRY_VOID(co_await worker);  // waits for it
  joined_out->fetch_add(1, std::memory_order_relaxed);
  co_return Result<void>{};
}

Task<void> CancelWorker(std::atomic<int>* cancel_code, std::atomic<int>* deferred) {
  JoinHandle worker = Spawn(Loop::Current(), ParkWithDefer(deferred));
  co_await uvpp::SleepFor(20ms);
  worker.Cancel();
  auto joined = co_await worker;
  cancel_code->store(joined ? 0 : joined.error());
}

Task<void> SpawnSleepForever(std::atomic<int>* deferred, std::atomic<int>* spawned) {
  // Deliberately detached and still parked when the loop stops: the loop has to
  // destroy the frame, which is what runs its defer.
  UVPP_GO(Loop::Current(), ParkWithDefer(deferred));
  spawned->store(1, std::memory_order_relaxed);
  co_await uvpp::SleepFor(5ms);
}

// --- group / all / any -------------------------------------------------------

Task<void> GroupRun(std::atomic<int>* finished, std::atomic<int>* size_out, std::atomic<int>* ok_out) {
  uvpp::TaskGroup group(Loop::Current());
  for (int i = 0; i < 3; ++i) {
    group.Spawn(ShortWork(finished));
  }
  size_out->store(static_cast<int>(group.size()));
  auto result = co_await group;
  ok_out->store(result ? 1 : 0);
}

Task<void> AllOfThree(std::atomic<int>* ok_out) {
  std::vector<JoinHandle> handles;
  for (int i = 0; i < 3; ++i) {
    handles.push_back(Spawn(Loop::Current(), Delay(10ms)));
  }
  auto result = co_await uvpp::WhenAll(std::move(handles));
  ok_out->store(result ? 1 : 0);
}

Task<void> FirstOfTwo(std::atomic<int>* index_out) {
  std::vector<JoinHandle> handles;
  handles.push_back(Spawn(Loop::Current(), Delay(80ms)));
  handles.push_back(Spawn(Loop::Current(), Delay(10ms)));
  auto result = co_await uvpp::WhenAny(std::move(handles));
  index_out->store(result ? static_cast<int>(*result) : -1);
}

// --- deadline ----------------------------------------------------------------

Task<void> DeadlineTimesOut(std::atomic<int>* code_out) {
  Deadline deadline(Loop::Current(), 30ms);
  auto slept = co_await uvpp::SleepFor(std::chrono::seconds(5), deadline.Token());
  code_out->store(slept ? 0 : slept.error());
}

// --- channels ----------------------------------------------------------------

Task<Result<void>> Produce(Channel<int>* channel, int count) {
  for (int i = 0; i < count; ++i) {
    UVPP_TRY_VOID(co_await channel->Send(i));
  }
  channel->Close();
  co_return Result<void>{};
}

Task<void> Consume(Channel<int>* channel, std::vector<int>* values, std::atomic<int>* done,
                   std::atomic<int>* error_out) {
  for (;;) {
    auto value = co_await channel->Recv();
    if (uvpp::IsError(value, UV_EOF)) {
      break;  // closed and drained
    }
    if (!value) {
      error_out->store(value.error());
      break;
    }
    values->push_back(*value);
  }
  // Release: the counter publishes everything this coroutine wrote to |values|.
  done->fetch_add(1, std::memory_order_release);
}

Task<Result<void>> ProduceThenClose(Channel<int>* channel, std::atomic<int>* send_error) {
  // Unbuffered: every Send completes only once a receiver took the value.
  for (int i = 0; i < 4; ++i) {
    auto sent = co_await channel->Send(100 + i);
    if (!sent) {
      send_error->store(sent.error());
      co_return Result<void>{};
    }
  }
  channel->Close();
  co_return Result<void>{};
}

Task<void> SendOnClosed(Channel<int>* channel, std::atomic<int>* code_out) {
  auto sent = co_await channel->Send(1);
  code_out->store(sent ? 0 : sent.error());
}

// --- waitgroup / event / mutex -----------------------------------------------

Task<void> WaitGroupWorker(WaitGroup* group, std::atomic<int>* ticks) {
  UVPP_DEFER(group->Done());
  co_await uvpp::SleepFor(10ms);
  ticks->fetch_add(1, std::memory_order_relaxed);
}

Task<void> WaitGroupMain(std::atomic<int>* ticks, std::atomic<int>* reported) {
  WaitGroup group;
  std::vector<JoinHandle> workers;
  for (int i = 0; i < 3; ++i) {
    group.Add(1);
    workers.push_back(Spawn(Loop::Current(), WaitGroupWorker(&group, ticks)));
  }
  auto waited = co_await group;
  if (!waited) {
    reported->store(-1);
    co_return;
  }
  // Joining the handles keeps their frames alive until this frame is done.
  auto all = co_await uvpp::WhenAll(std::move(workers));
  reported->store(all ? static_cast<int>(ticks->load()) : -1);
}

Task<void> EventWaiter(Event* event, std::atomic<int>* woken) {
  auto waited = co_await *event;
  if (waited) {
    woken->fetch_add(1, std::memory_order_relaxed);
  }
}

Task<void> EventMain(std::atomic<int>* done) {
  Event event;
  std::atomic<int> woken{0};
  uvpp::TaskGroup waiters(Loop::Current());
  for (int i = 0; i < 3; ++i) {
    waiters.Spawn(EventWaiter(&event, &woken));
  }
  co_await uvpp::SleepFor(5ms);  // let them park
  event.Set();
  event.Set();  // idempotent: it must not wake anybody twice
  while (woken.load(std::memory_order_relaxed) < 3) {
    co_await uvpp::SchedYield();
  }
  auto joined = co_await waiters;
  done->store(joined ? woken.load(std::memory_order_relaxed) : -1);
}

Task<Result<void>> MutexWorker(Mutex* mutex, std::atomic<int>* holders, std::atomic<int>* max_holders,
                               std::atomic<int>* completed) {
  UVPP_TRY_VOID(co_await mutex->Lock());
  UVPP_DEFER(mutex->Unlock());

  const int now = holders->fetch_add(1, std::memory_order_relaxed) + 1;
  int seen = max_holders->load(std::memory_order_relaxed);
  while (now > seen && !max_holders->compare_exchange_weak(seen, now, std::memory_order_relaxed)) {
  }
  co_await uvpp::SleepFor(10ms);  // the mutex is held across a suspension
  holders->fetch_sub(1, std::memory_order_relaxed);
  completed->fetch_add(1, std::memory_order_relaxed);
  co_return Result<void>{};
}

Task<Result<void>> MutexMain(std::atomic<int>* max_holders, std::atomic<int>* completed) {
  Mutex mutex;
  std::atomic<int> holders{0};
  uvpp::TaskGroup group(Loop::Current());
  for (int i = 0; i < 3; ++i) {
    group.Spawn(MutexWorker(&mutex, &holders, max_holders, completed));
  }
  UVPP_TRY_VOID(co_await group);
  co_return Result<void>{};
}

// --- network -----------------------------------------------------------------

Task<Result<void>> EchoSession(std::shared_ptr<Tcp> connection, std::atomic<int>* sessions,
                               std::atomic<int>* finished) {
  UVPP_DEFER(finished->fetch_add(1, std::memory_order_relaxed));
  UVPP_DEFER(connection->Close());
  sessions->fetch_add(1, std::memory_order_relaxed);
  for (;;) {
    auto chunk = co_await uvpp::ReadFrom(connection.get());
    if (!chunk) {
      co_return Result<void>{};  // UV_EOF: the peer is gone
    }
    UVPP_TRY_VOID(co_await uvpp::WriteTo(connection.get(), *chunk));
  }
}

Task<void> AcceptLoop(std::shared_ptr<Tcp> server, std::atomic<int>* sessions,
                      std::atomic<int>* finished, std::atomic<int>* exit_code) {
  for (;;) {
    auto accepted = co_await Accept(server.get());
    if (!accepted) {
      exit_code->store(accepted.error());
      co_return;
    }
    UVPP_GO(Loop::Current(), EchoSession(std::move(*accepted), sessions, finished));
  }
}

Task<Result<void>> PingTcp(Endpoint server, std::string* received, std::atomic<int>* status_out) {
  int create_error = 0;
  auto client = Tcp::Create(Loop::Current(), &create_error);
  if (!client) {
    status_out->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return Result<void>{};
  }
  UVPP_DEFER(client->Close());

  UVPP_TRY_VOID(co_await uvpp::ConnectTo(client.get(), server));
  UVPP_TRY_VOID(co_await uvpp::WriteTo(client.get(), std::string_view("ping-coro")));

  auto chunk = co_await uvpp::ReadFrom(client.get());
  if (!chunk) {
    status_out->store(chunk.error());
    co_return Result<void>{};
  }
  received->append(*chunk);
  status_out->store(0);
  co_return Result<void>{};
}

Task<Result<void>> PipeEchoSession(std::shared_ptr<Pipe> connection, std::atomic<int>* sessions,
                                   std::atomic<int>* finished) {
  UVPP_DEFER(finished->fetch_add(1, std::memory_order_relaxed));
  UVPP_DEFER(connection->Close());
  sessions->fetch_add(1, std::memory_order_relaxed);
  for (;;) {
    auto chunk = co_await uvpp::ReadFrom(connection.get());
    if (!chunk) {
      co_return Result<void>{};
    }
    UVPP_TRY_VOID(co_await uvpp::WriteTo(connection.get(), *chunk));
  }
}

Task<Result<void>> PingPipe(std::string name, std::string* received, std::atomic<int>* status_out) {
  int create_error = 0;
  auto client = Pipe::Create(Loop::Current(), &create_error);
  if (!client) {
    status_out->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return Result<void>{};
  }
  UVPP_DEFER(client->Close());

  UVPP_TRY_VOID(co_await uvpp::ConnectPipe(client.get(), name));
  UVPP_TRY_VOID(co_await uvpp::WriteTo(client.get(), std::string_view("ping-pipe")));

  auto chunk = co_await uvpp::ReadFrom(client.get());
  if (!chunk) {
    status_out->store(chunk.error());
    co_return Result<void>{};
  }
  received->append(*chunk);
  status_out->store(0);
  co_return Result<void>{};
}

#if defined(UVPP_HAS_DNS)
Task<void> ResolveLocalhost(std::atomic<int>* status_out, std::atomic<int>* count_out) {
  int error = 0;
  auto resolver = Loop::Current()->MakeResolver(&error);
  if (!resolver) {
    status_out->store(error != 0 ? error : UV_EINVAL);
    co_return;
  }
  auto result = co_await uvpp::Lookup(resolver.get(), "localhost", "80");
  status_out->store(result ? 0 : result.error());
  count_out->store(result ? static_cast<int>(result->size()) : 0);
}
#endif

// --- blocking / fs -----------------------------------------------------------

Task<void> RunBlockingAdd(std::atomic<int>* out) {
  auto sum = co_await uvpp::RunBlocking([]() { return 21 + 21; });
  out->store(sum ? *sum : -1);
}

Task<Result<void>> FsRoundTrip(const std::string& path, std::atomic<int>* stage, std::string* read_back,
                               std::atomic<int>* size_out, std::atomic<int>* entries_out,
                               std::atomic<int>* removed_out) {
  int error = 0;
  auto fs = Loop::Current()->MakeFs(&error);
  if (!fs) {
    stage->store(error != 0 ? error : UV_EINVAL);
    co_return Result<void>{};
  }
  stage->store(1);

  UVPP_TRY_VOID(co_await uvpp::WriteFile(fs.get(), path, std::string("coroutine file io")));
  stage->store(2);

  auto content = co_await uvpp::ReadFile(fs.get(), path);
  if (!content) {
    stage->store(content.error());
    co_return Result<void>{};
  }
  *read_back = *content;
  stage->store(3);

  auto stat = co_await uvpp::StatPath(fs.get(), path);
  size_out->store(stat ? static_cast<int>(stat->size) : -1);
  stage->store(4);

  auto entries = co_await uvpp::ListDir(fs.get(), ".");
  entries_out->store(entries ? static_cast<int>(entries->size()) : -1);
  stage->store(5);

  auto removed = co_await uvpp::Unlink(fs.get(), path);
  removed_out->store(removed ? 1 : 0);
  stage->store(6);
  co_return Result<void>{};
}

}  // namespace

// --- Task semantics ---------------------------------------------------------

UVPP_TEST(coro, run_until_idle_returns_after_the_last_coroutine) {
  auto loop = Loop::Create();

  std::atomic<int> value{0};
  UVPP_GO(loop.get(), Parent(&value));

  CHECK_TRUE(loop->RunUntilIdle());
  CHECK_EQ(value.load(), 43);
  CHECK_EQ(loop->LiveCoroutines(), std::size_t{0});
}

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

UVPP_TEST(coro, defer_runs_at_scope_exit_inside_coroutine) {
  LoopThread thread("uvpp.coro.defer");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> deferred{0};
  std::atomic<int> done{0};
  UVPP_GO(thread.loop(), DeferInsideCoroutineAwait(&deferred, &done));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }));
  CHECK_EQ(deferred.load(), 1);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, sleep_uses_the_injected_loop_and_measures_time) {
  LoopThread thread("uvpp.coro.sleep");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> done{0};
  std::chrono::milliseconds elapsed{0};
  UVPP_GO(thread.loop(), SleepAndReport(&done, &elapsed));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }));
  CHECK_GE(elapsed.count(), 40);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, sched_yield_resumes_on_a_later_tick) {
  LoopThread thread("uvpp.coro.yield");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> steps{0};
  UVPP_GO(thread.loop(), YieldThreeTimes(&steps));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return steps.load() == 3; }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, body_runs_on_the_loop_thread) {
  LoopThread thread("uvpp.coro.thread");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<bool> on_loop{false};
  UVPP_GO(thread.loop(), ReportThread(&on_loop));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return on_loop.load(); }));

  thread.Stop();
  thread.Join();
}

// --- join / cancel / deadline -----------------------------------------------

UVPP_TEST(coro, join_handle_waits_for_completion) {
  LoopThread thread("uvpp.coro.join");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> joined{0};
  UVPP_GO(thread.loop(), JoinWorker(&joined));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return joined.load() == 1; }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, cancel_stops_a_parked_coroutine_and_runs_its_defer) {
  LoopThread thread("uvpp.coro.cancel");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> cancel_code{1};  // sentinel: 1 is never a uvpp status
  std::atomic<int> deferred{0};
  UVPP_GO(thread.loop(), CancelWorker(&cancel_code, &deferred));

  // Wait for the *result*, not for the defer. The defer runs while the frame is
  // being destroyed, i.e. before the join resolves, so "defer ran -> read the
  // code" is a race that loses under load.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return cancel_code.load() != 1; }));
  CHECK_EQ(cancel_code.load(), static_cast<int>(UV_ECANCELED));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return deferred.load() == 1; }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, deadline_cancels_a_long_sleep) {
  LoopThread thread("uvpp.coro.deadline");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> code{0};
  UVPP_GO(thread.loop(), DeadlineTimesOut(&code));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return code.load() != 0; }));
  CHECK_EQ(code.load(), static_cast<int>(UV_ECANCELED));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, detached_coroutines_are_destroyed_at_loop_shutdown) {
  std::atomic<int> deferred{0};
  std::atomic<int> spawned{0};
  {
    LoopThread thread("uvpp.coro.shutdown");
    CHECK_EQ(thread.Start(), 0);
    UVPP_GO(thread.loop(), SpawnSleepForever(&deferred, &spawned));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return spawned.load() == 1; }));
    CHECK_EQ(deferred.load(), 0);
    thread.Stop();
    thread.Join();
  }
  // The teardown destroyed the parked frame, so its defer ran exactly once.
  CHECK_EQ(deferred.load(), 1);
}

// --- group / all / any ------------------------------------------------------

UVPP_TEST(coro, task_group_waits_for_all) {
  LoopThread thread("uvpp.coro.group");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> finished{0};
  std::atomic<int> size{0};
  std::atomic<int> ok{0};
  UVPP_GO(thread.loop(), GroupRun(&finished, &size, &ok));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ok.load() != 0; }));
  CHECK_EQ(finished.load(), 3);
  CHECK_EQ(size.load(), 3);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, when_all_joins_every_handle) {
  LoopThread thread("uvpp.coro.all");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> ok{0};
  UVPP_GO(thread.loop(), AllOfThree(&ok));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ok.load() != 0; }));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, when_any_returns_the_first_index) {
  LoopThread thread("uvpp.coro.any");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> index{-1};
  UVPP_GO(thread.loop(), FirstOfTwo(&index));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return index.load() >= 0; }));
  CHECK_EQ(index.load(), 1);

  thread.Stop();
  thread.Join();
}

// --- Go primitives ----------------------------------------------------------

UVPP_TEST(coro, channel_buffered_transfers_in_order) {
  LoopThread thread("uvpp.coro.chan.buffered");
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(2);
  std::atomic<int> done{0};
  std::atomic<int> error{0};
  std::vector<int> values;

  UVPP_GO(thread.loop(), Produce(channel.get(), 4));
  UVPP_GO(thread.loop(), Consume(channel.get(), &values, &done, &error));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }));
  CHECK_EQ(error.load(), 0);
  CHECK_EQ(values.size(), static_cast<std::size_t>(4));
  CHECK_EQ(values[0], 0);
  CHECK_EQ(values[3], 3);

  thread.Stop();
  thread.Join();
  channel.reset();  // only now: nothing is parked on it any more
}

UVPP_TEST(coro, channel_unbuffered_hands_values_over_one_by_one) {
  LoopThread thread("uvpp.coro.chan.unbuffered");
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(0);
  std::atomic<int> done{0};
  std::atomic<int> error{0};
  std::atomic<int> send_error{0};
  std::vector<int> values;

  UVPP_GO(thread.loop(), ProduceThenClose(channel.get(), &send_error));
  UVPP_GO(thread.loop(), Consume(channel.get(), &values, &done, &error));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }));
  CHECK_EQ(send_error.load(), 0);
  CHECK_EQ(error.load(), 0);
  CHECK_EQ(values.size(), static_cast<std::size_t>(4));
  CHECK_EQ(values[0], 100);
  CHECK_EQ(values[3], 103);

  thread.Stop();
  thread.Join();
  channel.reset();
}

/// A receive that times out must not damage the channel: the parked node is
/// withdrawn, and the next receive still gets what was sent.
uvpp::Task<void> ChannelRecvTimesOut(uvpp::Channel<int>* channel, uvpp::Loop* loop,
                                    std::atomic<int>* timed_out, std::atomic<int>* after) {
  uvpp::Deadline deadline(loop, 20ms);
  const auto gave_up = co_await channel->Recv(deadline.Token());
  timed_out->store(gave_up ? 0 : gave_up.error());

  const auto value = co_await channel->Recv();  // no token: waits for the send below
  after->store(value ? *value : value.error());
  co_return;
}

UVPP_TEST(coro, channel_recv_with_a_deadline_times_out) {
  LoopThread thread("uvpp.coro.chan.deadline");
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(0);  // unbuffered: Recv must park
  std::atomic<int> timed_out{0};
  std::atomic<int> after{0};

  UVPP_GO(thread.loop(), ChannelRecvTimesOut(channel.get(), thread.loop(), &timed_out, &after));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return timed_out.load() != 0; }, 3s));
  CHECK_EQ(timed_out.load(), static_cast<int>(UV_ECANCELED));

  // The cancelled waiter withdrew its node, so the next receive parks exactly one.
  // ParkedReceivers() prunes while it counts, so it belongs to the loop thread.
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() {
        std::size_t parked = 0;
        thread.RunInLoopSync([&]() { parked = channel->ParkedReceivers(); });
        return parked == 1;
      },
      3s));
  CHECK_TRUE(channel->TrySend(11));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return after.load() != 0; }, 3s));
  CHECK_EQ(after.load(), 11);

  thread.Stop();
  thread.Join();
  channel.reset();
}

/// A send that times out must be reported as cancelled. Reporting success would
/// be the worst failure mode of all: the caller believes the value arrived.
uvpp::Task<void> ChannelSendTimesOut(uvpp::Channel<int>* channel, uvpp::Loop* loop,
                                    std::atomic<int>* code) {
  uvpp::Deadline deadline(loop, 20ms);
  const auto sent = co_await channel->Send(7, deadline.Token());
  code->store(sent ? 0 : sent.error());
  co_return;
}

UVPP_TEST(coro, channel_send_with_a_deadline_reports_cancellation) {
  LoopThread thread("uvpp.coro.chan.send.deadline");
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(0);  // nobody receives
  std::atomic<int> code{0};

  UVPP_GO(thread.loop(), ChannelSendTimesOut(channel.get(), thread.loop(), &code));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return code.load() != 0; }, 3s));
  CHECK_EQ(code.load(), static_cast<int>(UV_ECANCELED));
  CHECK_EQ(channel->size(), static_cast<std::size_t>(0));  // the value was not queued

  thread.Stop();
  thread.Join();
  channel.reset();
}

UVPP_TEST(coro, channel_close_semantics) {
  LoopThread thread("uvpp.coro.chan.close");
  CHECK_EQ(thread.Start(), 0);

  auto channel = std::make_shared<Channel<int>>(1);
  std::atomic<int> recv_code{0};
  std::atomic<int> send_code{0};

  channel->TrySend(7);  // buffered before the close
  channel->Close();

  auto drained = channel->TryRecv();
  CHECK_TRUE(drained.has_value());
  CHECK_EQ(*drained, 7);
  auto empty = channel->TryRecv();
  CHECK_TRUE(!empty);
  CHECK_EQ(empty.error(), static_cast<int>(UV_EOF));

  UVPP_GO(thread.loop(), SendOnClosed(channel.get(), &send_code));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return send_code.load() != 0; }));
  CHECK_EQ(send_code.load(), static_cast<int>(UV_EPIPE));

  thread.Stop();
  thread.Join();
  channel.reset();
}

UVPP_TEST(coro, waitgroup_blocks_until_every_done) {
  LoopThread thread("uvpp.coro.waitgroup");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> ticks{0};
  std::atomic<int> reported{-1};
  UVPP_GO(thread.loop(), WaitGroupMain(&ticks, &reported));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return reported.load() >= 0; }));
  CHECK_EQ(reported.load(), 3);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, event_wakes_every_waiter_once) {
  LoopThread thread("uvpp.coro.event");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> done{-1};
  UVPP_GO(thread.loop(), EventMain(&done));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() >= 0; }));
  CHECK_EQ(done.load(), 3);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, mutex_serialises_critical_sections) {
  LoopThread thread("uvpp.coro.mutex");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> max_holders{0};
  std::atomic<int> completed{0};
  UVPP_GO(thread.loop(), MutexMain(&max_holders, &completed));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return completed.load() == 3; }));
  CHECK_EQ(max_holders.load(), 1);

  thread.Stop();
  thread.Join();
}

// --- network ----------------------------------------------------------------

UVPP_TEST(coro, tcp_accept_loop_echoes) {
  LoopThread thread("uvpp.coro.tcp");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> sessions{0};
  std::atomic<int> finished{0};
  std::atomic<int> status{-1};
  std::atomic<int> accept_exit{0};
  std::string received;

  int create_error = 0;
  auto server = Tcp::Create(thread.loop(), &create_error);
  CHECK_TRUE(server != nullptr);
  CHECK_EQ(create_error, 0);

  int bind_rc = -1;
  int listen_rc = -1;
  Endpoint bound;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    bind_rc = server->Bind(Endpoint::AnyIpv4(0));
    if (bind_rc == 0) {
      listen_rc = server->Listen(kBacklog);
    }
    if (listen_rc == 0) {
      bound = server->Local();
      UVPP_GO(thread.loop(), AcceptLoop(server, &sessions, &finished, &accept_exit));
    }
  }));
  CHECK_EQ(bind_rc, 0);
  CHECK_EQ(listen_rc, 0);
  CHECK_TRUE(bound.valid());

  UVPP_GO(thread.loop(), PingTcp(bound, &received, &status));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }));
  CHECK_EQ(status.load(), 0);
  CHECK_EQ(received, std::string("ping-coro"));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return sessions.load() == 1; }));

  CHECK_TRUE(thread.RunInLoopSync([&]() { server->Close(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return accept_exit.load() != 0; }));
  CHECK_EQ(accept_exit.load(), static_cast<int>(UV_EOF));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return finished.load() == 1; }));

  // Nothing may stay parked once the scenario finished.
  std::size_t live = 1;
  CHECK_TRUE(thread.RunInLoopSync([&]() { live = thread.loop()->LiveCoroutines(); }));
  CHECK_EQ(live, static_cast<std::size_t>(0));

  server.reset();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, pipe_connect_and_echo) {
  LoopThread thread("uvpp.coro.pipe");
  CHECK_EQ(thread.Start(), 0);

  const std::string name = UniquePipeName("echo");
  std::atomic<int> sessions{0};
  std::atomic<int> finished{0};
  std::atomic<int> status{-1};
  std::string received;

  int create_error = 0;
  auto server = Pipe::Create(thread.loop(), &create_error);
  CHECK_TRUE(server != nullptr);

  int bind_rc = -1;
  int listen_rc = -1;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    bind_rc = server->Bind(name);
    if (bind_rc == 0) {
      listen_rc = server->Listen(kBacklog, [&](int listen_status, std::shared_ptr<Pipe> connection) {
        if (listen_status < 0 || !connection) {
          return;
        }
        UVPP_GO(thread.loop(), PipeEchoSession(connection, &sessions, &finished));
      });
    }
  }));
  CHECK_EQ(bind_rc, 0);
  CHECK_EQ(listen_rc, 0);

  UVPP_GO(thread.loop(), PingPipe(name, &received, &status));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }));
  CHECK_EQ(status.load(), 0);
  CHECK_EQ(received, std::string("ping-pipe"));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return finished.load() == 1; }));

  CHECK_TRUE(thread.RunInLoopSync([&]() { server->Close(); }));
  server.reset();
  thread.Stop();
  thread.Join();
  RemovePipeName(name);
}

#if defined(UVPP_HAS_DNS)
UVPP_TEST(coro, lookup_localhost) {
  LoopThread thread("uvpp.coro.dns");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> status{-1};
  std::atomic<int> count{0};
  UVPP_GO(thread.loop(), ResolveLocalhost(&status, &count));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }));
  CHECK_EQ(status.load(), 0);
  CHECK_GE(count.load(), 1);

  thread.Stop();
  thread.Join();
}
#endif

// --- blocking / files -------------------------------------------------------

UVPP_TEST(coro, run_blocking_uses_the_thread_pool) {
  LoopThread thread("uvpp.coro.blocking");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> value{0};
  UVPP_GO(thread.loop(), RunBlockingAdd(&value));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return value.load() != 0; }));
  CHECK_EQ(value.load(), 42);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, file_helpers_round_trip) {
  LoopThread thread("uvpp.coro.fs");
  CHECK_EQ(thread.Start(), 0);

  const std::string path = UniqueTempFileName("file");
  std::atomic<int> stage{0};
  std::string read_back;
  std::atomic<int> size{0};
  std::atomic<int> entries{0};
  std::atomic<int> removed{0};

  UVPP_GO(thread.loop(), FsRoundTrip(path, &stage, &read_back, &size, &entries, &removed));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return stage.load() == 6; }));
  CHECK_EQ(read_back, std::string("coroutine file io"));
  CHECK_EQ(size.load(), static_cast<int>(std::string("coroutine file io").size()));
  CHECK_GE(entries.load(), 1);
  CHECK_EQ(removed.load(), 1);

  thread.Stop();
  thread.Join();
}

// --- signals ----------------------------------------------------------------

namespace {

#if !defined(_WIN32)

/// Awaits two SIGUSR1 deliveries in a row; every failure is reported as a
/// negative code so the assertion tells which step broke.
uvpp::Task<void> SignalTwice(uvpp::Signal* signal, SignalReport* out) {
  const auto first = co_await NextSignal(signal);
  out->first.store(first ? *first : first.error());

  const auto second = co_await NextSignal(signal);
  out->second.store(second ? *second : second.error());

  out->done.store(1);
  co_return;
}

/// Waits once with a Deadline (must fail with UV_ECANCELED), then once without
/// one (must fail with UV_EOF when the handle is closed under it).
uvpp::Task<void> SignalThenCancelAndClose(uvpp::Signal* signal, uvpp::Loop* loop, SignalReport* out) {
  uvpp::Deadline deadline(loop, 30ms);
  const auto timed_out = co_await NextSignal(signal, deadline.Token());
  out->cancelled.store(timed_out ? 0 : timed_out.error());

  const auto doomed = co_await NextSignal(signal);
  out->closed.store(doomed ? 0 : doomed.error());

  out->done.store(1);
  co_return;
}

#endif  // !_WIN32

/// Parks on a handle that is already closed: the wait has to fail immediately
/// instead of hanging forever.
uvpp::Task<void> SignalOnClosedHandle(uvpp::Signal* signal, SignalReport* out) {
  const auto r = co_await NextSignal(signal);
  out->closed.store(r ? 0 : r.error());
  out->done.store(1);
  co_return;
}

}  // namespace

UVPP_TEST(coro, awaits_signals_like_go) {
#if defined(_WIN32)
  // Windows delivers signals only through a console control handler, which a
  // test process cannot raise without signalling the whole console group.
  return;
#else
  LoopThread thread("uvpp.coro.signal");
  CHECK_EQ(thread.Start(), 0);

  auto signal = thread.MakeOnLoop<Signal>(thread.loop(), SIGUSR1, Signal::Callback{});
  CHECK_TRUE(signal != nullptr);

  SignalReport report;
  UVPP_GO(thread.loop(), SignalTwice(signal.get(), &report));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return signal->PendingWaiters() == 1; }, 3s));
  CHECK_EQ(::kill(::getpid(), SIGUSR1), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report.first.load() != -1; }, 3s));
  CHECK_EQ(report.first.load(), SIGUSR1);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return signal->PendingWaiters() == 1; }, 3s));
  CHECK_EQ(::kill(::getpid(), SIGUSR1), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report.done.load() == 1; }, 3s));
  CHECK_EQ(report.second.load(), SIGUSR1);

  // No waiter is left behind once the coroutine finished.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return signal->PendingWaiters() == 0; }, 3s));

  CHECK_TRUE(signal->CloseAndWait());
  thread.Stop();
  thread.Join();
#endif
}

UVPP_TEST(coro, signal_wait_cancels_with_a_deadline) {
#if defined(_WIN32)
  return;
#else
  LoopThread thread("uvpp.coro.signal.cancel");
  CHECK_EQ(thread.Start(), 0);

  auto signal = thread.MakeOnLoop<Signal>(thread.loop(), SIGUSR2, Signal::Callback{});
  CHECK_TRUE(signal != nullptr);

  SignalReport report;
  UVPP_GO(thread.loop(), SignalThenCancelAndClose(signal.get(), thread.loop(), &report));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report.cancelled.load() != 0; }, 3s));
  CHECK_EQ(report.cancelled.load(), UV_ECANCELED);

  // The cancelled waiter was withdrawn, so the next step parks exactly one.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return signal->PendingWaiters() == 1; }, 3s));
  CHECK_TRUE(signal->CloseAndWait());

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report.done.load() == 1; }, 3s));
  CHECK_EQ(report.closed.load(), UV_EOF);

  thread.Stop();
  thread.Join();
#endif
}

UVPP_TEST(coro, signal_wait_fails_fast_on_a_closed_handle) {
  LoopThread thread("uvpp.coro.signal.closed");
  CHECK_EQ(thread.Start(), 0);

  // SIGINT exists on every platform libuv supports.
  auto signal = thread.MakeOnLoop<Signal>(thread.loop(), SIGINT, Signal::Callback{});
  CHECK_TRUE(signal != nullptr);
  CHECK_TRUE(signal->CloseAndWait());

  SignalReport report;
  UVPP_GO(thread.loop(), SignalOnClosedHandle(signal.get(), &report));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report.done.load() == 1; }, 3s));
  CHECK_EQ(report.closed.load(), UV_EOF);

  thread.Stop();
  thread.Join();
}

// --- errgroup / derived cancel / once / semaphore / ticker -------------------

/// Two members sleep for half a minute, one fails at once: the group must come
/// back immediately with that failure and cancel the sleepers.
Task<void> ErrGroupMain(std::atomic<int>* cancelled, std::atomic<int>* verdict) {
  uvpp::ErrGroup group(uvpp::Loop::Current());
  for (int i = 0; i < 2; ++i) {
    group.Go([cancelled](uvpp::CancelToken token) -> Task<Result<void>> {
      auto slept = co_await uvpp::SleepFor(30s, token);
      if (uvpp::IsError(slept, UV_ECANCELED)) {
        ++*cancelled;
      }
      co_return slept;
    });
  }
  group.Go([]() -> Task<Result<void>> {
    co_await uvpp::SleepFor(10ms);
    co_return Result<void>(uvpp::Error(UV_EIO));
  });

  auto joined = co_await group;
  *verdict = joined ? 0 : joined.error();
}

/// Cancelling the group by hand is not a failure: awaiting it succeeds and every
/// member sees the cancellation.
Task<void> ErrGroupCancelledMain(std::atomic<int>* cancelled, std::atomic<int>* verdict) {
  uvpp::ErrGroup group(uvpp::Loop::Current());
  for (int i = 0; i < 2; ++i) {
    group.Go([cancelled](uvpp::CancelToken token) -> Task<Result<void>> {
      auto slept = co_await uvpp::SleepFor(30s, token);
      if (!slept) {
        ++*cancelled;
      }
      co_return slept;
    });
  }
  group.Cancel();
  auto joined = co_await group;
  *verdict = joined ? 1 : joined.error();
}

/// Waits on a child token so the parent's cancellation has to travel one hop.
Task<void> DerivedWaiter(uvpp::CancelToken token, std::atomic<int>* observed) {
  auto slept = co_await uvpp::SleepFor(30s, token);
  *observed = slept ? 0 : slept.error();
}

Task<void> DerivedCancelMain(std::atomic<int>* observed, std::atomic<int>* flags) {
  uvpp::CancelSource parent;
  auto child = uvpp::CancelSource::Derived(parent.Token());
  UVPP_GO(uvpp::Loop::Current(), DerivedWaiter(child.Token(), observed));

  // Give the waiter a turn so its hook is registered before the parent trips.
  co_await uvpp::SleepFor(20ms);
  parent.Cancel();

  // The other direction: cancelling a child must leave the parent alone.
  uvpp::CancelSource parent2;
  auto child2 = uvpp::CancelSource::Derived(parent2.Token());
  child2.Cancel();
  flags->store(parent2.cancelled() ? 1 : 0);

  // ... and a grandchild still dies with the grandparent.
  uvpp::CancelSource grandparent;
  auto middle = uvpp::CancelSource::Derived(grandparent.Token());
  auto leaf = uvpp::CancelSource::Derived(middle.Token());
  grandparent.Cancel();
  if (leaf.cancelled() && middle.cancelled()) {
    flags->fetch_add(2);
  }
}

std::atomic<int>* g_once_runs = nullptr;

Task<Result<void>> SlowInit() {
  if (g_once_runs != nullptr) {
    ++*g_once_runs;
  }
  co_await uvpp::SleepFor(20ms);
  co_return Result<void>{};
}

Task<Result<void>> FailingInit() {
  if (g_once_runs != nullptr) {
    ++*g_once_runs;
  }
  co_return Result<void>(uvpp::Error(UV_EIO));
}

Task<void> OnceWorker(uvpp::AsyncOnce* once, uvpp::WaitGroup* wg, std::atomic<int>* ok,
                      std::atomic<int>* failed, bool failing) {
  auto ran = failing ? co_await once->Do([]() { return FailingInit(); })
                     : co_await once->Do([]() { return SlowInit(); });
  if (ran) {
    ++*ok;
  } else {
    ++*failed;
  }
  wg->Done();
}

Task<void> OnceMain(std::atomic<int>* ok, std::atomic<int>* failed, bool failing) {
  uvpp::AsyncOnce once;
  uvpp::WaitGroup wg;
  wg.Add(3);
  for (int i = 0; i < 3; ++i) {
    UVPP_GO(uvpp::Loop::Current(), OnceWorker(&once, &wg, ok, failed, failing));
  }
  co_await wg;
}

Task<void> SemWorker(uvpp::Semaphore* slots, std::atomic<int>* in_flight, std::atomic<int>* max_seen,
                     std::atomic<int>* completed) {
  auto acquired = co_await slots->Acquire();
  if (!acquired) {
    co_return;
  }
  const int now = ++*in_flight;
  int previous = max_seen->load();
  while (now > previous && !max_seen->compare_exchange_weak(previous, now)) {
  }
  co_await uvpp::SleepFor(10ms);
  --*in_flight;
  slots->Release();
  ++*completed;
}

Task<void> SemGroupMember(uvpp::Semaphore* slots, std::atomic<int>* in_flight, std::atomic<int>* max_seen,
                          std::atomic<int>* completed, uvpp::WaitGroup* wg) {
  co_await SemWorker(slots, in_flight, max_seen, completed);
  wg->Done();
}

Task<void> SemaphoreMain(std::atomic<int>* max_seen, std::atomic<int>* completed) {
  uvpp::Semaphore slots(2);
  std::atomic<int> in_flight{0};
  uvpp::WaitGroup wg;
  wg.Add(5);
  for (int i = 0; i < 5; ++i) {
    // A named function, not an immediately-invoked coroutine lambda: the closure
    // of a coroutine lambda is not part of its frame, so an IILE leaves the frame
    // pointing at a dead closure.
    UVPP_GO(uvpp::Loop::Current(), SemGroupMember(&slots, &in_flight, max_seen, completed, &wg));
    co_await uvpp::SchedYield();
  }
  co_await wg;
}

std::atomic<int>* g_ticker_burst = nullptr;

Task<void> TickerMain(std::atomic<int>* ticks, std::atomic<int>* merged, std::atomic<int>* closed) {
  uvpp::Ticker ticker(uvpp::Loop::Current(), 15ms);

  // Read nothing for a while: only one tick may be buffered, the rest must be
  // merged away instead of queueing up.
  co_await uvpp::SleepFor(200ms);
  auto first = co_await ticker.Tick();
  if (!first) {
    *ticks = -1;
    co_return;
  }
  *merged = static_cast<int>(ticker.dropped());

  std::uint64_t previous = *first;
  for (int i = 0; i < 2; ++i) {
    auto next = co_await ticker.Tick();
    if (!next || *next <= previous) {
      *ticks = -2;
      co_return;
    }
    previous = *next;
  }
  *ticks = 1;

  ticker.Stop();
  // Stop() keeps the buffered tick readable, so drain before EOF shows up.
  for (int guard = 0; guard < 8; ++guard) {
    auto after = co_await ticker.Tick();
    if (!after) {
      *closed = uvpp::IsError(after, UV_EOF) ? 1 : 0;
      break;
    }
  }
}

UVPP_TEST(coro, errgroup_first_failure_cancels_the_others) {
  LoopThread thread("uvpp.coro.errgroup");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> cancelled{0};
  std::atomic<int> verdict{0};
  UVPP_GO(thread.loop(), ErrGroupMain(&cancelled, &verdict));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return verdict.load() != 0; }, 3s));
  CHECK_EQ(verdict.load(), UV_EIO);
  CHECK_EQ(cancelled.load(), 2);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, errgroup_user_cancel_is_not_a_failure) {
  LoopThread thread("uvpp.coro.errgroup.cancel");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> cancelled{0};
  std::atomic<int> verdict{0};
  UVPP_GO(thread.loop(), ErrGroupCancelledMain(&cancelled, &verdict));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return verdict.load() != 0; }, 3s));
  CHECK_EQ(verdict.load(), 1);
  CHECK_EQ(cancelled.load(), 2);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, derived_tokens_propagate_down_not_up) {
  LoopThread thread("uvpp.coro.derived");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> observed{0};
  std::atomic<int> flags{0};
  UVPP_GO(thread.loop(), DerivedCancelMain(&observed, &flags));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return observed.load() != 0 && flags.load() == 2; }, 3s));
  CHECK_EQ(observed.load(), UV_ECANCELED);
  CHECK_EQ(flags.load(), 2);  // bit 0 clear: the child did not cancel the parent

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, once_runs_the_initialiser_once_for_every_caller) {
  LoopThread thread("uvpp.coro.once");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> runs{0};
  std::atomic<int> ok{0};
  std::atomic<int> failed{0};
  g_once_runs = &runs;
  UVPP_GO(thread.loop(), OnceMain(&ok, &failed, false));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ok.load() + failed.load() == 3; }, 3s));
  CHECK_EQ(ok.load(), 3);
  CHECK_EQ(runs.load(), 1);
  g_once_runs = nullptr;

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, once_failure_is_sticky_for_every_caller) {
  LoopThread thread("uvpp.coro.once.failing");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> runs{0};
  std::atomic<int> ok{0};
  std::atomic<int> failed{0};
  g_once_runs = &runs;
  UVPP_GO(thread.loop(), OnceMain(&ok, &failed, true));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ok.load() + failed.load() == 3; }, 3s));
  CHECK_EQ(failed.load(), 3);
  CHECK_EQ(runs.load(), 1);  // the failure was not retried
  g_once_runs = nullptr;

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, semaphore_bounds_concurrency) {
  LoopThread thread("uvpp.coro.semaphore");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> max_seen{0};
  std::atomic<int> completed{0};
  UVPP_GO(thread.loop(), SemaphoreMain(&max_seen, &completed));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return completed.load() == 5; }, 3s));
  CHECK_EQ(max_seen.load(), 2);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(coro, ticker_merges_unread_ticks) {
  LoopThread thread("uvpp.coro.ticker");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> ticks{0};
  std::atomic<int> merged{0};
  std::atomic<int> closed{0};
  UVPP_GO(thread.loop(), TickerMain(&ticks, &merged, &closed));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed.load() == 1; }, 5s));
  CHECK_EQ(ticks.load(), 1);
  CHECK_TRUE(merged.load() >= 1);

  thread.Stop();
  thread.Join();
}

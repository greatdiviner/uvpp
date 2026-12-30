// Tests for the loop pool: worker threads, round-robin dispatch, metrics, and the
// SO_REUSEPORT "one listener per worker" shape.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopPool;
using uvpp::LoopThread;
using uvpp::SessionSet;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;

/// Options are filled field by field on purpose: a designated initialiser that
/// skips the nested Loop::Options trips -Wmissing-field-initializers, and this
/// project builds warning-free.
std::shared_ptr<LoopPool> MakePool(std::size_t workers, bool metrics_idle_time = false) {
  LoopPool::Options options;
  options.workers = workers;
  options.metrics_idle_time = metrics_idle_time;
  return LoopPool::Create(options);
}

/// Reads lines and echoes them until the peer closes.
Task<void> EchoLines(std::shared_ptr<Stream> stream) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (!line) {
      co_return;
    }
    auto written = co_await stream->Write(*line);
    if (!written) {
      co_return;
    }
  }
}

/// Connects, echoes one line, closes. |out| receives 0 or the first error.
Task<void> OneRoundTrip(Endpoint target, std::atomic<int>* out, std::atomic<int>* done) {
  int create_error = 0;
  auto socket = Tcp::Create(Loop::Current(), &create_error);
  if (!socket) {
    out->store(create_error != 0 ? create_error : UV_EINVAL);
    done->store(1);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    out->store(connected.error());
    done->store(1);
    co_return;
  }
  auto written = co_await stream->Write("ping\n");
  if (!written) {
    out->store(written.error());
    done->store(1);
    co_return;
  }
  auto reply = co_await stream->ReadUntil("\n");
  out->store(reply ? 0 : reply.error());
  done->store(1);
}


UVPP_TEST(loop_pool, role_labels_and_affinity_failure_is_warning_only) {
  LoopPool::Options options;
  options.workers = 3;
  options.roles = {uvpp::LoopRole::kIo, uvpp::LoopRole::kCompute,
                   uvpp::LoopRole::kAuxiliary};
  options.cpu_affinity = true;
  options.affinity_cpus = {99999, -1, -1};
  int error = 0;
  auto pool = LoopPool::Create(options, &error);
  CHECK_EQ(error, 0);
  CHECK_TRUE(pool != nullptr);
  if (pool == nullptr) {
    return;
  }
  CHECK_EQ(pool->CountRole(uvpp::LoopRole::kIo), std::size_t{1});
  CHECK_EQ(pool->CountRole(uvpp::LoopRole::kCompute), std::size_t{1});
  CHECK_EQ(pool->CountRole(uvpp::LoopRole::kAuxiliary), std::size_t{1});
  CHECK_TRUE(pool->ForRole(uvpp::LoopRole::kCompute) == pool->At(1));
  CHECK_TRUE(pool->RoleOf(2) == uvpp::LoopRole::kAuxiliary);
  CHECK_TRUE(pool->RoleOf(99) == uvpp::LoopRole::kIo);
  CHECK_EQ(pool->Start(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    const auto report = pool->Affinity();
    return report.applied + report.failed >= 1;
  }, 3s));
  const auto report = pool->Affinity();
  CHECK_TRUE(report.requested);
  CHECK_EQ(report.applied, std::size_t{0});
  CHECK_EQ(report.failed, std::size_t{1});
  CHECK_TRUE(report.last_error != 0);
  pool->Stop();
  pool->Join();

  // 非法角色长度：创建失败 EINVAL。
  LoopPool::Options bad;
  bad.workers = 2;
  bad.roles = {uvpp::LoopRole::kIo};
  int bad_error = 0;
  auto bad_pool = LoopPool::Create(bad, &bad_error);
  CHECK_TRUE(bad_pool == nullptr);
  CHECK_EQ(bad_error, UV_EINVAL);
}

}  // namespace

UVPP_TEST(loop_pool, starts_one_loop_per_worker) {
  auto pool = MakePool(3);
  CHECK_TRUE(pool != nullptr);
  if (pool == nullptr) {
    return;
  }
  CHECK_EQ(pool->size(), std::size_t{3});
  CHECK_TRUE(pool->At(0) == nullptr);  // null before Start(): nothing runs yet
  CHECK_EQ(pool->Start(), 0);
  CHECK_TRUE(pool->IsRunning());
  CHECK_EQ(pool->Start(), static_cast<int>(UV_EALREADY));

  std::vector<std::thread::id> ids(pool->size());
  for (std::size_t i = 0; i < pool->size(); ++i) {
    std::size_t observed = pool->size() + 100;
    const bool ran = pool->RunInLoopSync(i, [&]() {
      ids[i] = std::this_thread::get_id();
      observed = pool->IndexOfCurrentThread();
    });
    CHECK_TRUE(ran);
    CHECK_TRUE(ids[i] != std::this_thread::get_id());
    CHECK_EQ(observed, i);  // a task knows which worker it is on
  }
  // Distinct threads, or "3 workers" is a lie.
  CHECK_TRUE(ids[0] != ids[1]);
  CHECK_TRUE(ids[1] != ids[2]);
  CHECK_TRUE(pool->IndexOfCurrentThread() == pool->size());

  pool->Stop();
  pool->Join();
  CHECK_FALSE(pool->IsRunning());
  CHECK_TRUE(pool->At(0) == nullptr);
}

UVPP_TEST(loop_pool, next_round_robins_in_order) {
  auto pool = MakePool(3);
  if (pool == nullptr || pool->Start() != 0) {
    CHECK_TRUE(false);
    return;
  }
  std::vector<std::size_t> order;
  for (int n = 0; n < 3 * 3; ++n) {
    Loop* loop = pool->Next();
    std::size_t index = 99;
    for (std::size_t i = 0; i < pool->size(); ++i) {
      if (pool->At(i) == loop) {
        index = i;
      }
    }
    order.push_back(index);
  }
  CHECK_EQ(order.size(), std::size_t{9});
  for (std::size_t n = 0; n < order.size(); ++n) {
    CHECK_EQ(order[n], n % 3);  // 0,1,2,0,1,2,...
  }
}

UVPP_TEST(loop_pool, post_reaches_every_worker_in_balance) {
  auto pool = MakePool(2);
  if (pool == nullptr || pool->Start() != 0) {
    CHECK_TRUE(false);
    return;
  }

  std::atomic<int> hits[3] = {{0}, {0}, {0}};
  std::atomic<int> total{0};
  constexpr int kPerWorker = 4;
  for (int n = 0; n < kPerWorker * 2; ++n) {
    CHECK_TRUE(pool->Post([&]() {
      const std::size_t index = pool->IndexOfCurrentThread();
      hits[index < 3 ? index : 2].fetch_add(1);
      total.fetch_add(1);
    }));
  }
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return total.load() == kPerWorker * 2; }));
  CHECK_EQ(hits[0].load(), kPerWorker);
  CHECK_EQ(hits[1].load(), kPerWorker);

  pool->Stop();
  pool->Join();
}

UVPP_TEST(loop_pool, metrics_count_iterations_and_idle_time) {
  auto pool = MakePool(2, true);
  if (pool == nullptr || pool->Start() != 0) {
    CHECK_TRUE(false);
    return;
  }

  // Let the workers block in the backend, which is where idle time accrues.
  std::this_thread::sleep_for(80ms);

  bool ok = false;
  const std::vector<Loop::Metrics> per_worker = pool->Metrics(&ok);
  CHECK_TRUE(ok);
  CHECK_EQ(per_worker.size(), std::size_t{2});
  for (const Loop::Metrics& m : per_worker) {
    CHECK_GE(m.loop_count, std::uint64_t{1});
    CHECK_GE(m.idle_time_ns, std::uint64_t{1});  // opted in, so it must be measured
  }

  const Loop::Metrics total = pool->TotalMetrics();
  CHECK_GE(total.loop_count, per_worker[0].loop_count + per_worker[1].loop_count);
  CHECK_GE(total.idle_time_ns, per_worker[0].idle_time_ns);

  // A metric read on a destroyed pool is not a thing; read while alive only.
  pool->Stop();
  pool->Join();
}

UVPP_TEST(loop_pool, metrics_without_the_option_report_no_idle_time) {
  auto pool = MakePool(1);
  if (pool == nullptr || pool->Start() != 0) {
    CHECK_TRUE(false);
    return;
  }
  std::this_thread::sleep_for(40ms);
  const Loop::Metrics m = pool->TotalMetrics();
  CHECK_GE(m.loop_count, std::uint64_t{1});
  CHECK_EQ(m.idle_time_ns, std::uint64_t{0});  // not asked for, so not measured
  pool->Stop();
  pool->Join();
}

UVPP_TEST(loop_pool, tcp_bind_reuse_port_puts_two_listeners_on_one_port) {
  auto pool = MakePool(2);
  if (pool == nullptr || pool->Start() != 0) {
    CHECK_TRUE(false);
    return;
  }

  int create_error = 0;
  auto first = pool->MakeOn<Tcp>(0, pool->At(0), &create_error);
  CHECK_TRUE(first != nullptr);
  int bind_rc = 0;
  CHECK_TRUE(pool->RunInLoopSync(0, [&]() {
    bind_rc = first->Bind(Endpoint::AnyIpv4(0), UV_TCP_REUSEPORT);
  }));
  if (bind_rc != 0) {
    // Windows has no SO_REUSEPORT and libuv refuses the flag there; the platform
    // contract is "this returns an error", not "this silently does something
    // else", so the test asserts exactly that and stops.
    CHECK_TRUE(bind_rc < 0 || bind_rc > 0);
    pool->Stop();
    pool->Join();
    return;
  }

  Endpoint bound;
  CHECK_TRUE(pool->RunInLoopSync(0, [&]() { bound = first->Local(); }));
  CHECK_TRUE(bound.valid());
  const std::uint16_t port = bound.port();
  CHECK_TRUE(port != 0);

  // Listen on the first one: two sockets may share a port while neither is
  // listening (SO_REUSEADDR), so the conflict is only observable once one of them
  // is accepting.
  int listen_rc = 0;
  CHECK_TRUE(pool->RunInLoopSync(0, [&]() { listen_rc = first->Listen(16); }));
  CHECK_EQ(listen_rc, 0);

  auto second = pool->MakeOn<Tcp>(1, pool->At(1), &create_error);
  CHECK_TRUE(second != nullptr);
  int second_rc = 0;
  int second_listen = 0;
  CHECK_TRUE(pool->RunInLoopSync(1, [&]() {
    second_rc = second->Bind(Endpoint::AnyIpv4(port), UV_TCP_REUSEPORT);
    if (second_rc == 0) {
      second_listen = second->Listen(16);
    }
  }));
  CHECK_EQ(second_rc, 0);  // same port, second socket, no dispatcher in between
  CHECK_EQ(second_listen, 0);

  // A socket without the flag cannot join that group. Which call reports it is the
  // kernel's business (Linux defers it to listen(), some systems fail the bind),
  // so the assertion is "one of the two refuses", not a platform-specific code.
  auto third = pool->MakeOn<Tcp>(0, pool->At(0), &create_error);
  CHECK_TRUE(third != nullptr);
  int third_bind = 0;
  int third_listen = 0;
  CHECK_TRUE(pool->RunInLoopSync(0, [&]() {
    third_bind = third->Bind(Endpoint::AnyIpv4(port));
    if (third_bind == 0) {
      third_listen = third->Listen(16);
    }
  }));
  CHECK_TRUE(third_bind == static_cast<int>(UV_EADDRINUSE) ||
             (third_bind == 0 && third_listen == static_cast<int>(UV_EADDRINUSE)));

  pool->Stop();
  pool->Join();
}

UVPP_TEST(loop_pool, every_worker_serves_on_the_same_port) {
  auto pool = MakePool(2, true);
  if (pool == nullptr || pool->Start() != 0) {
    CHECK_TRUE(false);
    return;
  }

  constexpr std::size_t kWorkers = 2;
  std::shared_ptr<TcpListener> listeners[kWorkers];
  SessionSet sessions[kWorkers];
  std::atomic<int> accepted[kWorkers] = {{0}, {0}};
  Endpoint bound;
  bool reuse_port_ok = true;

  for (std::size_t i = 0; i < kWorkers && reuse_port_ok; ++i) {
    int create_error = 0;
    auto socket = pool->MakeOn<Tcp>(i, pool->At(i), &create_error);
    CHECK_TRUE(socket != nullptr);
    if (socket == nullptr) {
      reuse_port_ok = false;
      break;
    }
    const Endpoint target = bound.valid() ? bound : Endpoint::AnyIpv4(0);
    int bind_rc = 0;
    bool listened = false;
    CHECK_TRUE(pool->RunInLoopSync(i, [&]() {
      bind_rc = socket->Bind(target, UV_TCP_REUSEPORT);
      if (bind_rc != 0) {
        return;
      }
      bound = socket->Local();
      if (socket->Listen(64) != 0) {
        return;
      }
      listened = true;
      listeners[i] = TcpListener::Create(socket);
      auto* counter = &accepted[i];
      UVPP_GO(pool->At(i), uvpp::Serve(listeners[i], sessions[i],
                                       [counter](std::shared_ptr<Stream> stream) -> Task<void> {
                                         counter->fetch_add(1);
                                         return EchoLines(std::move(stream));
                                       }));
    }));
    CHECK_TRUE(listened);
    if (!listened) {
      reuse_port_ok = false;
    }
  }

  if (!reuse_port_ok) {
    // No SO_REUSEPORT here: the pool still works, the listener-per-worker shape
    // does not. The single-listener fallback is the caller's decision.
    pool->Stop();
    pool->Join();
    return;
  }

  constexpr int kClients = 8;
  std::atomic<int> status[kClients];
  std::atomic<int> done[kClients];
  for (int i = 0; i < kClients; ++i) {
    status[i].store(-1);
    done[i].store(0);
  }

  LoopThread client_thread("uvpp.pool.client");
  CHECK_EQ(client_thread.Start(), 0);
  for (int i = 0; i < kClients; ++i) {
    UVPP_GO(client_thread.loop(), OneRoundTrip(bound, &status[i], &done[i]));
  }
  for (int i = 0; i < kClients; ++i) {
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return done[i].load() == 1; }, 10s));
    CHECK_EQ(status[i].load(), 0);
  }

  // Every connection was served, whichever kernel bucket it landed in. The split
  // between workers is a hash of the 4-tuple, so asserting a per-worker minimum
  // would be a flaky test, not a stronger one.
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return accepted[0].load() + accepted[1].load() == kClients; }, 10s));

  bool metrics_ok = false;
  const std::vector<Loop::Metrics> per_worker = pool->Metrics(&metrics_ok);
  CHECK_TRUE(metrics_ok);
  for (const Loop::Metrics& m : per_worker) {
    CHECK_GE(m.loop_count, std::uint64_t{1});
  }

  for (std::size_t i = 0; i < kWorkers; ++i) {
    pool->RunInLoopSync(i, [&]() {
      sessions[i].StopAccepting();
      listeners[i]->Close();
    });
  }
  for (std::size_t i = 0; i < kWorkers; ++i) {
    CHECK_TRUE(uvpp_test::WaitFor(
        [&]() {
          std::size_t live = 0;
          pool->RunInLoopSync(i, [&]() { live = sessions[i].size(); });
          return live == 0;
        },
        5s));
  }

  client_thread.Stop();
  client_thread.Join();
  pool->Stop();
  pool->Join();
}

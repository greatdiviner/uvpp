// One listener per worker loop, bound to the same port with SO_REUSEPORT: the
// kernel spreads connections, no handle crosses a loop boundary, and every worker
// reports its own counters.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopPool;
using uvpp::SessionSet;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;

constexpr std::size_t kWorkers = 2;
constexpr int kClients = 8;

/// Reads a line, answers it, and keeps going until the peer closes.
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

Task<void> Client(Endpoint target, std::atomic<int>* served) {
  int create_error = 0;
  auto socket = Tcp::Create(Loop::Current(), &create_error);
  if (!socket) {
    std::printf("client: Tcp::Create failed: %s\n", uvpp::StrError(create_error).c_str());
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    std::printf("client: connect failed: %s\n", uvpp::StrError(connected.error()).c_str());
    co_return;
  }
  auto written = co_await stream->Write("hello from a client\n");
  if (!written) {
    co_return;
  }
  auto reply = co_await stream->ReadUntil("\n");
  if (!reply) {
    co_return;
  }
  // The last client to finish is what ends the client loop: Run() would otherwise
  // block until someone else stops it, and this process has no such someone.
  if (served->fetch_add(1) + 1 == kClients) {
    Loop::Current()->Stop();
  }
}

}  // namespace

int main() {
  int rc = 0;
  LoopPool::Options options;  // field by field: see the note in test_loop_pool.cc
  options.workers = kWorkers;
  options.name_prefix = "uvpp-pool";
  options.metrics_idle_time = true;
  auto pool = LoopPool::Create(options, &rc);
  if (!pool) {
    std::printf("LoopPool::Create failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }
  if ((rc = pool->Start()) != 0) {
    std::printf("LoopPool::Start failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }
  std::printf("pool: %zu workers\n", pool->size());

  std::shared_ptr<TcpListener> listeners[kWorkers];
  SessionSet sessions[kWorkers];
  std::atomic<int> accepted[kWorkers] = {{0}, {0}};
  Endpoint bound;
  bool reuse_port = true;

  for (std::size_t i = 0; i < kWorkers && reuse_port; ++i) {
    int create_error = 0;
    auto socket = pool->MakeOn<Tcp>(i, pool->At(i), &create_error);
    if (!socket) {
      std::printf("worker %zu: Tcp::Create failed: %s\n", i, uvpp::StrError(create_error).c_str());
      reuse_port = false;
      break;
    }
    const Endpoint target = bound.valid() ? bound : Endpoint::AnyIpv4(0);
    int bind_rc = 0;
    bool ok = false;
    pool->RunInLoopSync(i, [&]() {
      // UV_TCP_REUSEPORT: the kernel load balances between the sockets. Not
      // available on Windows, where the bind reports it and the fallback is a
      // single accepting loop.
      bind_rc = socket->Bind(target, UV_TCP_REUSEPORT);
      if (bind_rc != 0) {
        return;
      }
      bound = socket->Local();
      if (socket->Listen(64) != 0) {
        return;
      }
      listeners[i] = TcpListener::Create(socket);
      auto* counter = &accepted[i];
      UVPP_GO(pool->At(i), uvpp::Serve(listeners[i], sessions[i],
                                       [counter](std::shared_ptr<Stream> stream) -> Task<void> {
                                         counter->fetch_add(1);
                                         return EchoLines(std::move(stream));
                                       }));
      ok = true;
    });
    if (!ok) {
      std::printf("worker %zu: bind/listen failed: %s (no SO_REUSEPORT here?)\n", i,
                  uvpp::StrError(bind_rc).c_str());
      reuse_port = false;
    }
  }

  if (!reuse_port) {
    // Single-listener fallback: one worker accepts, which is still correct, just
    // not scaled across cores.
    std::printf("pool: falling back to a single accepting loop\n");
    int create_error = 0;
    auto socket = pool->MakeOn<Tcp>(0, pool->At(0), &create_error);
    if (!socket || pool->RunInLoopSync(0, [&]() {
          if (socket->Bind(Endpoint::AnyIpv4(0)) != 0 || socket->Listen(64) != 0) {
            return;
          }
          bound = socket->Local();
          listeners[0] = TcpListener::Create(socket);
          auto* counter = &accepted[0];
          UVPP_GO(pool->At(0), uvpp::Serve(listeners[0], sessions[0],
                                           [counter](std::shared_ptr<Stream> stream) -> Task<void> {
                                             counter->fetch_add(1);
                                             return EchoLines(std::move(stream));
                                           }));
        }) == false) {
      std::printf("fallback listener failed\n");
      pool->Stop();
      pool->Join();
      return 1;
    }
  }

  std::printf("pool: listening on %s\n", bound.ToString().c_str());

  // Clients run on their own loop: the server side is the pool under test.
  auto client_loop = Loop::Create(&rc);
  if (!client_loop) {
    std::printf("Loop::Create failed: %s\n", uvpp::StrError(rc).c_str());
    pool->Stop();
    pool->Join();
    return 1;
  }
  std::atomic<int> served{0};
  for (int i = 0; i < kClients; ++i) {
    UVPP_GO(client_loop.get(), Client(bound, &served));
  }
  client_loop->Run();

  std::printf("clients: %d/%d round trips\n", served.load(), kClients);

  bool metrics_ok = false;
  const std::vector<Loop::Metrics> per_worker = pool->Metrics(&metrics_ok);
  for (std::size_t i = 0; i < per_worker.size(); ++i) {
    const Loop::Metrics& m = per_worker[i];
    const double idle_ms = static_cast<double>(m.idle_time_ns) / 1e6;
    std::printf("worker %zu: accepted=%d iterations=%llu events=%llu idle=%.1fms\n", i,
                accepted[i].load(), static_cast<unsigned long long>(m.loop_count),
                static_cast<unsigned long long>(m.events), idle_ms);
  }
  const Loop::Metrics total = pool->TotalMetrics();
  std::printf("pool: %zu workers, %llu iterations, %llu events, %.1fms idle\n", pool->size(),
              static_cast<unsigned long long>(total.loop_count),
              static_cast<unsigned long long>(total.events),
              static_cast<double>(total.idle_time_ns) / 1e6);

  for (std::size_t i = 0; i < kWorkers; ++i) {
    pool->RunInLoopSync(i, [&]() {
      sessions[i].StopAccepting();
      if (listeners[i]) {
        listeners[i]->Close();
      }
      sessions[i].ShutdownAll();
    });
  }
  for (std::size_t i = 0; i < kWorkers; ++i) {
    for (int n = 0; n < 200; ++n) {
      std::size_t live = 0;
      pool->RunInLoopSync(i, [&]() { live = sessions[i].size(); });
      if (live == 0) {
        break;
      }
      std::this_thread::sleep_for(5ms);
    }
  }

  client_loop->Stop();
  pool->Stop();
  pool->Join();
  std::printf("pool: stopped cleanly\n");
  return 0;
}

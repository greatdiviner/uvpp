// WebSocket echo scaled across cores: one loop per worker, one listener per
// worker, one port. The kernel spreads connections; no handle ever crosses a
// loop boundary, so there is nothing to synchronise and nothing to migrate.
//
// This is the shape to copy when a single `uv_loop_t` runs out of core:
//
//     LoopPool{workers = N}
//       -> per worker: ws/http Server::Listen(endpoint, {.reuse_port = true})
//       -> per worker: its own connections, its own metrics
//
// `--workers 1` behaves exactly like the single-loop example; the difference
// only shows up as `--workers` grows. Numbers measured on a 2-core box are
// useless for judging scaling (the client needs a core too) - use four or more.
//
// Ctrl-C / SIGTERM drains instead of dropping sockets: every worker stops
// accepting, sends close 1001 (`going away`) on its live sessions, gives them
// `--grace-ms` to answer, then drops what is left and leaves its loop.
//
// SPDX-License-Identifier: MIT

#include <signal.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopPool;
using uvpp::Stream;
using uvpp::Task;
using uvpp::TcpListener;
using uvpp::ws::Opcode;

/// One connection: upgrade, then echo until the peer goes away. Runs on the
/// loop that accepted it, so it may touch that loop's state without locks.
/// What one worker owns: its listener, and the sessions it may still have to
/// close. Only the worker's own loop touches `sessions`, so there is no lock on
/// the hot path; the main thread only reads `listener` through `Registry`.
struct WorkerState {
  std::shared_ptr<TcpListener> listener;
  std::vector<std::weak_ptr<uvpp::ws::Connection>> sessions;
};

Task<void> Echo(std::shared_ptr<WorkerState> state, std::shared_ptr<Stream> stream) {
  auto http = uvpp::http::Connection::Create(std::move(stream));
  if (http == nullptr) co_return;

  auto request = co_await http->ReadRequest();
  if (!request) co_return;

  auto upgraded = co_await uvpp::ws::Accept(*http, *request, {});
  if (!upgraded) co_return;
  auto session = *upgraded;
  state->sessions.push_back(session);  // worker loop only, see WorkerState

  for (;;) {
    // Borrowed read + fast write: the echo path costs no allocation and no
    // coroutine frame while the frame is complete in the read buffer.
    auto message = co_await session->ReadMessageView();
    if (!message) break;
    if (message->opcode == Opcode::kClose) break;
    auto wrote = co_await session->WriteMessageFast(*message);
    if (!wrote) break;
  }
  session->stream()->Close();
}

/// Stop accepting, say `going away` on every live session, give the peers the
/// grace period to answer, then close whatever is still there. Runs on the
/// worker's own loop, so walking `sessions` needs no lock.
Task<void> Drain(Loop* loop, std::shared_ptr<WorkerState> state, std::chrono::milliseconds grace,
                 std::atomic<std::size_t>* drained) {
  if (state->listener != nullptr) state->listener->Close();  // Accept() returns UV_EOF
  std::size_t live = 0;
  for (auto& weak : state->sessions) {
    auto session = weak.lock();
    if (session == nullptr || session->closed()) continue;
    ++live;
    (void)co_await session->WriteClose(1001, "going away");
  }
  co_await uvpp::SleepFor(grace);
  std::size_t forced = 0;
  for (auto& weak : state->sessions) {
    auto session = weak.lock();
    if (session == nullptr) continue;
    session->stream()->Close();
    ++forced;
  }
  std::printf("[drain] %zu going away, %zu forced\n", live, forced);
  std::fflush(stdout);
  drained->fetch_add(1, std::memory_order_relaxed);
  loop->Stop();
  co_return;
}

/// One worker: bind its own listening socket on the shared endpoint, then accept
/// for as long as it lives.
Task<void> Worker(Loop* loop, Endpoint endpoint, std::shared_ptr<WorkerState> state,
                  std::atomic<std::size_t>* ready, std::atomic<int>* bind_status) {
  uvpp::ListenOptions options;
  options.reuse_port = true;  // UV_TCP_REUSEPORT: the kernel picks the worker
  auto listener = TcpListener::Listen(loop, endpoint, options);
  if (!listener) {
    bind_status->store(listener.error());
    std::printf("[worker] bind failed: %d\n", listener.error());
    std::fflush(stdout);
    co_return;
  }
  state->listener = *listener;
  ready->fetch_add(1, std::memory_order_release);
  std::printf("[worker] accepting on %s\n", state->listener->local_endpoint().ToString().c_str());
  std::fflush(stdout);

  for (;;) {
    auto accepted = co_await state->listener->Accept();
    if (!accepted) break;
    std::shared_ptr<Stream> stream = *accepted;
    (void)uvpp::Spawn(loop, Echo(state, std::move(stream)));
  }
}

/// Published once at startup so the main thread can reach every worker's state.
/// Filled by `main` before the workers start, read by `main` at shutdown: no lock
/// is needed because nothing changes after startup.
struct Registry {
  std::vector<std::shared_ptr<WorkerState>> workers;
  std::atomic<std::size_t> ready{0};
};

std::atomic<bool> g_stop{false};
std::atomic<bool> g_report{false};

void OnSignal(int) { g_stop.store(true, std::memory_order_relaxed); }

/// SIGUSR1: print how many live sessions each worker holds. With `reuse_port`
/// the kernel picks the worker, and a handful of long-lived sockets can land
/// lopsided - this is the cheap way to see it.
void OnReport(int) { g_report.store(true, std::memory_order_relaxed); }

}  // namespace

int main(int argc, char** argv) {
  unsigned short port = 25000;
  std::size_t workers = 2;
  std::chrono::milliseconds grace = 1'000ms;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--port" && i + 1 < argc) {
      port = static_cast<unsigned short>(std::atoi(argv[++i]));
    } else if (arg == "--workers" && i + 1 < argc) {
      workers = static_cast<std::size_t>(std::atoi(argv[++i]));
    } else if (arg == "--grace-ms" && i + 1 < argc) {
      grace = std::chrono::milliseconds(std::atoll(argv[++i]));
    } else if (arg == "--help") {
      std::printf("usage: %s [--port N] [--workers N] [--grace-ms N]\n", argv[0]);
      return 0;
    }
  }

  int rc = 0;
  auto pool = LoopPool::Create(LoopPool::Options{.workers = workers}, &rc);
  if (pool == nullptr) {
    std::printf("LoopPool::Create failed: %d\n", rc);
    return 1;
  }
  rc = pool->Start();
  if (rc < 0) {
    std::printf("LoopPool::Start failed: %d\n", rc);
    return 1;
  }

  const Endpoint endpoint = Endpoint::AnyIpv4(port);
  Registry registry;
  registry.workers.resize(pool->size());
  std::atomic<int> bind_status{0};
  for (std::size_t i = 0; i < pool->size(); ++i) {
    auto state = std::make_shared<WorkerState>();
    registry.workers[i] = state;
    (void)uvpp::Spawn(pool->At(i),
                      Worker(pool->At(i), endpoint, std::move(state), &registry.ready, &bind_status));
  }

  // Every worker binds before the first accept can matter; wait on the ready
  // count and fail loudly if any of them lost the race for the port.
  for (int waited = 0; waited < 500 && registry.ready.load(std::memory_order_acquire) < pool->size();
       ++waited) {
    std::this_thread::sleep_for(10ms);
  }
  if (bind_status.load() < 0) {
    std::printf("a worker could not bind %s (rc=%d) - reuse_port needs POSIX "
                "and libuv 1.49+\n",
                endpoint.ToString().c_str(), bind_status.load());
    return 1;
  }
  std::printf("%zu workers echoing on %s (SO_REUSEPORT)\n",
              static_cast<unsigned long>(workers), endpoint.ToString().c_str());
  std::fflush(stdout);

  struct sigaction sa {};
  sa.sa_handler = &OnSignal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  struct sigaction report {};
  report.sa_handler = &OnReport;
  sigemptyset(&report.sa_mask);
  sigaction(SIGUSR1, &report, nullptr);
  while (!g_stop.load(std::memory_order_relaxed)) {
    if (g_report.exchange(false, std::memory_order_relaxed)) {
      // Only a worker's own loop may walk its session list.
      std::atomic<std::size_t> total{0};
      for (std::size_t i = 0; i < pool->size(); ++i) {
        auto state = registry.workers[i];
        pool->RunInLoop(i, [state, i, &total]() {
          std::size_t live = 0;
          for (auto& weak : state->sessions) {
            auto session = weak.lock();
            if (session != nullptr && !session->closed()) ++live;
          }
          total.fetch_add(live, std::memory_order_relaxed);
          std::printf("[conns] worker %zu: %zu\n", i, live);
          std::fflush(stdout);
        });
      }
      std::this_thread::sleep_for(50ms);
      std::printf("[conns] total: %zu\n", total.load());
      std::fflush(stdout);
    }
    std::this_thread::sleep_for(100ms);
  }

  // Graceful: one drain per worker, then tear down whatever did not finish.
  std::atomic<std::size_t> drained{0};
  for (std::size_t i = 0; i < pool->size(); ++i) {
    Loop* loop = pool->At(i);
    auto state = registry.workers[i];
    const bool posted = pool->RunInLoop(i, [loop, state, grace, &drained]() {
      (void)uvpp::Spawn(loop, Drain(loop, state, grace, &drained));
    });
    if (!posted) {
      loop->Stop();
    }
  }
  const auto deadline = std::chrono::steady_clock::now() + grace + 2s;
  while (drained.load(std::memory_order_relaxed) < pool->size() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(20ms);
  }
  pool->Stop();
  pool->Join();
  std::printf("pooled ws: stopped\n");
  return 0;
}

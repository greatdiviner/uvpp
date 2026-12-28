// HTTP scaled across cores: one loop per worker, one `http::Server` per worker,
// one port. `reuse_port` makes the kernel spread the connections; no handle ever
// crosses a loop boundary, so nothing needs a lock and nothing migrates.
//
// This is the HTTP twin of `pooled_ws_server.cc`, and the shape to copy when one
// `uv_loop_t` runs out of core:
//
//     LoopPool{workers = N}
//       -> per worker: http::Server::Listen(endpoint, {.reuse_port = true})
//       -> per worker: its own connections, its own counters
//
// Two things to get right, both of which this file does the boring way:
//
//  * **Bind every worker before serving.** A sibling that loses the race for the
//    port is not a startup error to swallow: with `SO_REUSEPORT` the bind has to
//    happen on every worker, and a worker that failed to bind serves nothing.
//  * **Say nothing on the hot path.** Each worker keeps its own counters; a
//    process-wide atomic per request would put a locked instruction in the
//    request path and slow down the thing being measured.
//  * **Drain every worker, not just the pool.** `LoopPool::Stop()` tears the
//    loops down under the connections that are still open, so this file asks
//    each worker's `Server::Shutdown(grace)` first (stop accepting, half-close,
//    wait for the last handler) and only stops that worker's loop once it
//    returns. `--grace-ms` sets the deadline; whatever is still live then is
//    forced closed and counted.
//
// `--workers 1` behaves exactly like `http_server.cc`. Numbers measured on a
// 2-core box are useless for judging scaling (the client needs a core too) - use
// four or more.
//
//     pooled_http_server --port 8080 --workers 4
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
#include <string_view>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopPool;
using uvpp::Task;

std::atomic<bool> g_stop{false};
std::atomic<bool> g_report{false};

void OnSignal(int) { g_stop.store(true, std::memory_order_relaxed); }

/// SIGUSR1: print each worker's live connection count. With `reuse_port` the
/// kernel decides who gets a connection, and with a handful of long-lived
/// keep-alives that split is what limits throughput - this is the cheapest way to
/// look at it without a profiler.
void OnReport(int) { g_report.store(true, std::memory_order_relaxed); }

constexpr std::string_view kBody =
    "uvpp pooled http: one loop, one listener and one route table per worker.\n";

/// Per-worker server handles, published once at startup so the main thread can
/// ask each worker to drain. Written under `mutex` and read only at bind time and
/// at shutdown; the request path never looks at it.
struct Registry {
  std::mutex mutex;
  std::vector<std::shared_ptr<uvpp::http::Server>> servers;
  std::atomic<std::size_t> ready{0};
};

/// Stop accepting on this worker, give its live connections the grace period,
/// then end its loop. Runs on the worker's own loop.
Task<void> Drain(Loop* loop, std::shared_ptr<uvpp::http::Server> server,
                 std::chrono::milliseconds grace, std::atomic<std::size_t>* drained) {
  auto report = co_await server->Shutdown(grace);
  if (report) {
    std::printf("[drain] %zu live, %zu forced\n", report->sessions, report->forced);
  } else {
    std::printf("[drain] shutdown failed: %d\n", report.error());
  }
  std::fflush(stdout);
  drained->fetch_add(1, std::memory_order_relaxed);
  loop->Stop();
  co_return;
}

/// One worker's server: bind on the shared endpoint, register the routes, serve.
Task<void> Worker(Loop* loop, Endpoint endpoint, std::size_t index, Registry* registry,
                  std::atomic<int>* bind_status) {
  uvpp::http::ServerOptions options;
  options.reuse_port = true;  // SO_REUSEPORT: the kernel picks the worker
  options.idle_timeout = 0ms;  // a bench-style server keeps idle keep-alives
  auto listened = uvpp::http::Server::Listen(loop, endpoint, options);
  if (!listened) {
    bind_status->store(listened.error());
    std::printf("[worker %zu] bind failed: %d\n", index, listened.error());
    std::fflush(stdout);
    co_return;
  }
  auto server = *listened;
  server->OnGet("/", [](uvpp::http::RequestContext& ctx) -> Task<void> {
    (void)co_await ctx.Respond(200, kBody);
    co_return;
  });
  // The worker index in the body is the cheapest way to see what the kernel's
  // hash did: poll /health N times and count the answers. A lopsided split is
  // visible here long before it shows up as a throughput mystery.
  server->OnGet("/health", [index](uvpp::http::RequestContext& ctx) -> Task<void> {
    (void)co_await ctx.Respond(200, "ok worker=" + std::to_string(index));
    co_return;
  });
  {
    std::lock_guard<std::mutex> lock(registry->mutex);
    registry->servers[index] = server;
  }
  registry->ready.fetch_add(1, std::memory_order_release);
  std::printf("[worker %zu] serving on %s\n", index,
              server->local_endpoint().ToString().c_str());
  std::fflush(stdout);
  co_await server->Serve();
}

}  // namespace

int main(int argc, char** argv) {
  unsigned short port = 8080;
  std::size_t workers = 2;
  std::chrono::milliseconds grace = 5'000ms;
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
  if (workers == 0) workers = 1;

  int rc = 0;
  LoopPool::Options pool_options;
  pool_options.workers = workers;
  pool_options.name_prefix = "uvpp-http";
  auto pool = LoopPool::Create(pool_options, &rc);
  if (pool == nullptr) {
    std::printf("LoopPool::Create failed: %d\n", rc);
    return 1;
  }
  if ((rc = pool->Start()) != 0) {
    std::printf("LoopPool::Start failed: %d\n", rc);
    return 1;
  }

  const Endpoint endpoint = Endpoint::AnyIpv4(port);
  Registry registry;
  registry.servers.resize(pool->size());
  std::atomic<int> bind_status{0};
  for (std::size_t i = 0; i < pool->size(); ++i) {
    Loop* loop = pool->At(i);
    uvpp::Spawn(loop, Worker(loop, endpoint, i, &registry, &bind_status));
  }

  // Every worker binds before the first accept can matter; fail loudly instead of
  // serving with fewer cores than asked for. Wait on the ready count rather than
  // sleeping, so a slow container does not look like a bind failure.
  for (int waited = 0; waited < 500 && registry.ready.load(std::memory_order_acquire) < pool->size();
       ++waited) {
    std::this_thread::sleep_for(10ms);
  }
  if (bind_status.load() < 0) {
    std::printf("a worker could not bind %s (rc=%d) - reuse_port needs POSIX and "
                "libuv 1.49+\n",
                endpoint.ToString().c_str(), bind_status.load());
    pool->Stop();
    pool->Join();
    return 1;
  }

  std::printf("pooled http: %zu workers on port %u\n", pool->size(), port);
  std::fflush(stdout);

  // Wait for Ctrl-C, then stop every loop and join. A signal handler may only
  // set a flag, so the wait is a poll loop on the main thread.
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
      // Ask every worker on its own loop: `connection_count()` touches the
      // worker's session table, which only that loop may read.
      std::vector<std::shared_ptr<uvpp::http::Server>> current;
      {
        std::lock_guard<std::mutex> lock(registry.mutex);
        current = registry.servers;
      }
      std::atomic<std::size_t> total{0};
      for (std::size_t i = 0; i < pool->size(); ++i) {
        auto server = current[i];
        pool->RunInLoop(i, [server, i, &total]() {
          const std::size_t live = server != nullptr ? server->connection_count() : 0;
          total.fetch_add(live, std::memory_order_relaxed);
          std::printf("[conns] worker %zu: %zu\n", i, live);
          std::fflush(stdout);
        });
      }
      std::this_thread::sleep_for(50ms);  // let the posts land
      std::printf("[conns] total: %zu\n", total.load());
      std::fflush(stdout);
    }
    std::this_thread::sleep_for(100ms);
  }

  // Graceful: ask every worker to drain, wait for them, then tear down whatever
  // did not finish (a stuck handler must not turn Ctrl-C into a hang).
  std::vector<std::shared_ptr<uvpp::http::Server>> servers;
  {
    std::lock_guard<std::mutex> lock(registry.mutex);
    servers = registry.servers;
  }
  std::atomic<std::size_t> drained{0};
  for (std::size_t i = 0; i < pool->size(); ++i) {
    if (servers[i] == nullptr) {
      pool->At(i)->Stop();
      continue;
    }
    Loop* loop = pool->At(i);
    auto server = servers[i];
    pool->RunInLoop(i, [loop, server, grace, &drained]() {
      (void)uvpp::Spawn(loop, Drain(loop, server, grace, &drained));
    });
  }
  const auto deadline = std::chrono::steady_clock::now() + grace + 2s;
  while (drained.load(std::memory_order_relaxed) < pool->size() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(20ms);
  }
  pool->Stop();
  pool->Join();
  std::printf("pooled http: stopped\n");
  return 0;
}

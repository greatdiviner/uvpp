// HTTP with one accepting loop and N serving loops, connected by hand-off.
//
// This is the answer to a problem `SO_REUSEPORT` cannot solve: the kernel hashes
// a connection to a worker **at connect time**, so a handful of long-lived
// keep-alive connections can land on two workers out of eight and leave the rest
// of the cores idle (measured: `docs/SCALING.md`). Here one loop accepts and
// hands each connection to the next worker in turn, so N connections use N
// workers regardless of their 4-tuples.
//
//     accept loop (loop 0)
//       -> dup(accepted fd), close the original handle
//       -> Post to worker (i = next++ % N)
//       -> worker: TcpStream::Adopt(loop, fd) + server->HandleConnection()
//
// Cost per connection: one `dup`, one `close`, one `uv_tcp_open`, one cross-loop
// post - a few microseconds, paid once per connection. On HTTP/1.1 keep-alive a
// connection carries thousands of requests, so it disappears; on a protocol that
// opens a connection per message it would not, which is why `SO_REUSEPORT` (no
// hand-off at all) stays the default shape.
//
// It also works where `SO_REUSEPORT` does not exist at all: Windows and AF_UNIX.
//
//     distributed_http_server --port 8080 --workers 4
//
// SPDX-License-Identifier: MIT

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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
using uvpp::Stream;
using uvpp::Task;
using uvpp::TcpListener;
using uvpp::TcpStream;

std::atomic<bool> g_stop{false};

void OnSignal(int) { g_stop.store(true, std::memory_order_relaxed); }

/// Worker side: adopt the descriptor the accept loop handed over, then serve it
/// through that worker's `http::Server`. Runs on the worker's own loop, so the
/// server's session table is never touched from another thread.
Task<void> ServeAdopted(Loop* loop, int fd, std::shared_ptr<uvpp::http::Server> server) {
  int error = 0;
  std::shared_ptr<TcpStream> stream = TcpStream::Adopt(loop, fd, &error);
  if (stream == nullptr) {
    std::printf("[handoff] adopt failed: %d\n", error);
    std::fflush(stdout);
    ::close(fd);  // Adopt() failed, so nobody owns the duplicate
    co_return;
  }
  co_await server->HandleConnection(std::move(stream));
}

/// Accept loop: take one connection, duplicate its descriptor, close the original
/// handle, and post the duplicate to the next worker.
Task<void> AcceptLoop(Loop* loop, std::shared_ptr<TcpListener> listener, LoopPool* pool,
                      const std::vector<std::shared_ptr<uvpp::http::Server>>* servers,
                      std::atomic<std::size_t>* next) {
  std::size_t handed = 0;
  for (;;) {
    auto accepted = co_await listener->Accept();
    if (!accepted) break;  // listener closed
    std::shared_ptr<Stream> stream = *accepted;
    const std::size_t index = next->fetch_add(1, std::memory_order_relaxed) % pool->size();
    const int fd = stream->NativeFd();
    const int dup_fd = fd >= 0 ? ::dup(fd) : -1;
    stream->Close();  // the accepting loop is done with this connection
    if (dup_fd < 0) continue;
    Loop* worker = pool->At(index);
    const bool posted = pool->RunInLoop(index, [worker, dup_fd, index, servers]() {
      (void)uvpp::Spawn(worker, ServeAdopted(worker, dup_fd, (*servers)[index]));
    });
    if (!posted) {
      ::close(dup_fd);
      continue;
    }
    ++handed;
    if (handed % 1024 == 0) {
      std::printf("[handoff] %zu connections\n", handed);
      std::fflush(stdout);
    }
  }
  co_return;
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
  pool_options.name_prefix = "uvpp-distributed-http";
  auto pool = LoopPool::Create(pool_options, &rc);
  if (pool == nullptr) {
    std::printf("LoopPool::Create failed: %d\n", rc);
    return 1;
  }
  if ((rc = pool->Start()) != 0) {
    std::printf("LoopPool::Start failed: %d\n", rc);
    return 1;
  }

  // One attached server per worker, then the routes. `Attach` means "no listener":
  // this process has exactly one listening socket, the one below.
  std::vector<std::shared_ptr<uvpp::http::Server>> servers;
  servers.reserve(pool->size());
  for (std::size_t i = 0; i < pool->size(); ++i) {
    uvpp::http::ServerOptions options;
    options.idle_timeout = 0ms;
    auto attached = uvpp::http::Server::Attach(pool->At(i), options);
    if (!attached) {
      std::printf("Attach failed: %d\n", attached.error());
      pool->Stop();
      pool->Join();
      return 1;
    }
    auto server = *attached;
    server->OnGet("/", [](uvpp::http::RequestContext& ctx) -> Task<void> {
      (void)co_await ctx.Respond(
          200, "uvpp distributed http: one listener, N serving loops.\n");
      co_return;
    });
    server->OnGet("/health", [i](uvpp::http::RequestContext& ctx) -> Task<void> {
      (void)co_await ctx.Respond(200, "ok worker=" + std::to_string(i));
      co_return;
    });
    servers.push_back(std::move(server));
  }

  // The single listening socket: no `reuse_port`, one accept loop, loop 0.
  uvpp::ListenOptions listen_options;
  listen_options.backlog = 512;
  auto listened = TcpListener::Listen(pool->At(0), Endpoint::AnyIpv4(port), listen_options);
  if (!listened) {
    std::printf("bind failed: %d\n", listened.error());
    pool->Stop();
    pool->Join();
    return 1;
  }
  std::shared_ptr<TcpListener> listener = *listened;

  std::atomic<std::size_t> next{0};
  (void)uvpp::Spawn(pool->At(0), AcceptLoop(pool->At(0), listener, pool.get(), &servers, &next));

  std::printf("distributed http: %zu serving loops, accepting on %s\n", pool->size(),
              listener->local_endpoint().ToString().c_str());
  std::fflush(stdout);

  struct sigaction sa {};
  sa.sa_handler = &OnSignal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  while (!g_stop.load(std::memory_order_relaxed)) {
    std::this_thread::sleep_for(100ms);
  }

  // Stop accepting first, then drain every worker on its own loop.
  listener->Close();
  std::atomic<std::size_t> drained{0};
  for (std::size_t i = 0; i < pool->size(); ++i) {
    Loop* loop = pool->At(i);
    auto server = servers[i];
    const bool posted = pool->RunInLoop(i, [loop, server, grace, &drained]() {
      (void)uvpp::Spawn(loop, [](std::shared_ptr<uvpp::http::Server> s, Loop* l,
                                 std::chrono::milliseconds g,
                                 std::atomic<std::size_t>* count) -> Task<void> {
        auto report = co_await s->Shutdown(g);
        if (report) {
          std::printf("[drain] %zu live, %zu forced\n", report->sessions, report->forced);
          std::fflush(stdout);
        }
        count->fetch_add(1, std::memory_order_relaxed);
        l->Stop();
        co_return;
      }(server, loop, grace, &drained));
    });
    if (!posted) loop->Stop();
  }
  const auto deadline = std::chrono::steady_clock::now() + grace + 2s;
  while (drained.load(std::memory_order_relaxed) < pool->size() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(20ms);
  }
  pool->Stop();
  pool->Join();
  std::printf("distributed http: stopped\n");
  return 0;
}

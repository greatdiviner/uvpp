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
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>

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
Task<void> Echo(std::shared_ptr<Stream> stream) {
  auto http = uvpp::http::Connection::Create(std::move(stream));
  if (http == nullptr) co_return;

  auto request = co_await http->ReadRequest();
  if (!request) co_return;

  auto upgraded = co_await uvpp::ws::Accept(*http, *request, {});
  if (!upgraded) co_return;
  auto session = *upgraded;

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

/// One worker: bind its own listening socket on the shared endpoint, then accept
/// for as long as it lives.
Task<void> Worker(Loop* loop, Endpoint endpoint, std::atomic<int>* bind_status) {
  uvpp::ListenOptions options;
  options.reuse_port = true;  // UV_TCP_REUSEPORT: the kernel picks the worker
  auto listener = TcpListener::Listen(loop, endpoint, options);
  if (!listener) {
    bind_status->store(listener.error());
    std::printf("[worker] bind failed: %d\n", listener.error());
    std::fflush(stdout);
    co_return;
  }
  std::printf("[worker] accepting on %s\n", (*listener)->local_endpoint().ToString().c_str());
  std::fflush(stdout);

  for (;;) {
    auto accepted = co_await (*listener)->Accept();
    if (!accepted) break;
    std::shared_ptr<Stream> stream = *accepted;
    uvpp::Spawn(loop, Echo(std::move(stream)));
  }
}

}  // namespace

int main(int argc, char** argv) {
  unsigned short port = 25000;
  std::size_t workers = 2;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--port" && i + 1 < argc) {
      port = static_cast<unsigned short>(std::atoi(argv[++i]));
    } else if (arg == "--workers" && i + 1 < argc) {
      workers = static_cast<std::size_t>(std::atoi(argv[++i]));
    } else if (arg == "--help") {
      std::printf("usage: %s [--port N] [--workers N]\n", argv[0]);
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
  std::atomic<int> bind_status{0};
  for (std::size_t i = 0; i < workers; ++i) {
    uvpp::Spawn(pool->At(i), Worker(pool->At(i), endpoint, &bind_status));
  }

  // Every worker binds before the first accept can matter; give them a moment
  // and fail loudly if any of them lost the race for the port.
  std::this_thread::sleep_for(200ms);
  if (bind_status.load() < 0) {
    std::printf("a worker could not bind %s (rc=%d) - reuse_port needs POSIX "
                "and libuv 1.49+\n",
                endpoint.ToString().c_str(), bind_status.load());
    return 1;
  }
  std::printf("%zu workers echoing on %s (SO_REUSEPORT)\n",
              static_cast<unsigned long>(workers), endpoint.ToString().c_str());
  std::fflush(stdout);

  for (;;) {
    std::this_thread::sleep_for(1s);
  }
}

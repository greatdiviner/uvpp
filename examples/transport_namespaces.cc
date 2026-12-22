// One vocabulary for six transports: `tcp::Client` / `tcp::Server` / `tcp::Session`
// (and the same triple under `pipe::`, `kcp::`, `udp::`, `http::`, `ws::`).
//
// This file runs a TCP echo session and a UDP request/response, both spelled the
// same way, so the difference between "a byte stream with sessions" and "a socket
// with datagrams" is visible in the two lines that differ - not in two unrelated
// APIs.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Task;

/// Server side of `tcp::Server`: echo lines until the peer closes.
///
/// The parameter is `uvpp::Stream` and not `uvpp::tcp::Session` on purpose: the
/// handler is the same code for TCP, a pipe and KCP - `tcp::Session` is what the
/// *client* gets back, and it is a `Stream`.
Task<void> EchoSession(std::shared_ptr<uvpp::Stream> stream) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (!line) co_return;
    auto wrote = co_await stream->Write(*line);
    if (!wrote) co_return;
  }
}

/// Client side of `tcp::Client`: dial, write one line, read it back.
Task<int> TcpRound(Loop* loop, Endpoint server, std::string* echoed) {
  auto client = uvpp::tcp::Client::Create(loop, uvpp::tcp::ClientOptions{.attempts = 3});
  if (!client) co_return client.error();

  auto session = co_await (*client)->DialEndpoint(server);
  if (!session) co_return session.error();

  auto wrote = co_await (*session)->Write("hello over tcp\n");
  if (!wrote) co_return wrote.error();
  auto line = co_await (*session)->ReadUntil("\n");
  if (!line) co_return line.error();

  *echoed = *line;
  (*session)->Close();
  co_return 0;
}

}  // namespace

int main() {
  uvpp::LoopThread thread("uvpp.example.namespaces");
  if (thread.Start() != 0) {
    std::fprintf(stderr, "loop thread failed\n");
    return 1;
  }

  std::shared_ptr<uvpp::tcp::Server> tcp_server;
  Endpoint tcp_local;
  Endpoint udp_local;
  std::shared_ptr<uvpp::udp::Server> udp_server;

  thread.RunInLoopSync([&]() {
    auto listened = uvpp::tcp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0),
                                              EchoSession);
    if (!listened) return;
    tcp_server = *listened;
    tcp_local = tcp_server->local_endpoint();
    UVPP_GO(thread.loop(), tcp_server->Serve());

    // `ContextHandler` takes the server, so the reply needs no global: a datagram
    // has no session to answer on, only the socket it arrived at.
    uvpp::udp::Server::ContextHandler echo =
        [](uvpp::udp::Server& self, const Endpoint& from,
           std::string_view payload) -> Task<void> {
      (void)self.socket()->SendTo(from, payload);
      co_return;
    };
    auto datagrams = uvpp::udp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), echo);
    if (!datagrams) return;
    udp_server = *datagrams;
    udp_local = udp_server->local_endpoint();
    UVPP_GO(thread.loop(), udp_server->Serve());
  });

  if (!tcp_server || !udp_server) {
    std::fprintf(stderr, "listen failed\n");
    return 1;
  }
  std::printf("tcp::Server listening on 127.0.0.1:%u\n", unsigned{tcp_local.port()});
  std::printf("udp::Server listening on 127.0.0.1:%u\n", unsigned{udp_local.port()});

  std::string echoed;
  std::string reply;
  std::mutex guard;                       // the payloads are written on the loop thread
  std::atomic<int> tcp_status{-1};
  std::atomic<int> udp_status{-1};

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Loop* loop, Endpoint target, std::string* out, std::mutex* lock,
                              std::atomic<int>* status) -> Task<void> {
      int rc = co_await TcpRound(loop, target, out);
      {
        std::lock_guard<std::mutex> held(*lock);
        if (rc != 0) out->assign("\n");
      }
      status->store(rc);
    }(thread.loop(), tcp_local, &echoed, &guard, &tcp_status));

    UVPP_GO(thread.loop(), [](Loop* loop, Endpoint target, std::string* out, std::mutex* lock,
                              std::atomic<int>* status) -> Task<void> {
      auto client = uvpp::udp::Client::Create(loop);
      if (!client) {
        status->store(client.error());
        co_return;
      }
      auto answer = co_await (*client)->Request(target, "hello over udp", 2s);
      if (!answer) {
        status->store(answer.error());
        co_return;
      }
      {
        std::lock_guard<std::mutex> held(*lock);
        *out = *answer;
      }
      status->store(0);
      (*client)->socket()->Close();
    }(thread.loop(), udp_local, &reply, &guard, &udp_status));
  });

  // Both rounds run on the loop; this thread only waits for the verdict.
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while ((tcp_status.load() < 0 || udp_status.load() < 0) &&
         std::chrono::steady_clock::now() < deadline) {
    uv_sleep(5);
  }

  {
    std::lock_guard<std::mutex> held(guard);
    std::printf("tcp::Client dialed once, session echoed: %s", echoed.c_str());
    std::printf("udp::Client got: %s\n", reply.c_str());
    const bool ok = tcp_status.load() == 0 && echoed == "hello over tcp\n" &&
                    udp_status.load() == 0 && reply == "hello over udp";
    std::printf(ok ? "ok\n" : "failed\n");
    if (!ok) {
      thread.RunInLoopSync([&]() {
        tcp_server->Close();
        udp_server->Close();
      });
      thread.Stop();
      thread.Join();
      return 1;
    }
  }

  thread.RunInLoopSync([&]() {
    tcp_server->Close();
    udp_server->Close();
  });
  thread.Stop();
  thread.Join();
  return 0;
}

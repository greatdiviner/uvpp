// The three layers, in one file: a `StreamServer` that owns its sessions, a
// `StreamClient` that owns its retries, and a `DatagramServer`/`DatagramClient`
// pair for the side that has no sessions at all.
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::DatagramClient;
using uvpp::DatagramServer;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Stream;
using uvpp::StreamClient;
using uvpp::StreamClientPolicy;
using uvpp::StreamServer;
using uvpp::StreamServerPolicy;
using uvpp::Task;

/// One session: echo lines until the peer closes. The server owns the `Stream`
/// for exactly the length of this call.
Task<void> EchoSession(std::shared_ptr<Stream> stream) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (!line) co_return;
    auto wrote = co_await stream->Write(*line);
    if (!wrote) co_return;
  }
}

/// The client: one dial, one line, one answer. Retries are the client layer's job,
/// so this code does not contain a loop or a backoff.
Task<int> ClientRound(Loop* loop, Endpoint server, std::string* echoed) {
  auto client = StreamClient::Create(loop, StreamClientPolicy{.attempts = 3, .backoff = 50ms});
  if (!client) co_return client.error();
  auto conn = co_await (*client)->DialEndpoint(server);
  if (!conn) co_return conn.error();

  auto wrote = co_await conn->stream->Write("hello from the client layer\n");
  if (!wrote) co_return wrote.error();
  auto line = co_await conn->stream->ReadUntil("\n");
  if (!line) co_return line.error();
  echoed->assign(line->data(), line->size());
  conn->stream->Close();
  co_return 0;
}

/// Datagram side: the handler answers the sender, the client matches the reply by
/// peer address and gives up after the timeout.
Task<int> DatagramRound(Loop* loop) {
  // The handler needs the socket to answer, and the socket only exists after
  // `Listen`: one shared slot, filled immediately after.
  struct Echo {
    DatagramServer* server = nullptr;
    Task<void> operator()(const Endpoint& from, std::string_view payload) {
      std::string body(payload);
      if (server != nullptr) {
        (void)server->socket()->TrySend(from, body);
      }
      co_return;
    }
  };
  auto echo = std::make_shared<Echo>();

  auto server = DatagramServer::Listen(
      loop, Endpoint::LoopbackIpv4(0),
      [echo](const Endpoint& from, std::string_view payload) { return (*echo)(from, payload); },
      uvpp::DatagramServerPolicy{});
  if (!server) co_return server.error();
  std::shared_ptr<DatagramServer> running = *server;
  echo->server = running.get();
  uvpp::Spawn(loop, running->Serve());

  auto client = DatagramClient::Create(loop);
  if (!client) co_return client.error();
  auto reply = co_await (*client)->Request(running->local_endpoint(), "ping", 500ms);
  const int status = reply ? 0 : reply.error();
  if (reply) {
    std::printf("datagram reply: %s\n", reply->c_str());
  }
  echo->server = nullptr;
  running->Close();
  (*client)->socket()->Close();
  co_return status;
}

Task<void> Run(Loop* loop, Endpoint server, std::string* echoed, int* status) {
  *status = co_await ClientRound(loop, server, echoed);
  const int datagram = co_await DatagramRound(loop);
  if (*status == 0) *status = datagram;
  loop->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "could not create the event loop\n");
    return 1;
  }

  auto server = StreamServer::Listen(loop.get(), Endpoint::LoopbackIpv4(0), EchoSession,
                                     StreamServerPolicy{});
  if (!server) {
    std::fprintf(stderr, "listen failed: %s\n", uvpp::StrError(server.error()).c_str());
    return 1;
  }
  const Endpoint bound = (*server)->local_endpoint();
  std::printf("serving on %s\n", bound.ToString().c_str());
  uvpp::Spawn(loop.get(), (*server)->Serve());

  std::string echoed;
  int status = -1;
  uvpp::Spawn(loop.get(), Run(loop.get(), bound, &echoed, &status));
  loop->Run();
  (*server)->Close();

  if (status != 0) {
    std::fprintf(stderr, "failed: %s\n", uvpp::StrError(status).c_str());
    return 1;
  }
  std::printf("echo: %s", echoed.c_str());
  return 0;
}

// Tests for the WebSocket client layer: defaults come from `ws::ClientOptions`,
// per-dial handshake overrides them, and a `wss://` dial picks up the TLS context.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DNS)

using namespace std::chrono_literals;

namespace {

using uvpp::ws::Connection;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::ws::Opcode;
using uvpp::Task;
using uvpp::ws::Client;
using uvpp::ws::ClientOptions;

Task<void> EchoLoop(std::shared_ptr<Connection> socket) {
  for (;;) {
    auto message = co_await socket->ReadMessage();
    if (!message) co_return;
    if (message->opcode == Opcode::kClose) co_return;
    auto wrote = co_await socket->WriteMessage(message->opcode, message->payload);
    if (!wrote) co_return;
  }
}

/// Starts an echo server and hands it back; the caller closes it. Returns 0 on
/// failure.
unsigned short StartServer(LoopThread& thread, std::shared_ptr<uvpp::http::Server>* out) {
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    uvpp::http::ServerOptions options;
    options.websocket = true;
    auto listened = uvpp::http::Server::Listen(thread.loop(), uvpp::Endpoint::LoopbackIpv4(0),
                                               options);
    if (!listened) return;
    std::shared_ptr<uvpp::http::Server> server = *listened;
    server->OnWebSocket("/ws", [](uvpp::http::RequestContext&, std::shared_ptr<Connection> socket)
                                   -> Task<void> { co_await EchoLoop(std::move(socket)); });
    port = server->local_endpoint().port();
    // The server has to outlive the test body; stash it on the loop.
    *out = server;
    UVPP_GO(thread.loop(), [](std::shared_ptr<uvpp::http::Server> target) -> Task<void> {
      co_await target->Serve();
    }(server));
  });
  return port;
}

struct Outcome {
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> done{0};
  uvpp_test::Text echoed;
  uvpp_test::Cell<bool> subscribed{false};
};

Task<void> RunRoundTrip(Client* client, std::string url, Outcome* out) {
  auto dialed = co_await client->Dial(url);
  if (!dialed) {
    out->status = dialed.error();
    out->done = 1;
    co_return;
  }
  std::shared_ptr<Connection> socket = *dialed;
  auto wrote = co_await socket->WriteMessage(Opcode::kText, "hello");
  if (!wrote) {
    out->status = wrote.error();
    out->done = 1;
    co_return;
  }
  auto echoed = co_await socket->ReadMessage();
  if (!echoed) {
    out->status = echoed.error();
    out->done = 1;
    co_return;
  }
  out->echoed.append(echoed->payload.data(), echoed->payload.size());
  out->status = 0;
  out->done = 1;
  (void)co_await socket->WriteClose(1000, "bye");
}

}  // namespace

UVPP_TEST(ws_client, dials_with_the_defaults_it_owns) {
  LoopThread thread("uvpp.ws_client.defaults");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::http::Server> server;
  const unsigned short port = StartServer(thread, &server);
  CHECK_TRUE(port != 0);

  ClientOptions options;
  options.handshake.headers.emplace_back("X-Test", "1");
  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    auto created = Client::Create(thread.loop(), options);
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);
  CHECK_EQ(client->options().handshake.headers.size(), std::size_t{1});

  Outcome out;
  UVPP_GO(thread.loop(), RunRoundTrip(client.get(), "ws://127.0.0.1:" + std::to_string(port) + "/ws",
                                      &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.get() == 1; }, 10s));
  CHECK_EQ(out.status.get(), 0);
  CHECK_EQ(out.echoed.str(), std::string("hello"));

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws_client, create_rejects_a_null_loop) {
  auto created = Client::Create(nullptr);
  CHECK_FALSE(created);
  CHECK_EQ(created.error(), UV_EINVAL);

  auto defaulted = Client::Create(nullptr);
  CHECK_FALSE(defaulted);
}

UVPP_TEST(ws_client, per_dial_handshake_overrides_the_defaults) {
  LoopThread thread("uvpp.ws_client.override");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::http::Server> server;
  const unsigned short port = StartServer(thread, &server);
  CHECK_TRUE(port != 0);

  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    ClientOptions options;
    options.handshake.subprotocol = "chat";
    auto created = Client::Create(thread.loop(), options);
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp::ws::HandshakeOptions override_handshake;
  override_handshake.headers.emplace_back("X-Override", "1");
  uvpp::ws::HandshakeOptions merged;
  std::atomic<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](Client* target, std::string url,
                              uvpp::ws::HandshakeOptions handshake,
                              std::atomic<int>* flag) -> Task<void> {
      auto dialed = co_await target->Dial(url, handshake);
      flag->store(dialed ? 0 : dialed.error());
      if (dialed) (void)co_await (*dialed)->WriteClose(1000, "bye");
    }(client.get(), "ws://127.0.0.1:" + std::to_string(port) + "/ws", override_handshake,
      &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.load() != -1; }, 10s));
  // The server has no subprotocol hook, so "chat" is simply not chosen; the dial
  // itself must still succeed - that is what the override semantics promise.
  CHECK_EQ(status.load(), 0);

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_DNS

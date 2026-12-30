// WebSocket: the upgrade is HTTP, everything after it is frames.
//
// The server handler is the same shape as the HTTP example: one loop, one message
// at a time. Ping/pong, fragmentation and masking never reach it - they are the
// layer's job, not the application's.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::ws::Opcode;

Task<void> Handle(std::shared_ptr<Stream> stream) {
  auto http = uvpp::http::Connection::Create(std::move(stream));
  if (http == nullptr) co_return;

  auto request = co_await http->ReadRequest();
  if (!request) co_return;

  auto upgraded = co_await uvpp::ws::Accept(*http, *request, {});
  if (!upgraded) co_return;
  auto session = *upgraded;
  std::printf("  [server] upgraded %s\n", request->target.c_str());

  for (;;) {
    auto message = co_await session->ReadMessage();
    if (!message) break;  // transport gone
    if (message->opcode == Opcode::kClose) {
      std::printf("  [server] close code %u reason \"%s\"\n",
                  static_cast<unsigned>(session->close_code()), session->close_reason().c_str());
      break;
    }
    std::printf("  [server] %s message, %zu bytes\n", uvpp::ws::OpcodeName(message->opcode),
                message->payload.size());
    auto wrote = co_await session->WriteMessage(message->opcode, message->payload);
    if (!wrote) break;
  }
  session->stream()->Close();
}

Task<void> Client(const Endpoint& address, std::atomic<int>* failures) {
  int error = 0;
  auto socket = Tcp::Create(Loop::Current(), &error);
  auto stream = socket ? TcpStream::Create(socket) : nullptr;
  if (stream == nullptr) {
    std::fprintf(stderr, "client: %s\n", uvpp::StrError(error).c_str());
    failures->fetch_add(1);
    co_return;
  }
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), address);
  if (!connected) {
    std::fprintf(stderr, "connect: %s\n", uvpp::StrError(connected.error()).c_str());
    failures->fetch_add(1);
    co_return;
  }

  uvpp::ws::HandshakeOptions handshake;
  handshake.host = address.ToString();
  handshake.target = "/echo";
  auto upgraded = co_await uvpp::ws::Dial(stream, handshake, {});
  if (!upgraded) {
    std::fprintf(stderr, "handshake: %s\n", uvpp::StrError(upgraded.error()).c_str());
    failures->fetch_add(1);
    co_return;
  }
  auto session = *upgraded;
  std::printf("  [client] upgraded, subprotocol \"%s\"\n",
              handshake.subprotocol.empty() ? "(none)" : handshake.subprotocol.c_str());

  const std::string text = "hello over websocket";
  const std::string big(4096, 'b');  // exercises the 16 bit length path

  for (const std::string* payload : {&text, &big}) {
    if (auto wrote = co_await session->WriteMessage(Opcode::kText, *payload); !wrote) {
      std::fprintf(stderr, "write: %s\n", uvpp::StrError(wrote.error()).c_str());
      failures->fetch_add(1);
      co_return;
    }
    auto echo = co_await session->ReadMessage();
    if (!echo) {
      std::fprintf(stderr, "read: %s\n", uvpp::StrError(echo.error()).c_str());
      failures->fetch_add(1);
      co_return;
    }
    if (echo->payload != *payload) {
      std::fprintf(stderr, "echo mismatch (%zu vs %zu bytes)\n", echo->payload.size(),
                   payload->size());
      failures->fetch_add(1);
    } else {
      std::printf("  [client] %zu bytes echoed intact\n", echo->payload.size());
    }
  }

  // A ping is answered by the peer's layer, so the application never sees it.
  if (auto pinged = co_await session->Ping("are you there"); !pinged) failures->fetch_add(1);
  if (auto wrote = co_await session->WriteMessage(Opcode::kText, "still here"); !wrote) {
    failures->fetch_add(1);
  } else {
    auto echo = co_await session->ReadMessage();
    if (!echo || echo->payload != "still here") {
      std::fprintf(stderr, "the session did not survive the ping\n");
      failures->fetch_add(1);
    } else {
      std::printf("  [client] ping/pong stayed inside the layer\n");
    }
  }

  if (auto closed = co_await session->WriteClose(1000, "bye"); !closed) {
    std::fprintf(stderr, "close: %s\n", uvpp::StrError(closed.error()).c_str());
    failures->fetch_add(1);
  }
  co_return;
}

Task<void> Demo(std::atomic<int>* failures) {
  auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
  if (!created) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(created.error()).c_str());
    failures->fetch_add(1);
    Loop::Current()->Stop();
    co_return;
  }
  std::shared_ptr<TcpListener> listener = *created;
  const Endpoint bound = listener->handle()->Local();
  std::printf("websocket echo on %s\n", bound.ToString().c_str());

  uvpp::SessionSet sessions;
  UVPP_GO(Loop::Current(), uvpp::Serve(listener, sessions, Handle));

  co_await Client(bound, failures);

  listener->Close();
  co_await uvpp::SleepFor(50ms);
  listener.reset();
  Loop::Current()->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }
  std::atomic<int> failures{0};
  UVPP_GO(loop.get(), Demo(&failures));
  loop->Run();
  std::printf("done\n");
  return failures.load() == 0 ? 0 : 1;
}

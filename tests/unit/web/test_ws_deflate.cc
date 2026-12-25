// Tests for `permessage-deflate` (RFC 7692): the frame-layer contract (RSV1 only
// when negotiated, and only on the first frame of a data message), the codec round
// trip, the handshake negotiation over a real socket, and the decompression bound.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <uv.h>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

#if defined(UVPP_HAS_ZLIB)

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Task;
using uvpp::ws::Connection;
using uvpp::ws::HandshakeOptions;
using uvpp::ws::Opcode;
using uvpp::ws::Options;

/// Compressible text of exactly |size| bytes.
std::string CompressibleText(std::size_t size) {
  std::string text;
  text.reserve(size + 32);
  while (text.size() < size) text += "uvpp permessage-deflate payload line\n";
  text.resize(size);
  return text;
}

/// Incompressible bytes: deflate must lose on these and the frame must go out
/// without RSV1.
std::string IncompressibleBinary(std::size_t size) {
  std::string bytes(size, '\0');
  unsigned int state = 0x9e3779b9u;
  for (std::size_t i = 0; i < size; ++i) {
    state = state * 1103515245u + 12345u;
    bytes[i] = static_cast<char>((state >> 16) & 0xff);
  }
  return bytes;
}

Options DeflateOptionsOn() {
  Options options;
  options.deflate.enabled = true;
  options.deflate.min_bytes = 64;
  return options;
}

// --- frame layer over a mock wire -------------------------------------------

struct EchoOutcome {
  std::atomic<int> done{0};
  int error = 0;
  std::string body;
};

Task<void> EchoOnce(std::shared_ptr<Connection> sender, Opcode opcode, std::string payload,
                    std::shared_ptr<Connection> receiver, EchoOutcome* out) {
  auto wrote = co_await sender->WriteMessage(opcode, payload);
  if (!wrote) {
    out->error = wrote.error();
    out->done.store(1);
    co_return;
  }
  auto read = co_await receiver->ReadMessage();
  if (!read) {
    out->error = read.error();
    out->done.store(1);
    co_return;
  }
  out->body = read->payload;
  out->done.store(1);
}

UVPP_TEST(ws_deflate, frame_layer_round_trips_both_directions) {
  LoopThread thread("uvpp.ws.deflate.frames");
  CHECK_EQ(thread.Start(), 0);

  if (!uvpp::ws::DeflateAvailable()) {
    thread.Stop();
    thread.Join();
    return;  // a build without zlib cannot negotiate the extension at all
  }

  auto wire = MockStream::CreatePair(thread.loop());
  std::shared_ptr<Connection> client =
      Connection::Create(wire.client, true, DeflateOptionsOn());
  std::shared_ptr<Connection> server =
      Connection::Create(wire.server, false, DeflateOptionsOn());
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(server != nullptr);
  CHECK_TRUE(client->deflate_active());
  CHECK_TRUE(server->deflate_active());

  // 256 KiB of repetitive text: the wire must be a small fraction of it.
  const std::string text = CompressibleText(256 * 1024);
  EchoOutcome echoed;
  UVPP_GO(thread.loop(), EchoOnce(client, Opcode::kText, text, server, &echoed));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return echoed.done.load() == 1; }, 10s));
  CHECK_EQ(echoed.error, 0);
  CHECK_EQ(echoed.body, text);
  const std::string on_the_wire = wire.client->written();
  CHECK_TRUE(on_the_wire.size() < text.size() / 4);
  // First byte carries FIN + RSV1 + opcode 1: 0x80 | 0x40 | 0x01.
  CHECK_TRUE(!on_the_wire.empty());
  CHECK_EQ(static_cast<unsigned char>(on_the_wire[0]), 0xC1);

  // Incompressible: RSV1 must be clear and the payload must arrive unchanged.
  const std::string noise = IncompressibleBinary(8 * 1024);
  EchoOutcome plain;
  UVPP_GO(thread.loop(), EchoOnce(client, Opcode::kBinary, noise, server, &plain));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return plain.done.load() == 1; }, 10s));
  CHECK_EQ(plain.error, 0);
  CHECK_EQ(plain.body, noise);
  const std::string second = wire.client->written().substr(on_the_wire.size());
  CHECK_TRUE(!second.empty());
  CHECK_EQ(static_cast<unsigned char>(second[0]) & 0x40, 0);  // no RSV1: it did not pay off

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws_deflate, rsv1_without_negotiation_is_a_protocol_error) {
  LoopThread thread("uvpp.ws.deflate.rsv1");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  std::shared_ptr<Connection> sender =
      Connection::Create(wire.client, true, DeflateOptionsOn());
  Options plain_options;  // extension not negotiated on this side
  std::shared_ptr<Connection> receiver =
      Connection::Create(wire.server, false, plain_options);
  CHECK_TRUE(sender != nullptr);
  CHECK_TRUE(receiver != nullptr);
  CHECK_TRUE(sender->deflate_active());
  CHECK_FALSE(receiver->deflate_active());

  EchoOutcome out;
  UVPP_GO(thread.loop(), EchoOnce(sender, Opcode::kText, CompressibleText(4096), receiver, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));
  CHECK_TRUE(receiver->closed());

  // The receiver answered the offending frame with close 1002, which the sender
  // must see as a close message (that is the whole point of failing loudly).
  struct CloseOutcome {
    std::atomic<int> done{0};
    std::uint16_t code = 0;
  } close;
  auto read_close = [](std::shared_ptr<Connection> socket, CloseOutcome* result) -> Task<void> {
    auto message = co_await socket->ReadMessage();
    if (message && message->payload.size() >= 2) {
      result->code = static_cast<std::uint16_t>(
          (static_cast<unsigned char>(message->payload[0]) << 8) |
          static_cast<unsigned char>(message->payload[1]));
    }
    result->done.store(1);
  };
  UVPP_GO(thread.loop(), read_close(sender, &close));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return close.done.load() == 1; }, 10s));
  CHECK_EQ(close.code, std::uint16_t{1002});

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws_deflate, an_inflated_message_is_still_bounded_by_max_message_bytes) {
  LoopThread thread("uvpp.ws.deflate.bomb");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  std::shared_ptr<Connection> sender =
      Connection::Create(wire.client, true, DeflateOptionsOn());
  Options capped;
  capped.deflate.enabled = true;
  capped.deflate.min_bytes = 64;
  capped.max_message_bytes = 16 * 1024;  // the wire frame fits; the decoded message does not
  std::shared_ptr<Connection> receiver = Connection::Create(wire.server, false, capped);
  CHECK_TRUE(sender != nullptr);
  CHECK_TRUE(receiver != nullptr);

  EchoOutcome out;
  // 1 MiB of text deflates to a few KB, so this passes the wire-size check and has
  // to be stopped by the decoded-size check instead.
  UVPP_GO(thread.loop(), EchoOnce(sender, Opcode::kText, CompressibleText(1024 * 1024), receiver, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, static_cast<int>(UV_EMSGSIZE));
  CHECK_TRUE(receiver->closed());

  thread.Stop();
  thread.Join();
}

// --- handshake over a real socket --------------------------------------------

#if defined(UVPP_HAS_DNS)

Task<void> RunServer(std::shared_ptr<uvpp::http::Server> server) { co_await server->Serve(); }

Task<void> RunClient(Loop* loop, unsigned short port, bool client_deflate, EchoOutcome* out,
                     bool* saw_deflate) {
  // `DialUrl` parses the URL itself, so the scheme has to be ws:// or wss://.
  std::string url = "ws://127.0.0.1:" + std::to_string(port) + "/ws";
  // Named, not `{}` inline: see the GCC 11 coroutine note in include/uvpp/core/coro_io.h.
  HandshakeOptions handshake;
  Options options;
  options.deflate.enabled = client_deflate;
  options.deflate.min_bytes = 64;
  auto dialed = co_await uvpp::ws::DialUrl(loop, url, handshake, nullptr, options);
  if (!dialed) {
    out->error = dialed.error();
    out->done.store(1);
    co_return;
  }
  std::shared_ptr<Connection> socket = *dialed;
  *saw_deflate = socket->deflate_active();

  const std::string text = CompressibleText(192 * 1024);
  auto wrote = co_await socket->WriteMessage(Opcode::kText, text);
  if (!wrote) {
    out->error = wrote.error();
    out->done.store(1);
    co_return;
  }
  auto echoed = co_await socket->ReadMessage();
  if (!echoed) {
    out->error = echoed.error();
    out->done.store(1);
    co_return;
  }
  out->body = echoed->payload;
  out->done.store(1);
  auto closed = co_await socket->WriteClose(1000, "done");
  (void)closed;
}

void StartServer(LoopThread& thread, bool server_deflate, std::shared_ptr<uvpp::http::Server>* out) {
  thread.RunInLoopSync([&]() {
    uvpp::http::ServerOptions options;
    options.websocket = true;
    options.websocket_options.deflate.enabled = server_deflate;
    options.websocket_options.deflate.min_bytes = 64;
    auto listened = uvpp::http::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0),
                                               std::move(options));
    if (!listened) return;
    std::shared_ptr<uvpp::http::Server> server = *listened;
    server->OnWebSocket("/ws", [](uvpp::http::RequestContext& ctx,
                                  std::shared_ptr<Connection> socket) -> Task<void> {
      (void)ctx;
      for (;;) {
        auto message = co_await socket->ReadMessage();
        if (!message) co_return;
        if (message->opcode == Opcode::kClose) co_return;
        auto wrote = co_await socket->WriteMessage(message->opcode, message->payload);
        if (!wrote) co_return;
      }
    });
    UVPP_GO(thread.loop(), RunServer(server));
    *out = server;
  });
}

UVPP_TEST(ws_deflate, handshake_negotiates_the_extension) {
  if (!uvpp::ws::DeflateAvailable()) return;

  LoopThread thread("uvpp.ws.deflate.e2e");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::http::Server> server;
  StartServer(thread, true, &server);
  CHECK_TRUE(server != nullptr);
  const unsigned short port = server->local_endpoint().port();

  EchoOutcome out;
  bool saw_deflate = false;
  UVPP_GO(thread.loop(), RunClient(thread.loop(), port, true, &out, &saw_deflate));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_TRUE(saw_deflate);
  CHECK_EQ(out.body, CompressibleText(192 * 1024));

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws_deflate, a_peer_that_did_not_ask_gets_plain_frames) {
  LoopThread thread("uvpp.ws.deflate.off");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::http::Server> server;
  StartServer(thread, false, &server);  // server offers nothing
  CHECK_TRUE(server != nullptr);
  const unsigned short port = server->local_endpoint().port();

  EchoOutcome out;
  bool saw_deflate = true;
  UVPP_GO(thread.loop(), RunClient(thread.loop(), port, true, &out, &saw_deflate));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_FALSE(saw_deflate);  // asked for it, did not get it, kept talking anyway
  CHECK_EQ(out.body, CompressibleText(192 * 1024));

  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_DNS

#else

// Without zlib there is no codec to test, and `DeflateAvailable()` is the API that
// says so - the HTTP/WS layers themselves are covered by their own suites.
UVPP_TEST(ws_deflate, a_build_without_zlib_reports_the_extension_as_unavailable) {
  CHECK_FALSE(uvpp::ws::DeflateAvailable());
}

#endif  // UVPP_HAS_ZLIB

}  // namespace

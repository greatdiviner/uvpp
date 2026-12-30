// Tests for the WebSocket layer: the RFC 6455 handshake, the frame codec, masking
// direction, fragmentation, control frames and the close handshake - byte-exact
// through MockStream, plus one echo over a real socket.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::SessionSet;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::http::Connection;
using uvpp::ws::Opcode;

constexpr std::uint8_t kMaskKey[4] = {0x11, 0x22, 0x33, 0x44};

struct Outcome {
  std::atomic<int> done{0};
  int error = 0;
  std::string text;
  std::string extra;
  std::size_t count = 0;
  std::uint16_t code = 0;
  bool flag = false;
  bool closed = false;
};

/// A frame exactly as it would arrive: masked unless |mask| is false.
std::string Frame(Opcode opcode, std::string_view payload, bool fin = true, bool mask = true) {
  std::string out;
  out.push_back(static_cast<char>((fin ? 0x80 : 0x00) | static_cast<std::uint8_t>(opcode)));
  const auto mask_bit = static_cast<std::uint8_t>(mask ? 0x80 : 0x00);
  if (payload.size() < 126) {
    out.push_back(static_cast<char>(mask_bit | static_cast<std::uint8_t>(payload.size())));
  } else {
    out.push_back(static_cast<char>(mask_bit | 126));
    out.push_back(static_cast<char>((payload.size() >> 8) & 0xff));
    out.push_back(static_cast<char>(payload.size() & 0xff));
  }
  if (mask) {
    out.append(reinterpret_cast<const char*>(kMaskKey), 4);
    for (std::size_t i = 0; i < payload.size(); ++i) {
      out.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^ kMaskKey[i % 4]));
    }
  } else {
    out.append(payload);
  }
  return out;
}

std::shared_ptr<uvpp::ws::Connection> ServerConnection(std::shared_ptr<MockStream> stream,
                                                       std::string leftover,
                                                       uvpp::ws::Options options = {}) {
  return uvpp::ws::Connection::Create(std::static_pointer_cast<Stream>(std::move(stream)), false,
                                     options, std::move(leftover));
}

Task<void> ReadOneMessage(uvpp::ws::Connection* connection, Outcome* out) {
  auto message = co_await connection->ReadMessage();
  if (!message) {
    out->error = message.error();
    out->closed = connection->closed();
    out->done.store(1);
    co_return;
  }
  out->text = message->payload;
  out->flag = message->opcode == Opcode::kClose;
  out->code = connection->close_code();
  out->closed = connection->closed();
  out->done.store(1);
}

Task<void> ReadTwoMessages(uvpp::ws::Connection* connection, Outcome* out) {
  auto first = co_await connection->ReadMessage();
  if (!first) {
    out->error = first.error();
    out->done.store(1);
    co_return;
  }
  out->text = first->payload;
  auto second = co_await connection->ReadMessage();
  if (!second) {
    out->error = second.error();
    out->done.store(1);
    co_return;
  }
  out->extra = second->payload;
  out->done.store(1);
}

Task<void> AcceptOnly(Connection* http_connection, Outcome* out) {
  auto request = co_await http_connection->ReadRequest();
  if (!request) {
    out->error = request.error();
    out->done.store(1);
    co_return;
  }
  auto upgraded = co_await uvpp::ws::Accept(*http_connection, *request, {});
  out->error = upgraded ? 0 : upgraded.error();
  out->done.store(1);
}

Task<void> CloseThenWrite(uvpp::ws::Connection* session, Outcome* out) {
  auto closed = co_await session->WriteClose(1000, "bye");
  if (!closed) {
    out->error = closed.error();
    out->done.store(1);
    co_return;
  }
  auto wrote = co_await session->WriteMessage(Opcode::kText, "late");
  out->error = wrote ? 0 : wrote.error();
  out->done.store(1);
}

Task<void> WriteOne(uvpp::ws::Connection* connection, Opcode opcode, std::string payload,
                    Outcome* out) {
  auto wrote = co_await connection->WriteMessage(opcode, payload);
  out->error = wrote ? 0 : wrote.error();
  out->done.store(1);
}

Task<void> AcceptWithOptions(Connection* http_connection, uvpp::ws::Options options,
                             Outcome* out) {
  auto request = co_await http_connection->ReadRequest();
  if (!request) {
    out->error = request.error();
    out->done.store(1);
    co_return;
  }
  auto upgraded = co_await uvpp::ws::Accept(*http_connection, *request, options);
  out->error = upgraded ? 0 : upgraded.error();
  out->done.store(1);
}

Task<void> ReadThenFail(uvpp::ws::Connection* connection, Outcome* out) {
  auto first = co_await connection->ReadMessage();
  if (!first) {
    out->error = first.error();
    out->done.store(1);
    co_return;
  }
  out->text = first->payload;
  auto second = co_await connection->ReadMessage();
  out->error = second ? 0 : second.error();
  out->done.store(1);
}

Task<void> DialOnly(std::shared_ptr<Stream> stream, Outcome* out) {
  uvpp::ws::HandshakeOptions handshake;
  handshake.host = "example.com";
  auto upgraded = co_await uvpp::ws::Dial(std::move(stream), handshake, {});
  out->error = upgraded ? 0 : upgraded.error();
  out->done.store(1);
}

Task<void> DialEchoAndClose(std::shared_ptr<Stream> stream, Outcome* out) {
  uvpp::ws::HandshakeOptions handshake;
  handshake.host = "example.com";
  handshake.target = "/echo";
  auto upgraded = co_await uvpp::ws::Dial(std::move(stream), handshake, {});
  if (!upgraded) {
    out->error = upgraded.error();
    out->done.store(1);
    co_return;
  }
  auto connection = *upgraded;
  auto wrote = co_await connection->WriteMessage(Opcode::kText, "ping");
  if (!wrote) {
    out->error = wrote.error();
    out->done.store(1);
    co_return;
  }
  auto echo = co_await connection->ReadMessage();
  if (!echo) {
    out->error = echo.error();
    out->done.store(1);
    co_return;
  }
  out->text = echo->payload;
  auto closed = co_await connection->WriteClose(1000, "done");
  out->error = closed ? 0 : closed.error();
  out->done.store(1);
}

Task<void> SendTwoMessages(uvpp::ws::Connection* connection, Outcome* out) {
  auto first = co_await connection->WriteMessage(Opcode::kText, "hello");
  if (!first) {
    out->error = first.error();
    out->done.store(1);
    co_return;
  }
  auto second = co_await connection->WriteMessage(Opcode::kBinary, std::string("\x00\x01\x02", 3));
  if (!second) {
    out->error = second.error();
    out->done.store(1);
    co_return;
  }
  out->done.store(1);
}

Task<void> HandshakeAndEcho(std::shared_ptr<Stream> stream, Outcome* out) {
  auto http_connection = Connection::Create(std::move(stream));
  if (http_connection == nullptr) {
    out->error = UV_EINVAL;
    out->done.store(1);
    co_return;
  }
  auto request = co_await http_connection->ReadRequest();
  if (!request) {
    out->error = request.error();
    out->done.store(1);
    co_return;
  }
  auto upgraded = co_await uvpp::ws::Accept(*http_connection, *request, {});
  if (!upgraded) {
    out->error = upgraded.error();
    out->done.store(1);
    co_return;
  }
  auto connection = *upgraded;
  for (;;) {
    auto message = co_await connection->ReadMessage();
    if (!message) break;
    if (message->opcode == Opcode::kClose) break;
    out->text += message->payload;
    auto wrote = co_await connection->WriteMessage(message->opcode, message->payload);
    if (!wrote) break;
  }
  connection->stream()->Close();
  out->error = 0;
  out->done.store(1);
}

Task<void> ServeWsEcho(std::shared_ptr<Stream> stream) {
  static Outcome ignored;
  return HandshakeAndEcho(std::move(stream), &ignored);
}

Task<void> DialThenEcho(unsigned short port, std::string payload, Outcome* out) {
  int error = 0;
  auto socket = Tcp::Create(Loop::Current(), &error);
  if (!socket) {
    out->error = error != 0 ? error : UV_EINVAL;
    out->done.store(1);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), Endpoint::LoopbackIpv4(port));
  if (!connected) {
    out->error = connected.error();
    out->done.store(1);
    co_return;
  }

  uvpp::ws::HandshakeOptions handshake;
  handshake.host = "127.0.0.1:" + std::to_string(port);
  handshake.target = "/echo";
  auto upgraded = co_await uvpp::ws::Dial(stream, handshake, {});
  if (!upgraded) {
    out->error = upgraded.error();
    out->done.store(1);
    co_return;
  }
  auto connection = *upgraded;

  const std::string first = payload;
  const std::string second(300, 'q');  // forces the 16 bit length path
  for (const std::string* message : {&first, &second}) {
    auto wrote = co_await connection->WriteMessage(Opcode::kText, *message);
    if (!wrote) {
      out->error = wrote.error();
      out->done.store(1);
      co_return;
    }
    auto echo = co_await connection->ReadMessage();
    if (!echo) {
      out->error = echo.error();
      out->done.store(1);
      co_return;
    }
    if (echo->payload != *message) {
      out->error = UV_EIO;
      out->done.store(1);
      co_return;
    }
    out->text += echo->payload;
  }
  auto closed = co_await connection->WriteClose(1000, "done");
  out->error = closed ? 0 : closed.error();
  out->done.store(1);
}

// --- handshake primitives ------------------------------------------------------------

UVPP_TEST(ws, accept_key_matches_the_rfc_vector) {
  CHECK_EQ(uvpp::ws::AcceptKey("dGhlIHNhbXBsZSBub25jZQ=="),
           std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
  CHECK_EQ(uvpp::ws::AcceptKey("x3JJHMbDL1EzLkh9GBhXDw=="),
           std::string("HSmrc0sMlYUkAGmm5OPpG2HaGWk="));
}

UVPP_TEST(ws, client_keys_are_validated) {
  CHECK_TRUE(uvpp::ws::ValidateClientKey("dGhlIHNhbXBsZSBub25jZQ=="));
  CHECK_FALSE(uvpp::ws::ValidateClientKey("short"));                     // not a multiple of 4
  CHECK_FALSE(uvpp::ws::ValidateClientKey("dGhlIHNhbXBsZSBub25jZQ"));     // 23 characters
  CHECK_FALSE(uvpp::ws::ValidateClientKey("AAAAAAAAAAAA"));               // 9 bytes, not 16
  CHECK_FALSE(uvpp::ws::ValidateClientKey("dGhlIHNhbXBsZSBub25j=ZQ=="));  // '=' inside
}

UVPP_TEST(ws, server_writes_a_101_with_the_accept_key) {
  LoopThread thread("uvpp.ws.upgrade");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "GET /echo HTTP/1.1\r\n"
      "Host: example.com\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "\r\n");
  auto http_connection = Connection::Create(std::static_pointer_cast<Stream>(stream));

  Outcome out;
  UVPP_GO(thread.loop(), AcceptOnly(http_connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);

  const std::string& written = stream->written();
  CHECK_TRUE(written.rfind("HTTP/1.1 101 Switching Protocols\r\n", 0) == 0);
  CHECK_TRUE(written.find("Upgrade: websocket\r\n") != std::string::npos);
  CHECK_TRUE(written.find("Connection: Upgrade\r\n") != std::string::npos);
  CHECK_TRUE(written.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n") !=
             std::string::npos);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, a_non_upgrade_request_is_refused_with_400) {
  LoopThread thread("uvpp.ws.refuse");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed("GET /echo HTTP/1.1\r\nHost: example.com\r\n\r\n");
  auto http_connection = Connection::Create(std::static_pointer_cast<Stream>(stream));

  Outcome out;
  UVPP_GO(thread.loop(), AcceptOnly(http_connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));
  CHECK_TRUE(stream->written().rfind("HTTP/1.1 400 Bad Request\r\n", 0) == 0);

  thread.Stop();
  thread.Join();
}

// --- frame codec ---------------------------------------------------------------------

UVPP_TEST(ws, a_masked_text_frame_is_delivered_unmasked) {
  LoopThread thread("uvpp.ws.frame");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = ServerConnection(stream, Frame(Opcode::kText, "hello"));

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("hello"));
  CHECK_FALSE(out.flag);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, masked_payloads_of_every_size_class_are_unmasked_exactly) {
  // The unmasker switches implementations by length - a byte tail, an 8-byte
  // loop, a 16-byte and a 32-byte vector body, then a tail again - so every
  // boundary has to be covered: off-by-one in any of them shows up as a wrong
  // byte at that offset. 63/64/65 straddle the wide-path threshold, 127/128/129
  // the length encoding, and the large sizes exercise the 8/16/32 remainders.
  const std::size_t sizes[] = {1, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 65, 126, 127, 128,
                               129, 1000, 4095, 4096, 4097, 65535};
  for (const std::size_t size : sizes) {
    LoopThread thread("uvpp.ws.unmask.sizes");
    CHECK_EQ(thread.Start(), 0);

    std::string payload(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
      payload[i] = static_cast<char>((i * 37u + 11u) & 0xff);
    }
    auto stream = MockStream::Create(thread.loop());
    // Binary frames: the payload below is deliberately not valid UTF-8, and text
    // frames are rejected on that basis - which would hide an unmask bug.
    auto connection = ServerConnection(stream, Frame(Opcode::kBinary, payload));

    Outcome out;
    UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
    CHECK_EQ(out.error, 0);
    CHECK_TRUE(out.text == payload);

    thread.Stop();
    thread.Join();
  }
}

UVPP_TEST(ws, fragmented_text_is_reassembled) {
  LoopThread thread("uvpp.ws.fragment");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  std::string bytes = Frame(Opcode::kText, "he", false);
  bytes += Frame(Opcode::kPing, "", true);  // a control frame may interleave
  bytes += Frame(Opcode::kContinuation, "ll", false);
  bytes += Frame(Opcode::kContinuation, "o", true);
  auto connection = ServerConnection(stream, bytes);

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("hello"));
  // The interleaved ping was answered.
  CHECK_TRUE(stream->written().size() == 2);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, ping_is_answered_and_absorbed) {
  LoopThread thread("uvpp.ws.ping");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  std::string bytes = Frame(Opcode::kPing, "beat");
  bytes += Frame(Opcode::kText, "next");
  auto connection = ServerConnection(stream, bytes);

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("next"));

  const std::string& written = stream->written();
  CHECK_EQ(written.size(), std::size_t{2 + 4});
  CHECK_EQ(static_cast<unsigned char>(written[0]), 0x8A);  // FIN + pong, unmasked
  CHECK_EQ(static_cast<unsigned char>(written[1]), 0x04);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, an_unmasked_client_frame_is_a_protocol_error) {
  LoopThread thread("uvpp.ws.unmasked");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = ServerConnection(stream, Frame(Opcode::kText, "sneaky", true, false));

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));
  // The peer was told why: an unmasked close frame carrying code 1002.
  const std::string& written = stream->written();
  CHECK_EQ(written.size(), std::size_t{4});
  CHECK_EQ(static_cast<unsigned char>(written[0]), 0x88);
  CHECK_EQ(static_cast<unsigned char>(written[1]), 0x02);
  CHECK_EQ(static_cast<unsigned char>(written[2]), 0x03);
  CHECK_EQ(static_cast<unsigned char>(written[3]), 0xEA);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, a_fragmented_control_frame_is_rejected) {
  LoopThread thread("uvpp.ws.control-fragment");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = ServerConnection(stream, Frame(Opcode::kPing, "x", false));

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, invalid_utf8_text_is_rejected_with_1007) {
  LoopThread thread("uvpp.ws.utf8");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  std::string bad("\xC3\x28", 2);  // truncated two byte sequence
  auto connection = ServerConnection(stream, Frame(Opcode::kText, bad));

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));
  const std::string& written = stream->written();
  CHECK_EQ(written.size(), std::size_t{4});
  CHECK_EQ(static_cast<unsigned char>(written[2]), 0x03);  // 1007 big endian
  CHECK_EQ(static_cast<unsigned char>(written[3]), 0xEF);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, invalid_utf8_in_a_partial_frame_fails_before_the_frame_completes) {
  LoopThread thread("uvpp.ws.utf8-fast");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  // A fragmented text message: the first fragment stops mid-sequence (F4), the
  // second fragment's very first byte (90) proves the sequence is out of
  // range. No FIN frame follows, so this only passes if the server rejects the
  // bytes while the message is still incomplete (Autobahn 6.4.x fail fast).
  std::string wire = Frame(Opcode::kText, "\xF4", false) + Frame(Opcode::kContinuation, "\x90", false);
  auto connection = ServerConnection(stream, wire);

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));
  const std::string& written = stream->written();
  CHECK_EQ(written.size(), std::size_t{4});
  CHECK_EQ(static_cast<unsigned char>(written[2]), 0x03);  // 1007 big endian
  CHECK_EQ(static_cast<unsigned char>(written[3]), 0xEF);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, a_valid_sequence_split_across_fragments_is_accepted) {
  LoopThread thread("uvpp.ws.utf8-split");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  // The three bytes of U+4E2D split one per fragment must still be valid.
  std::string wire = Frame(Opcode::kText, "\xE4", false) +
                     Frame(Opcode::kContinuation, "\xB8", false) +
                     Frame(Opcode::kContinuation, "\xAD", true);
  auto connection = ServerConnection(stream, wire);

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("\xE4\xB8\xAD"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, an_oversized_message_closes_with_1009) {
  LoopThread thread("uvpp.ws.too-big");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  uvpp::ws::Options options;
  options.max_message_bytes = 4;
  auto connection = ServerConnection(stream, Frame(Opcode::kText, "hello"), options);

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EMSGSIZE));
  const std::string& written = stream->written();
  CHECK_EQ(written.size(), std::size_t{4});
  CHECK_EQ(static_cast<unsigned char>(written[2]), 0x03);  // 1009
  CHECK_EQ(static_cast<unsigned char>(written[3]), 0xF1);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, a_close_frame_surfaces_and_is_echoed) {
  LoopThread thread("uvpp.ws.close");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  std::string payload;
  payload.push_back(static_cast<char>(0x03));
  payload.push_back(static_cast<char>(0xE8));  // 1000
  payload += "bye";
  auto connection = ServerConnection(stream, Frame(Opcode::kClose, payload));

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_TRUE(out.flag);  // kClose surfaced
  CHECK_EQ(out.code, static_cast<std::uint16_t>(1000));
  CHECK_TRUE(out.closed);

  const std::string& written = stream->written();
  CHECK_EQ(written.size(), std::size_t{2 + 5});
  CHECK_EQ(static_cast<unsigned char>(written[0]), 0x88);
  CHECK_EQ(static_cast<unsigned char>(written[1]), 0x05);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, a_bad_close_code_is_a_protocol_error) {
  LoopThread thread("uvpp.ws.bad-close");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  std::string payload;
  payload.push_back(static_cast<char>(0x03));
  payload.push_back(static_cast<char>(0xED));  // 1005: must never appear on the wire
  auto connection = ServerConnection(stream, Frame(Opcode::kClose, payload));

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, client_frames_are_masked_and_read_back_by_the_server) {
  LoopThread thread("uvpp.ws.masking");
  CHECK_EQ(thread.Start(), 0);

  auto client_stream = MockStream::Create(thread.loop());
  auto client = uvpp::ws::Connection::Create(std::static_pointer_cast<Stream>(client_stream), true);

  Outcome out;
  UVPP_GO(thread.loop(), SendTwoMessages(client.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(client_stream->written().size(), std::size_t{2 + 4 + 5 + 2 + 4 + 3});

  // What the client put on the wire is what the server parses, mask bits and all.
  auto server_stream = MockStream::Create(thread.loop());
  auto server = ServerConnection(server_stream, client_stream->written());
  Outcome read;
  UVPP_GO(thread.loop(), ReadTwoMessages(server.get(), &read));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read.done.load() == 1; }, 5s));
  CHECK_EQ(read.error, 0);
  CHECK_EQ(read.text, std::string("hello"));
  CHECK_EQ(read.extra, std::string("\x00\x01\x02", 3));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, writing_after_close_is_refused) {
  LoopThread thread("uvpp.ws.after-close");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = uvpp::ws::Connection::Create(std::static_pointer_cast<Stream>(stream), false);

  Outcome out;
  UVPP_GO(thread.loop(), CloseThenWrite(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPIPE));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, abnormal_transport_eof_reports_close_code_1006) {
  LoopThread thread("uvpp.ws.1006");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  auto connection = ServerConnection(stream, "");
  stream->Close();

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EOF));
  CHECK_EQ(connection->close_code(), static_cast<std::uint16_t>(1006));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, auto_fragmentation_splits_outgoing_messages) {
  LoopThread thread("uvpp.ws.autofrag");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  uvpp::ws::Options options;
  options.send_fragment_bytes = 4;
  auto connection = ServerConnection(stream, "", options);

  Outcome out;
  UVPP_GO(thread.loop(), WriteOne(connection.get(), Opcode::kText, "abcdefghij", &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, 0);
  // 0x01 "abcd" | 0x00 "efgh" | 0x80 "ij": first frame carries the opcode,
  // continuations carry 0x0 with FIN only on the last one.
  const std::string expected = std::string("\x01\x04" "abcd", 6) + std::string("\x00\x04" "efgh", 6) +
                               std::string("\x80\x02" "ij", 4);
  CHECK_TRUE(stream->written() == expected);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, origin_policy_refuses_unlisted_origin_with_403) {
  LoopThread thread("uvpp.ws.origin");
  CHECK_EQ(thread.Start(), 0);

  uvpp::ws::Options options;
  options.allowed_origins.push_back("https://app.example");
  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "GET /ws HTTP/1.1\r\nHost: example.com\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Origin: https://evil.example\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n\r\n");
  auto http_connection = Connection::Create(std::static_pointer_cast<Stream>(stream));

  Outcome out;
  UVPP_GO(thread.loop(), AcceptWithOptions(http_connection.get(), options, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPERM));
  CHECK_TRUE(stream->written().rfind("HTTP/1.1 403 Forbidden\r\n", 0) == 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, max_messages_closes_with_policy_violation_1008) {
  LoopThread thread("uvpp.ws.maxmsg");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  uvpp::ws::Options options;
  options.max_messages = 1;
  auto connection = ServerConnection(stream, Frame(Opcode::kText, "one") + Frame(Opcode::kText, "two"),
                                     options);

  Outcome out;
  UVPP_GO(thread.loop(), ReadThenFail(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.text, std::string("one"));
  CHECK_EQ(out.error, static_cast<int>(UV_EPERM));
  const std::string& written = stream->written();
  CHECK_TRUE(written.size() >= 4);
  CHECK_EQ(static_cast<unsigned char>(written[written.size() - 4]), 0x88);
  CHECK_EQ(static_cast<unsigned char>(written[written.size() - 3]), 0x02);
  CHECK_EQ(static_cast<unsigned char>(written[written.size() - 2]), 0x03);
  CHECK_EQ(static_cast<unsigned char>(written[written.size() - 1]), 0xF0);  // 1008

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, heartbeat_pings_and_times_out_without_pongs) {
  LoopThread thread("uvpp.ws.heartbeat");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  std::atomic<int> fired{0};
  uvpp::ws::Options options;
  options.heartbeat_interval = 25ms;
  options.heartbeat_timeout = 80ms;
  options.on_heartbeat_timeout = [&fired]() { fired.fetch_add(1); };
  auto connection = ServerConnection(stream, "", options);

  Outcome out;
  UVPP_GO(thread.loop(), ReadOneMessage(connection.get(), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return fired.load() == 1; }, 3s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 3s));
  CHECK_EQ(out.error, static_cast<int>(UV_EOF));
  const std::string& written = stream->written();
  CHECK_TRUE(!written.empty());
  CHECK_EQ(static_cast<unsigned char>(written[0]), 0x89);  // FIN + ping, unmasked
  CHECK_EQ(static_cast<unsigned char>(written[written.size() - 4]), 0x88);
  CHECK_EQ(static_cast<unsigned char>(written[written.size() - 2]), 0x03);
  CHECK_EQ(static_cast<unsigned char>(written[written.size() - 1]), 0xE9);  // 1001
  CHECK_FALSE(stream->IsOpen());

  connection.reset();
  stream.reset();
  thread.Stop();
  thread.Join();
}

// --- end to end ----------------------------------------------------------------------

UVPP_TEST(ws, handshake_and_echo_over_a_mock_wire) {
  LoopThread thread("uvpp.ws.wire");
  CHECK_EQ(thread.Start(), 0);

  auto wire = MockStream::CreatePair(thread.loop());
  Outcome server_out;
  UVPP_GO(thread.loop(), HandshakeAndEcho(std::static_pointer_cast<Stream>(wire.server),
                                          &server_out));

  Outcome client_out;
  UVPP_GO(thread.loop(), DialEchoAndClose(std::static_pointer_cast<Stream>(wire.client),
                                          &client_out));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_out.done.load() == 1; }, 10s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server_out.done.load() == 1; }, 10s));
  CHECK_EQ(client_out.error, 0);
  CHECK_EQ(server_out.error, 0);
  CHECK_EQ(client_out.text, std::string("ping"));
  CHECK_EQ(server_out.text, std::string("ping"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, dial_rejects_a_response_with_the_wrong_accept_key) {
  LoopThread thread("uvpp.ws.bad-accept");
  CHECK_EQ(thread.Start(), 0);

  auto stream = MockStream::Create(thread.loop());
  stream->Feed(
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Accept: AAAAAAAAAAAAAAAAAAAAAAAAAAA=\r\n"
      "\r\n");

  Outcome out;
  UVPP_GO(thread.loop(), DialOnly(std::static_pointer_cast<Stream>(stream), &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.error, static_cast<int>(UV_EPROTO));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(ws, echoes_over_a_real_socket) {
  LoopThread thread("uvpp.ws.tcp");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  unsigned short port = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!created) return;
    listener = *created;
    port = listener->handle()->Local().port();
    UVPP_GO(thread.loop(), uvpp::Serve(listener, sessions, ServeWsEcho));
  }));
  CHECK_TRUE(listener != nullptr);

  Outcome out;
  UVPP_GO(thread.loop(), DialThenEcho(port, "hello over tcp", &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.error, 0);
  CHECK_EQ(out.text, std::string("hello over tcp") + std::string(300, 'q'));

  thread.Stop();
  thread.Join();
}

}  // namespace

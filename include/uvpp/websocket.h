// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/cancel.h>
#include <uvpp/export.h>
#include <uvpp/http.h>
#include <uvpp/result.h>
#include <uvpp/stream.h>
#include <uvpp/task.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uvpp {

namespace ws {

// ---------------------------------------------------------------------------
// WebSocket (RFC 6455) - messages over any Stream
// ---------------------------------------------------------------------------
//
// The handshake is the HTTP/1.1 upgrade dance, so it reuses `http::Connection`:
// `Accept()` takes the request head the caller already parsed (and whatever
// bytes were read past it), `Dial()` performs the client side. Everything after
// the 101 is this layer: frame codec, fragmentation, masking direction, the
// close handshake, and UTF-8 validation of text messages.
//
// Deliberate choices:
//
//   * **No extensions**: no permessage-deflate, no RSV bit usage, so any frame
//     with an RSV bit set is a protocol error rather than a silent misparse.
//     Compression belongs in the filter chain if an application wants it.
//   * **Control frames are handled here**, not handed to the application: `Ping`
//     is answered with `Pong` (`Options::auto_pong`), `Pong` is absorbed. Only a
//     `Close` message surfaces, with its status code still in the payload, so
//     the application's read loop has one shape.
//   * **Fragmentation is reassembled**, bounded by `max_message_bytes`; a message
//     that exceeds it is answered with close code 1009 and reported as
//     `UV_EMSGSIZE`.
//   * **Protocol violations are answered with a close frame** (1002/1007) before
//     the error is returned, because a peer that keeps talking to a half-broken
//     connection is worse than a killed one.

struct Options {
  /// Largest reassembled message accepted.
  std::size_t max_message_bytes = 8 * 1024 * 1024;
  /// Answer `Ping` automatically.
  bool auto_pong = true;
  /// Reject invalid UTF-8 in text messages (close code 1007).
  bool validate_utf8 = true;
};

enum class Opcode : std::uint8_t {
  kContinuation = 0x0,
  kText = 0x1,
  kBinary = 0x2,
  kClose = 0x8,
  kPing = 0x9,
  kPong = 0xA,
};

const char* OpcodeName(Opcode opcode);
bool IsControl(Opcode opcode);

struct Message {
  Opcode opcode = Opcode::kText;
  std::string payload;
  bool IsControl() const { return ws::IsControl(opcode); }
};

/// `Sec-WebSocket-Accept` for a client key (base64 of SHA-1 + the RFC magic).
std::string AcceptKey(std::string_view client_key);
/// True when `key` is a base64 encoding of exactly 16 bytes.
bool ValidateClientKey(std::string_view key);

class UVPP_API Connection {
 public:
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  ~Connection();

  /// `leftover` are bytes already read past the handshake (pass
  /// `http::Connection::TakeBuffered()`); frames that arrived early stay in
  /// order instead of being lost.
  static std::shared_ptr<Connection> Create(std::shared_ptr<Stream> stream, bool is_client,
                                           Options options = {}, std::string leftover = {},
                                           int* error = nullptr);

  std::shared_ptr<Stream> stream() const;
  bool is_client() const;
  /// True once a close frame was read or written; no further messages flow.
  bool closed() const;
  /// Close status code seen on the wire (0 when none).
  std::uint16_t close_code() const;
  std::string close_reason() const;

  /// Next data message. `UV_EOF` means the transport died without a close frame;
  /// a clean close arrives as a message with `Opcode::kClose`.
  Task<Result<Message>> ReadMessage(CancelToken token = {});

  /// Sends one text or binary message as a single unfragmented frame.
  Task<Result<void>> WriteMessage(Opcode opcode, std::string_view payload,
                                  CancelToken token = {});
  Task<Result<void>> Ping(std::string_view payload = {}, CancelToken token = {});
  Task<Result<void>> Pong(std::string_view payload = {}, CancelToken token = {});

  /// Sends a close frame. Idempotent, and never throws on a dead transport.
  Task<Result<void>> WriteClose(std::uint16_t code = 1000, std::string_view reason = {},
                                CancelToken token = {});

 private:
  Connection();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct HandshakeOptions {
  std::string host;                    ///< `Host:` header, host[:port]
  std::string target = "/";            ///< request target
  std::vector<std::pair<std::string, std::string>> headers;  ///< extra request headers
  std::string subprotocol;             ///< `Sec-WebSocket-Protocol` to offer
};

/// Server side: validates the upgrade request, writes the 101, returns the frame
/// layer seeded with any bytes already buffered past the head. On an invalid
/// request a 400 response is written and `UV_EPROTO` is returned.
Task<Result<std::shared_ptr<Connection>>> Accept(http::Connection& http,
                                                 const http::Request& request,
                                                 Options options = {}, CancelToken token = {});

/// Client side: sends the upgrade request, validates the 101 and the accept key.
Task<Result<std::shared_ptr<Connection>>> Dial(std::shared_ptr<Stream> stream,
                                               HandshakeOptions handshake,
                                               Options options = {}, CancelToken token = {});

}  // namespace ws

}  // namespace uvpp

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/web/http.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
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
//   * **One extension, and only when asked for**: `permessage-deflate`
//     (RFC 7692), negotiated in the handshake. RSV1 is rejected on any frame that
//     is not the start of a data message, and rejected entirely when the
//     extension was not negotiated, so a mis-parse cannot hide. The transport
//     filter chain in filter.h stays the place for the transport's own coding.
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

/// `permessage-deflate` (RFC 7692). Off by default: the handshake advertises it
/// only when an application asks, and the codec is compiled in only with zlib.
struct DeflateOptions {
  bool enabled = false;
  /// zlib level for outgoing messages (1..9).
  int level = 6;
  /// Messages shorter than this go out uncompressed even when the extension is
  /// negotiated - below a few hundred bytes deflate usually grows the message.
  std::size_t min_bytes = 128;
  /// Ask for (client) and impose (server) a fresh deflate context per message.
  /// This is the mode every browser uses; turning it off saves CPU at the cost of
  /// a hostile peer being able to groom the window.
  bool no_context_takeover = true;
};

/// True when this build has a deflate codec at all (`UVPP_FILTER_ZLIB`).
UVPP_API bool DeflateAvailable() noexcept;

struct Options {
  /// Largest reassembled message accepted.
  std::size_t max_message_bytes = 8 * 1024 * 1024;
  /// Answer `Ping` automatically.
  bool auto_pong = true;
  /// Reject invalid UTF-8 in text messages (close code 1007).
  bool validate_utf8 = true;
  /// `permessage-deflate` negotiation and codec settings.
  DeflateOptions deflate{};

  /// Split outgoing messages into continuation frames of at most this many
  /// bytes (0 = one frame per message). Control frames are never split.
  /// Compression, when negotiated, is applied to the whole message first and
  /// RSV1 is set on the first fragment only (W-23).
  std::size_t send_fragment_bytes = 0;

  /// Heartbeat (W-21): send a Ping every `heartbeat_interval` and treat the
  /// link as dead when nothing was received for `heartbeat_timeout`.
  /// Zero disables the corresponding half. The timeout closes the transport
  /// (1001 Going Away) and invokes `on_heartbeat_timeout` once, on the loop
  /// thread. Incoming bytes are observed through the active reader, so run a
  /// read loop (the normal server/client shape) for heartbeat to see Pongs.
  std::chrono::milliseconds heartbeat_interval{0};
  std::chrono::milliseconds heartbeat_timeout{0};
  std::function<void()> on_heartbeat_timeout;

  /// Allowed `Origin` values for the server handshake (W-35). Empty = accept
  /// any (or no) Origin. When non-empty, a missing or unlisted Origin is
  /// refused with 403.
  std::vector<std::string> allowed_origins;

  /// Server side subprotocols (`Sec-WebSocket-Protocol`, RFC 6455 §4.1) this
  /// server speaks. `Accept()` picks the first token the client offered that
  /// appears in this list (exact, case-sensitive) and echoes it in the 101;
  /// when the list is non-empty and the client offered none of them, the
  /// upgrade is refused with 400 (`UV_EPROTO`) before the 101 goes out.
  /// Empty = do not negotiate; a `Sec-WebSocket-Protocol` offer is ignored.
  std::vector<std::string> subprotocols;

  /// Server side: called when `Accept()` refuses an upgrade, before the 4xx
  /// response is written. `reason` is the short diagnostic text (the same one
  /// the response body carries). Handlers count failures here.
  std::function<void(std::string_view reason)> on_reject;

  /// Connection lifecycle limits (W-41). Zero = unlimited.
  /// `max_messages`: data messages delivered before closing with 1008.
  /// `max_lifetime`: wall time from creation after which the next read fails
  /// with `UV_ETIMEDOUT` and a 1001 close is sent.
  std::size_t max_messages = 0;
  std::chrono::milliseconds max_lifetime{0};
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

/// A message borrowed from the connection's read buffer: no allocation, no copy.
/// `payload` stays valid only until the next read on this connection
/// (`ReadMessage`, `ReadMessageView`, or anything else that consumes input) and
/// is invalidated by closing it. Copy it if it has to outlive that.
///
/// This is the shape a callback-based server hands out, and it is what makes the
/// difference against one that returns an owned string per message. Use
/// `ReadMessage` when simplicity matters more than the allocation.
struct BorrowedMessage {
  Opcode opcode = Opcode::kText;
  std::string_view payload{};
  bool fin = true;
  /// True when this layer has already checked the bytes against UTF-8 (text
  /// frames only). Echoing a message back re-checks nothing.
  bool utf8_validated = false;
  bool IsControl() const { return ws::IsControl(opcode); }
};

namespace detail {

/// What the handshake decided about `permessage-deflate`. Separate from `Options`
/// because the peer can grant less than was asked for, and because `Create` must
/// not re-derive it from bytes that are already gone.
struct WsNegotiated {
  bool deflate = false;
  bool send_takeover = false;
  bool recv_takeover = false;
  /// the `Sec-WebSocket-Protocol` value that was agreed in the handshake (empty = none).
  std::string subprotocol;
};

}  // namespace detail

/// `Sec-WebSocket-Accept` for a client key (base64 of SHA-1 + the RFC magic).
std::string AcceptKey(std::string_view client_key);
/// True when `key` is a base64 encoding of exactly 16 bytes.
bool ValidateClientKey(std::string_view key);

class UVPP_API Connection;

/// What `Connection::ReadMessageView()` hands back: an **awaitable**, not a
/// coroutine. When the next message already sits complete in the read buffer,
/// `await_ready()` answers true, so the caller's coroutine neither allocates a
/// frame nor suspends -- the whole read is a few dozen instructions in the
/// caller's own frame. Only a read that actually has to wait spawns the
/// coroutine.
///
/// This is the split the library needs to stay coroutine-shaped outside while
/// paying nothing inside: same `co_await conn->ReadMessageView()` at the call
/// site, no per-message frame.
struct ReadViewOp {
  Connection* self = nullptr;
  CancelToken token{};
  std::optional<Result<BorrowedMessage>> ready_result{};
  Task<Result<BorrowedMessage>> slow{};
  bool fast = false;

  bool await_ready();
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting);
  Result<BorrowedMessage> await_resume();
};

/// Same idea for writing: `await_ready()` succeeds when the frame fits the
/// transport's batch buffer, so an echo costs no coroutine frame at all.
struct WriteOp {
  Connection* self = nullptr;
  Opcode opcode = Opcode::kText;
  std::string_view payload{};
  bool trust_utf8 = false;
  CancelToken token{};
  std::optional<Result<void>> ready_result{};
  Task<Result<void>> slow{};
  bool fast = false;

  bool await_ready();
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> awaiting);
  Result<void> await_resume();
};

class UVPP_API Connection {
 public:
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  ~Connection();

  /// `leftover` are bytes already read past the handshake (pass
  /// `http::Connection::TakeBuffered()`); frames that arrived early stay in
  /// order instead of being lost.
  ///
  /// `Create` takes `options.deflate` at its word: it assumes the extension *was*
  /// negotiated. That is what a caller wiring two ends by hand wants; when there is
  /// a real handshake, use `Accept()` / `Dial()`, which decide it from the wire.
  static std::shared_ptr<Connection> Create(std::shared_ptr<Stream> stream, bool client_side,
                                           Options options = {}, std::string leftover = {},
                                           int* error = nullptr);

  /// `Create` with the handshake outcome attached. This is what `Accept()` /
  /// `Dial()` call; applications get a working `Connection` from those.
  static std::shared_ptr<Connection> Create(std::shared_ptr<Stream> stream, bool client_side,
                                           Options options, std::string leftover,
                                           const detail::WsNegotiated& negotiated, int* error);

  std::shared_ptr<Stream> stream() const;
  bool IsClient() const;
  [[deprecated("use IsClient")]] bool is_client() const { return IsClient(); }
  /// True once a close frame was read or written; no further messages flow.
  bool closed() const;
  /// True when `permessage-deflate` was negotiated for this connection.
  bool deflate_active() const;
  /// The agreed `Sec-WebSocket-Protocol` value (empty when none was negotiated).
  const std::string& subprotocol() const;
  /// Close status code seen on the wire (0 when none).
  std::uint16_t close_code() const;
  std::string close_reason() const;

  /// Next data message. `UV_EOF` means the transport died without a close frame;
  /// a clean close arrives as a message with `Opcode::kClose`.
  Task<Result<Message>> ReadMessage(CancelToken token = {});

  /// Same as `ReadMessage` but borrows the payload instead of copying it, and
  /// returns an awaitable rather than a coroutine: when the frame is already in
  /// the buffer the call costs no coroutine frame at all (see `ReadViewOp`).
  /// Everything else (compressed, fragmented, or split across reads) falls back
  /// to the owned path and the view points at the connection's scratch string.
  ReadViewOp ReadMessageView(CancelToken token = {});

  /// Sends one text or binary message as a single unfragmented frame.
  Task<Result<void>> WriteMessage(Opcode opcode, std::string_view payload,
                                  CancelToken token = {});

  /// `WriteMessage` as an awaitable: one frame that fits the batch buffer is
  /// appended synchronously and the caller never suspends (see `WriteOp`).
  WriteOp WriteMessageFast(Opcode opcode, std::string_view payload, CancelToken token = {});

  /// Echo: `WriteMessageFast` for a message that came out of `ReadMessageView`.
  /// The payload was already validated when it was read, so a text frame is not
  /// checked a second time - that second pass is pure cost on an echo server.
  WriteOp WriteMessageFast(const BorrowedMessage& message, CancelToken token = {});
  Task<Result<void>> Ping(std::string_view payload = {}, CancelToken token = {});
  Task<Result<void>> Pong(std::string_view payload = {}, CancelToken token = {});

  /// Sends a close frame. Idempotent, and never throws on a dead transport.
  Task<Result<void>> WriteClose(std::uint16_t code = 1000, std::string_view reason = {},
                                CancelToken token = {});

 private:
  friend struct ReadViewOp;
  friend struct WriteOp;
  Task<Result<BorrowedMessage>> ReadMessageViewSlow(CancelToken token);
  Task<Result<void>> WriteMessageImpl(Opcode opcode, std::string_view payload,
                                      CancelToken token, bool utf8_known_valid);
  Connection();
  struct Impl;

  std::unique_ptr<Impl> impl_;
};

struct HandshakeOptions {
  std::string host;                    ///< `Host:` header, host[:port]
  std::string target = "/";            ///< request target
  std::vector<std::pair<std::string, std::string>> headers;  ///< extra request headers
  std::string subprotocol;             ///< `Sec-WebSocket-Protocol` to offer
  /// When true (browsers behave this way), a 101 that does not echo |subprotocol|
  /// fails the dial with `UV_EPROTO`. When false (default), a server that does
  /// not implement the subprotocol negotiation at all — no header in the 101 —
  /// is accepted; an echo of a *different* protocol is always refused.
  bool require_subprotocol = false;
  /// Client redirect policy (W-36): a 3xx handshake response is refused unless
  /// `follow_redirects` is set, in which case `Location` is resolved against
  /// the dialed URL and retried up to `max_redirects` times (exceeding it is
  /// `UV_ELOOP`).
  bool follow_redirects = false;
  std::size_t max_redirects = 5;
};

/// Server side: validates the upgrade request, writes the 101, returns the frame
/// layer seeded with any bytes already buffered past the head. On an invalid
/// request a 400 response is written and `UV_EPROTO` is returned.
Task<Result<std::shared_ptr<Connection>>> Accept(http::Connection& http,
                                                 const http::Request& request,
                                                 const Options& options = {},
                                                 CancelToken token = {});

/// Client side: sends the upgrade request, validates the 101 and the accept key.
// `handshake` / `options` are taken by reference and copied into the frame as the
// first statement: GCC 11 lowers a by-value coroutine parameter that the body
// moves or copies into another coroutine into a double destroy of the parameter
// copy (it frees the std::string buffer twice). Fixing the parameter list is the
// portable way out - see docs/DESIGN.md, "Coroutine parameter copies".
Task<Result<std::shared_ptr<Connection>>> Dial(std::shared_ptr<Stream> stream,
                                               const HandshakeOptions& handshake,
                                               const Options& options = {},
                                               CancelToken token = {});

}  // namespace ws

}  // namespace uvpp

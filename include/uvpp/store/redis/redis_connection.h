// uvpp - store::redis Connection: one exclusive, loop-affine RESP2 connection.
//
// A Connection is the smallest unit that owns a byte stream: exactly one batch
// of commands may be in flight at a time (a second caller gets `UV_EBUSY`;
// concurrency is the pool's job), and create/use/close all happen on the
// stream's loop thread. There is no background read loop: every operation is
// "write, then read until the reply is complete" inside the calling coroutine,
// so nothing can steal a reply from under the caller.
//
// Error model (two layers, never mixed):
//  * transport / protocol failure  -> `Result::error() < 0` and the connection
//    is poisoned + closed (`UV_ETIMEDOUT`, `UV_ECANCELED`, `UV_EPROTO`,
//    `UV_EMSGSIZE`, `UV_EOF`, `UV_ECONNRESET`, ...). Once that happens the
//    connection is never reusable: a half-read reply may still be in the
//    decoder, and reusing it would silently shift every later reply.
//  * Redis error reply (`-ERR ...`) -> a *value*: `Result` holds a `Reply` with
//    `type() == kError`; the frame boundary is intact, the connection stays
//    healthy. `Classify()` turns the text into an `ErrorKind`.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uv.h>

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/store/redis/redis_resp.h>
#include <uvpp/transport/endpoint.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {

class Loop;
class TlsContext;

namespace store {
namespace redis {

/// TLS knobs for `Connection::Dial`.
///
/// |context| is created once by the caller (Client / Pool) and reused across
/// connections - building an SSL_CTX re-parses the trust store and is not
/// per-connection work. When null and `enabled` is true, Dial builds a default
/// client context (role kClient, peer verification on) for that one call.
///
/// There is deliberately no "allow plaintext" fallback: when uvpp was built
/// with `UVPP_TLS=OFF`, `Dial` with `enabled == true` returns `UV_ENOTSUP`
/// before touching the network instead of silently speaking cleartext.
struct TlsConfig {
  bool enabled = false;
  /// SNI / certificate name to check. Dial does not guess it from the IP
  /// endpoint; the caller (which knows the host name) fills it in.
  std::string server_name;
  std::shared_ptr<TlsContext> context;
};

class Timeout;

/// An owned RESP2 connection. Not copyable, not movable (it is held through
/// `std::shared_ptr`; `enable_shared_from_this` is kept for future keepalive /
/// pipeline helpers).
class UVPP_API Connection final : public std::enable_shared_from_this<Connection> {
 public:
  struct Options {
    /// ACL user name. Empty means "no user": AUTH sends only the password.
    std::string user;
    /// Empty means "no AUTH step at all".
    std::string password;
    /// Database index; only sent when != 0. A negative value is `UV_EINVAL`.
    int db = 0;
    /// CLIENT SETNAME value; empty skips the step. A server rejection is not
    /// fatal (old servers lack the subcommand): it bumps `setname_failures()`
    /// and the handshake continues.
    std::string client_name;
    /// Per-Execute deadline (AUTH is not covered by it: handshake time belongs
    /// to the caller's connect budget). `<= 0` disables the internal timer and
    /// the call is bounded only by the caller's CancelToken.
    std::chrono::milliseconds command_timeout{3000};
    Limits limits{};
  };

  struct DialOptions {
    /// Covers TCP connect + TLS handshake (not the Redis Handshake(): the
    /// caller arms its own connect budget around Dial + Handshake, so the two
    /// share one deadline). `<= 0` disables the internal timer.
    std::chrono::milliseconds connect_timeout{3000};
    TlsConfig tls{};
  };

  /// |stream| must already be connected (plain TCP, or a TLS stream whose
  /// handshake already completed). Connection never dials: use Dial() for that.
  /// Returns `UV_EINVAL` for a null stream, a stream without a loop (the
  /// timeout machinery needs one), a negative db or a negative timeout.
  static Result<std::shared_ptr<Connection>> Create(std::shared_ptr<Stream> stream, Options options);

  /// TCP connect (+ optional TLS handshake) + Create(). Does NOT run the Redis
  /// handshake: call Handshake() next. `UV_ENOTSUP` when TLS is requested but
  /// uvpp was built without `UVPP_TLS`.
  /// (No default for |dial|: GCC 11 rejects a defaulted nested aggregate whose
  /// members have NSDMIs before the enclosing class is complete.)
  static Task<Result<std::shared_ptr<Connection>>> Dial(Loop* loop, Endpoint endpoint, Options options,
                                                        DialOptions dial, CancelToken token = {});

  ~Connection();
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  /// AUTH [user] password -> SELECT db -> CLIENT SETNAME name, strictly in
  /// that order, each waiting for its reply. RESP2 only: HELLO is never sent
  /// (HELLO 2 is unknown on Redis 5, HELLO 3 switches to RESP3 which this
  /// decoder does not speak).
  ///
  /// No internal timer: the token is the only deadline (the Client arms
  /// connect_timeout around Dial + Handshake). Calling it twice is an
  /// idempotent success; calling it while another operation is in flight is
  /// `UV_EBUSY`.
  ///
  /// Failures close and poison the connection:
  ///  * AUTH rejected with an auth-kind error (WRONGPASS / NOAUTH / NOPERM) ->
  ///    `UV_EACCES`; any other error reply to AUTH / CLIENT SETNAME ->
  ///    `UV_EPROTO`;
  ///  * SELECT rejected -> `UV_EINVAL` (a configured db that the server
  ///    refuses is a configuration error, never silently ignored);
  ///  * transport / protocol / timeout / cancel -> that error.
  Task<Result<void>> Handshake(CancelToken token = {});

  /// One command -> one reply, bounded by `Options::command_timeout` and
  /// |token|. Returns `UV_EBUSY` when an operation is already in flight or the
  /// connection is poisoned/closed, `UV_EPROTO` before Handshake() succeeded,
  /// `UV_EINVAL` for an empty command.
  ///
  /// A Redis `-ERR ...` comes back as a value (`reply.IsError()`), not as an
  /// error. Any transport/protocol/deadline/cancel failure returns an error
  /// and leaves the connection poisoned + closed. Extra bytes arriving after
  /// the reply frame are a protocol violation (the stream is out of sync):
  /// `UV_EPROTO` + poison + close.
  Task<Result<Reply>> Execute(const Command& command, CancelToken token = {});

  /// Handshake completed, not poisoned, and the underlying stream still open.
  bool healthy() const noexcept;

  /// Marks the connection unusable without closing it (pool drops it instead
  /// of returning it to the idle list).
  void Poison() noexcept;

  /// Idempotent; fails pending stream operations.
  void Close() noexcept;

  /// The peer address for slot tables and logs (empty when the transport has
  /// none, e.g. MockStream).
  Endpoint endpoint() const noexcept;
  Loop* loop() const noexcept;

  /// How many times the server rejected CLIENT SETNAME during Handshake.
  std::uint32_t setname_failures() const noexcept { return setname_failures_; }

 private:
  Connection(std::shared_ptr<Stream> stream, Options options);

  /// Write |request| once, then read chunks until exactly one reply frame is
  /// complete. Never touches poisoned_/busy_/stream close: the caller owns the
  /// policy (Execute/Handshake must poison + close on any error).
  Task<Result<Reply>> Exchange(std::string_view request, const Timeout& timeout);

  std::shared_ptr<Stream> stream_;
  Options options_;
  Reader reader_;
  bool handshaken_ = false;
  bool busy_ = false;
  bool poisoned_ = false;
  std::uint32_t setname_failures_ = 0;
};

}  // namespace redis
}  // namespace store
}  // namespace uvpp
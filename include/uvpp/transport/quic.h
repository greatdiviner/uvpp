// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

// QUIC transport: `quic::Client` / `quic::Server` / `quic::Session`, a thin
// msquic wrapper with the same shape as `tcp::`.
//
// Why msquic and nothing else: the three-stack measurement in
// docs/QUIC-EVAL.md put msquic, xquic and tquic in the same performance band
// (encrypted and plaintext alike); what separated them was engineering:
// xquic has no Windows story at all, tquic is a Rust toolchain plus its own
// pacing/plaintext quirks, msquic ships the C ABI, Windows/Linux/macOS and
// receive-buffer streaming this library needs. The decision is recorded in
// docs/QUIC-EVAL.md.
//
// Layout:
//
//  * `Session` is one peer-initiated (or locally opened) **bidirectional QUIC
//    stream** seen as an ordinary `Stream`: `Read` / `WriteV` / `WriteShared`
//    / `Shutdown` / `Close` behave as they do on TCP or KCP, so `http::`-style
//    protocol code written against `Stream&` runs over QUIC unchanged.
//  * `Client::Dial` opens one connection and one bidirectional stream on it;
//    closing the session shuts the connection down. `DialEndpoint` is the
//    already-resolved form and never resolves DNS itself.
//  * `Server::Listen` owns an msquic listener; every peer-initiated
//    bidirectional stream becomes a `Session` handed to `Handler`.  Unidirectional
//    peer streams are refused (`max_uni_streams`, 0 by default).
//
// Semantics worth knowing, chosen to match `tcp::` rather than to hide msquic:
//
//  * All msquic handles are touched on the uvpp `Loop` thread. msquic callbacks
//    arrive on its own worker threads and hop back with `Loop::Post`; the
//    callback context holds a self-reference until `SHUTDOWN_COMPLETE` has been
//    processed and the handle closed, so a peer that vanishes mid-handshake or
//    mid-stream can never leave a dangling callback.
//  * `WriteV` / `WriteShared` hand the bytes to msquic and keep the buffer
//    alive until msquic reports the send complete (msquic references the
//    memory until `SEND_COMPLETE`; the caller may drop its own references
//    right after the call). `WriteQueueSize()` counts bytes accepted but not
//    yet completed, and
//    the usual high-watermark back pressure (`AwaitWritable` / `Drain`) acts on
//    that number - a peer that stops reading stops the writer.
//  * `Shutdown()` is the FIN: it waits for queued sends to complete, issues a
//    graceful stream shutdown and returns once the send direction is through
//    (msquic `SEND_SHUTDOWN_COMPLETE`), so `Shutdown()` then `Close()` cannot
//    turn the tail of the data into a RESET.
//  * `Close()` is idempotent and thread-safe: reads return what is buffered and
//    then `UV_EOF`, writes fail with `UV_EPIPE`. If the peer already sent FIN,
//    closing finishes our send side with a FIN (the peer reads a clean EOF);
//    otherwise the stream is aborted with RESET_STREAM (the peer reads
//    `UV_ECONNRESET`). A client session's `Close()` also shuts the underlying
//    connection down.
//  * `Options::allow_plaintext` turns on the non-standard
//    draft-ietf-quic-disable-1rtt-encryption extension. Both ends must ask for
//    it: msquic ignores a one-sided request and the session stays encrypted. It exists for benchmark baselines like docs/QUIC-EVAL.md; the default
//    is full encryption. It requires an msquic that implements the parameter -
//    an older one makes `Dial`/`Listen` fail with `UV_ENOTSUP`.
//
// Compiled only when `UVPP_HAS_QUIC` is defined (`-DUVPP_QUIC=ON`, needs
// `msquic.h` + `libmsquic`, default OFF so a default build stays dependency-free).

#include <uvpp/core/export.h>

#include <uvpp/transport/endpoint.h>
#include <uvpp/core/loop.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/stream_server.h>
#include <uvpp/core/task.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace quic {

#if defined(UVPP_HAS_QUIC)

/// Tuning shared by a `Client` and a `Server`. Captured at `Create`/`Listen`
/// time: a configuration handle is derived from these values, so change them by
/// constructing a new client/server rather than mutating a live one.
struct Options {
  /// ALPN protocol id offered and accepted. Must be non-empty (<= 255 bytes).
  std::string alpn = "uvpp";
  /// Server: PEM certificate chain file. Required for `Server::Listen`.
  std::string cert_file;
  /// Server: PEM private key file. Required for `Server::Listen`.
  std::string key_file;
  /// Client: CA bundle used when `verify_peer` is true (empty = system store).
  std::string ca_file;
  /// Connection idle timeout advertised to the peer, milliseconds.
  std::uint32_t idle_timeout_ms = 30000;
  /// How long a handshake may take before `Dial` gives up, milliseconds.
  std::uint32_t handshake_timeout_ms = 10000;
  /// Bidirectional streams a peer may open concurrently on one connection.
  std::uint32_t max_bidi_streams = 64;
  /// Unidirectional streams a peer may open (0 = refused: a `Session` is bidi).
  std::uint32_t max_uni_streams = 0;
  /// Client: validate the server certificate chain against `ca_file`/system
  /// store and the dialed host name. Off by default (self-signed lab certs).
  bool verify_peer = false;
  /// Non-standard 1-RTT plaintext (draft-ietf-quic-disable-1rtt-encryption).
  /// msquic disables encryption only when BOTH ends set it; a one-sided request
  /// is ignored and the connection stays encrypted (read back with
  /// `Session::plaintext()`). Benchmark switch only - see docs/QUIC-EVAL.md.
  bool allow_plaintext = false;
};

struct SessionImpl;
struct ClientImpl;
struct ServerImpl;

/// One QUIC bidirectional stream as a `Stream`.
class UVPP_API Session final : public Stream, public std::enable_shared_from_this<Session> {
 public:
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  ~Session() override;

  Loop* loop() const noexcept override;
  /// False once `Close()` was called or the stream finished shutting down.
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;
  Endpoint local_endpoint() const override;
  Endpoint peer_endpoint() const override;

  /// One received chunk; `UV_EOF` after the peer's FIN, `UV_ECONNRESET` when the
  /// peer reset the stream.
  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;
  /// Bytes handed to msquic but not yet reported as sent.
  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  /// Half close: flush, send FIN, return once the send direction is through.
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  /// Idempotent, safe from any thread. Pending reads see `UV_EOF`.
  void Close() noexcept override;

  /// True only when 1-RTT encryption was actually negotiated off (both ends
  /// set `Options::allow_plaintext`); false for encrypted sessions, including
  /// one-sided plaintext requests.
  bool plaintext() const noexcept;

 private:
  friend struct SessionAccess;
  explicit Session(std::shared_ptr<SessionImpl> impl);
  std::shared_ptr<SessionImpl> impl_;
};

/// QUIC dialing. One connection, one bidirectional stream per `Dial`.
class UVPP_API Client final : public std::enable_shared_from_this<Client> {
 public:
  /// Builds the msquic configuration (`Options::alpn`, timeouts, credential).
  static Result<std::shared_ptr<Client>> Create(Loop* loop, Options options = {});

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  ~Client();

  /// `host:port`. |host| is passed to msquic as the SNI/ServerName and resolved
  /// by msquic's own resolver (IPv4 and IPv6 alike).
  Task<Result<std::shared_ptr<Session>>> Dial(std::string host, unsigned short port,
                                              CancelToken token = {});
  /// Already-resolved numeric endpoint: no DNS, family taken from the address.
  /// The IP literal doubles as the SNI unless `verify_peer` is off (the default).
  Task<Result<std::shared_ptr<Session>>> DialEndpoint(Endpoint remote, CancelToken token = {});

  Loop* loop() const noexcept;
  const Options& options() const noexcept;

 private:
  explicit Client(std::shared_ptr<ClientImpl> impl);
  std::shared_ptr<ClientImpl> impl_;
};

using Handler = StreamServer::Handler;

/// `Server::Listen` options: the QUIC tuning plus the same service knobs
/// `StreamServerOptions` gives a TCP server.
struct ServerOptions {
  Options quic;
  /// Sessions served at once; beyond it a new stream is refused immediately.
  std::size_t max_connections = 1024;
  /// `Shutdown()` default grace period.
  std::chrono::milliseconds shutdown_grace{5000};
};

/// QUIC listening: an msquic listener, its sessions, a cap and a graceful stop.
///
///     quic::ServerOptions options;
///     options.quic.cert_file = "cert.pem";
///     options.quic.key_file  = "key.pem";
///     auto server = quic::Server::Listen(loop, Endpoint::AnyIpv4(443), Echo, options);
///     UVPP_GO(loop, (*server)->Serve());
///     co_await (*server)->Shutdown();   // 不再收新流、FIN、等 handler、超时强关
///
/// Unlike TCP there is no separate accept loop: msquic owns accepting
/// (`QUIC_LISTENER_EVENT_NEW_CONNECTION`), so `Serve()` merely stays pending
/// until the server is stopped and exists only to keep the `tcp::` shape.
class UVPP_API Server final : public std::enable_shared_from_this<Server> {
 public:
  /// Binds a UDP socket on |local| (port 0 picks an ephemeral port, reported by
  /// `local_endpoint()`). Requires `options.quic.cert_file` + `key_file`.
  static Result<std::shared_ptr<Server>> Listen(Loop* loop, const Endpoint& local, Handler handler,
                                               ServerOptions options = {});

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  ~Server();

  /// Pending until `Shutdown()`/`Close()` (or |token| cancels). Always succeeds.
  Task<Result<void>> Serve(CancelToken token = {});

  /// Stop accepting, half-close every session, wait for the last handler, then
  /// force what is left - the same `StopReport` as `StreamServer::Shutdown`.
  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace, CancelToken token = {});
  Task<Result<StopReport>> Shutdown(CancelToken token = {}) {
    return Shutdown(options().shutdown_grace, token);
  }

  /// Hard stop: stop listening, abort every live session, close the connections.
  void Close() noexcept;

  Loop* loop() const noexcept;
  Endpoint local_endpoint() const noexcept;
  std::size_t connection_count() const noexcept;
  /// True from `Serve()` until `Shutdown()`/`Close()`.
  bool serving() const noexcept;
  SessionSet& sessions() noexcept;
  const ServerOptions& options() const noexcept;

 private:
  explicit Server(std::shared_ptr<ServerImpl> impl);
  std::shared_ptr<ServerImpl> impl_;
};

#endif  // UVPP_HAS_QUIC

}  // namespace quic
}  // namespace uvpp
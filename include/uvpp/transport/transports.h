// SPDX-License-Identifier: MIT
// Per-transport namespaces: `tcp::Client` / `udp::Server` / `pipe::Session` …
//
// One vocabulary for all six transports, so the call site says which transport it
// is talking about instead of encoding it in a prefix (`StreamServer`,
// `DatagramClient`) or a mouthful (`KcpListener`).
//
// These are *front doors*, not a second implementation:
//
//   * `tcp::Client` / `pipe::Client` / `kcp::Client` wrap `uvpp::StreamClient`
//     and expose only their own transport's dial shapes.
//   * `tcp::Server` / `pipe::Server` / `kcp::Server` wrap `uvpp::StreamServer`
//     and expose only their own transport's listen shape.
//   * `udp::Client` / `udp::Server` are `DatagramClient` / `DatagramServer`:
//     those two were already UDP-specific, so an alias is the honest answer.
//   * `http::Client` / `http::Server` / `ws::Client` already are what their
//     namespace says; only the `Session` / `ws::Server` names are new.
//
// The engines stay public and unchanged: `StreamServer::Adopt` (take over a
// listener you did not create), `StreamClient::DialResult.from_cache`, a client
// that dials several transports, `engine()` on every facade to reach them. Rule of
// thumb: **use the namespace form; drop to the engine when you need to be
// transport-agnostic.**
//
// `udp` deliberately has no `Session`. A datagram has no identity beyond the
// address that sent it, so a `Session` type would be an empty shell that only
// makes the table look symmetric (see `docs/DESIGN.md` §17.31).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/transport/datagram.h>
#include <uvpp/web/http_client.h>
#include <uvpp/web/http_server.h>
#include <uvpp/transport/kcp_stream.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/stream_client.h>
#include <uvpp/transport/stream_server.h>
#include <uvpp/transport/tls.h>
#include <uvpp/web/websocket.h>
#include <uvpp/web/ws_client.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {

// --- tcp ----------------------------------------------------------------------

namespace tcp {

using Session = TcpStream;
using Listener = TcpListener;
using Handler = StreamServer::Handler;
using ServerOptions = StreamServerOptions;

#if UVPP_HAS_DNS

using ClientOptions = StreamClientOptions;

/// TCP dialing: resolve, race, retry. Returns the connected session.
class Client final {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options = {}) {
    Result<std::shared_ptr<StreamClient>> engine = StreamClient::Create(loop, options);
    if (!engine) {
      return Error(engine.error());
    }
    return std::shared_ptr<Client>(new Client(std::move(*engine)));
  }

  /// `host:port`, resolved through the shared cache and raced per RFC 8305.
  Task<Result<std::shared_ptr<Session>>> Dial(std::string host, unsigned short port,
                                             CancelToken token = {}) {
    Result<DialResult> dialed = co_await engine_->Dial(std::move(host), port, token);
    if (!dialed) {
      co_return Error(dialed.error());
    }
    co_return (*dialed).stream;
  }

  /// Already-resolved endpoint: no DNS, same retry policy.
  Task<Result<std::shared_ptr<Session>>> DialEndpoint(Endpoint remote, CancelToken token = {}) {
    Result<DialResult> dialed = co_await engine_->DialEndpoint(remote, token);
    if (!dialed) {
      co_return Error(dialed.error());
    }
    co_return (*dialed).stream;
  }

  std::size_t dial_count() const noexcept { return engine_->dial_count(); }
  const ClientOptions& options() const noexcept { return engine_->options(); }
  void SetOptions(ClientOptions options) { engine_->SetOptions(std::move(options)); }
  /// The engine, for `from_cache`/`attempts` or for mixing transports on one client.
  StreamClient* engine() const noexcept { return engine_.get(); }

 private:
  explicit Client(std::shared_ptr<StreamClient> engine) : engine_(std::move(engine)) {}

  std::shared_ptr<StreamClient> engine_;
};

#endif  // UVPP_HAS_DNS

/// TCP listening: a listener, its sessions, a connection cap, graceful stop.
class Server final {
 public:
  static Result<std::shared_ptr<Server>> Listen(Loop* loop, const Endpoint& local,
                                               Handler handler, ServerOptions options = {}) {
    Result<std::shared_ptr<StreamServer>> engine =
        StreamServer::Listen(loop, local, std::move(handler), options);
    if (!engine) {
      return Error(engine.error());
    }
    return std::shared_ptr<Server>(new Server(std::move(*engine)));
  }

  Task<Result<void>> Serve(CancelToken token = {}) { return engine_->Serve(token); }

  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace, CancelToken token = {}) {
    return engine_->Shutdown(grace, token);
  }
  Task<Result<StopReport>> Shutdown(CancelToken token = {}) { return engine_->Shutdown(token); }

  void Close() noexcept { engine_->Close(); }

  Endpoint local_endpoint() const noexcept { return engine_->local_endpoint(); }
  std::size_t connection_count() const noexcept { return engine_->connection_count(); }
  bool serving() const noexcept { return engine_->serving(); }
  /// The transport-level acceptor behind the server (a `TcpListener` in practice).
  uvpp::Listener* listener() const noexcept { return engine_->listener(); }
  SessionSet& sessions() noexcept { return engine_->sessions(); }
  const ServerOptions& options() const noexcept { return engine_->options(); }
  void SetOptions(ServerOptions options) noexcept { engine_->SetOptions(options); }
  StreamServer* engine() const noexcept { return engine_.get(); }

 private:
  explicit Server(std::shared_ptr<StreamServer> engine) : engine_(std::move(engine)) {}

  std::shared_ptr<StreamServer> engine_;
};

}  // namespace tcp

// --- pipe ---------------------------------------------------------------------

namespace pipe {

using Session = PipeStream;
using Listener = PipeListener;
using Handler = StreamServer::Handler;
using ServerOptions = StreamServerOptions;

#if UVPP_HAS_DNS

using ClientOptions = StreamClientOptions;

/// Connecting to a Unix socket / named pipe by name.
class Client final {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options = {}) {
    Result<std::shared_ptr<StreamClient>> engine = StreamClient::Create(loop, options);
    if (!engine) {
      return Error(engine.error());
    }
    return std::shared_ptr<Client>(new Client(std::move(*engine)));
  }

  /// Retried on `ENOENT`/`ECONNREFUSED` - a listener that is still starting is the
  /// normal case for a pipe, not an edge case. A fresh handle per attempt: a failed
  /// `uv_pipe_connect` cannot be reused.
  Task<Result<std::shared_ptr<Session>>> Dial(std::string name, CancelToken token = {}) {
    Result<PipeDial> dialed = co_await engine_->DialPipe(std::move(name), token);
    if (!dialed) {
      co_return Error(dialed.error());
    }
    co_return (*dialed).stream;
  }

  std::size_t dial_count() const noexcept { return engine_->dial_count(); }
  const ClientOptions& options() const noexcept { return engine_->options(); }
  void SetOptions(ClientOptions options) { engine_->SetOptions(std::move(options)); }
  StreamClient* engine() const noexcept { return engine_.get(); }

 private:
  explicit Client(std::shared_ptr<StreamClient> engine) : engine_(std::move(engine)) {}

  std::shared_ptr<StreamClient> engine_;
};

#endif  // UVPP_HAS_DNS

/// Listening on a name. Same object as `tcp::Server`, same stop semantics.
class Server final {
 public:
  static Result<std::shared_ptr<Server>> Listen(Loop* loop, std::string_view name,
                                               Handler handler, ServerOptions options = {}) {
    Result<std::shared_ptr<StreamServer>> engine =
        StreamServer::ListenPipe(loop, name, std::move(handler), options);
    if (!engine) {
      return Error(engine.error());
    }
    return std::shared_ptr<Server>(new Server(std::move(*engine)));
  }

  Task<Result<void>> Serve(CancelToken token = {}) { return engine_->Serve(token); }

  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace, CancelToken token = {}) {
    return engine_->Shutdown(grace, token);
  }
  Task<Result<StopReport>> Shutdown(CancelToken token = {}) { return engine_->Shutdown(token); }

  void Close() noexcept { engine_->Close(); }

  /// A pipe has a name, not an address: this is `Listener::local_name()`, one layer
  /// up. `local_endpoint()` would always be empty here, so it is not offered.
  std::string local_name() const {
    uvpp::Listener* bound = engine_->listener();
    return bound != nullptr ? bound->local_name() : std::string();
  }
  std::size_t connection_count() const noexcept { return engine_->connection_count(); }
  bool serving() const noexcept { return engine_->serving(); }
  SessionSet& sessions() noexcept { return engine_->sessions(); }
  const ServerOptions& options() const noexcept { return engine_->options(); }
  void SetOptions(ServerOptions options) noexcept { engine_->SetOptions(options); }
  StreamServer* engine() const noexcept { return engine_.get(); }

 private:
  explicit Server(std::shared_ptr<StreamServer> engine) : engine_(std::move(engine)) {}

  std::shared_ptr<StreamServer> engine_;
};

}  // namespace pipe

#if UVPP_HAS_KCP
// --- kcp ----------------------------------------------------------------------

namespace kcp {

using Session = KcpStream;
using Listener = KcpListener;
using Handler = StreamServer::Handler;
using ServerOptions = StreamServerOptions;

#if UVPP_HAS_DNS

using ClientOptions = StreamClientOptions;

/// Opening a KCP session. One attempt: KCP's connect is a local action (bind +
/// remember the peer), so there is no handshake to retry - see §17.30.
class Client final {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options = {}) {
    Result<std::shared_ptr<StreamClient>> engine = StreamClient::Create(loop, options);
    if (!engine) {
      return Error(engine.error());
    }
    return std::shared_ptr<Client>(new Client(std::move(*engine)));
  }

  Task<Result<std::shared_ptr<Session>>> Dial(Endpoint remote, const KcpOptions& config = {},
                                             const SocketOptions& socket = {},
                                             CancelToken token = {}) {
    return engine_->DialKcp(remote, config, socket, token);
  }

  std::size_t dial_count() const noexcept { return engine_->dial_count(); }
  const ClientOptions& options() const noexcept { return engine_->options(); }
  void SetOptions(ClientOptions options) { engine_->SetOptions(std::move(options)); }
  StreamClient* engine() const noexcept { return engine_.get(); }

 private:
  explicit Client(std::shared_ptr<StreamClient> engine) : engine_(std::move(engine)) {}

  std::shared_ptr<StreamClient> engine_;
};

#endif  // UVPP_HAS_DNS

/// A KCP listener: one socket, one session per peer, demultiplexed by `conv`.
class Server final {
 public:
  static Result<std::shared_ptr<Server>> Listen(Loop* loop, const Endpoint& local,
                                               Handler handler, KcpOptions kcp = {},
                                               SocketOptions socket = {},
                                               ServerOptions options = {}) {
    Result<std::shared_ptr<StreamServer>> engine =
        StreamServer::ListenKcp(loop, local, std::move(handler), kcp, socket, options);
    if (!engine) {
      return Error(engine.error());
    }
    return std::shared_ptr<Server>(new Server(std::move(*engine)));
  }

  Task<Result<void>> Serve(CancelToken token = {}) { return engine_->Serve(token); }

  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace, CancelToken token = {}) {
    return engine_->Shutdown(grace, token);
  }
  Task<Result<StopReport>> Shutdown(CancelToken token = {}) { return engine_->Shutdown(token); }

  void Close() noexcept { engine_->Close(); }

  Endpoint local_endpoint() const noexcept { return engine_->local_endpoint(); }
  std::size_t connection_count() const noexcept { return engine_->connection_count(); }
  bool serving() const noexcept { return engine_->serving(); }
  SessionSet& sessions() noexcept { return engine_->sessions(); }
  const ServerOptions& options() const noexcept { return engine_->options(); }
  void SetOptions(ServerOptions options) noexcept { engine_->SetOptions(options); }
  StreamServer* engine() const noexcept { return engine_.get(); }

 private:
  explicit Server(std::shared_ptr<StreamServer> engine) : engine_(std::move(engine)) {}

  std::shared_ptr<StreamServer> engine_;
};

}  // namespace kcp
#endif  // UVPP_HAS_KCP

// --- udp ----------------------------------------------------------------------

namespace udp {

// No `Session`: a datagram has no identity beyond the address that sent it. The
// pair below is exactly the pair of things UDP has - a socket that receives, and a
// socket that asks and waits for an answer.
using Client = DatagramClient;
using Server = DatagramServer;
using ClientOptions = DatagramClientOptions;
using ServerOptions = DatagramServerOptions;
using Handler = DatagramServer::Handler;

}  // namespace udp

// --- http / ws ----------------------------------------------------------------

namespace http {

/// A connection that already finished (or received) a request line: what `Client`
/// and `Server` hand out and what a `Service` handler reads from.
using Session = Connection;

}  // namespace http

namespace ws {

/// The same thing `http::Session` is, seen after the 101: framing, control frames
/// and close codes instead of request/response.
using Session = Connection;

/// The server that serves WebSocket **is** `http::Server`: the upgrade happens in
/// `OnWebSocket`, and after the 101 both ends are a `ws::Connection`. A separate
/// class would only hide the HTTP half you still need for the handshake.
using Server = http::Server;

}  // namespace ws

}  // namespace uvpp

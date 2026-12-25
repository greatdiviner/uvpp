// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/transport/tls.h>
#include <uvpp/web/http_client.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/platform/url.h>
#include <uvpp/web/websocket.h>

#include <memory>
#include <string_view>

namespace uvpp {

namespace ws {

#if defined(UVPP_HAS_DNS)

// ---------------------------------------------------------------------------
// WebSocket client: URL in, frames out
// ---------------------------------------------------------------------------
//
// `ws::Dial` is the frame layer over a stream somebody else connected;
// `http::Server::OnWebSocket` is the server side of the same upgrade. This is the
// missing middle: one call from `ws://host/path` or `wss://host/path` to a
// `Connection`, with the connect (Happy Eyeballs), the TLS handshake, the SNI
// name, the `Host:` header and the upgrade request all filled in from the URL.
//
//     auto socket = co_await uvpp::ws::DialUrl(loop, "wss://example.com/feed");
//     if (socket) {
//       co_await (*socket)->WriteMessage(uvpp::ws::Opcode::kText, "hello");
//     }
//
// `handshake.host` / `handshake.target` default to the URL's authority and
// target; anything set explicitly wins, which is what a client behind a proxy or
// a virtual host needs.

// `handshake` / `options` are taken by reference and copied into the frame
// before the first suspension: a by-value coroutine parameter of a type that
// owns memory is destroyed twice by GCC 11 (see docs/DESIGN.md, "Coroutine
// parameter copies").
//
// There is deliberately **no default `{}` for `handshake`**: a defaulted aggregate
// argument is materialised in the *caller's* frame, and GCC 11 destroys such a
// temporary inside a `co_await` full-expression twice - a `std::string` member
// then frees its buffer twice (DESIGN §17.27). The two-string form below covers
// the common case without creating that temporary at the call site.
Task<Result<std::shared_ptr<Connection>>> DialUrl(Loop* loop, std::string_view url);
Task<Result<std::shared_ptr<Connection>>> DialUrl(Loop* loop, std::string_view url,
                                                 const HandshakeOptions& handshake,
                                                 std::shared_ptr<TlsContext> tls_context = {},
                                                 const Options& options = {},
                                                 CancelToken token = {});

/// Everything a `ws::Client` dials with. Per-dial overrides win.
struct ClientOptions {
  /// Default headers (Origin, Cookie, Authorization, ...) and the subprotocol the
  /// caller wants offered. `host`/`target` are filled from the URL per dial, so
  /// they are normally left empty here.
  HandshakeOptions handshake;
  /// Frame limits and `permessage-deflate`.
  Options connection;
  /// Required for `wss://`; ignored for `ws://`.
  std::shared_ptr<TlsContext> tls_context;
};

/// `ws::DialUrl` with the defaults attached - the client layer of WebSocket.
///
///     ws::ClientOptions options;
///     options.connection.deflate.enabled = true;
///     auto client = ws::Client::Create(loop, options);
///     auto socket = co_await (*client)->Dial("wss://example.com/feed");
///
/// There is no `ws::Server` on purpose: the server side is an upgrade inside
/// `http::Server` (`http::Service::OnWebSocket`), because a `ws://` connection is
/// an HTTP/1.1 connection that changed protocol. A `ws::Server` would have to
/// re-implement the HTTP half or hide it.
class UVPP_API Client final : public std::enable_shared_from_this<Client> {
 public:
  static Result<std::shared_ptr<Client>> Create(Loop* loop);
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options);

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  ~Client();

  /// Dials with `options()`.
  Task<Result<std::shared_ptr<Connection>>> Dial(std::string_view url, CancelToken token = {});
  /// Dials with |handshake| merged over the defaults (`host`/`target` still come
  /// from the URL when empty).
  Task<Result<std::shared_ptr<Connection>>> Dial(std::string_view url,
                                                const HandshakeOptions& handshake,
                                                CancelToken token = {});

  const ClientOptions& options() const noexcept { return options_; }
  void SetOptions(ClientOptions options) { options_ = std::move(options); }
  Loop* loop() const noexcept { return loop_; }

 private:
  Client(Loop* loop, ClientOptions options);

  Loop* loop_ = nullptr;
  ClientOptions options_;
};

#endif  // UVPP_HAS_DNS

}  // namespace ws

}  // namespace uvpp

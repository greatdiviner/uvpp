// uvpp - browser signaling transport: RFC 6455 WebSocket over TLS (WSS).
//
// SPDX-License-Identifier: MIT
//
// The signaling transport race (signaling_transport.h) covers native clients:
// QUIC and TLS-TCP. A browser page cannot open either, so the same signaling
// server is also reachable at `wss://host:443/ws` (or plain `ws://` on a
// private link) as a WebSocket. After the Upgrade the connection carries the
// exact same signaling frames — one binary WebSocket message per frame — over
// `transport::WsStreamAdapter` -> `signaling::Server::ServeStream`, so hello,
// Envelope encoding, ack/dedupe, keepalive and the offline queue are shared
// with native sessions; only the byte transport differs.
//
//     auto gateway = signaling::WssGateway::Create(loop, wss_options, server).value();
//     UVPP_GO(loop, gateway->Serve());
//
// Security: `wss` terminates TLS in the underlying `http::Server` (set
// `WssOptions::tls`), negotiates the `uvpp-signal` subprotocol (any other
// offer is refused before the 101 goes out) and, when
// `WssOptions::allowed_origins` is non-empty, rejects foreign Origins with 403.
// Credentials stay out of the URL: the browser sends the token in the first
// signaling message (`allocate_client_id` / `hello`), never in the query.

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/signaling.h>
#include <uvpp/signaling/signaling_transport.h>
#include <uvpp/transport/endpoint.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {

class Loop;
class TlsContext;

#if defined(UVPP_HAS_HTTP) && UVPP_HAS_HTTP && defined(UVPP_HAS_TRANSPORT_ADAPTERS) && \
    UVPP_HAS_TRANSPORT_ADAPTERS

namespace signaling {

/// How the browser-facing WebSocket listener is set up.
struct UVPP_API WssOptions {
  /// wss listener address (`Endpoint::AnyIpv4(443)` in production).
  Endpoint bind = Endpoint::AnyIpv4(0);
  /// Upgrade path matched exactly by the `http::Server`.
  std::string path = "/ws";
  /// `Sec-WebSocket-Protocol` the server requires and echoes. A browser that
  /// offers a different set (or none) is refused with 400 before the 101.
  std::string subprotocol = "uvpp-signal";
  /// Allowed `Origin:` values. Empty = any origin (development / private
  /// links); production must list the page origins.
  std::vector<std::string> allowed_origins;
  /// TLS certificate for `wss://`. Empty = plaintext `ws://` (private link,
  /// tests). Browsers require TLS outside localhost.
  std::shared_ptr<TlsContext> tls;
  /// Largest single WebSocket message (= one signaling frame) accepted.
  std::size_t max_message_bytes = kDefaultMaxMessageBytes;
  /// Graceful stop budget for the HTTP connections.
  std::chrono::milliseconds shutdown_grace{5000};
};

struct UVPP_API WssGatewayStats {
  /// Upgrades that reached the signaling server.
  std::uint64_t accepted = 0;
  /// Browser sessions open right now.
  std::uint64_t active = 0;
  /// Sessions that ran to completion (client left, error, or shutdown).
  std::uint64_t closed = 0;
  /// Upgrades refused by `ws::Accept` because of an unlisted/missing Origin.
  std::uint64_t upgrade_failed_origin = 0;
  /// Upgrades refused because `Sec-WebSocket-Protocol` did not offer `subprotocol`.
  std::uint64_t upgrade_failed_subprotocol = 0;
  /// Upgrades refused for any other HTTP/WebSocket handshake reason.
  std::uint64_t upgrade_failed_handshake = 0;
};

/// One browser-facing WebSocket listener feeding a `signaling::Server`.
///
/// Owns its own `http::Server` on the same `Loop` as the target (no extra
/// thread). Every successful Upgrade is wrapped in `transport::WsStreamAdapter`
/// and handed to `Server::ServeStream()`; the target's `Shutdown()` / session
/// callbacks apply unchanged.
class UVPP_API WssGateway final : public std::enable_shared_from_this<WssGateway> {
 public:
  /// Binds and listens; not serving until `Serve()`. `UV_ENOTSUP` when the
  /// build lacks HTTP/WebSocket; `UV_EINVAL` on an invalid path, subprotocol,
  /// bind endpoint or null target/loop.
  static Result<std::shared_ptr<WssGateway>> Create(Loop* loop, WssOptions options,
                                                    std::shared_ptr<Server> target);

  /// Accept loop of the underlying `http::Server`.
  Task<Result<void>> Serve(CancelToken token = {});
  /// Graceful stop of the WebSocket listener / connections. `grace < 0` uses
  /// `WssOptions::shutdown_grace`.
  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace = std::chrono::milliseconds{-1});
  /// Immediate close of listener and browser connections.
  void Close();

  Endpoint local_endpoint() const;
  WssGatewayStats stats() const;
  const WssOptions& options() const noexcept;

  ~WssGateway();

 private:
  WssGateway();
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace signaling
#endif  // UVPP_HAS_HTTP && UVPP_HAS_TRANSPORT_ADAPTERS

}  // namespace uvpp
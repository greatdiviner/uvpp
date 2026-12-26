// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/web/compress.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/web/http.h>
#include <uvpp/web/http_service.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/service.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/web/websocket.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/transport/tls.h>

namespace uvpp {

namespace http {

struct ServerOptions;
class RequestContext;
class Server;

// ---------------------------------------------------------------------------
// HTTP/1.1 server: listener + routing + keep-alive loop + TLS + upgrades
// ---------------------------------------------------------------------------
//
// The pieces below `Connection` that every service writes by hand: an accept
// loop with a connection cap, one keep-alive loop per connection with an idle
// deadline, a route table, error responses that are actually correct (405 with
// `Allow`, 413 when the body is over budget, 431 when the head is), graceful
// shutdown, and the WebSocket upgrade handoff.
//
// Deliberate choices:
//
//   * **Bodies are read before the handler runs, bounded by
//     `Limits::max_body_bytes`.** A handler that needs to stream a 10 GB upload
//     takes `connection()` and reads chunks itself; the default path is the one
//     that cannot be used to exhaust memory.
//   * **A handler that returns without responding gets a 500.** Silence on a
//     keep-alive connection is indistinguishable from a hang, and turning it into
//     a response keeps the connection reusable - and makes the bug visible.
//   * **`HEAD` falls back to the `GET` route** and suppresses the body while
//     keeping `Content-Length`, which is what RFC 9110 §9.3.2 asks for and what
//     clients actually expect.
//   * **No cookies, no middleware chain, no content negotiation.** Those are
//     policy; the route table is not the place to grow them.

struct ServerOptions {
  Limits limits{};

  /// Connections served at once. The accept loop stops accepting while at the
  /// cap instead of queueing without bound. This bounds connections still in
  /// the handshake (including half-open WebSocket handshakes, W-37) as well as
  /// established ones.
  std::size_t max_connections = 1024;

  /// New connections accepted per second (0 = unlimited). Connections over the
  /// budget are closed immediately; together with `max_connections` and
  /// `idle_timeout` this bounds handshake floods (W-37).
  std::size_t max_new_connections_per_second = 0;

  /// A keep-alive connection that sends nothing for this long is closed. Zero
  /// disables the idle deadline (a client that never speaks then holds a
  /// descriptor forever - leave it on unless you mean it). This bounds the gap
  /// between requests and the time to deliver a complete request head; the body
  /// has its own budget, `body_timeout`.
  std::chrono::milliseconds idle_timeout{60'000};

  /// Time allowed to deliver a request body once its head has been read. Zero
  /// disables it. Kept separate from `idle_timeout` on purpose: a slow upload
  /// and a silent keep-alive connection need different budgets (H-55).
  std::chrono::milliseconds body_timeout{30'000};

  /// Requests served on one connection before the server closes it (0 =
  /// unlimited). When set, the response carries `Keep-Alive: timeout=..,
  /// max=<total>` and the response that exhausts the budget says
  /// `Connection: close`.
  std::size_t max_requests_per_connection = 0;

  /// Send `Keep-Alive: timeout=<seconds>` (and `max=` when configured) on
  /// responses that leave the connection reusable. Default on; harmless for
  /// HTTP/1.1 and what HTTP/1.0 keep-alive clients look for.
  bool advertise_keep_alive = true;

  /// Default grace period for `Shutdown()`.
  std::chrono::milliseconds shutdown_grace{5'000};

  /// When set, every connection is wrapped in a `TlsStream` (HTTPS/WSS).
  std::shared_ptr<TlsContext> tls;

  /// Answer `Upgrade: websocket` requests (there must be a matching
  /// `OnWebSocket` route; otherwise the request falls through to the normal
  /// table and a plain 404).
  bool websocket = true;
  ws::Options websocket_options{};

  /// `Server:` header, sent unless the response sets its own.
  std::string server_header = "uvpp";

  /// Compress buffered responses when the peer asked for it. Off by default, and
  /// deliberately blind to the streaming path: a handler that writes its own
  /// chunks chooses its own coding. See `CompressionOptions` for the BREACH note.
  CompressionOptions compression{};
};

/// What a handler is given: the request, its body, and the way to answer.
///
/// One context per request; valid only until the handler returns.
class UVPP_API RequestContext {
 public:
  RequestContext(const RequestContext&) = delete;
  RequestContext& operator=(const RequestContext&) = delete;

  const Request& request() const noexcept { return *request_; }
  /// Path only, percent-encoded exactly as it arrived.
  std::string_view path() const noexcept { return path_; }
  /// Query string without `?`, or empty.
  std::string_view query() const noexcept { return query_; }
  /// Whole buffered body (empty when the request had none).
  std::string_view body() const noexcept { return body_; }
  /// Trailer fields parsed from the chunked request body, available once the
  /// handler runs. Empty when the request was not chunked or had no trailers.
  const Headers& trailers() const noexcept;
  /// For streaming out a large response, or reading an upload the framework did
  /// not buffer.
  Connection& connection() noexcept { return *connection_; }
  Loop* loop() const noexcept;
  /// `peer_name` of the transport, e.g. `127.0.0.1:53012`.
  std::string_view peer() const noexcept { return peer_; }
  /// True when the method was `HEAD` (the body is suppressed automatically).
  bool head_request() const noexcept { return head_request_; }
  /// True once a response was written (or a WebSocket upgraded the connection).
  bool responded() const noexcept { return responded_; }

  /// Status + body, `Content-Type` set when non-empty.
  Task<Result<void>> Respond(int status, std::string_view body,
                             std::string_view content_type = "text/plain; charset=utf-8",
                             CancelToken token = {});
  Task<Result<void>> RespondJson(int status, std::string_view json, CancelToken token = {});
  /// Full control over the head; the body is written with `Content-Length`.
  Task<Result<void>> Respond(const Response& head, std::string_view body, CancelToken token = {});
  /// Writes only the head (chunked unless `Content-Length` is set); the handler
  /// then uses `connection().WriteBody()` / `EndBody()`.
  Task<Result<void>> WriteHead(int status,
                               std::string_view content_type = "text/plain; charset=utf-8",
                               CancelToken token = {});
  /// Writes a fully caller-built response head (including status/reason,
  /// Content-Length/Content-Range and framing headers) without a body; the
  /// handler then streams with `connection().WriteBody()` / `EndBody()`.
  Task<Result<void>> WriteResponseHead(const Response& head, CancelToken token = {});

 private:
  friend class Server;

  RequestContext() = default;

  const ServerOptions* options_ = nullptr;
  const Request* request_ = nullptr;
  Connection* connection_ = nullptr;
  std::string path_;
  std::string query_;
  std::string body_;
  std::string peer_;
  /// Fills |out_body| and rewrites |head| when this response should be encoded.
  bool MaybeCompress(Response& head, std::string_view body, std::string* out_body) const;
  /// Adds `Keep-Alive` / forces `Connection: close` on the last allowed request.
  void ApplyKeepAlivePolicy(Response* head) const;

  bool head_request_ = false;
  bool responded_ = false;
  bool upgraded_ = false;
  /// Set by `Server` when this request uses the last slot of
  /// `max_requests_per_connection`.
  bool final_request_ = false;
};

/// The server layer: listener + sessions + keep-alive + limits + graceful stop.
///
/// Routing is *not* here - it is `http::Service`, the business layer: a pure
/// lookup table with no sockets, which can be built once, shared by several
/// servers and tested without a network. `Server` keeps a default service of its
/// own and forwards `OnGet`/`OnPost`/... to it, so the small case stays one
/// object; `UseService()` swaps in a shared one (docs/DESIGN.md, "Three layers").
class UVPP_API Server : public std::enable_shared_from_this<Server> {
 public:
  using Handler = Service::Handler;
  using UpgradeHandler = Service::UpgradeHandler;

  /// Binds and listens. The returned server is not serving yet: run `Serve()`.
  static Result<std::shared_ptr<Server>> Listen(Loop* loop, const Endpoint& local,
                                                ServerOptions options = {});

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  ~Server();

  // --- routes ----------------------------------------------------------------
  //
  // First match wins, in registration order. A path ending in `*` is a prefix
  // match (`/api/*` matches `/api/v1/x`), everything else is exact. Query strings
  // are not part of the match.

  // --- the service (the business layer this server dispatches to) -------------

  /// Replaces the internal service. Must be called before `Serve()`; the pointer
  /// is shared, so one `Service` can back several servers.
  void UseService(std::shared_ptr<Service> service);
  Service& service() noexcept { return *service_; }
  const Service& service() const noexcept { return *service_; }
  std::shared_ptr<Service> shared_service() const noexcept { return service_; }

  void On(Method method, std::string path, Handler handler);
  void OnGet(std::string path, Handler handler);
  void OnHead(std::string path, Handler handler);
  void OnPost(std::string path, Handler handler);
  void OnPut(std::string path, Handler handler);
  void OnDel(std::string path, Handler handler);
  void OnAny(std::string path, Handler handler);
  void OnWebSocket(std::string path, UpgradeHandler handler);

  // --- lifecycle -------------------------------------------------------------

  /// The accept loop. One connection at a time is dispatched to its own
  /// coroutine; returns when the listener stops (any accept error ends the loop).
  Task<Result<void>> Serve(CancelToken token = {});

  /// `http.Server.Shutdown` shape: stop accepting, half-close every connection,
  /// wait for the last handler, then force what is left.
  Task<Result<StopReport>> Shutdown(std::chrono::milliseconds grace, CancelToken token = {});
  Task<Result<StopReport>> Shutdown(CancelToken token = {}) {
    return Shutdown(options_.shutdown_grace, token);
  }

  /// Hard stop: closes the listener and every live connection now.
  void Close() noexcept;

  Endpoint local_endpoint() const noexcept { return local_; }
  /// Live connections - the same name and meaning as
  /// `StreamServer::connection_count()`.
  std::size_t connection_count() const noexcept { return sessions_.size(); }
  /// 3.22 spelling.
  std::size_t ConnectionCount() const noexcept { return connection_count(); }
  SessionSet& sessions() noexcept { return sessions_; }
  const ServerOptions& options() const noexcept { return options_; }

 private:
  Server(Loop* loop, Endpoint local, ServerOptions options,
         std::shared_ptr<TcpListener> listener);

  Task<void> HandleConnection(std::shared_ptr<Stream> raw);

  Loop* loop_;
  Endpoint local_;
  ServerOptions options_;
  std::shared_ptr<TcpListener> listener_;
  SessionSet sessions_;
  std::shared_ptr<Service> service_;
  bool serving_ = false;
  std::chrono::steady_clock::time_point rate_window_{};
  std::size_t rate_count_ = 0;
};

}  // namespace http

}  // namespace uvpp

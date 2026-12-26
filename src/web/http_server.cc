// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/http_server.h>
#include <uvpp/transport/tls.h>

#include <uv.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>

namespace uvpp {

namespace http {

namespace {

struct TargetParts {
  std::string path = "/";
  std::string query;
};

/// The request target, in the three shapes a server must accept: origin-form
/// (`/path?q`), absolute-form (`http://host/path`, what a proxy sends) and `*`.
/// Rejects targets whose path percent-decodes badly (`%zz`, `%00`) or contains
/// a `..` segment after one decode. Routing only ever sees literal paths, so
/// this is a second line of defence: `/a/../etc/passwd` and `/%2e%2e/etc/passwd`
/// are 400 instead of reaching a handler by surprise. Double-encoded input
/// (`%252e%252e`) decodes once to `%2e%2e` - a literal segment, never `..`.
bool IsSafeTargetPath(std::string_view path) {
  Result<std::string> decoded = PercentDecode(path);
  if (!decoded) return false;
  const std::string& value = *decoded;
  std::size_t start = 0;
  while (start <= value.size()) {
    const std::size_t slash = value.find('/', start);
    const std::string_view segment =
        slash == std::string::npos ? std::string_view(value).substr(start)
                                   : std::string_view(value).substr(start, slash - start);
    if (segment == "..") return false;
    if (slash == std::string::npos) break;
    start = slash + 1;
  }
  return true;
}

TargetParts SplitTarget(std::string_view target) {
  TargetParts out;
  if (target.empty()) return out;
  if (target == "*") {
    out.path = "*";
    return out;
  }
  const std::size_t scheme = target.find("://");
  if (scheme != std::string_view::npos) {
    const std::size_t slash = target.find('/', scheme + 3);
    target = slash == std::string_view::npos ? std::string_view("/") : target.substr(slash);
  }
  const std::size_t question = target.find('?');
  if (question != std::string_view::npos) {
    out.path = std::string(target.substr(0, question));
    out.query = std::string(target.substr(question + 1));
  } else {
    out.path = std::string(target);
  }
  if (out.path.empty()) out.path = "/";
  return out;
}

bool StatusAllowsBody(int status) noexcept {
  return !(status == 101 || status == 204 || status == 304 || (status >= 100 && status < 200));
}

/// A framing failure has an HTTP status that says what went wrong, and sending it
/// lets a client tell "my request was too big" from "the server is broken".
int StatusForHeadError(int code) noexcept {
  switch (code) {
    case UV_ENAMETOOLONG:
      return 414;  // URI Too Long (start line over budget)
    case UV_EMSGSIZE:
      return 431;  // Request Header Fields Too Large
    case UV_EPROTO:
    case UV_EINVAL:
      return 400;
    case UV_ENOMEM:
      return 503;
    default:
      return 400;
  }
}

/// After sending an error response that closes the connection, unread request
/// bytes may still sit in the kernel receive buffer. Closing with unread data
/// makes TCP emit RST, which can discard the response before the peer reads it
/// (especially over TLS). Drain briefly until the peer closes or goes idle.
Task<void> DrainInboundErrorClose(std::shared_ptr<Stream> stream) {
  if (!stream || !stream->IsOpen()) co_return;
  auto idle = std::make_unique<Deadline>(stream->loop(), std::chrono::milliseconds(50));
  CancelToken token = idle->Token();
  std::size_t total = 0;
  while (stream->IsOpen() && total < 256 * 1024) {
    Result<std::string> chunk = co_await stream->Read(token);
    if (!chunk) break;
    if (chunk->empty()) break;
    total += chunk->size();
  }
}

}  // namespace

// --- RequestContext ---------------------------------------------------------

Loop* RequestContext::loop() const noexcept {
  if (connection_ == nullptr || !connection_->stream()) return nullptr;
  return connection_->stream()->loop();
}

Task<Result<void>> RequestContext::Respond(int status, std::string_view body,
                                           std::string_view content_type, CancelToken token) {
  Response head;
  head.status = status;
  head.reason = StatusText(status);
  if (!content_type.empty()) head.headers.Set("Content-Type", std::string(content_type));
  Result<void> responded = co_await Respond(head, body, token);
  co_return responded;
}

const Headers& RequestContext::trailers() const noexcept {
  static const Headers empty;
  return connection_ != nullptr ? connection_->trailers() : empty;
}

bool RequestContext::MaybeCompress(Response& head, std::string_view body,
                                   std::string* out_body) const {
  if (options_ == nullptr || !options_->compression.enabled) return false;
  if (request_ == nullptr) return false;
  if (body.size() < options_->compression.min_bytes) return false;
  if (head.status == 204 || head.status == 206 || head.status == 304) return false;
  if (head.headers.Has("Content-Encoding") || head.headers.Has("Transfer-Encoding") ||
      head.headers.Has("Content-Range")) {
    return false;
  }
  if (const std::string* type = head.headers.Get("Content-Type");
      type != nullptr && IsCompressedMediaType(*type)) {
    return false;
  }
  const std::string* accept = request_->headers.Get("Accept-Encoding");
  if (accept == nullptr) return false;
  const std::vector<ContentCodec> candidates = NegotiateEncoding(*accept);
  for (ContentCodec codec : candidates) {
    Result<std::string> encoded = Compress(codec, body, options_->compression.level);
    if (!encoded) continue;
    *out_body = std::move(*encoded);
    head.headers.Set("Content-Encoding", std::string(ContentCodecName(codec)));
    if (const std::string* vary = head.headers.Get("Vary")) {
      // `Vary` is a comma list of field names, and `Vary: *` already covers us.
      if (!ContainsToken(*vary, "accept-encoding") && Trim(*vary) != "*") {
        head.headers.Set("Vary", *vary + ", Accept-Encoding");
      }
    } else {
      head.headers.Set("Vary", "Accept-Encoding");
    }
    return true;
  }
  return false;
}

Task<Result<void>> RequestContext::RespondJson(int status, std::string_view json,
                                               CancelToken token) {
  Result<void> responded = co_await Respond(status, json, "application/json", token);
  co_return responded;
}

void RequestContext::ApplyKeepAlivePolicy(Response* head) const {
  if (options_ == nullptr || head == nullptr) return;
  if (final_request_) {
    if (head->status < 400 && !head->headers.Has("Connection")) {
      head->headers.Set("Connection", "close");
    }
    return;
  }
  if (!options_->advertise_keep_alive || options_->idle_timeout.count() <= 0) return;
  if (head->status >= 400 || head->headers.Has("Keep-Alive") ||
      head->headers.Has("Connection")) {
    return;
  }
  if (request_ != nullptr) {
    const std::string* connection = request_->headers.Get("Connection");
    if (connection != nullptr && ContainsToken(*connection, "close")) return;
  }
  long long seconds = (options_->idle_timeout.count() + 999) / 1000;
  if (seconds < 1) seconds = 1;
  std::string value = "timeout=" + std::to_string(seconds);
  if (options_->max_requests_per_connection > 0) {
    value += ", max=" + std::to_string(options_->max_requests_per_connection);
  }
  head->headers.Set("Keep-Alive", value);
}

Task<Result<void>> RequestContext::Respond(const Response& head, std::string_view body,
                                           CancelToken token) {
  if (responded_ || connection_ == nullptr) co_return Error(UV_EALREADY);
  Response out = head;
  if (out.reason.empty()) out.reason = StatusText(out.status);
  if (options_ != nullptr && !options_->server_header.empty() && !out.headers.Has("Server")) {
    out.headers.Set("Server", options_->server_header);
  }
  ApplyKeepAlivePolicy(&out);
  if (!IsValidHeaders(out.headers)) co_return Error(UV_EINVAL);
  responded_ = true;

  // Encoded bodies are built into a local, never written inline: a std::string
  // bound inside a `co_await` full-expression is exactly the lifetime GCC 11 gets
  // wrong (docs/DESIGN.md, "GCC 11 coroutine caveats").
  std::string encoded;
  if (MaybeCompress(out, body, &encoded)) {
    body = encoded;
  }

  if (!head_request_) {
    Result<void> written = co_await connection_->WriteResponse(out, body, token);
    co_return written;
  }

  // HEAD: the head must carry the length the GET would have produced, but no body
  // follows. `WriteResponseHead` is enough - the write state is reset by the next
  // head, so there is nothing to terminate.
  if (StatusAllowsBody(out.status) && !out.headers.Has("Content-Length") &&
      !out.headers.Has("Transfer-Encoding")) {
    out.headers.Set("Content-Length", std::to_string(body.size()));
  }
  Result<void> written = co_await connection_->WriteResponseHead(out, token);
  co_return written;
}

Task<Result<void>> RequestContext::WriteResponseHead(const Response& head, CancelToken token) {
  if (responded_ || connection_ == nullptr) co_return Error(UV_EALREADY);
  Response out = head;
  if (options_ != nullptr && !options_->server_header.empty() && !out.headers.Has("Server")) {
    out.headers.Set("Server", options_->server_header);
  }
  ApplyKeepAlivePolicy(&out);
  responded_ = true;
  auto awaited = co_await connection_->WriteResponseHead(out, token);
  co_return awaited;
}

Task<Result<void>> RequestContext::WriteHead(int status, std::string_view content_type,
                                             CancelToken token) {
  if (responded_ || connection_ == nullptr) co_return Error(UV_EALREADY);
  Response head;
  head.status = status;
  head.reason = StatusText(status);
  if (!content_type.empty()) head.headers.Set("Content-Type", std::string(content_type));
  if (options_ != nullptr && !options_->server_header.empty() && !head.headers.Has("Server")) {
    head.headers.Set("Server", options_->server_header);
  }
  ApplyKeepAlivePolicy(&head);
  responded_ = true;
  Result<void> written = co_await connection_->WriteResponseHead(head, token);
  co_return written;
}

// --- Server -----------------------------------------------------------------

Server::Server(Loop* loop, Endpoint local, ServerOptions options,
               std::shared_ptr<TcpListener> listener)
    : loop_(loop),
      local_(local),
      options_(std::move(options)),
      listener_(std::move(listener)),
      service_(std::make_shared<Service>()) {}

Server::~Server() = default;

Result<std::shared_ptr<Server>> Server::Listen(Loop* loop, const Endpoint& local,
                                               ServerOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  Result<std::shared_ptr<TcpListener>> listener = TcpListener::Listen(local);
  if (!listener) return Error(listener.error());
  Endpoint bound = (*listener)->handle()->Local();
  std::shared_ptr<Server> server(new Server(loop, bound, std::move(options), *listener));
  return server;
}

void Server::UseService(std::shared_ptr<Service> service) {
  if (service) {
    service_ = std::move(service);
  }
}

void Server::On(Method method, std::string path, Handler handler) {
  service_->On(method, std::move(path), std::move(handler));
}

void Server::OnGet(std::string path, Handler handler) {
  service_->OnGet(std::move(path), std::move(handler));
}

void Server::OnHead(std::string path, Handler handler) {
  service_->OnHead(std::move(path), std::move(handler));
}

void Server::OnPost(std::string path, Handler handler) {
  service_->OnPost(std::move(path), std::move(handler));
}

void Server::OnPut(std::string path, Handler handler) {
  service_->OnPut(std::move(path), std::move(handler));
}

void Server::OnDel(std::string path, Handler handler) {
  service_->OnDel(std::move(path), std::move(handler));
}

void Server::OnAny(std::string path, Handler handler) {
  service_->OnAny(std::move(path), std::move(handler));
}

void Server::OnWebSocket(std::string path, UpgradeHandler handler) {
  service_->OnWebSocket(std::move(path), std::move(handler));
}

Task<Result<void>> Server::Serve(CancelToken token) {
  std::shared_ptr<Server> self = shared_from_this();
  serving_ = true;
  auto handler = [self](std::shared_ptr<Stream> stream) -> Task<void> {
    co_await self->HandleConnection(std::move(stream));
  };
  co_await uvpp::Serve(std::static_pointer_cast<Listener>(listener_), sessions_, handler, token);
  serving_ = false;
  co_return Result<void>();
}

Task<Result<StopReport>> Server::Shutdown(std::chrono::milliseconds grace, CancelToken token) {
  std::shared_ptr<Server> self = shared_from_this();
  // A local, not `co_return co_await`: see the GCC 11 note in src/ws_client.cc.
  Result<StopReport> report = co_await uvpp::GracefulStop(listener_, sessions_, grace, token);
  co_return report;
}

void Server::Close() noexcept {
  if (listener_) listener_->Close();
  sessions_.CloseAll();
}

Task<void> Server::HandleConnection(std::shared_ptr<Stream> raw) {
  std::shared_ptr<Server> self = shared_from_this();
  std::shared_ptr<Stream> stream = std::move(raw);
  if (!stream || !stream->IsOpen()) co_return;
  const std::string peer = stream->PeerName();

  if (options_.max_connections != 0 && sessions_.size() > options_.max_connections) {
    stream->Close();
    co_return;
  }
  if (options_.max_new_connections_per_second != 0) {
    const auto now = std::chrono::steady_clock::now();
    if (rate_window_.time_since_epoch().count() == 0 || now - rate_window_ >= std::chrono::seconds(1)) {
      rate_window_ = now;
      rate_count_ = 0;
    }
    if (++rate_count_ > options_.max_new_connections_per_second) {
      stream->Close();
      co_return;
    }
  }

#if defined(UVPP_HAS_TLS)
  if (options_.tls) {
    int error = 0;
    std::shared_ptr<TlsStream> tls = TlsStream::Create(stream, options_.tls, &error);
    if (!tls) {
      stream->Close();
      co_return;
    }
    Result<void> handshake = co_await tls->Handshake();
    if (!handshake) {
      tls->Close();
      co_return;
    }
    stream = std::move(tls);
  }
#endif

  std::shared_ptr<Connection> connection = Connection::Create(stream, options_.limits);
  if (!connection) {
    stream->Close();
    co_return;
  }

  bool error_close = false;
  std::size_t served = 0;
  while (stream->IsOpen()) {
    if (sessions_.stopping()) {
      Response head;
      head.status = 503;
      head.reason = StatusText(503);
      head.headers.Set("Connection", "close");
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      co_await connection->WriteResponse(head, StatusText(503));
      error_close = true;
      break;
    }

    // Nothing whose lifetime is branch-specific may span the suspension point:
    // GCC 11 lowers the cleanups of `cond ? a() : T{}` inside a coroutine frame
    // into code that can run on the wrong path after a resume, so the token is
    // always built into a local first. Same family as the `co_return co_await`
    // note in src/ws_client.cc.
    std::unique_ptr<Deadline> idle;
    CancelToken idle_token;
    if (options_.idle_timeout.count() > 0) {
      idle = std::make_unique<Deadline>(stream->loop(), options_.idle_timeout);
      idle_token = idle->Token();
    }
    Result<Request> read = co_await connection->ReadRequest(idle_token);
    if (!read) {
      const int code = read.error();
      if (code != UV_EOF && code != UV_ECANCELED && stream->IsOpen()) {
        Response head;
        head.status = StatusForHeadError(code);
        head.reason = StatusText(head.status);
        head.headers.Set("Connection", "close");
        head.headers.Set("Content-Type", "text/plain; charset=utf-8");
        co_await connection->WriteResponse(head, StatusText(head.status));
        error_close = true;
      }
      break;
    }
    Request request = std::move(*read);
    const std::vector<std::string> hosts = request.headers.GetAll("Host");
    const bool bad_host =
        request.minor_version >= 1
            ? (hosts.size() != 1 || hosts[0].empty() ||
               hosts[0].find(',') != std::string::npos)
            : hosts.size() > 1;
    if (bad_host) {
      Response head;
      head.status = 400;
      head.reason = StatusText(400);
      head.headers.Set("Connection", "close");
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      co_await connection->WriteResponse(head, "Bad Request");
      error_close = true;
      break;
    }
    const TargetParts target = SplitTarget(request.target);
    if (!IsSafeTargetPath(target.path)) {
      Response head;
      head.status = 400;
      head.reason = StatusText(400);
      head.headers.Set("Connection", "close");
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      co_await connection->WriteResponse(head, "Bad Request");
      error_close = true;
      break;
    }

    // A client that sends `Expect: 100-continue` waits for the interim response
    // before it sends the body; reading the body first would deadlock both sides.
    const std::string* expect = request.headers.Get("Expect");
    if (expect != nullptr && !Trim(*expect).empty() && !ContainsToken(*expect, "100-continue")) {
      // RFC 9110 §10.1.1: an expectation we do not implement is answered 417,
      // not silently ignored.
      Response head;
      head.status = 417;
      head.reason = StatusText(417);
      head.headers.Set("Connection", "close");
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      co_await connection->WriteResponse(head, StatusText(417));
      error_close = true;
      break;
    }
    if (expect != nullptr && ContainsToken(*expect, "100-continue") && connection->body_pending()) {
      Result<void> interim = co_await connection->WriteContinue();
      if (!interim) break;
    }

    std::string body;
    if (connection->body_pending()) {
      // Body delivery gets its own budget: a slow uploader must not be able to
      // hold a connection by trickling the body after a fast head (H-55).
      std::unique_ptr<Deadline> body_deadline;
      CancelToken body_token;
      if (options_.body_timeout.count() > 0) {
        body_deadline = std::make_unique<Deadline>(stream->loop(), options_.body_timeout);
        body_token = body_deadline->Token();
      }
      Result<std::string> buffered = co_await connection->ReadBody(body_token);
      if (!buffered) {
        Response head;
        if (buffered.error() == UV_EMSGSIZE) {
          head.status = 413;
        } else if (buffered.error() == UV_ECANCELED) {
          head.status = 408;  // Request Timeout: body budget exhausted
        } else {
          head.status = 400;
        }
        head.reason = StatusText(head.status);
        head.headers.Set("Connection", "close");
        head.headers.Set("Content-Type", "text/plain; charset=utf-8");
        co_await connection->WriteResponse(head, StatusText(head.status));
        error_close = true;
        break;
      }
      body = std::move(*buffered);
    }

    // --- WebSocket upgrade ---------------------------------------------------
    const std::string* upgrade_header = request.headers.Get("Upgrade");
    const std::string* connection_header = request.headers.Get("Connection");
    const bool wants_upgrade =
        options_.websocket && upgrade_header != nullptr && ContainsToken(*upgrade_header, "websocket") &&
        connection_header != nullptr && ContainsToken(*connection_header, "upgrade");
    const bool websocket_shaped =
        upgrade_header != nullptr || request.headers.Has("Sec-WebSocket-Key") ||
        request.headers.Has("Sec-WebSocket-Version") ||
        request.headers.Has("Sec-WebSocket-Protocol") ||
        request.headers.Has("Sec-WebSocket-Extensions");
    if (options_.websocket && (wants_upgrade || websocket_shaped)) {
      const Service::Match upgrade = service_->ResolveUpgrade(target.path);
      if (upgrade.upgrade != nullptr) {
        Result<std::shared_ptr<ws::Connection>> upgraded =
            co_await ws::Accept(*connection, request, options_.websocket_options);
        if (upgraded) {
          RequestContext ctx;
          ctx.options_ = &options_;
          ctx.request_ = &request;
          ctx.connection_ = connection.get();
          ctx.path_ = target.path;
          ctx.query_ = target.query;
          // A WebSocket handshake (W-26) has no use for a request body: it was
          // drained above so the next bytes on the wire are frames, and it is
          // deliberately dropped here rather than handed to the frame layer.
          body.clear();
          ctx.body_.clear();
          ctx.peer_ = peer;
          ctx.responded_ = true;
          ctx.upgraded_ = true;
          co_await (*upgrade.upgrade)(ctx, *upgraded);
          std::shared_ptr<ws::Connection> framed = *upgraded;
          if (!framed->closed()) {
            const Result<void> closed = co_await framed->WriteClose(1000);
            (void)closed;
          }
        }
        break;  // the connection is out of HTTP either way
      }
      // No upgrade route: answer like any other unknown path (404 below).
    }

    // CONNECT establishes an opaque tunnel, which this HTTP/1.1 server does
    // not implement. Reject it explicitly with 405 instead of parsing the
    // authority-form target as a path and answering 404.
    if (request.method == Method::kConnect) {
      Response head;
      head.status = 405;
      head.reason = StatusText(405);
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      if (!options_.server_header.empty()) head.headers.Set("Server", options_.server_header);
      head.headers.Set("Connection", "close");
      co_await connection->WriteResponse(head, "Method Not Allowed");
      co_return;
    }

    // --- routing (the service layer decides, this layer only writes) ---------
    //
    // `Resolve` already folded the HEAD->GET fallback and the 404/405 decision
    // into its answer, so the two layers cannot disagree about which one it is.
    const Service::Match match = service_->Resolve(request.method, target.path);
    if (match.handler == nullptr) {
      const bool not_allowed = match.method_not_allowed();
      const int status = not_allowed ? 405 : 404;
      Response head;
      head.reason = StatusText(status);
      head.status = status;
      if (not_allowed && !match.allow.empty()) head.headers.Set("Allow", match.allow);
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      if (!options_.server_header.empty()) head.headers.Set("Server", options_.server_header);
      if (options_.advertise_keep_alive && options_.idle_timeout.count() > 0) {
        long long seconds = (options_.idle_timeout.count() + 999) / 1000;
        if (seconds < 1) seconds = 1;
        std::string value = "timeout=" + std::to_string(seconds);
        if (options_.max_requests_per_connection > 0) {
          value += ", max=" + std::to_string(options_.max_requests_per_connection);
        }
        head.headers.Set("Keep-Alive", value);
      }
      const char* text = not_allowed ? "Method Not Allowed" : "Not Found";
      co_await connection->WriteResponse(head, text);
      ++served;
      if (options_.max_requests_per_connection > 0 &&
          served >= options_.max_requests_per_connection) {
        break;
      }
      if (!connection->keep_alive()) error_close = true;
      if (!connection->keep_alive() || sessions_.stopping()) break;
      continue;
    }

    RequestContext ctx;
    ctx.options_ = &options_;
    ctx.request_ = &request;
    ctx.connection_ = connection.get();
    ctx.path_ = target.path;
    ctx.query_ = target.query;
    ctx.body_ = std::move(body);
    ctx.peer_ = peer;
    ctx.head_request_ = request.method == Method::kHead;
    ctx.final_request_ = options_.max_requests_per_connection > 0 &&
                         served + 1 >= options_.max_requests_per_connection;

    co_await (*match.handler)(ctx);
    ++served;

    if (!ctx.responded_) {
      // Silence is treated as a bug, not as "no content": a keep-alive connection
      // with no response is indistinguishable from a hang.
      Response head;
      head.status = 500;
      head.reason = StatusText(500);
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      head.headers.Set("Connection", "close");
      if (!options_.server_header.empty()) head.headers.Set("Server", options_.server_header);
      co_await connection->WriteResponse(head, "handler returned without a response");
      error_close = true;
      break;
    }
    if (options_.max_requests_per_connection > 0 &&
        served >= options_.max_requests_per_connection) {
      break;
    }
    if (!connection->keep_alive() || sessions_.stopping()) break;
  }

  if (stream->IsOpen()) {
    // Flush queued bytes before tearing down the transport. Closing immediately
    // can truncate the final 4xx/5xx response when its ciphertext is still in
    // the write queue; calling Shutdown() here would also race a peer that has
    // already closed (and can raise SIGPIPE on the write path), so drain is the
    // safe upper bound.
    Result<void> drained = co_await stream->Drain(0);
    (void)drained;
    if (error_close) co_await DrainInboundErrorClose(stream);
    if (stream->IsOpen()) {
#if defined(UVPP_HAS_TLS)
      // TLS 优雅关闭：先发 close_notify 并刷出，再 FIN（T-06 / S-11）。
      if (dynamic_cast<TlsStream*>(stream.get()) != nullptr) {
        auto notified = co_await stream->Shutdown();
      }
#endif
      if (stream->IsOpen()) stream->Close();
    }
  }
}

}  // namespace http

}  // namespace uvpp

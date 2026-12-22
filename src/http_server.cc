// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/http_server.h>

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

std::string NormalizeRoutePath(std::string path, bool* prefix) {
  *prefix = !path.empty() && path.back() == '*';
  if (*prefix) path.pop_back();
  if (path.empty() || path.front() != '/') path.insert(path.begin(), '/');
  if (path.size() > 1 && path.back() == '/') path.pop_back();
  return path;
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

bool RequestContext::MaybeCompress(Response& head, std::string_view body,
                                   std::string* out_body) const {
  if (options_ == nullptr || !options_->compression.enabled) return false;
  if (request_ == nullptr) return false;
  if (body.size() < options_->compression.min_bytes) return false;
  if (head.status == 204 || head.status == 304) return false;
  if (head.headers.Has("Content-Encoding") || head.headers.Has("Transfer-Encoding")) return false;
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

Task<Result<void>> RequestContext::Respond(const Response& head, std::string_view body,
                                           CancelToken token) {
  if (responded_ || connection_ == nullptr) co_return Error(UV_EALREADY);
  Response out = head;
  if (out.reason.empty()) out.reason = StatusText(out.status);
  if (options_ != nullptr && !options_->server_header.empty() && !out.headers.Has("Server")) {
    out.headers.Set("Server", options_->server_header);
  }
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
  responded_ = true;
  Result<void> written = co_await connection_->WriteResponseHead(head, token);
  co_return written;
}

// --- Server -----------------------------------------------------------------

Server::Server(Loop* loop, Endpoint local, ServerOptions options,
               std::shared_ptr<TcpListener> listener)
    : loop_(loop), local_(local), options_(std::move(options)), listener_(std::move(listener)) {}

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

void Server::On(Method method, std::string path, Handler handler) {
  Route route;
  route.method = method;
  route.path = NormalizeRoutePath(std::move(path), &route.prefix);
  route.handler = std::move(handler);
  routes_.push_back(std::move(route));
}

void Server::OnGet(std::string path, Handler handler) {
  On(Method::kGet, std::move(path), std::move(handler));
}

void Server::OnHead(std::string path, Handler handler) {
  On(Method::kHead, std::move(path), std::move(handler));
}

void Server::OnPost(std::string path, Handler handler) {
  On(Method::kPost, std::move(path), std::move(handler));
}

void Server::OnPut(std::string path, Handler handler) {
  On(Method::kPut, std::move(path), std::move(handler));
}

void Server::OnDel(std::string path, Handler handler) {
  On(Method::kDelete, std::move(path), std::move(handler));
}

void Server::OnAny(std::string path, Handler handler) {
  Route route;
  route.any_method = true;
  route.path = NormalizeRoutePath(std::move(path), &route.prefix);
  route.handler = std::move(handler);
  routes_.push_back(std::move(route));
}

void Server::OnWebSocket(std::string path, UpgradeHandler handler) {
  UpgradeRoute route;
  route.path = NormalizeRoutePath(std::move(path), &route.prefix);
  route.handler = std::move(handler);
  upgrades_.push_back(std::move(route));
}

const Server::Route* Server::Find(Method method, std::string_view path) const {
  for (const Route& route : routes_) {
    if (!route.any_method && route.method != method) continue;
    const bool match = route.prefix ? path.size() >= route.path.size() &&
                                          path.compare(0, route.path.size(), route.path) == 0
                                    : path == route.path;
    if (match) return &route;
  }
  return nullptr;
}

const Server::UpgradeRoute* Server::FindUpgrade(std::string_view path) const {
  for (const UpgradeRoute& route : upgrades_) {
    const bool match = route.prefix ? path.size() >= route.path.size() &&
                                          path.compare(0, route.path.size(), route.path) == 0
                                    : path == route.path;
    if (match) return &route;
  }
  return nullptr;
}

std::string Server::AllowHeader(std::string_view path) const {
  std::string allow;
  auto add = [&allow](std::string_view text) {
    if (allow.find(text) != std::string::npos) return;
    if (!allow.empty()) allow.append(", ");
    allow.append(text);
  };
  for (const Route& route : routes_) {
    const bool match = route.prefix ? path.size() >= route.path.size() &&
                                          path.compare(0, route.path.size(), route.path) == 0
                                    : path == route.path;
    if (!match) continue;
    if (route.any_method) {
      for (Method method : {Method::kGet, Method::kHead, Method::kPost, Method::kPut,
                            Method::kDelete, Method::kOptions, Method::kPatch}) {
        add(MethodText(method));
      }
    } else {
      add(MethodText(route.method));
    }
  }
  return allow;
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

  while (stream->IsOpen()) {
    if (sessions_.stopping()) {
      Response head;
      head.status = 503;
      head.reason = StatusText(503);
      head.headers.Set("Connection", "close");
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      co_await connection->WriteResponse(head, StatusText(503));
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
      }
      break;
    }
    Request request = std::move(*read);
    const TargetParts target = SplitTarget(request.target);

    // A client that sends `Expect: 100-continue` waits for the interim response
    // before it sends the body; reading the body first would deadlock both sides.
    const std::string* expect = request.headers.Get("Expect");
    if (expect != nullptr && ContainsToken(*expect, "100-continue") && connection->body_pending()) {
      Result<void> interim = co_await connection->WriteContinue();
      if (!interim) break;
    }

    std::string body;
    if (connection->body_pending()) {
      Result<std::string> buffered = co_await connection->ReadBody();
      if (!buffered) {
        Response head;
        head.status = buffered.error() == UV_EMSGSIZE ? 413 : 400;
        head.reason = StatusText(head.status);
        head.headers.Set("Connection", "close");
        head.headers.Set("Content-Type", "text/plain; charset=utf-8");
        co_await connection->WriteResponse(head, StatusText(head.status));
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
    if (wants_upgrade) {
      const UpgradeRoute* route = FindUpgrade(target.path);
      if (route != nullptr) {
        Result<std::shared_ptr<ws::Connection>> upgraded =
            co_await ws::Accept(*connection, request, options_.websocket_options);
        if (upgraded) {
          RequestContext ctx;
          ctx.options_ = &options_;
          ctx.request_ = &request;
          ctx.connection_ = connection.get();
          ctx.path_ = target.path;
          ctx.query_ = target.query;
          ctx.body_ = std::move(body);
          ctx.peer_ = peer;
          ctx.responded_ = true;
          ctx.upgraded_ = true;
          co_await route->handler(ctx, *upgraded);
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

    // --- routing -------------------------------------------------------------
    const Route* route = Find(request.method, target.path);
    bool head_fallback = false;
    if (route == nullptr && request.method == Method::kHead) {
      route = Find(Method::kGet, target.path);
      head_fallback = route != nullptr;
    }

    if (route == nullptr) {
      const std::string allow = AllowHeader(target.path);
      Response head;
      head.reason = StatusText(allow.empty() ? 404 : 405);
      head.status = allow.empty() ? 404 : 405;
      if (!allow.empty()) head.headers.Set("Allow", allow);
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      if (!options_.server_header.empty()) head.headers.Set("Server", options_.server_header);
      const char* text = allow.empty() ? "Not Found" : "Method Not Allowed";
      co_await connection->WriteResponse(head, text);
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
    ctx.head_request_ = head_fallback || request.method == Method::kHead;

    co_await route->handler(ctx);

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
      break;
    }
    if (!connection->keep_alive() || sessions_.stopping()) break;
  }

  if (stream->IsOpen()) stream->Close();
}

}  // namespace http

}  // namespace uvpp

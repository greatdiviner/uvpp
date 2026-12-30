// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/http_server.h>
#include <uvpp/transport/tls.h>

#include <uv.h>

#include <uvpp/observability/log.h>
#include <uvpp/transport/tcp_stream.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <utility>

namespace uvpp {

namespace http {

namespace {

struct TargetParts {
  // Views into the request target that the caller is already holding: splitting
  // used to allocate a string (sometimes two) per request on the hot path.
  std::string_view path = "/";
  std::string_view query;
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
    out.path = target.substr(0, question);
    out.query = target.substr(question + 1);
  } else {
    out.path = target;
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

/// 请求级别的访问记录作用域：任何出口（`break` / `continue` / `co_return`）
/// 都会把这一条请求结算一次，所以框架自己生成的 4xx/5xx 不会漏计。
class AccessScope {
 public:
  // The three strings an AccessRecord carries (`peer`, `method`, `target`) are
  // kept as views here and only copied when a log sink is actually installed.
  // With `log_requests == false` and no `access_log` callback -- the defaults --
  // the old code still copied all three for every request and then dropped them.
  AccessScope(Server* server, std::shared_ptr<Connection> connection, std::string_view peer,
              const Request& request, std::size_t request_index,
              std::chrono::steady_clock::time_point started)
      : server_(server),
        connection_(std::move(connection)),
        peer_(peer),
        method_(request.method_text),
        target_(request.target),
        started_(started) {
    record_.minor_version = request.minor_version;
    record_.request_index = request_index;
  }

  AccessScope(const AccessScope&) = delete;
  AccessScope& operator=(const AccessScope&) = delete;

  ~AccessScope() { Finish(); }

  void Finish() {
    if (done_) return;
    done_ = true;
    record_.status = connection_ != nullptr ? connection_->last_response_status() : 0;
    record_.body_bytes =
        connection_ != nullptr ? connection_->body_bytes_written() : 0;
    record_.keep_alive = connection_ != nullptr && connection_->keep_alive();
    record_.duration =
        started_ == std::chrono::steady_clock::time_point{}
            ? std::chrono::microseconds{0}
            : std::chrono::duration_cast<std::chrono::microseconds>(
                  std::chrono::steady_clock::now() - started_);
    // Counters never look at the strings, so they run unconditionally.
    server_->CountAccess(record_);
    if (!server_->AccessLogWanted()) return;
    record_.peer = std::string(peer_);
    record_.method = std::string(method_);
    record_.target = std::string(target_);
    server_->LogAccess(record_);
  }

  AccessRecord& record() noexcept { return record_; }

 private:
  Server* server_;
  std::shared_ptr<Connection> connection_;
  std::string_view peer_;
  std::string_view method_;
  std::string_view target_;
  std::chrono::steady_clock::time_point started_;
  AccessRecord record_;  // strings stay empty unless a sink wants them
  bool done_ = false;
};

}  // namespace

// --- RequestContext ---------------------------------------------------------

bool RequestContext::response_compression_enabled() const noexcept {
  return options_ != nullptr && options_->compression.enabled;
}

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

std::optional<ContentCodec> RequestContext::MaybeCompress(const Response& head,
                                                          std::string_view body,
                                                          std::string* out_body) const {
  if (options_ == nullptr || !options_->compression.enabled) return std::nullopt;
  if (request_ == nullptr) return std::nullopt;
  if (body.size() < options_->compression.min_bytes) return std::nullopt;
  if (head.status == 204 || head.status == 206 || head.status == 304) return std::nullopt;
  if (head.headers.Has("Content-Encoding") || head.headers.Has("Transfer-Encoding") ||
      head.headers.Has("Content-Range")) {
    return std::nullopt;
  }
  if (const std::string* type = head.headers.Get("Content-Type");
      type != nullptr && IsCompressedMediaType(*type)) {
    return std::nullopt;
  }
  const std::string* accept = request_->headers.Get("Accept-Encoding");
  if (accept == nullptr) return std::nullopt;
  // On the stack: this is the per-response path, and the vector overload would
  // allocate twice (entries, then the result) for a list that never exceeds two.
  ContentCodec candidates[3];
  const std::size_t candidate_count = NegotiateEncoding(*accept, candidates);
  for (std::size_t i = 0; i < candidate_count; ++i) {
    const ContentCodec codec = candidates[i];
    Result<std::string> encoded = Compress(codec, body, options_->compression.level);
    if (!encoded) continue;
    *out_body = std::move(*encoded);
    return codec;
  }
  return std::nullopt;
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

std::string RequestContext::KeepAliveValue(const Response& head) const {
  if (options_ == nullptr) return {};
  if (!options_->advertise_keep_alive || options_->idle_timeout.count() <= 0) return {};
  if (head.status >= 400 || head.headers.Has("Keep-Alive") || head.headers.Has("Connection")) {
    return {};
  }
  if (request_ != nullptr) {
    const std::string* connection = request_->headers.Get("Connection");
    if (connection != nullptr && ContainsToken(*connection, "close")) return {};
  }
  long long seconds = (options_->idle_timeout.count() + 999) / 1000;
  if (seconds < 1) seconds = 1;
  std::string value = "timeout=" + std::to_string(seconds);
  if (options_->max_requests_per_connection > 0) {
    value += ", max=" + std::to_string(options_->max_requests_per_connection);
  }
  return value;
}

Task<Result<void>> RequestContext::Respond(const Response& head, std::string_view body,
                                           CancelToken token) {
  if (responded_ || connection_ == nullptr) co_return Error(UV_EALREADY);
  // Checked here as well as in the framing layer: a caller that streams a body
  // must not learn about a bad field name only after `responded_` is set.
  if (!IsValidHeaders(head.headers)) co_return Error(UV_EINVAL);
  responded_ = true;

  // Compression adds two header lines, and the head used to be deep-copied just to
  // put them in it. They ride in `ResponseExtras` instead, which the serializer
  // already knows how to emit - same as `Server:` and `Keep-Alive:`.
  std::string encoded;
  std::string vary_joined;  // only built when the caller already set `Vary`
  ResponseExtras compression;
  if (options_ != nullptr && options_->compression.enabled) {
    if (const std::optional<ContentCodec> codec = MaybeCompress(head, body, &encoded)) {
      body = encoded;
      compression.content_encoding = ContentCodecName(*codec);
      if (const std::string* vary = head.headers.Get("Vary")) {
        // `Vary` is a comma list of field names, and `Vary: *` already covers us.
        if (!ContainsToken(*vary, "accept-encoding") && Trim(*vary) != "*") {
          vary_joined = *vary;
          vary_joined += ", Accept-Encoding";
          compression.vary = vary_joined;
        }
      } else {
        compression.vary = "Accept-Encoding";
      }
    }
  }

  if (!head_request_) {
    ResponseExtras extras = compression;
    if (options_ != nullptr && !options_->server_header.empty() && !head.headers.Has("Server")) {
      extras.server_header = options_->server_header;
    }
    std::string keep_alive;
    if (final_request_) {
      extras.close_connection = head.status < 400 && !head.headers.Has("Connection");
    } else {
      keep_alive = KeepAliveValue(head);
      extras.keep_alive = keep_alive;
    }
    co_return co_await connection_->WriteResponse(head, body, extras, std::move(token));
  }

  // HEAD: the head must carry the length the GET would have produced, but no body
  // follows. `WriteResponseHead` is enough - the write state is reset by the next
  // head, so there is nothing to terminate.
  Response out = head;
  if (!compression.content_encoding.empty()) {
    // HEAD is one response per probe: the copy is fine here, the fields just have
    // to land in the head so the probe describes the GET honestly.
    out.headers.Set("Content-Encoding", std::string(compression.content_encoding));
    if (!compression.vary.empty()) out.headers.Set("Vary", std::string(compression.vary));
  }
  if (StatusAllowsBody(out.status) && !out.headers.Has("Content-Length") &&
      !out.headers.Has("Transfer-Encoding")) {
    out.headers.Set("Content-Length", std::to_string(body.size()));
  }
  if (options_ != nullptr && !options_->server_header.empty() && !out.headers.Has("Server")) {
    out.headers.Set("Server", options_->server_header);
  }
  ApplyKeepAlivePolicy(&out);
  co_return co_await connection_->WriteResponseHead(out, token);
}

Task<Result<void>> RequestContext::RespondFile(const Response& head, int in_fd,
                                               std::int64_t offset, std::size_t length,
                                               CancelToken token) {
  if (responded_ || connection_ == nullptr) co_return Error(UV_EALREADY);
  if (in_fd < 0 || offset < 0) co_return Error(UV_EINVAL);
  if (!IsValidHeaders(head.headers)) co_return Error(UV_EINVAL);

  // Small bodies: the file never reaches the kernel's send path. `sendfile` costs
  // a second syscall plus a page-cache lookup, and below the crossover that is
  // more than the copy it saves. The threshold is configurable because the
  // crossover depends on the filesystem rather than on the machine alone.
  const std::size_t min_sendfile =
      options_ != nullptr ? options_->sendfile_min_bytes : 20 * 1024;
  // Strictly below: the threshold itself was measured to favour sendfile, so the
  // boundary point takes the zero-copy path.
  if (length < min_sendfile) {
    std::string body(length, '\0');
    std::size_t got_total = 0;
    while (got_total < length) {
      const ssize_t got = ::pread(in_fd, body.data() + got_total, length - got_total,
                                  static_cast<off_t>(offset + static_cast<std::int64_t>(got_total)));
      if (got < 0) {
        if (errno == EINTR) continue;
        co_return Error(UV_EIO);
      }
      if (got == 0) break;
      got_total += static_cast<std::size_t>(got);
    }
    body.resize(got_total);
    co_return co_await Respond(head, std::move(body), std::move(token));
  }
  const std::string* declared = head.headers.Get("Content-Length");
  if (declared != nullptr && std::strtoull(declared->c_str(), nullptr, 10) != length) {
    // The head and the byte count must agree; rewriting one of them here would
    // either truncate the response or leave the client waiting for bytes that
    // never come.
    co_return Error(UV_EINVAL);
  }
  responded_ = true;

  ResponseExtras extras;
  if (options_ != nullptr && !options_->server_header.empty() && !head.headers.Has("Server")) {
    extras.server_header = options_->server_header;
  }
  std::string keep_alive;
  if (final_request_) {
    extras.close_connection = head.status < 400 && !head.headers.Has("Connection");
  } else {
    keep_alive = KeepAliveValue(head);
    extras.keep_alive = keep_alive;
  }
  co_return co_await connection_->WriteResponseFile(head, in_fd, offset, length, extras,
                                                    std::move(token));
}

Task<Result<void>> RequestContext::RespondFile(int status, int in_fd, std::int64_t offset,
                                               std::size_t length, std::string_view content_type,
                                               CancelToken token) {
  Response head;
  head.status = status;
  head.reason = StatusText(status);
  if (!content_type.empty()) head.headers.Set("Content-Type", std::string(content_type));
  co_return co_await RespondFile(head, in_fd, offset, length, std::move(token));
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
  ListenOptions listen_options;
  listen_options.reuse_port = options.reuse_port;
  Result<std::shared_ptr<TcpListener>> listener = TcpListener::Listen(loop, local, listen_options);
  if (!listener) return Error(listener.error());
  Endpoint bound = (*listener)->handle()->Local();
  std::shared_ptr<Server> server(new Server(loop, bound, std::move(options), *listener));
  return server;
}

Result<std::shared_ptr<Server>> Server::Attach(Loop* loop, ServerOptions options) {
  if (loop == nullptr) return Error(UV_EINVAL);
  // No endpoint: `local_endpoint()` stays invalid on an attached server.
  std::shared_ptr<Server> server(new Server(loop, Endpoint{}, std::move(options), nullptr));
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
  if (listener_ == nullptr) {
    // Attached server: nothing to accept here, the connections arrive through
    // HandleConnection(). Park (polling the lifecycle flags) so a caller that
    // spawns Serve() out of habit gets the same blocking shape.
    while (!token.cancelled() && !sessions_.stopping()) {
      co_await uvpp::SleepFor(std::chrono::milliseconds(50));
    }
    serving_ = false;
    co_return Result<void>();
  }
  auto handler = [self](std::shared_ptr<Stream> stream) -> Task<void> {
    // uvpp::Serve already registered this stream in `sessions_`; registering
    // again in HandleConnection would double-count it.
    co_await self->ServeConnection(std::move(stream));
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

ServerStats Server::stats() const noexcept {
  // Every counter is bumped from the connection coroutines, which all run on
  // this server's loop thread, so a plain field copy is self-consistent. The
  // snapshot is meant to be read on that same loop (a `/stats` route, a signal
  // handler posted to the loop), which is how the audit server uses it.
  ServerStats out;
  out.connections = stats_.connections;
  out.requests = stats_.requests;
  out.responses_1xx = stats_.responses_1xx;
  out.responses_2xx = stats_.responses_2xx;
  out.responses_3xx = stats_.responses_3xx;
  out.responses_4xx = stats_.responses_4xx;
  out.responses_5xx = stats_.responses_5xx;
  out.generated_4xx = stats_.generated_4xx;
  out.generated_5xx = stats_.generated_5xx;
  out.websocket_upgrades = stats_.websocket_upgrades;
  out.body_bytes = stats_.body_bytes;
  return out;
}

void Server::EmitAccess(const AccessRecord& record) noexcept {
  CountAccess(record);
  LogAccess(record);
}

bool Server::TimingWanted() const noexcept {
  return options_.log_requests || options_.access_log != nullptr;
}

bool Server::AccessLogWanted() const noexcept {
  return static_cast<bool>(options_.access_log) || options_.log_requests;
}

void Server::CountAccess(const AccessRecord& record) noexcept {
  switch (record.status / 100) {
    case 1: ++stats_.responses_1xx; break;
    case 2: ++stats_.responses_2xx; break;
    case 3: ++stats_.responses_3xx; break;
    case 4: ++stats_.responses_4xx; break;
    case 5: ++stats_.responses_5xx; break;
    default: break;
  }
  const bool generated = record.error != nullptr && record.error[0] != '\0';
  if (generated && record.status >= 400 && record.status < 500) ++stats_.generated_4xx;
  if (generated && record.status >= 500) ++stats_.generated_5xx;
  if (record.websocket) ++stats_.websocket_upgrades;
  if (record.body_bytes != 0) stats_.body_bytes += record.body_bytes;
}

void Server::LogAccess(const AccessRecord& record) noexcept {
  if (options_.access_log) options_.access_log(record);
  if (!options_.log_requests) return;

  // One structured line per request: 4xx warn, 5xx error, everything else info.
  // Fields follow the OpenTelemetry HTTP semantic conventions closely enough
  // that a collector can index them without a translation layer.
  log::Level level = log::Level::kInfo;
  if (record.status >= 500) {
    level = log::Level::kError;
  } else if (record.status >= 400) {
    level = log::Level::kWarn;
  }
  std::string status_text = std::to_string(record.status);
  std::string duration_ms = std::to_string(record.duration.count() / 1000.0);
  std::string bytes = std::to_string(record.body_bytes);
  std::string index = std::to_string(record.request_index);
  const log::FieldValue fields[] = {
      {"http.request.method", log::ValueKind::kString, record.method, 0, 0, 0.0, false},
      {"url.path", log::ValueKind::kString, record.target, 0, 0, 0.0, false},
      {"http.response.status_code", log::ValueKind::kString, status_text, 0, 0, 0.0, false},
      {"http.response.body.size", log::ValueKind::kString, bytes, 0, 0, 0.0, false},
      {"http.request.duration_ms", log::ValueKind::kString, duration_ms, 0, 0, 0.0, false},
      {"network.peer.address", log::ValueKind::kString, record.peer, 0, 0, 0.0, false},
      {"http.request.index", log::ValueKind::kString, index, 0, 0, 0.0, false},
      {"http.request.keep_alive", log::ValueKind::kString,
       record.keep_alive ? std::string_view("true") : std::string_view("false"), 0, 0, 0.0, false},
      {"http.error", log::ValueKind::kString,
       std::string_view(record.error != nullptr ? record.error : ""), 0, 0, 0.0, false},
  };
  log::Default().LogWithFields(level, "http.access", record.target, fields);
}

void Server::Close() noexcept {
  if (listener_) listener_->Close();
  sessions_.CloseAll();
}

Task<void> Server::HandleConnection(std::shared_ptr<Stream> raw) {
  // Public entry (attached server, custom accept front end): register the stream
  // so `connection_count()`, `max_connections` and `Shutdown()` see it exactly as
  // they see a connection the listener accepted, then serve and unregister.
  std::shared_ptr<Stream> keep = raw;
  if (!keep || !keep->IsOpen()) co_return;
  Stream* key = keep.get();
  if (!sessions_.Add(keep)) {  // stopping: refuse instead of starting a conversation
    keep->Close();
    co_return;
  }
  co_await ServeConnection(std::move(raw));
  sessions_.Remove(key);
  keep->Close();
}

Task<void> Server::ServeConnection(std::shared_ptr<Stream> raw) {
  std::shared_ptr<Server> self = shared_from_this();
  std::shared_ptr<Stream> stream = std::move(raw);
  if (!stream || !stream->IsOpen()) co_return;
  // `PeerName` is a `getpeername` plus formatting into a fresh string - it exists
  // for the access log, and only the access log can see it. With no sink and no
  // request logging, measuring it here costs every connection (one syscall, one
  // allocation) for a string nobody reads. The 4xx paths below build their own
  // record only when the sink or the log is on.
  const std::string peer = AccessLogWanted() ? stream->PeerName() : std::string();
  ++stats_.connections;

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
  // One deadline per connection, re-armed per request. Building a fresh
  // `Deadline` per request allocated a `CancelSource`, ran `uv_timer_init` and
  // `uv_close`, then started the timer -- all of it thrown away one request
  // later, on every keep-alive request, for a timeout that in practice almost
  // never fires. A keep-alive loop answers one request at a time, so the
  // previous operation is always complete before the next `Reset`, which is
  // exactly the contract `Deadline::Reset` documents.
  std::unique_ptr<Deadline> idle;
  if (options_.idle_timeout.count() > 0) {
    idle = std::make_unique<Deadline>(stream->loop(), options_.idle_timeout);
  }
  while (stream->IsOpen()) {
    if (sessions_.stopping()) {
      Response head;
      head.status = 503;
      head.reason = StatusText(503);
      head.headers.Set("Connection", "close");
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      co_await connection->WriteResponse(head, StatusText(503));
      AccessRecord refused;
      refused.peer = peer;
      refused.status = 503;
      refused.request_index = served + 1;
      refused.error = "shutting_down";
      EmitAccess(refused);
      error_close = true;
      break;
    }

    // Nothing whose lifetime is branch-specific may span the suspension point:
    // GCC 11 lowers the cleanups of `cond ? a() : T{}` inside a coroutine frame
    // into code that can run on the wrong path after a resume, so the token is
    // always built into a local first. Same family as the `co_return co_await`
    // note in src/ws_client.cc.
    CancelToken idle_token;
    if (idle) {
      idle->Reset(options_.idle_timeout);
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
        AccessRecord failed;
        failed.peer = peer;
        failed.status = head.status;
        failed.request_index = served + 1;
        failed.error = "head_error";
        EmitAccess(failed);
        error_close = true;
      }
      break;
    }
    Request request = std::move(*read);
    ++stats_.requests;
    // One record per answered request. The scope settles it on every exit path,
    // so a framework-generated 4xx/5xx is logged and counted exactly like a
    // handler's own response (R-17).
    // Two clock_gettime calls per request were being spent on a duration that
    // only the log line and the access_log callback ever read. On a host where
    // CLOCK_MONOTONIC costs ~1.2 us (no vDSO fast path) that was 2.5 us of the
    // 8.8 us per-request budget, paid by every deployment that logs nothing.
    const auto request_started =
        TimingWanted() ? std::chrono::steady_clock::now()
                       : std::chrono::steady_clock::time_point{};
    AccessScope access_scope(this, connection, peer, request, served + 1,
                             request_started);
    // `Count` + `Get` instead of `GetAll`: the check only needs "exactly one, and
    // it is well formed", and `GetAll` built a vector and copied the value on
    // every request just to look at it.
    const std::size_t host_count = request.headers.Count("Host");
    const std::string* host = host_count != 0 ? request.headers.Get("Host") : nullptr;
    const bool bad_host =
        request.minor_version >= 1
            ? (host_count != 1 || host == nullptr || host->empty() ||
               host->find(',') != std::string::npos)
            : host_count > 1;
    if (bad_host) {
      Response head;
      head.status = 400;
      head.reason = StatusText(400);
      head.headers.Set("Connection", "close");
      head.headers.Set("Content-Type", "text/plain; charset=utf-8");
      access_scope.record().error = "bad_host";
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
      access_scope.record().error = "unsafe_target";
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
      access_scope.record().error = "expectation";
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
        access_scope.record().error =
            head.status == 408 ? "body_timeout" : "body";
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
          access_scope.record().websocket = true;
          access_scope.record().error = "";
          // The upgrade handshake is answered here; the frame session that
          // follows is not a request, so the record is settled before it starts.
          access_scope.Finish();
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
      access_scope.record().error = "connect";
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
      access_scope.record().error = not_allowed ? "method" : "not_found";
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
      access_scope.record().error = "handler_silent";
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

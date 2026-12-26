// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/http_client.h>

#include <uvpp/core/util.h>

#include <uv.h>

#include <chrono>
#include <span>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

namespace uvpp {

namespace http {

#if defined(UVPP_HAS_DNS)

namespace {

bool IsRedirect(int status) noexcept {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/// "The connection died", as opposed to "the peer answered with a failure".
/// Only these justify replaying a request on a fresh connection.
bool IsTransportDeath(int code) noexcept {
  return code == UV_EOF || code == UV_EPIPE || code == UV_ECONNRESET || code == UV_ENOTCONN ||
         code == UV_ECONNABORTED;
}

bool IsIdempotent(Method method) noexcept {
  return method == Method::kGet || method == Method::kHead || method == Method::kPut ||
         method == Method::kDelete || method == Method::kOptions || method == Method::kTrace;
}

}  // namespace

Client::Client(Loop* loop, ClientOptions options) : loop_(loop), options_(std::move(options)) {}

Client::~Client() = default;

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, ClientOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  std::shared_ptr<Client> client(new Client(loop, std::move(options)));
  int rc = 0;
  client->dialer_ = Dialer::Create(nullptr, &rc);
  if (!client->dialer_) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  client->dialer_->SetOptions(client->options_.dial);
  return client;
}

std::string_view StripBrackets(std::string_view host) noexcept {
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host.remove_prefix(1);
    host.remove_suffix(1);
  }
  return host;
}

#if defined(UVPP_HAS_TLS)
std::shared_ptr<TlsContext> Client::TlsFor(Url& url) {
  if (options_.tls_context) return options_.tls_context;
  OriginState& state = origins_[url.Origin()];
  if (state.tls) return state.tls;

  TlsOptions tls_options;
  tls_options.role = TlsRole::kClient;
  tls_options.verify_peer = true;
  tls_options.server_name = std::string(StripBrackets(url.host));
  tls_options.alpn_protocols = {"http/1.1"};
  int error = 0;
  std::shared_ptr<TlsContext> context = TlsContext::Create(std::move(tls_options), &error);
  if (!context) return nullptr;
  // Peer verification without roots verifies nothing; load the platform store.
  if (context->UseDefaultTrustStore() < 0) return nullptr;
  state.tls = context;
  return context;
}
#endif

Task<Result<std::shared_ptr<Stream>>> Client::Connect(const Url& url, CancelToken token,
                                                        ClientTimings* timings) {
  if (url.host.empty()) co_return Error(UV_EINVAL);

  std::string dial_host;
  unsigned short dial_port = url.EffectivePort();
  bool proxy_connect = false;
  if (!options_.proxy.empty()) {
#if defined(UVPP_HAS_TLS)
    Result<Url> proxy_url = Url::Parse(options_.proxy);
    if (!proxy_url) co_return Error(UV_EINVAL);
    if ((*proxy_url).scheme != "http" || (*proxy_url).host.empty()) {
      co_return Error(UV_ENOTSUP);
    }
    if (!url.secure()) co_return Error(UV_ENOTSUP);
    dial_host = std::string(StripBrackets((*proxy_url).host));
    dial_port = (*proxy_url).EffectivePort();
    proxy_connect = true;
#else
    co_return Error(UV_ENOTSUP);
#endif
  } else {
    // Url keeps brackets around IPv6 literals for Host/Origin/ToString; getaddrinfo
    // and Happy Eyeballs want the bare address.
    dial_host = std::string(StripBrackets(url.host));
  }

  Result<DialResult> dialed = co_await dialer_->Dial(dial_host, dial_port, token);
  if (!dialed) co_return Error(dialed.error());
  if (timings != nullptr) {
    timings->dns = (*dialed).dns_time;
    timings->tcp = (*dialed).connect_time;
  }
  std::shared_ptr<Stream> stream = (*dialed).stream;

  if (proxy_connect) {
    std::string authority;
    if (url.host.find(':') != std::string::npos && url.host.front() != '[') {
      authority = "[" + std::string(url.host) + "]";
    } else {
      authority = std::string(url.host);
    }
    authority += ":" + std::to_string(url.EffectivePort());

    // 先匿名 CONNECT；代理回 407 且配置了凭据，再带 Basic 认证重试一次。
    // 重试只做一次：凭据被拒就是被拒，循环重试只会变成对代理的暴力尝试。
    std::string authorization;
    if (!options_.proxy_username.empty()) {
      std::string credentials = options_.proxy_username + ":" + options_.proxy_password;
      std::string encoded;
      const int rc = Base64Encode(
          &encoded, std::span<const std::uint8_t>(
                        reinterpret_cast<const std::uint8_t*>(credentials.data()),
                        credentials.size()));
      if (rc != 0) {
        stream->Close();
        co_return Error(rc);
      }
      authorization = "Basic " + encoded;
    }

    bool authenticated = false;
    for (;;) {
      std::string request = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority +
                            "\r\nProxy-Connection: keep-alive\r\n";
      if (authenticated) request += "Proxy-Authorization: " + authorization + "\r\n";
      request += "\r\n";
      auto wrote = co_await stream->Write(request, token);
      if (!wrote) {
        stream->Close();
        co_return Error(wrote.error());
      }
      std::string head;
      while (head.find("\r\n\r\n") == std::string::npos) {
        auto chunk = co_await stream->Read(token);
        if (!chunk) {
          stream->Close();
          co_return Error(chunk.error());
        }
        if (chunk->empty()) {
          stream->Close();
          co_return Error(UV_EPROTO);
        }
        head.append(*chunk);
        if (head.size() > 16 * 1024) {
          stream->Close();
          co_return Error(UV_EMSGSIZE);
        }
      }
      const std::size_t head_end = head.find("\r\n\r\n");
      const std::string head_only = head.substr(0, head_end);
      const std::size_t first_line_end = head_only.find("\r\n");
      const std::string_view status_line =
          std::string_view(head_only).substr(0, first_line_end == std::string::npos
                                                   ? head_only.size()
                                                   : first_line_end);
      const bool ok200 = status_line.rfind("HTTP/1.1 200", 0) == 0 ||
                         status_line.rfind("HTTP/1.0 200", 0) == 0;
      if (ok200) {
        if (head_end + 4 != head.size()) {
          stream->Close();
          co_return Error(UV_EPROTO);
        }
        break;
      }
      const bool needs_auth = status_line.find(" 407") != std::string_view::npos;
      if (needs_auth && !authenticated && !authorization.empty()) {
        // The proxy's 407 body (if any) is not read: the tunnel attempt is over,
        // and a fresh CONNECT on the same connection is what RFC 7235 §3.2
        // expects from a client that can answer the challenge.
        authenticated = true;
        continue;
      }
      stream->Close();
      // 407 with no credentials, or credentials that were refused: authentication
      // required, not a broken tunnel. Keeping it distinct lets a caller tell
      // "corporate proxy needs creds" from "proxy is lying about CONNECT".
      co_return Error(needs_auth ? UV_EACCES : UV_EPROTO);
    }
  }

#if defined(UVPP_HAS_TLS)
  if (url.secure()) {
    Url copy = url;
    std::shared_ptr<TlsContext> context = TlsFor(copy);
    if (!context) co_return Error(UV_ENOMEM);
    int error = 0;
    std::shared_ptr<TlsStream> tls = TlsStream::Create(
        std::move(stream), context, &error, std::string(StripBrackets(url.host)));
    if (!tls) co_return Error(error != 0 ? error : UV_ENOMEM);
    const auto tls_start = std::chrono::steady_clock::now();
    Result<void> handshake = co_await tls->Handshake(token);
    if (!handshake) {
      tls->Close();
      co_return Error(handshake.error());
    }
    if (timings != nullptr) {
      timings->tls = std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - tls_start);
    }
    ++connections_created_;
    co_return std::shared_ptr<Stream>(std::move(tls));
  }
#else
  if (url.secure()) co_return Error(UV_ENOTSUP);
#endif
  ++connections_created_;
  co_return stream;
}

Client::Idle Client::TakeIdle(const std::string& origin) {
  auto it = origins_.find(origin);
  if (it == origins_.end()) return Idle{};
  std::vector<Idle>& idle = it->second.idle;
  const auto now = std::chrono::steady_clock::now();
  while (!idle.empty()) {
    Idle candidate = std::move(idle.back());
    idle.pop_back();
    std::shared_ptr<Stream> stream =
        candidate.connection ? candidate.connection->stream() : nullptr;
    const bool fresh = candidate.connection != nullptr && stream != nullptr &&
                       now - candidate.since <= options_.idle_timeout && stream->IsOpen();
    if (fresh) return candidate;
    if (stream) stream->Close();
  }
  return Idle{};
}

void Client::Recycle(const std::string& origin, std::shared_ptr<Connection> connection) {
  if (!connection || !connection->keep_alive()) {
    if (connection && connection->stream()) connection->stream()->Close();
    return;
  }
  std::vector<Idle>& idle = origins_[origin].idle;
  idle.push_back(Idle{std::move(connection), std::chrono::steady_clock::now()});
  while (idle.size() > options_.max_idle_per_origin) {
    if (idle.front().connection && idle.front().connection->stream()) {
      idle.front().connection->stream()->Close();
    }
    idle.erase(idle.begin());
  }
}

void Client::CloseIdle() {
  for (auto& [origin, state] : origins_) {
    for (Idle& idle : state.idle) {
      if (idle.connection && idle.connection->stream()) idle.connection->stream()->Close();
    }
    state.idle.clear();
  }
}

std::size_t Client::IdleConnections() const noexcept {
  std::size_t total = 0;
  for (const auto& [origin, state] : origins_) total += state.idle.size();
  return total;
}

Task<Result<ClientResponse>> Client::Attempt(
    Method method, const Url& url, const std::vector<std::pair<std::string, std::string>>& headers,
    std::string_view body, bool reuse, bool* reused, bool* wrote, CancelToken token) {
  *reused = false;
  *wrote = false;
  const auto attempt_start = std::chrono::steady_clock::now();
  ClientTimings timings;

  std::shared_ptr<Connection> connection;
  if (reuse) {
    Idle idle = TakeIdle(url.Origin());
    if (idle.connection) {
      connection = std::move(idle.connection);
      *reused = true;
    }
  }
  if (!connection) {
    Result<std::shared_ptr<Stream>> stream = co_await Connect(url, token, &timings);
    if (!stream) co_return Error(stream.error());
    int error = 0;
    connection = Connection::Create(*stream, options_.limits, &error);
    if (!connection) co_return Error(error != 0 ? error : UV_ENOMEM);
  }

  Request request;
  request.SetMethod(method);
  request.target = url.Target();
  request.minor_version = 1;
  request.headers.Set("Host", url.Authority());
  request.headers.Set("Accept", "*/*");
  if (!request.headers.Has("User-Agent") && !options_.user_agent.empty()) {
    request.headers.Set("User-Agent", options_.user_agent);
  }
  if (options_.compression.enabled) {
    const std::string advertised = AdvertisedEncodings();
    if (!advertised.empty()) request.headers.Set("Accept-Encoding", advertised);
  }
  for (const auto& [name, value] : options_.default_headers) request.headers.Set(name, value);
  for (const auto& [name, value] : headers) request.headers.Set(name, value);

  Result<void> write;
  if (body.empty()) {
    // No body: no framing header at all, which is what a GET should look like.
    Result<void> head = co_await connection->WriteRequestHead(request, token);
    if (head) {
      write = co_await connection->EndBody(token);
    } else {
      write = Error(head.error());
    }
  } else {
    write = co_await connection->WriteRequest(request, body, token);
  }
  if (!write) {
    if (connection->stream()) connection->stream()->Close();
    co_return Error(write.error());
  }
  *wrote = true;
  const auto head_wait_start = std::chrono::steady_clock::now();

  Response head;
  for (;;) {
    Result<Response> read = co_await connection->ReadResponse(method != Method::kHead, token);
    if (!read) {
      if (connection->stream()) connection->stream()->Close();
      co_return Error(read.error());
    }
    head = std::move(*read);
    if (head.status >= 200 || head.status == 101) break;
    // 1xx (`100 Continue`, `103 Early Hints`): informational, the real head follows.
  }
  const auto head_received = std::chrono::steady_clock::now();
  timings.ttfb = std::chrono::duration_cast<std::chrono::microseconds>(
      head_received - head_wait_start);

  std::string payload;
  if (connection->body_pending()) {
    Result<std::string> read = co_await connection->ReadBody(token);
    if (!read) {
      if (connection->stream()) connection->stream()->Close();
      co_return Error(read.error());
    }
    payload = std::move(*read);
  }

  const std::string origin = url.Origin();
  if (connection->keep_alive()) {
    Recycle(origin, std::move(connection));
  } else if (connection->stream()) {
    connection->stream()->Close();
  }

  std::string content_encoding;
  bool decoded = false;
  // An empty payload is left alone whatever the header says: a HEAD response and a
  // 204/304 legitimately carry `Content-Encoding` with nothing to decode, and the
  // framing layer has already proven the body really is empty.
  if (options_.compression.enabled && !payload.empty()) {
    const std::string* encoding = head.headers.Get("Content-Encoding");
    if (encoding != nullptr) {
      content_encoding = *encoding;
      ContentCodec codec = ContentCodec::kIdentity;
      const std::string token(Trim(*encoding));
      if (ContentCodecFromName(token, &codec) && codec != ContentCodec::kIdentity) {
        if (ContentCodecAvailable(codec)) {
          Result<std::string> plain =
              codec == ContentCodec::kDeflate
                  ? DecompressDeflateLenient(payload, options_.compression.max_decoded_bytes)
                  : Decompress(codec, payload, options_.compression.max_decoded_bytes);
          if (!plain) {
            // A body we cannot decode is not a body we can pretend to understand:
            // fail the request instead of handing back compressed bytes.
            co_return Error(plain.error());
          }
          payload = std::move(*plain);
          decoded = true;
        }
      }
    }
  }

  ClientResponse response;
  response.head = std::move(head);
  response.content_encoding = std::move(content_encoding);
  response.decoded = decoded;
  response.body = std::move(payload);
  response.url = url;
  timings.total = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - attempt_start);
  response.timings = timings;
  co_return response;
}

Task<Result<ClientResponse>> Client::AttemptWithRetry(
    Method method, const Url& url, const std::vector<std::pair<std::string, std::string>>& headers,
    std::string_view body, bool* reused, CancelToken token) {
  bool used_pool = false;
  bool wrote = false;
  Result<ClientResponse> first = co_await Attempt(method, url, headers, body, true, &used_pool,
                                                  &wrote, token);
  if (first) {
    *reused = used_pool;
    co_return first;
  }
  // Only a dead pooled connection is worth replaying, and only when nothing could
  // have been processed: a write that never completed, or an idempotent method.
  const bool replayable = used_pool && IsTransportDeath(first.error()) &&
                          (!wrote || IsIdempotent(method));
  if (!replayable) co_return first;

  bool retry_reused = false;
  bool retry_wrote = false;
  *reused = false;
  // Bound to a local: `co_return co_await` would let GCC 11 destroy the temporary
  // Task early and tear down the still-running frame.
  Result<ClientResponse> retried =
      co_await Attempt(method, url, headers, body, false, &retry_reused, &retry_wrote, token);
  co_return retried;
}

Task<Result<ClientResponse>> Client::Do(
    Method method, const Url& url, std::vector<std::pair<std::string, std::string>> headers,
    std::string_view body, CancelToken token) {
  if (url.host.empty() || url.scheme.empty()) co_return Error(UV_EINVAL);

  std::unique_ptr<Deadline> deadline;
  if (options_.request_timeout.count() > 0) {
    deadline = std::make_unique<Deadline>(loop_, options_.request_timeout, token);
  }
  const CancelToken effective = deadline ? deadline->Token() : token;

  const auto do_start = std::chrono::steady_clock::now();
  ClientTimings accumulated;
  Url current = url;
  Method current_method = method;
  std::string payload(body);
  int redirects = 0;
  std::vector<std::string> visited;
  visited.push_back(current.ToString());

  for (;;) {
    bool reused = false;
    Result<ClientResponse> exchanged = co_await AttemptWithRetry(current_method, current, headers,
                                                                 payload, &reused, effective);
    if (!exchanged) co_return Error(exchanged.error());
    ClientResponse response = std::move(*exchanged);
    response.url = current;
    response.redirects = redirects;
    response.reused = reused;
    accumulated.dns += response.timings.dns;
    accumulated.tcp += response.timings.tcp;
    accumulated.tls += response.timings.tls;
    accumulated.ttfb = response.timings.ttfb;
    accumulated.total = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - do_start);
    response.timings = accumulated;

    if (!options_.follow_redirects || !IsRedirect(response.head.status)) co_return response;

    const std::string* location = response.head.headers.Get("Location");
    if (location == nullptr) co_return response;
    if (redirects >= options_.max_redirects) co_return Error(UV_ELOOP);

    Result<Url> next = current.Resolve(*location);
    if (!next) co_return Error(UV_EPROTO);
    if (next->scheme != "http" && next->scheme != "https") co_return Error(UV_EPROTONOSUPPORT);
    // Never let a redirect silently drop TLS (H-44 / S-18).
    if (current.scheme == "https" && next->scheme == "http" &&
        !options_.allow_insecure_redirects) {
      co_return Error(UV_EPERM);
    }
    // A redirect chain that revisits a URL is a loop, not a long chain.
    const std::string next_key = next->ToString();
    for (const std::string& seen : visited) {
      if (seen == next_key) co_return Error(UV_ELOOP);
    }
    visited.push_back(next_key);

    // 303 always becomes a GET; a POST on 301/302 does too (what browsers do);
    // 307/308 replay the method and the body untouched.
    const bool to_get = response.head.status == 303 ||
                        ((response.head.status == 301 || response.head.status == 302) &&
                         current_method == Method::kPost);
    if (to_get && current_method != Method::kHead) {
      current_method = Method::kGet;
      payload.clear();
    }
    current = std::move(*next);
    ++redirects;
  }
}

Task<Result<ClientResponse>> Client::Get(std::string_view url, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  Result<ClientResponse> response = co_await Do(Method::kGet, *parsed, {}, {}, token);
  co_return response;
}

Task<Result<ClientResponse>> Client::Head(std::string_view url, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  Result<ClientResponse> response = co_await Do(Method::kHead, *parsed, {}, {}, token);
  co_return response;
}

Task<Result<ClientResponse>> Client::Post(std::string_view url, std::string_view body,
                                          std::string_view content_type, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  std::vector<std::pair<std::string, std::string>> headers;
  if (!content_type.empty()) headers.emplace_back("Content-Type", std::string(content_type));
  Result<ClientResponse> response = co_await Do(Method::kPost, *parsed, std::move(headers), body, token);
  co_return response;
}

Task<Result<ClientResponse>> Client::Put(std::string_view url, std::string_view body,
                                         std::string_view content_type, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  std::vector<std::pair<std::string, std::string>> headers;
  if (!content_type.empty()) headers.emplace_back("Content-Type", std::string(content_type));
  Result<ClientResponse> response = co_await Do(Method::kPut, *parsed, std::move(headers), body, token);
  co_return response;
}

Task<Result<ClientResponse>> Client::Del(std::string_view url, CancelToken token) {
  Result<Url> parsed = Url::Parse(url);
  if (!parsed) co_return Error(parsed.error());
  Result<ClientResponse> response = co_await Do(Method::kDelete, *parsed, {}, {}, token);
  co_return response;
}

std::size_t Client::IdleConnections(std::string_view origin) const noexcept {
  auto it = origins_.find(std::string(origin));
  return it == origins_.end() ? 0 : it->second.idle.size();
}

Task<Result<std::size_t>> Client::Prewarm(std::string_view url_text, std::size_t count,
                                         CancelToken token) {
  Result<Url> parsed = Url::Parse(url_text);
  if (!parsed) co_return Error(parsed.error());
  if (parsed->host.empty() || parsed->scheme.empty()) co_return Error(UV_EINVAL);
  if (count == 0) co_return std::size_t{0};
  Url url = *parsed;
  const std::string origin = url.Origin();
  std::size_t kept = 0;
  for (std::size_t i = 0; i < count; ++i) {
    Result<std::shared_ptr<Stream>> stream = co_await Connect(url, token, nullptr);
    if (!stream) co_return Error(stream.error());
    int error = 0;
    std::shared_ptr<Connection> connection = Connection::Create(*stream, options_.limits, &error);
    if (!connection) {
      if (*stream) (*stream)->Close();
      co_return Error(error != 0 ? error : UV_ENOMEM);
    }
    Recycle(origin, std::move(connection));
    ++kept;
  }
  co_return kept;
}

Task<Result<std::shared_ptr<Stream>>> Client::Open(const Url& url, CancelToken token) {
  Result<std::shared_ptr<Stream>> stream = co_await Connect(url, token, nullptr);
  co_return stream;
}

#endif  // UVPP_HAS_DNS

}  // namespace http

}  // namespace uvpp

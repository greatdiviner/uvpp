// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/web/compress.h>
#include <uvpp/transport/dialer.h>
#include <uvpp/core/export.h>
#include <uvpp/web/http.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/platform/url.h>

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/transport/tls.h>
#include <uvpp/transport/tcp_stream.h>

namespace uvpp {

namespace http {

#if defined(UVPP_HAS_DNS)

// ---------------------------------------------------------------------------
// HTTP/1.1 client: pooling, redirects, deadlines, TLS
// ---------------------------------------------------------------------------
//
// `Connection` is the message layer; this is the part every application would
// otherwise write again: keep-alive across requests (one dial, one handshake, N
// exchanges), a per-origin idle pool with an age limit, redirect following with
// RFC 3986 resolution, one deadline per request, and the `https://` branch.
//
// Deliberate choices:
//
//   * **Loop-thread only, like every other object here.** A client is a pool,
//     and a pool shared across loops is a lock and a wakeup per request.
//   * **Bodies are buffered, bounded by `Limits::max_body_bytes`.** Convenience
//     for the common case; a download that must not fit in memory uses
//     `Connection` directly and streams.
//   * **A pooled connection may be dead** (the server closed it while it sat
//     idle). That is not an error to the caller: a request that fails before a
//     response byte arrived is retried once on a fresh connection, which is what
//     every mature client does - and the reason a stale pool is never a
//     correctness problem here.
//   * **One TLS context per origin.** SNI and certificate verification are
//     per-host, so one shared context with a single `server_name` would verify
//     the wrong name. Callers that pass `tls_context` own that decision.

struct ClientOptions {
  Limits limits{};

  /// Follow 301/302/303/307/308 up to `max_redirects`. 303 (and a POST on
  /// 301/302, as browsers do) turns into a GET and drops the body; 307/308
  /// replay the method and the body. A redirect to a URL already visited on
  /// this chain fails with UV_ELOOP instead of burning the budget.
  bool follow_redirects = true;
  int max_redirects = 5;

  /// An `https://` request that redirects to `http://` is a downgrade: the
  /// client refuses it (UV_EPERM) unless this is set explicitly. Same-scheme
  /// and `http://` -> `https://` redirects are unaffected (H-44 / S-18).
  bool allow_insecure_redirects = false;

  /// Whole request, redirects included. Zero disables the deadline.
  std::chrono::milliseconds request_timeout{30'000};

  /// Idle connections kept per origin, and how long one may sit before it is
  /// closed instead of reused.
  std::size_t max_idle_per_origin = 8;
  std::chrono::milliseconds idle_timeout{60'000};

  /// Sent when the caller does not set it.
  std::string user_agent = "uvpp";

  /// Client context used for every `https://` request. When null, one is created
  /// per origin with peer verification on, the system trust store loaded, and
  /// ALPN `http/1.1`.
  std::shared_ptr<TlsContext> tls_context;

  /// Extra headers on every request. Applied before the per-request ones, so a
  /// per-request value wins.
  std::vector<std::pair<std::string, std::string>> default_headers;

  /// How to get to the origin (connect budget, Happy Eyeballs).
  DialOptions dial{};

  /// Optional HTTP forward proxy for `https://` origins, e.g.
  /// `http://127.0.0.1:8888`. The client opens a TCP connection to the proxy,
  /// sends `CONNECT host:443 HTTP/1.1`, requires 200, and runs TLS inside the
  /// tunnel. Plain `http://` through a proxy is not supported (returns
  /// UV_ENOTSUP) so requests never leak in absolute-form by accident.
  std::string proxy;

  /// 代理认证（Basic）。**仅在代理回 `407` 时才会发出去**：先匿名 CONNECT，
  /// 被要求认证后再带 `Proxy-Authorization` 重试一次，避免把凭据交给一个根本
  /// 不需要认证的代理（企业网里常见“有的段要认证、有的不要”）。
  /// 设置 `proxy_username` 即启用；两个字段都只用于 CONNECT 请求。
  std::string proxy_username;
  std::string proxy_password;

  /// Announce `Accept-Encoding` and decode the response body before handing it
  /// back. Off by default: a compressed body that mixes a secret with
  /// attacker-controlled input is the BREACH pattern, so it stays opt-in.
  CompressionOptions compression{};
};

/// Wall-clock phases of one exchange, all measured on the steady clock.
/// `dns`/`tcp`/`tls` are zero when the request reused a pooled connection;
/// `ttfb` runs from the request write completing to the response head arriving.
struct ClientTimings {
  std::chrono::microseconds dns{0};
  std::chrono::microseconds tcp{0};
  std::chrono::microseconds tls{0};
  std::chrono::microseconds ttfb{0};
  std::chrono::microseconds total{0};
};

/// A completed exchange: head, buffered body, and what the client had to do.
struct ClientResponse {
  Response head;
  /// `Content-Encoding` exactly as the origin sent it (`""` when it sent none).
  std::string content_encoding;
  /// True when `body` was decoded by the client, i.e. it is *not* what came off
  /// the wire. Only set when `ClientOptions::compression.enabled`.
  ///
  /// `head` stays exactly as the origin sent it, so `Content-Length` in it is the
  /// *wire* length, not `body.size()`. That is deliberate: the raw head is what a
  /// cache or a `Range` calculation has to reason about, and `decoded` says which
  /// body you are holding.
  bool decoded = false;
  std::string body;
  /// Where the exchange ended up (after redirects).
  Url url;
  int redirects = 0;
  /// True when the request went out on a pooled connection.
  bool reused = false;
  /// Phase breakdown for dial/connect/TLS/TTFB/total (S-19).
  ClientTimings timings{};
};

class UVPP_API Client {
 public:
  /// `loop` is required: the client keeps a dialer and a pool on it.
  /// Same shape as every other client entry point (`ws::Dial`, `KcpStream::Dial`,
  /// `TcpListener::Listen`): `Result` carrying the error code, no `int*` out
  /// parameter, no exceptions (docs/DESIGN.md, "Entry-point contract").
  static Result<std::shared_ptr<Client>> Create(Loop* loop, ClientOptions options = {});

  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;
  ~Client();

  const ClientOptions& options() const noexcept { return options_; }

  // --- verbs -----------------------------------------------------------------

  Task<Result<ClientResponse>> Get(std::string_view url, CancelToken token = {});
  Task<Result<ClientResponse>> Head(std::string_view url, CancelToken token = {});
  Task<Result<ClientResponse>> Post(std::string_view url, std::string_view body,
                                    std::string_view content_type = "application/octet-stream",
                                    CancelToken token = {});
  Task<Result<ClientResponse>> Put(std::string_view url, std::string_view body,
                                   std::string_view content_type = "application/octet-stream",
                                   CancelToken token = {});
  /// `DELETE`. Spelled `Del` because `winnt.h` defines `DELETE` as a macro.
  Task<Result<ClientResponse>> Del(std::string_view url, CancelToken token = {});

  /// Full control: an already parsed URL, extra headers, an optional body. A body
  /// is framed with `Content-Length`; a client that must stream an upload uses
  /// `Connection` directly.
  Task<Result<ClientResponse>> Do(Method method, const Url& url,
                                  std::vector<std::pair<std::string, std::string>> headers = {},
                                  std::string_view body = {}, CancelToken token = {});

  // --- facilities -------------------------------------------------------------

  /// Connects (TCP, plus the TLS handshake for `https`/`wss`) and hands the stream
  /// over without touching the pool. This is the hook the WebSocket client is
  /// built on: an upgrade takes the connection out of HTTP entirely.
  Task<Result<std::shared_ptr<Stream>>> Open(const Url& url, CancelToken token = {});

  /// Closes every idle connection now. Live requests are unaffected.
  void CloseIdle();
  std::size_t IdleConnections() const noexcept;
  /// 某个 origin 的空闲连接数（与 `IdleConnections()` 合计口径一致）。
  std::size_t IdleConnections(std::string_view origin) const noexcept;

  /// 预热水池：为 |url| 的 origin 预先建立 |count| 条空闲连接（含 TLS 握手），
  /// 受 `max_idle_per_origin` 限制，多出的旧连接按 FIFO 关闭。返回实际保留在池中
  /// 的新连接数（<= count）。取消/连接失败返回对应错误码，已建立的连接保留在池中。
  Task<Result<std::size_t>> Prewarm(std::string_view url, std::size_t count = 1,
                                    CancelToken token = {});

  /// 累计新建传输连接数（TCP + 可选 TLS 握手完成；重试的新连接也计入）。
  std::uint64_t ConnectionsCreated() const noexcept { return connections_created_; }

 private:
  Client(Loop* loop, ClientOptions options);

  struct Idle {
    std::shared_ptr<Connection> connection;
    std::chrono::steady_clock::time_point since;
  };

  struct OriginState {
    std::vector<Idle> idle;
#if defined(UVPP_HAS_TLS)
    std::shared_ptr<TlsContext> tls;
#endif
  };

  Task<Result<std::shared_ptr<Stream>>> Connect(const Url& url, CancelToken token,
                                                 ClientTimings* timings);
#if defined(UVPP_HAS_TLS)
  std::shared_ptr<TlsContext> TlsFor(Url& url);
#endif
  Idle TakeIdle(const std::string& origin);
  void Recycle(const std::string& origin, std::shared_ptr<Connection> connection);

  /// One exchange on one connection (`reuse == false` forces a fresh dial).
  Task<Result<ClientResponse>> Attempt(Method method, const Url& url,
                                       const std::vector<std::pair<std::string, std::string>>& headers,
                                       std::string_view body, bool reuse, bool* reused, bool* wrote,
                                       CancelToken token);
  /// `Attempt` with the stale-connection retry.
  Task<Result<ClientResponse>> AttemptWithRetry(
      Method method, const Url& url,
      const std::vector<std::pair<std::string, std::string>>& headers, std::string_view body,
      bool* reused, CancelToken token);

  Loop* loop_;
  ClientOptions options_;
  std::uint64_t connections_created_ = 0;
  std::shared_ptr<Dialer> dialer_;
  std::map<std::string, OriginState> origins_;
};

#endif  // UVPP_HAS_DNS

}  // namespace http

}  // namespace uvpp

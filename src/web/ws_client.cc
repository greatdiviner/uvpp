// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/ws_client.h>

#include "ws_internal.h"

#include <uv.h>

#include <string>
#include <utility>

namespace uvpp {

namespace ws {

#if defined(UVPP_HAS_DNS)

namespace {

// Same reason as ws::Dial: the coroutine frame holds only a shared_ptr, all the
// owning inputs live in this heap object (docs/DESIGN.md, "Coroutine parameters").
struct DialUrlOp {
  DialUrlOp(Loop* l, std::string_view u, const HandshakeOptions& h,
            std::shared_ptr<TlsContext> tls, const Options& o, CancelToken t)
      : loop(l), url(u), handshake(h), tls_context(std::move(tls)), options(o), token(std::move(t)) {}

  Loop* loop;
  std::string url;
  HandshakeOptions handshake;
  std::shared_ptr<TlsContext> tls_context;
  Options options;
  CancelToken token;
};

Task<Result<std::shared_ptr<Connection>>> RunDialUrl(std::shared_ptr<DialUrlOp> op) {
  std::string current = op->url;
  std::size_t redirects = 0;
  for (;;) {
    Result<Url> url = Url::Parse(current);
    if (!url) co_return Error(url.error());
    if (url->scheme != "ws" && url->scheme != "wss") co_return Error(UV_EINVAL);

    http::ClientOptions client_options;
    client_options.tls_context = op->tls_context;
    Result<std::shared_ptr<http::Client>> created =
        http::Client::Create(op->loop, std::move(client_options));
    if (!created) co_return Error(created.error());
    std::shared_ptr<http::Client> client = std::move(*created);

    Result<std::shared_ptr<Stream>> stream = co_await client->Open(*url, op->token);
    if (!stream) co_return Error(stream.error());

    HandshakeOptions handshake = op->handshake;
    if (handshake.host.empty()) handshake.host = url->Authority();
    if (handshake.target.empty() || handshake.target == "/") handshake.target = url->Target();

    auto info = std::make_shared<detail::DialInfo>();
    // The awaited Task is bound to a local rather than written as
    // `co_return co_await Dial(...)`: GCC 11 destroys the temporary Task of a
    // `co_return co_await` full-expression at the wrong point, which tears down the
    // inner frame while it is still running (this crashed the WSS echo test).
    Task<Result<std::shared_ptr<Connection>>> dialing =
        detail::DialWithInfo(*stream, handshake, op->options, info, op->token);
    Result<std::shared_ptr<Connection>> upgraded = co_await std::move(dialing);
    if (upgraded) co_return upgraded;

    const int status = info->http_status;
    const bool redirect = status == 301 || status == 302 || status == 303 || status == 307 ||
                          status == 308;
    if (!redirect || info->location.empty()) co_return Error(upgraded.error());
    if (!op->handshake.follow_redirects) co_return Error(UV_EPROTO);
    if (redirects >= op->handshake.max_redirects) co_return Error(UV_ELOOP);
    Result<Url> next = url->Resolve(info->location);
    if (!next) co_return Error(next.error());
    if (next->scheme != "ws" && next->scheme != "wss") co_return Error(UV_EPROTO);
    current = next->ToString();
    ++redirects;
    (*stream)->Close();
  }
}

}  // namespace

Task<Result<std::shared_ptr<Connection>>> DialUrl(Loop* loop, std::string_view url) {
  // Neither aggregate is created at the call site here: a defaulted `{}` argument
  // would be, and GCC 11 double-destroys those inside a `co_await` (DESIGN §17.27).
  HandshakeOptions handshake;
  Options options;
  return DialUrl(loop, url, handshake, nullptr, options, CancelToken{});
}

Task<Result<std::shared_ptr<Connection>>> DialUrl(Loop* loop, std::string_view url,
                                                 const HandshakeOptions& handshake,
                                                 std::shared_ptr<TlsContext> tls_context,
                                                 const Options& options, CancelToken token) {
  return RunDialUrl(
      std::make_shared<DialUrlOp>(loop, url, handshake, std::move(tls_context), options, std::move(token)));
}

#endif  // UVPP_HAS_DNS

// --- ws::Client --------------------------------------------------------------

Client::Client(Loop* loop, ClientOptions options) : loop_(loop), options_(std::move(options)) {}

Client::~Client() = default;

Result<std::shared_ptr<Client>> Client::Create(Loop* loop) {
  ClientOptions options;
  return Create(loop, std::move(options));
}

Result<std::shared_ptr<Client>> Client::Create(Loop* loop, ClientOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<Client>(new Client(loop, std::move(options)));
}

Task<Result<std::shared_ptr<Connection>>> Client::Dial(std::string_view url, CancelToken token) {
  HandshakeOptions handshake = options_.handshake;
  Result<std::shared_ptr<Connection>> dialed =
      co_await DialUrl(loop_, url, handshake, options_.tls_context, options_.connection,
                       std::move(token));
  co_return dialed;
}

Task<Result<std::shared_ptr<Connection>>> Client::Dial(std::string_view url,
                                                       const HandshakeOptions& handshake,
                                                       CancelToken token) {
  // The per-call handshake wins field by field: empty fields fall back to the
  // defaults, which is what "override" has to mean for optional strings.
  HandshakeOptions merged = options_.handshake;
  if (!handshake.host.empty()) merged.host = handshake.host;
  if (!handshake.target.empty() && handshake.target != "/") merged.target = handshake.target;
  if (!handshake.subprotocol.empty()) merged.subprotocol = handshake.subprotocol;
  for (const auto& header : handshake.headers) {
    merged.headers.push_back(header);
  }
  Result<std::shared_ptr<Connection>> dialed =
      co_await DialUrl(loop_, url, merged, options_.tls_context, options_.connection,
                       std::move(token));
  co_return dialed;
}

}  // namespace ws

}  // namespace uvpp

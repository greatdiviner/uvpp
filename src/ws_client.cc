// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/ws_client.h>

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
  Result<Url> url = Url::Parse(op->url);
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

  // The awaited Task is bound to a local rather than written as
  // `co_return co_await Dial(...)`: GCC 11 destroys the temporary Task of a
  // `co_return co_await` full-expression at the wrong point, which tears down the
  // inner frame while it is still running (this crashed the WSS echo test).
  Task<Result<std::shared_ptr<Connection>>> dialing =
      Dial(*stream, handshake, op->options, op->token);
  Result<std::shared_ptr<Connection>> upgraded = co_await std::move(dialing);
  co_return upgraded;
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

}  // namespace ws

}  // namespace uvpp

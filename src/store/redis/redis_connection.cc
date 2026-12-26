// uvpp - store::redis Connection implementation.
//
// SPDX-License-Identifier: MIT

#include <uvpp/store/redis/redis_connection.h>

#include <uvpp/store/redis/redis_error.h>

#include <uvpp/core/coro_io.h>
#include <uvpp/core/loop.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/store/redis/redis_timeout.h>
#include <uvpp/transport/tls.h>

#include <utility>

namespace uvpp {
namespace store {
namespace redis {

namespace {

/// A cancelled awaitable reports UV_ECANCELED regardless of why the token was
/// cancelled. Only a deadline owned by |timeout| turns that into UV_ETIMEDOUT;
/// a caller's CancelToken stays UV_ECANCELED (first cancel cause wins inside
/// CancelState, and Timeout::expired() is true only for its own timer).
int MapDeadline(int error, const Timeout& timeout) noexcept {
  if (error == UV_ECANCELED && timeout.expired()) return UV_ETIMEDOUT;
  return error;
}

}  // namespace

Connection::Connection(std::shared_ptr<Stream> stream, Options options)
    : stream_(std::move(stream)), options_(std::move(options)), reader_(options_.limits) {}

Connection::~Connection() { Close(); }

Result<std::shared_ptr<Connection>> Connection::Create(std::shared_ptr<Stream> stream, Options options) {
  if (!stream) return Error(UV_EINVAL);
  // Loop-affine and timer-backed: a stream without a loop cannot host a
  // connection (MockStream's null-loop sync mode included).
  if (stream->loop() == nullptr) return Error(UV_EINVAL);
  if (options.db < 0) return Error(UV_EINVAL);
  if (options.command_timeout.count() < 0) return Error(UV_EINVAL);
  std::shared_ptr<Connection> connection(new Connection(std::move(stream), std::move(options)));
  return Result<std::shared_ptr<Connection>>(std::move(connection));
}

Task<Result<std::shared_ptr<Connection>>> Connection::Dial(Loop* loop, Endpoint endpoint, Options options,
                                                           DialOptions dial, CancelToken token) {
  if (loop == nullptr || !endpoint.valid()) co_return Error(UV_EINVAL);
  if (options.db < 0 || options.command_timeout.count() < 0) co_return Error(UV_EINVAL);
#if !defined(UVPP_HAS_TLS)
  // Never fall back to cleartext: refused before any socket is created.
  if (dial.tls.enabled) co_return Error(UV_ENOTSUP);
#endif

  auto armed = Timeout::Arm(loop, token, dial.connect_timeout);
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);
  const CancelToken wait = timeout.token();

  int create_error = 0;
  auto tcp = Tcp::Create(loop, &create_error);
  if (!tcp) co_return Error(create_error < 0 ? create_error : UV_ENOMEM);
  auto connected = co_await ConnectTo(tcp.get(), endpoint, wait);
  if (!connected) {
    const int error = MapDeadline(connected.error(), timeout);
    tcp->Close();
    co_return Error(error);
  }

  std::shared_ptr<Stream> stream = TcpStream::Create(std::move(tcp));
  if (!stream) co_return Error(UV_ENOMEM);

#if defined(UVPP_HAS_TLS)
  if (dial.tls.enabled) {
    std::shared_ptr<TlsContext> context = dial.tls.context;
    if (!context) {
      int context_error = 0;
      TlsOptions tls_options;  // role kClient, verify_peer true
      tls_options.server_name = dial.tls.server_name;
      context = TlsContext::Create(std::move(tls_options), &context_error);
      if (!context) {
        stream->Close();
        co_return Error(context_error < 0 ? context_error : UV_EINVAL);
      }
    }
    int tls_error = 0;
    auto tls = TlsStream::Create(stream, std::move(context), &tls_error, dial.tls.server_name);
    if (!tls) {
      stream->Close();
      co_return Error(tls_error < 0 ? tls_error : UV_EINVAL);
    }
    auto handshake = co_await tls->Handshake(wait);
    if (!handshake) {
      const int error = MapDeadline(handshake.error(), timeout);
      tls->Close();
      co_return Error(error);
    }
    stream = std::static_pointer_cast<Stream>(tls);
  }
#endif

  timeout.Disarm();
  auto created = Create(std::move(stream), std::move(options));
  if (!created) co_return Error(created.error());
  co_return *created;
}

Task<Result<Reply>> Connection::Exchange(std::string_view request, const Timeout& timeout) {
  const CancelToken wait = timeout.token();

  auto written = co_await stream_->Write(request, wait);
  if (!written) co_return Error(MapDeadline(written.error(), timeout));

  Reply reply;
  for (;;) {
    const int parsed = reader_.Next(&reply);
    if (parsed == 1) break;
    if (parsed < 0) co_return Error(parsed);

    auto chunk = co_await stream_->Read(wait);
    if (!chunk) co_return Error(MapDeadline(chunk.error(), timeout));
    if (chunk->empty()) continue;
    const int fed = reader_.Feed(*chunk);
    if (fed < 0) co_return Error(fed);
  }

  // The server sent more than the one frame it owes us. On a request/reply
  // connection that is never legitimate (the protocol has no server push in
  // RESP2 outside pub/sub, which uses its own connection type): the stream is
  // out of sync, so the caller must poison it.
  if (reader_.HasPending()) co_return Error(UV_EPROTO);
  co_return std::move(reply);
}

Task<Result<void>> Connection::Handshake(CancelToken token) {
  if (poisoned_ || busy_) co_return Error(UV_EBUSY);
  if (handshaken_) co_return Result<void>{};
  busy_ = true;
  UVPP_DEFER(busy_ = false);

  // No internal deadline: the caller's connect budget is the token.
  auto armed = Timeout::Arm(loop(), token, std::chrono::milliseconds{0});
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);

  auto abort = [this]() noexcept {
    Poison();
    Close();
  };

  // 1. AUTH [user] password
  if (!options_.password.empty()) {
    Command auth = Command::Of({"AUTH"});
    if (!options_.user.empty()) auth.Arg(options_.user);
    auth.Arg(options_.password);
    std::string request;
    const int encoded = auth.Encode(request);
    if (encoded < 0) {
      abort();
      co_return Error(encoded);
    }
    auto reply = co_await Exchange(request, timeout);
    if (!reply) {
      abort();
      co_return Error(reply.error());
    }
    if (reply->IsError()) {
      const int code = Classify(reply->View()).kind == ErrorKind::kAuth ? UV_EACCES : UV_EPROTO;
      abort();
      co_return Error(code);
    }
  }

  // 2. SELECT db (only when db != 0)
  if (options_.db != 0) {
    Command select = Command::Of({"SELECT"});
    select.ArgInt(options_.db);
    std::string request;
    const int encoded = select.Encode(request);
    if (encoded < 0) {
      abort();
      co_return Error(encoded);
    }
    auto reply = co_await Exchange(request, timeout);
    if (!reply) {
      abort();
      co_return Error(reply.error());
    }
    if (reply->IsError()) {
      // A server refusing SELECT is a configuration error (e.g. db configured
      // against a cluster node): surface it at connect time, never ignore it.
      abort();
      co_return Error(UV_EINVAL);
    }
  }

  // 3. CLIENT SETNAME name (non-fatal when the server rejects it)
  if (!options_.client_name.empty()) {
    Command setname = Command::Of({"CLIENT", "SETNAME", options_.client_name});
    std::string request;
    const int encoded = setname.Encode(request);
    if (encoded < 0) {
      abort();
      co_return Error(encoded);
    }
    auto reply = co_await Exchange(request, timeout);
    if (!reply) {
      abort();
      co_return Error(reply.error());
    }
    if (reply->IsError()) ++setname_failures_;
  }

  handshaken_ = true;
  timeout.Disarm();
  co_return Result<void>{};
}

Task<Result<Reply>> Connection::Execute(const Command& command, CancelToken token) {
  if (poisoned_ || busy_) co_return Error(UV_EBUSY);
  if (!handshaken_) co_return Error(UV_EPROTO);
  if (command.argc() == 0) co_return Error(UV_EINVAL);

  std::string request;
  const int encoded = command.Encode(request);
  if (encoded < 0) co_return Error(encoded);

  busy_ = true;
  UVPP_DEFER(busy_ = false);

  auto armed = Timeout::Arm(loop(), token, options_.command_timeout);
  if (!armed) co_return Error(armed.error());
  Timeout timeout = std::move(*armed);

  auto reply = co_await Exchange(request, timeout);
  timeout.Disarm();
  if (!reply) {
    // Deadline, cancellation, protocol error, EOF: any of them may leave half a
    // reply in the decoder, so the connection is never reused afterwards.
    Poison();
    Close();
    co_return Error(reply.error());
  }
  co_return std::move(*reply);
}

bool Connection::healthy() const noexcept {
  return handshaken_ && !poisoned_ && stream_ != nullptr && stream_->IsOpen();
}

void Connection::Poison() noexcept { poisoned_ = true; }

void Connection::Close() noexcept {
  if (stream_) stream_->Close();
}

Endpoint Connection::endpoint() const noexcept {
  return stream_ ? stream_->peer_endpoint() : Endpoint{};
}

Loop* Connection::loop() const noexcept { return stream_ ? stream_->loop() : nullptr; }

}  // namespace redis
}  // namespace store
}  // namespace uvpp
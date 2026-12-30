// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/stream_client.h>
#include <uvpp/transport/pipe_stream.h>

#include <utility>

namespace uvpp {

#if defined(UVPP_HAS_DNS)

namespace {

/// Cancellation and usage errors are not worth another attempt: the first would
/// fight the token, the second cannot get better by waiting.
bool Retryable(int error) noexcept {
  switch (error) {
    case UV_ECANCELED:
    case UV_EINVAL:
    case UV_ENOTSUP:
    case UV_EPROTONOSUPPORT:
      return false;
    default:
      return true;
  }
}

}  // namespace

StreamClient::StreamClient(Loop* loop, StreamClientOptions options,
                           std::shared_ptr<Dialer> dialer)
    : loop_(loop), options_(options), dialer_(std::move(dialer)) {}

StreamClient::~StreamClient() = default;

Result<std::shared_ptr<StreamClient>> StreamClient::Create(Loop* loop,
                                                           StreamClientOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  int rc = 0;
  std::shared_ptr<Dialer> dialer = Dialer::Create(nullptr, &rc);
  if (!dialer) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  dialer->SetOptions(options.dial);
  if (options.attempts < 1) {
    options.attempts = 1;
  }
  return std::shared_ptr<StreamClient>(new StreamClient(loop, options, std::move(dialer)));
}

Task<Result<DialResult>> StreamClient::Dial(std::string host, unsigned short port,
                                            CancelToken token) {
  Result<DialResult> last = Error(UV_ECONNREFUSED);
  for (int attempt = 0; attempt < options_.attempts; ++attempt) {
    if (attempt > 0 && options_.backoff.count() > 0) {
      co_await SleepFor(options_.backoff, token);
    }
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    ++dial_count_;
    last = co_await dialer_->Dial(host, port, token);
    if (last) {
      co_return last;
    }
    if (!Retryable(last.error())) {
      co_return last;
    }
  }
  co_return last;
}

Task<Result<DialResult>> StreamClient::DialEndpoint(Endpoint remote, CancelToken token) {
  Result<DialResult> last = Error(UV_ECONNREFUSED);
  for (int attempt = 0; attempt < options_.attempts; ++attempt) {
    if (attempt > 0 && options_.backoff.count() > 0) {
      co_await SleepFor(options_.backoff, token);
    }
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    ++dial_count_;
    last = co_await dialer_->DialEndpoint(remote, token);
    if (last) {
      co_return last;
    }
    if (!Retryable(last.error())) {
      co_return last;
    }
  }
  co_return last;
}

Task<Result<PipeDial>> StreamClient::DialPipe(std::string name, CancelToken token) {
  Result<PipeDial> last = Error(UV_ENOENT);
  for (int attempt = 0; attempt < options_.attempts; ++attempt) {
    if (attempt > 0 && options_.backoff.count() > 0) {
      co_await SleepFor(options_.backoff, token);
    }
    if (token.cancelled()) {
      co_return Error(UV_ECANCELED);
    }
    ++dial_count_;
    // A fresh handle per attempt: a failed `uv_pipe_connect` leaves the handle
    // unusable, so reusing it would turn "retry" into "fail twice".
    int rc = 0;
    std::shared_ptr<Pipe> pipe = Pipe::Create(loop_, &rc);
    if (!pipe) {
      co_return Result<PipeDial>(Error(rc != 0 ? rc : UV_ENOMEM));
    }
    Result<void> connected = co_await ConnectPipe(pipe.get(), name);
    if (!connected) {
      last = Result<PipeDial>(Error(connected.error()));
      if (!Retryable(connected.error())) {
        co_return last;
      }
      continue;
    }
    co_return PipeDial{PipeStream::Create(std::move(pipe)), std::move(name),
                       static_cast<std::size_t>(attempt) + 1};
  }
  co_return last;
}

Task<Result<std::shared_ptr<KcpStream>>> StreamClient::DialKcp(Endpoint remote,
                                                               const KcpOptions& config,
                                                               const SocketOptions& socket,
                                                               CancelToken token) {
  if (token.cancelled()) {
    co_return Error(UV_ECANCELED);
  }
  ++dial_count_;
  // `KcpStream::Dial` is synchronous (bind + connect on a datagram socket have no
  // handshake to wait for). Wrapped in a `Task` anyway so every transport is
  // dialed with the same `co_await client->DialXxx(...)` shape; it completes
  // without ever suspending.
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
  co_return KcpStream::Dial(loop_, remote, config, socket);
#else
  // Trim build (`-DUVPP_KCP=OFF`): keep the API and the dial counter, fail closed.
  (void)config;
  (void)socket;
  co_return Error(UV_ENOTSUP);
#endif
}

#endif  // UVPP_HAS_DNS

}  // namespace uvpp

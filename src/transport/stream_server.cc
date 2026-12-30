// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/stream_server.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

#include <string>
#include <utility>

namespace uvpp {

StreamServer::StreamServer(std::shared_ptr<Listener> listener, Handler handler,
                           StreamServerOptions options, Endpoint local)
    : loop_(listener ? listener->loop() : nullptr),
      listener_(std::move(listener)),
      handler_(std::move(handler)),
      options_(options),
      local_(local) {}

StreamServer::~StreamServer() = default;

Result<std::shared_ptr<StreamServer>> StreamServer::Listen(Loop* loop, const Endpoint& local,
                                                           Handler handler,
                                                           StreamServerOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  Result<std::shared_ptr<TcpListener>> listener = TcpListener::Listen(loop, local, options.listen);
  if (!listener) {
    return Error(listener.error());
  }
  Endpoint bound = local;
  if (Tcp* handle = (*listener)->handle()) {
    bound = handle->Local();
  }
  return std::shared_ptr<StreamServer>(
      new StreamServer(std::move(*listener), std::move(handler), options, bound));
}

Result<std::shared_ptr<StreamServer>> StreamServer::ListenPipe(Loop* loop, std::string_view name,
                                                               Handler handler,
                                                               StreamServerOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  Result<std::shared_ptr<PipeListener>> listener =
      PipeListener::Listen(loop, std::string(name), options.listen);
  if (!listener) {
    return Error(listener.error());
  }
  // A pipe name is not a socket address; `local_endpoint()` stays empty.
  return Adopt(std::move(*listener), std::move(handler), options, Endpoint{});
}

Result<std::shared_ptr<StreamServer>> StreamServer::ListenKcp(Loop* loop, const Endpoint& local,
                                                             Handler handler, KcpOptions kcp,
                                                             SocketOptions socket,
                                                             StreamServerOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
  Result<std::shared_ptr<KcpListener>> listener =
      KcpListener::Listen(loop, local, kcp, socket, options.listen);
  if (!listener) {
    return Error(listener.error());
  }
  return Adopt(std::move(*listener), std::move(handler), options,
               (*listener)->local_endpoint());
#else
  // Trim build (`-DUVPP_KCP=OFF`): keep the entry point, fail closed.
  (void)local;
  (void)handler;
  (void)kcp;
  (void)socket;
  (void)options;
  return Error(UV_ENOTSUP);
#endif
}

Result<std::shared_ptr<StreamServer>> StreamServer::Adopt(std::shared_ptr<Listener> listener,
                                                          Handler handler,
                                                          StreamServerOptions options,
                                                          Endpoint local) {
  if (!listener) {
    return Error(UV_EINVAL);
  }
  return std::shared_ptr<StreamServer>(
      new StreamServer(std::move(listener), std::move(handler), options, local));
}

Task<Result<void>> StreamServer::Serve(CancelToken token) {
  if (!listener_) {
    co_return Error(UV_EBADF);
  }
  std::shared_ptr<StreamServer> self = shared_from_this();
  serving_ = true;
  // The handler is captured by value into a fresh function per accept: the
  // SessionSet bookkeeping (`Remove` then `Close`) is `uvpp::Serve`'s job.
  Handler handler = handler_;
  co_await uvpp::Serve(listener_, sessions_, handler, options_.max_connections, token);
  serving_ = false;
  co_return Result<void>();
}

Task<Result<StopReport>> StreamServer::Shutdown(std::chrono::milliseconds grace,
                                               CancelToken token) {
  if (!listener_) {
    co_return Error(UV_EBADF);
  }
  Result<StopReport> report = co_await GracefulStop(listener_, sessions_, grace, token);
  // Clear the flag here rather than waiting for the parked `Serve` coroutine to
  // resume: once Shutdown resolves, "is this server serving?" has one answer, and a
  // caller must not have to spin until an unrelated coroutine gets scheduled.
  serving_ = false;
  co_return report;
}

void StreamServer::Close() noexcept {
  if (listener_) {
    listener_->Close();
  }
  sessions_.CloseAll();
  serving_ = false;
}

}  // namespace uvpp

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/datagram.h>

#include <utility>

#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>

namespace uvpp {

// --- DatagramServer ----------------------------------------------------------

DatagramServer::DatagramServer(Loop* loop, std::shared_ptr<Udp> socket, Endpoint local,
                               ContextHandler handler, DatagramServerOptions options)
    : loop_(loop),
      socket_(std::move(socket)),
      local_(local),
      handler_(std::move(handler)),
      options_(options),
      stop_(std::make_shared<Channel<int>>(1)) {}

DatagramServer::~DatagramServer() = default;

Result<std::shared_ptr<DatagramServer>> DatagramServer::Listen(Loop* loop, const Endpoint& local,
                                                               Handler handler,
                                                               DatagramServerOptions options) {
  // Two shapes, one server: the plain handler is the context handler that ignores
  // the context. Wrapping here keeps `Handle()` with a single call to make.
  ContextHandler with_context =
      [plain = std::move(handler)](DatagramServer&, const Endpoint& from,
                                   std::string_view payload) -> Task<void> {
    co_await plain(from, payload);
  };
  return Listen(loop, local, std::move(with_context), options);
}

Result<std::shared_ptr<DatagramServer>> DatagramServer::Listen(Loop* loop, const Endpoint& local,
                                                               ContextHandler handler,
                                                               DatagramServerOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  int rc = 0;
  std::shared_ptr<Udp> socket = Udp::Create(loop, &rc);
  if (!socket) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  rc = socket->Bind(local);
  if (rc < 0) {
    return Error(rc);
  }
  const Endpoint bound = socket->Local();
  return std::shared_ptr<DatagramServer>(
      new DatagramServer(loop, std::move(socket), bound, std::move(handler), options));
}

void DatagramServer::OnDatagram(const Endpoint& from, std::string payload) {
  if (stopping_) return;
  ++datagrams_;
  if (inflight_ >= options_.max_inflight) {
    ++dropped_;
    return;
  }
  ++inflight_;
  std::shared_ptr<DatagramServer> self = shared_from_this();
  (void)Spawn(loop_, [](std::shared_ptr<DatagramServer> server, Endpoint peer,
                        std::string data) -> Task<void> {
    co_await server->Handle(std::move(peer), std::move(data));
  }(self, from, std::move(payload)));
}

Task<void> DatagramServer::Handle(Endpoint from, std::string payload) {
  if (handler_) {
    co_await handler_(*this, from, payload);
  }
  if (inflight_ > 0) --inflight_;
}

Task<Result<void>> DatagramServer::Serve(CancelToken token) {
  if (!socket_) co_return Error(UV_EBADF);
  // One Serve owns the socket: a second one would fight over the receive slot.
  if (serving_) co_return Error(UV_EALREADY);
  // Level-triggered, not edge-triggered: a Serve that starts after Shutdown has
  // nothing to wait for.
  if (stopping_) co_return Error(UV_EOF);
  std::shared_ptr<DatagramServer> self = shared_from_this();
  serving_ = true;
  const int rc = socket_->RecvStart([self](int status, const Endpoint& from,
                                           std::string_view data) {
    if (status < 0) {
      self->Shutdown();
      return;
    }
    self->OnDatagram(from, std::string(data));
  });
  if (rc < 0) {
    serving_ = false;
    co_return Error(rc);
  }
  // Park until Shutdown()/Close(). The token makes `Serve` cancellable without
  // tearing the socket down underneath the handlers.
  Result<int> stopped = co_await stop_->Recv(token);
  serving_ = false;
  if (!stopped && stopped.error() == UV_ECANCELED) {
    co_return Error(UV_ECANCELED);
  }
  co_return Result<void>();
}

void DatagramServer::Shutdown() noexcept {
  stopping_ = true;
  if (socket_) socket_->RecvStop();
  (void)stop_->TrySend(0);
}

void DatagramServer::Close() noexcept {
  Shutdown();
  if (socket_) socket_->Close();
}

// --- DatagramClient ----------------------------------------------------------

DatagramClient::DatagramClient(Loop* loop, std::shared_ptr<Udp> socket,
                               DatagramClientOptions options)
    : loop_(loop),
      socket_(std::move(socket)),
      options_(options),
      replies_(std::make_shared<Channel<Incoming>>(options.reply_queue > 0 ? options.reply_queue : 1)) {}

DatagramClient::~DatagramClient() = default;

Result<std::shared_ptr<DatagramClient>> DatagramClient::Create(Loop* loop,
                                                               DatagramClientOptions options) {
  if (loop == nullptr) {
    return Error(UV_EINVAL);
  }
  int rc = 0;
  std::shared_ptr<Udp> socket = Udp::Create(loop, &rc);
  if (!socket) {
    return Error(rc != 0 ? rc : UV_ENOMEM);
  }
  std::shared_ptr<DatagramClient> client(new DatagramClient(loop, socket, options));
  auto replies = client->replies_;
  rc = socket->RecvStart([replies](int status, const Endpoint& from, std::string_view data) {
    if (status < 0) return;
    (void)replies->TrySend(Incoming{from, std::string(data)});
  });
  if (rc < 0) {
    return Error(rc);
  }
  client->receiving_ = true;
  return client;
}

int DatagramClient::SendTo(const Endpoint& to, std::string_view payload) {
  if (!socket_) return UV_EBADF;
  return socket_->TrySend(to, payload);
}

Endpoint DatagramClient::local_endpoint() const {
  if (socket_) return socket_->Local();
  return Endpoint{};
}

Task<Result<std::string>> DatagramClient::Request(const Endpoint& to, std::string_view payload,
                                                 std::chrono::milliseconds timeout,
                                                 CancelToken token) {
  if (!socket_) co_return Error(UV_EBADF);
  const int sent = socket_->TrySend(to, payload);
  if (sent < 0) co_return Error(sent);

  Deadline deadline(loop_, timeout, token);
  for (;;) {
    Result<Incoming> incoming = co_await replies_->Recv(deadline.Token());
    if (!incoming) {
      // A cancelled child means "timed out" unless the parent was the one that
      // fired; either way the caller wants to tell them apart.
      co_return Error(token.cancelled() ? UV_ECANCELED : UV_ETIMEDOUT);
    }
    if (incoming->from == to) {
      co_return std::move(incoming->payload);
    }
    // Someone else's reply: not ours to answer, drop it.
  }
}

}  // namespace uvpp

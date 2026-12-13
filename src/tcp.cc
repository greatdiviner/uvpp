// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/tcp.h>

#include <mutex>
#include <string>
#include <utility>

#include <uvpp/detail/stream_state.h>
#include <uvpp/error.h>
#include <uvpp/loop.h>

namespace uvpp {
namespace {

struct TcpCore : HandleCore {
  uv_tcp_t tcp{};
  detail::StreamState stream;
  std::function<void(int, std::shared_ptr<Tcp>)> connection_callback;

  detail::StreamState* stream_state() noexcept override { return &stream; }
};

}  // namespace

std::shared_ptr<Tcp> Tcp::Create(Loop* loop, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Tcp> tcp(new Tcp(loop, error));
  if (tcp->core() == nullptr) {
    return nullptr;
  }
  return tcp;
}

Tcp::Tcp(Loop* loop, int* error) noexcept : Handle(loop, HandleType::kTcp, new TcpCore()) {
  auto* core = core_as<TcpCore>();
  const int rc = uv_tcp_init(loop->raw(), &core->tcp);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->tcp));
}

uv_tcp_t* Tcp::raw_tcp() noexcept {
  auto* core = core_as<TcpCore>();
  return core != nullptr ? &core->tcp : nullptr;
}

uv_stream_t* Tcp::RawStream(uv_tcp_t* tcp) { return reinterpret_cast<uv_stream_t*>(tcp); }

// --- server -----------------------------------------------------------------

int Tcp::Bind(const Endpoint& local) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (!local.valid()) {
    return UV_EINVAL;
  }
  return uv_tcp_bind(&core->tcp, local.raw(), 0);
}

int Tcp::Listen(int backlog, ConnectionCallback on_connection) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->connection_callback = std::move(on_connection);
  }
  return uv_listen(RawStream(&core->tcp), backlog, &Tcp::OnConnection);
}

void Tcp::OnConnection(uv_stream_t* server, int status) {
  auto* core = static_cast<TcpCore*>(server->data);

  ConnectionCallback callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->connection_callback;
  }

  if (status < 0) {
    if (callback) {
      callback(status, nullptr);
    }
    return;
  }

  // The accepted connection is a fresh handle that the callback owns. If the
  // user drops the last reference, ~Handle() closes it again.
  int rc = 0;
  std::shared_ptr<Tcp> connection = Tcp::Create(core->loop, &rc);
  if (!connection) {
    if (callback) {
      callback(rc < 0 ? rc : UV_ENOMEM, nullptr);
    }
    return;
  }

  rc = uv_accept(server, RawStream(connection->raw_tcp()));
  if (rc < 0) {
    connection->Close();
    if (callback) {
      callback(rc, nullptr);
    }
    return;
  }

  if (callback) {
    callback(0, std::move(connection));
  }
}

// --- client -----------------------------------------------------------------

int Tcp::Connect(const Endpoint& remote, ConnectCallback done) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (!remote.valid()) {
    return UV_EINVAL;
  }

  uv_connect_t* request = detail::StreamBeginConnect(core, std::move(done));
  if (request == nullptr) {
    return UV_EBADF;
  }
  const int rc = uv_tcp_connect(request, &core->tcp, remote.raw(), &detail::StreamOnConnect);
  if (rc < 0) {
    detail::StreamCancelConnect(core);
  }
  return rc;
}

// --- reading / writing ------------------------------------------------------

int Tcp::ReadStart(ReadCallback on_read) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamReadStart(core, RawStream(&core->tcp), std::move(on_read));
}

void Tcp::ReadStop() {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return;
  }
  detail::StreamReadStop(core, RawStream(&core->tcp));
}

int Tcp::Write(std::string_view data, WriteCallback done) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamWrite(core, RawStream(&core->tcp), data, std::move(done));
}

int Tcp::TryWrite(std::string_view data) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamTryWrite(core, RawStream(&core->tcp), data);
}

int Tcp::Shutdown(WriteCallback done) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamShutdown(core, RawStream(&core->tcp), std::move(done));
}

// --- options ----------------------------------------------------------------

int Tcp::SetNoDelay(bool enable) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_tcp_nodelay(&core->tcp, enable ? 1 : 0);
}

int Tcp::SetKeepAlive(bool enable, unsigned delay_seconds) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_tcp_keepalive(&core->tcp, enable ? 1 : 0, delay_seconds);
}

int Tcp::SetKernelSendBufferSize(std::size_t bytes) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamSetKernelBuffer(reinterpret_cast<uv_handle_t*>(&core->tcp), true, bytes);
}

int Tcp::SetKernelRecvBufferSize(std::size_t bytes) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamSetKernelBuffer(reinterpret_cast<uv_handle_t*>(&core->tcp), false, bytes);
}

std::size_t Tcp::WriteQueueSize() const {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return 0;
  }
  return uv_stream_get_write_queue_size(RawStream(&core->tcp));
}

int Tcp::NativeSocket(uv_os_sock_t* socket) const noexcept {
  if (socket == nullptr) {
    return UV_EINVAL;
  }
  uv_os_fd_t fd = static_cast<uv_os_fd_t>(0);
  const int rc = Fileno(&fd);
  if (rc < 0) {
    return rc;
  }
#if defined(_WIN32)
  *socket = reinterpret_cast<uv_os_sock_t>(fd);
#else
  *socket = static_cast<uv_os_sock_t>(fd);
#endif
  return 0;
}

void Tcp::SetReadBufferSize(std::size_t bytes) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return;
  }
  detail::StreamSetReadBufferSize(core, bytes);
}

Endpoint Tcp::Local() const {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return Endpoint();
  }
  sockaddr_storage storage{};
  int length = static_cast<int>(sizeof(storage));
  if (uv_tcp_getsockname(&core->tcp, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
    return Endpoint();
  }
  Endpoint endpoint;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&storage),
                             static_cast<unsigned>(length), &endpoint) < 0) {
    return Endpoint();
  }
  return endpoint;
}

Endpoint Tcp::Remote() const {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return Endpoint();
  }
  sockaddr_storage storage{};
  int length = static_cast<int>(sizeof(storage));
  if (uv_tcp_getpeername(&core->tcp, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
    return Endpoint();
  }
  Endpoint endpoint;
  if (Endpoint::FromSockaddr(reinterpret_cast<const sockaddr*>(&storage),
                             static_cast<unsigned>(length), &endpoint) < 0) {
    return Endpoint();
  }
  return endpoint;
}

}  // namespace uvpp

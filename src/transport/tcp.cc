// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/tcp.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>

#include <uvpp/core/detail/stream_state.h>
#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

struct TcpCore : HandleCore {
  uv_tcp_t tcp{};
  detail::StreamState stream;
  std::function<void(int, std::shared_ptr<Tcp>)> connection_callback;

  // Queue mode (Listen(backlog) without a callback): |accepted| holds connections
  // that already arrived, |accepts| the coroutines parked in Accept(). Guarded by
  // HandleCore::mutex, like every other field a foreign thread may look at.
  bool queue_mode = false;
  bool accept_no_delay = true;
  std::size_t accept_limit = 128;
  std::deque<std::shared_ptr<Tcp>> accepted;
  std::vector<std::shared_ptr<detail::AcceptSlot>> accepts;

  detail::StreamState* stream_state() noexcept override { return &stream; }

  /// The handle is closed: nobody will ever accept on it again, so tell the
  /// waiters instead of leaving them parked until the loop itself stops.
  void OnClosed() noexcept override {
    std::deque<std::shared_ptr<Tcp>> dropped;
    std::vector<std::shared_ptr<detail::AcceptSlot>> parked;
    {
      std::lock_guard<std::mutex> lock(mutex);
      connection_callback = nullptr;
      dropped.swap(accepted);
      parked.swap(accepts);
    }
    for (auto& slot : parked) {
      slot->Deliver(UV_EOF, nullptr);
    }
    for (auto& connection : dropped) {
      connection->Close();
    }
    // A connection torn down while somebody waits for its write queue to drain:
    // the queue will never fall on its own, so release those waiters too.
    detail::StreamFailDrainWaiters(this);
    // And a coroutine parked in Read(): uv_close stops reading without ever
    // calling the read callback, so it has to be failed here or it hangs.
    detail::StreamFailReadWaiters(this);
  }
};

/// Hands |connection| to the oldest parked Accept(), or queues it.
void QueueOrDeliver(TcpCore* core, std::shared_ptr<Tcp> connection, int status) {
  std::shared_ptr<detail::AcceptSlot> slot;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    // Completed slots (cancelled waiters) are dead weight; drop them here rather
    // than in the awaiter, which may already be gone.
    core->accepts.erase(
        std::remove_if(core->accepts.begin(), core->accepts.end(),
                       [](const std::shared_ptr<detail::AcceptSlot>& parked) { return parked->completed; }),
        core->accepts.end());

    if (!core->accepts.empty()) {
      slot = core->accepts.front();
      core->accepts.erase(core->accepts.begin());
    } else if (status == 0) {
      if (core->accepted.size() >= core->accept_limit) {
        // A full accept queue must push back. Closing is what a full listen
        // backlog does at the TCP level; buffering forever is not an option.
        connection->Close();
        return;
      }
      core->accepted.push_back(std::move(connection));
      return;
    } else {
      return;  // failed accept and nobody waits for it
    }
  }
  slot->Deliver(status, std::move(connection));
}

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

int Tcp::Bind(const Endpoint& local, unsigned flags) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (!local.valid()) {
    return UV_EINVAL;
  }
#if UV_VERSION_HEX < ((1 << 16) | (49 << 8))
  if ((flags & 2u) != 0) {  // UV_TCP_REUSEPORT did not exist before 1.49
    return UV_ENOTSUP;
  }
#endif
  return uv_tcp_bind(&core->tcp, local.raw(), flags);
}

int Tcp::Listen(int backlog, ConnectionCallback on_connection) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->connection_callback = std::move(on_connection);
    core->queue_mode = false;
  }
  return uv_listen(RawStream(&core->tcp), backlog, &Tcp::OnConnection);
}

int Tcp::Listen(int backlog) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->connection_callback = nullptr;
    core->queue_mode = true;
    core->accept_limit = backlog > 0 ? static_cast<std::size_t>(backlog) : 128u;
  }
  return uv_listen(RawStream(&core->tcp), backlog, &Tcp::OnConnection);
}

bool Tcp::TryAccept(std::shared_ptr<Tcp>* out) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr || out == nullptr) {
    return false;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  if (core->accepted.empty()) {
    return false;
  }
  *out = std::move(core->accepted.front());
  core->accepted.pop_front();
  return true;
}

int Tcp::Accept(const std::shared_ptr<detail::AcceptSlot>& slot) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr || !slot) {
    return UV_EBADF;
  }

  std::shared_ptr<Tcp> queued;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    if (core->closed.load(std::memory_order_acquire)) {
      return UV_EOF;
    }
    if (!core->accepted.empty()) {
      queued = std::move(core->accepted.front());
      core->accepted.pop_front();
    } else {
      core->accepts.push_back(slot);
      return 0;
    }
  }

  // Never complete inside Accept(): a coroutine calling this from await_suspend()
  // must not be resumed from its own await_suspend. One loop hop is the price of
  // a uniform contract.
  Loop* loop = core->loop;
  if (loop == nullptr || !loop->Post([slot, queued]() mutable { slot->Deliver(0, std::move(queued)); })) {
    slot->Deliver(0, std::move(queued));
  }
  return 0;
}

void Tcp::DropAccept(const std::shared_ptr<detail::AcceptSlot>& slot) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  core->accepts.erase(
      std::remove(core->accepts.begin(), core->accepts.end(), slot), core->accepts.end());
}

std::size_t Tcp::PendingAccepts() const {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return 0;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  return core->accepted.size() + core->accepts.size();
}

void Tcp::OnConnection(uv_stream_t* server, int status) {
  auto* core = static_cast<TcpCore*>(server->data);

  ConnectionCallback callback;
  bool queue_mode = false;
  bool no_delay = true;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    queue_mode = core->queue_mode;
    no_delay = core->accept_no_delay;
    if (!queue_mode) {
      callback = core->connection_callback;
    }
  }

  if (queue_mode) {
    if (status < 0) {
      QueueOrDeliver(core, nullptr, status);
      return;
    }
    int rc = 0;
    std::shared_ptr<Tcp> connection = Tcp::Create(core->loop, &rc);
    if (!connection) {
      QueueOrDeliver(core, nullptr, rc < 0 ? rc : UV_ENOMEM);
      return;
    }
    rc = uv_accept(server, RawStream(connection->raw_tcp()));
    if (rc < 0) {
      connection->Close();
      QueueOrDeliver(core, nullptr, rc);
      return;
    }
    if (no_delay) uv_tcp_nodelay(&connection->core_as<TcpCore>()->tcp, 1);
    QueueOrDeliver(core, std::move(connection), 0);
    return;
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
  if (no_delay) uv_tcp_nodelay(&connection->core_as<TcpCore>()->tcp, 1);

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

detail::ReadSlot* Tcp::ReadSlotPtr() noexcept {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return nullptr;
  }
  auto* state = core->stream_state();
  return state != nullptr ? &state->read_slot : nullptr;
}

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

int Tcp::WriteV(std::span<const std::string_view> parts, WriteCallback done) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamWriteV(core, parts.data(), parts.size(), std::move(done));
}

int Tcp::WriteShared(std::shared_ptr<const ByteBuffer> owner, std::string_view slice,
                     WriteCallback done) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamWriteShared(core, std::move(owner), slice, std::move(done));
}

void Tcp::SetWritePool(std::shared_ptr<ByteBufferPool> pool) {
  detail::StreamSetWritePool(core(), std::move(pool));
}

int Tcp::TryWriteV(std::span<const std::string_view> parts) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamTryWriteV(core, RawStream(&core->tcp), parts.data(), parts.size());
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

int Tcp::Adopt(int fd) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (fd < 0) return UV_EBADF;
  // `uv_tcp_open()` takes almost anything (it does not ask the kernel what the
  // descriptor is), so check first: a regular file or an AF_UNIX socket adopted
  // here would look fine now and misbehave as soon as libuv polls it.
  {
    int so_type = 0;
    uv_os_sock_t sock = fd;
#if defined(_WIN32)
    int len = static_cast<int>(sizeof(so_type));
    if (getsockopt(sock, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&so_type), &len) != 0) {
      return UV_ENOTSOCK;
    }
#else
    socklen_t len = static_cast<socklen_t>(sizeof(so_type));
    if (getsockopt(sock, SOL_SOCKET, SO_TYPE, &so_type, &len) != 0) {
      return UV_ENOTSOCK;
    }
#endif
    if (so_type != SOCK_STREAM) return UV_EPROTOTYPE;
    struct sockaddr_storage addr {};
#if defined(_WIN32)
    int addr_len = static_cast<int>(sizeof(addr));
    if (getsockname(sock, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) != 0) {
      return UV_ENOTSOCK;
    }
#else
    socklen_t addr_len = static_cast<socklen_t>(sizeof(addr));
    if (getsockname(sock, reinterpret_cast<struct sockaddr*>(&addr), &addr_len) != 0) {
      return UV_ENOTSOCK;
    }
#endif
    if (addr.ss_family != AF_INET && addr.ss_family != AF_INET6) return UV_EAFNOSUPPORT;
  }
  const int rc = uv_tcp_open(&core->tcp, fd);
  if (rc < 0) return rc;
  // Accepted sockets do not inherit TCP_NODELAY on Linux, so the accept path
  // sets it per connection; a connection that arrives through Adopt has to get
  // the same treatment or it would silently differ from its siblings.
  (void)uv_tcp_nodelay(&core->tcp, 1);
  return 0;
}

// --- options ----------------------------------------------------------------

int Tcp::SetNoDelay(bool enable) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return uv_tcp_nodelay(&core->tcp, enable ? 1 : 0);
}

int Tcp::SetAcceptNoDelay(bool enable) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  core->accept_no_delay = enable;
  return 0;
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

int Tcp::SetOptions(const SocketOptions& options, SocketOptionsReport* report) {
  uv_os_sock_t socket = static_cast<uv_os_sock_t>(0);
  const int rc = NativeSocket(&socket);
  if (rc < 0) {
    if (report != nullptr) {
      *report = SocketOptionsReport{};
    }
    return rc;
  }
  return ApplySocketOptions(socket, options, report);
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

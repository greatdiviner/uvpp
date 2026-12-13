// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/tcp.h>

#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/error.h>
#include <uvpp/loop.h>

namespace uvpp {
namespace {

/// One in-flight uv_write() request. Lives until libuv reports completion, which
/// includes the "handle got closed" case (libuv then calls back with
/// UV_ECANCELED) - exactly like the core reference of a handle.
struct WriteRequest {
  uv_write_t request{};
  std::string data;
  std::function<void(int)> callback;
};

/// One in-flight uv_shutdown() request.
struct ShutdownRequest {
  uv_shutdown_t request{};
  std::function<void(int)> callback;
};

constexpr std::size_t kMinReadBuffer = 1024;
constexpr std::size_t kDefaultReadBuffer = 16 * 1024;

struct TcpCore : HandleCore {
  uv_tcp_t tcp{};
  std::function<void(int, std::shared_ptr<Tcp>)> connection_callback;
  std::function<void(int, std::string_view)> read_callback;
  std::vector<char> read_buffer;
  std::size_t read_buffer_size = kDefaultReadBuffer;

  uv_connect_t connect_request{};
  std::function<void(int)> connect_callback;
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

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->connect_callback = std::move(done);
  }

  core->connect_request.data = core;
  const int rc = uv_tcp_connect(&core->connect_request, &core->tcp, remote.raw(), &Tcp::OnConnect);
  if (rc < 0) {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->connect_callback = nullptr;
  }
  return rc;
}

void Tcp::OnConnect(uv_connect_t* request, int status) {
  auto* core = static_cast<TcpCore*>(request->data);

  std::function<void(int)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = std::move(core->connect_callback);
    core->connect_callback = nullptr;
  }

  if (callback) {
    callback(status);
  }
}

// --- reading ----------------------------------------------------------------

int Tcp::ReadStart(ReadCallback on_read) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }

  if (core->read_buffer_size < kMinReadBuffer) {
    core->read_buffer_size = kMinReadBuffer;
  }
  // Allocated once per connection and reused: libuv hands the same buffer to
  // every read, and the data is consumed synchronously in OnRead().
  if (core->read_buffer.size() < core->read_buffer_size) {
    core->read_buffer.resize(core->read_buffer_size);
  }

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->read_callback = std::move(on_read);
  }

  return uv_read_start(RawStream(&core->tcp), &Tcp::OnAlloc, &Tcp::OnRead);
}

void Tcp::ReadStop() {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return;
  }
  uv_read_stop(RawStream(&core->tcp));
}

void Tcp::OnAlloc(uv_handle_t* handle, std::size_t suggested_size, uv_buf_t* buf) {
  auto* core = static_cast<TcpCore*>(handle->data);

  std::size_t want = core->read_buffer_size;
  if (want < kMinReadBuffer) {
    want = kMinReadBuffer;
  }
  // Honour libuv's hint when it asks for something bigger (large TLS records,
  // jumbo frames, ...) but never grow unbounded.
  if (suggested_size > want && suggested_size <= 256 * 1024) {
    want = suggested_size;
  }
  if (core->read_buffer.size() < want) {
    core->read_buffer.resize(want);
  }

  buf->base = core->read_buffer.data();
  buf->len = core->read_buffer.size();
}

void Tcp::OnRead(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  auto* core = static_cast<TcpCore*>(stream->data);

  std::function<void(int, std::string_view)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = core->read_callback;
  }

  if (nread > 0) {
    if (callback) {
      callback(0, std::string_view(buf->base, static_cast<std::size_t>(nread)));
    }
    return;
  }
  if (nread == 0) {
    // Nothing to read (spurious wakeup after a short read).
    return;
  }

  // EOF or error: libuv has already stopped reading this stream.
  if (callback) {
    callback(static_cast<int>(nread), std::string_view());
  }
}

// --- writing ----------------------------------------------------------------

int Tcp::Write(std::string_view data, WriteCallback done) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (core->close_requested.load(std::memory_order_acquire)) {
    return UV_ECANCELED;
  }

  auto* request = new WriteRequest();
  request->data.assign(data.data(), data.size());
  request->callback = std::move(done);

  uv_buf_t buf = uv_buf_init(request->data.empty() ? const_cast<char*>("") : &request->data[0],
                             static_cast<unsigned>(request->data.size()));

  const int rc = uv_write(&request->request, RawStream(&core->tcp), &buf, 1, &Tcp::OnWrite);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

int Tcp::TryWrite(std::string_view data) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (data.empty()) {
    return 0;
  }
  uv_buf_t buf = uv_buf_init(const_cast<char*>(data.data()), static_cast<unsigned>(data.size()));
  return uv_try_write(RawStream(&core->tcp), &buf, 1);
}

void Tcp::OnWrite(uv_write_t* request, int status) {
  // The uv_write_t is the first member of WriteRequest (standard layout), so the
  // addresses coincide.
  std::unique_ptr<WriteRequest> holder(reinterpret_cast<WriteRequest*>(request));
  if (holder->callback) {
    holder->callback(status);
  }
}

int Tcp::Shutdown(WriteCallback done) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }

  auto* request = new ShutdownRequest();
  request->callback = std::move(done);

  const int rc = uv_shutdown(&request->request, RawStream(&core->tcp), &Tcp::OnShutdown);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

void Tcp::OnShutdown(uv_shutdown_t* request, int status) {
  std::unique_ptr<ShutdownRequest> holder(reinterpret_cast<ShutdownRequest*>(request));
  if (holder->callback) {
    holder->callback(status);
  }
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

void Tcp::SetReadBufferSize(std::size_t bytes) {
  auto* core = core_as<TcpCore>();
  if (core == nullptr) {
    return;
  }
  core->read_buffer_size = bytes < kMinReadBuffer ? kMinReadBuffer : bytes;
  if (core->read_buffer.size() < core->read_buffer_size) {
    core->read_buffer.resize(core->read_buffer_size);
  }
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

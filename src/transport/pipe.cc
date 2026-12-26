// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/pipe.h>

#include <mutex>
#include <string>
#include <utility>

#include <uvpp/core/detail/stream_state.h>
#include <uvpp/core/error.h>
#include <uvpp/core/loop.h>

namespace uvpp {
namespace {

struct PipeCore : HandleCore {
  uv_pipe_t pipe{};
  detail::StreamState stream;
  std::function<void(int, std::shared_ptr<Pipe>)> connection_callback;

  detail::StreamState* stream_state() noexcept override { return &stream; }

  /// The pipe is gone: a coroutine parked in Drain() would wait for a queue that
  /// can no longer fall, and one parked in Read() would wait for a callback that
  /// never comes. Wake both now.
  void OnClosed() noexcept override {
    detail::StreamFailDrainWaiters(this);
    detail::StreamFailReadWaiters(this);
  }
};

/// uv_pipe_bind2()/uv_pipe_connect2() exist since libuv 1.41. They are the only
/// way to pass a name with an embedded NUL (the Linux/Android abstract
/// namespace), because the older entry points take a NUL terminated C string.
#if defined(UV_VERSION_HEX) && UV_VERSION_HEX >= 0x012900
#define UVPP_PIPE_LENGTH_AWARE 1
#else
#define UVPP_PIPE_LENGTH_AWARE 0
#endif

}  // namespace

std::shared_ptr<Pipe> Pipe::Create(Loop* loop, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Pipe> pipe(new Pipe(loop, error));
  if (pipe->core() == nullptr) {
    return nullptr;
  }
  return pipe;
}

std::shared_ptr<Pipe> Pipe::Adopt(Loop* loop, uv_file file, int* error) {
  detail::StoreError(error, 0);
  if (loop == nullptr) {
    detail::StoreError(error, UV_EINVAL);
    return nullptr;
  }
  std::shared_ptr<Pipe> pipe(new Pipe(loop, error));
  if (pipe->core() == nullptr) {
    return nullptr;
  }
  const int rc = uv_pipe_open(pipe->raw_pipe(), file);
  if (rc < 0) {
    detail::StoreError(error, rc);
    pipe->Close();
    return nullptr;
  }
  return pipe;
}

Pipe::Pipe(Loop* loop, int* error) noexcept : Handle(loop, HandleType::kPipe, new PipeCore()) {
  auto* core = core_as<PipeCore>();
  // ipc == 0: no handle passing. uv_pipe_chmod/uv_write2 style fd passing stays
  // out of scope until something actually needs it.
  const int rc = uv_pipe_init(loop->raw(), &core->pipe, 0);
  if (rc < 0) {
    detail::StoreError(error, rc);
    AbortInit();
    return;
  }
  detail::AttachNode(core, reinterpret_cast<uv_handle_t*>(&core->pipe));
}

uv_pipe_t* Pipe::raw_pipe() noexcept {
  auto* core = core_as<PipeCore>();
  return core != nullptr ? &core->pipe : nullptr;
}

uv_stream_t* Pipe::RawStream(uv_pipe_t* pipe) { return reinterpret_cast<uv_stream_t*>(pipe); }

std::string Pipe::Name(const std::string& base) {
#if defined(_WIN32)
  return "\\\\.\\pipe\\" + base;
#else
  return base;
#endif
}

// --- server -----------------------------------------------------------------

int Pipe::Bind(const std::string& name) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (name.empty()) {
    return UV_EINVAL;
  }
#if UVPP_PIPE_LENGTH_AWARE
  return uv_pipe_bind2(&core->pipe, name.data(), name.size(), 0);
#else
  if (name.find('\0') != std::string::npos) {
    return UV_EINVAL;  // the abstract namespace needs uv_pipe_bind2()
  }
  return uv_pipe_bind(&core->pipe, name.c_str());
#endif
}

int Pipe::Listen(int backlog, ConnectionCallback on_connection) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    core->connection_callback = std::move(on_connection);
  }
  return uv_listen(RawStream(&core->pipe), backlog, &Pipe::OnConnection);
}

void Pipe::OnConnection(uv_stream_t* server, int status) {
  auto* core = static_cast<PipeCore*>(server->data);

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

  // The accepted connection is a fresh handle owned by the callback; dropping
  // the last reference closes it.
  int rc = 0;
  std::shared_ptr<Pipe> connection = Pipe::Create(core->loop, &rc);
  if (!connection) {
    if (callback) {
      callback(rc < 0 ? rc : UV_ENOMEM, nullptr);
    }
    return;
  }

  rc = uv_accept(server, RawStream(connection->raw_pipe()));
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

int Pipe::Connect(const std::string& name, ConnectCallback done) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  if (name.empty()) {
    return UV_EINVAL;
  }

  uv_connect_t* request = detail::StreamBeginConnect(core, std::move(done));
  if (request == nullptr) {
    return UV_EBADF;
  }

#if UVPP_PIPE_LENGTH_AWARE
  const int rc = uv_pipe_connect2(request, &core->pipe, name.data(), name.size(), 0,
                                  &detail::StreamOnConnect);
  if (rc < 0) {
    detail::StreamCancelConnect(core);
  }
  return rc;
#else
  if (name.find('\0') != std::string::npos) {
    detail::StreamCancelConnect(core);
    return UV_EINVAL;
  }
  // The legacy entry point reports every failure (missing server included)
  // through the callback and returns void.
  uv_pipe_connect(request, &core->pipe, name.c_str(), &detail::StreamOnConnect);
  return 0;
#endif
}

// --- reading / writing ------------------------------------------------------

detail::ReadSlot* Pipe::ReadSlotPtr() noexcept {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return nullptr;
  }
  auto* state = core->stream_state();
  return state != nullptr ? &state->read_slot : nullptr;
}

int Pipe::ReadStart(ReadCallback on_read) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamReadStart(core, RawStream(&core->pipe), std::move(on_read));
}

void Pipe::ReadStop() {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return;
  }
  detail::StreamReadStop(core, RawStream(&core->pipe));
}

int Pipe::Write(std::string_view data, WriteCallback done) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamWrite(core, RawStream(&core->pipe), data, std::move(done));
}

int Pipe::WriteV(std::span<const std::string_view> parts, WriteCallback done) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamWriteV(core, parts.data(), parts.size(), std::move(done));
}

int Pipe::WriteShared(std::shared_ptr<const ByteBuffer> owner, std::string_view slice,
                      WriteCallback done) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamWriteShared(core, std::move(owner), slice, std::move(done));
}

void Pipe::SetWritePool(std::shared_ptr<ByteBufferPool> pool) {
  detail::StreamSetWritePool(core(), std::move(pool));
}

int Pipe::TryWrite(std::string_view data) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamTryWrite(core, RawStream(&core->pipe), data);
}

int Pipe::Shutdown(WriteCallback done) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return UV_EBADF;
  }
  return detail::StreamShutdown(core, RawStream(&core->pipe), std::move(done));
}

std::size_t Pipe::WriteQueueSize() const {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return 0;
  }
  return uv_stream_get_write_queue_size(RawStream(&core->pipe));
}

void Pipe::SetReadBufferSize(std::size_t bytes) {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return;
  }
  detail::StreamSetReadBufferSize(core, bytes);
}

std::string Pipe::GetName(bool peer) const {
  auto* core = core_as<PipeCore>();
  if (core == nullptr) {
    return std::string();
  }

  // ssize is in/out: on UV_ENOBUFS libuv writes the required size back.
  std::string buffer(256, '\0');
  std::size_t size = buffer.size();
  int rc = peer ? uv_pipe_getpeername(&core->pipe, &buffer[0], &size)
                : uv_pipe_getsockname(&core->pipe, &buffer[0], &size);
  if (rc == UV_ENOBUFS && size > buffer.size()) {
    buffer.assign(size, '\0');
    rc = peer ? uv_pipe_getpeername(&core->pipe, &buffer[0], &size)
              : uv_pipe_getsockname(&core->pipe, &buffer[0], &size);
  }
  if (rc < 0) {
    return std::string();
  }
  buffer.resize(size);
  return buffer;
}

std::string Pipe::LocalName() const { return GetName(false); }

std::string Pipe::PeerName() const { return GetName(true); }

#undef UVPP_PIPE_LENGTH_AWARE

}  // namespace uvpp

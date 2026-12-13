// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/detail/stream_state.h>

#include <climits>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <uvpp/detail/handle_core.h>

namespace uvpp {
namespace detail {
namespace {

/// uv_buf_t::len cannot express more than 4 GiB - 1, on any platform.
constexpr std::size_t kMaxUvBufLength = 0xFFFFFFFFu;

/// One in-flight uv_write() request. Lives until libuv reports completion, which
/// includes the "handle got closed" case (libuv then calls back with
/// UV_ECANCELED), just like the core reference of a handle.
struct WriteRequest {
  uv_write_t request{};
  std::string data;
  std::function<void(int)> callback;
};

struct ShutdownRequest {
  uv_shutdown_t request{};
  std::function<void(int)> callback;
};

void OnWrite(uv_write_t* request, int status) {
  // uv_write_t is the first member, so the addresses coincide.
  std::unique_ptr<WriteRequest> holder(reinterpret_cast<WriteRequest*>(request));
  if (holder->callback) {
    holder->callback(status);
  }
}

void OnShutdown(uv_shutdown_t* request, int status) {
  std::unique_ptr<ShutdownRequest> holder(reinterpret_cast<ShutdownRequest*>(request));
  if (holder->callback) {
    holder->callback(status);
  }
}

void OnAlloc(uv_handle_t* handle, std::size_t suggested_size, uv_buf_t* buf) {
  auto* core = static_cast<HandleCore*>(handle->data);
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    buf->base = nullptr;
    buf->len = 0;
    return;
  }

  std::size_t want = state->read_buffer_size;
  if (want < kMinStreamReadBuffer) {
    want = kMinStreamReadBuffer;
  }
  // Honour libuv's hint when it asks for something bigger (large TLS records,
  // jumbo frames, ...) but never grow unbounded.
  if (suggested_size > want && suggested_size <= 256 * 1024) {
    want = suggested_size;
  }
  if (state->read_buffer.size() < want) {
    state->read_buffer.resize(want);
  }

  buf->base = state->read_buffer.data();
  // uv_buf_t::len is a 32 bit unsigned on Windows and size_t elsewhere.
  buf->len = static_cast<unsigned>(state->read_buffer.size() > kMaxUvBufLength
                                       ? kMaxUvBufLength
                                       : state->read_buffer.size());
}

void OnRead(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  auto* core = static_cast<HandleCore*>(stream->data);
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    return;
  }

  std::function<void(int, std::string_view)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = state->read_callback;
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

}  // namespace

int StreamReadStart(HandleCore* core, uv_stream_t* stream,
                    std::function<void(int, std::string_view)> on_read) {
  if (core == nullptr || stream == nullptr) {
    return UV_EBADF;
  }
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return UV_EINVAL;
  }

  if (state->read_buffer_size < kMinStreamReadBuffer) {
    state->read_buffer_size = kMinStreamReadBuffer;
  }
  // Allocated once per stream and reused: libuv hands the same buffer to every
  // read, and the data is consumed synchronously in OnRead().
  if (state->read_buffer.size() < state->read_buffer_size) {
    state->read_buffer.resize(state->read_buffer_size);
  }

  {
    std::lock_guard<std::mutex> lock(core->mutex);
    state->read_callback = std::move(on_read);
  }

  return uv_read_start(stream, &OnAlloc, &OnRead);
}

void StreamReadStop(HandleCore* core, uv_stream_t* stream) {
  if (core == nullptr || stream == nullptr) {
    return;
  }
  uv_read_stop(stream);
}

void StreamSetReadBufferSize(HandleCore* core, std::size_t bytes) {
  if (core == nullptr) {
    return;
  }
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return;
  }
  state->read_buffer_size = bytes < kMinStreamReadBuffer ? kMinStreamReadBuffer : bytes;
  if (state->read_buffer.size() < state->read_buffer_size) {
    state->read_buffer.resize(state->read_buffer_size);
  }
}

int StreamWrite(HandleCore* core, uv_stream_t* stream, std::string_view data,
                std::function<void(int)> done) {
  if (core == nullptr || stream == nullptr) {
    return UV_EBADF;
  }
  if (core->close_requested.load(std::memory_order_acquire)) {
    return UV_ECANCELED;
  }
  // uv_buf_t::len is a 32 bit unsigned on every platform.
  if (data.size() > UINT_MAX) {
    return UV_EINVAL;
  }

  auto* request = new WriteRequest();
  request->data.assign(data.data(), data.size());
  request->callback = std::move(done);

  uv_buf_t buf = uv_buf_init(request->data.empty() ? const_cast<char*>("") : &request->data[0],
                             static_cast<unsigned>(request->data.size()));

  const int rc = uv_write(&request->request, stream, &buf, 1, &OnWrite);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

int StreamTryWrite(HandleCore* core, uv_stream_t* stream, std::string_view data) {
  if (core == nullptr || stream == nullptr) {
    return UV_EBADF;
  }
  if (data.empty()) {
    return 0;
  }
  if (data.size() > UINT_MAX) {
    return UV_EINVAL;
  }
  uv_buf_t buf = uv_buf_init(const_cast<char*>(data.data()), static_cast<unsigned>(data.size()));
  return uv_try_write(stream, &buf, 1);
}

int StreamShutdown(HandleCore* core, uv_stream_t* stream, std::function<void(int)> done) {
  if (core == nullptr || stream == nullptr) {
    return UV_EBADF;
  }

  auto* request = new ShutdownRequest();
  request->callback = std::move(done);

  const int rc = uv_shutdown(&request->request, stream, &OnShutdown);
  if (rc < 0) {
    delete request;
  }
  return rc;
}

uv_connect_t* StreamBeginConnect(HandleCore* core, std::function<void(int)> done) {
  if (core == nullptr) {
    return nullptr;
  }
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    state->connect_callback = std::move(done);
  }
  state->connect_request.data = core;
  return &state->connect_request;
}

void StreamCancelConnect(HandleCore* core) {
  if (core == nullptr) {
    return;
  }
  StreamState* state = core->stream_state();
  if (state == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(core->mutex);
  state->connect_callback = nullptr;
}

void StreamOnConnect(uv_connect_t* request, int status) {
  auto* core = static_cast<HandleCore*>(request->data);
  StreamState* state = core != nullptr ? core->stream_state() : nullptr;
  if (state == nullptr) {
    return;
  }

  std::function<void(int)> callback;
  {
    std::lock_guard<std::mutex> lock(core->mutex);
    callback = std::move(state->connect_callback);
    state->connect_callback = nullptr;
  }

  if (callback) {
    callback(status);
  }
}

int StreamSetKernelBuffer(uv_handle_t* node, bool send, std::size_t bytes) {
  if (node == nullptr) {
    return UV_EBADF;
  }
  // int is 32 bit on every platform libuv supports, while size_t is not.
  if (bytes > static_cast<std::size_t>(INT_MAX)) {
    return UV_EINVAL;
  }
  int value = static_cast<int>(bytes);
  return send ? uv_send_buffer_size(node, &value) : uv_recv_buffer_size(node, &value);
}

}  // namespace detail
}  // namespace uvpp

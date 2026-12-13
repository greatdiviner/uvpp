// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/export.h>

#include <uv.h>

#include <cstddef>
#include <functional>
#include <string_view>
#include <vector>

namespace uvpp {

struct HandleCore;

namespace detail {

/// Smallest buffer handed to uv_read_start(); libuv treats a zero sized buffer
/// as an error.
constexpr std::size_t kMinStreamReadBuffer = 1024;
constexpr std::size_t kDefaultStreamReadBuffer = 16 * 1024;

/// Everything a uv_stream_t needs that is not the libuv handle itself.
///
/// Tcp and Pipe are the same handle kind to libuv (uv_stream_t), so they share
/// the read path (alloc/read callbacks over one reusable buffer), the write path
/// (heap allocated uv_write_t requests) and the connect path (uv_connect_t).
/// Only creation, bind/listen and the connect syscall differ, and those stay in
/// the concrete class. The point of the split is that there is exactly one
/// implementation of the read/write state machine, so a fix lands in both.
struct UVPP_API StreamState {
  std::function<void(int, std::string_view)> read_callback;
  std::vector<char> read_buffer;
  std::size_t read_buffer_size = kDefaultStreamReadBuffer;

  uv_connect_t connect_request{};
  std::function<void(int)> connect_callback;
};

// --- reading -----------------------------------------------------------------

/// Starts reading. |on_read| runs on the loop thread; the data view points into
/// the stream's reusable buffer and is only valid during the call.
int StreamReadStart(HandleCore* core, uv_stream_t* stream,
                    std::function<void(int, std::string_view)> on_read);
void StreamReadStop(HandleCore* core, uv_stream_t* stream);

/// Size of the per-stream read buffer; clamped to at least 1 KiB.
void StreamSetReadBufferSize(HandleCore* core, std::size_t bytes);

// --- writing -----------------------------------------------------------------

/// Copies |data| into a request and queues it.
int StreamWrite(HandleCore* core, uv_stream_t* stream, std::string_view data,
                std::function<void(int)> done);
/// Hands |data| to the kernel if it has room right now, without queueing.
int StreamTryWrite(HandleCore* core, uv_stream_t* stream, std::string_view data);
int StreamShutdown(HandleCore* core, uv_stream_t* stream, std::function<void(int)> done);

// --- connecting --------------------------------------------------------------

/// Stores |done| and returns the request for uv_tcp_connect()/uv_pipe_connect().
uv_connect_t* StreamBeginConnect(HandleCore* core, std::function<void(int)> done);
/// Clears the callback after the connect call itself failed.
void StreamCancelConnect(HandleCore* core);
/// Completion routine shared by every stream type.
void StreamOnConnect(uv_connect_t* request, int status);

// --- socket options ----------------------------------------------------------

/// uv_send_buffer_size() / uv_recv_buffer_size(): the *kernel* buffer, not the
/// uvpp read buffer. |bytes| == 0 asks the OS to go back to its default.
int StreamSetKernelBuffer(uv_handle_t* node, bool send, std::size_t bytes);

}  // namespace detail
}  // namespace uvpp

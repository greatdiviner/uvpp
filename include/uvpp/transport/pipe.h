// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/detail/stream_state.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include <uvpp/core/buffer.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/handle.h>

namespace uvpp {

/// uv_pipe_t wrapped for both roles: Unix domain sockets on POSIX, named pipes
/// on Windows, and the transport for child stdio once uv_spawn exists.
///
/// Server
/// ------
///     auto server = Pipe::Create(loop, &rc);
///     rc = server->Bind(uvpp::Pipe::Name("uvpp-demo"));
///     rc = server->Listen(64, [](int status, std::shared_ptr<Pipe> conn) { ... });
///
/// Client
/// ------
///     auto client = Pipe::Create(loop, &rc);
///     client->Connect(Pipe::Name("uvpp-demo"), [](int status) { ... });
///     client->Write("hello");
///
/// Naming (this is where the platforms differ, so uvpp does not hide it)
/// ---------------------------------------------------------------------
///   Windows  "\\\\.\\pipe\\uvpp-demo" - libuv passes the string to
///            CreateNamedPipe()/CreateFile() unchanged, so the prefix is part of
///            the name. Pipe::Name("uvpp-demo") returns exactly that.
///   POSIX    a filesystem path, e.g. "/tmp/uvpp-demo.sock". The path is NOT
///            unlinked by libuv when the server closes; the owner has to
///            unlink() it (the tests and the example do).
///   Linux /  abstract namespace: pass a name that starts with '\0'. Such a name
///   Android  never touches the filesystem and disappears with the last socket.
///            uvpp uses uv_pipe_bind2()/uv_pipe_connect2() so an embedded NUL is
///            passed through instead of truncating the name.
///
/// Threading: everything except Close() must run on the loop thread. The read
/// buffer handed to the read callback is only valid for the duration of that
/// callback - copy it if you need to keep it.
class UVPP_API Pipe : public Handle {
 public:
  using ConnectionCallback = std::function<void(int status, std::shared_ptr<Pipe> connection)>;
  /// |status| == 0: |data| holds the bytes that arrived (valid only during this
  /// call). UV_EOF: the peer closed its end. Other negative values: error.
  using ReadCallback = std::function<void(int status, std::string_view data)>;
  using WriteCallback = std::function<void(int status)>;
  using ConnectCallback = std::function<void(int status)>;

  /// Returns null and writes the negative libuv code to |error| on failure.
  static std::shared_ptr<Pipe> Create(Loop* loop, int* error = nullptr);

  /// Wraps an existing descriptor with uv_pipe_open() and takes ownership of it.
  /// |file| is what libuv calls a uv_file: a POSIX fd, or on Windows a CRT
  /// descriptor (from _open()/_pipe()/_dup()), *not* a HANDLE - libuv calls
  /// _get_osfhandle() on it. Handles without a descriptor reject it with
  /// UV_EBADF.
  static std::shared_ptr<Pipe> Adopt(Loop* loop, uv_file file, int* error = nullptr);

  /// Builds the platform name for |base|; see the class comment. Handy for tests
  /// and examples, and the only place that knows about the Windows prefix.
  static std::string Name(const std::string& base);

  // --- server ---------------------------------------------------------------

  /// Binds to |name| (see the naming table above). On POSIX the path must be
  /// unlinked by the caller before reusing it.
  int Bind(const std::string& name);
  /// Starts accepting; requires Bind() first.
  int Listen(int backlog, ConnectionCallback on_connection);

  // --- client ---------------------------------------------------------------

  /// Starts a non-blocking connect; |done| runs on the loop thread. A missing
  /// server is reported as UV_ENOENT (Windows: ERROR_FILE_NOT_FOUND) in |done|.
  int Connect(const std::string& name, ConnectCallback done);

  // --- both -----------------------------------------------------------------

  int ReadStart(ReadCallback on_read);
  void ReadStop();

  /// The stream-owned read slot. `ReadFrom()` uses it so a chunk does not
  /// allocate a slot and a heap-backed callback; null when the handle is gone.
  /// Not part of the transport contract: a transport without it simply keeps the
  /// allocating path.
  detail::ReadSlot* ReadSlotPtr() noexcept;

  /// Copies |data| and queues it; |done| runs after the whole buffer was written.
  int Write(std::string_view data, WriteCallback done = {});
  /// All segments as one write (one request, one writev()).
  int WriteV(std::span<const std::string_view> parts, WriteCallback done = {});
  /// Zero copy; |owner| outlives the request. |slice| must view into |owner|.
  int WriteShared(std::shared_ptr<const ByteBuffer> owner, std::string_view slice = {},
                  WriteCallback done = {});
  /// Pool the coalescing writes copy into (null = the process-wide default).
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool);
  /// Writes what the pipe accepts right now (> 0, 0, or UV_EAGAIN).
  int TryWrite(std::string_view data);
  /// Half-closes the sending side. |done| runs when libuv finished.
  int Shutdown(WriteCallback done = {});

  /// Bytes queued in libuv and not yet handed to the OS.
  std::size_t WriteQueueSize() const;

  /// The name the socket is bound to / connected from
  /// (uv_pipe_getsockname / uv_pipe_getpeername). On Windows this is the
  /// "\\\\?\\pipe\\..." form, which is the same pipe as "\\\\.\\pipe\\...".
  /// Empty when the pipe is not bound/connected or the name does not fit.
  std::string LocalName() const;
  std::string PeerName() const;

  /// Size of the per-connection read buffer (default 16 KiB). Applies to future
  /// ReadStart() calls; must stay >= 1 KiB.
  void SetReadBufferSize(std::size_t bytes);

 private:
  Pipe(Loop* loop, int* error) noexcept;

  uv_pipe_t* raw_pipe() noexcept;
  static uv_stream_t* RawStream(uv_pipe_t* pipe);
  std::string GetName(bool peer) const;

  static void OnConnection(uv_stream_t* server, int status);
};

}  // namespace uvpp

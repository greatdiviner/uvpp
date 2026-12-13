// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>

#include <uvpp/endpoint.h>
#include <uvpp/handle.h>

namespace uvpp {

/// uv_tcp_t wrapped for both roles.
///
/// Server
/// ------
///     int rc = 0;
///     auto server = Tcp::Create(loop, &rc);
///     rc = server->Bind(Endpoint::AnyIpv4(8080));
///     rc = server->Listen(128, [](int status, std::shared_ptr<Tcp> conn) {
///       if (status < 0) { /* accept failed */ return; }
///       conn->ReadStart([](int status, std::string_view data) { ... });
///     });
///
/// Client
/// ------
///     auto client = Tcp::Create(loop, &rc);
///     rc = client->Connect(Endpoint::Parse("127.0.0.1:8080"), [](int status) { ... });
///     client->Write("hello", [](int status) { ... });
///
/// Both roles then use ReadStart()/Write()/Shutdown().
///
/// Threading: everything except Close() must run on the loop thread. The read
/// buffer handed to the read callback is only valid for the duration of that
/// callback - copy it if you need to keep it.
class Tcp : public Handle {
 public:
  /// Called once per accepted connection, on the loop thread. |status| < 0 means
  /// the accept itself failed (|connection| is then null).
  using ConnectionCallback = std::function<void(int status, std::shared_ptr<Tcp> connection)>;
  /// |status| == 0: |data| holds the bytes that arrived (valid only during this
  /// call). UV_EOF: the peer closed its side. Other negative values: error.
  using ReadCallback = std::function<void(int status, std::string_view data)>;
  using WriteCallback = std::function<void(int status)>;
  using ConnectCallback = std::function<void(int status)>;

  /// Returns null and writes the negative libuv code to |error| on failure.
  static std::shared_ptr<Tcp> Create(Loop* loop, int* error = nullptr);

  // --- server ---------------------------------------------------------------

  /// Binds to |local|; port 0 asks the OS for an ephemeral port (see Local()).
  int Bind(const Endpoint& local);
  /// Starts accepting. uv_listen() only becomes effective after Bind().
  int Listen(int backlog, ConnectionCallback on_connection);

  // --- client ---------------------------------------------------------------

  /// Starts a non-blocking connect; |done| runs on the loop thread.
  int Connect(const Endpoint& remote, ConnectCallback done);

  // --- both -----------------------------------------------------------------

  int ReadStart(ReadCallback on_read);
  void ReadStop();

  /// Copies |data| and queues it; |done| runs after the whole buffer was written.
  int Write(std::string_view data, WriteCallback done = {});
  /// Writes what the socket accepts right now. Returns the number of bytes
  /// written (> 0), 0, or UV_EAGAIN when the kernel buffer is full.
  int TryWrite(std::string_view data);
  /// Half-closes the sending side (sends FIN). |done| runs when libuv finished.
  int Shutdown(WriteCallback done = {});

  int SetNoDelay(bool enable);
  /// |delay_seconds| == 0 keeps the OS default.
  int SetKeepAlive(bool enable, unsigned delay_seconds = 0);

  Endpoint Local() const;
  Endpoint Remote() const;

  /// Size of the per-connection read buffer (default 16 KiB). Applies to future
  /// ReadStart() calls; must stay >= 1 KiB.
  void SetReadBufferSize(std::size_t bytes);

 private:
  Tcp(Loop* loop, int* error) noexcept;

  uv_tcp_t* raw_tcp() noexcept;
  static uv_stream_t* RawStream(uv_tcp_t* tcp);

  static void OnConnection(uv_stream_t* server, int status);
  static void OnAlloc(uv_handle_t* handle, std::size_t suggested_size, uv_buf_t* buf);
  static void OnRead(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf);
  static void OnWrite(uv_write_t* request, int status);
  static void OnShutdown(uv_shutdown_t* request, int status);
  static void OnConnect(uv_connect_t* request, int status);
};

}  // namespace uvpp

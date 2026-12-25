// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <functional>
#include <memory>

#include <uvpp/core/handle.h>

namespace uvpp {

/// uv_poll_t: readiness notifications for one file descriptor / socket.
///
/// libuv is very explicit about the two flavours:
///   * POSIX: any file descriptor (pipes, eventfds, sockets, ...) via
///     uv_poll_init().
///   * Windows: sockets only, via uv_poll_init_socket().
/// Use FromFd() on POSIX and FromSocket() on Windows; FromFd() reports
/// UV_ENOSYS there instead of pretending to work.
///
/// A poll handle does not own the descriptor: closing the handle never closes
/// the fd/socket.
class UVPP_API Poll : public Handle {
 public:
  enum Event : unsigned {
    kReadable = UV_READABLE,
    kWritable = UV_WRITABLE,
    kDisconnect = UV_DISCONNECT,
    kPriority = UV_PRIORITIZED,
  };

  /// status < 0 signals an error, events is a bitmask of Event.
  using Callback = std::function<void(int status, unsigned events)>;

  /// POSIX file descriptor; UV_ENOSYS on Windows.
  static std::shared_ptr<Poll> FromFd(Loop* loop, int fd, int* error = nullptr);
  /// Socket (SOCKET on Windows). Works on every platform.
  static std::shared_ptr<Poll> FromSocket(Loop* loop, uv_os_sock_t socket, int* error = nullptr);

  /// Starts watching |events|. Re-calling replaces the mask.
  int Start(unsigned events, Callback callback);
  void Stop();
  /// Changes the event mask; requires Start() to have been called before.
  int SetEvents(unsigned events);

 private:
  Poll(Loop* loop, intptr_t fd, bool is_socket, int* error) noexcept;

  intptr_t fd_;
  bool is_socket_;

  static void OnPoll(uv_poll_t* handle, int status, int events);
};

}  // namespace uvpp

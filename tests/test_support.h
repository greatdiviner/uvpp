// SPDX-License-Identifier: MIT

#pragma once

#include <chrono>
#include <functional>

#include <uv.h>

namespace uvpp_test {

/// Polls |predicate| until it returns true or |timeout| elapsed.
bool WaitFor(const std::function<bool()>& predicate,
             std::chrono::milliseconds timeout = std::chrono::seconds(5));

/// A connected TCP socket pair on loopback, used to exercise Poll.
///
/// libuv can only poll sockets on Windows, so the tests stick to sockets
/// everywhere instead of pipe fds.
class SocketPair {
 public:
  SocketPair();
  ~SocketPair();

  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;

  bool valid() const;
  /// The end that the loop watches (non-blocking).
  uv_os_sock_t read_end() const { return read_end_; }
  /// The end the test writes to (blocking).
  uv_os_sock_t write_end() const { return write_end_; }

  bool WriteOneByte();

 private:
  void Close();

  uv_os_sock_t read_end_ = static_cast<uv_os_sock_t>(-1);
  uv_os_sock_t write_end_ = static_cast<uv_os_sock_t>(-1);
};

}  // namespace uvpp_test

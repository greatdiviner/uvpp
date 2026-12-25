// SPDX-License-Identifier: MIT

#include "test_support.h"

#include <cstring>
#include <thread>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
#endif

namespace uvpp_test {
namespace {

#if defined(_WIN32)
void EnsureWinsock() {
  static const bool initialized = []() {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  (void)initialized;
}
#else
void EnsureWinsock() {}
#endif

void CloseSocket(SocketHandle socket) {
#if defined(_WIN32)
  closesocket(socket);
#else
  ::close(socket);
#endif
}

bool SetNonBlocking(SocketHandle socket) {
#if defined(_WIN32)
  u_long mode = 1;
  return ioctlsocket(socket, FIONBIO, &mode) == 0;
#else
  const int flags = fcntl(socket, F_GETFL, 0);
  return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

}  // namespace

bool WaitFor(const std::function<bool()>& predicate, std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return predicate();
}

SocketPair::SocketPair() {
  EnsureWinsock();

  SocketHandle listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == kInvalidSocket) {
    return;
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(0);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      ::listen(listener, 1) != 0) {
    CloseSocket(listener);
    return;
  }

  sockaddr_in bound{};
  socklen_t bound_length = sizeof(bound);
  if (::getsockname(listener, reinterpret_cast<sockaddr*>(&bound), &bound_length) != 0) {
    CloseSocket(listener);
    return;
  }

  SocketHandle writer = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (writer == kInvalidSocket) {
    CloseSocket(listener);
    return;
  }
  if (::connect(writer, reinterpret_cast<sockaddr*>(&bound), sizeof(bound)) != 0) {
    CloseSocket(writer);
    CloseSocket(listener);
    return;
  }

  SocketHandle reader = ::accept(listener, nullptr, nullptr);
  CloseSocket(listener);
  if (reader == kInvalidSocket) {
    CloseSocket(writer);
    return;
  }

  if (!SetNonBlocking(reader)) {
    CloseSocket(reader);
    CloseSocket(writer);
    return;
  }

  read_end_ = static_cast<uv_os_sock_t>(reader);
  write_end_ = static_cast<uv_os_sock_t>(writer);
}

SocketPair::~SocketPair() { Close(); }

void SocketPair::Close() {
  if (read_end_ != static_cast<uv_os_sock_t>(kInvalidSocket)) {
    CloseSocket(static_cast<SocketHandle>(read_end_));
    read_end_ = static_cast<uv_os_sock_t>(kInvalidSocket);
  }
  if (write_end_ != static_cast<uv_os_sock_t>(kInvalidSocket)) {
    CloseSocket(static_cast<SocketHandle>(write_end_));
    write_end_ = static_cast<uv_os_sock_t>(kInvalidSocket);
  }
}

bool SocketPair::valid() const {
  return read_end_ != static_cast<uv_os_sock_t>(kInvalidSocket) &&
         write_end_ != static_cast<uv_os_sock_t>(kInvalidSocket);
}

bool SocketPair::WriteOneByte() {
  if (!valid()) {
    return false;
  }
  const char byte = 'x';
  return ::send(static_cast<SocketHandle>(write_end_), &byte, 1, 0) == 1;
}

}  // namespace uvpp_test

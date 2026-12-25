// Socket readiness with uv_poll.
//
// Connects to a TCP endpoint (default: example.com:80), writes a minimal HTTP
// request once the socket becomes writable, prints the response as it arrives
// and stops the loop when the peer closes.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

/// Everything the poll callback needs, kept alive by a shared_ptr.
struct Session {
  uvpp::Loop* loop = nullptr;
  uv_os_sock_t socket = static_cast<uv_os_sock_t>(-1);
  bool request_sent = false;
  std::shared_ptr<uvpp::Poll> poll;

  void OnEvents(int status, unsigned events) {
    if (status < 0) {
      std::fprintf(stderr, "poll error: %s\n", uvpp::StrError(status).c_str());
      Finish();
      return;
    }

    if (!request_sent && (events & uvpp::Poll::kWritable) != 0) {
      request_sent = true;
      const std::string request =
          "GET / HTTP/1.0\r\nHost: example.com\r\nConnection: close\r\n\r\n";
      ::send(socket, request.data(), static_cast<int>(request.size()), 0);
    }

    if ((events & uvpp::Poll::kReadable) != 0) {
      char buffer[4096];
      const int received = ::recv(socket, buffer, static_cast<int>(sizeof(buffer)), 0);
      if (received <= 0) {
        Finish();
        return;
      }
      std::fwrite(buffer, 1, static_cast<std::size_t>(received), stdout);
    }
  }

  void Finish() {
    if (poll) {
      poll->Stop();
    }
    loop->Stop();
  }
};

}  // namespace

int main(int argc, char** argv) {
  const char* host = argc > 1 ? argv[1] : "example.com";
  const char* port = argc > 2 ? argv[2] : "80";

#if defined(_WIN32)
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    std::fprintf(stderr, "WSAStartup failed\n");
    return 1;
  }
#endif

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  addrinfo* resolved = nullptr;
  if (::getaddrinfo(host, port, &hints, &resolved) != 0 || resolved == nullptr) {
    std::fprintf(stderr, "cannot resolve %s:%s\n", host, port);
    return 1;
  }

  uv_os_sock_t socket = ::socket(resolved->ai_family, resolved->ai_socktype, resolved->ai_protocol);
  if (::connect(socket, resolved->ai_addr, static_cast<int>(resolved->ai_addrlen)) != 0) {
    std::fprintf(stderr, "connect to %s:%s failed\n", host, port);
    ::freeaddrinfo(resolved);
    return 1;
  }
  ::freeaddrinfo(resolved);

  uvpp::LoopThread loop_thread("uvpp.example.poll");
  loop_thread.Start();

  auto session = std::make_shared<Session>();
  session->loop = loop_thread.loop();
  session->socket = socket;

  const bool started = loop_thread.RunInLoopSync([&]() {
    session->poll = uvpp::Poll::FromSocket(loop_thread.loop(), socket);
    session->poll->Start(uvpp::Poll::kReadable | uvpp::Poll::kWritable,
                         [session](int status, unsigned events) {
                           session->OnEvents(status, events);
                         });
  });
  if (!started) {
    std::fprintf(stderr, "failed to start polling\n");
    return 1;
  }

  loop_thread.Stop();
  loop_thread.Join();

#if defined(_WIN32)
  ::closesocket(socket);
  WSACleanup();
#else
  ::close(socket);
#endif
  return 0;
}

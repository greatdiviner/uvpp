// The echo example again, but written as sequential coroutine code: connect,
// write, read - in order, with UVPP_DEFER for cleanup and no nested callbacks.
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Loop;
using uvpp::Task;
using uvpp::Tcp;

/// Server side: echo until the peer closes. The connection is kept alive by the
/// |connection| parameter of the coroutine frame, and closed by the defer.
Task<void> Session(Loop* loop, std::shared_ptr<Tcp> connection) {
  UVPP_DEFER(connection->Close());
  for (;;) {
    uvpp::ReadResult result = co_await uvpp::ReadFrom(connection.get());
    if (result.status != 0) {
      co_return;  // UV_EOF (peer closed) or a real error
    }
    const int rc = co_await uvpp::WriteTo(connection.get(), result.data);
    if (rc != 0) {
      co_return;
    }
  }
}

/// Client side: connect, send three lines, read what comes back.
Task<void> Client(Loop* loop, uvpp::Endpoint server) {
  int error = 0;
  auto socket = Tcp::Create(loop, &error);
  if (!socket) {
    std::fprintf(stderr, "client create failed: %s\n", uvpp::StrError(error).c_str());
    loop->Stop();
    co_return;
  }
  UVPP_DEFER(socket->Close());

  int rc = co_await uvpp::ConnectTo(socket.get(), server);
  if (rc != 0) {
    std::fprintf(stderr, "connect failed: %s\n", uvpp::StrError(rc).c_str());
    loop->Stop();
    co_return;
  }

  const std::string_view lines[] = {"hello from a coroutine\n", "second line\n", "third line\n"};
  for (std::string_view line : lines) {
    rc = co_await uvpp::WriteTo(socket.get(), line);
    if (rc != 0) {
      std::fprintf(stderr, "write failed: %s\n", uvpp::StrError(rc).c_str());
      break;
    }
    uvpp::ReadResult echo = co_await uvpp::ReadFrom(socket.get());
    if (echo.status != 0) {
      break;
    }
    std::printf("echo: %.*s", static_cast<int>(echo.data.size()), echo.data.data());
  }

  // Give the server a moment to react, then leave the loop.
  co_await uvpp::Sleep(loop, 50ms);
  loop->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "could not create the event loop\n");
    return 1;
  }

  int error = 0;
  auto server = Tcp::Create(loop.get(), &error);
  if (!server) {
    std::fprintf(stderr, "server create failed: %s\n", uvpp::StrError(error).c_str());
    return 1;
  }

  int rc = server->Bind(uvpp::Endpoint::LoopbackIpv4(0));
  if (rc != 0) {
    std::fprintf(stderr, "bind failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }
  const uvpp::Endpoint bound = server->Local();

  Loop* raw_loop = loop.get();
  rc = server->Listen(64, [raw_loop](int status, std::shared_ptr<Tcp> connection) {
    if (status != 0 || !connection) {
      return;
    }
    UVPP_GO(raw_loop, Session(raw_loop, connection));
  });
  if (rc != 0) {
    std::fprintf(stderr, "listen failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }

  std::printf("serving on %s\n", bound.ToString().c_str());
  UVPP_GO(raw_loop, Client(raw_loop, bound));

  loop->Run();

  server->Close();
  return 0;
}

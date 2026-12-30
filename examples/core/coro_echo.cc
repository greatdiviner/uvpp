// The echo server again, but written the way the coroutine layer wants it:
// sequential code, results as values, an accept loop instead of a callback, a
// defer for cleanup, and cancellation instead of flags.
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Accept;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;
using uvpp::Tcp;

/// Server side: echo until the peer closes. The connection stays alive because
/// the frame owns the shared_ptr, and the defer closes it on every exit path.
Task<Result<void>> Session(std::shared_ptr<Tcp> connection) {
  UVPP_DEFER(connection->Close());
  for (;;) {
    auto chunk = co_await uvpp::ReadFrom(connection.get());
    if (!chunk) {
      co_return Result<void>{};  // UV_EOF: the peer is gone
    }
    UVPP_TRY_VOID(co_await uvpp::WriteTo(connection.get(), *chunk));
  }
}

/// The accept loop: one coroutine, no callback nesting, no manual state machine.
Task<void> Serve(std::shared_ptr<Tcp> server) {
  for (;;) {
    auto accepted = co_await Accept(server.get());
    if (!accepted) {
      std::printf("accept loop finished: %s\n", uvpp::StrError(accepted.error()).c_str());
      co_return;
    }
    UVPP_GO(Loop::Current(), Session(std::move(*accepted)));
  }
}

/// Client side: connect, send three lines, read the echo of each one.
Task<Result<void>> Client(Endpoint server, Loop* loop) {
  int error = 0;
  auto socket = Tcp::Create(loop, &error);
  if (!socket) {
    co_return uvpp::Error(error != 0 ? error : UV_EINVAL);
  }
  UVPP_DEFER(socket->Close());

  UVPP_TRY_VOID(co_await uvpp::ConnectTo(socket.get(), server));

  const std::string_view lines[] = {"hello from a coroutine\n", "second line\n", "third line\n"};
  for (std::string_view line : lines) {
    UVPP_TRY_VOID(co_await uvpp::WriteTo(socket.get(), line));

    auto echo = co_await uvpp::ReadFrom(socket.get());
    if (!echo) {
      co_return uvpp::Error(echo.error());
    }
    std::printf("echo: %.*s", static_cast<int>(echo->size()), echo->data());
  }
  co_return Result<void>{};
}

/// The client plus the shutdown: one coroutine, top to bottom.
Task<void> Run(Loop* loop, Endpoint bound) {
  auto result = co_await Client(bound, loop);
  if (!result) {
    std::fprintf(stderr, "client failed: %s\n", uvpp::StrError(result.error()).c_str());
  }
  co_await uvpp::SleepFor(20ms);  // let the last session finish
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

  int rc = server->Bind(Endpoint::LoopbackIpv4(0));
  if (rc != 0) {
    std::fprintf(stderr, "bind failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }
  const Endpoint bound = server->Local();

  // Queue mode: Listen() without a callback, Accept() hands out the connections.
  rc = server->Listen(64);
  if (rc != 0) {
    std::fprintf(stderr, "listen failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }

  std::printf("serving on %s\n", bound.ToString().c_str());
  UVPP_GO(loop.get(), Serve(server));
  UVPP_GO(loop.get(), Run(loop.get(), bound));

  loop->Run();

  server->Close();
  return 0;
}

// Graceful shutdown: a connection-tracking service shell.
//
// Serve() turns a listener into a service: every accepted connection is tracked in
// a SessionSet and dispatched to a handler. GracefulStop() then stops accepting,
// half-closes every live connection (so each peer sees EOF), gives the handlers a
// grace period to finish, and reports how many had to be forced.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::SessionSet;
using uvpp::StopReport;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;

constexpr int kClients = 3;

/// Echoes lines until the peer goes away. The EOF is what a graceful stop sends,
/// so this handler is the "well behaved" case: it finishes on its own.
Task<void> EchoHandler(std::shared_ptr<Stream> stream, std::atomic<int>* eofs) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (!line) {
      eofs->fetch_add(1);
      co_return;
    }
    auto written = co_await stream->Write(*line);
    if (!written) {
      co_return;
    }
  }
}

struct ClientState {
  std::atomic<int> ready{0};
  std::atomic<int> eof{-2};
};

/// A client that stays connected on purpose: it only leaves when the server ends
/// the session, which is exactly what the graceful stop is supposed to trigger.
Task<void> StubbornClient(Endpoint target, ClientState* state) {
  int create_error = 0;
  auto socket = Tcp::Create(Loop::Current(), &create_error);
  if (!socket) {
    state->eof.store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) {
    state->eof.store(connected.error());
    co_return;
  }
  auto written = co_await stream->Write("ping\n");
  if (!written) {
    state->eof.store(written.error());
    co_return;
  }
  auto echo = co_await stream->ReadUntil("\n");
  if (!echo) {
    state->eof.store(echo.error());
    co_return;
  }
  state->ready.store(1);
  auto tail = co_await stream->Read();
  state->eof.store(tail ? 0 : tail.error());
}

/// Proves the listener really stopped: the port is closed, so connecting fails.
Task<void> ExpectRefusal(Endpoint target, std::atomic<int>* code) {
  int create_error = 0;
  auto socket = Tcp::Create(Loop::Current(), &create_error);
  if (!socket) {
    code->store(create_error != 0 ? create_error : UV_EINVAL);
    co_return;
  }
  auto stream = TcpStream::Create(socket);
  UVPP_DEFER(stream->Close());
  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  code->store(connected ? 0 : connected.error());
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }

  SessionSet sessions;
  std::atomic<int> handler_eofs{0};
  std::atomic<int> ok{0};

  auto main_task = [&]() -> Task<void> {
    auto listening = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!listening) {
      std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listening.error()).c_str());
      co_return;
    }
    std::shared_ptr<TcpListener> server = *listening;
    const Endpoint bound = server->handle()->Local();

    // The whole server: accept, track, dispatch. No accept loop to write, no
    // bookkeeping to remember in the handler.
    //
    // A Task is lazy: Serve only starts when it is spawned (or awaited).
    uvpp::JoinHandle serving =
        uvpp::Spawn(Loop::Current(), uvpp::Serve(server, sessions,
                                                [&handler_eofs](std::shared_ptr<Stream> stream) {
                                                  return EchoHandler(std::move(stream), &handler_eofs);
                                                }));

    ClientState clients[kClients];
    for (int i = 0; i < kClients; ++i) {
      UVPP_GO(Loop::Current(), StubbornClient(bound, &clients[i]));
    }
    int echoed = 0;
    for (int i = 0; i < kClients; ++i) {
      for (int spin = 0; spin < 2000 && clients[i].ready.load() == 0; ++spin) {
        co_await uvpp::SleepFor(1ms);
      }
      if (clients[i].ready.load() == 1) {
        ++echoed;
      }
    }
    std::printf("service demo: %d/%d clients echoed, tracked sessions: %zu\n", echoed, kClients,
                sessions.size());

    // Graceful: stop accepting, half-close the peers, wait for the handlers.
    auto stopped = co_await uvpp::GracefulStop(server, sessions, 2s, CancelToken{});
    if (!stopped) {
      std::fprintf(stderr, "graceful stop: %s\n", uvpp::StrError(stopped.error()).c_str());
      Loop::Current()->Stop();
      co_return;
    }
    const StopReport report = *stopped;
    std::printf("  stop report: sessions=%zu forced=%zu graceful=%s\n", report.sessions,
                report.forced, report.graceful() ? "yes" : "no");

    // The accept loop is over as well: waiting for the handle proves that the
    // listener close reached the parked Accept instead of leaking the coroutine.
    co_await serving;

    std::atomic<int> refusal{-1};
    UVPP_GO(Loop::Current(), ExpectRefusal(bound, &refusal));
    for (int spin = 0; spin < 2000 && refusal.load() == -1; ++spin) {
      co_await uvpp::SleepFor(1ms);
    }
    std::printf("  new connection after stop: %s\n",
                refusal.load() == 0 ? "accepted (unexpected)" : "refused (as expected)");

    int eof_seen = 0;
    for (int i = 0; i < kClients; ++i) {
      for (int spin = 0; spin < 2000 && clients[i].eof.load() == -2; ++spin) {
        co_await uvpp::SleepFor(1ms);
      }
      if (clients[i].eof.load() == UV_EOF) {
        ++eof_seen;
      }
    }
    std::printf("  clients saw EOF: %d/%d, handlers saw EOF: %d/%d, sessions left: %zu\n",
                eof_seen, kClients, handler_eofs.load(), kClients, sessions.size());

    ok.store(report.sessions == static_cast<std::size_t>(kClients) && report.forced == 0 &&
                     report.graceful() && refusal.load() != 0 && eof_seen == kClients &&
                     handler_eofs.load() == kClients && sessions.empty()
                 ? 1
                 : 0);
    Loop::Current()->Stop();
  };
  UVPP_GO(loop.get(), main_task());
  loop->Run();
  std::printf("%s\n", ok.load() == 1 ? "done" : "failed");
  return ok.load() == 1 ? 0 : 1;
}

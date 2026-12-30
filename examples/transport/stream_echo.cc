// The transport layer: one echo server, written against Stream& - no idea whether
// the bytes travel over TCP or a Unix domain socket, and the same code runs on a
// MemoryStream in a unit test.
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>
#include <uvpp/transport/pipe_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::Listener;
using uvpp::Loop;
using uvpp::PipeListener;
using uvpp::PipeStream;
using uvpp::Pipe;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::Tcp;

/// The whole protocol: line in, line out. It takes |Stream&|, so the transport is
/// somebody else's problem - that is the entire point of the interface.
Task<Result<void>> EchoLines(std::shared_ptr<Stream> stream) {
  UVPP_DEFER(stream->Close());
  const std::string peer = stream->PeerName().empty() ? stream->LocalName() : stream->PeerName();
  std::printf("  serving %s\n", peer.c_str());
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (IsError(line, UV_EOF)) {
      co_return Result<void>{};  // peer finished
    }
    if (!line) {
      co_return uvpp::Error(line.error());
    }
    UVPP_TRY_VOID(co_await stream->Write(*line));
  }
}

/// The accept loop, still transport agnostic.
Task<void> Serve(std::shared_ptr<Listener> listener, std::atomic<int>* stopped) {
  for (;;) {
    auto connection = co_await listener->Accept();
    if (!connection) {
      std::printf("accept loop finished: %s\n", uvpp::StrError(connection.error()).c_str());
      stopped->store(1);
      co_return;
    }
    UVPP_GO(Loop::Current(), EchoLines(*connection));
  }
}

/// Sends two lines through a plain `Stream&` and checks the echo comes back.
Task<Result<void>> Ping(Stream& stream) {
  for (const std::string& line : {std::string("hello over a stream\n"), std::string("second line\n")}) {
    UVPP_TRY_VOID(co_await stream.Write(line));
    auto echo = co_await stream.ReadExactly(line.size());
    if (!echo) {
      co_return uvpp::Error(echo.error());
    }
    std::printf("  echo: %s", echo->c_str());
  }
  co_return Result<void>{};
}

Task<void> Demo(Endpoint tcp_target, std::string pipe_target, std::atomic<int>* finished) {
  // --- TCP through the interface ---------------------------------------------
  {
    int error = 0;
    auto socket = Tcp::Create(Loop::Current(), &error);
    auto stream = TcpStream::Create(socket);
    if (!stream) {
      std::fprintf(stderr, "tcp client: %s\n", uvpp::StrError(error != 0 ? error : UV_EINVAL).c_str());
    } else {
      UVPP_DEFER(stream->Close());
      auto connected = co_await uvpp::ConnectTo(socket.get(), tcp_target);
      if (!connected) {
        std::fprintf(stderr, "connect: %s\n", uvpp::StrError(connected.error()).c_str());
      } else {
        auto pinged = co_await Ping(*stream);
        if (!pinged) {
          std::fprintf(stderr, "tcp ping: %s\n", uvpp::StrError(pinged.error()).c_str());
        }
        // Half close: the peer sees EOF, we can still read what it sends.
        auto shut = co_await stream->Shutdown();
        if (!shut) {
          std::fprintf(stderr, "shutdown: %s\n", uvpp::StrError(shut.error()).c_str());
        }
      }
    }
  }

  // --- the same demo over a pipe ---------------------------------------------
#if !defined(_WIN32)
  {
    int error = 0;
    auto client = Pipe::Create(Loop::Current(), &error);
    auto stream = PipeStream::Create(client);
    if (!stream) {
      std::fprintf(stderr, "pipe client: %s\n", uvpp::StrError(error != 0 ? error : UV_EINVAL).c_str());
    } else {
      UVPP_DEFER(stream->Close());
      auto connected = co_await uvpp::ConnectPipe(client.get(), pipe_target);
      if (!connected) {
        std::fprintf(stderr, "pipe connect: %s\n", uvpp::StrError(connected.error()).c_str());
      } else {
        std::printf("pipe (unix socket) exchange:\n");
        auto pinged = co_await Ping(*stream);
        if (!pinged) {
          std::fprintf(stderr, "pipe ping: %s\n", uvpp::StrError(pinged.error()).c_str());
        }
      }
    }
  }
#else
  std::printf("pipe demo skipped on Windows (named pipe with the same code path "
              "is covered by the test suite)\n");
#endif

  finished->store(1);
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }

  const std::string pipe_name =
#if defined(_WIN32)
      "uvpp-stream-example";
#else
      "/tmp/uvpp-stream-example.sock";
#endif

  std::shared_ptr<TcpListener> tcp_listener;
  std::shared_ptr<PipeListener> pipe_listener;
  std::atomic<int> accept_stopped{0};
  std::atomic<int> finished{0};
  Endpoint bound;

  // Listeners are created on the loop thread, so do it inside the first task.
  auto setup = [&]() -> Task<void> {
    auto tcp = TcpListener::Listen(Endpoint::AnyIpv4(0));
    if (!tcp) {
      std::fprintf(stderr, "tcp listen: %s\n", uvpp::StrError(tcp.error()).c_str());
      co_return;
    }
    tcp_listener = *tcp;
    bound = tcp_listener->handle()->Local();
    UVPP_GO(Loop::Current(), Serve(tcp_listener, &accept_stopped));

#if !defined(_WIN32)
    std::remove(pipe_name.c_str());
    auto pipe = PipeListener::Listen(pipe_name, 8);
    if (!pipe) {
      std::fprintf(stderr, "pipe listen: %s\n", uvpp::StrError(pipe.error()).c_str());
    } else {
      pipe_listener = *pipe;
      UVPP_GO(Loop::Current(), Serve(pipe_listener, &accept_stopped));
    }
#endif

    co_await Demo(bound, pipe_name, &finished);
    // Same protocol code, both transports done: stop the accept loops.
    tcp_listener->Close();
    if (pipe_listener) {
      pipe_listener->Close();
    }
    co_await uvpp::SleepFor(50ms);  // let the sessions observe the close
    tcp_listener.reset();
    pipe_listener.reset();
#if !defined(_WIN32)
    std::remove(pipe_name.c_str());
#endif
    if (Loop* current = Loop::Current()) {
      current->Stop();
    }
  };
  UVPP_GO(loop.get(), setup());

  loop->Run();
  std::printf("done\n");
  return finished.load() == 1 ? 0 : 1;
}

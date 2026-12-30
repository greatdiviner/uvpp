// The message layer: a length-prefixed (varint) protocol, written once and run on
// two transports - a real TCP socket and an in-memory `MockStream` pair.
//
// The second part is the point: the same handler and the same codec, with no
// kernel, no ports, no timing. That is what makes a protocol testable.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Codec;
using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::LengthPrefixedCodec;
using uvpp::LengthPrefixedOptions;
using uvpp::Loop;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;

LengthPrefixedOptions WireOptions() {
  LengthPrefixedOptions options;
  options.prefix = uvpp::FramePrefix::kVarint;  // 2 bytes of framing for a 200 byte frame
  options.max_message = 1 * 1024 * 1024;
  return options;
}

/// Uppercases a frame and sends it back. This is the whole "protocol".
Task<Result<void>> UpperCaseEcho(std::shared_ptr<Codec> codec, const char* tag) {
  for (;;) {
    auto message = co_await codec->ReadMessage();
    if (IsError(message, UV_EOF)) co_return Result<void>{};  // clean close at a boundary
    if (!message) co_return uvpp::Error(message.error());

    std::string upper = *message;
    for (char& c : upper) {
      if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    std::printf("  [%s] %zu bytes in -> %zu bytes out\n", tag, message->size(), upper.size());
    UVPP_TRY_VOID(co_await codec->WriteMessage(upper));
  }
}

/// Runs the protocol over an in-memory wire and checks the answer.
Task<Result<void>> MemoryRun() {
  auto wire = MockStream::CreatePair(Loop::Current());
  auto server = LengthPrefixedCodec::Create(wire.server, WireOptions());
  auto client = LengthPrefixedCodec::Create(wire.client, WireOptions());
  if (server == nullptr || client == nullptr) co_return uvpp::Error(UV_EINVAL);

  // Server side runs as its own coroutine, exactly like it would on a socket.
  UVPP_GO(Loop::Current(), UpperCaseEcho(server, "memory"));

  UVPP_TRY_VOID(co_await client->WriteMessage("hello over a mock"));
  auto first = co_await client->ReadMessage();
  if (!first) co_return uvpp::Error(first.error());
  std::printf("  [client] got: %s\n", first->c_str());

  UVPP_TRY_VOID(co_await client->WriteMessage(std::string(300, 'q')));
  auto second = co_await client->ReadMessage();
  if (!second) co_return uvpp::Error(second.error());
  std::printf("  [client] got %zu bytes\n", second->size());

  (void)co_await wire.client->Shutdown();
  co_return Result<void>{};
}

Task<void> Demo(std::atomic<int>* finished) {
  // --- 1. the protocol on a memory wire --------------------------------------
  std::printf("in-memory wire:\n");
  if (auto ran = co_await MemoryRun(); !ran) {
    std::fprintf(stderr, "memory run: %s\n", uvpp::StrError(ran.error()).c_str());
  }

  // --- 2. the same protocol on TCP ------------------------------------------
  auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
  if (!created) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(created.error()).c_str());
    finished->store(1);
    co_return;
  }
  std::shared_ptr<TcpListener> listener = *created;
  const Endpoint bound = listener->handle()->Local();
  std::printf("length-prefixed echo on %s (varint framing)\n", bound.ToString().c_str());

  uvpp::SessionSet sessions;
  UVPP_GO(Loop::Current(), uvpp::Serve(listener, sessions,
                                      [](std::shared_ptr<Stream> stream) -> Task<void> {
                                        auto codec = LengthPrefixedCodec::Create(stream, WireOptions());
                                        if (codec == nullptr) co_return;
                                        (void)co_await UpperCaseEcho(codec, "tcp");
                                      }));

  {
    int error = 0;
    auto socket = Tcp::Create(Loop::Current(), &error);
    auto raw = socket ? TcpStream::Create(socket) : nullptr;
    if (raw == nullptr) {
      std::fprintf(stderr, "tcp client: %s\n", uvpp::StrError(error).c_str());
    } else {
      UVPP_DEFER(raw->Close());
      auto connected = co_await uvpp::ConnectTo(socket.get(), bound);
      if (!connected) {
        std::fprintf(stderr, "connect: %s\n", uvpp::StrError(connected.error()).c_str());
      } else {
        auto codec = LengthPrefixedCodec::Create(raw, WireOptions());
        if (codec != nullptr) {
          const std::string messages[] = {"first frame", "second frame, a bit longer"};
          for (const std::string& message : messages) {
            auto written = co_await codec->WriteMessage(message);
            if (!written) {
              std::fprintf(stderr, "write: %s\n", uvpp::StrError(written.error()).c_str());
              break;
            }
            auto echoed = co_await codec->ReadMessage();
            if (!echoed) {
              std::fprintf(stderr, "read: %s\n", uvpp::StrError(echoed.error()).c_str());
              break;
            }
            std::printf("  [client] got: %s\n", echoed->c_str());
          }
          (void)co_await raw->Shutdown();
        }
      }
    }
  }

  listener->Close();
  co_await uvpp::SleepFor(50ms);
  listener.reset();
  finished->store(1);
  if (Loop* current = Loop::Current()) current->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }
  std::atomic<int> finished{0};
  UVPP_GO(loop.get(), Demo(&finished));
  loop->Run();
  std::printf("done\n");
  return finished.load() == 1 ? 0 : 1;
}

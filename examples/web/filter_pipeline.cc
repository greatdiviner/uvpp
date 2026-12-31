// The filter chain: one protocol, three transports, and a stack you can configure.
//
// The interesting property is that nothing below changes when you turn compression
// or encryption on: the handler still sees `ReadMessage()` / `WriteMessage()`.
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

namespace filter = uvpp::filter;

LengthPrefixedOptions Frames() {
  LengthPrefixedOptions options;
  options.prefix = uvpp::FramePrefix::kVarint;
  options.max_message = 1024 * 1024;
  return options;
}

/// The "configuration" of a deployment: which implementations, in which order.
///
/// The modules are optional build features, so the config is written against what
/// this build actually has. With both off the stack is empty and `Build` hands the
/// codec back untouched - the same demo then runs over plain frames, which is the
/// point of putting the knob in one struct.
filter::Stack Pipeline() {
  filter::Stack stack;
#ifdef UVPP_HAS_FILTER_ZLIB
  stack.compressor = filter::Compressor::kDeflate;  // raw DEFLATE, level 6
  stack.max_expansion = 1024 * 1024;                // refuse a message that inflates past this
#endif
#ifdef UVPP_HAS_FILTER_CRYPTO
  stack.cipher = filter::Cipher::kChaCha20Poly1305;
  for (std::size_t i = 0; i < stack.aead.key.size(); ++i) {
    stack.aead.key[i] = static_cast<std::uint8_t>(i * 7 + 1);  // a real app loads this from a KMS
  }
  stack.aead.nonce_prefix = {0x01, 0x02, 0x03, 0x04};  // per connection, never per message
  stack.aead.aad = "filter-pipeline-example";
#endif
  return stack;
}

std::string ChainName() {
  std::string chain;
#ifdef UVPP_HAS_FILTER_ZLIB
  chain += "deflate -> ";
#endif
#ifdef UVPP_HAS_FILTER_CRYPTO
  chain += "chacha20-poly1305 -> ";
#endif
  if (chain.empty()) chain = "no filters -> ";
  return chain + "varint frames";
}

Task<Result<void>> Echo(std::shared_ptr<Codec> codec) {
  for (;;) {
    auto message = co_await codec->ReadMessage();
    if (IsError(message, UV_EOF)) co_return Result<void>{};
    if (!message) co_return uvpp::Error(message.error());
    UVPP_TRY_VOID(co_await codec->WriteMessage(*message));
  }
}

/// Runs the chain over an in-memory wire: no kernel, no ports, no timing.
Task<Result<void>> MemoryRun() {
  auto wire = MockStream::CreatePair(Loop::Current());
  int error = 0;
  auto server = filter::Build(LengthPrefixedCodec::Create(wire.server, Frames()), Pipeline(), &error);
  auto client = filter::Build(LengthPrefixedCodec::Create(wire.client, Frames()), Pipeline(), &error);
  if (server == nullptr || client == nullptr) co_return uvpp::Error(error != 0 ? error : UV_EINVAL);

  UVPP_GO(Loop::Current(), Echo(server));

  std::string plain_total;
  const std::string messages[] = {"hello filter chain", std::string(2000, 'a'), ""};
  for (const std::string& message : messages) {
    UVPP_TRY_VOID(co_await client->WriteMessage(message));
    plain_total += message;
    auto echoed = co_await client->ReadMessage();
    if (!echoed) co_return uvpp::Error(echoed.error());
    if (*echoed != message) co_return uvpp::Error(UV_EIO);
  }

  std::printf("in-memory wire: %zu plaintext bytes -> %zu wire bytes, %zu messages echoed\n",
              plain_total.size(), wire.client->written().size(), std::size(messages));
  (void)co_await wire.client->Shutdown();
  co_return Result<void>{};
}

Task<void> Demo(std::atomic<int>* finished) {
  std::printf("filter chain: %s\n", ChainName().c_str());
  if (auto ran = co_await MemoryRun(); !ran) {
    std::fprintf(stderr, "memory run: %s\n", uvpp::StrError(ran.error()).c_str());
  }

  auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
  if (!created) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(created.error()).c_str());
    finished->store(1);
    if (Loop* current = Loop::Current()) current->Stop();
    co_return;
  }
  std::shared_ptr<TcpListener> listener = *created;
  const Endpoint bound = listener->handle()->Local();
  std::printf("same chain over TCP on %s\n", bound.ToString().c_str());

  uvpp::SessionSet sessions;
  UVPP_GO(Loop::Current(), uvpp::Serve(listener, sessions,
                                      [](std::shared_ptr<Stream> stream) -> Task<void> {
                                        int error = 0;
                                        auto codec = filter::Build(
                                            LengthPrefixedCodec::Create(stream, Frames()),
                                            Pipeline(), &error);
                                        if (codec == nullptr) co_return;
                                        (void)co_await Echo(codec);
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
        auto codec = filter::Build(LengthPrefixedCodec::Create(raw, Frames()), Pipeline(), &error);
        if (codec != nullptr) {
          const std::string tcp_messages[] = {"over tcp", std::string(1000, 'z')};
          for (const std::string& message : tcp_messages) {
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
            std::printf("  echoed %zu bytes\n", echoed->size());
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

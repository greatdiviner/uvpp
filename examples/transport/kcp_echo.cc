// KCP echo: the same echo server as the TCP example, running over plain UDP with
// its own ARQ, and reporting what that ARQ had to do.
//
// Two things make this different from `tcp_echo.cc`, and both are the point of
// `kcp_stream.h`:
//
//   * The transport is socket-free. `KcpListener` owns one `Udp` and demultiplexes
//     sessions by conv; a `KcpStream` hands its bytes to `ikcp`, which decides
//     what goes on the wire and when. There is no kernel connection state, no
//     TIME_WAIT, and a session survives a NAT rebinding.
//   * The application still sees a `Stream`: `ReadFrom`/`WriteTo` work unchanged,
//     because the ARQ lives below the stream, not beside it.
//
// The client uses the kcptun "fast2" preset (`nodelay=1`, `interval=10ms`,
// `resend=2`, congestion control off) - the setting kcptun recommends for
// latency-sensitive signalling. `Stats()` then prints the retransmit count and
// the smoothed RTT, which is what you would feed into a link-quality observer.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::KcpOptions;
using uvpp::KcpListener;
using uvpp::KcpMode;
using uvpp::KcpStream;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;

/// Echo one session until the peer half-closes, then close it.
///
/// `ReadFrom` sees `UV_EOF` when the peer's FIN arrives (the shim turns the
/// 8 byte FIN datagram into an EOF), so the loop needs no timeout of its own.
Task<void> Echo(std::shared_ptr<Stream> session) {
  UVPP_DEFER(session->Close());
  for (;;) {
    auto chunk = co_await uvpp::ReadFrom(session.get());
    if (!chunk) {
      co_return;  // EOF or a dead link - either way this session is over
    }
    auto written = co_await uvpp::WriteTo(session.get(), *chunk);
    if (!written) {
      co_return;
    }
  }
}

/// Accept forever; one coroutine per session, exactly like the TCP example.
Task<void> Serve(std::shared_ptr<KcpListener> listener) {
  for (;;) {
    auto session = co_await listener->Accept();
    if (!session) {
      co_return;  // the listener was closed
    }
    UVPP_GO(listener->loop(), Echo(std::move(*session)));
  }
}

/// Write |payload| and read exactly that many bytes back.
Task<Result<void>> EchoOnce(std::shared_ptr<KcpStream> stream, std::string_view payload) {
  UVPP_TRY_VOID(co_await uvpp::WriteTo(stream.get(), payload));

  std::string echo;
  echo.reserve(payload.size());
  while (echo.size() < payload.size()) {
    auto chunk = co_await uvpp::ReadFrom(stream.get());
    if (!chunk) {
      co_return uvpp::Error(chunk.error());
    }
    echo.append(*chunk);
  }
  if (echo != payload) {
    std::fprintf(stderr, "echo mismatch: %zu bytes back, expected %zu\n", echo.size(),
                 payload.size());
    co_return uvpp::Error(UV_EIO);
  }
  co_return Result<void>{};
}

/// The client: three payloads, one of them big enough to need segmentation and
/// therefore to exercise the ARQ window.
Task<Result<void>> Client(Endpoint server, Loop* loop, bool* ok) {
  auto dialed = KcpStream::Dial(loop, server, KcpOptions::Preset(KcpMode::kFast2));
  if (!dialed) {
    co_return uvpp::Error(dialed.error());
  }
  std::shared_ptr<KcpStream> stream = std::move(*dialed);
  UVPP_DEFER(stream->Close());
  std::printf("kcp client on %s conv=%llu\n", stream->LocalName().c_str(),
              static_cast<unsigned long long>(stream->conv()));

  const std::string small = "hello over kcp\n";
  const std::string medium(4096, 'm');
  std::string large(96 * 1024, 'L');  // many MSS worth, so the window is in play

  const std::string* const payloads[] = {&small, &medium, &large};
  for (const std::string* payload : payloads) {
    UVPP_TRY_VOID(co_await EchoOnce(stream, *payload));
    std::printf("echoed %zu bytes\n", payload->size());
  }

  const uvpp::KcpStats stats = stream->Stats();
  std::printf("kcp stats: rtt=%ums retransmits=%u waitsnd=%u\n",
              static_cast<unsigned>(stats.rtt_ms), static_cast<unsigned>(stats.retransmits),
              static_cast<unsigned>(stats.waitsnd));

  // Half-close, then wait for the peer's FIN to come back as EOF: the orderly
  // shutdown path, the same one a TCP stream gives you.
  UVPP_TRY_VOID(co_await stream->Shutdown());
  for (;;) {
    auto chunk = co_await uvpp::ReadFrom(stream.get());
    if (!chunk) {
      if (chunk.error() == UV_EOF) {
        std::printf("peer finished, kcp session closed cleanly\n");
        *ok = true;
        co_return Result<void>{};
      }
      co_return uvpp::Error(chunk.error());
    }
  }
}

/// Nothing here should take ten seconds; if it does, say so instead of hanging.
Task<void> Watchdog(Loop* loop) {
  co_await uvpp::SleepFor(10s);
  std::fprintf(stderr, "timed out\n");
  loop->Stop();
}

Task<void> Run(Endpoint server, Loop* loop, bool* ok) {
  auto result = co_await Client(server, loop, ok);
  if (!result) {
    std::fprintf(stderr, "client failed: %s\n", uvpp::StrError(result.error()).c_str());
  }
  loop->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "could not create the event loop\n");
    return 1;
  }

  auto listener = KcpListener::Listen(loop.get(), Endpoint::LoopbackIpv4(0),
                                      KcpOptions::Preset(KcpMode::kFast2));
  if (!listener) {
    std::fprintf(stderr, "kcp listen failed: %s\n", uvpp::StrError(listener.error()).c_str());
    return 1;
  }
  const Endpoint bound = (*listener)->local_endpoint();
  std::printf("kcp listener on %s (fast2: nodelay=1 interval=20ms resend=2 nc=1)\n",
              bound.ToString().c_str());

  bool ok = false;
  UVPP_GO(loop.get(), Serve(std::move(*listener)));
  UVPP_GO(loop.get(), Run(bound, loop.get(), &ok));
  UVPP_GO(loop.get(), Watchdog(loop.get()));

  loop->Run();
  return ok ? 0 : 1;
}

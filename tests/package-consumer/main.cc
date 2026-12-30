// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Smoke test for the installed package: include the umbrella header through
// #include <uvpp/uvpp.h> (public version.h included), run one timer, drive one
// connection through the virtual `Listener` / `Stream` pairs, exit non-zero on
// any failure. It deliberately uses only the parts of the API that no build
// option can switch off. The transport half matters for shared builds: a
// missing `UVPP_API` on those classes only shows up as an unresolved vtable or
// a link error *here*, from a consumer that sees nothing but the installed
// headers.

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace {

int Fail(const char* what, int rc) {
  std::fprintf(stderr, "consumer: %s failed: %s\n", what, uvpp::StrError(rc).c_str());
  return 1;
}

/// One line in, the same line out - the "protocol" of the smoke test, written
/// against `Stream&` so the transport does not matter.
uvpp::Task<uvpp::Result<void>> EchoOneLine(std::shared_ptr<uvpp::Stream> stream) {
  UVPP_DEFER(stream->Close());
  auto line = co_await stream->ReadUntil("\n");
  if (!line) {
    if (uvpp::IsError(line, UV_EOF)) co_return uvpp::Result<void>{};
    co_return uvpp::Error(line.error());
  }
  UVPP_TRY_VOID(co_await stream->Write(*line));
  co_return uvpp::Result<void>{};
}

/// Connect through a `Stream`, accept through a `Listener`, exchange one line.
uvpp::Task<uvpp::Result<void>> StreamRoundTrip(std::shared_ptr<uvpp::Listener> listener,
                                               uvpp::Endpoint target) {
  UVPP_DEFER(listener->Close());

  int error = 0;
  auto socket = uvpp::Tcp::Create(uvpp::Loop::Current(), &error);
  if (!socket) co_return uvpp::Error(error);
  std::shared_ptr<uvpp::Stream> client = uvpp::TcpStream::Create(socket);
  if (!client) co_return uvpp::Error(UV_EINVAL);
  UVPP_DEFER(client->Close());

  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) co_return uvpp::Error(connected.error());

  auto accepted = co_await listener->Accept();
  if (!accepted) co_return uvpp::Error(accepted.error());
  UVPP_GO(uvpp::Loop::Current(), EchoOneLine(*accepted));

  const std::string payload = "ping over a stream\n";
  UVPP_TRY_VOID(co_await client->Write(payload));
  auto echo = co_await client->ReadExactly(payload.size());
  if (!echo) co_return uvpp::Error(echo.error());
  if (*echo != payload) co_return uvpp::Error(UV_EIO);
  co_return uvpp::Result<void>{};
}

}  // namespace

int main() {
  std::printf("consumer: headers report uvpp %s, package expected %s\n",
              UVPP_VERSION_STRING, UVPP_EXPECTED_PACKAGE_VERSION);
  if (std::strcmp(UVPP_VERSION_STRING, UVPP_EXPECTED_PACKAGE_VERSION) != 0) {
    std::fprintf(stderr, "consumer: header and package versions disagree\n");
    return 1;
  }
  if (std::strcmp(uvpp::VersionString(), UVPP_VERSION_STRING) != 0) {
    std::fprintf(stderr, "consumer: runtime VersionString disagrees with header\n");
    return 1;
  }

  int rc = 0;
  std::shared_ptr<uvpp::Loop> loop = uvpp::Loop::Create({}, &rc);
  if (!loop) return Fail("Loop::Create", rc);

  int fired = 0;
  std::shared_ptr<uvpp::Timer> timer = loop->MakeTimer(&rc);
  if (!timer) return Fail("Loop::MakeTimer", rc);

  rc = timer->Start(std::chrono::milliseconds(1), [&fired, &loop] {
    ++fired;
    loop->Stop();
  });
  if (rc < 0) return Fail("Timer::Start", rc);

  if (!loop->Run()) {
    std::fprintf(stderr, "consumer: loop did not run\n");
    return 1;
  }

  timer.reset();
  if (fired != 1) {
    std::fprintf(stderr, "consumer: timer fired %d times\n", fired);
    return 1;
  }

  // --- transport layer through the installed headers -------------------------
  int tcp_rc = 0;
  std::shared_ptr<uvpp::Loop> net_loop = uvpp::Loop::Create({}, &tcp_rc);
  if (!net_loop) return Fail("Loop::Create(transport)", tcp_rc);

  int round_trip = 0;
  uvpp::Loop* raw_loop = net_loop.get();
  auto bootstrap = [&round_trip, raw_loop]() -> uvpp::Task<void> {
    auto listener = uvpp::TcpListener::Listen(uvpp::Endpoint::AnyIpv4(0));
    if (!listener) {
      std::fprintf(stderr, "consumer: TcpListener::Listen failed: %s\n",
                   uvpp::StrError(listener.error()).c_str());
      raw_loop->Stop();
      co_return;
    }
    // Deliberately erase the concrete type: everything below is virtual.
    std::shared_ptr<uvpp::Listener> generic = *listener;
    const uvpp::Endpoint bound = (*listener)->handle()->Local();
    auto exchanged = co_await StreamRoundTrip(generic, bound);
    if (!exchanged) {
      std::fprintf(stderr, "consumer: stream round trip failed: %s\n",
                   uvpp::StrError(exchanged.error()).c_str());
    } else {
      round_trip = 1;
    }
    raw_loop->Stop();
  };
  UVPP_GO(net_loop.get(), bootstrap());
  net_loop->Run();
  net_loop.reset();
  if (round_trip != 1) {
    std::fprintf(stderr, "consumer: Listener/Stream round trip did not complete\n");
    return 1;
  }

  std::printf("consumer: OK (libuv %s)\n", uv_version_string());
  return 0;
}

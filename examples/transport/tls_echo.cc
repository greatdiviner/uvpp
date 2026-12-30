// TLS: the same `Stream` protocol code, with the bytes encrypted in between.
//
// The interesting part is how little changes. `EchoLines` below is written
// against `Stream&`, so it runs on a TCP socket, a pipe, or a `TlsStream` without
// a single edit - TLS is a decorator, not a second transport.
//
// The certificate here is embedded (a throwaway self-signed one for localhost), so
// the example needs no files and no `openssl` invoked from a shell.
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

using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::Listener;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::TlsContext;
using uvpp::TlsOptions;
using uvpp::TlsRole;
using uvpp::TlsStream;

constexpr char kCertificatePem[] = R"(-----BEGIN CERTIFICATE-----
MIIBrjCCAVSgAwIBAgIUUJNmI6hjxpi8HJ6ar7d080NZoZQwCgYIKoZIzj0EAwIw
FDESMBAGA1UEAwwJbG9jYWxob3N0MCAXDTI2MTIyMTA5MTMzNVoYDzIxMjYxMTI3
MDkxMzM1WjAUMRIwEAYDVQQDDAlsb2NhbGhvc3QwWTATBgcqhkjOPQIBBggqhkjO
PQMBBwNCAASiFipKaVPnF4E+/bNm32OdMXDT4NVMVTL8z/agxnOSq6ydgo0/qsPN
y/vZ0hxpv5eae2gOqXwj1GBewJSCXC12o4GBMH8wHQYDVR0OBBYEFBCPNkYUmFCB
7KTfRdwG3w2XrhK7MB8GA1UdIwQYMBaAFBCPNkYUmFCB7KTfRdwG3w2XrhK7MA8G
A1UdEwEB/wQFMAMBAf8wLAYDVR0RBCUwI4IJbG9jYWxob3N0hwR/AAABhxAAAAAA
AAAAAAAAAAAAAAABMAoGCCqGSM49BAMCA0gAMEUCIQCsXtQH8u/QEEfwBNV5aleO
tK8yPeDTO+N8x3RvCJ3KKgIgHtVayoWbvGuEXG0a34nvEuEAraf7JVvM0BuHm9NB
RUY=
-----END CERTIFICATE-----
)";

constexpr char kPrivateKeyPem[] = R"(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIG5paeYfofz2/8gCNy/78flf2Qr46eMOaFiiuDde3j12oAoGCCqGSM49
AwEHoUQDQgAEohYqSmlT5xeBPv2zZt9jnTFw0+DVTFUy/M/2oMZzkqusnYKNP6rD
zcv72dIcab+XmntoDql8I9RgXsCUglwtdg==
-----END EC PRIVATE KEY-----
)";

/// Transport agnostic by construction: it only ever sees a `Stream`.
Task<Result<void>> EchoLines(std::shared_ptr<Stream> stream) {
  UVPP_DEFER(stream->Close());
  std::printf("  serving %s\n", stream->PeerName().c_str());
  for (;;) {
    auto line = co_await stream->ReadUntil("\n");
    if (IsError(line, UV_EOF)) co_return Result<void>{};
    if (!line) co_return uvpp::Error(line.error());
    UVPP_TRY_VOID(co_await stream->Write(*line));
  }
}

Task<void> ServeTls(std::shared_ptr<Listener> listener, std::shared_ptr<TlsContext> context,
                    std::atomic<int>* stopped) {
  for (;;) {
    auto connection = co_await listener->Accept();
    if (!connection) {
      stopped->store(1);
      co_return;
    }
    // The handshake is a coroutine like everything else: it yields to the loop
    // while it waits for the peer, so one listener serves many handshakes.
    UVPP_GO(Loop::Current(), [](std::shared_ptr<Stream> raw,
                                std::shared_ptr<TlsContext> ctx) -> Task<void> {
      int error = 0;
      auto tls = TlsStream::Create(std::move(raw), std::move(ctx), &error);
      if (tls == nullptr) {
        std::fprintf(stderr, "tls setup: %s\n", uvpp::StrError(error).c_str());
        co_return;
      }
      auto handshake = co_await tls->Handshake();
      if (!handshake) {
        std::fprintf(stderr, "handshake failed: %s\n",
                     uvpp::StrError(handshake.error()).c_str());
        tls->Close();
        co_return;
      }
      if (!tls->AlpnProtocol().empty()) {
        std::printf("  alpn: %s\n", tls->AlpnProtocol().c_str());
      }
      co_await EchoLines(std::move(tls));
    }(*connection, context));
  }
}

/// One session: verify off (the certificate is self-signed and local).
Task<Result<void>> ClientSession(const Endpoint& target, std::shared_ptr<TlsContext> context,
                                 bool expect_failure) {
  int error = 0;
  auto socket = Tcp::Create(Loop::Current(), &error);
  if (!socket) co_return uvpp::Error(error != 0 ? error : UV_EINVAL);
  auto raw = TcpStream::Create(socket);
  UVPP_DEFER(raw->Close());

  UVPP_TRY_VOID(co_await uvpp::ConnectTo(socket.get(), target));

  auto tls = TlsStream::Create(raw, std::move(context), &error);
  if (tls == nullptr) co_return uvpp::Error(error != 0 ? error : UV_EINVAL);

  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    std::printf("  handshake rejected: %s\n", uvpp::StrError(handshake.error()).c_str());
    co_return expect_failure ? Result<void>{} : uvpp::Error(handshake.error());
  }
  if (expect_failure) co_return uvpp::Error(UV_EPROTO);

  for (const std::string& line : {std::string("hello over tls\n"), std::string("encrypted line\n")}) {
    UVPP_TRY_VOID(co_await tls->Write(line));
    auto echo = co_await tls->ReadExactly(line.size());
    if (!echo) co_return uvpp::Error(echo.error());
    std::printf("  echo: %s", echo->c_str());
  }
  auto shut = co_await tls->Shutdown();
  if (!shut) co_return uvpp::Error(shut.error());
  co_return Result<void>{};
}

Task<void> Demo(std::atomic<int>* finished) {
  // --- server context: certificate + key + ALPN preference --------------------
  TlsOptions server_options;
  server_options.role = TlsRole::kServer;
  server_options.alpn_protocols = {"http/1.1"};
  int error = 0;
  auto server_context = TlsContext::Create(server_options, &error);
  if (server_context == nullptr) {
    std::fprintf(stderr, "server context: %s\n", uvpp::StrError(error).c_str());
    finished->store(1);
    co_return;
  }
  if (const int rc = server_context->UseCertificatePem(kCertificatePem, kPrivateKeyPem); rc < 0) {
    std::fprintf(stderr, "certificate: %s\n", uvpp::StrError(rc).c_str());
    finished->store(1);
    co_return;
  }

  auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
  if (!created) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(created.error()).c_str());
    finished->store(1);
    co_return;
  }
  std::shared_ptr<TcpListener> listener = *created;
  const Endpoint bound = listener->handle()->Local();
  std::printf("tls echo on %s\n", bound.ToString().c_str());

  std::atomic<int> accept_stopped{0};
  UVPP_GO(Loop::Current(), ServeTls(listener, server_context, &accept_stopped));

  // --- client: no verification, the certificate is self-signed ---------------
  TlsOptions client_options;
  client_options.role = TlsRole::kClient;
  client_options.verify_peer = false;
  client_options.server_name = "localhost";
  client_options.alpn_protocols = {"http/1.1", "h2"};
  auto client_context = TlsContext::Create(client_options, &error);
  if (client_context != nullptr) {
    auto session = co_await ClientSession(bound, client_context, false);
    if (!session) std::fprintf(stderr, "client: %s\n", uvpp::StrError(session.error()).c_str());
  }

  // --- client: verification on, nothing trusted -> must be rejected ----------
  TlsOptions strict_options;
  strict_options.role = TlsRole::kClient;
  strict_options.verify_peer = true;
  strict_options.server_name = "localhost";
  auto strict_context = TlsContext::Create(strict_options, &error);
  if (strict_context != nullptr) {
    std::printf("untrusted certificate (expected to fail):\n");
    auto session = co_await ClientSession(bound, strict_context, true);
    if (!session) std::fprintf(stderr, "strict client: %s\n", uvpp::StrError(session.error()).c_str());
  }

  // --- client: the same certificate as a trusted root, host name checked -----
  auto trusted_context = TlsContext::Create(strict_options, &error);
  if (trusted_context != nullptr && trusted_context->AddTrustedCertificatePem(kCertificatePem) > 0) {
    std::printf("trusted certificate + host name check:\n");
    auto session = co_await ClientSession(bound, trusted_context, false);
    if (!session) std::fprintf(stderr, "trusted client: %s\n", uvpp::StrError(session.error()).c_str());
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

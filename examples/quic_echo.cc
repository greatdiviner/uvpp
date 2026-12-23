// QUIC: the same `Stream` protocol code, over an msquic connection.
//
// `EchoLines` only ever touches `Stream&`, so it is literally the function from
// tls_echo: QUIC is a transport underneath, not a second protocol layer. The
// demo dials its own loopback listener, sends two lines, gets them echoed back
// and shuts the server down gracefully.
//
// msquic loads certificates from files only, so the embedded throwaway
// localhost certificate is written to /tmp for the duration of the run.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>

#include <unistd.h>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
namespace quic = uvpp::quic;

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



std::string WriteTemp(const std::string& suffix, const char* contents) {
  const std::string path = "/tmp/uvpp_quic_echo_" + std::to_string(::getpid()) + suffix;
  std::ofstream stream(path);
  stream << contents;
  return path;
}

Task<Result<void>> ClientSession(const Endpoint& target, std::shared_ptr<quic::Client> client) {
  auto dialed = co_await client->DialEndpoint(target);
  if (!dialed) co_return uvpp::Error(dialed.error());
  std::shared_ptr<quic::Session> session = *dialed;
  UVPP_DEFER(session->Close());
  std::printf("  connected %s -> %s (%s)\n", session->LocalName().c_str(),
              session->PeerName().c_str(), session->plaintext() ? "plaintext" : "encrypted");

  for (const std::string& line : {std::string("hello over quic\n"), std::string("bidirectional stream\n")}) {
    UVPP_TRY_VOID(co_await session->Write(line));
    auto echo = co_await session->ReadExactly(line.size());
    if (!echo) co_return uvpp::Error(echo.error());
    std::printf("  echo: %s", echo->c_str());
  }
  UVPP_TRY_VOID(co_await session->Shutdown());
  auto eof = co_await session->Read();
  if (!IsError(eof, UV_EOF)) co_return uvpp::Error(eof ? UV_EIO : eof.error());
  co_return Result<void>{};
}

Task<void> Demo(std::atomic<int>* finished) {
  const std::string cert = WriteTemp(".pem", kCertificatePem);
  const std::string key = WriteTemp("_key.pem", kPrivateKeyPem);

  quic::ServerOptions server_options;
  server_options.quic.alpn = "uvpp/echo";
  server_options.quic.cert_file = cert;
  server_options.quic.key_file = key;
  server_options.shutdown_grace = 2000ms;

  auto handler = [](std::shared_ptr<Stream> stream) -> Task<void> {
    co_await EchoLines(std::move(stream));
  };
  auto listened =
      quic::Server::Listen(Loop::Current(), Endpoint::LoopbackIpv4(0), handler, server_options);
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    finished->store(1);
    if (Loop* current = Loop::Current()) current->Stop();
    co_return;
  }
  std::shared_ptr<quic::Server> server = *listened;
  std::printf("quic echo on %s\n", server->local_endpoint().ToString().c_str());

  quic::Options client_options;
  client_options.alpn = "uvpp/echo";
  client_options.handshake_timeout_ms = 5000;
  auto created = quic::Client::Create(Loop::Current(), client_options);
  if (!created) {
    std::fprintf(stderr, "client: %s\n", uvpp::StrError(created.error()).c_str());
    server->Close();
    finished->store(1);
    if (Loop* current = Loop::Current()) current->Stop();
    co_return;
  }

  auto session = co_await ClientSession(server->local_endpoint(), *created);
  if (!session) std::fprintf(stderr, "client: %s\n", uvpp::StrError(session.error()).c_str());

  // Stop accepting, let the handler finish the stream it was serving, then
  // close what is left after the grace period.
  auto report = co_await server->Shutdown();
  if (!report) {
    std::fprintf(stderr, "shutdown: %s\n", uvpp::StrError(report.error()).c_str());
  } else {
    std::printf("server stopped: sessions=%zu forced=%zu\n", report->sessions, report->forced);
  }
  server->Close();
  created->reset();
  std::remove(cert.c_str());
  std::remove(key.c_str());
  finished->store(session ? 1 : 0);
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
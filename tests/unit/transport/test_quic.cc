// QUIC transport (`quic::Client/Server/Session` on msquic): real sockets, real
// handshakes, one loop thread. Every case goes through the public `Stream`
// surface, so it is also the proof that protocol code written against `Stream&`
// runs over QUIC unchanged.
//
// The throwaway self-signed certificate (CN=localhost, SAN localhost /
// 127.0.0.1 / ::1) is the same pair test_tls_certificate.h carries; msquic only
// loads certificates from files, so it is written to /tmp once per process.
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::ByteBuffer;
using uvpp::CancelSource;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::StopReport;
using uvpp::Stream;
using uvpp::Task;
namespace quic = uvpp::quic;

constexpr char kCertPem[] = R"(-----BEGIN CERTIFICATE-----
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

constexpr char kKeyPem[] = R"(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEIG5paeYfofz2/8gCNy/78flf2Qr46eMOaFiiuDde3j12oAoGCCqGSM49
AwEHoUQDQgAEohYqSmlT5xeBPv2zZt9jnTFw0+DVTFUy/M/2oMZzkqusnYKNP6rD
zcv72dIcab+XmntoDql8I9RgXsCUglwtdg==
-----END EC PRIVATE KEY-----
)";

struct CertFiles {
  std::string cert;
  std::string key;
};

const CertFiles& Certs() {
  static const CertFiles files = [] {
    CertFiles out;
    const std::string base = "/tmp/uvpp_quic_test_" + std::to_string(::getpid());
    out.cert = base + ".pem";
    out.key = base + "_key.pem";
    {
      std::ofstream stream(out.cert);
      stream << kCertPem;
    }
    {
      std::ofstream stream(out.key);
      stream << kKeyPem;
    }
    return out;
  }();
  return files;
}

quic::ServerOptions ServerOpts(std::string alpn = "uvpp/test", bool plaintext = false) {
  quic::ServerOptions options;
  options.quic.alpn = std::move(alpn);
  options.quic.cert_file = Certs().cert;
  options.quic.key_file = Certs().key;
  options.quic.allow_plaintext = plaintext;
  options.shutdown_grace = 2000ms;
  return options;
}

quic::Options ClientOpts(std::string alpn = "uvpp/test", bool plaintext = false) {
  quic::Options options;
  options.alpn = std::move(alpn);
  options.allow_plaintext = plaintext;
  options.handshake_timeout_ms = 5000;
  return options;
}

std::string MakePayload(std::size_t size) {
  std::string out(size, '\0');
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<char>((i * 31 + 7) & 0xFF);
  }
  return out;
}

struct Outcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  uvpp_test::Text text;
  std::atomic<std::size_t> bytes{0};
  std::string local;
  std::string peer;
  std::atomic<bool> plaintext{false};
  std::atomic<bool> flag{false};
  std::atomic<std::size_t> max_queued{0};
};

/// Echo until the peer's FIN, then FIN back.
Task<void> EchoHandler(std::shared_ptr<Stream> conn, Outcome* out) {
  std::string received;
  for (;;) {
    auto chunk = co_await conn->Read();
    if (!chunk) {
      out->status.store(chunk.error() == UV_EOF ? 0 : chunk.error());
      break;
    }
    received.append(*chunk);
    auto written = co_await conn->Write(*chunk);
    if (!written || *written != chunk->size()) {
      out->status.store(written ? UV_EIO : written.error());
      break;
    }
  }
  if (out->status.load() == 0) {
    auto shut = co_await conn->Shutdown();
    if (!shut) out->status.store(shut.error());
  }
  out->text.append(received.data(), received.size());
  out->bytes.store(received.size());
  out->done.store(1);
}

quic::Handler EchoInto(Outcome* out) {
  return [out](std::shared_ptr<Stream> conn) -> Task<void> { return EchoHandler(std::move(conn), out); };
}

quic::Handler EchoInto(std::shared_ptr<Outcome> out) {
  return [out](std::shared_ptr<Stream> conn) -> Task<void> { return EchoHandler(std::move(conn), out.get()); };
}

Task<void> DialEcho(std::shared_ptr<quic::Client> client, Endpoint server, std::string payload,
                    Outcome* out) {
  auto dialed = co_await client->DialEndpoint(server);
  if (!dialed) {
    out->status.store(dialed.error());
    out->done.store(1);
    co_return;
  }
  std::shared_ptr<quic::Session> session = *dialed;
  out->plaintext.store(session->plaintext());
  out->local = session->LocalName();
  out->peer = session->PeerName();
  auto written = co_await session->Write(payload);
  if (!written || *written != payload.size()) {
    out->status.store(written ? UV_EIO : written.error());
    session->Close();
    out->done.store(1);
    co_return;
  }
  auto shut = co_await session->Shutdown();
  if (!shut) out->status.store(shut.error());
  std::string echoed;
  for (;;) {
    auto chunk = co_await session->Read();
    if (!chunk) {
      if (chunk.error() != UV_EOF) out->status.store(chunk.error());
      break;
    }
    echoed.append(*chunk);
  }
  out->text.append(echoed.data(), echoed.size());
  out->bytes.store(echoed.size());
  if (out->status.load() == -1) out->status.store(0);
  session->Close();
  out->done.store(1);
}

std::size_t ConnectionCount(LoopThread& thread, const std::shared_ptr<quic::Server>& server) {
  std::size_t count = 0;
  (void)thread.RunInLoopSync([&]() { count = server->connection_count(); });
  return count;
}

std::size_t SessionCount(LoopThread& thread, const std::shared_ptr<quic::Server>& server) {
  std::size_t count = 0;
  (void)thread.RunInLoopSync([&]() { count = server->sessions().size(); });
  return count;
}

/// Stops the loop thread with the client/server released on the loop thread,
/// where every close path is synchronous.
void Teardown(LoopThread& thread, std::shared_ptr<quic::Server>* server,
              std::shared_ptr<quic::Client>* client) {
  (void)thread.RunInLoopSync([&]() {
    if (client != nullptr && *client) {
      client->reset();
    }
    if (server != nullptr && *server) {
      (*server)->Close();
      server->reset();
    }
  });
  thread.Stop();
  thread.Join();
}

struct RunningServer {
  std::unique_ptr<LoopThread> thread;
  std::shared_ptr<quic::Server> server;
  std::shared_ptr<quic::Client> client;

  explicit RunningServer(const char* name) : thread(std::make_unique<LoopThread>(name)) {}
  ~RunningServer() { Shutdown(); }

  RunningServer(const RunningServer&) = delete;
  RunningServer& operator=(const RunningServer&) = delete;

  bool Start(quic::ServerOptions server_options, quic::Options client_options, quic::Handler handler) {
    if (thread->Start() != 0) return false;
    bool ok = false;
    (void)thread->RunInLoopSync([&]() {
      auto listened =
          quic::Server::Listen(thread->loop(), Endpoint::LoopbackIpv4(0), std::move(handler),
                               std::move(server_options));
      if (!listened) return;
      server = *listened;
      auto created = quic::Client::Create(thread->loop(), std::move(client_options));
      if (!created) return;
      client = *created;
      ok = true;
    });
    return ok;
  }

  Endpoint endpoint() const { return server->local_endpoint(); }
  Loop* loop() const { return thread->loop(); }

  void Shutdown() {
    if (!thread) return;
    Teardown(*thread, &server, &client);
    thread.reset();
  }
};

/// A UDP socket bound on loopback that never answers: a QUIC client dialing it
/// sees neither a handshake nor an ICMP port-unreachable, so the handshake
/// deadline / cancellation is what ends the wait. The fd stays open until
/// close(), so the kernel keeps queuing (and dropping) the datagrams.
struct SilentUdpPort {
  int fd = -1;
  unsigned short port = 0;

  SilentUdpPort() {
    fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return;
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return;
    port = ntohs(addr.sin_port);
  }
  ~SilentUdpPort() {
    if (fd >= 0) ::close(fd);
  }
  SilentUdpPort(const SilentUdpPort&) = delete;
  SilentUdpPort& operator=(const SilentUdpPort&) = delete;
};

/// Starts `server->Serve()` on |env| and waits until the flag is visible.
void StartServe(RunningServer& env) {
  UVPP_GO(env.loop(), env.server->Serve());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return env.server->serving(); }, 5s));
}

}  // namespace

UVPP_TEST(quic, echo_roundtrip_over_loopback) {
  Outcome server_out;
  RunningServer env("uvpp.quic.echo");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), EchoInto(&server_out)));
  CHECK_EQ(env.endpoint().family(), AF_INET);
  CHECK_TRUE(env.endpoint().port() != 0);
  StartServe(env);

  Outcome client_out;
  const std::string payload = MakePayload(64 * 1024);
  UVPP_GO(env.loop(), DialEcho(env.client, env.endpoint(), payload, &client_out));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_out.done.load() == 1 && client_out.done.load() == 1; }, 15s));
  CHECK_EQ(client_out.status.load(), 0);
  CHECK_EQ(server_out.status.load(), 0);
  CHECK_EQ(client_out.bytes.load(), payload.size());
  CHECK_EQ(server_out.bytes.load(), payload.size());
  CHECK_EQ(client_out.text.str(), payload);
  CHECK_EQ(server_out.text.str(), payload);
  CHECK_TRUE(!client_out.local.empty());
  CHECK_TRUE(!client_out.peer.empty());
  CHECK_TRUE(!client_out.plaintext.load());

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ConnectionCount(*env.thread, env.server) == 0; }, 10s));

  auto report = std::make_shared<StopReport>();
  auto finished = std::make_shared<std::atomic<int>>(0);
  auto shutdown_task = [&]() -> Task<void> {
    auto result = co_await env.server->Shutdown();
    if (result) *report = *result;
    finished->store(1);
  };
  UVPP_GO(env.loop(), shutdown_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return finished->load() == 1; }, 10s));
  CHECK_EQ(report->sessions, std::size_t{0});
  CHECK_EQ(report->forced, std::size_t{0});
  CHECK_TRUE(!env.server->serving());
}

UVPP_TEST(quic, empty_stream_shutdown_gives_clean_eof) {
  Outcome server_out;
  RunningServer env("uvpp.quic.empty");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), EchoInto(&server_out)));

  Outcome client_out;
  UVPP_GO(env.loop(), DialEcho(env.client, env.endpoint(), std::string(), &client_out));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_out.done.load() == 1 && client_out.done.load() == 1; }, 15s));
  CHECK_EQ(client_out.status.load(), 0);
  CHECK_EQ(server_out.status.load(), 0);
  CHECK_EQ(client_out.bytes.load(), std::size_t{0});
  CHECK_EQ(server_out.bytes.load(), std::size_t{0});
}

UVPP_TEST(quic, close_after_peer_fin_finishes_send_with_fin) {
  // A generic Stream handler reads until EOF and just lets Close() run (no
  // explicit Shutdown). Since the peer already sent FIN, Close must finish our
  // send direction with FIN, not RESET: the client has to read the echo and a
  // clean EOF.
  auto server_done = std::make_shared<std::atomic<int>>(0);
  auto handler = [server_done](std::shared_ptr<Stream> conn) -> Task<void> {
    for (;;) {
      auto chunk = co_await conn->Read();
      if (!chunk) break;
      auto written = co_await conn->Write(*chunk);
      if (!written) break;
    }
    server_done->store(1);
  };
  RunningServer env("uvpp.quic.close-fin");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), std::move(handler)));

  Outcome client_out;
  const std::string payload = MakePayload(4096);
  UVPP_GO(env.loop(), DialEcho(env.client, env.endpoint(), payload, &client_out));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_done->load() == 1 && client_out.done.load() == 1; }, 15s));
  CHECK_EQ(client_out.status.load(), 0);
  CHECK_EQ(client_out.bytes.load(), payload.size());
  CHECK_EQ(client_out.text.str(), payload);
}

UVPP_TEST(quic, writev_and_writeshared_roundtrip) {
  Outcome server_out;
  RunningServer env("uvpp.quic.vectored");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), EchoInto(&server_out)));

  Outcome client_out;
  auto task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      client_out.status.store(dialed.error());
      client_out.done.store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    const std::string a = "header:";
    const std::string b = "middle-";
    const std::string c = "tail\x01\x02\x03";
    const std::string_view parts[3] = {a, b, c};
    auto v = co_await session->WriteV(std::span<const std::string_view>(parts, 3));
    if (!v || *v != a.size() + b.size() + c.size()) {
      client_out.status.store(v ? UV_EIO : v.error());
      client_out.done.store(1);
      session->Close();
      co_return;
    }
    // Whole buffer through WriteShared, plus a slice of the same buffer.
    auto buffer = std::make_shared<ByteBuffer>(64);
    buffer->Append("skip|SHARED!");
    auto shared = co_await session->WriteShared(buffer);
    if (!shared || *shared != buffer->Size()) {
      client_out.status.store(shared ? UV_EIO : shared.error());
      client_out.done.store(1);
      session->Close();
      co_return;
    }
    auto slice = co_await session->WriteShared(buffer, std::string_view(buffer->View()).substr(5, 6));
    if (!slice || *slice != 6) {
      client_out.status.store(slice ? UV_EIO : slice.error());
      client_out.done.store(1);
      session->Close();
      co_return;
    }
    auto shut = co_await session->Shutdown();
    if (!shut) client_out.status.store(shut.error());
    std::string echoed;
    for (;;) {
      auto chunk = co_await session->Read();
      if (!chunk) {
        if (chunk.error() != UV_EOF) client_out.status.store(chunk.error());
        break;
      }
      echoed.append(*chunk);
    }
    client_out.text.append(echoed.data(), echoed.size());
    client_out.bytes.store(echoed.size());
    client_out.status.store(0);
    session->Close();
    client_out.done.store(1);
  };
  UVPP_GO(env.loop(), task());

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_out.done.load() == 1 && client_out.done.load() == 1; }, 15s));
  CHECK_EQ(client_out.status.load(), 0);
  CHECK_EQ(server_out.status.load(), 0);
  const std::string expected = "header:middle-tail\x01\x02\x03" "skip|SHARED!" "SHARED";
  CHECK_EQ(client_out.text.str(), expected);
  CHECK_EQ(server_out.text.str(), expected);
}

UVPP_TEST(quic, bulk_download_four_mib_and_drain) {
  constexpr std::size_t kSize = 4u * 1024 * 1024;
  const auto payload = std::make_shared<std::string>(MakePayload(kSize));
  auto server_out = std::make_shared<Outcome>();
  auto handler = [server_out, payload](std::shared_ptr<Stream> conn) -> Task<void> {
    server_out->status.store(0);
    // Wait for the one-byte request, then send the whole body.
    auto first = co_await conn->Read();
    if (!first) {
      server_out->status.store(first.error());
      server_out->done.store(1);
      co_return;
    }
    constexpr std::size_t kChunk = 32 * 1024;
    for (std::size_t offset = 0; offset < payload->size(); offset += kChunk) {
      const std::string_view part(payload->data() + offset,
                                  std::min(kChunk, payload->size() - offset));
      const std::string_view parts[1] = {part};
      auto written = co_await conn->WriteV(std::span<const std::string_view>(parts, 1));
      if (!written || *written != part.size()) {
        server_out->status.store(written ? UV_EIO : written.error());
        server_out->done.store(1);
        co_return;
      }
      server_out->max_queued.store(std::max(server_out->max_queued.load(), conn->WriteQueueSize()));
    }
    auto drained = co_await conn->Drain(0);
    if (!drained) {
      server_out->status.store(drained.error());
    } else if (conn->WriteQueueSize() != 0) {
      server_out->status.store(UV_EIO);
    }
    auto shut = co_await conn->Shutdown();
    if (!shut && server_out->status.load() == 0) server_out->status.store(shut.error());
    server_out->done.store(1);
  };

  RunningServer env("uvpp.quic.bulk");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), handler));

  Outcome client_out;
  auto task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      client_out.status.store(dialed.error());
      client_out.done.store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    auto sent = co_await session->Write("R");
    if (!sent) client_out.status.store(sent.error());
    std::string received;
    received.reserve(kSize);
    for (;;) {
      auto chunk = co_await session->Read();
      if (!chunk) {
        if (chunk.error() != UV_EOF) client_out.status.store(chunk.error());
        break;
      }
      received.append(*chunk);
    }
    client_out.bytes.store(received.size());
    client_out.text.append(received.data(), received.size());
    if (client_out.status.load() < 0) client_out.status.store(0);
    session->Close();
    client_out.done.store(1);
  };
  UVPP_GO(env.loop(), task());

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_out->done.load() == 1 && client_out.done.load() == 1; }, 30s));
  CHECK_EQ(client_out.status.load(), 0);
  CHECK_EQ(server_out->status.load(), 0);
  CHECK_EQ(client_out.bytes.load(), kSize);
  CHECK_EQ(client_out.text.str(), *payload);
}

UVPP_TEST(quic, backpressure_watermark_parks_writer_until_drain) {
  constexpr std::size_t kFirst = 1024 * 1024;
  auto server_out = std::make_shared<Outcome>();
  auto handler = [server_out](std::shared_ptr<Stream> conn) -> Task<void> {
    server_out->status.store(0);
    // A deliberately slow reader: every chunk costs a tick, so the sender's
    // queue stays over the watermark and the next Write must park in
    // AwaitWritable until Drain() brings it back under a quarter of it.
    std::string received;
    received.reserve(kFirst);
    for (;;) {
      auto chunk = co_await conn->Read();
      if (!chunk) {
        server_out->status.store(chunk.error() == UV_EOF ? 0 : chunk.error());
        break;
      }
      received.append(*chunk);
      co_await uvpp::SleepFor(1ms);
    }
    auto shut = co_await conn->Shutdown();
    if (!shut && server_out->status.load() == 0) server_out->status.store(shut.error());
    server_out->text.append(received.data(), received.size());
    server_out->bytes.store(received.size());
    server_out->done.store(1);
  };

  RunningServer env("uvpp.quic.backpressure");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), handler));

  auto over_watermark = std::make_shared<std::atomic<bool>>(false);
  auto parked_below = std::make_shared<std::atomic<bool>>(false);
  auto client_out = std::make_shared<Outcome>();
  auto task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      client_out->status.store(dialed.error());
      client_out->done.store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    session->SetWriteHighWatermark(64 * 1024);
    const std::string first(kFirst, 'A');
    auto w1 = co_await session->Write(first);
    if (!w1 || *w1 != kFirst) {
      client_out->status.store(w1 ? UV_EIO : w1.error());
      session->Close();
      client_out->done.store(1);
      co_return;
    }
    // One 1 MiB write is accepted as a whole; SEND_COMPLETE arrives later, so
    // the queue is well over the 64 KiB watermark right after the call.
    over_watermark->store(session->WriteQueueSize() > session->WriteHighWatermark());
    const std::string second(16 * 1024, 'B');
    auto w2 = co_await session->Write(second);
    if (!w2 || *w2 != second.size()) {
      client_out->status.store(w2 ? UV_EIO : w2.error());
      session->Close();
      client_out->done.store(1);
      co_return;
    }
    // Having parked, the queue must have come back under the watermark.
    parked_below->store(session->WriteQueueSize() < 64 * 1024);
    auto shut = co_await session->Shutdown();
    if (!shut) client_out->status.store(shut.error());
    if (session->WriteQueueSize() != 0) client_out->status.store(UV_EIO);
    auto eof = co_await session->Read();
    if (eof || eof.error() != UV_EOF) client_out->status.store(eof ? UV_EIO : eof.error());
    if (client_out->status.load() < 0) client_out->status.store(0);
    session->Close();
    client_out->done.store(1);
  };
  UVPP_GO(env.loop(), task());

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_out->done.load() == 1 && client_out->done.load() == 1; }, 30s));
  CHECK_EQ(client_out->status.load(), 0);
  CHECK_EQ(server_out->status.load(), 0);
  CHECK_EQ(server_out->bytes.load(), kFirst + 16 * 1024);
  CHECK_TRUE(over_watermark->load());
  CHECK_TRUE(parked_below->load());
}

UVPP_TEST(quic, dial_by_hostname_localhost) {
  Outcome server_out;
  RunningServer env("uvpp.quic.hostname");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), EchoInto(&server_out)));
  const unsigned short port = env.endpoint().port();

  Outcome client_out;
  auto task = [&]() -> Task<void> {
    auto dialed = co_await env.client->Dial("localhost", port);
    if (!dialed) {
      client_out.status.store(dialed.error());
      client_out.done.store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    const std::string payload = "hello via msquic resolver";
    auto written = co_await session->Write(payload);
    if (!written) client_out.status.store(written.error());
    auto shut = co_await session->Shutdown();
    if (!shut) client_out.status.store(shut.error());
    std::string echoed;
    for (;;) {
      auto chunk = co_await session->Read();
      if (!chunk) {
        if (chunk.error() != UV_EOF) client_out.status.store(chunk.error());
        break;
      }
      echoed.append(*chunk);
    }
    client_out.text.append(echoed.data(), echoed.size());
    client_out.status.store(echoed == payload ? 0 : UV_EIO);
    session->Close();
    client_out.done.store(1);
  };
  UVPP_GO(env.loop(), task());

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_out.done.load() == 1 && client_out.done.load() == 1; }, 15s));
  CHECK_EQ(client_out.status.load(), 0);
  CHECK_EQ(client_out.text, std::string("hello via msquic resolver"));
}

UVPP_TEST(quic, wrong_alpn_fails_the_handshake) {
  auto never = std::make_shared<Outcome>();
  RunningServer env("uvpp.quic.alpn");
  CHECK_TRUE(env.Start(ServerOpts("uvpp/only-this"), ClientOpts("uvpp/something-else"),
                       [never](std::shared_ptr<Stream> conn) -> Task<void> {
                         never->status.store(UV_EIO);
                         never->done.store(1);
                         conn->Close();
                         co_return;
                       }));

  Outcome client_out;
  UVPP_GO(env.loop(), DialEcho(env.client, env.endpoint(), "x", &client_out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_out.done.load() == 1; }, 15s));
  CHECK_TRUE(client_out.status.load() < 0);
  CHECK_EQ(never->done.load(), 0);
  CHECK_EQ(ConnectionCount(*env.thread, env.server), std::size_t{0});
}

UVPP_TEST(quic, handshake_timeout_on_silent_port) {
  // A socket that swallows the Initial and never answers: msquic retransmits
  // forever, the handshake deadline is what ends the wait.
  SilentUdpPort silent;
  CHECK_TRUE(silent.port != 0);
  const unsigned short dead_port = silent.port;

  LoopThread thread("uvpp.quic.timeout");
  CHECK_EQ(thread.Start(), 0);
  auto client_out = std::make_shared<Outcome>();
  auto create_error = std::make_shared<std::atomic<int>>(0);
  auto client_slot = std::make_shared<std::shared_ptr<quic::Client>>();
  (void)thread.RunInLoopSync([&]() {
    quic::Options options = ClientOpts();
    options.handshake_timeout_ms = 300;
    auto created = quic::Client::Create(thread.loop(), std::move(options));
    if (!created) {
      create_error->store(created.error());
      return;
    }
    *client_slot = *created;
  });
  CHECK_EQ(create_error->load(), 0);
  CHECK_TRUE(*client_slot != nullptr);
  auto task = [client_slot, dead_port, client_out]() -> Task<void> {
    auto dialed = co_await (*client_slot)->DialEndpoint(Endpoint::LoopbackIpv4(dead_port));
    client_out->status.store(dialed ? 0 : dialed.error());
    client_out->done.store(1);
  };
  (void)thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), task()); });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_out->done.load() == 1; }, 10s));
  CHECK_EQ(client_out->status.load(), UV_ETIMEDOUT);
  (void)thread.RunInLoopSync([&]() { client_slot->reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(quic, dial_cancelled_by_token) {
  SilentUdpPort silent;
  CHECK_TRUE(silent.port != 0);
  const unsigned short dead_port = silent.port;

  LoopThread thread("uvpp.quic.cancel");
  CHECK_EQ(thread.Start(), 0);
  auto client_out = std::make_shared<Outcome>();
  auto source = std::make_shared<CancelSource>(thread.loop());
  auto client_slot = std::make_shared<std::shared_ptr<quic::Client>>();
  auto create_error = std::make_shared<std::atomic<int>>(0);
  (void)thread.RunInLoopSync([&]() {
    quic::Options options = ClientOpts();
    options.handshake_timeout_ms = 10000;
    auto created = quic::Client::Create(thread.loop(), std::move(options));
    if (!created) {
      create_error->store(created.error());
      return;
    }
    *client_slot = *created;
  });
  CHECK_EQ(create_error->load(), 0);
  CHECK_TRUE(*client_slot != nullptr);
  auto task = [client_slot, dead_port, client_out, source]() -> Task<void> {
    auto dialed =
        co_await (*client_slot)->DialEndpoint(Endpoint::LoopbackIpv4(dead_port), source->Token());
    client_out->status.store(dialed ? 0 : dialed.error());
    client_out->done.store(1);
  };
  (void)thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), task()); });

  std::this_thread::sleep_for(150ms);
  CHECK_TRUE(thread.RunInLoopSync([&]() { source->Cancel(); }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_out->done.load() == 1; }, 10s));
  CHECK_EQ(client_out->status.load(), UV_ECANCELED);
  (void)thread.RunInLoopSync([&]() { client_slot->reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(quic, plaintext_echo_roundtrip) {
  Outcome server_out;
  RunningServer env("uvpp.quic.plain");
  CHECK_TRUE(env.Start(ServerOpts("uvpp/test", true), ClientOpts("uvpp/test", true),
                       EchoInto(&server_out)));

  Outcome client_out;
  const std::string payload = MakePayload(32 * 1024);
  UVPP_GO(env.loop(), DialEcho(env.client, env.endpoint(), payload, &client_out));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_out.done.load() == 1 && client_out.done.load() == 1; }, 15s));
  CHECK_EQ(client_out.status.load(), 0);
  CHECK_EQ(server_out.status.load(), 0);
  CHECK_TRUE(client_out.plaintext.load());
  CHECK_EQ(client_out.text.str(), payload);
  CHECK_EQ(server_out.text.str(), payload);
}

UVPP_TEST(quic, plaintext_requires_both_sides) {
  // msquic disables 1-RTT encryption only when both ends ask: a one-sided
  // request is ignored and the session stays encrypted (and still works).
  const bool one_sided[2][2] = {{true, false}, {false, true}};
  for (const auto& sides : one_sided) {
    Outcome server_out;
    RunningServer env("uvpp.quic.plain-one");
    CHECK_TRUE(env.Start(ServerOpts("uvpp/test", sides[0]), ClientOpts("uvpp/test", sides[1]),
                         EchoInto(&server_out)));
    Outcome client_out;
    const std::string payload = MakePayload(4096);
    UVPP_GO(env.loop(), DialEcho(env.client, env.endpoint(), payload, &client_out));
    CHECK_TRUE(uvpp_test::WaitFor(
        [&]() { return server_out.done.load() == 1 && client_out.done.load() == 1; }, 15s));
    CHECK_EQ(client_out.status.load(), 0);
    CHECK_EQ(server_out.status.load(), 0);
    CHECK_TRUE(!client_out.plaintext.load());
    CHECK_EQ(client_out.text.str(), payload);
  }
}

UVPP_TEST(quic, verify_peer_checks_the_certificate_against_ca_file) {
  auto served = std::make_shared<std::atomic<int>>(0);
  auto handler = [served](std::shared_ptr<Stream> conn) -> Task<void> {
    auto chunk = co_await conn->Read();
    if (chunk) {
      auto w = co_await conn->Write(*chunk);
      (void)w;
    }
    auto shut = co_await conn->Shutdown();
    (void)shut;
    served->fetch_add(1);
  };
  RunningServer env("uvpp.quic.verify");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), handler));
  const unsigned short port = env.endpoint().port();

  // Trusted: our throwaway cert as the CA bundle, dialed by its SAN name.
  Outcome trusted;
  auto trusted_task = [&]() -> Task<void> {
    quic::Options options = ClientOpts();
    options.verify_peer = true;
    options.ca_file = Certs().cert;
    auto created = quic::Client::Create(env.loop(), std::move(options));
    if (!created) {
      trusted.status.store(created.error());
      trusted.done.store(1);
      co_return;
    }
    auto dialed = co_await (*created)->Dial("localhost", port);
    if (!dialed) {
      trusted.status.store(dialed.error());
      trusted.done.store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    auto written = co_await session->Write("verified");
    if (!written) trusted.status.store(written.error());
    auto shut = co_await session->Shutdown();
    if (!shut) trusted.status.store(shut.error());
    std::string echoed;
    for (;;) {
      auto chunk = co_await session->Read();
      if (!chunk) {
        if (chunk.error() != UV_EOF) trusted.status.store(chunk.error());
        break;
      }
      echoed.append(*chunk);
    }
    trusted.text.append(echoed.data(), echoed.size());
    if (trusted.status.load() < 0) trusted.status.store(echoed == "verified" ? 0 : UV_EIO);
    session->Close();
    trusted.done.store(1);
  };
  UVPP_GO(env.loop(), trusted_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return trusted.done.load() == 1; }, 15s));
  CHECK_EQ(trusted.status.load(), 0);
  CHECK_EQ(trusted.text, std::string("verified"));

  // Untrusted: verification on, no CA bundle - the self-signed cert must fail.
  auto untrusted = std::make_shared<Outcome>();
  auto untrusted_task = [&]() -> Task<void> {
    quic::Options options = ClientOpts();
    options.verify_peer = true;
    auto created = quic::Client::Create(env.loop(), std::move(options));
    if (!created) {
      untrusted->status.store(created.error());
      untrusted->done.store(1);
      co_return;
    }
    auto dialed = co_await (*created)->Dial("localhost", port);
    untrusted->status.store(dialed ? 0 : dialed.error());
    untrusted->done.store(1);
    if (dialed) (*dialed)->Close();
  };
  UVPP_GO(env.loop(), untrusted_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return untrusted->done.load() == 1; }, 15s));
  CHECK_TRUE(untrusted->status.load() < 0);
}

UVPP_TEST(quic, server_shutdown_is_graceful) {
  auto server_out = std::make_shared<Outcome>();
  auto handler = [server_out](std::shared_ptr<Stream> conn) -> Task<void> {
    for (;;) {
      auto chunk = co_await conn->Read();
      if (!chunk) {
        server_out->status.store(chunk.error() == UV_EOF ? 0 : chunk.error());
        break;
      }
      auto w = co_await conn->Write(*chunk);
      if (!w) {
        server_out->status.store(w.error());
        break;
      }
    }
    server_out->done.store(1);
  };
  RunningServer env("uvpp.quic.graceful");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), handler));
  StartServe(env);

  auto client_state = std::make_shared<Outcome>();
  auto client_task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      client_state->status.store(dialed.error());
      client_state->done.store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    auto w = co_await session->Write("ping");
    if (!w) client_state->status.store(w.error());
    auto first = co_await session->Read();
    if (!first) {
      client_state->status.store(first.error());
    } else {
      client_state->text.append(first->data(), first->size());
      // Stay on the stream until the server's Shutdown sends its FIN.
      auto eof = co_await session->Read();
      if (eof || eof.error() != UV_EOF) client_state->status.store(eof ? UV_EIO : eof.error());
    }
    if (client_state->status.load() < 0) client_state->status.store(0);
    session->Close();
    client_state->done.store(1);
  };
  UVPP_GO(env.loop(), client_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_state->text.size() == 4; }, 15s));
  CHECK_EQ(ConnectionCount(*env.thread, env.server), std::size_t{1});

  auto report = std::make_shared<StopReport>();
  auto finished = std::make_shared<std::atomic<int>>(0);
  auto shutdown_task = [&]() -> Task<void> {
    auto result = co_await env.server->Shutdown();
    if (result) *report = *result;
    finished->store(1);
  };
  UVPP_GO(env.loop(), shutdown_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return finished->load() == 1; }, 15s));
  CHECK_EQ(report->sessions, std::size_t{1});
  CHECK_EQ(report->forced, std::size_t{0});
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server_out->done.load() == 1 && client_state->done.load() == 1; }, 10s));
  CHECK_EQ(server_out->status.load(), 0);
  CHECK_EQ(client_state->status.load(), 0);
  CHECK_EQ(client_state->text, std::string("ping"));
  CHECK_TRUE(!env.server->serving());
}

UVPP_TEST(quic, server_shutdown_forces_a_stuck_handler) {
  auto release = std::make_shared<std::atomic<bool>>(false);
  auto handler_done = std::make_shared<std::atomic<int>>(0);
  auto handler = [release, handler_done](std::shared_ptr<Stream> conn) -> Task<void> {
    (void)conn;
    while (!release->load()) co_await uvpp::SleepFor(10ms);
    handler_done->store(1);
  };
  RunningServer env("uvpp.quic.forced");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), handler));

  auto client_state = std::make_shared<Outcome>();
  auto client_task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      client_state->status.store(dialed.error());
      client_state->done.store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    client_state->status.store(0);
    auto chunk = co_await session->Read();
    client_state->status.store(chunk ? 0 : chunk.error());
    session->Close();
    client_state->done.store(1);
  };
  UVPP_GO(env.loop(), client_task());
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() {
        return ConnectionCount(*env.thread, env.server) == 1 &&
               SessionCount(*env.thread, env.server) == 1 && client_state->status.load() == 0;
      },
      15s));

  auto report = std::make_shared<StopReport>();
  auto finished = std::make_shared<std::atomic<int>>(0);
  auto shutdown_task = [&]() -> Task<void> {
    auto result = co_await env.server->Shutdown();
    if (result) *report = *result;
    finished->store(1);
  };
  UVPP_GO(env.loop(), shutdown_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return finished->load() == 1; }, 10s));
  CHECK_EQ(report->sessions, std::size_t{1});
  CHECK_EQ(report->forced, std::size_t{1});

  // The handler is stuck on purpose; once released it finds nothing to serve.
  release->store(true);
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return handler_done->load() == 1 && client_state->done.load() == 1; }, 10s));
  CHECK_TRUE(client_state->status.load() < 0);  // aborted: EOF or ECONNRESET
}

UVPP_TEST(quic, second_concurrent_read_is_ebusy) {
  auto server_out = std::make_shared<Outcome>();
  RunningServer env("uvpp.quic.ebusy");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(),
                       [server_out](std::shared_ptr<Stream> conn) -> Task<void> {
                         auto chunk = co_await conn->Read();
                         (void)chunk;
                         server_out->done.store(1);
                       }));

  auto first_status = std::make_shared<std::atomic<int>>(-1);
  auto second_status = std::make_shared<std::atomic<int>>(-1);
  auto done = std::make_shared<std::atomic<int>>(0);
  auto session_slot = std::make_shared<std::shared_ptr<quic::Session>>();
  auto reader_task = [session_slot, first_status]() -> Task<void> {
    auto chunk = co_await (*session_slot)->Read();
    first_status->store(chunk ? 0 : chunk.error());
  };
  auto task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      second_status->store(dialed.error());
      done->store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    *session_slot = session;
    UVPP_GO(env.loop(), reader_task());
    co_await uvpp::SleepFor(50ms);  // the first reader is parked now
    auto second = co_await session->Read();
    second_status->store(second ? 0 : second.error());
    session->Close();  // releases the parked reader with UV_EOF
    done->store(1);
  };
  UVPP_GO(env.loop(), task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done->load() == 1; }, 15s));
  CHECK_EQ(second_status->load(), UV_EBUSY);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first_status->load() != -1; }, 10s));
  CHECK_EQ(first_status->load(), UV_EOF);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server_out->done.load() == 1; }, 10s));
}

UVPP_TEST(quic, peer_abort_surfaces_as_econnreset) {
  auto server_done = std::make_shared<std::atomic<int>>(0);
  auto handler = [server_done](std::shared_ptr<Stream> conn) -> Task<void> {
    auto chunk = co_await conn->Read();
    if (chunk) {
      auto w = co_await conn->Write("part");
      (void)w;
      // Let the data reach the peer before the RESET: Close() aborts whatever
      // the stream still has queued.
      auto drained = co_await conn->Drain(0);
      (void)drained;
      co_await uvpp::SleepFor(50ms);
    }
    conn->Close();  // hard abort, no Shutdown: the peer sees RESET_STREAM
    server_done->store(1);
  };
  RunningServer env("uvpp.quic.abort");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), handler));

  auto status = std::make_shared<std::atomic<int>>(-1);
  auto text = std::make_shared<uvpp_test::Text>();
  auto done = std::make_shared<std::atomic<int>>(0);
  auto task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      status->store(dialed.error());
      done->store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    auto w = co_await session->Write("go");
    (void)w;
    for (;;) {
      auto chunk = co_await session->Read();
      if (!chunk) {
        status->store(chunk.error());
        break;
      }
      text->append(chunk->data(), chunk->size());
    }
    session->Close();
    done->store(1);
  };
  UVPP_GO(env.loop(), task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done->load() == 1; }, 15s));
  CHECK_EQ(status->load(), UV_ECONNRESET);
  CHECK_EQ(text->str(), std::string("part"));
  CHECK_EQ(server_done->load(), 1);
}

UVPP_TEST(quic, connection_cap_refuses_extra_stream) {
  auto release = std::make_shared<std::atomic<bool>>(false);
  auto handler_started = std::make_shared<std::atomic<int>>(0);
  auto handler = [release, handler_started](std::shared_ptr<Stream> conn) -> Task<void> {
    handler_started->fetch_add(1);
    // Hold the only slot until released.
    while (!release->load()) {
      auto chunk = co_await conn->Read();
      if (!chunk) break;
    }
  };
  quic::ServerOptions server_options = ServerOpts();
  server_options.max_connections = 1;
  RunningServer env("uvpp.quic.cap");
  CHECK_TRUE(env.Start(server_options, ClientOpts(), handler));

  auto first_ready = std::make_shared<std::atomic<int>>(0);
  auto first_session = std::make_shared<std::shared_ptr<quic::Session>>();
  auto first_task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      first_ready->store(dialed.error());
      co_return;
    }
    *first_session = *dialed;
    first_ready->store(1);
  };
  UVPP_GO(env.loop(), first_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first_ready->load() == 1; }, 15s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return handler_started->load() == 1; }, 10s));

  auto second_status = std::make_shared<std::atomic<int>>(-1);
  auto second_ready = std::make_shared<std::atomic<int>>(0);
  auto second_task = [&]() -> Task<void> {
    auto created = quic::Client::Create(env.loop(), ClientOpts());
    if (!created) {
      second_status->store(created.error());
      second_ready->store(1);
      co_return;
    }
    auto dialed = co_await (*created)->DialEndpoint(env.endpoint());
    if (!dialed) {
      second_status->store(dialed.error());
      second_ready->store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    auto chunk = co_await session->Read();
    second_status->store(chunk ? 0 : chunk.error());
    session->Close();
    second_ready->store(1);
  };
  UVPP_GO(env.loop(), second_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second_ready->load() == 1; }, 15s));
  CHECK_TRUE(second_status->load() < 0);  // refused: RESET or EOF, not data
  CHECK_EQ(handler_started->load(), 1);

  release->store(true);
  (void)env.thread->RunInLoopSync([&]() {
    if (*first_session) (*first_session)->Close();
  });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return ConnectionCount(*env.thread, env.server) == 0; }, 10s));
}

UVPP_TEST(quic, close_from_another_thread_is_safe) {
  auto server_out = std::make_shared<Outcome>();
  auto handler = [server_out](std::shared_ptr<Stream> conn) -> Task<void> {
    auto chunk = co_await conn->Read();
    server_out->status.store(chunk ? 0 : chunk.error());
    server_out->done.store(1);
  };
  RunningServer env("uvpp.quic.threadclose");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), handler));

  auto session_ready = std::make_shared<std::atomic<int>>(0);
  auto read_status = std::make_shared<std::atomic<int>>(-1);
  auto closed_wait = std::make_shared<std::atomic<int>>(0);
  auto session_slot = std::make_shared<std::shared_ptr<quic::Session>>();
  auto reader_task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      session_ready->store(dialed.error());
      co_return;
    }
    *session_slot = *dialed;
    session_ready->store(1);
    auto chunk = co_await (*session_slot)->Read();
    read_status->store(chunk ? 0 : chunk.error());
  };
  UVPP_GO(env.loop(), reader_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return session_ready->load() == 1; }, 15s));
  std::this_thread::sleep_for(50ms);  // the reader is parked on the loop

  std::thread closer([session = *session_slot]() {
    session->Close();
    session->Close();  // idempotent
  });
  closer.join();

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return read_status->load() != -1; }, 10s));
  CHECK_EQ(read_status->load(), UV_EOF);
  auto wait_task = [&]() -> Task<void> {
    auto waited = co_await (*session_slot)->WaitClosed();
    closed_wait->store(waited ? 1 : waited.error());
    (*session_slot)->Close();
  };
  UVPP_GO(env.loop(), wait_task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed_wait->load() != 0; }, 10s));
  CHECK_EQ(closed_wait->load(), 1);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server_out->done.load() == 1; }, 10s));
}

UVPP_TEST(quic, write_after_shutdown_and_close) {
  auto server_out = std::make_shared<Outcome>();
  RunningServer env("uvpp.quic.shutdown-write");
  CHECK_TRUE(env.Start(ServerOpts(), ClientOpts(), EchoInto(server_out)));

  auto w_after_shutdown = std::make_shared<std::atomic<int>>(0);
  auto read_after_close = std::make_shared<std::atomic<int>>(-1);
  auto open_after_close = std::make_shared<std::atomic<bool>>(true);
  auto w_after_close = std::make_shared<std::atomic<int>>(0);
  auto wait_ok = std::make_shared<std::atomic<int>>(-1);
  auto done = std::make_shared<std::atomic<int>>(0);
  auto task = [&]() -> Task<void> {
    auto dialed = co_await env.client->DialEndpoint(env.endpoint());
    if (!dialed) {
      wait_ok->store(dialed.error());
      done->store(1);
      co_return;
    }
    std::shared_ptr<quic::Session> session = *dialed;
    auto shut = co_await session->Shutdown();
    if (!shut) wait_ok->store(shut.error());
    auto w1 = co_await session->Write("late");
    w_after_shutdown->store(w1 ? 0 : w1.error());
    session->Close();
    auto eof = co_await session->Read();
    read_after_close->store(eof ? 0 : eof.error());
    open_after_close->store(session->IsOpen());
    auto w2 = co_await session->Write("later");
    w_after_close->store(w2 ? 0 : w2.error());
    auto waited = co_await session->WaitClosed();
    if (waited) wait_ok->store(0);
    else if (wait_ok->load() == -1) wait_ok->store(waited.error());
    // A second Shutdown after Close must refuse, not crash.
    auto shut2 = co_await session->Shutdown();
    if (shut2) wait_ok->store(UV_EIO);
    done->store(1);
  };
  UVPP_GO(env.loop(), task());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done->load() == 1; }, 15s));
  // UV_EPIPE normally; UV_EBADF if the peer's FIN had already completed the
  // stream shutdown between Shutdown() returning and this Write.
  CHECK_TRUE(w_after_shutdown->load() == UV_EPIPE || w_after_shutdown->load() == UV_EBADF);
  CHECK_EQ(read_after_close->load(), UV_EOF);
  CHECK_TRUE(!open_after_close->load());
  CHECK_TRUE(w_after_close->load() == UV_EBADF || w_after_close->load() == UV_EPIPE);
  CHECK_EQ(wait_ok->load(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server_out->done.load() == 1; }, 10s));
  CHECK_EQ(server_out->status.load(), 0);
}

UVPP_TEST(quic, argument_validation) {
  LoopThread thread("uvpp.quic.args");
  CHECK_EQ(thread.Start(), 0);
  auto bad_alpn_rc = std::make_shared<std::atomic<int>>(0);
  auto no_cert_rc = std::make_shared<std::atomic<int>>(0);
  auto missing_rc = std::make_shared<std::atomic<int>>(0);
  auto client_slot = std::make_shared<std::shared_ptr<quic::Client>>();
  auto dial_status = std::make_shared<std::atomic<int>>(-1);
  auto dial_done = std::make_shared<std::atomic<int>>(0);

  (void)thread.RunInLoopSync([&]() {
    // Empty ALPN cannot build a configuration.
    quic::Options bad_alpn;
    bad_alpn.alpn.clear();
    auto c1 = quic::Client::Create(thread.loop(), bad_alpn);
    bad_alpn_rc->store(c1 ? 0 : c1.error());

    // Server needs a certificate and key file.
    quic::ServerOptions no_cert;
    no_cert.quic.alpn = "uvpp/test";
    auto s1 = quic::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), nullptr, no_cert);
    no_cert_rc->store(s1 ? 0 : s1.error());

    // A certificate that does not exist fails credential loading.
    quic::ServerOptions missing;
    missing.quic.alpn = "uvpp/test";
    missing.quic.cert_file = "/nonexistent/uvpp-cert.pem";
    missing.quic.key_file = "/nonexistent/uvpp-key.pem";
    auto s2 = quic::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), nullptr, missing);
    missing_rc->store(s2 ? 0 : s2.error());

    auto created = quic::Client::Create(thread.loop(), ClientOpts());
    if (created) *client_slot = *created;

    // An empty endpoint is rejected before any msquic call.
    if (*client_slot) {
      auto task = [client_slot, dial_status, dial_done]() -> Task<void> {
        auto r = co_await (*client_slot)->DialEndpoint(Endpoint{});
        dial_status->store(r ? 0 : r.error());
        dial_done->store(1);
      };
      UVPP_GO(thread.loop(), task());
    } else {
      dial_done->store(1);
    }
  });
  CHECK_EQ(bad_alpn_rc->load(), UV_EINVAL);
  CHECK_EQ(no_cert_rc->load(), UV_EINVAL);
  CHECK_TRUE(missing_rc->load() < 0);
  CHECK_TRUE(*client_slot != nullptr);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return dial_done->load() == 1; }, 5s));
  CHECK_EQ(dial_status->load(), UV_EINVAL);

  (void)thread.RunInLoopSync([&]() { client_slot->reset(); });
  thread.Stop();
  thread.Join();
}

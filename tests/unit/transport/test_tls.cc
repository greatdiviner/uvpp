// Tests for the TLS transport: handshake, ALPN, verification, bulk transfer.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::ByteBufferPool;
using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::SessionSet;
using uvpp::Stream;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpListener;
using uvpp::TcpStream;
using uvpp::TlsContext;
using uvpp::TlsOptions;
using uvpp::TlsRole;
using uvpp::TlsStream;

// A throwaway self-signed certificate for CN=localhost (SAN: DNS:localhost,
// 127.0.0.1, ::1), valid far into the future. Embedded instead of generated at
// test time so the suite stays hermetic: no clock, no key generation, no files.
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

std::shared_ptr<TlsContext> MakeServerContext(std::vector<std::string> alpn = {}) {
  TlsOptions options;
  options.role = TlsRole::kServer;
  options.alpn_protocols = std::move(alpn);
  int error = 0;
  auto context = TlsContext::Create(std::move(options), &error);
  if (context == nullptr) return nullptr;
  if (context->UseCertificatePem(kCertificatePem, kPrivateKeyPem) < 0) return nullptr;
  return context;
}

std::shared_ptr<TlsContext> MakeClientContext(bool verify, std::string server_name,
                                              bool trust_certificate,
                                              std::vector<std::string> alpn = {}) {
  TlsOptions options;
  options.role = TlsRole::kClient;
  options.verify_peer = verify;
  options.server_name = std::move(server_name);
  options.alpn_protocols = std::move(alpn);
  int error = 0;
  auto context = TlsContext::Create(std::move(options), &error);
  if (context == nullptr) return nullptr;
  if (trust_certificate && context->AddTrustedCertificatePem(kCertificatePem) < 1) return nullptr;
  return context;
}

Task<std::shared_ptr<TcpStream>> ConnectRaw(Endpoint target) {
  int error = 0;
  auto socket = Tcp::Create(Loop::Current(), &error);
  if (!socket) co_return nullptr;
  auto stream = TcpStream::Create(socket);
  auto connected = co_await uvpp::ConnectTo(socket.get(), target);
  if (!connected) co_return nullptr;
  co_return stream;
}

using TlsBody = std::function<Task<void>(std::shared_ptr<TlsStream>)>;

/// Wraps a plain `Stream` handler into a TLS one, the way a service advertises
/// "TLS on this listener" without touching `Serve`.
std::function<Task<void>(std::shared_ptr<Stream>)> TlsHandler(std::shared_ptr<TlsContext> context,
                                                              TlsBody body) {
  return [context = std::move(context),
          body = std::move(body)](std::shared_ptr<Stream> raw) -> Task<void> {
    int error = 0;
    auto tls = TlsStream::Create(std::move(raw), context, &error);
    if (tls == nullptr) co_return;
    co_await body(std::move(tls));
  };
}

struct ServerRig {
  std::shared_ptr<TcpListener> listener;
  unsigned short port = 0;
};

bool StartServer(LoopThread& thread, SessionSet& sessions,
                 std::function<Task<void>(std::shared_ptr<Stream>)> handler, ServerRig* rig) {
  return thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!created) return;
    rig->listener = *created;
    rig->port = rig->listener->handle()->Local().port();
    UVPP_GO(thread.loop(), uvpp::Serve(rig->listener, sessions, std::move(handler)));
  });
}

struct ServerOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string alpn;
  std::string received;
};

struct ClientOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string alpn;
  std::string reply;
};

/// Handshake, echo one line, half close. The shape every echo test needs.
Task<void> EchoServer(std::shared_ptr<TlsStream> tls, ServerOutcome* out) {
  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    out->status.store(handshake.error());
    out->done.store(1);
    co_return;
  }
  out->alpn = tls->AlpnProtocol();
  auto line = co_await tls->ReadUntil("\n");
  if (!line) {
    out->status.store(line.error());
    out->done.store(1);
    co_return;
  }
  out->received = *line;
  auto written = co_await tls->Write(*line);
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }
  (void)co_await tls->Shutdown();
  out->status.store(0);
  out->done.store(1);
}

Task<void> ExchangeClient(unsigned short port, std::shared_ptr<TlsContext> context, std::string request,
                          ClientOutcome* out) {
  auto raw = co_await ConnectRaw(Endpoint::LoopbackIpv4(port));
  if (raw == nullptr) {
    out->status.store(UV_ECONNREFUSED);
    out->done.store(1);
    co_return;
  }
  UVPP_DEFER(raw->Close());

  int error = 0;
  auto tls = TlsStream::Create(raw, context, &error);
  if (tls == nullptr) {
    out->status.store(error != 0 ? error : UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    out->status.store(handshake.error());
    out->done.store(1);
    co_return;
  }
  out->alpn = tls->AlpnProtocol();

  auto written = co_await tls->Write(request);
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }
  auto reply = co_await tls->ReadUntil("\n");
  if (!reply) {
    out->status.store(reply.error());
    out->done.store(1);
    co_return;
  }
  out->reply = *reply;
  (void)co_await tls->Shutdown();
  out->status.store(0);
  out->done.store(1);
}

Task<void> HandshakeOnlyClient(unsigned short port, std::shared_ptr<TlsContext> context,
                               ClientOutcome* out) {
  auto raw = co_await ConnectRaw(Endpoint::LoopbackIpv4(port));
  if (raw == nullptr) {
    out->status.store(UV_ECONNREFUSED);
    out->done.store(1);
    co_return;
  }
  UVPP_DEFER(raw->Close());

  int error = 0;
  auto tls = TlsStream::Create(raw, context, &error);
  if (tls == nullptr) {
    out->status.store(error != 0 ? error : UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  auto handshake = co_await tls->Handshake();
  out->status.store(handshake ? 0 : handshake.error());
  out->alpn = tls->AlpnProtocol();
  out->done.store(1);
}

/// A peer that accepts the TCP connection and then says nothing: a TLS client
/// must give up on its own deadline instead of waiting for a handshake reply.
Task<void> SilentPeer(std::shared_ptr<Stream> stream) {
  UVPP_DEFER(stream->Close());
  co_await uvpp::SleepFor(3000ms);
}

/// Handshake against a silent peer with a deadline attached.
Task<void> DeadlinedHandshakeClient(unsigned short port, std::shared_ptr<TlsContext> context,
                                    std::chrono::milliseconds budget, ClientOutcome* out,
                                    std::chrono::milliseconds* elapsed) {
  const auto started = std::chrono::steady_clock::now();
  auto raw = co_await ConnectRaw(Endpoint::LoopbackIpv4(port));
  if (raw == nullptr) {
    out->status.store(UV_ECONNREFUSED);
    out->done.store(1);
    co_return;
  }
  UVPP_DEFER(raw->Close());

  int error = 0;
  auto tls = TlsStream::Create(raw, context, &error);
  if (tls == nullptr) {
    out->status.store(error != 0 ? error : UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  uvpp::Deadline deadline(Loop::Current(), budget);
  auto handshake = co_await tls->Handshake(deadline.Token());
  *elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  out->status.store(handshake ? 0 : handshake.error());
  out->done.store(1);
}

struct BulkOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string echoed;
};

/// Sends |payload| through `WriteV` in four uneven segments, then reads the echo
/// back with `ReadExactly` - the partial-write and partial-read paths in one go.
///
/// A named function, not a lambda: a coroutine lambda that is invoked as a
/// temporary stores `this` in its frame and is destroyed before the frame runs.
Task<void> BulkClient(unsigned short port, std::shared_ptr<TlsContext> context,
                      const std::string* payload, BulkOutcome* out) {
  const std::size_t total = payload->size();
  auto raw = co_await ConnectRaw(Endpoint::LoopbackIpv4(port));
  if (raw == nullptr) {
    out->status.store(UV_ECONNREFUSED);
    out->done.store(1);
    co_return;
  }
  UVPP_DEFER(raw->Close());

  int error = 0;
  auto tls = TlsStream::Create(raw, context, &error);
  if (tls == nullptr) {
    out->status.store(error != 0 ? error : UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    out->status.store(handshake.error());
    out->done.store(1);
    co_return;
  }

  const std::size_t cut1 = total / 7;
  const std::size_t cut2 = total / 3;
  const std::size_t cut3 = total / 2;
  const std::string_view parts[4] = {
      std::string_view(payload->data(), cut1),
      std::string_view(payload->data() + cut1, cut2 - cut1),
      std::string_view(payload->data() + cut2, cut3 - cut2),
      std::string_view(payload->data() + cut3, total - cut3),
  };
  auto written = co_await tls->WriteV(parts);
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }

  auto echoed = co_await tls->ReadExactly(total);
  if (!echoed) {
    out->status.store(echoed.error());
    out->done.store(1);
    co_return;
  }
  out->echoed = std::move(*echoed);
  out->status.store(0);
  out->done.store(1);
}

struct SharedOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::string reply;
};

/// `WriteShared` on a pooled buffer, plus the slice range check.
Task<void> SharedClient(unsigned short port, std::shared_ptr<TlsContext> context, SharedOutcome* out) {
  auto raw = co_await ConnectRaw(Endpoint::LoopbackIpv4(port));
  if (raw == nullptr) {
    out->status.store(UV_ECONNREFUSED);
    out->done.store(1);
    co_return;
  }
  UVPP_DEFER(raw->Close());

  int error = 0;
  auto tls = TlsStream::Create(raw, context, &error);
  if (tls == nullptr) {
    out->status.store(error != 0 ? error : UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    out->status.store(handshake.error());
    out->done.store(1);
    co_return;
  }

  auto buffer = ByteBufferPool::Default()->Acquire(64);
  buffer->Append("pooled tls\n");
  auto written = co_await tls->WriteShared(buffer);
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }

  // A slice that does not lie inside the buffer is a programming error, not a
  // partial write: it has to be refused before any byte goes out.
  const std::string foreign = "way too long for this buffer\n";
  auto bad = co_await tls->WriteShared(buffer, foreign);
  if (bad) {
    out->status.store(UV_EINVAL);
    out->done.store(1);
    co_return;
  }

  auto reply = co_await tls->ReadUntil("\n");
  if (!reply) {
    out->status.store(reply.error());
    out->done.store(1);
    co_return;
  }
  out->reply = *reply;
  out->status.store(0);
  out->done.store(1);
}

/// Handshake, swallow the connection, report the handshake outcome.
Task<void> SinkServer(std::shared_ptr<TlsStream> tls, ServerOutcome* out) {
  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    out->status.store(handshake.error());
    out->done.store(1);
    co_return;
  }
  out->alpn = tls->AlpnProtocol();
  // Read until the peer goes away, which also lets a rejected peer fail here.
  for (;;) {
    auto chunk = co_await tls->Read();
    if (!chunk) break;
  }
  out->status.store(0);
  out->done.store(1);
}

}  // namespace

UVPP_TEST(tls, handshake_then_echo_over_a_plain_tcp_stream) {
  LoopThread thread("uvpp.tls.echo");
  CHECK_EQ(thread.Start(), 0);

  auto server_context = MakeServerContext();
  CHECK_TRUE(server_context != nullptr);

  ServerOutcome server;
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [&server](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      return EchoServer(std::move(tls), &server);
                                    }),
                         &rig));

  auto client_context = MakeClientContext(false, "localhost", false);
  CHECK_TRUE(client_context != nullptr);

  ClientOutcome client;
  UVPP_GO(thread.loop(), ExchangeClient(rig.port, client_context, "hello tls\n", &client));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), 0);
  CHECK_EQ(client.reply, std::string("hello tls\n"));
  CHECK_TRUE(client.alpn.empty());  // nothing offered, nothing negotiated

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server.done.load() == 1; }, 10s));
  CHECK_EQ(server.status.load(), 0);
  CHECK_EQ(server.received, std::string("hello tls\n"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, alpn_settles_on_the_server_preference) {
  LoopThread thread("uvpp.tls.alpn");
  CHECK_EQ(thread.Start(), 0);

  auto server_context = MakeServerContext({"http/1.1", "h2"});
  CHECK_TRUE(server_context != nullptr);

  ServerOutcome server;
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [&server](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      return SinkServer(std::move(tls), &server);
                                    }),
                         &rig));

  auto client_context = MakeClientContext(false, "localhost", false, {"h2", "http/1.1"});
  CHECK_TRUE(client_context != nullptr);

  ClientOutcome client;
  UVPP_GO(thread.loop(), HandshakeOnlyClient(rig.port, client_context, &client));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), 0);
  // The client prefers h2, the server prefers http/1.1: the server decides.
  CHECK_EQ(client.alpn, std::string("http/1.1"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, a_trusted_certificate_with_matching_host_verifies) {
  LoopThread thread("uvpp.tls.verify");
  CHECK_EQ(thread.Start(), 0);

  auto server_context = MakeServerContext();
  CHECK_TRUE(server_context != nullptr);

  ServerOutcome server;
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [&server](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      return EchoServer(std::move(tls), &server);
                                    }),
                         &rig));

  auto client_context = MakeClientContext(true, "localhost", true);
  CHECK_TRUE(client_context != nullptr);

  ClientOutcome client;
  UVPP_GO(thread.loop(), ExchangeClient(rig.port, client_context, "verified\n", &client));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), 0);
  CHECK_EQ(client.reply, std::string("verified\n"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, an_untrusted_certificate_is_rejected) {
  LoopThread thread("uvpp.tls.untrusted");
  CHECK_EQ(thread.Start(), 0);

  auto server_context = MakeServerContext();
  CHECK_TRUE(server_context != nullptr);

  ServerOutcome server;
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [&server](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      return SinkServer(std::move(tls), &server);
                                    }),
                         &rig));

  // verify_peer on, nothing trusted: the only possible outcome is a failure.
  auto client_context = MakeClientContext(true, "localhost", false);
  CHECK_TRUE(client_context != nullptr);

  ClientOutcome client;
  UVPP_GO(thread.loop(), HandshakeOnlyClient(rig.port, client_context, &client));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_TRUE(client.status.load() != 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, a_hostname_mismatch_is_rejected) {
  LoopThread thread("uvpp.tls.hostname");
  CHECK_EQ(thread.Start(), 0);

  auto server_context = MakeServerContext();
  CHECK_TRUE(server_context != nullptr);

  ServerOutcome server;
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [&server](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      return SinkServer(std::move(tls), &server);
                                    }),
                         &rig));

  // The certificate is trusted but only valid for `localhost`.
  auto client_context = MakeClientContext(true, "wrong.example", true);
  CHECK_TRUE(client_context != nullptr);

  ClientOutcome client;
  UVPP_GO(thread.loop(), HandshakeOnlyClient(rig.port, client_context, &client));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), static_cast<int>(UV_EPROTO));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, a_large_payload_survives_partial_writes_and_reads) {
  constexpr std::size_t kTotal = 1024 * 1024;

  LoopThread thread("uvpp.tls.bulk");
  CHECK_EQ(thread.Start(), 0);

  auto server_context = MakeServerContext();
  CHECK_TRUE(server_context != nullptr);

  ServerOutcome server;
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [&server](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      auto handshake = co_await tls->Handshake();
                                      if (!handshake) {
                                        server.status.store(handshake.error());
                                        server.done.store(1);
                                        co_return;
                                      }
                                      auto body = co_await tls->ReadExactly(kTotal);
                                      if (!body) {
                                        server.status.store(body.error());
                                        server.done.store(1);
                                        co_return;
                                      }
                                      server.received = *body;
                                      // Echo it back in two halves through WriteV, so
                                      // the coalescing path is the one under test.
                                      const std::string_view part1(server.received.data(), kTotal / 2);
                                      const std::string_view part2(server.received.data() + kTotal / 2,
                                                                   kTotal - kTotal / 2);
                                      const std::string_view parts[2] = {part1, part2};
                                      auto written = co_await tls->WriteV(parts);
                                      if (!written) {
                                        server.status.store(written.error());
                                        server.done.store(1);
                                        co_return;
                                      }
                                      server.status.store(0);
                                      server.done.store(1);
                                    }),
                         &rig));

  auto client_context = MakeClientContext(false, "localhost", false);
  CHECK_TRUE(client_context != nullptr);

  std::string payload(kTotal, '\0');
  for (std::size_t i = 0; i < kTotal; ++i) {
    payload[i] = static_cast<char>('a' + (i % 26));
  }

  BulkOutcome bulk;
  UVPP_GO(thread.loop(), BulkClient(rig.port, client_context, &payload, &bulk));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return bulk.done.load() == 1; }, 20s));
  CHECK_EQ(bulk.status.load(), 0);
  CHECK_EQ(bulk.echoed.size(), kTotal);
  CHECK_TRUE(bulk.echoed == payload);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server.done.load() == 1; }, 20s));
  CHECK_EQ(server.status.load(), 0);
  CHECK_EQ(server.received.size(), kTotal);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, write_shared_sends_a_pooled_buffer) {
  LoopThread thread("uvpp.tls.shared");
  CHECK_EQ(thread.Start(), 0);

  auto server_context = MakeServerContext();
  CHECK_TRUE(server_context != nullptr);

  ServerOutcome server;
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [&server](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      return EchoServer(std::move(tls), &server);
                                    }),
                         &rig));

  auto client_context = MakeClientContext(false, "localhost", false);
  CHECK_TRUE(client_context != nullptr);

  SharedOutcome shared;
  UVPP_GO(thread.loop(), SharedClient(rig.port, client_context, &shared));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return shared.done.load() == 1; }, 10s));
  CHECK_EQ(shared.status.load(), 0);
  CHECK_EQ(shared.reply, std::string("pooled tls\n"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, a_deadline_cancels_a_stalled_handshake) {
  LoopThread thread("uvpp.tls.deadline");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions, [](std::shared_ptr<Stream> stream) -> Task<void> {
    return SilentPeer(std::move(stream));
  }, &rig));

  auto client_context = MakeClientContext(false, "localhost", false);
  CHECK_TRUE(client_context != nullptr);

  ClientOutcome client;
  std::chrono::milliseconds elapsed{0};
  UVPP_GO(thread.loop(), DeadlinedHandshakeClient(rig.port, client_context, 200ms, &client, &elapsed));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), static_cast<int>(UV_ECANCELED));
  // The deadline has to fire, not be hit by some later timeout.
  CHECK_TRUE(elapsed < 2000ms);

  thread.Stop();
  thread.Join();
}

// Second throwaway certificate for SNI tests (CN=sni.test, SAN sni.test and
// *.wild.test), generated with the same long validity window.
constexpr char kSniCertificatePem[] = R"(-----BEGIN CERTIFICATE-----
MIIBoDCCAUWgAwIBAgIUGGV0lWDvRxcZwXAmJwXj/AWbUbEwCgYIKoZIzj0EAwIw
EzERMA8GA1UEAwwIc25pLnRlc3QwIBcNMjYxMjIzMTMzNDAzWhgPMjEyNjExMjkx
MzM0MDNaMBMxETAPBgNVBAMMCHNuaS50ZXN0MFkwEwYHKoZIzj0CAQYIKoZIzj0D
AQcDQgAEK63slBrW5By9UlI+d+FE7IvGs2H7ilb2AFRD4fz6LBjxyP3ALzTqhbQU
/U/2QUkP6pcqyf43i1Ony46rnKCcmaN1MHMwHQYDVR0OBBYEFPZztQiF6HnJi03e
v+zYQK4vbY7dMB8GA1UdIwQYMBaAFPZztQiF6HnJi03ev+zYQK4vbY7dMA8GA1Ud
EwEB/wQFMAMBAf8wIAYDVR0RBBkwF4IIc25pLnRlc3SCCyoud2lsZC50ZXN0MAoG
CCqGSM49BAMCA0kAMEYCIQCJfQyWFCNXjJqe++WtuZG6+ZBqG2qCX7RNXRwIzsZb
ZgIhAII6rAEEs02MhvSxO44K6cy43PFhhAZplXEWzCHdNdRQ
-----END CERTIFICATE-----
)";
constexpr char kSniPrivateKeyPem[] = R"(-----BEGIN EC PRIVATE KEY-----
MHcCAQEEILCifetZAISELmBbKld8LtvRvxfNNd/7fBzUP8FrWzV7oAoGCCqGSM49
AwEHoUQDQgAEK63slBrW5By9UlI+d+FE7IvGs2H7ilb2AFRD4fz6LBjxyP3ALzTq
hbQU/U/2QUkP6pcqyf43i1Ony46rnKCcmQ==
-----END EC PRIVATE KEY-----
)";

/// Echo server that keeps the TLS session alive for exactly @p lines lines.
Task<void> MultiLineEchoServer(std::shared_ptr<TlsStream> tls, int lines, ServerOutcome* out) {
  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    out->status.store(handshake.error());
    out->done.store(1);
    co_return;
  }
  for (int i = 0; i < lines; ++i) {
    auto line = co_await tls->ReadUntil("\n");
    if (!line) {
      out->status.store(line.error());
      out->done.store(1);
      co_return;
    }
    out->received += *line;
    auto written = co_await tls->Write(*line);
    if (!written) {
      out->status.store(written.error());
      out->done.store(1);
      co_return;
    }
  }
  (void)co_await tls->Shutdown();
  out->status.store(0);
  out->done.store(1);
}

/// Sends one line, waits until @p gate is set, then sends a second line; proves
/// an established session keeps working after the server swaps its context.
Task<void> TwoPhaseClient(unsigned short port, std::shared_ptr<TlsContext> context,
                          std::atomic<int>* first_echo, std::atomic<int>* gate, ClientOutcome* out,
                          std::string* second_reply) {
  auto raw = co_await ConnectRaw(Endpoint::LoopbackIpv4(port));
  if (raw == nullptr) {
    out->status.store(UV_ECONNREFUSED);
    out->done.store(1);
    co_return;
  }
  UVPP_DEFER(raw->Close());
  int error = 0;
  auto tls = TlsStream::Create(raw, context, &error);
  if (tls == nullptr) {
    out->status.store(error != 0 ? error : UV_EINVAL);
    out->done.store(1);
    co_return;
  }
  auto handshake = co_await tls->Handshake();
  if (!handshake) {
    out->status.store(handshake.error());
    out->done.store(1);
    co_return;
  }
  auto written = co_await tls->Write("first\n");
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }
  auto first = co_await tls->ReadUntil("\n");
  if (!first) {
    out->status.store(first.error());
    out->done.store(1);
    co_return;
  }
  out->reply = *first;
  first_echo->store(1);
  for (int i = 0; i < 100 && gate->load() == 0; ++i) {
    co_await uvpp::SleepFor(10ms);
  }
  written = co_await tls->Write("second\n");
  if (!written) {
    out->status.store(written.error());
    out->done.store(1);
    co_return;
  }
  auto second = co_await tls->ReadUntil("\n");
  if (!second) {
    out->status.store(second.error());
    out->done.store(1);
    co_return;
  }
  *second_reply = *second;
  (void)co_await tls->Shutdown();
  out->status.store(0);
  out->done.store(1);
}

UVPP_TEST(tls, certificate_not_after_and_expiry_warning) {
  auto options = uvpp::TlsOptions{};
  options.role = TlsRole::kServer;
  options.expiry_warning_days = 30;
  auto context = TlsContext::Create(options, nullptr);
  CHECK_TRUE(context != nullptr);
  CHECK_TRUE(context->UseCertificatePem(kCertificatePem, kPrivateKeyPem) >= 0);
  const auto not_after = context->NotAfterUnix();
  CHECK_TRUE(not_after > 4900000000LL);
  CHECK_FALSE(context->ExpiringSoon(not_after - 31 * 86400));
  CHECK_TRUE(context->ExpiresWithin(30, not_after - 10 * 86400));
  CHECK_FALSE(context->ExpiresWithin(30, not_after - 40 * 86400));
  CHECK_TRUE(context->ExpiringSoon(not_after));
  CHECK_TRUE(context->ExpiringSoon(not_after + 1));
  CHECK_FALSE(context->ExpiringSoon(not_after - 31 * 86400));
}

UVPP_TEST(tls, multi_certificate_sni_selection_and_wildcard) {
  LoopThread thread("uvpp.tls.sni");
  CHECK_EQ(thread.Start(), 0);

  auto options = uvpp::TlsOptions{};
  options.role = TlsRole::kServer;
  auto server_context = TlsContext::Create(options, nullptr);
  CHECK_TRUE(server_context != nullptr);
  CHECK_TRUE(server_context->UseCertificatePem(kCertificatePem, kPrivateKeyPem) >= 0);
  CHECK_TRUE(server_context->AddCertificatePem("sni.test", kSniCertificatePem, kSniPrivateKeyPem) >= 0);
  CHECK_TRUE(server_context->AddCertificatePem("*.wild.test", kSniCertificatePem, kSniPrivateKeyPem) >= 0);

  ServerOutcome server;
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [&server](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      return EchoServer(std::move(tls), &server);
                                    }),
                         &rig));

  // Only trusts the SNI certificate: succeeds only if the server picks it.
  auto sni_options = uvpp::TlsOptions{};
  sni_options.role = TlsRole::kClient;
  sni_options.verify_peer = true;
  sni_options.server_name = "sni.test";
  auto sni_ca = TlsContext::Create(sni_options, nullptr);
  CHECK_TRUE(sni_ca != nullptr);
  CHECK_TRUE(sni_ca->AddTrustedCertificatePem(kSniCertificatePem) >= 1);

  ClientOutcome client;
  UVPP_GO(thread.loop(), ExchangeClient(rig.port, sni_ca, "sni\n", &client));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), 0);
  CHECK_EQ(client.reply, std::string("sni\n"));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server.done.load() == 1; }, 10s));
  CHECK_EQ(server.status.load(), 0);

  // A second connection using the wildcard name still selects the SNI cert.
  server.done.store(0);
  server.status.store(-1);
  sni_options.server_name = "a.wild.test";
  auto wild_trust = TlsContext::Create(sni_options, nullptr);
  CHECK_TRUE(wild_trust != nullptr);
  CHECK_TRUE(wild_trust->AddTrustedCertificatePem(kSniCertificatePem) >= 1);
  ClientOutcome wild;
  UVPP_GO(thread.loop(), ExchangeClient(rig.port, wild_trust, "wild\n", &wild));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return wild.done.load() == 1; }, 10s));
  CHECK_EQ(wild.status.load(), 0);
  CHECK_EQ(wild.reply, std::string("wild\n"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, cipher_suite_allowlist_rejects_unknown_and_accepts_known) {
  auto bad = uvpp::TlsOptions{};
  bad.role = TlsRole::kServer;
  bad.cipher_list = {"NOT-A-REAL-CIPHER"};
  CHECK_TRUE(TlsContext::Create(bad, nullptr) == nullptr);
  auto bad13 = uvpp::TlsOptions{};
  bad13.role = TlsRole::kServer;
  bad13.ciphersuites = {"TLS_NOT_A_REAL_SUITE"};
  CHECK_TRUE(TlsContext::Create(bad13, nullptr) == nullptr);
  auto good = uvpp::TlsOptions{};
  good.role = TlsRole::kServer;
  good.cipher_list = {"ECDHE-ECDSA-AES128-GCM-SHA256"};
  good.ciphersuites = {"TLS_AES_128_GCM_SHA256"};
  auto context = TlsContext::Create(good, nullptr);
  CHECK_TRUE(context != nullptr);
  CHECK_TRUE(context->UseCertificatePem(kCertificatePem, kPrivateKeyPem) >= 0);
  CHECK_TRUE(context->SetCipherSuites({"NOT-A-REAL-CIPHER"}, {}) < 0);
  CHECK_TRUE(context->SetCipherSuites({}, {"TLS_NOT_A_REAL_SUITE"}) < 0);
}

UVPP_TEST(tls, rotation_keeps_established_session_working) {
  LoopThread thread("uvpp.tls.rotate");
  CHECK_EQ(thread.Start(), 0);

  auto make_server = [](const char* cert, const char* key) {
    auto options = uvpp::TlsOptions{};
    options.role = TlsRole::kServer;
    auto context = TlsContext::Create(options, nullptr);
    if (context != nullptr) {
      (void)context->UseCertificatePem(cert, key);
    }
    return context;
  };
  auto active = std::make_shared<std::shared_ptr<TlsContext>>(make_server(kCertificatePem, kPrivateKeyPem));
  CHECK_TRUE(*active != nullptr);

  ServerOutcome old_server;
  ServerOutcome new_server;
  auto accepted = std::make_shared<std::atomic<int>>(0);
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions, [&](std::shared_ptr<Stream> stream) -> Task<void> {
    auto context = *active;
    auto tls = TlsStream::Create(std::move(stream), context, nullptr);
    if (accepted->fetch_add(1) == 0) {
      return MultiLineEchoServer(std::move(tls), 2, &old_server);
    }
    return EchoServer(std::move(tls), &new_server);
  }, &rig));

  auto old_client_options = uvpp::TlsOptions{};
  old_client_options.role = TlsRole::kClient;
  old_client_options.verify_peer = false;
  old_client_options.server_name = "localhost";
  auto old_client_context = TlsContext::Create(old_client_options, nullptr);
  CHECK_TRUE(old_client_context != nullptr);

  std::atomic<int> first_echo{0};
  std::atomic<int> gate{0};
  ClientOutcome old_client;
  std::string second_reply;
  UVPP_GO(thread.loop(), TwoPhaseClient(rig.port, old_client_context, &first_echo, &gate, &old_client,
                                        &second_reply));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first_echo.load() == 1; }, 10s));

  // Swap the live context for new connections; the established session already
  // holds the old context and must keep working.
  thread.RunInLoopSync([&]() { *active = make_server(kSniCertificatePem, kSniPrivateKeyPem); });
  CHECK_TRUE(*active != nullptr);
  gate.store(1);

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return old_client.done.load() == 1; }, 10s));
  CHECK_EQ(old_client.status.load(), 0);
  CHECK_EQ(second_reply, std::string("second\n"));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return old_server.done.load() == 1; }, 10s));
  CHECK_EQ(old_server.received, std::string("first\nsecond\n"));

  auto new_client_options = uvpp::TlsOptions{};
  new_client_options.role = TlsRole::kClient;
  new_client_options.verify_peer = true;
  new_client_options.server_name = "sni.test";
  auto new_client_context = TlsContext::Create(new_client_options, nullptr);
  CHECK_TRUE(new_client_context != nullptr);
  CHECK_TRUE(new_client_context->AddTrustedCertificatePem(kSniCertificatePem) >= 1);
  ClientOutcome new_client;
  UVPP_GO(thread.loop(), ExchangeClient(rig.port, new_client_context, "new\n", &new_client));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return new_client.done.load() == 1; }, 10s));
  CHECK_EQ(new_client.status.load(), 0);
  CHECK_EQ(new_client.reply, std::string("new\n"));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(tls, live_context_reload_and_session_timeout) {
  auto context = MakeServerContext();
  CHECK_TRUE(context != nullptr);
  CHECK_TRUE(context->AddCertificatePem("sni.test", kSniCertificatePem, kSniPrivateKeyPem) >= 0);
  const auto not_after = context->NotAfterUnix();
  // Reloading the default certificate on a live context must succeed repeatedly
  // (including replacing a chain that already has intermediates).
  CHECK_EQ(context->UseCertificatePem(kSniCertificatePem, kSniPrivateKeyPem), 0);
  CHECK_EQ(context->UseCertificatePem(kCertificatePem, kPrivateKeyPem), 0);
  CHECK_EQ(context->NotAfterUnix(), not_after);
  CHECK_EQ(context->SetSessionTimeout(2), 0);
  CHECK_EQ(context->options().session_timeout_seconds, 2u);
  TlsOptions defaults;
  CHECK_TRUE(defaults.handshake_timeout == std::chrono::milliseconds(10000));
}

namespace {
Task<void> OverrideNameClient(unsigned short port, std::shared_ptr<TlsContext> context,
                              std::string server_name, std::atomic<int>* status,
                              std::atomic<int>* done) {
  auto raw = co_await ConnectRaw(Endpoint::LoopbackIpv4(port));
  if (raw == nullptr) {
    status->store(-1);
    done->store(1);
    co_return;
  }
  int error = 0;
  auto tls = TlsStream::Create(std::move(raw), std::move(context), &error, std::move(server_name));
  if (tls == nullptr) {
    status->store(error == 0 ? -1 : error);
    done->store(1);
    co_return;
  }
  auto handshake = co_await tls->Handshake();
  status->store(handshake ? 0 : handshake.error());
  tls->Close();
  done->store(1);
}
}  // namespace

UVPP_TEST(tls, per_stream_server_name_override_sets_sni_and_verification) {
  LoopThread thread("uvpp.tls.override");
  CHECK_EQ(thread.Start(), 0);
  auto server_context = MakeServerContext();
  CHECK_TRUE(server_context != nullptr);
  SessionSet sessions;
  ServerRig rig;
  CHECK_TRUE(StartServer(thread, sessions,
                         TlsHandler(server_context,
                                    [](std::shared_ptr<TlsStream> tls) -> Task<void> {
                                      (void)co_await tls->Handshake();
                                      tls->Close();
                                      co_return;
                                    }),
                         &rig));

  TlsOptions client_options;
  client_options.role = TlsRole::kClient;
  client_options.verify_peer = true;  // no context-level server_name: override supplies it
  auto client_context = TlsContext::Create(client_options, nullptr);
  CHECK_TRUE(client_context != nullptr);
  CHECK_TRUE(client_context->AddTrustedCertificatePem(kCertificatePem) >= 1);

  std::atomic<int> ok_status{-99};
  std::atomic<int> ok_done{0};
  UVPP_GO(thread.loop(), OverrideNameClient(rig.port, client_context, "localhost", &ok_status, &ok_done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return ok_done.load() == 1; }, 10s));
  CHECK_EQ(ok_status.load(), 0);

  std::atomic<int> bad_status{0};
  std::atomic<int> bad_done{0};
  UVPP_GO(thread.loop(), OverrideNameClient(rig.port, client_context, "wrong.invalid", &bad_status, &bad_done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return bad_done.load() == 1; }, 10s));
  CHECK_TRUE(bad_status.load() != 0);

  thread.Stop();
  thread.Join();
}

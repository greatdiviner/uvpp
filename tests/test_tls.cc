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

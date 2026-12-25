// v4.12: optional DTLS 1.2 datagram security session (UVPP_DTLS).
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/transport/dtls.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_DTLS) && UVPP_HAS_DTLS

using namespace std::chrono_literals;
using namespace uvpp;
using uvpp_test::Cell;
using uvpp_test::Text;

namespace {

constexpr int kNoResult = 1000000;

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

std::span<const std::uint8_t> Bytes(std::string_view s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                       s.size());
}

std::shared_ptr<DtlsContext> MakePskContext(DtlsRole role, std::vector<std::string> alpn = {},
                                            std::uint32_t timeout_ms = 5000,
                                            std::size_t max_inbound_queue = 64) {
  DtlsOptions options;
  options.role = role;
  options.verify_peer = false;
  options.alpn_protocols = std::move(alpn);
  options.handshake_timeout_ms = timeout_ms;
  options.max_inbound_queue = max_inbound_queue;
  options.psk.identity = "uvpp-device";
  options.psk.key = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  auto created = DtlsContext::Create(std::move(options));
  if (!created.has_value()) return nullptr;
  return *created;
}

std::shared_ptr<DtlsContext> MakeCertServerContext() {
  DtlsOptions options;
  options.role = DtlsRole::kServer;
  options.verify_peer = false;
  auto created = DtlsContext::Create(std::move(options));
  if (!created.has_value()) return nullptr;
  if ((*created)->UseCertificatePem(kCertificatePem, kPrivateKeyPem) < 0) return nullptr;
  return *created;
}

std::shared_ptr<DtlsContext> MakeCertClientContext(bool trust, std::string server_name) {
  DtlsOptions options;
  options.role = DtlsRole::kClient;
  options.verify_peer = true;
  options.server_name = std::move(server_name);
  auto created = DtlsContext::Create(std::move(options));
  if (!created.has_value()) return nullptr;
  if (trust && (*created)->AddTrustedCertificatePem(kCertificatePem) < 1) return nullptr;
  return *created;
}

Task<void> RunHandshake(std::shared_ptr<DtlsSession> session, Cell<int>* status, Text* alpn) {
  auto result = co_await session->Handshake();
  if (result.has_value()) {
    *status = 0;
    const std::string& proto = session->AlpnProtocol();
    alpn->assign(proto.c_str(), proto.size());
  } else {
    *status = result.error();
  }
}

Task<void> RunWrite(std::shared_ptr<DtlsSession> session, std::string data,
                    Cell<int>* status) {
  auto result = co_await session->WriteDatagram(Bytes(data));
  *status = result.has_value() ? 0 : result.error();
}

Task<void> RunRead(std::shared_ptr<DtlsSession> session, Text* payload, Cell<int>* status) {
  auto result = co_await session->ReadDatagram();
  if (result.has_value()) {
    payload->assign(reinterpret_cast<const char*>(result->data()), result->size());
    *status = 0;
  } else {
    *status = result.error();
  }
}

}  // namespace

UVPP_TEST(dtls, context_validation_and_bounds) {
  CHECK(kDtlsEnabled);
  auto bad_mtu = DtlsOptions{};
  bad_mtu.max_datagram_bytes = 255;
  CHECK_EQ(DtlsContext::Create(bad_mtu).error(), UV_EINVAL);
  bad_mtu.max_datagram_bytes = 16385;
  CHECK_EQ(DtlsContext::Create(bad_mtu).error(), UV_EINVAL);

  auto bad_timeout = DtlsOptions{};
  bad_timeout.handshake_timeout_ms = 0;
  CHECK_EQ(DtlsContext::Create(bad_timeout).error(), UV_EINVAL);
  bad_timeout.handshake_timeout_ms = 600001;
  CHECK_EQ(DtlsContext::Create(bad_timeout).error(), UV_EINVAL);

  auto bad_queue = DtlsOptions{};
  bad_queue.max_inbound_queue = 0;
  CHECK_EQ(DtlsContext::Create(bad_queue).error(), UV_EINVAL);

  auto half_psk = DtlsOptions{};
  half_psk.psk.identity = "id-without-key";
  CHECK_EQ(DtlsContext::Create(half_psk).error(), UV_EINVAL);

  auto client_no_name = DtlsOptions{};
  client_no_name.role = DtlsRole::kClient;
  client_no_name.verify_peer = true;
  CHECK_EQ(DtlsContext::Create(client_no_name).error(), UV_EINVAL);

  auto psk_ctx = MakePskContext(DtlsRole::kClient);
  CHECK_TRUE(psk_ctx != nullptr);
  CHECK_TRUE(psk_ctx->has_psk());
  CHECK_TRUE(!psk_ctx->has_certificate());
  CHECK_EQ(psk_ctx->SetCipherList("NOT-A-CIPHER"), UV_EPROTO);
  CHECK_EQ(psk_ctx->SetCipherList(""), 0);

  auto cert_ctx = MakeCertServerContext();
  CHECK_TRUE(cert_ctx != nullptr);
  CHECK_TRUE(cert_ctx->has_certificate());
  CHECK_TRUE(!cert_ctx->has_psk());
  CHECK_EQ(cert_ctx->UseCertificatePem("not a pem", kPrivateKeyPem), UV_EINVAL);
  CHECK_EQ(cert_ctx->AddTrustedCertificatePem(""), UV_EINVAL);

  CHECK_EQ(DtlsSession::Create(nullptr, psk_ctx, [](std::span<const std::uint8_t>) {}).error(),
           UV_EINVAL);
  CHECK_EQ(DtlsSession::Create(nullptr, nullptr, {}).error(), UV_EINVAL);
}

UVPP_TEST(dtls, psk_handshake_datagram_echo_alpn_and_close) {
  LoopThread thread("uvpp.dtls.psk");
  CHECK_EQ(thread.Start(), 0);
  auto client_ctx = MakePskContext(DtlsRole::kClient, {"uvpp-p2p", "other"});
  auto server_ctx = MakePskContext(DtlsRole::kServer, {"uvpp-p2p"});
  CHECK_TRUE(client_ctx != nullptr && server_ctx != nullptr);

  Cell<int> client_hs{kNoResult}, server_hs{kNoResult};
  Cell<int> write_a{kNoResult}, read_b{kNoResult}, write_b{kNoResult}, read_a{kNoResult};
  Cell<int> eof_status{kNoResult}, after_close{kNoResult};
  Text client_alpn, server_alpn, from_a, from_b;
  std::shared_ptr<DtlsSession> client, server;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto c = DtlsSession::Create(thread.loop(), client_ctx,
                                 [&](std::span<const std::uint8_t> d) {
                                   if (server) (void)server->FeedDatagram(d);
                                 });
    CHECK(c.has_value());
    client = *c;
    auto s = DtlsSession::Create(thread.loop(), server_ctx,
                                 [&](std::span<const std::uint8_t> d) {
                                   if (client) (void)client->FeedDatagram(d);
                                 });
    CHECK(s.has_value());
    server = *s;
    UVPP_GO(thread.loop(), RunHandshake(client, &client_hs, &client_alpn));
    UVPP_GO(thread.loop(), RunHandshake(server, &server_hs, &server_alpn));
  }));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return client_hs.get() != kNoResult && server_hs.get() != kNoResult; }, 10s));
  CHECK_EQ(client_hs.get(), 0);
  CHECK_EQ(server_hs.get(), 0);
  CHECK_EQ(client_alpn.str(), std::string("uvpp-p2p"));
  CHECK_EQ(server_alpn.str(), std::string("uvpp-p2p"));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_TRUE(client->handshake_done());
    CHECK_TRUE(server->handshake_done());
    CHECK_EQ(client->pending_output(), 0u);
    UVPP_GO(thread.loop(), RunRead(server, &from_a, &read_b));
    UVPP_GO(thread.loop(), RunWrite(client, "ping-1", &write_a));
  }));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return write_a.get() != kNoResult && read_b.get() != kNoResult; }, 5s));
  CHECK_EQ(write_a.get(), 0);
  CHECK_EQ(read_b.get(), 0);
  CHECK_EQ(from_a.str(), std::string("ping-1"));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), RunRead(client, &from_b, &read_a));
    UVPP_GO(thread.loop(), RunWrite(server, "pong-1", &write_b));
  }));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return write_b.get() != kNoResult && read_a.get() != kNoResult; }, 5s));
  CHECK_EQ(write_b.get(), 0);
  CHECK_EQ(read_a.get(), 0);
  CHECK_EQ(from_b.str(), std::string("pong-1"));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), RunRead(server, &from_a, &eof_status));
    CHECK_EQ(client->Close(), 0);
    CHECK_EQ(client->Close(), 0);  // idempotent
    CHECK_TRUE(client->closed());
    UVPP_GO(thread.loop(), RunWrite(client, "after", &after_close));
  }));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return eof_status.get() != kNoResult && after_close.get() != kNoResult; }, 5s));
  CHECK_EQ(eof_status.get(), UV_EOF);
  CHECK_EQ(after_close.get(), UV_EOF);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto cs = client->stats();
    auto ss = server->stats();
    CHECK(cs.datagrams_out >= 1u);
    CHECK(cs.app_datagrams_out >= 1u);
    CHECK(cs.close_notifies >= 1u);
    CHECK(ss.datagrams_in >= 1u);
    CHECK(ss.app_datagrams_in >= 1u);
    CHECK(ss.close_notifies >= 1u);
  }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(dtls, certificate_handshake_verifies_peer_and_hostname) {
  LoopThread thread("uvpp.dtls.cert");
  CHECK_EQ(thread.Start(), 0);
  auto server_ctx = MakeCertServerContext();
  CHECK_TRUE(server_ctx != nullptr);

  // Trusted copy + matching hostname succeeds and carries data.
  {
    auto client_ctx = MakeCertClientContext(true, "localhost");
    CHECK_TRUE(client_ctx != nullptr);
    Cell<int> client_hs{kNoResult}, server_hs{kNoResult};
    Text alpn, from_client;
    Cell<int> write_status{kNoResult}, read_status{kNoResult};
    std::shared_ptr<DtlsSession> client, server;
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      auto c = DtlsSession::Create(thread.loop(), client_ctx,
                                   [&](std::span<const std::uint8_t> d) {
                                     if (server) (void)server->FeedDatagram(d);
                                   });
      CHECK(c.has_value());
      client = *c;
      auto s = DtlsSession::Create(thread.loop(), server_ctx,
                                   [&](std::span<const std::uint8_t> d) {
                                     if (client) (void)client->FeedDatagram(d);
                                   });
      CHECK(s.has_value());
      server = *s;
      UVPP_GO(thread.loop(), RunHandshake(client, &client_hs, &alpn));
      UVPP_GO(thread.loop(), RunHandshake(server, &server_hs, &alpn));
    }));
    CHECK_TRUE(uvpp_test::WaitFor(
        [&]() { return client_hs.get() != kNoResult && server_hs.get() != kNoResult; }, 10s));
    CHECK_EQ(client_hs.get(), 0);
    CHECK_EQ(server_hs.get(), 0);
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      UVPP_GO(thread.loop(), RunRead(server, &from_client, &read_status));
      UVPP_GO(thread.loop(), RunWrite(client, "cert-data", &write_status));
    }));
    CHECK_TRUE(uvpp_test::WaitFor(
        [&]() { return write_status.get() != kNoResult && read_status.get() != kNoResult; }, 5s));
    CHECK_EQ(write_status.get(), 0);
    CHECK_EQ(read_status.get(), 0);
    CHECK_EQ(from_client.str(), std::string("cert-data"));
  }

  // Untrusted server certificate fails closed.
  {
    auto client_ctx = MakeCertClientContext(false, "localhost");
    CHECK_TRUE(client_ctx != nullptr);
    Cell<int> client_hs{kNoResult}, server_hs{kNoResult};
    Text alpn;
    std::shared_ptr<DtlsSession> client, server;
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      auto c = DtlsSession::Create(thread.loop(), client_ctx,
                                   [&](std::span<const std::uint8_t> d) {
                                     if (server) (void)server->FeedDatagram(d);
                                   });
      CHECK(c.has_value());
      client = *c;
      auto s = DtlsSession::Create(thread.loop(), server_ctx,
                                   [&](std::span<const std::uint8_t> d) {
                                     if (client) (void)client->FeedDatagram(d);
                                   });
      CHECK(s.has_value());
      server = *s;
      UVPP_GO(thread.loop(), RunHandshake(client, &client_hs, &alpn));
      UVPP_GO(thread.loop(), RunHandshake(server, &server_hs, &alpn));
    }));
    CHECK_TRUE(uvpp_test::WaitFor(
        [&]() { return client_hs.get() != kNoResult && server_hs.get() != kNoResult; }, 10s));
    CHECK(client_hs.get() < 0);
    CHECK(server_hs.get() < 0);
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      CHECK_TRUE(!client->handshake_done());
      CHECK_TRUE(!server->handshake_done());
    }));
  }

  // Hostname mismatch fails closed even when the chain is trusted.
  {
    auto client_ctx = MakeCertClientContext(true, "wrong.example");
    CHECK_TRUE(client_ctx != nullptr);
    Cell<int> client_hs{kNoResult}, server_hs{kNoResult};
    Text alpn;
    std::shared_ptr<DtlsSession> client, server;
    CHECK_TRUE(thread.RunInLoopSync([&]() {
      auto c = DtlsSession::Create(thread.loop(), client_ctx,
                                   [&](std::span<const std::uint8_t> d) {
                                     if (server) (void)server->FeedDatagram(d);
                                   });
      CHECK(c.has_value());
      client = *c;
      auto s = DtlsSession::Create(thread.loop(), server_ctx,
                                   [&](std::span<const std::uint8_t> d) {
                                     if (client) (void)client->FeedDatagram(d);
                                   });
      CHECK(s.has_value());
      server = *s;
      UVPP_GO(thread.loop(), RunHandshake(client, &client_hs, &alpn));
      UVPP_GO(thread.loop(), RunHandshake(server, &server_hs, &alpn));
    }));
    CHECK_TRUE(uvpp_test::WaitFor(
        [&]() { return client_hs.get() != kNoResult && server_hs.get() != kNoResult; }, 10s));
    CHECK(client_hs.get() < 0);
    CHECK(server_hs.get() < 0);
    CHECK_TRUE(thread.RunInLoopSync([&]() { CHECK_TRUE(!client->handshake_done()); }));
  }
  thread.Stop();
  thread.Join();
}

UVPP_TEST(dtls, tamper_replay_oversize_and_queue_bounds) {
  LoopThread thread("uvpp.dtls.bounds");
  CHECK_EQ(thread.Start(), 0);
  auto client_ctx = MakePskContext(DtlsRole::kClient);
  auto server_ctx = MakePskContext(DtlsRole::kServer);
  CHECK_TRUE(client_ctx != nullptr && server_ctx != nullptr);

  std::atomic<bool> corrupt_next{false};
  std::vector<std::uint8_t> last_cipher;
  Cell<int> client_hs{kNoResult}, server_hs{kNoResult};
  Text alpn, first_payload, second_payload;
  Cell<int> first_status{kNoResult}, second_status{kNoResult}, write_status{kNoResult};
  std::shared_ptr<DtlsSession> client, server;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto c = DtlsSession::Create(thread.loop(), client_ctx,
                                 [&](std::span<const std::uint8_t> d) {
                                   last_cipher.assign(d.begin(), d.end());
                                   if (corrupt_next.load()) {
                                     corrupt_next.store(false);
                                     if (!last_cipher.empty()) last_cipher.back() ^= 0x5A;
                                   }
                                   if (server) (void)server->FeedDatagram(last_cipher);
                                 });
    CHECK(c.has_value());
    client = *c;
    auto s = DtlsSession::Create(thread.loop(), server_ctx,
                                 [&](std::span<const std::uint8_t> d) {
                                   if (client) (void)client->FeedDatagram(d);
                                 });
    CHECK(s.has_value());
    server = *s;
    UVPP_GO(thread.loop(), RunHandshake(client, &client_hs, &alpn));
    UVPP_GO(thread.loop(), RunHandshake(server, &server_hs, &alpn));
  }));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return client_hs.get() != kNoResult && server_hs.get() != kNoResult; }, 10s));
  CHECK_EQ(client_hs.get(), 0);
  CHECK_EQ(server_hs.get(), 0);

  // A tampered record must never surface as plaintext.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), RunRead(server, &first_payload, &first_status));
    corrupt_next.store(true);
    UVPP_GO(thread.loop(), RunWrite(client, "bad-record", &write_status));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return write_status.get() != kNoResult; }, 5s));
  CHECK_EQ(write_status.get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first_status.get() != kNoResult; }, 150ms) == false);
  CHECK_EQ(first_status.get(), kNoResult);

  // The next intact datagram is delivered normally on the same session.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    write_status = kNoResult;
    UVPP_GO(thread.loop(), RunWrite(client, "good-1", &write_status));
  }));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return write_status.get() != kNoResult && first_status.get() != kNoResult; }, 5s));
  CHECK_EQ(write_status.get(), 0);
  CHECK_EQ(first_status.get(), 0);
  CHECK_EQ(first_payload.str(), std::string("good-1"));

  // Replaying the last ciphertext does not produce a duplicate datagram.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), RunRead(server, &second_payload, &second_status));
    CHECK_EQ(server->FeedDatagram(last_cipher), 0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second_status.get() != kNoResult; }, 150ms) == false);
  CHECK_EQ(second_status.get(), kNoResult);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    write_status = kNoResult;
    UVPP_GO(thread.loop(), RunWrite(client, "good-2", &write_status));
  }));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return write_status.get() != kNoResult && second_status.get() != kNoResult; }, 5s));
  CHECK_EQ(second_status.get(), 0);
  CHECK_EQ(second_payload.str(), std::string("good-2"));

  // A plaintext datagram larger than the DTLS MTU budget is rejected before
  // touching OpenSSL.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    write_status = kNoResult;
    UVPP_GO(thread.loop(), RunWrite(client, std::string(1200, 'x'), &write_status));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return write_status.get() != kNoResult; }, 5s));
  CHECK_EQ(write_status.get(), UV_EMSGSIZE);

  // Oversized input and queue overflow are rejected and counted.
  std::vector<std::uint8_t> huge(17000, 0xAB);
  CHECK_EQ(server->FeedDatagram(huge), UV_EMSGSIZE);
  CHECK(server->stats().dropped_oversize >= 1u);

  auto one_queue_ctx = MakePskContext(DtlsRole::kClient, {}, 5000, 1);
  CHECK_TRUE(one_queue_ctx != nullptr);
  std::shared_ptr<DtlsSession> tiny;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = DtlsSession::Create(thread.loop(), one_queue_ctx,
                                       [](std::span<const std::uint8_t>) {});
    CHECK(created.has_value());
    tiny = *created;
    std::vector<std::uint8_t> dummy(32, 0);
    CHECK_EQ(tiny->FeedDatagram(dummy), 0);
    CHECK_EQ(tiny->FeedDatagram(dummy), UV_ENOBUFS);
    CHECK(tiny->stats().dropped_queue_full >= 1u);
    tiny->Close();
    CHECK_EQ(tiny->FeedDatagram(dummy), UV_EOF);
  }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(dtls, handshake_timeout_and_pre_handshake_fail_closed) {
  LoopThread thread("uvpp.dtls.timeout");
  CHECK_EQ(thread.Start(), 0);
  auto client_ctx = MakePskContext(DtlsRole::kClient, {}, 60, 64);
  CHECK_TRUE(client_ctx != nullptr);
  Cell<int> hs_status{kNoResult}, write_status{kNoResult}, read_status{kNoResult};
  Text alpn;
  std::shared_ptr<DtlsSession> client;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = DtlsSession::Create(thread.loop(), client_ctx,
                                       [](std::span<const std::uint8_t>) {});
    CHECK(created.has_value());
    client = *created;
    UVPP_GO(thread.loop(), RunWrite(client, "early", &write_status));
    UVPP_GO(thread.loop(), RunRead(client, &alpn, &read_status));
    UVPP_GO(thread.loop(), RunHandshake(client, &hs_status, &alpn));
  }));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return hs_status.get() != kNoResult && write_status.get() != kNoResult &&
                     read_status.get() != kNoResult; },
      5s));
  CHECK_EQ(hs_status.get(), UV_ETIMEDOUT);
  CHECK_EQ(write_status.get(), UV_EPROTO);
  CHECK_EQ(read_status.get(), UV_EPROTO);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_TRUE(!client->handshake_done());
    CHECK(client->stats().timer_events >= 1u);
    client->Close();
    CHECK_TRUE(client->closed());
  }));
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_DTLS

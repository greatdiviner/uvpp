// v4.05: coroutine convenience entry points for UVKC negotiation.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::Endpoint;
using uvpp::KcpAuthProvider;
using uvpp::KcpControlMessage;
using uvpp::KcpConvNegotiator;
using uvpp::KcpConvOptions;
using uvpp::KcpListener;
using uvpp::KcpMigrationOptions;
using uvpp::KcpMode;
using uvpp::KcpNegotiatedDialOptions;
using uvpp::KcpOptions;
using uvpp::KcpSessionRegistry;
using uvpp::KcpStream;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;

KcpOptions TestConfig() {
  KcpOptions config = KcpOptions::Preset(KcpMode::kFast3);
  config.send_window = 256;
  config.recv_window = 256;
  config.mtu = 1200;
  return config;
}

std::uint64_t TestHash(std::string_view key, std::string_view aad, std::string_view data) {
  std::uint64_t h = 1469598103934665603ull;
  auto mix = [&h](std::string_view s) {
    for (unsigned char c : s) {
      h ^= c;
      h *= 1099511628211ull;
    }
  };
  mix(key);
  mix(aad);
  mix(data);
  return h;
}

/// Test-only obfuscating MAC wrapper: proves key derivation, AAD binding and
/// tamper rejection without pulling a production cipher into the unit test.
class TestAuth final : public KcpAuthProvider {
 public:
  Result<std::string> DeriveKey(std::string_view token) const override {
    if (token != "token-ok") return uvpp::Error(UV_EACCES);
    return std::string(32, '\x5a');
  }
  Result<std::string> Seal(std::span<const std::uint8_t> plaintext, std::string_view key,
                           std::string_view aad) const override {
    const std::uint64_t mac = TestHash(
        key, aad, std::string_view(reinterpret_cast<const char*>(plaintext.data()), plaintext.size()));
    std::string out(reinterpret_cast<const char*>(plaintext.data()), plaintext.size());
    for (std::size_t i = 0; i < out.size(); ++i) {
      out[i] = static_cast<char>(static_cast<unsigned char>(out[i]) ^
                                 static_cast<unsigned char>(key[i % key.size()]));
    }
    out.append(reinterpret_cast<const char*>(&mac), sizeof(mac));
    out.append(reinterpret_cast<const char*>(&mac), sizeof(mac));
    out.append(reinterpret_cast<const char*>(&mac), sizeof(mac));
    out.append(reinterpret_cast<const char*>(&mac), sizeof(mac));
    return out;
  }
  Result<std::string> Open(std::span<const std::uint8_t> sealed, std::string_view key,
                           std::string_view aad) const override {
    if (sealed.size() < 32) return uvpp::Error(UV_EPROTO);
    const std::size_t body = sealed.size() - 32;
    if (key.empty()) return uvpp::Error(UV_EACCES);
    std::string plain(reinterpret_cast<const char*>(sealed.data()), body);
    for (std::size_t i = 0; i < plain.size(); ++i) {
      plain[i] = static_cast<char>(static_cast<unsigned char>(plain[i]) ^
                                   static_cast<unsigned char>(key[i % key.size()]));
    }
    const std::uint64_t expected = TestHash(key, aad, plain);
    for (int i = 0; i < 4; ++i) {
      std::uint64_t got = 0;
      std::memcpy(&got, sealed.data() + body + i * 8, sizeof(got));
      if (got != expected) return uvpp::Error(UV_EACCES);
    }
    return plain;
  }
};

class TokenAuthenticator final : public uvpp::KcpControlAuthenticator {
 public:
  Result<void> Sign(KcpControlMessage* message) const override {
    if (message == nullptr || message->session_token != "token-ok") return uvpp::Error(UV_EACCES);
    message->signature = "sig-v1";
    return Result<void>{};
  }
  Result<void> Verify(const KcpControlMessage& message) const override {
    if (message.session_token != "token-ok" || message.signature != "sig-v1") {
      return uvpp::Error(UV_EACCES);
    }
    return Result<void>{};
  }
};

struct Outcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  std::atomic<std::uint32_t> conv{0};
  std::atomic<std::uint32_t> tag{0};
  std::atomic<std::size_t> active_after_close{999};
  uvpp_test::Text peer;
  uvpp_test::Text reply;
};

KcpNegotiatedDialOptions ClientOptions(std::shared_ptr<KcpConvNegotiator> negotiator,
                                       std::shared_ptr<KcpAuthProvider> provider,
                                       KcpMigrationOptions migration = {}) {
  KcpNegotiatedDialOptions options;
  options.peer_id = "client-1";
  options.session_token = "token-ok";
  options.negotiator = std::move(negotiator);
  options.config = TestConfig();
  options.migration = migration;
  options.provider = std::move(provider);
  options.retry_interval = 60ms;
  options.max_attempts = 3;
  return options;
}

Task<void> NegotiatedClient(Loop* loop, Endpoint server, KcpNegotiatedDialOptions options,
                            std::shared_ptr<KcpSessionRegistry> registry, std::string payload,
                            Outcome* out) {
  auto dialed = co_await KcpStream::DialNegotiated(loop, server, std::move(options));
  if (!dialed) {
    out->status.store(dialed.error());
    out->done.store(1);
    co_return;
  }
  auto stream = *dialed;
  out->conv.store(stream->conv());
  out->tag.store(stream->session_tag());
  out->peer.assign(stream->peer_id().data(), stream->peer_id().size());
  auto written = co_await stream->Write(payload);
  if (!written || *written != payload.size()) {
    out->status.store(written ? UV_EIO : written.error());
    stream->Abort();
    out->done.store(1);
    co_return;
  }
  std::string got;
  while (got.size() < payload.size()) {
    auto chunk = co_await stream->Read();
    if (!chunk) break;
    got.append(*chunk);
  }
  out->reply.assign(got.data(), got.size());
  stream->Close();
  co_await stream->WaitClosed();
  out->active_after_close.store(registry->ActiveCount());
  out->status.store(got == payload ? 0 : UV_EIO);
  out->done.store(1);
}

Task<void> AcceptAndEcho(std::shared_ptr<KcpListener> listener,
                         std::shared_ptr<KcpSessionRegistry> registry, Outcome* out) {
  auto accepted = co_await listener->Accept();
  if (!accepted) {
    out->status.store(accepted.error());
    out->done.store(1);
    co_return;
  }
  if (auto kcp = std::dynamic_pointer_cast<KcpStream>(*accepted)) {
    out->conv.store(kcp->conv());
    out->tag.store(kcp->session_tag());
    out->peer.assign(kcp->peer_id().data(), kcp->peer_id().size());
  }
  std::string got;
  for (;;) {
    auto chunk = co_await (*accepted)->Read();
    if (!chunk) break;
    got.append(*chunk);
    auto written = co_await (*accepted)->Write(*chunk);
    if (!written) break;
  }
  out->reply.assign(got.data(), got.size());
  (*accepted)->Close();
  co_await (*accepted)->WaitClosed();
  out->active_after_close.store(registry->ActiveCount());
  out->status.store(0);
  out->done.store(1);
}

Task<void> RawDialResult(Loop* loop, Endpoint server, KcpNegotiatedDialOptions options,
                         CancelSource* cancel, Outcome* out) {
  auto token = cancel == nullptr ? uvpp::CancelToken{} : cancel->Token();
  auto dialed = co_await KcpStream::DialNegotiated(loop, server, std::move(options), token);
  out->status.store(dialed ? 0 : dialed.error());
  out->done.store(1);
}


Task<void> P2pNegotiatedClient(Loop* loop, std::shared_ptr<uvpp::p2p::Socket> socket,
                                Endpoint server, KcpNegotiatedDialOptions options,
                                std::shared_ptr<KcpSessionRegistry> registry,
                                std::string payload, Outcome* out) {
  (void)loop;
  auto dialed = co_await socket->DialKcpNegotiated(server, std::move(options));
  if (!dialed) {
    out->status.store(dialed.error());
    out->done.store(1);
    co_return;
  }
  auto stream = *dialed;
  out->conv.store(stream->conv());
  out->tag.store(stream->session_tag());
  out->peer.assign(stream->peer_id().data(), stream->peer_id().size());
  auto written = co_await stream->Write(payload);
  if (!written || *written != payload.size()) {
    out->status.store(written ? UV_EIO : written.error());
    stream->Abort();
    out->done.store(1);
    co_return;
  }
  std::string got;
  while (got.size() < payload.size()) {
    auto chunk = co_await stream->Read();
    if (!chunk) break;
    got.append(*chunk);
  }
  out->reply.assign(got.data(), got.size());
  stream->Close();
  co_await stream->WaitClosed();
  out->active_after_close.store(registry->ActiveCount());
  out->status.store(got == payload ? 0 : UV_EIO);
  out->done.store(1);
}

Task<void> P2pAcceptAndEcho(std::shared_ptr<uvpp::p2p::Socket> socket,
                            std::shared_ptr<KcpSessionRegistry> registry, Outcome* out) {
  auto accepted = co_await socket->AcceptKcp();
  if (!accepted) {
    out->status.store(accepted.error());
    out->done.store(1);
    co_return;
  }
  auto stream = *accepted;
  out->conv.store(stream->conv());
  out->tag.store(stream->session_tag());
  out->peer.assign(stream->peer_id().data(), stream->peer_id().size());
  std::string got;
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) break;
    got.append(*chunk);
    auto written = co_await stream->Write(*chunk);
    if (!written) break;
  }
  out->reply.assign(got.data(), got.size());
  stream->Close();
  co_await stream->WaitClosed();
  out->active_after_close.store(registry->ActiveCount());
  out->status.store(0);
  out->done.store(1);
}

}  // namespace

UVPP_TEST(kcp_dial, stream_dial_negotiated_roundtrip_identity_and_conv_release) {
  LoopThread thread("uvpp.kcp_dial.stream");
  CHECK_EQ(thread.Start(), 0);

  auto server_registry = *KcpSessionRegistry::Create();
  auto client_registry = *KcpSessionRegistry::Create();
  KcpConvOptions conv_opts;
  conv_opts.enable_conv_negotiation = true;
  conv_opts.handshake_timeout = 1500ms;
  conv_opts.authenticator = std::make_shared<TokenAuthenticator>();
  auto server_negotiator = *KcpConvNegotiator::Create(server_registry, conv_opts);
  auto client_negotiator = *KcpConvNegotiator::Create(client_registry, conv_opts);
  auto auth = std::make_shared<TestAuth>();

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
    CHECK_TRUE(static_cast<bool>(listener->AttachConvNegotiator(server_negotiator)));
    CHECK_TRUE(static_cast<bool>(listener->ConfigureMigration(KcpMigrationOptions{}, auth)));
  }));

  Outcome server;
  Outcome client;
  UVPP_GO(thread.loop(), AcceptAndEcho(listener, server_registry, &server));
  UVPP_GO(thread.loop(), NegotiatedClient(thread.loop(), listener->local_endpoint(),
                                          ClientOptions(client_negotiator, auth), client_registry,
                                          "hello-negotiated-kcp", &client));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.done.load() == 1 && client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), 0);
  CHECK_EQ(server.status.load(), 0);
  CHECK_EQ(client.reply.str(), std::string("hello-negotiated-kcp"));
  CHECK_EQ(server.reply.str(), std::string("hello-negotiated-kcp"));
  CHECK_EQ(client.conv.load(), server.conv.load());
  CHECK_EQ(client.tag.load(), server.tag.load());
  CHECK_EQ(client.peer, std::string("client-1"));
  CHECK_EQ(server.peer, std::string("client-1"));
  CHECK_EQ(client.active_after_close.load(), std::size_t{0});
  CHECK_EQ(server.active_after_close.load(), std::size_t{0});
  CHECK_EQ(server_registry->ActiveCount(), std::size_t{0});
  CHECK_EQ(client_registry->ActiveCount(), std::size_t{0});

  thread.Stop();
  thread.Join();
}

UVPP_TEST(kcp_dial, stream_dial_negotiated_plain_tag_opt_in_without_provider) {
  LoopThread thread("uvpp.kcp_dial.plain");
  CHECK_EQ(thread.Start(), 0);

  auto server_registry = *KcpSessionRegistry::Create();
  auto client_registry = *KcpSessionRegistry::Create();
  KcpConvOptions conv_opts;
  conv_opts.enable_conv_negotiation = true;
  conv_opts.handshake_timeout = 1500ms;
  auto server_negotiator = *KcpConvNegotiator::Create(server_registry, conv_opts);
  auto client_negotiator = *KcpConvNegotiator::Create(client_registry, conv_opts);

  KcpMigrationOptions plain;
  plain.payload_auth = false;
  plain.kcp_plain_auto_migrate = true;

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), TestConfig());
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) listener = *listened;
    CHECK_TRUE(static_cast<bool>(listener->AttachConvNegotiator(server_negotiator)));
    CHECK_TRUE(static_cast<bool>(listener->ConfigureMigration(plain, nullptr)));
  }));

  Outcome server;
  Outcome client;
  UVPP_GO(thread.loop(), AcceptAndEcho(listener, server_registry, &server));
  UVPP_GO(thread.loop(), NegotiatedClient(thread.loop(), listener->local_endpoint(),
                                          ClientOptions(client_negotiator, nullptr, plain),
                                          client_registry, "plain-tag-ok", &client));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.done.load() == 1 && client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), 0);
  CHECK_EQ(server.status.load(), 0);
  CHECK_EQ(client.reply.str(), std::string("plain-tag-ok"));
  CHECK_EQ(client.conv.load(), server.conv.load());
  CHECK_EQ(client.tag.load(), server.tag.load());
  CHECK_EQ(client.active_after_close.load(), std::size_t{0});
  CHECK_EQ(server.active_after_close.load(), std::size_t{0});

  thread.Stop();
  thread.Join();
}

UVPP_TEST(kcp_dial, stream_dial_negotiated_fails_closed_and_times_out) {
  LoopThread thread("uvpp.kcp_dial.negative");
  CHECK_EQ(thread.Start(), 0);

  auto registry = *KcpSessionRegistry::Create();
  KcpConvOptions conv_opts;
  conv_opts.enable_conv_negotiation = true;
  conv_opts.handshake_timeout = 250ms;
  conv_opts.authenticator = std::make_shared<TokenAuthenticator>();
  auto negotiator = *KcpConvNegotiator::Create(registry, conv_opts);

  Outcome missing_provider;
  Outcome cancelled;
  Outcome timeout;
  CancelSource source;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    source.Cancel();
    // Missing provider under default payload_auth=true is rejected synchronously.
    auto opts = ClientOptions(negotiator, nullptr);
    UVPP_GO(thread.loop(), RawDialResult(thread.loop(), Endpoint::LoopbackIpv4(9), std::move(opts),
                                         nullptr, &missing_provider));
    auto cancel_opts = ClientOptions(negotiator, std::make_shared<TestAuth>());
    UVPP_GO(thread.loop(), RawDialResult(thread.loop(), Endpoint::LoopbackIpv4(9),
                                         std::move(cancel_opts), &source, &cancelled));
    auto timeout_opts = ClientOptions(negotiator, std::make_shared<TestAuth>());
    timeout_opts.retry_interval = 50ms;
    timeout_opts.max_attempts = 2;
    UVPP_GO(thread.loop(), RawDialResult(thread.loop(), Endpoint::LoopbackIpv4(0),
                                         std::move(timeout_opts), nullptr, &timeout));
  }));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() {
        return missing_provider.done.load() == 1 && cancelled.done.load() == 1 &&
               timeout.done.load() == 1;
      },
      5s));
  CHECK_EQ(missing_provider.status.load(), int(UV_EINVAL));
  CHECK_EQ(cancelled.status.load(), int(UV_ECANCELED));
  CHECK_EQ(timeout.status.load(), int(UV_ETIMEDOUT));
  CHECK_EQ(registry->PendingCount(), std::size_t{0});
  CHECK_EQ(registry->ActiveCount(), std::size_t{0});

  // A token rejected by the control authenticator fails before any packet is sent.
  auto options = ClientOptions(negotiator, std::make_shared<TestAuth>());
  options.session_token = "token-bad";
  auto ping = negotiator->BeginInitiator("client-1", "token-bad", 1000);
  CHECK(!ping);
  if (!ping) CHECK_EQ(ping.error(), int(UV_EACCES));
  CHECK_EQ(registry->PendingCount(), std::size_t{0});

  thread.Stop();
  thread.Join();
}

UVPP_TEST(kcp_dial, p2p_dial_kcp_negotiated_roundtrip_and_conv_release) {
  LoopThread thread("uvpp.kcp_dial.p2p");
  CHECK_EQ(thread.Start(), 0);

  auto server_registry = *KcpSessionRegistry::Create();
  auto client_registry = *KcpSessionRegistry::Create();
  KcpConvOptions conv_opts;
  conv_opts.enable_conv_negotiation = true;
  conv_opts.handshake_timeout = 3000ms;
  auto server_negotiator = *KcpConvNegotiator::Create(server_registry, conv_opts);
  auto client_negotiator = *KcpConvNegotiator::Create(client_registry, conv_opts);
  auto auth = std::make_shared<TestAuth>();

  std::shared_ptr<uvpp::p2p::Socket> server_sock;
  std::shared_ptr<uvpp::p2p::Socket> client_sock;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    uvpp::p2p::P2pOptions server_opts;
    server_opts.bind = Endpoint::LoopbackIpv4(0);
    auto made_server = uvpp::p2p::Socket::Create(thread.loop(), server_opts);
    CHECK_TRUE(static_cast<bool>(made_server));
    if (made_server) server_sock = *made_server;
    server_sock->SetKcpServer(TestConfig());
    CHECK_TRUE(static_cast<bool>(server_sock->AttachKcpConvNegotiator(server_negotiator)));
    CHECK_TRUE(static_cast<bool>(server_sock->ConfigureKcpMigration(KcpMigrationOptions{}, auth)));

    uvpp::p2p::P2pOptions client_opts;
    client_opts.bind = Endpoint::LoopbackIpv4(0);
    auto made_client = uvpp::p2p::Socket::Create(thread.loop(), client_opts);
    CHECK_TRUE(static_cast<bool>(made_client));
    if (made_client) client_sock = *made_client;
    CHECK_TRUE(static_cast<bool>(client_sock->AttachKcpConvNegotiator(client_negotiator)));
  }));
  CHECK_TRUE(server_sock != nullptr && client_sock != nullptr);

  Outcome server;
  Outcome client;
  UVPP_GO(thread.loop(), P2pAcceptAndEcho(server_sock, server_registry, &server));
  auto options = ClientOptions(client_negotiator, auth);
  options.negotiator.reset();  // attached on the socket; null is allowed
  const Endpoint server_ep = server_sock->local_endpoint();
  UVPP_GO(thread.loop(), P2pNegotiatedClient(thread.loop(), client_sock, server_ep,
                                             std::move(options), client_registry,
                                             "p2p-negotiated", &client));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return server.done.load() == 1 && client.done.load() == 1; }, 10s));
  CHECK_EQ(client.status.load(), 0);
  CHECK_EQ(server.status.load(), 0);
  CHECK_EQ(client.reply.str(), std::string("p2p-negotiated"));
  CHECK_EQ(server.reply.str(), std::string("p2p-negotiated"));
  CHECK_EQ(client.conv.load(), server.conv.load());
  CHECK_EQ(client.tag.load(), server.tag.load());
  CHECK_EQ(client.peer, std::string("client-1"));
  CHECK_EQ(server.peer, std::string("client-1"));
  CHECK_EQ(client.active_after_close.load(), std::size_t{0});
  CHECK_EQ(server.active_after_close.load(), std::size_t{0});
  CHECK_EQ(client_registry->ActiveCount(), std::size_t{0});
  CHECK_EQ(server_registry->ActiveCount(), std::size_t{0});

  thread.Stop();
  thread.Join();
}

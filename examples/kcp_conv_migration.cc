// KCP conv negotiation + authenticated migration + optional plaintext Tag demo.
//
// Shows the v4.05 coroutine entry point `KcpStream::DialNegotiated()`:
//   1. signaling delivers a short-lived session token to the client;
//   2. client and server run UVKC Ping/Pong to negotiate conv/tag;
//   3. the same call installs the data-plane auth/migration state before any
//      business byte is sent;
//   4. a second listener shows the explicit plaintext Tag opt-in for trusted
//      LANs (public networks must keep `payload_auth=true`).
//
// `DemoAuthProvider` below is ONLY an obfuscating demo (XOR + checksum). A real
// deployment injects an AEAD/HMAC provider (AES-GCM/ChaCha20-Poly1305).
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include <uvpp/uvpp.h>

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::KcpAuthProvider;
using uvpp::KcpControlAuthenticator;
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
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;

constexpr std::string_view kToken = "demo-token";

class DemoControlAuth final : public KcpControlAuthenticator {
 public:
  Result<void> Sign(KcpControlMessage* message) const override {
    if (message == nullptr || message->session_token != kToken) return uvpp::Error(UV_EACCES);
    message->signature = "demo-sig";
    return Result<void>{};
  }
  Result<void> Verify(const KcpControlMessage& message) const override {
    if (message.session_token != kToken || message.signature != "demo-sig") {
      return uvpp::Error(UV_EACCES);
    }
    return Result<void>{};
  }
};

/// Demo-only obfuscation/checksum. Replace with AEAD in production.
class DemoAuthProvider final : public KcpAuthProvider {
 public:
  Result<std::string> DeriveKey(std::string_view token) const override {
    if (token != kToken) return uvpp::Error(UV_EACCES);
    return std::string(32, '\x33');
  }
  Result<std::string> Seal(std::span<const std::uint8_t> plaintext, std::string_view key,
                           std::string_view aad) const override {
    std::string out(reinterpret_cast<const char*>(plaintext.data()), plaintext.size());
    const std::uint32_t mac = Checksum(key, aad, plaintext);
    for (std::size_t i = 0; i < out.size(); ++i) {
      out[i] = static_cast<char>(static_cast<unsigned char>(out[i]) ^
                                 static_cast<unsigned char>(key[i % key.size()]));
    }
    out.append(reinterpret_cast<const char*>(&mac), sizeof(mac));
    return out;
  }
  Result<std::string> Open(std::span<const std::uint8_t> sealed, std::string_view key,
                           std::string_view aad) const override {
    if (sealed.size() < sizeof(std::uint32_t)) return uvpp::Error(UV_EPROTO);
    const std::size_t body = sealed.size() - sizeof(std::uint32_t);
    std::string plain(reinterpret_cast<const char*>(sealed.data()), body);
    for (std::size_t i = 0; i < plain.size(); ++i) {
      plain[i] = static_cast<char>(static_cast<unsigned char>(plain[i]) ^
                                   static_cast<unsigned char>(key[i % key.size()]));
    }
    std::uint32_t got = 0;
    std::memcpy(&got, sealed.data() + body, sizeof(got));
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(plain.data());
    if (got != Checksum(key, aad, std::span<const std::uint8_t>(bytes, plain.size()))) {
      return uvpp::Error(UV_EACCES);
    }
    return plain;
  }

 private:
  static std::uint32_t Checksum(std::string_view key, std::string_view aad,
                                std::span<const std::uint8_t> data) {
    std::uint32_t h = 2166136261u;
    auto mix = [&h](std::uint8_t c) {
      h ^= c;
      h *= 16777619u;
    };
    for (std::uint8_t c : key) mix(c);
    for (std::uint8_t c : aad) mix(c);
    for (std::uint8_t c : data) mix(c);
    return h;
  }
};

KcpOptions TestConfig() {
  KcpOptions config = KcpOptions::Preset(KcpMode::kFast2);
  config.send_window = 256;
  config.recv_window = 256;
  config.mtu = 1200;
  return config;
}

KcpConvOptions ConvOptions(std::shared_ptr<KcpControlAuthenticator> auth) {
  KcpConvOptions options;
  options.enable_conv_negotiation = true;
  options.handshake_timeout = 3000ms;
  options.authenticator = std::move(auth);
  return options;
}

KcpNegotiatedDialOptions DialOptions(std::shared_ptr<KcpConvNegotiator> negotiator,
                                     KcpMigrationOptions migration,
                                     std::shared_ptr<KcpAuthProvider> provider) {
  KcpNegotiatedDialOptions options;
  options.peer_id = "demo-client";
  options.session_token = std::string(kToken);
  options.negotiator = std::move(negotiator);
  options.config = TestConfig();
  options.migration = migration;
  options.provider = std::move(provider);
  options.retry_interval = 200ms;
  options.max_attempts = 3;
  return options;
}

Task<void> EchoOnce(std::shared_ptr<Stream> session) {
  UVPP_DEFER(session->Close());
  auto chunk = co_await session->Read();
  if (!chunk) co_return;
  co_await session->Write(*chunk);
}

Task<void> Serve(std::shared_ptr<KcpListener> listener) {
  for (;;) {
    auto session = co_await listener->Accept();
    if (!session) co_return;
    UVPP_GO(listener->loop(), EchoOnce(std::move(*session)));
  }
}

Task<Result<void>> EchoOn(KcpStream& stream, std::string_view payload) {
  auto written = co_await stream.Write(payload);
  if (!written || *written != payload.size()) co_return uvpp::Error(written ? UV_EIO : written.error());
  std::string got;
  while (got.size() < payload.size()) {
    auto chunk = co_await stream.Read();
    if (!chunk) co_return uvpp::Error(chunk.error());
    got.append(*chunk);
  }
  if (got != payload) co_return uvpp::Error(UV_EIO);
  co_return Result<void>{};
}

Task<void> CipherClient(Loop* loop, Endpoint server, bool* ok) {
  auto registry = *KcpSessionRegistry::Create();
  auto negotiator = *KcpConvNegotiator::Create(
      registry, ConvOptions(std::make_shared<DemoControlAuth>()));
  auto auth = std::make_shared<DemoAuthProvider>();
  auto dialed = co_await KcpStream::DialNegotiated(
      loop, server, DialOptions(negotiator, KcpMigrationOptions{}, auth));
  if (!dialed) {
    std::fprintf(stderr, "cipher dial failed: %s\n", uvpp::StrError(dialed.error()).c_str());
    co_return;
  }
  auto stream = *dialed;
  UVPP_DEFER(stream->Close());
  std::printf("cipher session: conv=0x%08x tag=0x%08x peer=%s\n", stream->conv(),
              stream->session_tag(), stream->peer_id().c_str());
  if (auto echoed = co_await EchoOn(*stream, "hello over authenticated kcp"); !echoed) {
    std::fprintf(stderr, "cipher echo failed: %s\n", uvpp::StrError(echoed.error()).c_str());
    stream->Abort();
    co_return;
  }
  auto stats = stream->migration_stats();
  std::printf("cipher migration stats: secure=%llu tag=%llu auth_failed=%llu\n",
              static_cast<unsigned long long>(stats.secure_packets),
              static_cast<unsigned long long>(stats.tag_packets),
              static_cast<unsigned long long>(stats.auth_failed));
  stream->Close();
  co_await stream->WaitClosed();
  std::printf("cipher active convs after close: %zu\n", registry->ActiveCount());
  *ok = true;
}

Task<void> PlainClient(Loop* loop, Endpoint server, bool* ok) {
  auto registry = *KcpSessionRegistry::Create();
  auto negotiator = *KcpConvNegotiator::Create(registry, ConvOptions(nullptr));
  KcpMigrationOptions plain;
  plain.payload_auth = false;
  plain.kcp_plain_auto_migrate = true;  // trusted LAN demo only
  auto dialed = co_await KcpStream::DialNegotiated(
      loop, server, DialOptions(negotiator, plain, nullptr));
  if (!dialed) {
    std::fprintf(stderr, "plain-tag dial failed: %s\n", uvpp::StrError(dialed.error()).c_str());
    co_return;
  }
  auto stream = *dialed;
  UVPP_DEFER(stream->Close());
  std::printf("plain-tag session: conv=0x%08x tag=0x%08x peer=%s\n", stream->conv(),
              stream->session_tag(), stream->peer_id().c_str());
  if (auto echoed = co_await EchoOn(*stream, "hello over plaintext tag"); !echoed) {
    std::fprintf(stderr, "plain-tag echo failed: %s\n", uvpp::StrError(echoed.error()).c_str());
    stream->Abort();
    co_return;
  }
  auto stats = stream->migration_stats();
  std::printf("plain-tag migration stats: tagged=%llu refused_plain=%llu invalid_tag=%llu\n",
              static_cast<unsigned long long>(stats.tag_packets),
              static_cast<unsigned long long>(stats.migrate_refused_plain),
              static_cast<unsigned long long>(stats.migrate_invalid_tag));
  stream->Close();
  co_await stream->WaitClosed();
  *ok = true;
}

Task<void> Run(Loop* loop, Endpoint cipher_ep, Endpoint plain_ep, bool* ok) {
  bool cipher_ok = false;
  bool plain_ok = false;
  co_await CipherClient(loop, cipher_ep, &cipher_ok);
  co_await PlainClient(loop, plain_ep, &plain_ok);
  *ok = cipher_ok && plain_ok;
  loop->Stop();
}

Task<void> Watchdog(Loop* loop) {
  co_await uvpp::SleepFor(10s);
  std::fprintf(stderr, "timed out\n");
  loop->Stop();
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) return 1;

  auto cipher_listener = KcpListener::Listen(loop.get(), Endpoint::LoopbackIpv4(0), TestConfig());
  auto plain_listener = KcpListener::Listen(loop.get(), Endpoint::LoopbackIpv4(0), TestConfig());
  if (!cipher_listener || !plain_listener) {
    std::fprintf(stderr, "listen failed\n");
    return 1;
  }

  auto cipher_registry = *KcpSessionRegistry::Create();
  auto cipher_negotiator = *KcpConvNegotiator::Create(
      cipher_registry, ConvOptions(std::make_shared<DemoControlAuth>()));
  auto auth = std::make_shared<DemoAuthProvider>();
  if (auto rc = (*cipher_listener)->AttachConvNegotiator(cipher_negotiator); !rc) {
    std::fprintf(stderr, "attach cipher negotiator: %s\n", uvpp::StrError(rc.error()).c_str());
    return 1;
  }
  if (auto rc = (*cipher_listener)->ConfigureMigration(KcpMigrationOptions{}, auth); !rc) {
    std::fprintf(stderr, "configure cipher migration: %s\n", uvpp::StrError(rc.error()).c_str());
    return 1;
  }

  auto plain_registry = *KcpSessionRegistry::Create();
  auto plain_negotiator = *KcpConvNegotiator::Create(plain_registry, ConvOptions(nullptr));
  KcpMigrationOptions plain;
  plain.payload_auth = false;
  plain.kcp_plain_auto_migrate = true;
  if (auto rc = (*plain_listener)->AttachConvNegotiator(plain_negotiator); !rc) {
    std::fprintf(stderr, "attach plain negotiator: %s\n", uvpp::StrError(rc.error()).c_str());
    return 1;
  }
  if (auto rc = (*plain_listener)->ConfigureMigration(plain, nullptr); !rc) {
    std::fprintf(stderr, "configure plain migration: %s\n", uvpp::StrError(rc.error()).c_str());
    return 1;
  }

  const Endpoint cipher_ep = (*cipher_listener)->local_endpoint();
  const Endpoint plain_ep = (*plain_listener)->local_endpoint();
  bool ok = false;
  auto cipher_server = *cipher_listener;
  auto plain_server = *plain_listener;
  UVPP_GO(loop.get(), Serve(cipher_server));
  UVPP_GO(loop.get(), Serve(plain_server));
  UVPP_GO(loop.get(), Run(loop.get(), cipher_ep, plain_ep, &ok));
  UVPP_GO(loop.get(), Watchdog(loop.get()));
  loop->Run();
  return ok ? 0 : 1;
}

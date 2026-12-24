// v4.03: KCP Ping/Pong conv negotiation, session tag and component registry.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

namespace {

using uvpp::KcpControlAuthenticator;
using uvpp::KcpControlMessage;
using uvpp::KcpConvNegotiator;
using uvpp::KcpConvOffer;
using uvpp::KcpConvOfferStatus;
using uvpp::KcpConvOptions;
using uvpp::KcpConvStats;
using uvpp::KcpSessionRegistry;

std::span<const std::uint8_t> AsBytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

class TestAuthenticator final : public KcpControlAuthenticator {
 public:
  uvpp::Result<void> Sign(KcpControlMessage* message) const override {
    ++sign_calls;
    if (message == nullptr || message->session_token != "token-ok") return uvpp::Error(UV_EACCES);
    message->signature = "sig-v1";
    return uvpp::Result<void>{};
  }
  uvpp::Result<void> Verify(const KcpControlMessage& message) const override {
    ++verify_calls;
    if (message.session_token != "token-ok" || message.signature != "sig-v1") {
      return uvpp::Error(UV_EACCES);
    }
    return uvpp::Result<void>{};
  }
  mutable std::atomic<int> sign_calls{0};
  mutable std::atomic<int> verify_calls{0};
};

}  // namespace

UVPP_TEST(kcp_conv, control_codec_roundtrip_and_malformed) {
  KcpControlMessage ping;
  ping.type = KcpControlMessage::Type::kPing;
  ping.a = 0x1234;
  ping.b = 0xABCD;
  ping.session_tag = 0;  // zero is a legal 4-byte binary tag
  ping.challenge = 0x0123456789ABCDEFull;
  ping.peer_id = std::string("peer\0alpha", 10);
  ping.session_token = "token";
  ping.signature = "sig";
  auto encoded = uvpp::EncodeKcpControl(ping);
  CHECK(encoded);
  CHECK(uvpp::IsKcpControl(AsBytes(*encoded)));
  auto decoded = uvpp::DecodeKcpControl(AsBytes(*encoded));
  CHECK(decoded);
  CHECK((*decoded).type == KcpControlMessage::Type::kPing);
  CHECK_EQ((*decoded).a, std::uint16_t{0x1234});
  CHECK_EQ((*decoded).b, std::uint16_t{0xABCD});
  CHECK_EQ((*decoded).session_tag, std::uint32_t{0});
  CHECK_EQ((*decoded).challenge, std::uint64_t{0x0123456789ABCDEFull});
  CHECK((*decoded).peer_id == ping.peer_id);
  CHECK_EQ((*decoded).session_token, std::string("token"));

  KcpControlMessage pong;
  pong.type = KcpControlMessage::Type::kPong;
  pong.accept = true;
  pong.a = ping.a;
  pong.b = 7;
  pong.session_tag = 0xDEADBEEFu;
  auto pong_bytes = uvpp::EncodeKcpControl(pong);
  CHECK(pong_bytes);
  auto pong_decoded = uvpp::DecodeKcpControl(AsBytes(*pong_bytes));
  CHECK(pong_decoded);
  CHECK((*pong_decoded).type == KcpControlMessage::Type::kPong);
  CHECK((*pong_decoded).accept);
  CHECK_EQ((*pong_decoded).session_tag, std::uint32_t{0xDEADBEEFu});

  CHECK(!uvpp::IsKcpControl(AsBytes(std::string(""))));
  CHECK(!uvpp::IsKcpControl(AsBytes(std::string("UVK"))));
  CHECK(!uvpp::DecodeKcpControl(AsBytes(std::string("UVKC"))));
  std::string bad = *encoded;
  bad[4] = 9;  // unsupported version
  CHECK(!uvpp::DecodeKcpControl(AsBytes(bad)));
  bad = *encoded;
  bad[6] = 0x02;  // unknown flag bit
  CHECK(!uvpp::DecodeKcpControl(AsBytes(bad)));
  bad = *encoded;
  bad.pop_back();
  CHECK(!uvpp::DecodeKcpControl(AsBytes(bad)));
  bad = *encoded;
  bad.push_back('x');
  CHECK(!uvpp::DecodeKcpControl(AsBytes(bad)));
}

UVPP_TEST(kcp_conv, registry_allocates_unique_components_and_recycles) {
  auto reg = uvpp::KcpSessionRegistry::Create();
  CHECK(reg);
  CHECK_EQ((*reg)->AllocateInitiator(1000, 3000).value_or(0), std::uint16_t{1});
  const auto a2 = (*reg)->AllocateInitiator(1000, 3000);
  CHECK(a2);
  CHECK_EQ(*a2, std::uint16_t{2});
  CHECK_EQ((*reg)->PendingCount(), std::size_t{2});

  auto offer = (*reg)->OfferResponder(1, "peer-a", 1000, 3000);
  CHECK(offer);
  CHECK((*offer).status == KcpConvOfferStatus::kReserved);
  CHECK_EQ((*offer).conv, (1u << 16) | (*offer).b);
  CHECK((*reg)->IsPending((*offer).conv));
  CHECK_EQ((*reg)->PendingCount(), std::size_t{3});

  // Initiator side confirms its own reserved a=2 with b=2 (a separate node from
  // the responder offer above, which simply remains pending and is released below).
  auto confirmed = (*reg)->ConfirmInitiator(2, 2, "peer-a", 1001);
  CHECK(confirmed);
  CHECK((*confirmed).status == KcpConvOfferStatus::kReserved);
  CHECK_EQ((*confirmed).conv, (2u << 16) | 2u);

  auto activated = (*reg)->Activate((*confirmed).conv, "peer-a", 0xAABBCCDDu);
  CHECK(activated);
  CHECK((*reg)->IsActive((*confirmed).conv));
  CHECK((*reg)->HasActiveHigh(2));
  CHECK((*reg)->HasActiveLow(2));
  auto record = (*reg)->FindActive((*confirmed).conv);
  CHECK(record.has_value());
  if (record) {
    CHECK_EQ(record->peer_id, std::string("peer-a"));
    CHECK_EQ(record->session_tag, std::uint32_t{0xAABBCCDDu});
  }

  // Release removes active sets and both components, so the next allocation reuses them.
  (*reg)->ReleaseConv((*confirmed).conv);
  (*reg)->ReleaseConv((*confirmed).conv);  // idempotent
  CHECK(!(*reg)->IsActive((*confirmed).conv));
  CHECK(!(*reg)->HasActiveHigh(2));
  CHECK(!(*reg)->HasActiveLow(2));
  (*reg)->ReleaseConv((*offer).conv);

  // The next a is still next_a, and after enough allocations wraps/reuses free components.
  auto a3 = (*reg)->AllocateInitiator(2000, 3000);
  CHECK(a3);
  CHECK_EQ(*a3, std::uint16_t{3});
  // Release all pending initiator components cleanly.
  (*reg)->ReleaseInitiator(2);
  (*reg)->ReleaseInitiator(3);
  (*reg)->ReleaseAll();
  CHECK_EQ((*reg)->ActiveCount(), std::size_t{0});
  CHECK_EQ((*reg)->PendingCount(), std::size_t{0});
  CHECK_EQ((*reg)->SweepExpired(9999, 3000), std::size_t{0});
}

UVPP_TEST(kcp_conv, registry_exhaustion_after_65536_candidates) {
  auto reg = uvpp::KcpSessionRegistry::Create();
  CHECK(reg);
  for (std::uint32_t i = 0; i < 65536; ++i) {
    auto got = (*reg)->AllocateInitiator(1000, 3000);
    CHECK(got);
    if (!got) break;
  }
  auto exhausted = (*reg)->AllocateInitiator(1000, 3000);
  CHECK(!exhausted);
  if (!exhausted) CHECK_EQ(exhausted.error(), int(UV_EADDRINUSE));
  auto stats = (*reg)->stats();
  CHECK_EQ(stats.exhausted, std::uint64_t{1});
  CHECK_EQ(stats.initiator_allocated, std::uint64_t{65536});
  CHECK_EQ((*reg)->PendingCount(), std::size_t{65536});

  auto reg2 = uvpp::KcpSessionRegistry::Create();
  CHECK(reg2);
  for (std::uint32_t i = 0; i < 65536; ++i) {
    auto offer = (*reg2)->OfferResponder(1, "peer-b", 1000, 3000);
    CHECK(offer);
    if (!offer) break;
    CHECK((*offer).status == KcpConvOfferStatus::kReserved);
  }
  auto exhausted_b = (*reg2)->OfferResponder(1, "peer-b", 1000, 3000);
  CHECK(!exhausted_b);
  if (!exhausted_b) CHECK_EQ(exhausted_b.error(), int(UV_EADDRINUSE));
  CHECK_EQ((*reg2)->stats().exhausted, std::uint64_t{1});
}

UVPP_TEST(kcp_conv, handshake_ping_pong_binds_conv_tag_and_activates) {
  auto init_reg = uvpp::KcpSessionRegistry::Create();
  auto resp_reg = uvpp::KcpSessionRegistry::Create();
  KcpConvOptions opts;
  opts.enable_conv_negotiation = true;
  opts.handshake_timeout = std::chrono::milliseconds(3000);
  auto initiator = uvpp::KcpConvNegotiator::Create(*init_reg, opts);
  auto responder = uvpp::KcpConvNegotiator::Create(*resp_reg, opts);
  CHECK(initiator);
  CHECK(responder);

  auto ping = (*initiator)->BeginInitiator("peer-1", "token-ok", 1000);
  CHECK(ping);
  auto ping_msg = uvpp::DecodeKcpControl(AsBytes(*ping));
  CHECK(ping_msg);
  CHECK((*ping_msg).type == KcpControlMessage::Type::kPing);
  const auto tag = (*ping_msg).session_tag;
  const auto a = (*ping_msg).a;
  CHECK_EQ((*init_reg)->PendingCount(), std::size_t{1});

  auto reply = (*responder)->HandleControl(AsBytes(*ping), 1001);
  CHECK_EQ(reply.status, 0);
  CHECK(reply.send_control);
  CHECK(reply.established);
  CHECK(!reply.reconnect);
  CHECK_EQ(reply.conv, (static_cast<std::uint32_t>(a) << 16) | static_cast<std::uint32_t>(reply.conv & 0xFFFF));
  CHECK_EQ((*resp_reg)->ActiveCount(), std::size_t{1});
  CHECK_EQ((*resp_reg)->PendingCount(), std::size_t{0});

  auto pong_msg = uvpp::DecodeKcpControl(AsBytes(reply.control_datagram));
  CHECK(pong_msg);
  CHECK((*pong_msg).type == KcpControlMessage::Type::kPong);
  CHECK((*pong_msg).accept);
  CHECK_EQ((*pong_msg).session_tag, tag);

  auto done = (*initiator)->HandleControl(AsBytes(reply.control_datagram), 1002);
  CHECK_EQ(done.status, 0);
  CHECK(!done.send_control);
  CHECK(done.established);
  CHECK(!done.reconnect);
  CHECK_EQ(done.conv, reply.conv);
  CHECK_EQ(done.session_tag, tag);
  CHECK_EQ(done.peer_id, std::string("peer-1"));
  CHECK_EQ((*init_reg)->ActiveCount(), std::size_t{1});
  CHECK_EQ((*init_reg)->PendingCount(), std::size_t{0});
  auto active = (*init_reg)->FindActive(done.conv);
  CHECK(active.has_value());
  if (active) {
    CHECK_EQ(active->peer_id, std::string("peer-1"));
    CHECK_EQ(active->session_tag, tag);
  }
  auto resp_active = (*resp_reg)->FindActive(done.conv);
  CHECK(resp_active.has_value());
  if (resp_active) CHECK_EQ(resp_active->session_tag, tag);

  // A second handshake gets a fresh CSPRNG tag and a distinct conv component.
  auto ping2 = (*initiator)->BeginInitiator("peer-2", "token-ok", 2000);
  CHECK(ping2);
  auto ping2_msg = uvpp::DecodeKcpControl(AsBytes(*ping2));
  CHECK(ping2_msg);
  CHECK((*ping2_msg).session_tag != tag);
  CHECK((*ping2_msg).a != a);
}

UVPP_TEST(kcp_conv, handshake_refusal_and_timeout_cleanup) {
  auto init_reg = uvpp::KcpSessionRegistry::Create();
  auto resp_reg = uvpp::KcpSessionRegistry::Create();
  KcpConvOptions opts;
  opts.enable_conv_negotiation = true;
  opts.handshake_timeout = std::chrono::milliseconds(1000);
  auto initiator = uvpp::KcpConvNegotiator::Create(*init_reg, opts);
  auto responder = uvpp::KcpConvNegotiator::Create(*resp_reg, opts);
  CHECK(initiator);
  CHECK(responder);

  // Responder exhausted: PONG accept=0, initiator releases pending on refusal.
  for (std::uint32_t i = 0; i < 65536; ++i) {
    auto offer = (*resp_reg)->OfferResponder(9, "someone", 1000, 1000);
    CHECK(offer);
    if (!offer) break;
  }
  auto ping = (*initiator)->BeginInitiator("peer-x", "token-ok", 1000);
  CHECK(ping);
  auto refused = (*responder)->HandleControl(AsBytes(*ping), 1001);
  CHECK(refused.send_control);
  CHECK(!refused.established);
  CHECK(refused.status < 0);
  auto pong = uvpp::DecodeKcpControl(AsBytes(refused.control_datagram));
  CHECK(pong);
  CHECK(!(*pong).accept);
  auto refused_reply = (*initiator)->HandleControl(AsBytes(refused.control_datagram), 1002);
  CHECK_EQ(refused_reply.status, int(UV_ECONNREFUSED));
  CHECK(!refused_reply.established);
  CHECK_EQ((*init_reg)->PendingCount(), std::size_t{0});

  // Timeout: responder answer arrives after the initiator's pending deadline.
  auto ping2 = (*initiator)->BeginInitiator("peer-y", "token-ok", 1000);
  CHECK(ping2);
  CHECK_EQ((*init_reg)->PendingCount(), std::size_t{1});
  auto pong2 = uvpp::EncodeKcpControl(KcpControlMessage{KcpControlMessage::Type::kPong, true, 1, 1,
                                                         0, 0, "peer-y", "", ""});
  CHECK(pong2);
  auto late = (*initiator)->HandleControl(AsBytes(*pong2), 2500);
  CHECK(late.status < 0);
  CHECK(!late.established);
  CHECK_EQ((*init_reg)->PendingCount(), std::size_t{0});

  // Malformed datagram is dropped without touching pending state.
  auto junk = std::string("UVKC\1\1\0\0bad");
  auto bad = (*initiator)->HandleControl(AsBytes(junk), 2600);
  CHECK(bad.status < 0);
  CHECK(!bad.send_control);
  CHECK(!bad.established);
}

UVPP_TEST(kcp_conv, auth_failure_drops_and_releases_nothing) {
  auto init_reg = uvpp::KcpSessionRegistry::Create();
  auto resp_reg = uvpp::KcpSessionRegistry::Create();
  auto auth = std::make_shared<TestAuthenticator>();
  KcpConvOptions opts;
  opts.enable_conv_negotiation = true;
  opts.authenticator = auth;
  auto initiator = uvpp::KcpConvNegotiator::Create(*init_reg, opts);
  auto responder = uvpp::KcpConvNegotiator::Create(*resp_reg, opts);
  CHECK(initiator);
  CHECK(responder);

  auto ping = (*initiator)->BeginInitiator("peer-auth", "token-ok", 1000);
  CHECK(ping);
  CHECK(auth->sign_calls.load() >= 1);
  auto ping_msg = uvpp::DecodeKcpControl(AsBytes(*ping));
  CHECK(ping_msg);
  CHECK_EQ((*ping_msg).signature, std::string("sig-v1"));

  auto good = (*responder)->HandleControl(AsBytes(*ping), 1001);
  CHECK_EQ(good.status, 0);
  CHECK(good.established);
  CHECK(auth->verify_calls.load() >= 1);
  auto good_done = (*initiator)->HandleControl(AsBytes(good.control_datagram), 1002);
  CHECK_EQ(good_done.status, 0);
  CHECK(good_done.established);
  CHECK_EQ((*init_reg)->PendingCount(), std::size_t{0});
  CHECK_EQ((*init_reg)->ActiveCount(), std::size_t{1});

  auto tampered_msg = *ping_msg;
  tampered_msg.signature = "sig-bad";
  auto tampered = uvpp::EncodeKcpControl(tampered_msg);
  CHECK(tampered);
  auto denied = (*responder)->HandleControl(AsBytes(*tampered), 1002);
  CHECK_EQ(denied.status, int(UV_EACCES));
  CHECK(!denied.send_control);
  CHECK(!denied.established);
  CHECK_EQ((*resp_reg)->ActiveCount(), std::size_t{1});
  CHECK_EQ((*resp_reg)->PendingCount(), std::size_t{0});

  auto bad_token = (*initiator)->BeginInitiator("peer-auth", "token-bad", 1003);
  CHECK(!bad_token);
  CHECK_EQ((*init_reg)->PendingCount(), std::size_t{0});
}

UVPP_TEST(kcp_conv, concurrent_allocation_does_not_duplicate_components) {
  auto reg = uvpp::KcpSessionRegistry::Create();
  CHECK(reg);
  constexpr int kThreads = 8;
  constexpr int kPerThread = 200;
  std::vector<std::thread> threads;
  std::mutex mu;
  std::set<std::uint16_t> seen;
  std::atomic<int> failures{0};
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < kPerThread; ++i) {
        auto a = (*reg)->AllocateInitiator(1000, 3000);
        if (!a) {
          ++failures;
          continue;
        }
        std::lock_guard<std::mutex> lock(mu);
        if (!seen.insert(*a).second) ++failures;
      }
    });
  }
  for (auto& th : threads) th.join();
  CHECK_EQ(failures.load(), 0);
  CHECK_EQ(seen.size(), std::size_t{kThreads * kPerThread});
  CHECK_EQ((*reg)->PendingCount(), std::size_t{kThreads * kPerThread});
}

UVPP_TEST(kcp_conv, listener_attach_rejects_disabled_and_accepts_negotiated) {
  auto reg = uvpp::KcpSessionRegistry::Create();
  CHECK(reg);
  KcpConvOptions disabled;
  disabled.enable_conv_negotiation = false;
  auto off = uvpp::KcpConvNegotiator::Create(*reg, disabled);
  CHECK(off);
  KcpConvOptions enabled;
  enabled.enable_conv_negotiation = true;
  auto on = uvpp::KcpConvNegotiator::Create(*reg, enabled);
  CHECK(on);

  uvpp::LoopThread thread("uvpp.kcp_conv.listener");
  CHECK_EQ(thread.Start(), 0);
  uvpp::KcpOptions kcp = uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast3);
  thread.RunInLoopSync([&]() {
    auto listener = uvpp::KcpListener::Listen(thread.loop(), uvpp::Endpoint::LoopbackIpv4(0), kcp);
    CHECK(listener);
    if (listener) {
      auto bad = (*listener)->AttachConvNegotiator(nullptr);
      CHECK(!bad);
      bad = (*listener)->AttachConvNegotiator(*off);
      CHECK(!bad);
      auto ok = (*listener)->AttachConvNegotiator(*on);
      CHECK(ok);
      CHECK((*listener)->conv_registry() == *reg);
      (*listener)->Close();
    }
  });
  thread.Stop();
  thread.Join();
}

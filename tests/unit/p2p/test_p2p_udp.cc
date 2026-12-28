// v4.07: single UDP main socket dispatch order, STUN passthrough, private
// header demux, port rotation and ingress token buckets.
//
// SPDX-License-Identifier: MIT

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::P2pCandidate;
using uvpp::P2pOffer;
using uvpp::P2pReachability;
using uvpp::P2pSecurityMode;
using uvpp::P2pTransport;
using uvpp::Result;
using uvpp::UvnpMsgType;
using namespace uvpp::p2p;

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.p2p.udp") {}
  int Start() { return thread_.Start(); }
  Loop* loop() const noexcept { return thread_.loop(); }
  void RunInLoopSync(const std::function<void()>& fn) { thread_.RunInLoopSync(fn); }

 private:
  LoopThread thread_;
};

struct Snap {
  std::uint64_t stun = 0;
  std::uint64_t binder = 0;
  std::uint64_t probe = 0;
  std::uint64_t negotiate = 0;
  std::uint64_t kcp = 0;
  std::uint64_t quic = 0;
  std::uint64_t signaling = 0;
  std::string stun_bytes;
  std::string binder_bytes;
  std::string probe_bytes;
  std::string negotiate_bytes;
  std::string kcp_bytes;
  std::string quic_bytes;
  std::string signaling_bytes;
};

std::string Str(std::span<const std::uint8_t> bytes) {
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

P2pOffer OfferV2(std::uint64_t session) {
  P2pOffer offer;
  offer.version = uvpp::kUvnpVersion2;
  offer.session_id = session;
  offer.local_peer_id = "peer";
  offer.modes = uvpp::kP2pModeBitQuicCipher;
  uvpp::P2pCapability cap;
  cap.transport = P2pTransport::kQuic;
  cap.security = P2pSecurityMode::kTransportNative;
  (void)offer.capabilities.Add(cap);
  P2pCandidate candidate;
  candidate.id = 1;
  Endpoint ep;
  CHECK_EQ(Endpoint::ParseIpv4("127.0.0.1", 6881, &ep), 0);
  candidate.endpoint = ep;
  candidate.transport_mask = uvpp::P2pTransportBit(P2pTransport::kQuic);
  candidate.reachability = P2pReachability::kHost;
  offer.candidates.push_back(candidate);
  return offer;
}


std::string RawHeader(std::uint8_t version, std::uint8_t type, std::uint16_t flags,
                      std::uint64_t session, std::uint32_t body_len) {
  std::string out;
  out.append("UVNP");
  out.push_back(static_cast<char>(version));
  out.push_back(static_cast<char>(type));
  out.push_back(static_cast<char>(flags & 0xFF));
  out.push_back(static_cast<char>((flags >> 8) & 0xFF));
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((session >> (8 * i)) & 0xFF));
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((body_len >> (8 * i)) & 0xFF));
  return out;
}

}  // namespace

UVPP_TEST(p2p_udp, dispatch_order_stun_passthrough_and_private_types) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<UdpMainSocket> a;
  std::shared_ptr<UdpMainSocket> b;
  uvpp_test::Guarded<Snap> snap;
  uvpp_test::Cell<int> selected_port{0};

  fixture.RunInLoopSync([&]() {
    UdpMainSocketOptions options;
    options.bind_address = Endpoint::LoopbackIpv4(0);
    options.on_port_selected = [&](std::uint16_t port) { selected_port = port; };
    auto root_loop = fixture.loop();
    auto a_created = UdpMainSocket::Create(root_loop, options);
    CHECK(a_created.has_value());
    auto b_created = UdpMainSocket::Create(root_loop, options);
    CHECK(b_created.has_value());
    if (!a_created || !b_created) return;
    a = *a_created;
    b = *b_created;
    CHECK_EQ(selected_port.get(), static_cast<int>(b->port()));
    CHECK(b->port() > 0);

    b->SetStunSink([&](const Endpoint&, std::span<const std::uint8_t> packet) {
      snap.with([&](Snap& s) {
        ++s.stun;
        s.stun_bytes = Str(packet);
      });
    });
    b->SetSink(UvnpMsgType::kBinder, [&](const Endpoint&, std::span<const std::uint8_t> p) {
      snap.with([&](Snap& s) {
        ++s.binder;
        s.binder_bytes = Str(p);
      });
    });
    b->SetSink(UvnpMsgType::kProbePing, [&](const Endpoint&, std::span<const std::uint8_t> p) {
      snap.with([&](Snap& s) {
        ++s.probe;
        s.probe_bytes = Str(p);
      });
    });
    b->SetSink(UvnpMsgType::kP2pNegotiate,
               [&](const Endpoint&, std::span<const std::uint8_t> p) {
                 snap.with([&](Snap& s) {
                   ++s.negotiate;
                   s.negotiate_bytes = Str(p);
                 });
               });
    b->SetSink(UvnpMsgType::kKcpPayload, [&](const Endpoint&, std::span<const std::uint8_t> p) {
      snap.with([&](Snap& s) {
        ++s.kcp;
        s.kcp_bytes = Str(p);
      });
    });
    b->SetSink(UvnpMsgType::kQuicPayload, [&](const Endpoint&, std::span<const std::uint8_t> p) {
      snap.with([&](Snap& s) {
        ++s.quic;
        s.quic_bytes = Str(p);
      });
    });
    b->SetSignalingSink([&](const Endpoint&, std::span<const std::uint8_t> p) {
      snap.with([&](Snap& s) {
        ++s.signaling;
        s.signaling_bytes = Str(p);
      });
    });

    const auto to = b->local_endpoint();
    // Malformed / unknown traffic first, then all valid classes, so waiting for
    // the final valid callback also guarantees earlier packets were processed.
    CHECK_EQ(a->SendRaw(to, "UV"), 0);                       // too_short
    CHECK_EQ(a->SendRaw(to, "NOT-A-UVNP-STUN-PACKET-XXXX"), 0);  // unknown_magic
    CHECK_EQ(a->SendRaw(to, RawHeader(2, 1, 0, 0, 4)), 0);   // malformed body_len
    CHECK_EQ(a->SendRaw(to, RawHeader(2, 0x7f, 0, 0, 0)), 0);  // unknown_type
    CHECK_EQ(a->SendRaw(to, RawHeader(9, 1, 0, 0, 0)), 0);   // unsupported version

    std::string stun(20, '\0');
    stun[0] = 0x21;
    stun[1] = 0x12;
    stun[2] = static_cast<char>(0xA4);
    stun[3] = 0x42;
    stun[19] = 0x7F;
    CHECK_EQ(a->SendRaw(to, stun), 0);

    uvpp::UvnpBinderMessage binder;
    binder.session_id = 0x1111111111111111ull;
    binder.txid = 0x2222;
    binder.challenge = 0x3333;
    binder.priority = 9;
    binder.nonce = 4;
    auto binder_packet = uvpp::EncodeUvnpBinder(binder);
    CHECK(binder_packet.has_value());
    CHECK_EQ(a->SendPacket(to, *binder_packet), 0);

    uvpp::UvnpProbeMessage probe;
    probe.session_id = binder.session_id;
    probe.path_id = 0x00010002u;
    probe.txid = 0x4444;
    probe.challenge = 0x5555;
    probe.payload.assign(32, 'p');
    std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes> mac{};
    mac.fill(0xAA);
    auto probe_packet = uvpp::EncodeUvnpProbe(probe, mac);
    CHECK(probe_packet.has_value());
    CHECK_EQ(a->SendPacket(to, *probe_packet), 0);

    auto v2_offer = uvpp::EncodeUvnpNegotiationPacket(OfferV2(binder.session_id));
    CHECK(v2_offer.has_value());
    CHECK_EQ(a->SendPacket(to, *v2_offer), 0);

    P2pOffer v1_offer = OfferV2(0x9999);
    v1_offer.version = uvpp::kP2pNegotiationVersion;
    auto v1_packet = uvpp::EncodeP2pOffer(v1_offer);
    CHECK(v1_packet.has_value());
    CHECK_EQ(a->SendPacket(to, *v1_packet), 0);

    CHECK_EQ(a->SendPrivate(to, UvnpMsgType::kKcpPayload, binder.session_id, 0,
                            std::span<const std::uint8_t>(
                                reinterpret_cast<const std::uint8_t*>("kcp-body"), 8)),
             0);
    CHECK_EQ(a->SendPrivate(to, UvnpMsgType::kQuicPayload, binder.session_id, 0,
                            std::span<const std::uint8_t>(
                                reinterpret_cast<const std::uint8_t*>("quic-body"), 9)),
             0);

    const std::string sig_body = "sig";
    auto sig_packet = uvpp::EncodeUvnpPacket(
        UvnpMsgType::kSignalingFirst, binder.session_id, uvpp::kUvnpFlagProtobuf,
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(sig_body.data()),
                                      sig_body.size()));
    CHECK(sig_packet.has_value());
    CHECK_EQ(a->SendPacket(to, *sig_packet), 0);
  });

  CHECK(uvpp_test::WaitFor([&]() {
    return snap.with([](const Snap& s) {
      return s.stun == 1 && s.binder == 1 && s.probe == 1 && s.negotiate == 2 && s.kcp == 1 &&
             s.quic == 1 && s.signaling == 1;
    });
  }));

  snap.with([&](const Snap& s) {
    CHECK_EQ(s.stun, std::uint64_t{1});
    CHECK_EQ(s.stun_bytes.size(), std::size_t{20});
    CHECK_EQ(s.stun_bytes[0], 0x21);
    CHECK_EQ(s.stun_bytes[3], 0x42);
    CHECK_EQ(static_cast<unsigned char>(s.stun_bytes[19]), 0x7Fu);
    CHECK_EQ(s.binder, std::uint64_t{1});
    auto header = uvpp::ParseUvnpHeader(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(s.binder_bytes.data()), s.binder_bytes.size()));
    CHECK(header.has_value());
    CHECK_EQ(static_cast<int>(header->type), static_cast<int>(UvnpMsgType::kBinder));
    CHECK_EQ(s.binder_bytes.size(), std::size_t{44});
    CHECK_EQ(s.negotiate, std::uint64_t{2});
    CHECK(s.negotiate_bytes.size() > 20);
    // Data plane: the whole outer header is the 2-byte prefix.
    CHECK_EQ(s.kcp_bytes.size(), std::size_t{2 + 8});
    CHECK_EQ(static_cast<unsigned char>(s.kcp_bytes[0]), 0xA5);
    CHECK_EQ(static_cast<unsigned char>(s.kcp_bytes[1]), 0x04);
    CHECK_EQ(s.quic_bytes.size(), std::size_t{2 + 9});
    CHECK_EQ(static_cast<unsigned char>(s.quic_bytes[0]), 0xA5);
    CHECK_EQ(static_cast<unsigned char>(s.quic_bytes[1]), 0x05);
    CHECK_EQ(s.quic_bytes.substr(2), std::string("quic-body"));
    CHECK_EQ(s.signaling_bytes.size(), std::size_t{23});
  });

  UdpMainSocketStats stats{};
  fixture.RunInLoopSync([&]() {
    stats = b->stats();
    CHECK_EQ(b->SendRaw(Endpoint(), "x"), UV_EINVAL);
    CHECK_EQ(b->SendPrivate(b->local_endpoint(), UvnpMsgType::kP2pNegotiate, 1, 0,
                            std::span<const std::uint8_t>()),
             UV_EINVAL);
    a->Close();
    b->Close();
    a.reset();
    b.reset();
  });
  CHECK_EQ(stats.stun, std::uint64_t{1});
  CHECK_EQ(stats.binder, std::uint64_t{1});
  CHECK_EQ(stats.probe, std::uint64_t{1});
  CHECK_EQ(stats.negotiate, std::uint64_t{2});
  CHECK_EQ(stats.kcp, std::uint64_t{1});
  CHECK_EQ(stats.quic, std::uint64_t{1});
  CHECK_EQ(stats.signaling, std::uint64_t{1});
  CHECK_EQ(stats.too_short, std::uint64_t{1});
  CHECK_EQ(stats.unknown_magic, std::uint64_t{1});
  CHECK_EQ(stats.malformed, std::uint64_t{1});
  CHECK_EQ(stats.unknown_type, std::uint64_t{1});
  CHECK_EQ(stats.unsupported, std::uint64_t{1});
  CHECK_EQ(stats.rate_limited, std::uint64_t{0});
  CHECK_EQ(stats.dropped_no_sink, std::uint64_t{0});
  CHECK_EQ(stats.port_rotations, std::uint32_t{0});
  CHECK_EQ(stats.send_failures, std::uint64_t{0});
}

UVPP_TEST(p2p_udp, global_and_per_source_rate_limits_drop_flood_before_sinks) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<UdpMainSocket> sender;
  std::shared_ptr<UdpMainSocket> limited;
  uvpp_test::Cell<int> stun_seen{0};

  fixture.RunInLoopSync([&]() {
    auto send_opts = UdpMainSocketOptions{};
    send_opts.bind_address = Endpoint::LoopbackIpv4(0);
    auto s = UdpMainSocket::Create(fixture.loop(), send_opts);
    CHECK(s.has_value());
    if (!s) return;
    sender = *s;

    UdpMainSocketOptions opts;
    opts.bind_address = Endpoint::LoopbackIpv4(0);
    opts.global_rate_per_second = 1.0;
    opts.global_burst = 2.0;
    opts.per_source_rate_per_second = 0.0;  // per-source bucket disabled here
    auto receiver = UdpMainSocket::Create(fixture.loop(), opts);
    CHECK(receiver.has_value());
    if (!receiver) return;
    limited = *receiver;
    limited->SetStunSink([&](const Endpoint&, std::span<const std::uint8_t>) {
      stun_seen = stun_seen.get() + 1;
    });

    std::string stun(20, '\0');
    stun[0] = 0x21;
    stun[1] = 0x12;
    stun[2] = static_cast<char>(0xA4);
    stun[3] = 0x42;
    const auto to = limited->local_endpoint();
    for (int i = 0; i < 8; ++i) CHECK_EQ(sender->SendRaw(to, stun), 0);
  });

  CHECK(uvpp_test::WaitFor([&]() { return stun_seen.get() == 2; }));
  std::uint64_t datagrams = 0;
  CHECK(uvpp_test::WaitFor([&]() {
    fixture.RunInLoopSync([&]() { datagrams = limited->stats().datagrams; });
    return datagrams >= 8;
  }));
  UdpMainSocketStats stats{};
  fixture.RunInLoopSync([&]() {
    stats = limited->stats();
    limited->Close();
    limited.reset();
  });
  CHECK_EQ(stun_seen.get(), 2);
  CHECK_EQ(stats.stun, std::uint64_t{2});
  CHECK_GE(stats.rate_limited, std::uint64_t{6});
  CHECK_EQ(stats.per_source_limited, std::uint64_t{0});

  // Per-source bucket only (global disabled).
  std::shared_ptr<UdpMainSocket> per_source;
  uvpp_test::Cell<int> per_source_seen{0};
  fixture.RunInLoopSync([&]() {
    UdpMainSocketOptions opts;
    opts.bind_address = Endpoint::LoopbackIpv4(0);
    opts.global_rate_per_second = 0.0;
    opts.per_source_rate_per_second = 1.0;
    opts.per_source_burst = 2.0;
    auto receiver = UdpMainSocket::Create(fixture.loop(), opts);
    CHECK(receiver.has_value());
    if (!receiver) return;
    per_source = *receiver;
    per_source->SetStunSink([&](const Endpoint&, std::span<const std::uint8_t>) {
      per_source_seen = per_source_seen.get() + 1;
    });
    std::string stun(20, '\0');
    stun[0] = 0x21;
    stun[1] = 0x12;
    stun[2] = static_cast<char>(0xA4);
    stun[3] = 0x42;
    for (int i = 0; i < 6; ++i) {
      CHECK_EQ(sender->SendRaw(per_source->local_endpoint(), stun), 0);
    }
  });
  CHECK(uvpp_test::WaitFor([&]() { return per_source_seen.get() == 2; }));
  datagrams = 0;
  CHECK(uvpp_test::WaitFor([&]() {
    fixture.RunInLoopSync([&]() { datagrams = per_source->stats().datagrams; });
    return datagrams >= 6;
  }));
  UdpMainSocketStats ps_stats{};
  fixture.RunInLoopSync([&]() {
    ps_stats = per_source->stats();
    per_source->Close();
    per_source.reset();
    sender->Close();
    sender.reset();
  });
  CHECK_EQ(per_source_seen.get(), 2);
  CHECK_EQ(ps_stats.stun, std::uint64_t{2});
  CHECK_GE(ps_stats.per_source_limited, std::uint64_t{4});
  CHECK_EQ(ps_stats.rate_limited, std::uint64_t{0});
}

UVPP_TEST(p2p_udp, port_conflict_rotates_and_reports_final_port) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<UdpMainSocket> holder;
  std::shared_ptr<UdpMainSocket> rotated;
  uvpp_test::Cell<int> reported{0};
  std::uint16_t held_port = 0;
  std::uint16_t final_port = 0;
  std::uint32_t rotations = 0;

  fixture.RunInLoopSync([&]() {
    UdpMainSocketOptions base;
    base.bind_address = Endpoint::LoopbackIpv4(0);
    auto first = UdpMainSocket::Create(fixture.loop(), base);
    CHECK(first.has_value());
    if (!first) return;
    holder = *first;
    held_port = holder->port();

    UdpMainSocketOptions conflict;
    conflict.bind_address = Endpoint::LoopbackIpv4(held_port);
    conflict.fallback_port_count = 16;
    conflict.fallback_port_start = held_port >= 65000 ? 1024 : static_cast<std::uint16_t>(held_port + 1);
    conflict.on_port_selected = [&](std::uint16_t p) { reported = p; };
    auto second = UdpMainSocket::Create(fixture.loop(), conflict);
    CHECK(second.has_value());
    if (!second) return;
    rotated = *second;
    final_port = rotated->port();
    rotations = rotated->stats().port_rotations;
    CHECK(final_port != held_port);
    CHECK_EQ(reported.get(), static_cast<int>(final_port));
    CHECK(rotations > 0u);
    CHECK(rotated->bound());

    // Invalid option validation failures.
    UdpMainSocketOptions invalid;
    CHECK(IsError(UdpMainSocket::Create(nullptr, invalid), UV_EINVAL));
    invalid = UdpMainSocketOptions{};
    invalid.bind_address = Endpoint();
    CHECK(IsError(UdpMainSocket::Create(fixture.loop(), invalid), UV_EINVAL));
    invalid = UdpMainSocketOptions{};
    invalid.bind_address = Endpoint::LoopbackIpv4(0);
    invalid.global_rate_per_second = 10.0;
    invalid.global_burst = 0.0;
    CHECK(IsError(UdpMainSocket::Create(fixture.loop(), invalid), UV_EINVAL));
    invalid = UdpMainSocketOptions{};
    invalid.bind_address = Endpoint::LoopbackIpv4(0);
    invalid.fallback_port_count = 2000;
    CHECK(IsError(UdpMainSocket::Create(fixture.loop(), invalid), UV_EINVAL));

    holder->Close();
    rotated->Close();
    holder.reset();
    rotated.reset();
  });
  CHECK(held_port != final_port);
  CHECK(rotations > 0u);
  CHECK_EQ(reported.get(), static_cast<int>(final_port));
}
// The data plane's dispatch rule is exact: a datagram is routed to the KCP or
// QUIC sink only when it starts with `0xA5` and the matching type byte, STUN only
// when it starts with the standard cookie, and nothing else is ever attributed to
// either.  The oracle below re-derives the expected class from the same bytes.
UVPP_TEST(p2p_udp, data_prefix_dispatch_is_exact_and_three_bytes_is_the_minimum) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  std::shared_ptr<UdpMainSocket> a;
  std::shared_ptr<UdpMainSocket> b;
  uvpp_test::Guarded<Snap> snap;

  fixture.RunInLoopSync([&]() {
    UdpMainSocketOptions options;
    options.bind_address = Endpoint::LoopbackIpv4(0);
    auto a_created = UdpMainSocket::Create(fixture.loop(), options);
    auto b_created = UdpMainSocket::Create(fixture.loop(), options);
    CHECK(a_created.has_value());
    CHECK(b_created.has_value());
    if (!a_created || !b_created) return;
    a = *a_created;
    b = *b_created;
    b->SetStunSink([&](const Endpoint&, std::span<const std::uint8_t>) {
      snap.with([](Snap& s) { ++s.stun; });
    });
    b->SetSink(UvnpMsgType::kKcpPayload,
               [&](const Endpoint&, std::span<const std::uint8_t>) {
                 snap.with([](Snap& s) { ++s.kcp; });
               });
    b->SetSink(UvnpMsgType::kQuicPayload,
               [&](const Endpoint&, std::span<const std::uint8_t>) {
                 snap.with([](Snap& s) { ++s.quic; });
               });
    b->SetSink(UvnpMsgType::kBinder, [&](const Endpoint&, std::span<const std::uint8_t>) {
      snap.with([](Snap& s) { ++s.binder; });
    });
    b->SetSink(UvnpMsgType::kProbePing, [&](const Endpoint&, std::span<const std::uint8_t>) {
      snap.with([](Snap& s) { ++s.probe; });
    });
    b->SetSignalingSink([&](const Endpoint&, std::span<const std::uint8_t>) {
      snap.with([](Snap& s) { ++s.signaling; });
    });
  });

  // Three bytes - prefix, type, one payload byte - is the smallest legal data
  // datagram; the 20-byte minimum belongs to the control header only.
  fixture.RunInLoopSync([&]() {
    const std::string shortest("\xA5\x04\x00", 3);
    CHECK_EQ(a->SendRaw(b->local_endpoint(), shortest), 0);
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return snap.with([](const Snap& s) { return s.kcp; }) == 1;
  }, 5s));

  std::mt19937 rng(0xC0FFEEu);
  constexpr int kTotal = 1000;
  constexpr int kChunk = 100;
  std::uint64_t expect_stun = 0;
  std::uint64_t expect_kcp = 0;
  std::uint64_t expect_quic = 0;
  for (int sent = 0; sent < kTotal; sent += kChunk) {
    fixture.RunInLoopSync([&]() {
      for (int i = 0; i < kChunk; ++i) {
        std::uniform_int_distribution<int> len_dist(20, 64);
        std::string pkt(static_cast<std::size_t>(len_dist(rng)), '\0');
        for (auto& ch : pkt) ch = static_cast<char>(rng() & 0xFFu);
        // Never emit a genuine control header: that is a different shape with its
        // own parser and is outside what this test pins down.
        if (pkt.size() >= 4 && pkt.compare(0, 4, "UVNP") == 0) pkt[0] = '\0';
        const auto first = static_cast<unsigned char>(pkt[0]);
        const auto second = static_cast<unsigned char>(pkt[1]);
        const auto third = static_cast<unsigned char>(pkt[2]);
        const auto fourth = static_cast<unsigned char>(pkt[3]);
        if (first == 0x21 && second == 0x12 && third == 0xA4 && fourth == 0x42) {
          ++expect_stun;
        } else if (first == uvpp::kUvnpDataPrefix && second == 0x04) {
          ++expect_kcp;
        } else if (first == uvpp::kUvnpDataPrefix && second == 0x05) {
          ++expect_quic;
        }
        CHECK_EQ(a->SendRaw(b->local_endpoint(), pkt), 0);
      }
    });
    // Let the receiver loop drain one chunk before the next, so nothing is lost
    // to the socket buffer and the counts stay exact.
    std::this_thread::sleep_for(2ms);
  }

  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    return snap.with([&](const Snap& s) {
      return s.stun == expect_stun && s.kcp == expect_kcp + 1 && s.quic == expect_quic;
    });
  }, 10s));

  fixture.RunInLoopSync([&]() {
    const auto s = snap.with([](const Snap& c) { return c; });
    CHECK_EQ(s.stun + s.kcp + s.quic, expect_stun + expect_kcp + expect_quic + 1);
    // The random body never produced a control packet, so the control sinks must
    // have stayed silent: nothing outside the two markers reached them.
    CHECK_EQ(s.binder + s.probe + s.signaling, std::uint64_t{0});
    const auto stats = b->stats();
    CHECK_EQ(stats.kcp, expect_kcp + 1);
    CHECK_EQ(stats.quic, expect_quic);
    CHECK_EQ(stats.stun, expect_stun);
  });

  fixture.RunInLoopSync([&]() {
    a->Close();
    b->Close();
    a.reset();
    b.reset();
  });
}

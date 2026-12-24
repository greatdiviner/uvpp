// v4.08: KCP data plane over UdpMainSocket (TYPE_KCP_PAYLOAD): AEAD/PlainTag
// end-to-end, raw compatibility, hub-level migration and optional built-in FEC
// (loss recovery + tampered shards rejected before the FEC decoder).
//
// SPDX-License-Identifier: MIT

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
constexpr bool kKcpFecCompiled = true;
#else
constexpr bool kKcpFecCompiled = false;
#endif

using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::KcpAuthProvider;
using uvpp::KcpMode;
using uvpp::KcpOptions;
using uvpp::KcpMigrationOptions;
using uvpp::LoopThread;
using uvpp::P2pAeadAuthProvider;
using uvpp::Task;
using uvpp_test::Cell;
using uvpp_test::Text;
using namespace uvpp::p2p;

struct Outcome {
  Cell<int> done{-1};
  Text text;
};

Task<void> EchoOnce(std::shared_ptr<uvpp::KcpStream> stream, std::size_t expected,
                    Outcome* out) {
  while (out->text.size() < expected) {
    auto chunk = co_await stream->Read();
    if (!chunk) {
      out->done = chunk.error();
      co_return;
    }
    out->text.append(chunk->data(), chunk->size());
  }
  const std::string echoed = out->text.str();
  auto written = co_await stream->Write(std::string_view(echoed));
  if (!written) {
    out->done = written.error();
    co_return;
  }
  out->done = 0;
}

Task<void> WriteMsg(std::shared_ptr<uvpp::KcpStream> stream, std::string msg, Cell<int>* status) {
  auto written = co_await stream->Write(std::string_view(msg));
  *status = written ? 0 : written.error();
}

std::shared_ptr<P2pAeadAuthProvider> MakeProvider(std::uint8_t seed = 0x5A) {
  std::array<std::uint8_t, 32> base{};
  for (std::size_t i = 0; i < base.size(); ++i) {
    base[i] = static_cast<std::uint8_t>(seed + i);
  }
  auto provider = P2pAeadAuthProvider::Create(base);
  CHECK(provider.has_value());
  return *provider;
}

KcpOptions TestConfig() {
  KcpOptions cfg = KcpOptions::Preset(KcpMode::kFast3);
  cfg.interval_ms = 10;
  cfg.send_window = 64;
  cfg.recv_window = 64;
  return cfg;
}

P2pKcpOptions BaseOptions(const Endpoint& peer, std::uint32_t conv,
                          std::shared_ptr<KcpAuthProvider> provider) {
  P2pKcpOptions o;
  o.peer = peer;
  o.peer_id = "peer-pax";
  o.session_token = "tok-session-1";
  o.conv = conv;
  o.session_tag = 0xCAFEBABEu;
  o.udp_session_id = 0x123456789ABCDEF0ull;
  o.config = TestConfig();
  o.provider = std::move(provider);
  return o;
}

struct Pair {
  std::shared_ptr<UdpMainSocket> sock_a;
  std::shared_ptr<UdpMainSocket> sock_b;
  std::shared_ptr<P2pKcpHub> hub_a;
  std::shared_ptr<P2pKcpHub> hub_b;
  Endpoint ep_a;
  Endpoint ep_b;
};

void RunEchoMode(bool payload_auth, bool plain_tag, const std::string& label,
                 bool large = false, bool fec = false) {
  LoopThread thread("uvpp.p2p.kcp." + label);
  CHECK_EQ(thread.Start(), 0);
  const std::uint32_t conv = 0x0ABC1234u;
  auto provider_a = payload_auth ? MakeProvider(0x31) : nullptr;
  auto provider_b = payload_auth ? MakeProvider(0x31) : nullptr;
  std::shared_ptr<P2pKcpTransport> a;
  std::shared_ptr<P2pKcpTransport> b;
  Outcome echo;
  Cell<int> written{-1};
  const std::string payload = large ? std::string(3200, 'L') : std::string("hello-kcp-data-plane");

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UdpMainSocketOptions uo;
    uo.bind_address = Endpoint::LoopbackIpv4(0);
    auto sa = UdpMainSocket::Create(thread.loop(), uo);
    auto sb = UdpMainSocket::Create(thread.loop(), uo);
    CHECK(sa.has_value());
    CHECK(sb.has_value());
    auto hub_a = P2pKcpHub::Create(thread.loop(), *sa);
    auto hub_b = P2pKcpHub::Create(thread.loop(), *sb);
    CHECK(hub_a.has_value());
    CHECK(hub_b.has_value());
    CHECK((*sa)->local_endpoint() != (*sb)->local_endpoint());

    P2pKcpOptions oa = BaseOptions((*sb)->local_endpoint(), conv,
                                   std::shared_ptr<KcpAuthProvider>(provider_a));
    P2pKcpOptions ob = BaseOptions((*sa)->local_endpoint(), conv,
                                   std::shared_ptr<KcpAuthProvider>(provider_b));
    if (!payload_auth) {
      oa.provider = nullptr;
      ob.provider = nullptr;
      oa.session_token.clear();
      ob.session_token.clear();
      oa.peer_id = "peer-tag";
      ob.peer_id = "peer-tag";
      oa.session_tag = 0x01020304u;
      ob.session_tag = 0x01020304u;
      oa.migration.payload_auth = false;
      ob.migration.payload_auth = false;
      oa.migration.kcp_plain_auto_migrate = plain_tag;
      ob.migration.kcp_plain_auto_migrate = plain_tag;
    }
    if (fec) {
      oa.fec.enabled = true;
      ob.fec.enabled = true;
      oa.fec.data_shards = 2;
      ob.fec.data_shards = 2;
      oa.fec.parity_shards = 1;
      ob.fec.parity_shards = 1;
      oa.fec.flush_interval = 15ms;
      ob.fec.flush_interval = 15ms;
    }
    auto ta = (*hub_a)->Open(oa);
    auto tb = (*hub_b)->Open(ob);
    CHECK(ta.has_value());
    CHECK(tb.has_value());
    a = *ta;
    b = *tb;
    CHECK_EQ(a->conv(), conv);
    CHECK_EQ(a->fec_enabled(), fec);
    CHECK_EQ(b->fec_enabled(), fec);

    UVPP_GO(thread.loop(), EchoOnce(b->stream(), payload.size(), &echo));
    UVPP_GO(thread.loop(), WriteMsg(a->stream(), payload, &written));
    (void)hub_a;
    (void)hub_b;
  }));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return written != -1 && echo.done != -1; }, 10s));
  CHECK_EQ(written.get(), 0);
  CHECK_EQ(echo.done.get(), 0);
  CHECK_EQ(echo.text.str(), payload);
  CHECK_TRUE(uvpp_test::WaitFor([&]() {
    bool ok = false;
    thread.RunInLoopSync([&]() {
      if (payload_auth) {
        ok = a->migration_stats().secure_packets > 0 &&
             b->migration_stats().secure_packets > 0;
      } else if (plain_tag) {
        ok = a->migration_stats().tag_packets > 0 && b->migration_stats().tag_packets > 0;
      } else {
        ok = true;
      }
    });
    return ok;
  }, 5s));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    if (payload_auth) {
      CHECK_TRUE(a->migration_stats().secure_packets > 0);
      CHECK_TRUE(b->migration_stats().secure_packets > 0);
    } else if (plain_tag) {
      CHECK_TRUE(a->migration_stats().tag_packets > 0);
      CHECK_TRUE(b->migration_stats().tag_packets > 0);
    }
    if (fec) {
      const auto sa = a->fec_stats();
      const auto sb = b->fec_stats();
      const bool fec_ok = sa.groups_sent > 0 && sb.shards_received >= 3 &&
                          sb.groups_delivered > 0 && sb.auth_failed == 0;
      CHECK_TRUE(fec_ok);
    }
    a->stream()->Abort();
    b->stream()->Abort();
  }));
}

}  // namespace

UVPP_TEST(p2p_kcp, aead_end_to_end_over_shared_udp_socket) {
  RunEchoMode(true, false, "aead", false, false);
}

UVPP_TEST(p2p_kcp, plain_tag_end_to_end_and_raw_legacy_compatibility) {
  RunEchoMode(false, true, "tag", false, false);
  RunEchoMode(false, false, "raw", false, false);
}

UVPP_TEST(p2p_kcp, fec_end_to_end_and_open_validation) {
#if defined(UVPP_HAS_KCP_FEC) && UVPP_HAS_KCP_FEC
  RunEchoMode(true, false, "fec", true, true);
#else
  // FEC compiled out: enabling it must be rejected and the non-FEC path still works.
  RunEchoMode(true, false, "aead-no-fec", false, false);
#endif

  LoopThread thread("uvpp.p2p.kcp.validation");
  CHECK_EQ(thread.Start(), 0);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UdpMainSocketOptions uo;
    uo.bind_address = Endpoint::LoopbackIpv4(0);
    auto sock = UdpMainSocket::Create(thread.loop(), uo);
    CHECK(sock.has_value());
    auto hub = P2pKcpHub::Create(thread.loop(), *sock);
    CHECK(hub.has_value());
    auto provider = MakeProvider(0x44);
    P2pKcpOptions base = BaseOptions(Endpoint::LoopbackIpv4(9999), 0x00001234u, provider);
    P2pKcpOptions bad = base;
    if constexpr (kKcpFecCompiled) {
    // payload_auth required for FEC.
    bad = base;
    bad.fec.enabled = true;
    bad.migration.payload_auth = false;
    CHECK_EQ(((*hub)->Open(bad)).error(), UV_EACCES);
    bad = base;
    bad.fec.enabled = true;
    bad.fec.data_shards = 1;
    CHECK_EQ(((*hub)->Open(bad)).error(), UV_EINVAL);
    bad = base;
    bad.fec.enabled = true;
    bad.fec.parity_shards = 2;
    CHECK_EQ(((*hub)->Open(bad)).error(), UV_ENOTSUP);
    bad = base;
    bad.fec.enabled = true;
    bad.fec.flush_interval = 0ms;
    CHECK_EQ(((*hub)->Open(bad)).error(), UV_EINVAL);
    }
    bad = base;
    bad.fec.enabled = true;
    bad.fec.data_shards = 2;
    bad.fec.parity_shards = 1;
    if constexpr (!kKcpFecCompiled) CHECK_EQ(((*hub)->Open(bad)).error(), UV_ENOTSUP);
    bad = base;
    bad.provider = nullptr;
    CHECK_EQ(((*hub)->Open(bad)).error(), UV_EINVAL);
    bad = base;
    bad.session_token.clear();
    CHECK_EQ(((*hub)->Open(bad)).error(), UV_EACCES);
    bad = base;
    bad.peer = Endpoint{};
    CHECK_EQ(((*hub)->Open(bad)).error(), UV_EINVAL);

    auto ok = (*hub)->Open(base);
    CHECK(ok.has_value());
    CHECK_EQ(((*hub)->Open(base)).error(), UV_EADDRINUSE);
    CHECK_EQ((*hub)->session_count(), std::size_t{1});
    (*ok)->stream()->Abort();

    // Optional registry activation uses the committed conv/tag/token identity.
    auto reg = uvpp::KcpSessionRegistry::Create();
    CHECK(reg.has_value());
    auto reg_opts = base;
    reg_opts.conv = 0x00005678u;
    reg_opts.registry = *reg;
    auto with_reg = (*hub)->Open(reg_opts);
    CHECK(with_reg.has_value());
    auto active = (*reg)->FindActive(0x00005678u);
    CHECK(active.has_value());
    CHECK_EQ(active->peer_id, std::string("peer-pax"));
    CHECK_EQ(active->session_tag, std::uint32_t{0xCAFEBABEu});
    CHECK_EQ(active->session_token, std::string("tok-session-1"));
    (*with_reg)->stream()->Abort();
  }));
}

UVPP_TEST(p2p_kcp, hub_authenticated_migration_redirects_ack_to_new_endpoint) {
  LoopThread thread("uvpp.p2p.kcp.migrate");
  CHECK_EQ(thread.Start(), 0);
  const std::uint32_t conv = 0x0DDC0FFEu;
  const std::uint32_t tag = 0x55667788u;
  auto provider_a = MakeProvider(0x61);
  auto provider_b = MakeProvider(0x61);
  auto provider_c = MakeProvider(0x61);
  std::shared_ptr<P2pKcpTransport> a;
  std::shared_ptr<P2pKcpTransport> b;
  std::shared_ptr<P2pKcpTransport> c;
  std::shared_ptr<UdpMainSocket> sock_a;
  std::shared_ptr<UdpMainSocket> sock_c;
  Outcome echo;
  Cell<int> written{-1};
  Cell<int> c_written{-1};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    UdpMainSocketOptions uo;
    uo.bind_address = Endpoint::LoopbackIpv4(0);
    auto sa = UdpMainSocket::Create(thread.loop(), uo);
    auto sb = UdpMainSocket::Create(thread.loop(), uo);
    auto sc = UdpMainSocket::Create(thread.loop(), uo);
    if (sa.has_value()) sock_a = *sa;
    CHECK(sa.has_value());
    CHECK(sb.has_value());
    CHECK(sc.has_value());
    sock_c = *sc;
    auto hub_a = P2pKcpHub::Create(thread.loop(), *sa);
    auto hub_b = P2pKcpHub::Create(thread.loop(), *sb);
    CHECK(hub_a.has_value());
    CHECK(hub_b.has_value());

    // Both peers share the same peer_id/session token as required by the AAD.
    auto oa = BaseOptions((*sb)->local_endpoint(), conv,
                          std::shared_ptr<KcpAuthProvider>(provider_a));
    auto ob = BaseOptions((*sa)->local_endpoint(), conv,
                          std::shared_ptr<KcpAuthProvider>(provider_b));
    oa.session_tag = tag;
    ob.session_tag = tag;
    auto ta = (*hub_a)->Open(oa);
    auto tb = (*hub_b)->Open(ob);
    CHECK(ta.has_value());
    CHECK(tb.has_value());
    a = *ta;
    b = *tb;
    UVPP_GO(thread.loop(),
            EchoOnce(b->stream(), std::string("migrate-seed").size(), &echo));
    UVPP_GO(thread.loop(), WriteMsg(a->stream(), "migrate-seed", &written));
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return written != -1 && echo.done != -1; }, 10s));
  CHECK_EQ(echo.done.get(), 0);

  // New endpoint C (same conv/tag/key/peer identity) sends enough KCP segments
  // so its sequence advances past what A observed from B; A must authenticate,
  // accept the migration and redirect ACKs to C.
  std::shared_ptr<P2pKcpHub> hub_c_keep;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto hub_c = P2pKcpHub::Create(thread.loop(), sock_c);
    CHECK(hub_c.has_value());
    hub_c_keep = *hub_c;
    auto oc = BaseOptions(sock_a->local_endpoint(), conv,
                          std::shared_ptr<KcpAuthProvider>(MakeProvider(0x61)));
    oc.session_tag = tag;
    auto tc = hub_c_keep->Open(oc);
    CHECK(tc.has_value());
    c = *tc;
    std::string big(6000, 'M');
    UVPP_GO(thread.loop(), WriteMsg(c->stream(), std::move(big), &c_written));
  }));
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return a->migration_stats().migrate_secure > 0; }, 10s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    a->stream()->Abort();
    b->stream()->Abort();
    if (c) c->stream()->Abort();
    hub_c_keep.reset();
  }));
}

UVPP_TEST(p2p_kcp, fec_codec_recovers_dropped_shard_and_rejects_tampered_before_decode) {
  if constexpr (!kKcpFecCompiled) { CHECK_TRUE(true); return; }
  auto provider = MakeProvider(0x77);
  P2pKcpFecOptions opts;
  opts.enabled = true;
  opts.data_shards = 4;
  opts.parity_shards = 1;
  opts.max_shard_bytes = 256;
  const std::uint32_t conv = 0x11223344u;
  const std::uint32_t gid = 7;
  std::vector<std::string> originals = {"alpha", "bravo-longer", "charlie-1234", "delta"};
  std::vector<std::string_view> views;
  for (const auto& s : originals) views.push_back(s);
  auto bodies = EncodeP2pKcpFecGroup(conv, gid, opts, provider, "tok-fec", views);
  CHECK(bodies.has_value());
  CHECK_EQ(bodies->size(), std::size_t{5});
  for (const auto& body : *bodies) {
    CHECK(body.size() > 24);
    CHECK_EQ(static_cast<std::uint8_t>(body[4]), static_cast<std::uint8_t>('U'));
    CHECK_EQ(static_cast<std::uint8_t>(body[5]), static_cast<std::uint8_t>('F'));
    CHECK_EQ(static_cast<std::uint8_t>(body[6]), static_cast<std::uint8_t>('E'));
    CHECK_EQ(static_cast<std::uint8_t>(body[7]), static_cast<std::uint8_t>('C'));
  }
  const Endpoint from = Endpoint::LoopbackIpv4(4500);
  auto as_body = [](const std::string& s) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                         s.size());
  };

  // Drop data shard #1, deliver the rest out of order: parity recovers it.
  auto dec = P2pKcpFecDecoder::Create(conv, opts, provider, "tok-fec");
  CHECK(dec.has_value());
  auto r = (*dec)->AddBody(from, as_body((*bodies)[0]));
  CHECK(r.has_value());
  CHECK(r->empty());
  r = (*dec)->AddBody(from, as_body((*bodies)[3]));
  CHECK(r.has_value() && r->empty());
  r = (*dec)->AddBody(from, as_body((*bodies)[2]));
  CHECK(r.has_value() && r->empty());
  CHECK_EQ((*dec)->pending_groups(), std::size_t{1});
  r = (*dec)->AddBody(from, as_body((*bodies)[4]));
  CHECK(r.has_value());
  CHECK_EQ(r->size(), std::size_t{4});
  for (std::size_t i = 0; i < originals.size(); ++i) CHECK_EQ((*r)[i], originals[i]);
  auto stats = (*dec)->stats();
  CHECK_EQ(stats.groups_delivered, std::uint64_t{1});
  CHECK_EQ(stats.shards_recovered, std::uint64_t{1});
  CHECK_EQ(stats.auth_failed, std::uint64_t{0});
  CHECK_EQ((*dec)->pending_groups(), std::size_t{0});
  // Replaying a delivered shard is dropped without duplicating output.
  auto replay = (*dec)->AddBody(from, as_body((*bodies)[0]));
  CHECK(replay.has_value());
  CHECK(replay->empty());
  CHECK_TRUE((*dec)->stats().replay_dropped > 0);

  // Tampered shard is rejected at AEAD before entering FEC state.
  auto dec2 = P2pKcpFecDecoder::Create(conv, opts, provider, "tok-fec");
  CHECK(dec2.has_value());
  r = (*dec2)->AddBody(from, as_body((*bodies)[0]));
  CHECK(r.has_value() && r->empty());
  std::string tampered = (*bodies)[1];
  tampered[tampered.size() - 1] ^= 0x5A;
  auto bad = (*dec2)->AddBody(from, as_body(tampered));
  CHECK_EQ((bad).error(), UV_EACCES);
  CHECK_EQ((*dec2)->stats().auth_failed, std::uint64_t{1});
  CHECK_EQ((*dec2)->stats().shards_received, std::uint64_t{1});
  CHECK_EQ((*dec2)->pending_groups(), std::size_t{1});
  // Feed remaining genuine data + parity: group still recovers shard 1 from parity.
  r = (*dec2)->AddBody(from, as_body((*bodies)[2]));
  CHECK(r.has_value() && r->empty());
  r = (*dec2)->AddBody(from, as_body((*bodies)[3]));
  CHECK(r.has_value() && r->empty());
  r = (*dec2)->AddBody(from, as_body((*bodies)[4]));
  CHECK(r.has_value());
  CHECK_EQ(r->size(), std::size_t{4});
  for (std::size_t i = 0; i < originals.size(); ++i) CHECK_EQ((*r)[i], originals[i]);
  CHECK_EQ((*dec2)->stats().shards_received, std::uint64_t{4});
  CHECK_EQ((*dec2)->stats().shards_recovered, std::uint64_t{1});

  // Wrong key fails authentication; mixed endpoints never combine shards.
  auto wrong_provider = MakeProvider(0x99);
  auto dec3 = P2pKcpFecDecoder::Create(conv, opts, wrong_provider, "tok-fec");
  CHECK(dec3.has_value());
  CHECK_EQ(((*dec3)->AddBody(from, as_body((*bodies)[0]))).error(), UV_EACCES);
  CHECK_EQ((*dec3)->stats().shards_received, std::uint64_t{0});

  auto dec4 = P2pKcpFecDecoder::Create(conv, opts, provider, "tok-fec");
  CHECK(dec4.has_value());
  r = (*dec4)->AddBody(Endpoint::LoopbackIpv4(4501), as_body((*bodies)[0]));
  CHECK(r.has_value());
  CHECK_EQ(((*dec4)->AddBody(Endpoint::LoopbackIpv4(4502), as_body((*bodies)[1]))).error(),
           UV_EACCES);
  CHECK_EQ((*dec4)->pending_groups(), std::size_t{1});

  // Invalid options / payloads fail closed.
  P2pKcpFecOptions bad_opts = opts;
  bad_opts.data_shards = 1;
  CHECK_EQ((EncodeP2pKcpFecGroup(conv, gid, bad_opts, provider, "tok-fec", views)).error(),
           UV_EINVAL);
  bad_opts = opts;
  bad_opts.parity_shards = 2;
  CHECK_EQ((EncodeP2pKcpFecGroup(conv, gid, bad_opts, provider, "tok-fec", views)).error(),
           UV_ENOTSUP);
  CHECK_EQ((P2pKcpFecDecoder::Create(0, opts, provider, "tok-fec")).error(), UV_EINVAL);
  CHECK_EQ((P2pKcpFecDecoder::Create(conv, opts, nullptr, "tok-fec")).error(), UV_EACCES);
}

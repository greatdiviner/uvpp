// v4.16: KCP v2 (CONV64) frame, allocator, negotiation and authenticated demux.
//
// SPDX-License-Identifier: MIT

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::KcpAuthProvider;
using uvpp::KcpV2ControlMessage;
using uvpp::KcpV2ConvSpace;
using uvpp::KcpV2Demux;
using uvpp::KcpV2FrameOptions;
using uvpp::KcpV2HalfAllocator;
using uvpp::KcpV2Header;
using uvpp::KcpV2Keys;
using uvpp::KcpV2Negotiator;
using uvpp::KcpV2NegotiatorOptions;
using uvpp::KcpV2PathOptions;
using uvpp::KcpV2PathValidator;
using uvpp::KcpV2SessionOptions;

std::span<const std::uint8_t> AsBytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}
std::span<const std::uint8_t> AsBytes(const std::vector<std::uint8_t>& v) {
  return std::span<const std::uint8_t>(v.data(), v.size());
}

Endpoint Ep(const char* ip, unsigned short port) {
  return Endpoint::FromString((std::string(ip) + ":" + std::to_string(port)).c_str());
}

/// Deterministic AEAD-shaped test double: XOR keystream + fixed 16-byte MAC.
/// It deliberately enforces the "16-byte tag appended after payload" contract.
class FakeAead16 final : public KcpAuthProvider {
 public:
  uvpp::Result<std::string> DeriveKey(std::string_view token) const override {
    if (token.empty()) return uvpp::Error(UV_EACCES);
    return std::string("derived:") + std::string(token);
  }

  uvpp::Result<std::string> Seal(std::span<const std::uint8_t> plaintext,
                                 std::string_view key, std::string_view aad) const override {
    std::string out(plaintext.size(), '\0');
    const std::uint64_t seed = KeystreamSeed(key, aad);
    for (std::size_t i = 0; i < plaintext.size(); ++i) {
      out[i] = static_cast<char>(plaintext[i] ^ static_cast<std::uint8_t>((seed >> ((i % 8) * 8)) & 0xFF));
    }
    out.append(Mac(key, aad, plaintext));
    return out;
  }

  uvpp::Result<std::string> Open(std::span<const std::uint8_t> sealed,
                                 std::string_view key, std::string_view aad) const override {
    if (sealed.size() < 16) return uvpp::Error(UV_EPROTO);
    const std::size_t n = sealed.size() - 16;
    std::string plain(reinterpret_cast<const char*>(sealed.data()), n);
    const std::uint64_t seed = KeystreamSeed(key, aad);
    for (std::size_t i = 0; i < n; ++i) {
      plain[i] = static_cast<char>(plain[i] ^ static_cast<std::uint8_t>((seed >> ((i % 8) * 8)) & 0xFF));
    }
    const auto plain_bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(plain.data()), plain.size());
    const std::string mac = Mac(key, aad, plain_bytes);
    if (std::memcmp(mac.data(), sealed.data() + n, 16) != 0) return uvpp::Error(UV_EPROTO);
    return plain;
  }

 private:
  static std::uint64_t Mix(std::uint64_t h, std::string_view s) {
    for (unsigned char c : s) {
      h ^= c;
      h *= 1099511628211ull;
      h ^= h >> 32;
    }
    return h;
  }
  static std::uint64_t KeystreamSeed(std::string_view key, std::string_view aad) {
    std::uint64_t h = Mix(1469598103934665603ull, key);
    return Mix(h, aad);
  }
  static std::uint64_t Hash(std::string_view key, std::string_view aad,
                            std::span<const std::uint8_t> plain) {
    std::uint64_t h = KeystreamSeed(key, aad);
    return Mix(h, std::string_view(reinterpret_cast<const char*>(plain.data()), plain.size()));
  }
  static std::string Mac(std::string_view key, std::string_view aad,
                         std::span<const std::uint8_t> plain) {
    std::uint64_t h = Hash(key, aad, plain);
    std::string mac(16, '\0');
    for (int i = 0; i < 16; ++i) {
      h ^= h >> 33;
      h *= 0xff51afd7ed558ccdull;
      mac[i] = static_cast<char>((h >> 56) & 0xFF);
    }
    return mac;
  }
};

KcpV2Keys Keys() {
  KcpV2Keys keys;
  keys.key[0] = "phase-0-key";
  keys.key[1] = "phase-1-key";
  keys.key[2] = "phase-2-key";
  keys.key[3] = "phase-3-key";
  return keys;
}

KcpV2FrameOptions FrameConfig(bool ciphertext = true) {
  KcpV2FrameOptions cfg;
  cfg.ciphertext = ciphertext;
  cfg.keys = Keys();
  cfg.provider = std::make_shared<FakeAead16>();
  return cfg;
}

KcpV2Header Header(std::uint64_t conv, std::uint32_t sn, std::uint32_t len = 0) {
  KcpV2Header h;
  h.conv = conv;
  h.cmd = 81;
  h.frg = 0;
  h.wnd = 128;
  h.ts = 0x11223344;
  h.sn = sn;
  h.una = sn;
  h.len = len;
  return h;
}

}  // namespace

UVPP_TEST(kcp_v2, header_29_bytes_offsets_and_roundtrip) {
  KcpV2Header h;
  h.conv = 0x1122334455667788ull;
  h.set_key_phase(2);
  h.cmd = 81;
  h.frg = 3;
  h.wnd = 0xABCD;
  h.ts = 0x01020304;
  h.sn = 0x05060708;
  h.una = 0x090A0B0C;
  h.len = 0x0D0E0F10;
  std::uint8_t bytes[uvpp::kKcpV2HeaderSize] = {};
  uvpp::EncodeKcpV2Header(h, bytes);
  CHECK_EQ(bytes[0], std::uint8_t{0x88});
  CHECK_EQ(bytes[7], std::uint8_t{0x11});
  CHECK_EQ(bytes[8], std::uint8_t{0x20});
  CHECK_EQ(bytes[9], std::uint8_t{81});
  CHECK_EQ(bytes[10], std::uint8_t{3});
  CHECK_EQ(bytes[11], std::uint8_t{0xCD});
  CHECK_EQ(bytes[12], std::uint8_t{0xAB});
  CHECK_EQ(bytes[13], std::uint8_t{0x04});
  CHECK_EQ(bytes[16], std::uint8_t{0x01});
  CHECK_EQ(bytes[17], std::uint8_t{0x08});
  CHECK_EQ(bytes[21], std::uint8_t{0x0C});
  CHECK_EQ(bytes[25], std::uint8_t{0x10});

  KcpV2Header decoded;
  CHECK(uvpp::DecodeKcpV2Header(bytes, &decoded));
  CHECK_EQ(decoded.conv, h.conv);
  CHECK_EQ(decoded.key_phase(), std::uint8_t{2});
  CHECK_EQ(decoded.cmd, std::uint8_t{81});
  CHECK_EQ(decoded.frg, std::uint8_t{3});
  CHECK_EQ(decoded.wnd, std::uint16_t{0xABCD});
  CHECK_EQ(decoded.ts, std::uint32_t{0x01020304});
  CHECK_EQ(decoded.sn, std::uint32_t{0x05060708});
  CHECK_EQ(decoded.una, std::uint32_t{0x090A0B0C});
  CHECK_EQ(decoded.len, std::uint32_t{0x0D0E0F10});
  CHECK(!uvpp::DecodeKcpV2Header(std::span<const std::uint8_t>(bytes, 28), &decoded));
}

UVPP_TEST(kcp_v2, frame_plaintext_and_ciphertext_codec) {
  const Endpoint src = Ep("127.0.0.1", 1000);
  const Endpoint dst = Ep("127.0.0.1", 9000);
  const std::uint64_t conv = 0x1122334455667788ull;
  std::vector<std::uint8_t> payload(32);
  for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::uint8_t>(i + 1);

  // Plaintext: 29 + payload.
  auto plain = uvpp::EncodeKcpV2Frame(Header(conv, 7), payload, src, dst, FrameConfig(false), 0);
  CHECK(plain);
  CHECK_EQ(plain->size(), std::size_t{29 + 32});
  KcpV2Header ph;
  CHECK(uvpp::DecodeKcpV2Header(AsBytes(*plain), &ph));
  CHECK_EQ(ph.key_phase(), std::uint8_t{0});
  CHECK_EQ(ph.len, std::uint32_t{32});
  auto pd = uvpp::DecodeKcpV2Frame(AsBytes(*plain), src, dst, FrameConfig(false));
  CHECK(pd);
  CHECK(!pd->ciphertext);
  CHECK_EQ(pd->plaintext.size(), payload.size());
  CHECK(std::memcmp(pd->plaintext.data(), payload.data(), payload.size()) == 0);

  // Ciphertext: 29 + ciphertext(len) + 16-byte tag; tag is not in len.
  auto cfg = FrameConfig(true);
  auto sealed = uvpp::EncodeKcpV2Frame(Header(conv, 0x01020304), payload, src, dst, cfg, 2);
  CHECK(sealed);
  CHECK_EQ(sealed->size(), std::size_t{29 + 32 + 16});
  KcpV2Header sh;
  CHECK(uvpp::DecodeKcpV2Header(AsBytes(*sealed), &sh));
  CHECK_EQ(sh.key_phase(), std::uint8_t{2});
  CHECK_EQ(sh.len, std::uint32_t{32});
  CHECK_EQ((*sealed)[8], std::uint8_t{0x20});
  CHECK(std::memcmp(sealed->data() + 29, payload.data(), payload.size()) != 0);

  auto sd = uvpp::DecodeKcpV2Frame(AsBytes(*sealed), src, dst, cfg);
  CHECK(sd);
  CHECK(sd->ciphertext);
  CHECK_EQ(sd->plaintext, std::string(payload.begin(), payload.end()));
  CHECK_EQ(sd->header.sn, std::uint32_t{0x01020304});

  // AAD binds the 29-byte header and both endpoints.
  auto wrong_peer = uvpp::DecodeKcpV2Frame(AsBytes(*sealed), dst, src, cfg);
  CHECK(!wrong_peer);
  auto wrong_addr = uvpp::DecodeKcpV2Frame(AsBytes(*sealed), Ep("127.0.0.1", 1001), dst, cfg);
  CHECK(!wrong_addr);
  std::string tampered = *sealed;
  tampered[17] = static_cast<char>(tampered[17] ^ 0x01);  // flip sn in header: tag no longer authenticates
  CHECK(!uvpp::DecodeKcpV2Frame(AsBytes(tampered), src, dst, cfg));
  tampered = *sealed;
  tampered[29] = static_cast<char>(tampered[29] ^ 0x01);
  CHECK(!uvpp::DecodeKcpV2Frame(AsBytes(tampered), src, dst, cfg));
  tampered = *sealed;
  tampered.back() = static_cast<char>(tampered.back() ^ 0x01);
  CHECK(!uvpp::DecodeKcpV2Frame(AsBytes(tampered), src, dst, cfg));
  tampered = *sealed;
  tampered.pop_back();
  CHECK(!uvpp::DecodeKcpV2Frame(AsBytes(tampered), src, dst, cfg));

  // Reserved ctrl bits are rejected.
  tampered = *sealed;
  tampered[8] = static_cast<char>(tampered[8] | 0x01);
  CHECK(!uvpp::DecodeKcpV2Frame(AsBytes(tampered), src, dst, cfg));

  // Key phase must exist; missing key fails closed.
  auto missing = cfg;
  missing.keys.key[2].clear();
  CHECK(!uvpp::EncodeKcpV2Frame(Header(conv, 1), payload, src, dst, missing, 2));
  CHECK(!uvpp::DecodeKcpV2Frame(AsBytes(*sealed), src, dst, missing));
  missing.provider.reset();
  CHECK(!uvpp::DecodeKcpV2Frame(AsBytes(*sealed), src, dst, missing));
}

UVPP_TEST(kcp_v2, control_frames_roundtrip_and_malformed) {
  KcpV2ControlMessage ping;
  ping.cmd = uvpp::kKcpV2CmdPing;
  ping.half_conv = 0x12345678;
  ping.nonce = 0x0123456789ABCDEFull;
  ping.public_key = std::string("pub\0A", 5);
  auto encoded = uvpp::EncodeKcpV2Control(ping);
  CHECK(encoded);
  CHECK(uvpp::IsKcpV2Control(AsBytes(*encoded)));
  auto decoded = uvpp::DecodeKcpV2Control(AsBytes(*encoded));
  CHECK(decoded);
  CHECK_EQ(decoded->cmd, uvpp::kKcpV2CmdPing);
  CHECK_EQ(decoded->half_conv, ping.half_conv);
  CHECK_EQ(decoded->nonce, ping.nonce);
  CHECK(decoded->public_key == ping.public_key);

  KcpV2ControlMessage pong;
  pong.cmd = uvpp::kKcpV2CmdPong;
  pong.half_conv = 0xCAFEBABE;
  pong.nonce = 9;
  auto p = uvpp::EncodeKcpV2Control(pong);
  CHECK(p);
  auto pd = uvpp::DecodeKcpV2Control(AsBytes(*p));
  CHECK(pd);
  CHECK_EQ(pd->cmd, uvpp::kKcpV2CmdPong);
  CHECK_EQ(pd->half_conv, std::uint32_t{0xCAFEBABE});

  KcpV2ControlMessage confirm;
  confirm.cmd = uvpp::kKcpV2CmdConfirm;
  confirm.conv = 0x1122334455667788ull;
  confirm.data = "first-frame";
  auto c = uvpp::EncodeKcpV2Control(confirm);
  CHECK(c);
  CHECK_EQ(c->size(), std::size_t{8 + 8 + confirm.data.size()});

  KcpV2ControlMessage challenge;
  challenge.cmd = uvpp::kKcpV2CmdPathChallenge;
  challenge.conv = 0x1122334455667788ull;
  challenge.nonce = 0x0102030405060708ull;
  auto ch = uvpp::EncodeKcpV2Control(challenge);
  CHECK(ch);
  auto chd = uvpp::DecodeKcpV2Control(AsBytes(*ch));
  CHECK(chd);
  CHECK_EQ(chd->conv, challenge.conv);
  CHECK_EQ(chd->nonce, challenge.nonce);

  // Malformed: wrong magic / version / length / unknown cmd.
  std::string bad = *encoded;
  bad[0] = static_cast<char>(bad[0] ^ 1);
  CHECK(!uvpp::DecodeKcpV2Control(AsBytes(bad)));
  bad = *encoded;
  bad[4] = 2;
  CHECK(!uvpp::DecodeKcpV2Control(AsBytes(bad)));
  bad = *encoded;
  bad.pop_back();
  CHECK(!uvpp::DecodeKcpV2Control(AsBytes(bad)));
  bad = *encoded;
  bad[5] = static_cast<char>(0xEE);
  auto unknown = uvpp::DecodeKcpV2Control(AsBytes(bad));
  CHECK(unknown);
  CHECK_EQ(unknown->cmd, std::uint8_t{0xEE});

  KcpV2ControlMessage huge;
  huge.cmd = uvpp::kKcpV2CmdConfirm;
  huge.data.assign(600, 'x');
  CHECK(!uvpp::EncodeKcpV2Control(huge));
}

UVPP_TEST(kcp_v2, allocator_csprng_increment_collision_and_reseed) {
  // Failing CSPRNG must fail closed at construction.
  auto failed = KcpV2HalfAllocator::Create([](std::uint32_t*) { return static_cast<int>(UV_EIO); });
  CHECK(!failed);

  std::atomic<int> seed_calls{0};
  auto alloc = KcpV2HalfAllocator::CreateWithSeed(100, [&](std::uint32_t* out) {
    ++seed_calls;
    *out = 0xFFFFFFFEu;
    return 0;
  });
  CHECK(alloc);
  auto a = (*alloc)->Allocate();
  auto b = (*alloc)->Allocate();
  auto c = (*alloc)->Allocate();
  CHECK(a && b && c);
  CHECK_EQ(*a, std::uint32_t{101});
  CHECK_EQ(*b, std::uint32_t{102});
  CHECK_EQ(*c, std::uint32_t{103});
  CHECK((*alloc)->IsActive(102));
  (*alloc)->Release(102);
  CHECK(!(*alloc)->IsActive(102));
  (*alloc)->Release(102);  // idempotent
  auto d = (*alloc)->Allocate();
  CHECK(d);
  CHECK_EQ(*d, std::uint32_t{104});
  CHECK_EQ((*alloc)->stats().active, std::size_t{3});
  CHECK((*alloc)->stats().released >= 1);

  // Reseed boundary: capacity=2 -> third allocation reseeds and restarts at
  // seed+1; deterministic source makes the new seed observable.
  auto small = KcpV2HalfAllocator::CreateWithSeed(
      0xFFFFFFFFu, [&](std::uint32_t* out) {
        ++seed_calls;
        *out = 0xFFFFFFFEu;
        return 0;
      },
      2);
  CHECK(small);
  auto v1 = (*small)->Allocate();  // wraps to 0
  auto v2 = (*small)->Allocate();
  auto v3 = (*small)->Allocate();  // triggers reseed to FFFFFFFE, next=FFFFFFFF
  CHECK(v1 && v2 && v3);
  CHECK_EQ(*v1, std::uint32_t{0});
  CHECK_EQ(*v2, std::uint32_t{1});
  CHECK_EQ(*v3, std::uint32_t{0xFFFFFFFFu});
  CHECK_EQ((*small)->stats().reseed, std::uint64_t{1});
  CHECK_EQ((*small)->seed(), std::uint32_t{0xFFFFFFFEu});

  // Duplicate on allocation is skipped: reseed lands on an already-active value.
  auto dup = KcpV2HalfAllocator::CreateWithSeed(
      0x80000000u, [&](std::uint32_t* out) {
        *out = 0x80000001u;
        return 0;
      },
      2);
  CHECK(dup);
  auto d1 = (*dup)->Allocate();  // 0x80000001 active
  auto d2 = (*dup)->Allocate();  // 0x80000002
  auto d3 = (*dup)->Allocate();  // reseed: next=0x80000001 -> collides -> 0x80000003
  CHECK(d1 && d2 && d3);
  CHECK_EQ(*d1, std::uint32_t{0x80000001u});
  CHECK_EQ(*d2, std::uint32_t{0x80000002u});
  CHECK_EQ(*d3, std::uint32_t{0x80000003u});
  CHECK_EQ((*dup)->stats().dup_on_alloc, std::uint64_t{1});

  // Reseed CSPRNG failure fails closed: no allocation is returned.
  auto fail_reseed = KcpV2HalfAllocator::CreateWithSeed(
      50, [&](std::uint32_t*) { return static_cast<int>(UV_EIO); }, 1);
  CHECK(fail_reseed);
  auto ok = (*fail_reseed)->Allocate();
  CHECK(ok);
  auto denied = (*fail_reseed)->Allocate();
  CHECK(!denied);
  CHECK_EQ((*fail_reseed)->stats().csprng_fail, std::uint64_t{1});
  CHECK((*fail_reseed)->IsActive(*ok));
}

UVPP_TEST(kcp_v2, allocator_multithread_no_active_duplicates) {
  auto alloc = KcpV2HalfAllocator::Create();
  CHECK(alloc);
  constexpr int kThreads = 8;
  constexpr int kPerThread = 150000;
  std::vector<std::vector<std::uint32_t>> out(kThreads);
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      out[t].reserve(kPerThread);
      for (int i = 0; i < kPerThread; ++i) {
        auto v = (*alloc)->Allocate();
        if (v) out[t].push_back(*v);
      }
    });
  }
  for (auto& th : threads) th.join();
  std::set<std::uint32_t> seen;
  std::size_t total = 0;
  for (const auto& v : out) {
    for (auto x : v) {
      ++total;
      CHECK(seen.insert(x).second);
    }
  }
  CHECK_EQ(total, std::size_t{kThreads} * kPerThread);
  CHECK_EQ((*alloc)->stats().active, total);
}

UVPP_TEST(kcp_v2, conv_space_high_low_independent_sets) {
  auto space = KcpV2ConvSpace::CreateWithSeeds(10, 20);
  CHECK(space);
  auto h1 = (*space)->AllocateHigh();
  auto l1 = (*space)->AllocateLow();
  CHECK(h1 && l1);
  CHECK_EQ(*h1, std::uint32_t{11});
  CHECK_EQ(*l1, std::uint32_t{21});
  CHECK((*space)->IsHighActive(11));
  CHECK(!(*space)->IsLowActive(11));
  CHECK((*space)->IsLowActive(21));
  const std::uint64_t conv = (static_cast<std::uint64_t>(*h1) << 32) | *l1;
  (*space)->ReleaseConv(conv);
  CHECK(!(*space)->IsHighActive(11));
  CHECK(!(*space)->IsLowActive(21));
  CHECK_EQ((*space)->high_stats().seed, std::uint32_t{10});
  CHECK_EQ((*space)->low_stats().seed, std::uint32_t{20});
}

UVPP_TEST(kcp_v2, negotiator_ping_pong_idempotency_rate_and_timeout) {
  KcpV2NegotiatorOptions opts;
  opts.local_public_key = "pub-B";
  opts.max_pending_pings = 2;
  // Deterministic seeds: high=11, low=22; next low allocation is 23.
  std::uint32_t seed_seq[] = {11, 22, 33, 44};
  int seed_i = 0;
  auto neg = KcpV2Negotiator::Create(opts, [&](std::uint32_t* out) {
    *out = seed_seq[seed_i++ % 4];
    return 0;
  });
  CHECK(neg);

  KcpV2ControlMessage ping;
  ping.cmd = uvpp::kKcpV2CmdPing;
  ping.half_conv = 7;
  ping.nonce = 99;
  ping.public_key = "pub-A";
  const auto ping_frame = uvpp::EncodeKcpV2Control(ping);
  CHECK(ping_frame);
  const Endpoint a = Ep("127.0.0.1", 5000);

  auto pong = (*neg)->HandlePing(AsBytes(*ping_frame), a, 1000);
  CHECK(pong);
  auto pd = uvpp::DecodeKcpV2Control(AsBytes(*pong));
  CHECK(pd);
  CHECK_EQ(pd->cmd, uvpp::kKcpV2CmdPong);
  CHECK_EQ(pd->half_conv, std::uint32_t{23});
  CHECK_EQ(pd->nonce, std::uint64_t{99});
  CHECK_EQ(pd->public_key, std::string("pub-B"));
  const std::uint64_t full = (7ull << 32) | 23;
  CHECK((*neg)->space()->IsLowActive(23));
  CHECK_EQ((*neg)->ActiveHalfOpen(), std::size_t{1});
  CHECK_EQ((*neg)->PendingKeys(), std::size_t{1});

  // Within 5 s: rate limited, silent drop, no allocation.
  CHECK(!(*neg)->HandlePing(AsBytes(*ping_frame), a, 2000));
  CHECK_EQ((*neg)->stats().ping_rate_limited, std::uint64_t{1});
  CHECK_EQ((*neg)->PendingKeys(), std::size_t{1});

  // After 5 s but within 10 s TTL: idempotent retransmit returns same conv_lo.
  auto pong2 = (*neg)->HandlePing(AsBytes(*ping_frame), a, 6000);
  CHECK(pong2);
  auto pd2 = uvpp::DecodeKcpV2Control(AsBytes(*pong2));
  CHECK(pd2);
  CHECK_EQ(pd2->half_conv, std::uint32_t{23});
  CHECK_EQ((*neg)->stats().idempotent_hits, std::uint64_t{1});
  CHECK_EQ((*neg)->PendingKeys(), std::size_t{1});

  // Same source, new nonce within 5 s of last accepted PING: rate limited.
  ping.nonce = 100;
  const auto ping_new_nonce = uvpp::EncodeKcpV2Control(ping);
  CHECK(ping_new_nonce);
  CHECK(!(*neg)->HandlePing(AsBytes(*ping_new_nonce), a, 7000));

  // Different source hits the global queue bound (2 pending keys already?
  // only one key exists, so this one is accepted; next distinct source overflows).
  const Endpoint b = Ep("127.0.0.1", 5001);
  auto accepted_b = (*neg)->HandlePing(AsBytes(*ping_new_nonce), b, 7000);
  CHECK(accepted_b);
  CHECK_EQ((*neg)->PendingKeys(), std::size_t{2});
  const Endpoint c = Ep("127.0.0.1", 5002);
  ping.nonce = 101;
  const auto ping_c = uvpp::EncodeKcpV2Control(ping);
  CHECK(ping_c);
  CHECK(!(*neg)->HandlePing(AsBytes(*ping_c), c, 7000));
  CHECK((*neg)->stats().ping_queue_overflow >= 1);

  // Expire half-open at 10 s: allocation removed from low_set.
  CHECK((*neg)->MarkEstablished(full, 8000));
  CHECK_EQ((*neg)->ActiveHalfOpen(), std::size_t{1});
  const std::uint64_t conv_b = (7ull << 32) | 24;
  CHECK((*neg)->space()->IsLowActive(24));
  (*neg)->Sweep(18000);  // b created at 7000, timeout 10000
  CHECK_EQ((*neg)->stats().half_open_timeout, std::uint64_t{1});
  CHECK(!(*neg)->space()->IsLowActive(24));
  // Established session keeps its low half active until the session is destroyed.
  CHECK((*neg)->space()->IsLowActive(23));
  CHECK(!(*neg)->MarkEstablished(conv_b, 18001));

  // Malformed PING is counted, never answered.
  std::string bad = *ping_frame;
  bad.pop_back();
  CHECK(!(*neg)->HandlePing(AsBytes(bad), a, 30000));
  CHECK((*neg)->stats().malformed >= 1);

  // Demux can aggregate node-wide counters from the shared negotiator/space.
  KcpV2Demux aggregate;
  aggregate.SetNegotiator(*neg);
  aggregate.SetConvSpace((*neg)->space());
  aggregate.Sweep(30000);
  const auto agg = aggregate.stats();
  CHECK_EQ(agg.ping_rate_limited, (*neg)->stats().ping_rate_limited);
  CHECK_EQ(agg.half_open_timeout, (*neg)->stats().half_open_timeout);
}

UVPP_TEST(kcp_v2, negotiator_csprng_failure_is_silent) {
  int calls = 0;
  KcpV2NegotiatorOptions opts;
  auto neg = KcpV2Negotiator::Create(opts, [&](std::uint32_t* out) {
    // high/low creation succeed; low allocation's first seed is also creation.
    if (calls++ < 1) {
      *out = 7;
      return 0;
    }
    return static_cast<int>(UV_EIO);
  });
  // ConvSpace::Create calls source for high (call 0=ok) then low (call 1=fail)
  CHECK(!neg);

  // Now let space creation succeed and make low allocation itself fail by
  // exhausting its capacity through a custom allocator is not reachable from
  // Negotiator; instead verify Create failure above is closed and deterministic.
  CHECK_EQ(calls, 2);
}

UVPP_TEST(kcp_v2, path_validator_challenge_rate_timeout_migration_amplification) {
  Endpoint cur = Ep("127.0.0.1", 1000);
  std::vector<Endpoint> sent_to;
  std::vector<std::uint64_t> nonces;
  KcpV2PathValidator validator(
      KcpV2PathOptions{},
      [&](const Endpoint& dst, std::span<const std::uint8_t> nonce_bytes) {
        sent_to.push_back(dst);
        CHECK_EQ(nonce_bytes.size(), std::size_t{8});
        std::uint64_t n = 0;
        std::memcpy(&n, nonce_bytes.data(), 8);
        nonces.push_back(n);
      });
  validator.SetCurrentPath(cur);

  CHECK(validator.ObserveIncoming(cur, 80, 0));
  CHECK_EQ(validator.stats().challenge_sent, std::uint64_t{0});

  const Endpoint next = Ep("127.0.0.1", 2000);
  CHECK(!validator.ObserveIncoming(next, 64, 100));
  CHECK_EQ(validator.stats().challenge_sent, std::uint64_t{1});
  CHECK_EQ(sent_to.size(), std::size_t{1});
  CHECK(sent_to[0] == next);
  const auto challenge = validator.pending_nonce(next);
  CHECK(challenge.has_value());

  // Same path within 5 s: no second challenge.
  CHECK(!validator.ObserveIncoming(next, 64, 200));
  CHECK_EQ(validator.stats().challenge_sent, std::uint64_t{1});

  // Forged response cannot switch the path.
  CHECK(!validator.HandleResponse(next, *challenge ^ 1, 300));
  CHECK_EQ(validator.stats().forged_or_invalid_response, std::uint64_t{1});
  CHECK(validator.current_path() == cur);
  // Valid response within 1 s timeout switches the current path.
  CHECK(validator.HandleResponse(next, *challenge, 500));
  CHECK(validator.current_path() == next);
  CHECK_EQ(validator.stats().challenge_ok, std::uint64_t{1});
  CHECK(validator.ObserveIncoming(next, 64, 600));

  // Timeout/retry: challenge at 6000, timeout at 7001, retry allowed at 11000.
  const Endpoint third = Ep("127.0.0.1", 3000);
  CHECK(!validator.ObserveIncoming(third, 64, 6000));
  CHECK_EQ(validator.stats().challenge_sent, std::uint64_t{2});
  const auto c1 = validator.pending_nonce(third);
  CHECK(c1.has_value());
  validator.Sweep(7001);
  CHECK_EQ(validator.stats().challenge_timeout, std::uint64_t{1});
  CHECK(!validator.ObserveIncoming(third, 64, 8000));  // <5 s since last attempt
  CHECK_EQ(validator.stats().challenge_sent, std::uint64_t{2});
  CHECK(!validator.ObserveIncoming(third, 64, 11000));
  CHECK_EQ(validator.stats().challenge_sent, std::uint64_t{3});
  const auto c2 = validator.pending_nonce(third);
  CHECK(c2.has_value());
  CHECK(*c2 != *c1);

  // Amplification limit: 1 byte received allows at most 3 bytes out; a 24-byte
  // challenge is denied and nothing is sent.
  const Endpoint tiny = Ep("127.0.0.1", 4000);
  const std::size_t before = sent_to.size();
  CHECK(!validator.ObserveIncoming(tiny, 1, 20000));
  CHECK_EQ(sent_to.size(), before);
  CHECK(validator.stats().amplification_denied >= 1);

  // Candidate cap: at most 4 live; new ones evict the oldest.
  KcpV2PathOptions cap_opts;
  cap_opts.max_candidates = 2;
  cap_opts.challenge_interval = 0ms;
  KcpV2PathValidator capped(cap_opts, [](const Endpoint&, std::span<const std::uint8_t>) {});
  capped.SetCurrentPath(cur);
  for (int i = 0; i < 4; ++i) {
    capped.ObserveIncoming(Ep("127.0.0.1", static_cast<unsigned short>(5000 + i)), 64,
                           static_cast<std::uint64_t>(i * 10));
  }
  CHECK_EQ(capped.stats().candidates, std::size_t{2});
  CHECK_EQ(capped.stats().candidates_evicted, std::uint64_t{2});

  // 30 s aging removes unanswered candidates.
  KcpV2PathValidator aged;
  aged.SetCurrentPath(cur);
  aged.ObserveIncoming(Ep("127.0.0.1", 6000), 64, 0);
  CHECK_EQ(aged.stats().candidates, std::size_t{1});
  aged.Sweep(30001);
  CHECK_EQ(aged.stats().candidates, std::size_t{0});
  CHECK(aged.stats().challenge_fail >= 1);
}

UVPP_TEST(kcp_v2, demux_auth_before_state_and_path_validation) {
  const Endpoint local = Ep("127.0.0.1", 9000);
  const Endpoint path_a = Ep("127.0.0.1", 1000);
  const Endpoint path_b = Ep("127.0.0.1", 2000);
  const std::uint64_t conv = 0x1122334455667788ull;
  auto provider = std::make_shared<FakeAead16>();

  KcpV2SessionOptions cfg;
  cfg.conv = conv;
  cfg.ciphertext = true;
  cfg.frame = FrameConfig(true);
  cfg.frame.provider = provider;
  cfg.local = local;
  cfg.current_path = path_a;

  KcpV2Demux demux;
  std::vector<std::string> inputs;
  std::vector<std::uint64_t> established;
  std::vector<std::string> challenges;
  std::vector<std::string> replies;
  demux.SetInputCallback([&](std::uint64_t c, std::span<const std::uint8_t> payload) {
    CHECK_EQ(c, conv);
    inputs.emplace_back(reinterpret_cast<const char*>(payload.data()), payload.size());
  });
  demux.SetEstablishedCallback([&](std::uint64_t c, std::uint64_t) {
    established.push_back(c);
  });
  demux.SetChallengeSender([&](const Endpoint& dst, std::span<const std::uint8_t> frame) {
    CHECK(dst == path_b);
    challenges.emplace_back(reinterpret_cast<const char*>(frame.data()), frame.size());
    return true;
  });
  demux.SetReplySender([&](const Endpoint&, std::span<const std::uint8_t> packet) {
    replies.emplace_back(reinterpret_cast<const char*>(packet.data()), packet.size());
  });
  CHECK(demux.AddSession(cfg));
  CHECK_EQ(demux.SessionCount(), std::size_t{1});
  CHECK(!demux.AddSession(cfg));  // duplicate conv rejected

  const std::string payload = "kcp-payload-123";
  auto make_frame = [&](const Endpoint& src, std::uint32_t sn) {
    KcpV2Header h = Header(conv, sn);
    auto f = uvpp::EncodeKcpV2Frame(
        h, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(payload.data()),
                                         payload.size()),
        src, local, cfg.frame, 0);
    CHECK(f);
    return *f;
  };

  // Short v1-like packet (24 B) is dropped before conv lookup.
  std::string short_v1(24, '\0');
  demux.OnDatagram(AsBytes(short_v1), path_a, local, 10);
  CHECK_EQ(demux.stats().short_packet, std::uint64_t{1});
  CHECK_EQ(demux.stats().conv_unknown, std::uint64_t{0});

  // Unknown conv data increments conv_unknown.
  auto unknown = make_frame(path_a, 1);
  std::uint8_t conv9[uvpp::kKcpV2HeaderSize] = {};
  uvpp::EncodeKcpV2Header(Header(conv + 1, 1), conv9);
  std::memcpy(unknown.data(), conv9, 8);
  demux.OnDatagram(AsBytes(unknown), path_a, local, 20);
  CHECK_EQ(demux.stats().conv_unknown, std::uint64_t{1});

  // Valid frame: input sees plaintext after verification; session becomes
  // established once.
  auto valid_a = make_frame(path_a, 2);
  demux.OnDatagram(AsBytes(valid_a), path_a, local, 30);
  CHECK_EQ(inputs.size(), std::size_t{1});
  CHECK_EQ(inputs[0], payload);
  CHECK_EQ(established.size(), std::size_t{1});
  CHECK_EQ(demux.stats().ciphertext_accepted, std::uint64_t{1});

  // Invalid AEAD from a new path: no input, no path challenge, no state change.
  auto bad_b = make_frame(path_b, 3);
  bad_b[29] = static_cast<char>(bad_b[29] ^ 0x40);
  demux.OnDatagram(AsBytes(bad_b), path_b, local, 40);
  CHECK_EQ(inputs.size(), std::size_t{1});
  CHECK_EQ(challenges.size(), std::size_t{0});
  CHECK_EQ(demux.stats().aead_fail, std::uint64_t{1});
  CHECK_EQ(demux.stats().auth_fail_sources, std::uint64_t{1});
  CHECK_EQ(demux.AuthFailureCount(path_b), std::uint64_t{1});
  CHECK_EQ(demux.AuthFailureCount(path_a), std::uint64_t{0});
  CHECK(demux.FindSession(conv)->current_path == path_a);

  // Valid frame from the new path is authenticated, delivered, and creates a
  // path candidate; current path switches only after PATH_RESPONSE matching the
  // challenge nonce.
  auto valid_b = make_frame(path_b, 4);
  demux.OnDatagram(AsBytes(valid_b), path_b, local, 50);
  CHECK_EQ(inputs.size(), std::size_t{2});
  CHECK_EQ(challenges.size(), std::size_t{1});
  CHECK(demux.FindSession(conv)->current_path == path_a);
  auto ch = uvpp::DecodeKcpV2Control(AsBytes(challenges[0]));
  CHECK(ch);
  CHECK_EQ(ch->cmd, uvpp::kKcpV2CmdPathChallenge);
  CHECK_EQ(ch->conv, conv);

  KcpV2ControlMessage response;
  response.cmd = uvpp::kKcpV2CmdPathResponse;
  response.conv = conv;
  response.nonce = ch->nonce ^ 1;
  auto bad_resp = uvpp::EncodeKcpV2Control(response);
  CHECK(bad_resp);
  demux.OnDatagram(AsBytes(*bad_resp), path_b, local, 60);
  CHECK(demux.FindSession(conv)->current_path == path_a);

  response.nonce = ch->nonce;
  auto resp = uvpp::EncodeKcpV2Control(response);
  CHECK(resp);
  demux.OnDatagram(AsBytes(*resp), path_b, local, 70);
  CHECK(demux.FindSession(conv)->current_path == path_b);
  CHECK_EQ(demux.stats().path_challenge_ok, std::uint64_t{1});
  // Data from the validated path no longer triggers a new challenge.
  auto valid_b2 = make_frame(path_b, 5);
  demux.OnDatagram(AsBytes(valid_b2), path_b, local, 80);
  CHECK_EQ(challenges.size(), std::size_t{1});
  CHECK_EQ(inputs.size(), std::size_t{3});

  // Incoming PATH_CHALLENGE from the peer is answered with a matching
  // PATH_RESPONSE (echoed nonce, same conv).
  KcpV2ControlMessage incoming_challenge;
  incoming_challenge.cmd = uvpp::kKcpV2CmdPathChallenge;
  incoming_challenge.conv = conv;
  incoming_challenge.nonce = 0x0A0B0C0D0E0F1011ull;
  auto enc_challenge = uvpp::EncodeKcpV2Control(incoming_challenge);
  CHECK(enc_challenge);
  demux.OnDatagram(AsBytes(*enc_challenge), path_b, local, 85);
  CHECK_EQ(replies.size(), std::size_t{1});
  auto echoed = uvpp::DecodeKcpV2Control(AsBytes(replies[0]));
  CHECK(echoed);
  CHECK_EQ(echoed->cmd, uvpp::kKcpV2CmdPathResponse);
  CHECK_EQ(echoed->conv, conv);
  CHECK_EQ(echoed->nonce, incoming_challenge.nonce);

  // PING control with no session goes to negotiation, not conv_unknown, and the
  // responder's PONG is handed to the reply sender.
  demux.SetNegotiationCallback([&](std::span<const std::uint8_t>, const Endpoint& src,
                                   std::uint64_t) -> std::optional<std::string> {
    KcpV2ControlMessage pong;
    pong.cmd = uvpp::kKcpV2CmdPong;
    pong.half_conv = 77;
    pong.nonce = 123;
    auto encoded = uvpp::EncodeKcpV2Control(pong);
    CHECK(encoded);
    CHECK(src == path_b);
    return *encoded;
  });
  KcpV2ControlMessage ping;
  ping.cmd = uvpp::kKcpV2CmdPing;
  ping.half_conv = 7;
  ping.nonce = 123;
  auto ping_frame = uvpp::EncodeKcpV2Control(ping);
  CHECK(ping_frame);
  demux.OnDatagram(AsBytes(*ping_frame), path_b, local, 90);
  CHECK_EQ(replies.size(), std::size_t{2});
  CHECK_EQ(demux.stats().conv_unknown, std::uint64_t{1});  // unchanged

  // Malformed control frame is counted, not delivered.
  std::string bad_control = *ping_frame;
  bad_control[4] = 9;
  demux.OnDatagram(AsBytes(bad_control), path_b, local, 100);
  CHECK_EQ(demux.stats().malformed, std::uint64_t{1});
}

UVPP_TEST(kcp_v2, demux_plaintext_migration_policy) {
  const Endpoint local = Ep("127.0.0.1", 9000);
  const Endpoint path_a = Ep("127.0.0.1", 1000);
  const Endpoint path_b = Ep("127.0.0.1", 2000);
  const std::string payload = "plain-kcp";

  auto add_session = [&](KcpV2Demux& demux, std::uint64_t conv, bool auto_migrate) {
    KcpV2SessionOptions cfg;
    cfg.conv = conv;
    cfg.ciphertext = false;
    cfg.frame = FrameConfig(false);
    cfg.local = local;
    cfg.current_path = path_a;
    cfg.plain_auto_migrate = auto_migrate;
    CHECK(demux.AddSession(cfg));
  };

  KcpV2Demux demux;
  add_session(demux, 42, false);
  add_session(demux, 43, true);
  std::vector<std::uint64_t> inputs;
  std::vector<std::string> challenges;
  demux.SetInputCallback([&](std::uint64_t conv, std::span<const std::uint8_t>) {
    inputs.push_back(conv);
  });
  demux.SetChallengeSender([&](const Endpoint&, std::span<const std::uint8_t> frame) {
    challenges.emplace_back(reinterpret_cast<const char*>(frame.data()), frame.size());
    return true;
  });

  auto frame = [&](std::uint64_t conv, std::uint32_t sn, const Endpoint& src) {
    auto f = uvpp::EncodeKcpV2Frame(
        Header(conv, sn),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(payload.data()),
                                      payload.size()),
        src, local, FrameConfig(false), 0);
    CHECK(f);
    return *f;
  };

  // Public default: plaintext from primary path is accepted.
  auto a = frame(42, 1, path_a);
  demux.OnDatagram(AsBytes(a), path_a, local, 10);
  CHECK_EQ(inputs.size(), std::size_t{1});
  CHECK_EQ(demux.stats().plaintext_accepted, std::uint64_t{1});

  // Plaintext from a new path is refused when auto migration is off.
  auto b = frame(42, 2, path_b);
  demux.OnDatagram(AsBytes(b), path_b, local, 20);
  CHECK_EQ(inputs.size(), std::size_t{1});
  CHECK_EQ(demux.stats().plaintext_migration_refused, std::uint64_t{1});
  CHECK_EQ(challenges.size(), std::size_t{0});

  // Whitelisted internal auto migration: accepted, challenge issued, path not
  // switched without a response.
  auto b43 = frame(43, 3, path_b);
  demux.OnDatagram(AsBytes(b43), path_b, local, 30);
  CHECK_EQ(inputs.size(), std::size_t{2});
  CHECK_EQ(challenges.size(), std::size_t{1});
  CHECK(demux.FindSession(43)->current_path == path_a);
}

UVPP_TEST(kcp_v2, demux_path_response_unknown_conv_and_reply_errors) {
  KcpV2Demux demux;
  KcpV2ControlMessage response;
  response.cmd = uvpp::kKcpV2CmdPathResponse;
  response.conv = 0x1122334455667788ull;
  response.nonce = 1;
  auto r = uvpp::EncodeKcpV2Control(response);
  CHECK(r);
  demux.OnDatagram(AsBytes(*r), Ep("127.0.0.1", 1000), Ep("127.0.0.1", 9000), 1);
  CHECK_EQ(demux.stats().conv_unknown, std::uint64_t{1});

  // Unknown control command is not treated as a data conv miss.
  std::string unknown = *r;
  unknown[5] = static_cast<char>(0xAA);
  demux.OnDatagram(AsBytes(unknown), Ep("127.0.0.1", 1000), Ep("127.0.0.1", 9000), 2);
  CHECK_EQ(demux.stats().control_unknown, std::uint64_t{1});

  // Empty / truncated frames are dropped as short packets or malformed.
  std::vector<std::uint8_t> empty;
  demux.OnDatagram(AsBytes(empty), Ep("127.0.0.1", 1000), Ep("127.0.0.1", 9000), 3);
  CHECK_EQ(demux.stats().short_packet, std::uint64_t{1});
}
// KCP data-plane authentication, session Tag and address migration (v4.04).
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::KcpAuthProvider;
using uvpp::KcpConfig;
using uvpp::KcpIncomingPacket;
using uvpp::KcpListener;
using uvpp::KcpMigrationContext;
using uvpp::KcpMigrationOptions;
using uvpp::KcpMigrationState;
using uvpp::KcpMode;
using uvpp::KcpSequenceWindow;
using uvpp::KcpStream;
using uvpp::LoopThread;
using uvpp::Udp;

std::uint32_t LoadLe32(const std::uint8_t* p) {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
         (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
void StoreLe32(std::uint8_t* p, std::uint32_t v) {
  p[0] = static_cast<std::uint8_t>(v & 0xFF);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
  p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
  p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
}

std::uint64_t Mix(std::uint64_t h, std::string_view bytes) {
  for (unsigned char c : bytes) {
    h ^= c;
    h *= 1099511628211ull;
    h ^= h >> 32;
  }
  return h;
}

std::string TagFor(std::string_view key, std::string_view aad, std::string_view plain) {
  std::uint64_t lanes[4] = {
      Mix(1469598103934665603ull, key), Mix(1099511628211ull, aad),
      Mix(0x9e3779b97f4a7c15ull, plain), Mix(0xc2b2ae3d27d4eb4full, key) ^ Mix(0x165667b19e3779f9ull, aad)};
  std::string tag(32, '\0');
  for (int round = 0; round < 4; ++round) {
    for (int lane = 0; lane < 4; ++lane) {
      lanes[lane] = Mix(lanes[lane] ^ static_cast<std::uint64_t>(round * 17 + lane), plain);
      lanes[lane] = Mix(lanes[lane], key);
      lanes[lane] = Mix(lanes[lane], aad);
      for (int i = 0; i < 8; ++i) {
        tag[round * 8 + i] = static_cast<char>((lanes[lane] >> (56 - i * 8)) & 0xFF);
      }
    }
  }
  return tag;
}

/// Deterministic in-tree test double: keystream XOR + 32-byte MAC over
/// key/AAD/plaintext. Real deployments plug in AEAD/HMAC behind the same API.
class FakeAuth final : public KcpAuthProvider {
 public:
  uvpp::Result<std::string> DeriveKey(std::string_view session_token) const override {
    if (session_token.empty()) return uvpp::Error(UV_EACCES);
    return std::string("key:") + std::string(session_token);
  }

  uvpp::Result<std::string> Seal(std::span<const std::uint8_t> plaintext, std::string_view key,
                                 std::string_view aad) const override {
    const std::string_view plain(reinterpret_cast<const char*>(plaintext.data()), plaintext.size());
    std::string out(8 + plain.size() + 32, '\0');
    std::uint64_t seed = Mix(0x243f6a8885a308d3ull, key);
    seed = Mix(seed, aad);
    for (int i = 0; i < 8; ++i) out[i] = static_cast<char>((seed >> (56 - i * 8)) & 0xFF);
    std::uint64_t stream = seed;
    for (std::size_t i = 0; i < plain.size(); ++i) {
      if (i % 8 == 0) {
        stream ^= stream >> 33;
        stream *= 0xff51afd7ed558ccdull;
        stream ^= stream >> 33;
      }
      out[8 + i] = static_cast<char>(static_cast<unsigned char>(plain[i]) ^
                                     ((stream >> ((i % 8) * 8)) & 0xFF));
    }
    const std::string tag = TagFor(key, aad, plain);
    std::memcpy(out.data() + 8 + plain.size(), tag.data(), tag.size());
    return out;
  }

  uvpp::Result<std::string> Open(std::span<const std::uint8_t> sealed, std::string_view key,
                                 std::string_view aad) const override {
    if (sealed.size() < 8 + 32) return uvpp::Error(UV_EPROTO);
    const std::size_t plain_size = sealed.size() - 8 - 32;
    std::string plain(plain_size, '\0');
    std::uint64_t seed = Mix(0x243f6a8885a308d3ull, key);
    seed = Mix(seed, aad);
    for (int i = 0; i < 8; ++i) {
      const unsigned char expected = static_cast<unsigned char>((seed >> (56 - i * 8)) & 0xFF);
      if (sealed[i] != expected) return uvpp::Error(UV_EACCES);
    }
    std::uint64_t stream = seed;
    for (std::size_t i = 0; i < plain_size; ++i) {
      if (i % 8 == 0) {
        stream ^= stream >> 33;
        stream *= 0xff51afd7ed558ccdull;
        stream ^= stream >> 33;
      }
      plain[i] = static_cast<char>(sealed[8 + i] ^ ((stream >> ((i % 8) * 8)) & 0xFF));
    }
    const std::string expected = TagFor(key, aad, plain);
    unsigned char diff = 0;
    for (std::size_t i = 0; i < 32; ++i) {
      diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(expected[i]) ^
                                                static_cast<unsigned char>(sealed[8 + plain_size + i])));
    }
    if (diff != 0) return uvpp::Error(UV_EACCES);
    return plain;
  }
};

/// Minimal 24-byte+payload ikcp-looking segment for sequence/migration tests.
std::string MakeKcp(std::uint32_t conv, std::uint32_t sn, std::size_t payload = 4) {
  std::string out(24 + payload, '\0');
  auto* b = reinterpret_cast<std::uint8_t*>(out.data());
  StoreLe32(b, conv);
  b[4] = 0x51;  // push
  b[5] = 0;
  b[6] = 0x80;
  b[7] = 0;
  StoreLe32(b + 12, sn);
  StoreLe32(b + 20, static_cast<std::uint32_t>(payload));
  for (std::size_t i = 0; i < payload; ++i) b[24 + i] = static_cast<std::uint8_t>('a' + (sn + i) % 26);
  return out;
}

std::span<const std::uint8_t> Bytes(const std::string& value) {
  return std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
}

std::uint64_t StatsValue(const uvpp::KcpMigrationStats& stats, int which) {
  switch (which) {
    case 0: return stats.migrate_secure;
    case 1: return stats.migrate_tag;
    case 2: return stats.migrate_refused_plain;
    case 3: return stats.migrate_invalid_tag;
    case 4: return stats.auth_failed;
    case 5: return stats.rate_limited;
    case 6: return stats.replay_rejected;
    case 7: return stats.window_rejected;
    default: return 0;
  }
}

uvpp::Task<void> WriteOnly(std::shared_ptr<KcpStream> stream, std::string text) {
  (void)co_await stream->Write(std::move(text));
}

KcpMigrationContext Context(std::uint32_t conv, std::string peer, std::string token,
                            std::uint32_t tag, Endpoint primary) {
  KcpMigrationContext ctx;
  ctx.conv = conv;
  ctx.peer_id = std::move(peer);
  ctx.session_token = std::move(token);
  ctx.session_tag = tag;
  ctx.primary_remote = primary;
  return ctx;
}

}  // namespace

UVPP_TEST(kcp_migration, sequence_window_fresh_duplicate_old_and_far) {
  KcpSequenceWindow window(64);
  CHECK_TRUE(!window.initialized());
  CHECK_TRUE(window.Check(100) == KcpSequenceWindow::Status::kFresh);
  CHECK_TRUE(window.CommitFresh(100));
  CHECK_TRUE(window.initialized());
  CHECK_EQ(window.max_sn(), 100u);
  CHECK_TRUE(window.Check(100) == KcpSequenceWindow::Status::kDuplicate);
  CHECK_TRUE(window.Check(90) == KcpSequenceWindow::Status::kFresh);
  window.Observe(90);
  CHECK_TRUE(window.Check(90) == KcpSequenceWindow::Status::kDuplicate);
  // 36 is older than max(100) - window(64) + 1 => too old.
  CHECK_TRUE(window.Check(36) == KcpSequenceWindow::Status::kTooOld);
  // 164 is farther than window-1 ahead => too far.
  CHECK_TRUE(window.Check(164) == KcpSequenceWindow::Status::kTooFar);
  CHECK_TRUE(window.Check(163) == KcpSequenceWindow::Status::kFresh);
  CHECK_TRUE(window.CommitFresh(163));
  CHECK_EQ(window.max_sn(), 163u);
  // Sliding the window forgets 90 once it falls out.
  CHECK_TRUE(window.Check(99) == KcpSequenceWindow::Status::kTooOld);
  CHECK_TRUE(!window.CommitFresh(163));  // duplicate is not fresh
  // Unsigned wrap: 0xFFFFFFFE -> 3 is a delta of 5.
  KcpSequenceWindow wrapped(64);
  wrapped.Observe(0xFFFFFFFEu);
  CHECK_TRUE(wrapped.Check(3) == KcpSequenceWindow::Status::kFresh);
  CHECK_TRUE(wrapped.CommitFresh(3));
  CHECK_EQ(wrapped.max_sn(), 3u);
}

UVPP_TEST(kcp_migration, ciphertext_envelope_roundtrip_binds_aad_and_provider) {
  auto auth = std::make_shared<FakeAuth>();
  const Endpoint epA = Endpoint::LoopbackIpv4(40001);
  const std::uint32_t conv = 0x00020003u;
  const std::uint32_t tag = 0x11223344u;
  KcpMigrationOptions opts;  // payload_auth=true default
  auto sender = KcpMigrationState::Create(Context(conv, "peer-a", "tok-1", tag, epA), opts, auth);
  auto receiver = KcpMigrationState::Create(Context(conv, "peer-a", "tok-1", tag, epA), opts, auth);
  CHECK_TRUE(static_cast<bool>(sender));
  CHECK_TRUE(static_cast<bool>(receiver));

  const std::string kcp = MakeKcp(conv, 7, 12);
  auto wire = (*sender)->EncodeOutgoing(Bytes(kcp));
  CHECK_TRUE(static_cast<bool>(wire));
  CHECK_TRUE(wire->size() >= uvpp::kKcpEncryptedHeaderSize + 24 + 40);
  CHECK_EQ(LoadLe32(reinterpret_cast<const std::uint8_t*>(wire->data())), conv);
  CHECK_EQ(std::memcmp(wire->data() + 4, "UVKE", 4), 0);
  // The ciphertext envelope carries no session_tag (and no plaintext payload).
  CHECK_TRUE(std::memcmp(wire->data(), &kcp[0], kcp.size()) != 0);
  bool tag_present = false;
  for (std::size_t i = 4; i + 4 <= wire->size(); ++i) {
    if (LoadLe32(reinterpret_cast<const std::uint8_t*>(wire->data() + i)) == tag) {
      tag_present = true;
      break;
    }
  }
  CHECK_TRUE(!tag_present);

  auto in_ok = (*receiver)->HandleIncoming(Bytes(*wire), epA, 1000);
  CHECK_TRUE(in_ok.deliver);
  CHECK_TRUE(in_ok.secure);
  CHECK_TRUE(!in_ok.migrated);
  CHECK_EQ(in_ok.kcp_payload, kcp);
  CHECK_EQ((*receiver)->stats().secure_packets, 1ull);

  // Flip one ciphertext byte: authentication fails, nothing is delivered.
  std::string tampered = *wire;
  tampered[uvpp::kKcpEncryptedHeaderSize + 9] ^= 0x01;
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(tampered), epA, 1001).deliver, false);
  CHECK_EQ((*receiver)->stats().auth_failed, 1ull);

  // Wrong token => different derived key => auth failure.
  auto wrong_token = KcpMigrationState::Create(Context(conv, "peer-a", "tok-2", tag, epA), opts, auth);
  CHECK_TRUE(static_cast<bool>(wrong_token));
  CHECK_EQ((*wrong_token)->HandleIncoming(Bytes(*wire), epA, 1000).deliver, false);
  CHECK_EQ((*wrong_token)->stats().auth_failed, 1ull);

  // peer_id is bound into AAD by default; disabling the binding admits a
  // different peer_id as long as the key/token match.
  auto wrong_peer = KcpMigrationState::Create(Context(conv, "peer-b", "tok-1", tag, epA), opts, auth);
  CHECK_TRUE(static_cast<bool>(wrong_peer));
  CHECK_EQ((*wrong_peer)->HandleIncoming(Bytes(*wire), epA, 1000).deliver, false);
  KcpMigrationOptions no_peer_aad = opts;
  no_peer_aad.peer_id_as_aad = false;
  auto sender_np = KcpMigrationState::Create(Context(conv, "peer-a", "tok-1", tag, epA), no_peer_aad, auth);
  auto other_np = KcpMigrationState::Create(Context(conv, "peer-b", "tok-1", tag, epA), no_peer_aad, auth);
  CHECK_TRUE(static_cast<bool>(sender_np) && static_cast<bool>(other_np));
  auto wire_np = (*sender_np)->EncodeOutgoing(Bytes(kcp));
  CHECK_TRUE(static_cast<bool>(wire_np));
  CHECK_TRUE((*other_np)->HandleIncoming(Bytes(*wire_np), epA, 1000).deliver);

  // Fail closed without provider/token.
  CHECK_TRUE(!KcpMigrationState::Create(Context(conv, "peer-a", "tok-1", tag, epA), opts, nullptr));
  CHECK_TRUE(!KcpMigrationState::Create(Context(conv, "peer-a", "", tag, epA), opts, auth));
  // Envelope version mismatch is malformed, not accepted.
  std::string bad_ver = *wire;
  bad_ver[8] = 9;
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(bad_ver), epA, 1002).deliver, false);
}

UVPP_TEST(kcp_migration, ciphertext_migration_auth_window_replay_and_rate_limit) {
  auto auth = std::make_shared<FakeAuth>();
  const Endpoint epA = Endpoint::LoopbackIpv4(41001);
  const Endpoint epB = Endpoint::LoopbackIpv4(41002);
  const Endpoint epC = Endpoint::LoopbackIpv4(41003);
  const Endpoint epD = Endpoint::LoopbackIpv4(41004);
  const std::uint32_t conv = 0x00030004u;
  const std::uint32_t tag = 0xA1B2C3D4u;
  KcpMigrationOptions opts;
  opts.migrate_min_interval = 2000ms;
  opts.replay_window = 64;
  auto sender = KcpMigrationState::Create(Context(conv, "peer-a", "tok", tag, epA), opts, auth);
  auto receiver = KcpMigrationState::Create(Context(conv, "peer-a", "tok", tag, epA), opts, auth);
  CHECK_TRUE(static_cast<bool>(sender) && static_cast<bool>(receiver));

  auto encode_sn = [&](std::uint32_t sn) {
    auto wire = (*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, sn, 6)));
    CHECK_TRUE(static_cast<bool>(wire));
    return *wire;
  };

  // From primary: observed, never migrates.
  CHECK_TRUE((*receiver)->HandleIncoming(Bytes(encode_sn(10)), epA, 100).deliver);
  CHECK_TRUE(!(*receiver)->has_migrated());
  CHECK_EQ((*receiver)->stats().migrate_secure, 0ull);

  // From a new address: authenticated + fresh => migrate, payload has no Tag.
  auto in1 = (*receiver)->HandleIncoming(Bytes(encode_sn(11)), epB, 1000);
  CHECK_TRUE(in1.deliver && in1.migrated && in1.secure);
  CHECK_EQ(in1.kcp_payload, MakeKcp(conv, 11, 6));
  CHECK_TRUE((*receiver)->primary_remote() == epB);
  CHECK_EQ((*receiver)->stats().migrate_secure, 1ull);
  CHECK_EQ((*receiver)->stats().secure_packets, 2ull);

  // Second migration inside 2000ms is rate-limited, even though fresh.
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(encode_sn(12)), epC, 1500).deliver, false);
  CHECK_EQ(StatsValue((*receiver)->stats(), 5), 1ull);
  CHECK_TRUE((*receiver)->primary_remote() == epB);

  // After the interval elapses it succeeds again.
  auto in2 = (*receiver)->HandleIncoming(Bytes(encode_sn(13)), epC, 3000);
  CHECK_TRUE(in2.deliver && in2.migrated);
  CHECK_TRUE((*receiver)->primary_remote() == epC);
  CHECK_EQ((*receiver)->stats().migrate_secure, 2ull);

  // Replaying an already observed sequence number from yet another address is
  // rejected as replay and never moves primary.
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(encode_sn(13)), epD, 6000).deliver, false);
  CHECK_EQ((*receiver)->stats().replay_rejected, 1ull);
  CHECK_TRUE((*receiver)->primary_remote() == epC);

  // Tampered ciphertext from a new address fails auth, not migration.
  std::string tampered = encode_sn(14);
  tampered.back() ^= 0x80;
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(tampered), epD, 6000).deliver, false);
  CHECK_EQ((*receiver)->stats().auth_failed, 1ull);
  CHECK_TRUE((*receiver)->primary_remote() == epC);

  // Receive-window bounds: far-ahead / old segments are rejected before migration.
  auto recv2 = KcpMigrationState::Create(Context(conv, "peer-a", "tok", tag, epA), opts, auth);
  CHECK_TRUE(static_cast<bool>(recv2));
  auto wire200 = (*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 200, 3)));
  CHECK_TRUE(static_cast<bool>(wire200));
  CHECK_TRUE((*recv2)->HandleIncoming(Bytes(*wire200), epA, 10).deliver);  // old primary, max=200
  auto wire_old = (*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 100, 3)));
  CHECK_TRUE(static_cast<bool>(wire_old));
  CHECK_EQ((*recv2)->HandleIncoming(Bytes(*wire_old), epB, 20).deliver, false);
  CHECK_EQ((*recv2)->stats().window_rejected, 1ull);
  auto wire_far = (*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 300, 3)));
  CHECK_TRUE(static_cast<bool>(wire_far));  // delta 100 >= window 64
  CHECK_EQ((*recv2)->HandleIncoming(Bytes(*wire_far), epB, 3000).deliver, false);
  CHECK_EQ((*recv2)->stats().window_rejected, 2ull);
  CHECK_TRUE(!(*recv2)->has_migrated());
}

UVPP_TEST(kcp_migration, plain_tag_requires_toggle_match_and_zero_tag_is_legal) {
  auto auth = std::make_shared<FakeAuth>();
  const Endpoint epA = Endpoint::LoopbackIpv4(42001);
  const Endpoint epB = Endpoint::LoopbackIpv4(42002);
  const Endpoint epC = Endpoint::LoopbackIpv4(42003);
  const std::uint32_t conv = 0x00040005u;
  KcpMigrationOptions plain_on;
  plain_on.payload_auth = false;
  plain_on.kcp_plain_auto_migrate = true;
  plain_on.migrate_min_interval = 2000ms;
  plain_on.replay_window = 64;

  // Tag 0x00000000 is a legal binary tag.
  auto sender = KcpMigrationState::Create(Context(conv, "peer-p", "tok", 0u, epA), plain_on, nullptr);
  auto receiver = KcpMigrationState::Create(Context(conv, "peer-p", "tok", 0u, epA), plain_on, nullptr);
  CHECK_TRUE(static_cast<bool>(sender) && static_cast<bool>(receiver));
  auto wire = (*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 5, 5)));
  CHECK_TRUE(static_cast<bool>(wire));
  CHECK_EQ(wire->size(), uvpp::kKcpPlainTagHeaderSize + 24 + 5);
  CHECK_EQ(LoadLe32(reinterpret_cast<const std::uint8_t*>(wire->data())), conv);
  CHECK_EQ(LoadLe32(reinterpret_cast<const std::uint8_t*>(wire->data() + 4)), 0u);

  auto ok = (*receiver)->HandleIncoming(Bytes(*wire), epA, 100);
  CHECK_TRUE(ok.deliver && ok.tagged && !ok.secure);
  CHECK_EQ(ok.kcp_payload, MakeKcp(conv, 5, 5));

  // Tag mismatch: dropped and counted as invalid tag.
  std::string bad_tag = *wire;
  StoreLe32(reinterpret_cast<std::uint8_t*>(bad_tag.data() + 4), 0xDEADBEEFu);
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(bad_tag), epA, 101).deliver, false);
  CHECK_EQ((*receiver)->stats().migrate_invalid_tag, 1ull);

  // Matching tag + fresh sequence from new address migrates, counted as tag path.
  auto migrated = (*receiver)->HandleIncoming(Bytes(*(*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 6, 5)))),
                                              epB, 1000);
  CHECK_TRUE(migrated.deliver && migrated.migrated && migrated.tagged);
  CHECK_TRUE((*receiver)->primary_remote() == epB);
  CHECK_EQ((*receiver)->stats().migrate_tag, 1ull);
  CHECK_EQ((*receiver)->stats().tag_packets, 2ull);

  // Rate limit applies to the plaintext path too.
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(*(*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 7, 5)))),
                                       epC, 1500).deliver, false);
  CHECK_EQ((*receiver)->stats().rate_limited, 1ull);
  CHECK_EQ((*receiver)->stats().migrate_tag, 1ull);

  // Replay from a new address while tag matches is rejected.
  auto fresh8 = *(*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 8, 5)));
  CHECK_TRUE((*receiver)->HandleIncoming(Bytes(fresh8), epC, 4000).deliver);
  CHECK_TRUE((*receiver)->primary_remote() == epC);
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(fresh8), epB, 9000).deliver, false);
  CHECK_EQ((*receiver)->stats().replay_rejected, 1ull);

  // Plain auto-migrate OFF: raw packet from primary is delivered, from a new
  // address it is refused with migrate_refused_plain and primary stays put.
  KcpMigrationOptions plain_off;
  plain_off.payload_auth = false;
  plain_off.kcp_plain_auto_migrate = false;
  auto raw_sender = KcpMigrationState::Create(Context(conv, "peer-p", "tok", 0u, epA), plain_off, nullptr);
  auto raw_recv = KcpMigrationState::Create(Context(conv, "peer-p", "tok", 0u, epA), plain_off, nullptr);
  CHECK_TRUE(static_cast<bool>(raw_sender) && static_cast<bool>(raw_recv));
  auto raw_wire = (*raw_sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 20, 4)));
  CHECK_TRUE(static_cast<bool>(raw_wire));
  CHECK_EQ(*raw_wire, MakeKcp(conv, 20, 4));
  CHECK_TRUE((*raw_recv)->HandleIncoming(Bytes(*raw_wire), epA, 100).deliver);
  CHECK_EQ((*raw_recv)->stats().plain_packets, 1ull);
  auto raw_fresh = *(*raw_sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 21, 4)));
  CHECK_EQ((*raw_recv)->HandleIncoming(Bytes(raw_fresh), epB, 1000).deliver, false);
  CHECK_EQ((*raw_recv)->stats().migrate_refused_plain, 1ull);
  CHECK_TRUE((*raw_recv)->primary_remote() == epA);
  // Even a tagged packet is refused when the switch is false.
  CHECK_EQ((*raw_recv)->HandleIncoming(Bytes(*wire), epB, 2000).deliver, false);
  CHECK_EQ((*raw_recv)->stats().migrate_refused_plain, 2ull);

  // Plain auto-migrate ON rejects untagged raw datagrams from a new address.
  auto untagged_from_new = MakeKcp(conv, 9, 4);
  CHECK_EQ((*receiver)->HandleIncoming(Bytes(untagged_from_new), epB, 12000).deliver, false);
  CHECK_EQ((*receiver)->stats().migrate_invalid_tag, 2ull);

  // A new session with a different tag never accepts the old session's Tag.
  auto rotated = KcpMigrationState::Create(Context(conv, "peer-p", "tok", 0x12345678u, epA), plain_on, nullptr);
  CHECK_TRUE(static_cast<bool>(rotated));
  CHECK_EQ((*rotated)->HandleIncoming(Bytes(*(*sender)->EncodeOutgoing(Bytes(MakeKcp(conv, 10, 5)))),
                                      epA, 100).deliver, false);
  CHECK_EQ((*rotated)->stats().migrate_invalid_tag, 1ull);
}

UVPP_TEST(kcp_migration, stream_and_listener_configure_fail_closed_and_populate_identity) {
  LoopThread thread("uvpp.kcp_migration.config");
  CHECK_EQ(thread.Start(), 0);
  auto auth = std::make_shared<FakeAuth>();
  const Endpoint ep = Endpoint::LoopbackIpv4(43001);
  KcpMigrationOptions opts;

  std::shared_ptr<KcpListener> listener;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto listened = KcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0),
                                        KcpConfig::Preset(KcpMode::kFast3));
    CHECK_TRUE(static_cast<bool>(listened));
    if (listened) {
      listener = *listened;
    }
  }));
  CHECK_TRUE(listener != nullptr);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    // Configure requires an attached negotiator; payload_auth requires provider.
    CHECK_EQ(listener->ConfigureMigration(opts, auth).error(), UV_EINVAL);
    auto reg = uvpp::KcpSessionRegistry::Create();
    CHECK_TRUE(static_cast<bool>(reg));
    uvpp::KcpConvOptions conv_opts;
    conv_opts.enable_conv_negotiation = true;
    auto neg = uvpp::KcpConvNegotiator::Create(*reg, conv_opts);
    CHECK_TRUE(static_cast<bool>(neg));
    CHECK_TRUE(static_cast<bool>(listener->AttachConvNegotiator(*neg)));
    CHECK_EQ(listener->ConfigureMigration(opts, nullptr).error(), UV_EINVAL);
    CHECK_TRUE(static_cast<bool>(listener->ConfigureMigration(opts, auth)));
    CHECK_TRUE(listener->conv_registry() == *reg);
    listener->Close();
  }));

  // Stream-level fail-closed validation and identity accessors.
  std::shared_ptr<KcpStream> stream;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int error = 0;
    auto sock = Udp::Create(thread.loop(), &error);
    CHECK_TRUE(sock != nullptr);
    CHECK_EQ(sock->Bind(Endpoint::LoopbackIpv4(0)), 0);
    stream = KcpStream::Adopt(sock, ep, KcpConfig::Preset(KcpMode::kFast3), 0x00050006u);
    CHECK_TRUE(stream != nullptr);
    CHECK_EQ(stream->ConfigureMigration("peer-x", "tok-x", 0xCAFEBABEu, opts, nullptr).error(), UV_EINVAL);
    CHECK_EQ(stream->ConfigureMigration("peer-x", "", 0xCAFEBABEu, opts, auth).error(), UV_EACCES);
    KcpMigrationOptions plain;
    plain.payload_auth = false;
    plain.kcp_plain_auto_migrate = true;
    CHECK_TRUE(static_cast<bool>(
        stream->ConfigureMigration("peer-x", "", 0xCAFEBABEu, plain, nullptr)));
    CHECK_EQ(stream->peer_id(), std::string("peer-x"));
    CHECK_EQ(stream->session_tag(), 0xCAFEBABEu);
    CHECK_TRUE(stream->primary_remote() == ep);
    CHECK_EQ(stream->migration_stats().migrate_tag, 0ull);
    stream->Abort();
  }));

  thread.Stop();
  thread.Join();
}

// Real KCP over three UDP sockets: a client datagram is authenticated and then
// fed to the server as if the client's source port had rebinding-migrated to C.
// The server's subsequent ACK/data must be sent to C (new primary_remote), not A.
static void RunUdpMigrationAckTest(bool payload_auth, bool plain_auto) {
  LoopThread thread("uvpp.kcp_migration.udp");
  CHECK_EQ(thread.Start(), 0);
  auto auth = std::make_shared<FakeAuth>();
  const std::uint32_t conv = 0x00060007u;
  const std::uint32_t tag = payload_auth ? 0x55667788u : 0x00000000u;

  std::shared_ptr<Udp> sock_a;
  std::shared_ptr<Udp> sock_b;
  std::shared_ptr<Udp> sock_c;
  std::shared_ptr<KcpStream> client;
  std::shared_ptr<KcpStream> server;
  uvpp_test::Text captured_at_b;
  uvpp_test::Text captured_at_c;
  std::atomic<int> b_packets{0};
  std::atomic<int> c_packets{0};

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int error = 0;
    sock_a = Udp::Create(thread.loop(), &error);
    sock_b = Udp::Create(thread.loop(), &error);
    sock_c = Udp::Create(thread.loop(), &error);
    CHECK_TRUE(sock_a && sock_b && sock_c);
    CHECK_EQ(sock_a->Bind(Endpoint::LoopbackIpv4(0)), 0);
    CHECK_EQ(sock_b->Bind(Endpoint::LoopbackIpv4(0)), 0);
    CHECK_EQ(sock_c->Bind(Endpoint::LoopbackIpv4(0)), 0);
    const Endpoint ep_a = sock_a->Local();
    const Endpoint ep_b = sock_b->Local();

    KcpConfig cfg = KcpConfig::Preset(KcpMode::kFast3);
    cfg.send_window = 64;
    cfg.recv_window = 64;
    cfg.interval_ms = 10;
    client = KcpStream::Adopt(sock_a, ep_b, cfg, conv);
    server = KcpStream::Adopt(sock_b, ep_a, cfg, conv);
    CHECK_TRUE(client && server);
    KcpMigrationOptions opts;
    opts.payload_auth = payload_auth;
    opts.kcp_plain_auto_migrate = plain_auto;
    opts.migrate_min_interval = 200ms;
    CHECK_TRUE(static_cast<bool>(
        client->ConfigureMigration("peer-q", "tok-q", tag, opts, payload_auth ? auth : nullptr)));
    CHECK_TRUE(static_cast<bool>(
        server->ConfigureMigration("peer-q", "tok-q", tag, opts, payload_auth ? auth : nullptr)));

    CHECK_EQ(sock_b->RecvStart([&](int status, const Endpoint&, std::string_view data) {
      if (status < 0) return;
      captured_at_b.assign(data.data(), data.size());
      ++b_packets;
    }), 0);
    CHECK_EQ(sock_c->RecvStart([&](int status, const Endpoint&, std::string_view data) {
      if (status < 0) return;
      captured_at_c.assign(data.data(), data.size());
      ++c_packets;
    }), 0);

    // Client tick sends its (sealed/tagged) KCP datagram to B.
    UVPP_GO(thread.loop(), WriteOnly(client, "ping"));
  }));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return b_packets.load() > 0; }, 5s));
  const std::string packet = captured_at_b.str();
  CHECK_TRUE(!packet.empty());

  // Simulate NAT rebinding: same KCP peer packet arrives from C instead of A.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    const Endpoint ep_c = sock_c->Local();
    const int rc = server->Feed(Bytes(packet), ep_c);
    CHECK_EQ(rc, 0);
    CHECK_TRUE(server->primary_remote() == ep_c);
    CHECK_EQ(payload_auth ? server->migration_stats().migrate_secure : server->migration_stats().migrate_tag, 1ull);
    UVPP_GO(thread.loop(), WriteOnly(server, "pong"));
  }));

  // Server ACK/data must now target C, proving SendTo uses migrated peer.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return c_packets.load() > 0; }, 5s));
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    client->Abort();
    server->Abort();
  }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(kcp_migration, udp_ciphertext_migration_redirects_ack_and_send_to_new_address) {
  RunUdpMigrationAckTest(true, false);
}

UVPP_TEST(kcp_migration, udp_plain_tag_migration_redirects_ack_and_send_to_new_address) {
  RunUdpMigrationAckTest(false, true);
}

UVPP_TEST(kcp_migration, udp_plain_off_drops_new_address_and_keeps_primary) {
  LoopThread thread("uvpp.kcp_migration.plain-off");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<Udp> sock_a;
  std::shared_ptr<Udp> sock_b;
  std::shared_ptr<Udp> sock_c;
  std::shared_ptr<KcpStream> server;
  std::atomic<int> c_packets{0};
  const std::uint32_t conv = 0x00070008u;
  const std::uint32_t tag = 0x01020304u;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int error = 0;
    sock_a = Udp::Create(thread.loop(), &error);
    sock_b = Udp::Create(thread.loop(), &error);
    sock_c = Udp::Create(thread.loop(), &error);
    CHECK_TRUE(sock_a && sock_b && sock_c);
    CHECK_EQ(sock_a->Bind(Endpoint::LoopbackIpv4(0)), 0);
    CHECK_EQ(sock_b->Bind(Endpoint::LoopbackIpv4(0)), 0);
    CHECK_EQ(sock_c->Bind(Endpoint::LoopbackIpv4(0)), 0);
    KcpConfig cfg = KcpConfig::Preset(KcpMode::kFast3);
    cfg.interval_ms = 10;
    server = KcpStream::Adopt(sock_b, sock_a->Local(), cfg, conv);
    CHECK_TRUE(server != nullptr);
    KcpMigrationOptions opts;
    opts.payload_auth = false;
    opts.kcp_plain_auto_migrate = false;
    CHECK_TRUE(static_cast<bool>(
        server->ConfigureMigration("peer-r", "", tag, opts, nullptr)));
    CHECK_EQ(sock_c->RecvStart([&](int status, const Endpoint&, std::string_view) {
      if (status >= 0) ++c_packets;
    }), 0);
  }));

  // Feed a raw KCP packet from C: no migration, primary stays A, no response to C.
  const std::string raw = MakeKcp(conv, 1, 4);
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(server->Feed(Bytes(raw), sock_c->Local()), 0);
    CHECK_TRUE(server->primary_remote() == sock_a->Local());
    CHECK_EQ(server->migration_stats().migrate_refused_plain, 1ull);
  }));
  CHECK_TRUE(!uvpp_test::WaitFor([&]() { return c_packets.load() > 0; }, 150ms));
  CHECK_TRUE(thread.RunInLoopSync([&]() { server->Abort(); }));
  thread.Stop();
  thread.Join();
}

#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
UVPP_TEST(kcp_migration, scenario_metrics_records_migration_by_tag_and_transport) {
  using uvpp::transport::ConnectionTag;
  using uvpp::transport::Kind;
  using uvpp::transport::ScenarioMetrics;
  auto metrics = ScenarioMetrics::Create();
  CHECK_TRUE(static_cast<bool>(metrics));
  (*metrics)->RecordKcpMigrateSecure(ConnectionTag::kP2pPeer, Kind::kKcp, 2);
  (*metrics)->RecordKcpMigrateTag(ConnectionTag::kP2pPeer, Kind::kKcp, 1);
  (*metrics)->RecordKcpMigrateRefusedPlain(ConnectionTag::kClient, Kind::kKcp, 3);
  (*metrics)->RecordKcpMigrateInvalidTag(ConnectionTag::kP2pPeer, Kind::kKcp, 4);
  auto snap = (*metrics)->TagSnapshot(ConnectionTag::kP2pPeer);
  CHECK_EQ(snap.kcp_migrate_secure, 2ull);
  CHECK_EQ(snap.kcp_migrate_tag, 1ull);
  CHECK_EQ(snap.kcp_migrate_invalid_tag, 4ull);
  CHECK_EQ(snap.by_transport[static_cast<std::size_t>(Kind::kKcp)].kcp_migrate_secure, 2ull);
  auto client = (*metrics)->TagSnapshot(ConnectionTag::kClient);
  CHECK_EQ(client.kcp_migrate_refused_plain, 3ull);
  (*metrics)->Reset();
  CHECK_EQ((*metrics)->TagSnapshot(ConnectionTag::kP2pPeer).kcp_migrate_secure, 0ull);
}
#endif

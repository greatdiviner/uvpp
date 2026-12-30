// v4.08: X25519 + HKDF-SHA256 key schedule, transcript binding, PSK/confirm
// verification, path MAC adapter and AES-256-GCM KcpAuthProvider.
//
// SPDX-License-Identifier: MIT

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {


using uvpp::Endpoint;
using uvpp::IsError;
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
using uvpp::KcpAuthProvider;
using uvpp::AeadAuthProvider;
#endif
using uvpp::P2pCandidate;
using uvpp::Commit;
using uvpp::DataMode;
using uvpp::KeyScheduleInput;
using uvpp::Answer;
using uvpp::CandidateSignal;
using uvpp::KeySchedule;
using uvpp::Offer;
using uvpp::P2pSelect;
using uvpp::SecurityMode;
using uvpp::Transport;
using uvpp::Result;

P2pCandidate MakeCandidate(std::uint16_t id, unsigned short port = 6881) {
  P2pCandidate c;
  c.id = id;
  c.endpoint = Endpoint::LoopbackIpv4(port);
  c.priority = 100;
  c.transport_mask = 0x07;
  c.reachability = uvpp::Reachability::kHost;
  c.direct_public = true;
  return c;
}

Offer MakeOffer() {
  Offer o;
  o.version = uvpp::kUvnpVersion2;
  o.flags = uvpp::kP2pMsgFlagNomination;
  o.session_id = 0x0102030405060708ull;
  o.nonce = 0x1112131415161718ull;
  o.local_peer_id = "peer-a";
  o.key_share.assign(32, static_cast<char>(0x5A));
  o.modes = uvpp::kP2pModeBitQuicCipher | uvpp::kP2pModeBitKcpCipher |
            uvpp::kP2pModeBitKcpCipherFec;
  o.candidates.push_back(MakeCandidate(1));
  return o;
}

Commit MakeCommit() {
  Commit c;
  c.version = uvpp::kUvnpVersion2;
  c.session_id = 0x0102030405060708ull;
  c.conv = 0x55667788u;
  c.session_tag = 0x99AABBCCu;
  c.mode = DataMode::kKcpCipher;
  c.transport = Transport::kKcp;
  c.security = SecurityMode::kAead;
  c.path_id = 1;
  return c;
}

struct Keys {
  std::string priv;
  std::string pub;
};

Keys Gen() {
  auto kp = uvpp::GenerateP2pX25519KeyPair();
  CHECK(kp.has_value());
  CHECK_EQ(kp->private_key.size(), std::size_t{32});
  CHECK_EQ(kp->public_key.size(), std::size_t{32});
  return Keys{kp->private_key, kp->public_key};
}

std::string DeriveTranscript(const Offer& offer, const Commit& commit,
                             bool with_candidate = true) {
  Answer answer;
  answer.version = uvpp::kUvnpVersion2;
  answer.session_id = offer.session_id;
  answer.local_peer_id = "peer-b";
  answer.key_share.assign(32, static_cast<char>(0xA5));
  answer.modes = offer.modes;
  answer.candidates.push_back(MakeCandidate(1));
  P2pSelect select;
  select.version = uvpp::kUvnpVersion2;
  select.session_id = offer.session_id;
  select.mode = DataMode::kKcpCipher;
  select.transport = Transport::kKcp;
  select.security = SecurityMode::kAead;
  select.path_id = 1;
  select.local_candidate_id = 1;
  select.remote_candidate_id = 1;
  std::vector<CandidateSignal> candidates;
  if (with_candidate) {
    CandidateSignal sig;
    sig.version = uvpp::kUvnpVersion2;
    sig.session_id = offer.session_id;
    sig.candidate = MakeCandidate(1);
    candidates.push_back(sig);
  }
  auto tr = uvpp::EncodeUvnpTranscriptV2(offer, answer, candidates, select, commit);
  CHECK(tr.has_value());
  return *tr;
}

}  // namespace

UVPP_TEST(p2p_crypto, key_schedule_symmetric_directional_and_transcript_bound) {
  const Keys a = Gen();
  const Keys b = Gen();
  auto shared_ab = uvpp::DeriveP2pX25519SharedSecret(
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(a.priv.data()), 32),
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(b.pub.data()), 32));
  auto shared_ba = uvpp::DeriveP2pX25519SharedSecret(
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(b.priv.data()), 32),
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(a.pub.data()), 32));
  CHECK(shared_ab.has_value());
  CHECK(shared_ba.has_value());
  CHECK_EQ(shared_ab->size(), std::size_t{32});
  CHECK(*shared_ab == *shared_ba);

  const Offer offer = MakeOffer();
  const Commit commit = MakeCommit();
  const std::string transcript = DeriveTranscript(offer, commit);
  const std::string psk = "shared-psk-1";

  KeyScheduleInput in_a;
  in_a.transcript = transcript;
  in_a.local_private_key = a.priv;
  in_a.peer_public_key = b.pub;
  in_a.psk = psk;
  in_a.session_id = offer.session_id;
  KeyScheduleInput in_b = in_a;
  in_b.local_private_key = b.priv;
  in_b.peer_public_key = a.pub;
  auto sa = uvpp::DeriveP2pKeySchedule(in_a);
  auto sb = uvpp::DeriveP2pKeySchedule(in_b);
  CHECK(sa.has_value());
  CHECK(sb.has_value());
  CHECK(sa->transcript_hash == sb->transcript_hash);
  CHECK(sa->confirm_key == sb->confirm_key);
  CHECK(sa->confirm_tag == sb->confirm_tag);
  CHECK(sa->path_key == sb->path_key);
  CHECK(sa->cookie_key == sb->cookie_key);
  CHECK(sa->migrate_key == sb->migrate_key);
  CHECK(sa->initiator_to_responder == sb->initiator_to_responder);
  CHECK(sa->responder_to_initiator == sb->responder_to_initiator);
  CHECK(sa->initiator_to_responder != sa->responder_to_initiator);
  CHECK(sa->confirm_tag == sb->confirm_tag);
  CHECK(uvpp::VerifyP2pConfirmTag(*sa, sa->confirm_tag).has_value());
  auto peer_tag = sb->confirm_tag;
  CHECK(uvpp::VerifyP2pConfirmTag(*sa, peer_tag).has_value());

  KeyScheduleInput wrong_psk = in_a;
  wrong_psk.psk = "wrong-psk";
  auto sw = uvpp::DeriveP2pKeySchedule(wrong_psk);
  CHECK(sw.has_value());
  CHECK(sw->confirm_tag != sa->confirm_tag);
  CHECK(IsError(uvpp::VerifyP2pConfirmTag(*sa, sw->confirm_tag), UV_EACCES));

  // Tampering the transcript (e.g. P2pSelect/Commit/candidate list) changes every key.
  auto tampered_transcript = DeriveTranscript(offer, commit, false);
  CHECK(tampered_transcript != transcript);
  KeyScheduleInput tampered = in_a;
  tampered.transcript = tampered_transcript;
  auto st = uvpp::DeriveP2pKeySchedule(tampered);
  CHECK(st.has_value());
  CHECK(st->transcript_hash != sa->transcript_hash);
  CHECK(st->migrate_key != sa->migrate_key);
  CHECK(st->confirm_tag != sa->confirm_tag);
  CHECK(IsError(uvpp::VerifyP2pConfirmTag(*sa, st->confirm_tag), UV_EACCES));

  // Invalid key material is rejected fail-closed.
  KeyScheduleInput bad = in_a;
  bad.local_private_key.clear();
  CHECK_EQ((uvpp::DeriveP2pKeySchedule(bad)).error(), UV_EINVAL);
  bad = in_a;
  bad.peer_public_key.assign(32, '\0');  // low-order point -> all-zero shared secret
  CHECK(!(uvpp::DeriveP2pKeySchedule(bad)).has_value());

  // Path probe MAC adapter round-trips and rejects tampered input.
#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP
  const auto auth = uvpp::MakeP2pPathProbeAuth(std::span<const std::uint8_t>(
      sa->path_key.data(), sa->path_key.size()));
  const std::string probe = "probe-body";
  auto mac = auth.sign(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(probe.data()), probe.size()));
  CHECK(mac.has_value());
  CHECK(auth.verify(std::span<const std::uint8_t>(
                        reinterpret_cast<const std::uint8_t*>(probe.data()), probe.size()),
                    *mac));
  std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes> zero_mac{};
  // PathProbeAuth::verify returns bool (constant-time compare).
  CHECK(!auth.verify(std::span<const std::uint8_t>(
                         reinterpret_cast<const std::uint8_t*>(probe.data()), probe.size()),
                     zero_mac));
#endif
}

#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP && defined(UVPP_HAS_KCP_CONV_MIGRATION) && UVPP_HAS_KCP_CONV_MIGRATION
UVPP_TEST(p2p_crypto, aead_provider_seals_opens_and_rejects_tampering) {
  std::array<std::uint8_t, 32> base{};
  for (std::size_t i = 0; i < base.size(); ++i) base[i] = static_cast<std::uint8_t>(i + 1);
  auto created = AeadAuthProvider::Create(base);
  CHECK(created.has_value());
  auto provider = *created;
  auto key_res = provider->DeriveKey("session-token-1");
  CHECK(key_res.has_value());
  const std::string key = *key_res;
  CHECK(!key.empty());
  auto key2 = provider->DeriveKey("session-token-1");
  auto key3 = provider->DeriveKey("session-token-2");
  CHECK(key2.has_value());
  CHECK(key3.has_value());
  CHECK(key == *key2);
  CHECK(key != *key3);
  CHECK(!provider->DeriveKey("").has_value());

  const std::string plaintext = "uvpp-aead-kcp-payload";
  const std::string aad = "uvpp-kcp-aad-v1";
  auto as_bytes = [](const std::string& s) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                         s.size());
  };
  auto sealed = provider->Seal(as_bytes(plaintext), key, aad);
  CHECK(sealed.has_value());
  CHECK(sealed->size() >= plaintext.size() + 12 + 16);
  auto opened = provider->Open(as_bytes(*sealed), key, aad);
  CHECK(opened.has_value());
  CHECK_EQ(*opened, plaintext);

  // Wrong AAD / key / ciphertext / tag all fail closed.
  CHECK(IsError(provider->Open(as_bytes(*sealed), key, "other-aad"), UV_EACCES));
  CHECK(IsError(provider->Open(as_bytes(*sealed), *key3, aad), UV_EACCES));
  std::string flipped = *sealed;
  flipped[flipped.size() - 1] ^= 0x01;
  CHECK(IsError(provider->Open(as_bytes(flipped), key, aad), UV_EACCES));
  flipped = *sealed;
  flipped[15] ^= 0x80;
  CHECK(IsError(provider->Open(as_bytes(flipped), key, aad), UV_EACCES));
  const std::string shortcipher = "short";
  CHECK(!(provider->Open(as_bytes(shortcipher), key, aad)).has_value());
  std::array<std::uint8_t, 16> short_key{};
  CHECK_EQ((AeadAuthProvider::Create(short_key)).error(), UV_EINVAL);
}
#endif  // UVPP_HAS_KCP

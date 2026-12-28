// v4.07: UVNP v2 common header, fixed Binder/Probe packets and the built-in
// proto3 wire codec (golden / negative / limits).
//
// SPDX-License-Identifier: MIT

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::P2pAbort;
using uvpp::P2pAnswer;
using uvpp::P2pCandidate;
using uvpp::P2pCandidateSignal;
using uvpp::P2pCapability;
using uvpp::P2pCapabilitySet;
using uvpp::P2pCommit;
using uvpp::P2pDataMode;
using uvpp::P2pMessageType;
using uvpp::P2pNegotiationMessage;
using uvpp::P2pOffer;
using uvpp::P2pReachability;
using uvpp::P2pSecurityMode;
using uvpp::P2pSelect;
using uvpp::P2pTransport;
using uvpp::P2pTlv;
using uvpp::ProtoReader;
using uvpp::ProtoWireType;
using uvpp::ProtoWriter;
using uvpp::Result;
using uvpp::UvnpBinderMessage;
using uvpp::UvnpHeader;
using uvpp::UvnpMsgType;
using uvpp::UvnpProbeMessage;

std::span<const std::uint8_t> Bytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                       s.size());
}

Endpoint Ep(const char* ip, unsigned short port) {
  Endpoint ep;
  if (Endpoint::ParseIpv4(ip, port, &ep) != 0) return Endpoint();
  return ep;
}

P2pCandidate Candidate(std::uint16_t id, unsigned short port) {
  P2pCandidate c;
  c.id = id;
  c.endpoint = Ep("203.0.113.7", port);
  c.transport_mask = static_cast<std::uint8_t>(
      uvpp::P2pTransportBit(P2pTransport::kKcp) | uvpp::P2pTransportBit(P2pTransport::kQuic));
  c.reachability = P2pReachability::kDirectPublic;
  c.direct_public = true;
  c.priority = 1000u + id;
  c.latency_ms = 12;
  c.loss_permille = 3;
  c.relay_cost = 0;
  return c;
}

P2pCapability Cap(P2pTransport transport, P2pSecurityMode security, bool migration, bool fec,
                  std::uint8_t preference) {
  P2pCapability cap;
  cap.transport = transport;
  cap.security = security;
  cap.supports_migration = migration;
  cap.supports_fec = fec;
  cap.preference = preference;
  return cap;
}

P2pOffer MakeOffer() {
  P2pOffer offer;
  offer.version = uvpp::kUvnpVersion2;
  offer.flags = uvpp::kP2pMsgFlagNomination | uvpp::kP2pMsgFlagRelayAllowed;
  offer.session_id = 0x1122334455667788ull;
  offer.nonce = 0xA1A2A3A4A5A6A7A8ull;
  offer.expires_ms = 1760000000000ull;
  offer.preferred_order = 7;
  offer.tie_breaker = 9;
  offer.modes = uvpp::kP2pModeBitQuicCipher | uvpp::kP2pModeBitKcpCipher |
                uvpp::kP2pModeBitKcpCipherFec;
  offer.local_peer_id = "peer-offer";
  offer.signaling_ticket = "ticket-1";
  offer.key_share.assign(32, static_cast<char>(0x5A));
  CHECK(offer.capabilities
            .Add(Cap(P2pTransport::kQuic, P2pSecurityMode::kTransportNative, true, false, 7))
            .has_value());
  CHECK(offer.capabilities
            .Add(Cap(P2pTransport::kKcp, P2pSecurityMode::kAead, true, true, 5))
            .has_value());
  offer.candidates.push_back(Candidate(1, 6881));
  offer.candidates.push_back(Candidate(2, 6882));
  P2pTlv tlv;
  tlv.id = 7;
  tlv.flags = 0;
  tlv.value = "opt";
  offer.extra_tlvs.push_back(tlv);
  return offer;
}

std::string WrapBody(std::uint8_t type, std::uint16_t flags, std::uint64_t session,
                     const std::string& body) {
  std::string out;
  out.append("UVNP");
  out.push_back(static_cast<char>(uvpp::kUvnpVersion2));
  out.push_back(static_cast<char>(type));
  out.push_back(static_cast<char>(flags & 0xFF));
  out.push_back(static_cast<char>((flags >> 8) & 0xFF));
  for (int i = 0; i < 8; ++i) out.push_back(static_cast<char>((session >> (8 * i)) & 0xFF));
  const auto len = static_cast<std::uint32_t>(body.size());
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((len >> (8 * i)) & 0xFF));
  out.append(body);
  return out;
}

std::string BodyOf(const std::string& packet) { return packet.substr(uvpp::kUvnpHeaderBytes); }

}  // namespace

UVPP_TEST(p2p_wire, proto_primitives_unknown_fields_and_limits) {
  ProtoWriter writer(128);
  CHECK(writer.WriteVarint(1, 0).has_value());
  CHECK(writer.WriteVarint(2, 127).has_value());
  CHECK(writer.WriteVarint(3, 128).has_value());
  CHECK(writer.WriteVarint(4, 0xFFFFFFFFFFFFFFFFull).has_value());
  CHECK(writer.WriteFixed32(5, 0x11223344u).has_value());
  CHECK(writer.WriteFixed64(6, 0x0102030405060708ull).has_value());
  const std::string text = "hello";
  CHECK(writer.WriteString(7, text).has_value());
  const std::string bytes = writer.bytes();

  ProtoReader reader(Bytes(bytes));
  std::uint32_t field = 0;
  ProtoWireType type{};
  CHECK(reader.ReadTag(&field, &type).has_value());
  CHECK_EQ(field, std::uint32_t{1});
  CHECK(type == ProtoWireType::kVarint);
  auto v1 = reader.ReadVarint();
  CHECK(v1.has_value());
  CHECK_EQ(*v1, std::uint64_t{0});
  CHECK(reader.ReadTag(&field, &type).has_value());
  auto v2 = reader.ReadVarint();
  CHECK(v2.has_value());
  CHECK_EQ(*v2, std::uint64_t{127});
  CHECK(reader.ReadTag(&field, &type).has_value());
  auto v3 = reader.ReadVarint();
  CHECK(v3.has_value());
  CHECK_EQ(*v3, std::uint64_t{128});
  CHECK(reader.ReadTag(&field, &type).has_value());
  auto v4 = reader.ReadVarint();
  CHECK(v4.has_value());
  CHECK_EQ(*v4, std::uint64_t{0xFFFFFFFFFFFFFFFFull});
  CHECK(reader.ReadTag(&field, &type).has_value());
  CHECK(type == ProtoWireType::kFixed32);
  auto f32 = reader.ReadFixed32();
  CHECK(f32.has_value());
  CHECK_EQ(*f32, std::uint32_t{0x11223344u});
  CHECK(reader.ReadTag(&field, &type).has_value());
  CHECK(type == ProtoWireType::kFixed64);
  auto f64 = reader.ReadFixed64();
  CHECK(f64.has_value());
  CHECK_EQ(*f64, std::uint64_t{0x0102030405060708ull});
  CHECK(reader.ReadTag(&field, &type).has_value());
  CHECK(type == ProtoWireType::kLengthDelimited);
  auto str = reader.ReadBytes();
  CHECK(str.has_value());
  CHECK_EQ(str->size(), text.size());
  CHECK(std::memcmp(str->data(), text.data(), text.size()) == 0);
  CHECK(reader.empty());

  // Unknown field skipping: field 99 varint.
  ProtoWriter extra(64);
  CHECK(extra.WriteVarint(99, 12345).has_value());
  ProtoReader skip_reader(Bytes(extra.bytes()));
  CHECK(skip_reader.ReadTag(&field, &type).has_value());
  CHECK_EQ(field, std::uint32_t{99});
  CHECK(skip_reader.SkipField(type).has_value());
  CHECK(skip_reader.empty());

  // Group wire type 3 is unsupported; field 0 and excessive field numbers rejected.
  const std::array<std::uint8_t, 1> group_tag{0x0B};
  ProtoReader group_reader(group_tag);
  CHECK(IsError(group_reader.ReadTag(&field, &type), UV_ENOTSUP));
  const std::array<std::uint8_t, 1> zero_tag{0x00};
  ProtoReader zero_reader(zero_tag);
  CHECK(IsError(zero_reader.ReadTag(&field, &type), UV_EINVAL));

  // 11-byte overlong varint rejected.
  std::vector<std::uint8_t> overlong(11, 0x80);
  overlong.push_back(0x01);
  ProtoReader overlong_reader(overlong);
  CHECK(IsError(overlong_reader.ReadVarint(), UV_EINVAL));

  // 10th byte with excess bits rejected.
  std::array<std::uint8_t, 10> bad10{};
  bad10.fill(0x80);
  bad10[9] = 0x02;
  ProtoReader bad10_reader(bad10);
  CHECK(IsError(bad10_reader.ReadVarint(), UV_EINVAL));

  // Truncated length-delimited payload rejected.
  ProtoWriter truncated(32);
  CHECK(truncated.WriteString(1, "abc").has_value());
  std::string cut = truncated.bytes();
  cut.pop_back();
  ProtoReader cut_reader(Bytes(cut));
  CHECK(cut_reader.ReadTag(&field, &type).has_value());
  CHECK(IsError(cut_reader.ReadBytes(), UV_EINVAL));

  // Writer hard cap.
  ProtoWriter tight(4);
  CHECK(IsError(tight.WriteString(1, "abcdefgh"), UV_E2BIG));
  ProtoWriter badfield(16);
  CHECK(IsError(badfield.WriteVarint(0, 1), UV_EINVAL));
}

UVPP_TEST(p2p_wire, header_stun_binder_and_probe_wire) {
  std::array<std::uint8_t, 20> stun{};
  stun[0] = 0x21;
  stun[1] = 0x12;
  stun[2] = 0xA4;
  stun[3] = 0x42;
  CHECK(uvpp::UvnpIsStunMagic(stun));
  CHECK_FALSE(uvpp::UvnpIsStunMagic(std::span<const std::uint8_t>(stun.data(), 3)));
  CHECK(IsError(uvpp::ParseUvnpHeader(stun), UV_EINVAL));

  UvnpBinderMessage binder;
  binder.session_id = 0x0102030405060708ull;
  binder.flags = uvpp::kUvnpFlagNomination;
  binder.txid = 0xAABBCCDDEEFF0011ull;
  binder.challenge = 0x123456789ABCDEF0ull;
  binder.priority = 0xCAFEBABEu;
  binder.nonce = 0xDEADBEEFu;
  auto binder_packet = uvpp::EncodeUvnpBinder(binder);
  CHECK(binder_packet.has_value());
  CHECK_EQ(binder_packet->size(), std::size_t{44});
  CHECK(binder_packet->size() >= uvpp::kUvnpMinBinderBytes &&
        binder_packet->size() <= uvpp::kUvnpMaxBinderBytes);
  auto binder_header = uvpp::ParseUvnpHeader(Bytes(*binder_packet));
  CHECK(binder_header.has_value());
  CHECK_EQ(static_cast<int>(binder_header->version), static_cast<int>(uvpp::kUvnpVersion2));
  CHECK_EQ(static_cast<int>(binder_header->type), static_cast<int>(UvnpMsgType::kBinder));
  CHECK_EQ(binder_header->body_len, std::uint32_t{24});
  auto decoded_binder = uvpp::DecodeUvnpBinder(Bytes(*binder_packet));
  CHECK(decoded_binder.has_value());
  CHECK_EQ(decoded_binder->session_id, binder.session_id);
  CHECK_EQ(decoded_binder->flags, binder.flags);
  CHECK_EQ(decoded_binder->txid, binder.txid);
  CHECK_EQ(decoded_binder->challenge, binder.challenge);
  CHECK_EQ(decoded_binder->priority, binder.priority);
  CHECK_EQ(decoded_binder->nonce, binder.nonce);
  CHECK_FALSE(uvpp::DecodeUvnpBinder(Bytes(binder_packet->substr(0, binder_packet->size() - 1)))
                  .has_value());
  UvnpBinderMessage bad_binder = binder;
  bad_binder.flags = uvpp::kUvnpFlagProtobuf;
  CHECK(IsError(uvpp::EncodeUvnpBinder(bad_binder), UV_EINVAL));

  UvnpProbeMessage probe;
  probe.session_id = 0x1122334455667788ull;
  probe.flags = uvpp::kUvnpFlagNomination;
  probe.path_id = 0x00010002u;
  probe.txid = 0x0102030405060708ull;
  probe.challenge = 0x1112131415161718ull;
  probe.priority = 42;
  probe.ttl_ms = 2500;
  probe.seq = 2;
  probe.sent_ms = 123456;
  probe.payload.assign(100, static_cast<char>(0xAB));
  std::array<std::uint8_t, uvpp::kUvnpProbeMacBytes> mac{};
  for (std::size_t i = 0; i < mac.size(); ++i) mac[i] = static_cast<std::uint8_t>(i + 1);
  auto probe_packet = uvpp::EncodeUvnpProbe(probe, mac);
  CHECK(probe_packet.has_value());
  CHECK_EQ(probe_packet->size(), std::size_t{20 + 40 + 100 + 16});
  auto probe_header = uvpp::ParseUvnpHeader(Bytes(*probe_packet));
  CHECK(probe_header.has_value());
  CHECK_EQ(static_cast<int>(probe_header->type), static_cast<int>(UvnpMsgType::kProbePing));
  CHECK((probe_header->flags & uvpp::kUvnpFlagAuthenticated) != 0);
  auto decoded_probe = uvpp::DecodeUvnpProbe(Bytes(*probe_packet));
  CHECK(decoded_probe.has_value());
  CHECK(decoded_probe->has_mac);
  CHECK_EQ(decoded_probe->session_id, probe.session_id);
  CHECK_EQ(decoded_probe->flags, probe_header->flags);
  CHECK_EQ(decoded_probe->path_id, probe.path_id);
  CHECK_EQ(decoded_probe->txid, probe.txid);
  CHECK_EQ(decoded_probe->challenge, probe.challenge);
  CHECK_EQ(decoded_probe->priority, probe.priority);
  CHECK_EQ(decoded_probe->ttl_ms, probe.ttl_ms);
  CHECK_EQ(decoded_probe->seq, probe.seq);
  CHECK_EQ(decoded_probe->sent_ms, probe.sent_ms);
  CHECK_EQ(decoded_probe->payload.size(), probe.payload.size());
  CHECK_EQ(decoded_probe->payload, probe.payload);
  CHECK(decoded_probe->mac == mac);
  auto mac_input = uvpp::UvnpProbeMacInput(Bytes(*probe_packet));
  CHECK(mac_input.has_value());
  CHECK_EQ(mac_input->size(), probe_packet->size() - uvpp::kUvnpProbeMacBytes);
  CHECK(std::memcmp(mac_input->data(), probe_packet->data(), mac_input->size()) == 0);

  // Missing MAC while claiming authentication is rejected.
  UvnpProbeMessage missing_mac = probe;
  missing_mac.flags = uvpp::kUvnpFlagAuthenticated;
  CHECK(IsError(uvpp::EncodeUvnpProbe(missing_mac, {}), UV_EINVAL));
  // Wrong MAC length rejected.
  std::array<std::uint8_t, 4> short_mac{};
  CHECK(IsError(uvpp::EncodeUvnpProbe(probe, short_mac), UV_EINVAL));
  // Whole packet stays <= 1200: payload 1124 is the max (20+40+1124+16=1200).
  UvnpProbeMessage max_probe = probe;
  max_probe.payload.assign(1124, 'x');
  auto max_packet = uvpp::EncodeUvnpProbe(max_probe, mac);
  CHECK(max_packet.has_value());
  CHECK_EQ(max_packet->size(), std::size_t{1200});
  UvnpProbeMessage over_probe = probe;
  over_probe.payload.assign(1125, 'x');
  CHECK(IsError(uvpp::EncodeUvnpProbe(over_probe, mac), UV_E2BIG));

  // Truncated probe and header-level bad version/type/flags fail closed.
  CHECK(IsError(uvpp::DecodeUvnpProbe(std::span<const std::uint8_t>()), UV_EINVAL));
  std::string bad_version = *probe_packet;
  bad_version[4] = 3;
  CHECK(IsError(uvpp::ParseUvnpHeader(Bytes(bad_version)), UV_ENOTSUP));
  std::string bad_flags = *probe_packet;
  bad_flags[7] = static_cast<char>(0x80);
  CHECK(IsError(uvpp::ParseUvnpHeader(Bytes(bad_flags)), UV_ENOTSUP));
  std::string bad_len = *probe_packet;
  bad_len.pop_back();
  CHECK(IsError(uvpp::ParseUvnpHeader(Bytes(bad_len)), UV_EINVAL));
  CHECK(IsError(uvpp::EncodeUvnpPacket(UvnpMsgType::kBinder, 1, 0,
                                       std::vector<std::uint8_t>(60, 0)),
                UV_E2BIG));
  CHECK(IsError(uvpp::EncodeUvnpPacket(UvnpMsgType::kProbePing, 1, 0,
                                       std::vector<std::uint8_t>(1200, 0)),
                UV_E2BIG));
}

UVPP_TEST(p2p_wire, negotiate_v2_roundtrip_all_message_types) {
  // Offer
  const P2pOffer offer = MakeOffer();
  auto offer_packet = uvpp::EncodeUvnpNegotiationPacket(offer);
  CHECK(offer_packet.has_value());
  CHECK(offer_packet->size() <= uvpp::kUvnpMaxNegotiateBytes);
  auto oh = uvpp::ParseUvnpHeader(Bytes(*offer_packet));
  CHECK(oh.has_value());
  CHECK_EQ(static_cast<int>(oh->type), static_cast<int>(UvnpMsgType::kP2pNegotiate));
  CHECK((oh->flags & uvpp::kUvnpFlagProtobuf) != 0);
  CHECK_EQ(oh->session_id, offer.session_id);
  auto peeked = uvpp::PeekUvnpNegotiationType(Bytes(*offer_packet));
  CHECK(peeked.has_value());
  CHECK(*peeked == P2pMessageType::kOffer);
  auto offer_msg = uvpp::DecodeUvnpNegotiationPacket(Bytes(*offer_packet));
  CHECK(offer_msg.has_value());
  CHECK(std::holds_alternative<P2pOffer>(*offer_msg));
  const auto& dec_offer = std::get<P2pOffer>(*offer_msg);
  CHECK_EQ(static_cast<int>(dec_offer.version), static_cast<int>(uvpp::kUvnpVersion2));
  CHECK_EQ(dec_offer.flags, offer.flags);
  CHECK_EQ(dec_offer.session_id, offer.session_id);
  CHECK_EQ(dec_offer.nonce, offer.nonce);
  CHECK_EQ(dec_offer.expires_ms, offer.expires_ms);
  CHECK_EQ(dec_offer.preferred_order, offer.preferred_order);
  CHECK_EQ(dec_offer.tie_breaker, offer.tie_breaker);
  CHECK_EQ(dec_offer.modes, offer.modes);
  CHECK_EQ(dec_offer.local_peer_id, offer.local_peer_id);
  CHECK_EQ(dec_offer.signaling_ticket, offer.signaling_ticket);
  CHECK_EQ(dec_offer.key_share, offer.key_share);
  CHECK_EQ(dec_offer.capabilities.size, offer.capabilities.size);
  for (std::size_t i = 0; i < offer.capabilities.size; ++i) {
    CHECK(dec_offer.capabilities.items[i].transport == offer.capabilities.items[i].transport);
    CHECK(dec_offer.capabilities.items[i].security == offer.capabilities.items[i].security);
    CHECK_EQ(dec_offer.capabilities.items[i].supports_migration,
             offer.capabilities.items[i].supports_migration);
    CHECK_EQ(dec_offer.capabilities.items[i].supports_fec,
             offer.capabilities.items[i].supports_fec);
    CHECK_EQ(dec_offer.capabilities.items[i].preference,
             offer.capabilities.items[i].preference);
  }
  CHECK_EQ(dec_offer.candidates.size(), offer.candidates.size());
  CHECK_EQ(dec_offer.candidates[0].endpoint.ToString(), offer.candidates[0].endpoint.ToString());
  CHECK_EQ(dec_offer.candidates[1].priority, offer.candidates[1].priority);
  CHECK_EQ(dec_offer.candidates[1].latency_ms, offer.candidates[1].latency_ms);
  CHECK_EQ(dec_offer.extra_tlvs.size(), offer.extra_tlvs.size());
  CHECK_EQ(dec_offer.extra_tlvs[0].value, offer.extra_tlvs[0].value);

  // Answer
  P2pAnswer answer;
  answer.version = uvpp::kUvnpVersion2;
  answer.flags = uvpp::kP2pMsgFlagRelayAllowed;
  answer.session_id = offer.session_id;
  answer.nonce = 0xB1B2B3B4B5B6B7B8ull;
  answer.modes = offer.modes;
  answer.local_peer_id = "peer-answer";
  answer.key_share.assign(32, static_cast<char>(0x3C));
  CHECK(answer.capabilities
            .Add(Cap(P2pTransport::kQuic, P2pSecurityMode::kTransportNative, true, false, 6))
            .has_value());
  answer.candidates.push_back(Candidate(5, 7000));
  answer.accepted_candidate_ids.push_back(1);
  answer.accepted_candidate_ids.push_back(2);
  answer.error_code = 0;
  auto answer_packet = uvpp::EncodeUvnpNegotiationPacket(answer);
  CHECK(answer_packet.has_value());
  auto answer_msg = uvpp::DecodeUvnpNegotiationPacket(Bytes(*answer_packet));
  CHECK(answer_msg.has_value());
  CHECK(std::holds_alternative<P2pAnswer>(*answer_msg));
  const auto& dec_answer = std::get<P2pAnswer>(*answer_msg);
  CHECK_EQ(dec_answer.nonce, answer.nonce);
  CHECK_EQ(dec_answer.flags, answer.flags);
  CHECK_EQ(dec_answer.modes, answer.modes);
  CHECK_EQ(dec_answer.local_peer_id, answer.local_peer_id);
  CHECK_EQ(dec_answer.key_share, answer.key_share);
  CHECK_EQ(dec_answer.candidates.size(), std::size_t{1});
  CHECK_EQ(dec_answer.candidates[0].id, std::uint16_t{5});
  CHECK_EQ(dec_answer.accepted_candidate_ids.size(), std::size_t{2});
  CHECK_EQ(dec_answer.accepted_candidate_ids[1], std::uint16_t{2});
  CHECK_EQ(dec_answer.error_code, std::int32_t{0});

  // Candidate signal
  P2pCandidateSignal signal;
  signal.version = uvpp::kUvnpVersion2;
  signal.flags = uvpp::kP2pMsgFlagTrickle;
  signal.session_id = offer.session_id;
  signal.candidate = Candidate(9, 7100);
  auto signal_packet = uvpp::EncodeUvnpNegotiationPacket(signal);
  CHECK(signal_packet.has_value());
  auto signal_msg = uvpp::DecodeUvnpNegotiationPacket(Bytes(*signal_packet));
  CHECK(signal_msg.has_value());
  CHECK(std::holds_alternative<P2pCandidateSignal>(*signal_msg));
  const auto& dec_signal = std::get<P2pCandidateSignal>(*signal_msg);
  CHECK_EQ(dec_signal.candidate.id, std::uint16_t{9});
  CHECK_EQ(dec_signal.candidate.endpoint.ToString(), signal.candidate.endpoint.ToString());
  CHECK_EQ(dec_signal.flags, signal.flags);

  // Select
  P2pSelect select;
  select.version = uvpp::kUvnpVersion2;
  select.flags = uvpp::kP2pMsgFlagNomination;
  select.session_id = offer.session_id;
  select.mode = P2pDataMode::kQuicCipher;
  select.transport = P2pTransport::kQuic;
  select.security = P2pSecurityMode::kTransportNative;
  select.path_id = 0x00010002u;
  select.local_candidate_id = 1;
  select.remote_candidate_id = 5;
  select.tie_breaker = 77;
  auto select_packet = uvpp::EncodeUvnpNegotiationPacket(select);
  CHECK(select_packet.has_value());
  auto select_msg = uvpp::DecodeUvnpNegotiationPacket(Bytes(*select_packet));
  CHECK(select_msg.has_value());
  CHECK(std::holds_alternative<P2pSelect>(*select_msg));
  const auto& dec_select = std::get<P2pSelect>(*select_msg);
  CHECK(dec_select.mode == P2pDataMode::kQuicCipher);
  CHECK(dec_select.transport == P2pTransport::kQuic);
  CHECK(dec_select.security == P2pSecurityMode::kTransportNative);
  CHECK_EQ(dec_select.path_id, select.path_id);
  CHECK_EQ(dec_select.local_candidate_id, std::uint16_t{1});
  CHECK_EQ(dec_select.remote_candidate_id, std::uint16_t{5});
  CHECK_EQ(dec_select.tie_breaker, select.tie_breaker);
  CHECK_EQ(dec_select.flags, select.flags);

  // Commit
  P2pCommit commit;
  commit.version = uvpp::kUvnpVersion2;
  commit.session_id = offer.session_id;
  commit.mode = P2pDataMode::kKcpCipher;
  commit.transport = P2pTransport::kKcp;
  commit.security = P2pSecurityMode::kAead;
  commit.path_id = select.path_id;
  commit.conv = 0x12345678u;
  commit.session_tag = 0x9ABCDEF0u;
  auto commit_packet = uvpp::EncodeUvnpNegotiationPacket(commit);
  CHECK(commit_packet.has_value());
  auto commit_msg = uvpp::DecodeUvnpNegotiationPacket(Bytes(*commit_packet));
  CHECK(commit_msg.has_value());
  CHECK(std::holds_alternative<P2pCommit>(*commit_msg));
  const auto& dec_commit = std::get<P2pCommit>(*commit_msg);
  CHECK(dec_commit.mode == P2pDataMode::kKcpCipher);
  CHECK(dec_commit.transport == P2pTransport::kKcp);
  CHECK_EQ(dec_commit.path_id, commit.path_id);
  CHECK_EQ(dec_commit.conv, commit.conv);
  CHECK_EQ(dec_commit.session_tag, commit.session_tag);

  // Abort
  P2pAbort abort;
  abort.version = uvpp::kUvnpVersion2;
  abort.session_id = offer.session_id;
  abort.error_code = -12;
  abort.reason = "cancelled";
  auto abort_packet = uvpp::EncodeUvnpNegotiationPacket(abort);
  CHECK(abort_packet.has_value());
  auto abort_msg = uvpp::DecodeUvnpNegotiationPacket(Bytes(*abort_packet));
  CHECK(abort_msg.has_value());
  CHECK(std::holds_alternative<P2pAbort>(*abort_msg));
  const auto& dec_abort = std::get<P2pAbort>(*abort_msg);
  CHECK_EQ(dec_abort.error_code, abort.error_code);
  CHECK_EQ(dec_abort.reason, abort.reason);

  // Deterministic encoding (same message -> identical bytes).
  auto again = uvpp::EncodeUvnpNegotiationPacket(offer);
  CHECK(again.has_value());
  CHECK_EQ(*again, *offer_packet);
}

UVPP_TEST(p2p_wire, v1_v2_interop_unknown_fields_and_critical_fail_closed) {
  // v1 TLV packet still decodes through the dual-version entry point.
  P2pOffer v1_offer = MakeOffer();
  v1_offer.version = uvpp::kP2pNegotiationVersion;
  v1_offer.extra_tlvs.clear();
  v1_offer.flags = uvpp::kP2pMsgFlagTrickle;
  auto v1_packet = uvpp::EncodeP2pOffer(v1_offer);
  CHECK(v1_packet.has_value());
  CHECK_EQ(static_cast<int>((*v1_packet)[4]), static_cast<int>(uvpp::kP2pNegotiationVersion));
  auto v1_type = uvpp::PeekUvnpNegotiationType(Bytes(*v1_packet));
  CHECK(v1_type.has_value());
  CHECK(*v1_type == P2pMessageType::kOffer);
  auto v1_msg = uvpp::DecodeUvnpNegotiationPacket(Bytes(*v1_packet));
  CHECK(v1_msg.has_value());
  CHECK(std::holds_alternative<P2pOffer>(*v1_msg));
  CHECK_EQ(std::get<P2pOffer>(*v1_msg).session_id, v1_offer.session_id);
  // Legacy DecodeP2pMessage remains v1-only; v2 packets are not misparsed there.
  auto v2_packet = uvpp::EncodeUvnpNegotiationPacket(MakeOffer());
  CHECK(v2_packet.has_value());
  CHECK(IsError(uvpp::DecodeP2pMessage(Bytes(*v2_packet)), UV_ENOTSUP));
  CHECK(IsError(uvpp::DecodeP2pMessage(Bytes(*v2_packet)), UV_ENOTSUP));
  CHECK(uvpp::DecodeUvnpNegotiationPacket(Bytes(*v1_packet)).has_value());

  // Unknown envelope field (field 15, varint 1) is skipped in normal mode.
  std::string body = BodyOf(*v2_packet);
  body.push_back(static_cast<char>(0x78));
  body.push_back(static_cast<char>(0x01));
  std::string with_unknown = WrapBody(static_cast<std::uint8_t>(UvnpMsgType::kP2pNegotiate),
                                      uvpp::kUvnpFlagProtobuf, MakeOffer().session_id, body);
  auto decoded = uvpp::DecodeUvnpNegotiationPacket(Bytes(with_unknown));
  CHECK(decoded.has_value());
  CHECK(std::holds_alternative<P2pOffer>(*decoded));
  CHECK_EQ(std::get<P2pOffer>(*decoded).session_id, MakeOffer().session_id);

  // With kUvnpFlagCritical set, the same unknown field fails closed.
  std::string with_critical = WrapBody(
      static_cast<std::uint8_t>(UvnpMsgType::kP2pNegotiate),
      static_cast<std::uint16_t>(uvpp::kUvnpFlagProtobuf | uvpp::kUvnpFlagCritical),
      MakeOffer().session_id, body);
  CHECK(IsError(uvpp::DecodeUvnpNegotiationPacket(Bytes(with_critical)), UV_ENOTSUP));

  // Unknown protobuf field inside a nested Offer is also skipped/rejected by flag.
  std::string inner = BodyOf(*v2_packet);
  // Strip the envelope tag+len prefix: envelope starts with field 1 (0x0A) + varint len.
  std::size_t inner_off = 1;
  std::size_t len = 0;
  std::size_t shift = 0;
  while (inner_off < inner.size()) {
    const std::uint8_t b = static_cast<std::uint8_t>(inner[inner_off++]);
    len |= static_cast<std::size_t>(b & 0x7F) << shift;
    if ((b & 0x80) == 0) break;
    shift += 7;
  }
  inner = inner.substr(inner_off, len);
  inner.push_back(static_cast<char>(0x78));
  inner.push_back(static_cast<char>(0x01));
  ProtoWriter envelope(1180);
  CHECK(envelope.WriteBytes(1, Bytes(inner)).has_value());
  std::string nested_unknown = WrapBody(static_cast<std::uint8_t>(UvnpMsgType::kP2pNegotiate),
                                        uvpp::kUvnpFlagProtobuf, MakeOffer().session_id,
                                        envelope.bytes());
  CHECK(uvpp::DecodeUvnpNegotiationPacket(Bytes(nested_unknown)).has_value());

  // Wrong magic, unsupported version, wrong type, missing protobuf flag.
  std::string bad_magic = *v2_packet;
  bad_magic[0] = 'X';
  CHECK(IsError(uvpp::DecodeUvnpNegotiationPacket(Bytes(bad_magic)), UV_EINVAL));
  std::string bad_version = *v2_packet;
  bad_version[4] = 9;
  CHECK(IsError(uvpp::DecodeUvnpNegotiationPacket(Bytes(bad_version)), UV_ENOTSUP));
  std::string wrong_type = *v2_packet;
  wrong_type[5] = static_cast<char>(UvnpMsgType::kBinder);
  CHECK(IsError(uvpp::DecodeUvnpNegotiationPacket(Bytes(wrong_type)), UV_EINVAL));
  CHECK(IsError(uvpp::PeekUvnpNegotiationType(Bytes(v2_packet->substr(0, 10))), UV_EINVAL));
  std::string truncated = v2_packet->substr(0, v2_packet->size() - 3);
  CHECK(IsError(uvpp::DecodeUvnpNegotiationPacket(Bytes(truncated)), UV_EINVAL));
}

UVPP_TEST(p2p_wire, negotiate_v2_size_limits_and_invalid_fields) {
  // Oversized v2 negotiation body (signaling ticket pushes it past 1200 bytes).
  P2pOffer big = MakeOffer();
  big.version = uvpp::kUvnpVersionLegacy;
  big.candidates.clear();
  for (std::uint16_t i = 0; i < uvpp::kP2pMaxCandidates; ++i) {
    big.candidates.push_back(Candidate(static_cast<std::uint16_t>(i + 10),
                                       7000 + static_cast<unsigned short>(i)));
  }
  big.signaling_ticket.assign(900, 't');
  CHECK(uvpp::EncodeP2pOffer(big).has_value());  // v1 TLV has a much larger ceiling
  CHECK(IsError(uvpp::EncodeUvnpNegotiationPacket(big), UV_E2BIG));

  // Critical extra TLV is rejected on v2 decode as well.
  auto packet_with_critical_tlv = [&]() {
    P2pOffer offer = MakeOffer();
    P2pTlv tlv;
    tlv.id = 55;
    tlv.flags = uvpp::kP2pTlvFlagCritical;
    tlv.value = "x";
    offer.extra_tlvs.push_back(tlv);
    return offer;
  };
  auto critical_tlv = packet_with_critical_tlv();
  // The encoder itself refuses critical TLVs (unknown critical is fail closed).
  CHECK(IsError(uvpp::EncodeUvnpNegotiationPacket(critical_tlv), UV_ENOTSUP));

  // Missing required fields: zero session id and zero candidate id.
  P2pOffer zero_session = MakeOffer();
  zero_session.session_id = 0;
  CHECK(IsError(uvpp::EncodeUvnpNegotiationPacket(zero_session), UV_EINVAL));
  P2pOffer zero_candidate = MakeOffer();
  zero_candidate.candidates[0].id = 0;
  CHECK(IsError(uvpp::EncodeUvnpNegotiationPacket(zero_candidate), UV_EINVAL));
  P2pOffer zero_mask = MakeOffer();
  zero_mask.candidates[0].transport_mask = 0;
  CHECK(IsError(uvpp::EncodeUvnpNegotiationPacket(zero_mask), UV_EINVAL));
  P2pOffer empty_ep = MakeOffer();
  empty_ep.candidates[0].endpoint = Endpoint();
  CHECK(IsError(uvpp::EncodeUvnpNegotiationPacket(empty_ep), UV_EINVAL));

  // Envelope with zero recognized oneof fields fails closed.
  ProtoWriter unknown_only(64);
  CHECK(unknown_only.WriteVarint(15, 7).has_value());
  std::string no_payload = WrapBody(static_cast<std::uint8_t>(UvnpMsgType::kP2pNegotiate),
                                    uvpp::kUvnpFlagProtobuf, 123, unknown_only.bytes());
  CHECK(IsError(uvpp::DecodeUvnpNegotiationPacket(Bytes(no_payload)), UV_EINVAL));

  // Two recognized oneof payloads (Offer + Abort) -> UV_EINVAL.
  P2pAbort abort;
  abort.version = uvpp::kUvnpVersion2;
  abort.session_id = MakeOffer().session_id;
  abort.reason = "x";
  auto abort_pkt = uvpp::EncodeUvnpNegotiationPacket(abort);
  CHECK(abort_pkt.has_value());
  const std::string offer_body = BodyOf(*uvpp::EncodeUvnpNegotiationPacket(MakeOffer()));
  const std::string abort_body = BodyOf(*abort_pkt);
  std::string both = offer_body + abort_body;
  std::string both_packet = WrapBody(static_cast<std::uint8_t>(UvnpMsgType::kP2pNegotiate),
                                     uvpp::kUvnpFlagProtobuf, MakeOffer().session_id, both);
  CHECK(IsError(uvpp::DecodeUvnpNegotiationPacket(Bytes(both_packet)), UV_EINVAL));
}
// The data plane's whole outer header is two bytes: `0xA5 | type`.  No version,
// no session id, no body length - the datagram boundary is the length and the
// inner protocol owns the multiplexing key.
UVPP_TEST(p2p_wire, data_prefix_is_two_bytes_and_fails_closed) {
  // The discriminator has to sit in the one band that STUN, QUIC short headers
  // and QUIC long headers all leave free (0x80..0xBF).
  static_assert(uvpp::kUvnpDataPrefix > 0x3F, "0x00..0x3F is the STUN type-byte band");
  static_assert((uvpp::kUvnpDataPrefix & 0x40) == 0, "0x40 is QUIC's fixed bit");
  static_assert((uvpp::kUvnpDataPrefix & 0x80) != 0, "a QUIC long header has 0x80 set");
  static_assert((uvpp::kUvnpDataPrefix & 0xC0) == 0x80, "must not be a valid QUIC first byte");

  const std::string body = "kcp-segment";
  auto kcp = uvpp::EncodeUvnpDataPacket(UvnpMsgType::kKcpPayload, Bytes(body));
  CHECK(kcp.has_value());
  CHECK_EQ(kcp->size(), std::size_t{2} + body.size());
  CHECK_EQ(static_cast<unsigned char>((*kcp)[0]), uvpp::kUvnpDataPrefix);
  CHECK_EQ(static_cast<unsigned char>((*kcp)[1]), 0x04);
  CHECK_EQ(kcp->substr(2), body);

  auto quic = uvpp::EncodeUvnpDataPacket(UvnpMsgType::kQuicPayload, Bytes(body));
  CHECK(quic.has_value());
  CHECK_EQ(static_cast<unsigned char>((*quic)[1]), 0x05);
  CHECK_EQ(quic->size(), std::size_t{2} + body.size());

  // Only the two payload types may take the short form; every other byte value
  // is a control type and must keep the 20-byte common header.
  for (int t = 0; t < 256; ++t) {
    const auto raw = static_cast<std::uint8_t>(t);
    const auto type = static_cast<UvnpMsgType>(raw);
    const bool is_data = uvpp::UvnpIsDataPayloadType(raw);
    CHECK_EQ(is_data, raw == 0x04 || raw == 0x05);
    auto encoded = uvpp::EncodeUvnpDataPacket(type, Bytes(body));
    if (is_data) {
      CHECK(encoded.has_value());
      CHECK_EQ(static_cast<unsigned char>((*encoded)[1]), raw);
    } else {
      CHECK(IsError(encoded, UV_EINVAL));
    }
  }

  // The prefix alone is not a datagram, and 0xA5 is the only accepted first
  // byte - that single compare is the whole dispatch cost on the hot path.
  CHECK(IsError(uvpp::EncodeUvnpDataPacket(UvnpMsgType::kKcpPayload,
                                           std::span<const std::uint8_t>()),
                UV_EINVAL));
  for (int b = 0; b < 256; ++b) {
    std::array<std::uint8_t, 2> probe{static_cast<std::uint8_t>(b), 0x04};
    CHECK_EQ(uvpp::UvnpIsDataPrefix(probe), b == uvpp::kUvnpDataPrefix);
  }
  CHECK(!uvpp::UvnpIsDataPrefix(std::span<const std::uint8_t>()));

  // The prefix counts against one datagram, it does not sit on top of it.
  const std::string huge(uvpp::kUvnpMaxDatagramBytes, 'x');
  CHECK(IsError(uvpp::EncodeUvnpDataPacket(UvnpMsgType::kQuicPayload, Bytes(huge)),
                UV_E2BIG));
  const std::string just_fits(uvpp::kUvnpMaxDatagramBytes - 2, 'x');
  CHECK(uvpp::EncodeUvnpDataPacket(UvnpMsgType::kQuicPayload, Bytes(just_fits)).has_value());
}

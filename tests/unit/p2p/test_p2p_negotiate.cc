// v4.06: UVNP wire messages, capability intersection, deterministic selection
// and the negotiation state machine.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

namespace {

using uvpp::Endpoint;
using uvpp::MakeP2pCapabilities;
using uvpp::Error;
using uvpp::P2pAbort;
using uvpp::P2pAnswer;
using uvpp::P2pCandidate;
using uvpp::P2pCandidateSignal;
using uvpp::P2pCapability;
using uvpp::P2pCapabilitySet;
using uvpp::P2pCommit;
using uvpp::P2pDataMode;
using uvpp::P2pLocalEnvironment;
using uvpp::P2pNegotiationMachine;
using uvpp::P2pNegotiationMessage;
using uvpp::P2pNegotiationState;
using uvpp::P2pNegotiationTimeouts;
using uvpp::P2pOffer;
using uvpp::P2pReachability;
using uvpp::P2pSecurityMode;
using uvpp::P2pSelect;
using uvpp::P2pSelectionPolicy;
using uvpp::P2pTlv;
using uvpp::P2pTransitionKind;
using uvpp::P2pTransport;
using uvpp::Result;

P2pCapability Cap(P2pTransport transport, P2pSecurityMode security, bool migration = false,
                  bool fec = false, std::uint8_t preference = 0, bool relay = false) {
  P2pCapability cap;
  cap.transport = transport;
  cap.security = security;
  cap.supports_migration = migration;
  cap.supports_fec = fec;
  cap.supports_relay = relay;
  cap.preference = preference;
  return cap;
}

P2pLocalEnvironment Env(bool quic = true, bool tcp = true, bool fec = true) {
  P2pLocalEnvironment env;
  env.quic_available = quic;
  env.tcp_tls_available = tcp;
  env.kcp_fec_available = fec;
  return env;
}

P2pCapabilitySet FullCaps() {
  P2pCapabilitySet caps;
  caps.Add(Cap(P2pTransport::kQuic, P2pSecurityMode::kAead, true, false, 4));
  caps.Add(Cap(P2pTransport::kQuic, P2pSecurityMode::kTransportNative, true, false, 7));
  caps.Add(Cap(P2pTransport::kKcp, P2pSecurityMode::kAead, true, true, 5));
  caps.Add(Cap(P2pTransport::kTcp, P2pSecurityMode::kTransportNative, false, false, 3));
  return caps;
}

P2pCandidate Cand(std::uint16_t id, unsigned short port, std::uint8_t mask,
                  P2pReachability reach = P2pReachability::kDirectPublic,
                  bool direct_public = true, std::uint16_t latency = 20,
                  std::uint16_t loss = 0, std::uint16_t relay_cost = 0) {
  P2pCandidate candidate;
  candidate.id = id;
  Endpoint endpoint;
  Endpoint::ParseIpv4("203.0.113.10", port, &endpoint);
  candidate.endpoint = endpoint;
  candidate.transport_mask = mask;
  candidate.reachability = reach;
  candidate.direct_public = direct_public;
  candidate.priority = id;
  candidate.latency_ms = latency;
  candidate.loss_permille = loss;
  candidate.relay_cost = relay_cost;
  return candidate;
}

P2pOffer MakeOffer(std::uint64_t session = 42) {
  P2pOffer offer;
  offer.session_id = session;
  offer.nonce = 0x1122334455667788ull;
  offer.expires_ms = 123456789ull;
  offer.tie_breaker = 0;
  offer.local_peer_id = "peer-a";
  offer.signaling_ticket = "ticket-a";
  offer.key_share = "pub-a";
  offer.capabilities = FullCaps();
  offer.candidates.push_back(Cand(1, 40001,
                                  uvpp::P2pTransportBit(P2pTransport::kKcp) |
                                      uvpp::P2pTransportBit(P2pTransport::kQuic) |
                                      uvpp::P2pTransportBit(P2pTransport::kTcp)));
  offer.candidates.push_back(Cand(2, 40002,
                                  uvpp::P2pTransportBit(P2pTransport::kKcp) |
                                      uvpp::P2pTransportBit(P2pTransport::kQuic),
                                  P2pReachability::kReflexive, false, 80, 120, 50));
  offer.modes = uvpp::P2pSupportedDataModes(offer.capabilities, Env());
  return offer;
}

P2pAnswer MakeAnswer(const P2pOffer& offer) {
  P2pAnswer answer;
  answer.session_id = offer.session_id;
  answer.nonce = offer.nonce;
  answer.local_peer_id = "peer-b";
  answer.key_share = "pub-b";
  answer.capabilities = FullCaps();
  answer.candidates.push_back(Cand(7, 41001,
                                   uvpp::P2pTransportBit(P2pTransport::kKcp) |
                                       uvpp::P2pTransportBit(P2pTransport::kQuic) |
                                       uvpp::P2pTransportBit(P2pTransport::kTcp)));
  answer.candidates.push_back(Cand(8, 41002,
                                   uvpp::P2pTransportBit(P2pTransport::kQuic) |
                                       uvpp::P2pTransportBit(P2pTransport::kKcp),
                                   P2pReachability::kReflexive, false, 40, 30, 20));
  answer.modes = uvpp::P2pSupportedDataModes(answer.capabilities, Env());
  return answer;
}

std::span<const std::uint8_t> Bytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

P2pSelectionPolicy DefaultPolicy() { return P2pSelectionPolicy{}; }

P2pSelect MakeValidSelect(const P2pOffer& offer, const P2pAnswer& answer,
                          const P2pLocalEnvironment& env) {
  auto selection = uvpp::SelectP2pPath(offer, answer, DefaultPolicy(), env);
  CHECK(static_cast<bool>(selection));
  P2pSelect select;
  select.session_id = offer.session_id;
  select.mode = selection->mode;
  select.transport = selection->transport;
  select.security = selection->security;
  select.path_id = selection->path_id;
  select.local_candidate_id = selection->local_candidate_id;
  select.remote_candidate_id = selection->remote_candidate_id;
  return select;
}

}  // namespace

UVPP_TEST(p2p_negotiate, uvn_p_roundtrip_all_message_types_and_canonical_tlvs) {
  P2pOffer offer = MakeOffer();
  offer.capabilities = MakeP2pCapabilities({
      Cap(P2pTransport::kTcp, P2pSecurityMode::kTransportNative, false, false, 3),
      Cap(P2pTransport::kQuic, P2pSecurityMode::kTransportNative, true, false, 7),
      Cap(P2pTransport::kKcp, P2pSecurityMode::kAead, true, true, 5),
  });
  offer.modes = uvpp::P2pSupportedDataModes(offer.capabilities, Env());
  offer.extra_tlvs.push_back(P2pTlv{200, 0, "optional-b"});
  offer.extra_tlvs.push_back(P2pTlv{100, 0, "optional-a"});

  auto encoded = uvpp::EncodeP2pOffer(offer);
  CHECK(static_cast<bool>(encoded));
  CHECK_EQ(encoded->size() >= 20u, true);
  CHECK(uvpp::IsP2pNegotiationMessage(Bytes(*encoded)));
  auto type = uvpp::PeekP2pMessageType(Bytes(*encoded));
  CHECK(static_cast<bool>(type));
  CHECK_EQ(static_cast<int>(*type), static_cast<int>(uvpp::P2pMessageType::kOffer));

  auto decoded = uvpp::DecodeP2pOffer(Bytes(*encoded));
  CHECK(static_cast<bool>(decoded));
  CHECK_EQ(decoded->session_id, offer.session_id);
  CHECK_EQ(decoded->nonce, offer.nonce);
  CHECK_EQ(decoded->local_peer_id, std::string("peer-a"));
  CHECK_EQ(decoded->capabilities.size, 3u);
  CHECK_EQ(decoded->extra_tlvs.size(), 2u);
  CHECK_EQ(decoded->extra_tlvs[0].id, 100u);
  CHECK_EQ(decoded->extra_tlvs[1].id, 200u);
  CHECK_EQ(decoded->candidates.size(), 2u);
  CHECK_EQ(decoded->candidates[0].endpoint.ToString(), std::string("203.0.113.10:40001"));
  CHECK(decoded->candidates[0].direct_public);
  CHECK(decoded->candidates[1].reachability == P2pReachability::kReflexive);
  CHECK_EQ(decoded->candidates[1].relay_cost, 50u);
  auto reencoded = uvpp::EncodeP2pOffer(*decoded);
  CHECK(static_cast<bool>(reencoded));
  CHECK_EQ(*reencoded, *encoded);
  auto variant = uvpp::DecodeP2pMessage(Bytes(*encoded));
  CHECK(static_cast<bool>(variant));
  CHECK(std::holds_alternative<P2pOffer>(*variant));

  P2pAnswer answer = MakeAnswer(offer);
  answer.accepted_candidate_ids = {1, 2};
  answer.error_code = 0;
  auto ea = uvpp::EncodeP2pAnswer(answer);
  CHECK(static_cast<bool>(ea));
  auto da = uvpp::DecodeP2pAnswer(Bytes(*ea));
  CHECK(static_cast<bool>(da));
  CHECK_EQ(da->accepted_candidate_ids.size(), 2u);
  CHECK_EQ(da->local_peer_id, std::string("peer-b"));

  P2pCandidateSignal signal;
  signal.session_id = offer.session_id;
  signal.candidate = Cand(9, 42000, uvpp::P2pTransportBit(P2pTransport::kQuic));
  auto es = uvpp::EncodeP2pCandidateSignal(signal);
  CHECK(static_cast<bool>(es));
  auto ds = uvpp::DecodeP2pCandidateSignal(Bytes(*es));
  CHECK(static_cast<bool>(ds));
  CHECK_EQ(ds->candidate.id, 9u);

  P2pSelect select = MakeValidSelect(offer, answer, Env());
  auto esel = uvpp::EncodeP2pSelect(select);
  CHECK(static_cast<bool>(esel));
  auto dsel = uvpp::DecodeP2pSelect(Bytes(*esel));
  CHECK(static_cast<bool>(dsel));
  CHECK_EQ(dsel->path_id, select.path_id);

  P2pCommit commit;
  commit.session_id = offer.session_id;
  commit.mode = select.mode;
  commit.transport = select.transport;
  commit.security = select.security;
  commit.path_id = select.path_id;
  commit.conv = 0xCAFEBABE;
  commit.session_tag = 0x12345678;
  auto ec = uvpp::EncodeP2pCommit(commit);
  CHECK(static_cast<bool>(ec));
  auto dc = uvpp::DecodeP2pCommit(Bytes(*ec));
  CHECK(static_cast<bool>(dc));
  CHECK_EQ(dc->conv, 0xCAFEBABEu);
  CHECK_EQ(dc->session_tag, 0x12345678u);

  P2pAbort abort;
  abort.session_id = offer.session_id;
  abort.error_code = UV_EACCES;
  abort.reason = "no intersection";
  auto eab = uvpp::EncodeP2pAbort(abort);
  CHECK(static_cast<bool>(eab));
  auto dab = uvpp::DecodeP2pAbort(Bytes(*eab));
  CHECK(static_cast<bool>(dab));
  CHECK_EQ(dab->reason, std::string("no intersection"));
  auto mixed = uvpp::DecodeP2pMessage(Bytes(*eab));
  CHECK(static_cast<bool>(mixed));
  CHECK(std::holds_alternative<P2pAbort>(*mixed));
}

UVPP_TEST(p2p_negotiate, unknown_version_flags_critical_tlv_and_optional_passthrough) {
  P2pOffer offer = MakeOffer();
  offer.extra_tlvs.push_back(P2pTlv{77, 0, "keep-me"});
  auto encoded = uvpp::EncodeP2pOffer(offer);
  CHECK(static_cast<bool>(encoded));
  auto passthrough = uvpp::DecodeP2pOffer(Bytes(*encoded));
  CHECK(static_cast<bool>(passthrough));
  CHECK_EQ(passthrough->extra_tlvs.size(), 1u);
  CHECK_EQ(passthrough->extra_tlvs[0].value, std::string("keep-me"));

  std::string bad_version = *encoded;
  bad_version[4] = 2;
  CHECK(uvpp::IsError(uvpp::DecodeP2pOffer(Bytes(bad_version)), UV_ENOTSUP));
  CHECK(uvpp::IsError(uvpp::PeekP2pMessageType(Bytes(bad_version)), UV_ENOTSUP));
  CHECK(uvpp::IsError(uvpp::DecodeP2pMessage(Bytes(bad_version)), UV_ENOTSUP));

  std::string bad_flags = *encoded;
  bad_flags[7] = static_cast<char>(0x80);
  CHECK(uvpp::IsError(uvpp::DecodeP2pOffer(Bytes(bad_flags)), UV_ENOTSUP));

  P2pOffer critical = MakeOffer();
  critical.extra_tlvs.push_back(P2pTlv{88, uvpp::kP2pTlvFlagCritical, "must-understand"});
  auto critical_bytes = uvpp::EncodeP2pOffer(critical);
  CHECK(static_cast<bool>(critical_bytes));
  CHECK(uvpp::IsError(uvpp::DecodeP2pOffer(Bytes(*critical_bytes)), UV_ENOTSUP));

  std::string bad_magic = *encoded;
  bad_magic[0] = 'X';
  CHECK_FALSE(uvpp::IsP2pNegotiationMessage(Bytes(bad_magic)));
  CHECK(uvpp::IsError(uvpp::DecodeP2pOffer(Bytes(bad_magic)), UV_EINVAL));
}

UVPP_TEST(p2p_negotiate, malformed_truncation_limits_and_type_mismatch) {
  P2pOffer offer = MakeOffer();
  auto encoded = uvpp::EncodeP2pOffer(offer);
  CHECK(static_cast<bool>(encoded));
  for (std::size_t cut : {std::size_t{0}, std::size_t{4}, std::size_t{19}, encoded->size() - 1}) {
    std::string truncated = encoded->substr(0, cut);
    auto result = uvpp::DecodeP2pOffer(Bytes(truncated));
    CHECK_FALSE(result);
  }
  std::string trailing = *encoded;
  trailing.push_back('\x00');
  CHECK(uvpp::IsError(uvpp::DecodeP2pOffer(Bytes(trailing)), UV_EINVAL));

  std::string wrong_type = *encoded;
  wrong_type[5] = static_cast<char>(uvpp::P2pMessageType::kAnswer);
  CHECK(uvpp::IsError(uvpp::DecodeP2pOffer(Bytes(wrong_type)), UV_EINVAL));

  P2pOffer too_many_tlvs = MakeOffer();
  for (int i = 0; i < 17; ++i) too_many_tlvs.extra_tlvs.push_back(P2pTlv{static_cast<std::uint16_t>(i), 0, "x"});
  CHECK(uvpp::IsError(uvpp::EncodeP2pOffer(too_many_tlvs), UV_E2BIG));

  P2pOffer oversized_tlv = MakeOffer();
  oversized_tlv.extra_tlvs.push_back(P2pTlv{1, 0, std::string(1025, 'z')});
  CHECK(uvpp::IsError(uvpp::EncodeP2pOffer(oversized_tlv), UV_E2BIG));

  P2pOffer too_many_candidates = MakeOffer();
  too_many_candidates.candidates.clear();
  for (int i = 1; i <= 33; ++i) {
    too_many_candidates.candidates.push_back(
        Cand(static_cast<std::uint16_t>(i), 50000, uvpp::P2pTransportBit(P2pTransport::kQuic)));
  }
  CHECK(uvpp::IsError(uvpp::EncodeP2pOffer(too_many_candidates), UV_E2BIG));

  P2pOffer zero_candidate = MakeOffer();
  zero_candidate.candidates[0].id = 0;
  CHECK(uvpp::IsError(uvpp::EncodeP2pOffer(zero_candidate), UV_EINVAL));

  P2pOffer zero_mask = MakeOffer();
  zero_mask.candidates[0].transport_mask = 0;
  CHECK(uvpp::IsError(uvpp::EncodeP2pOffer(zero_mask), UV_EINVAL));

  P2pOffer zero_session = MakeOffer(0);
  CHECK(uvpp::IsError(uvpp::EncodeP2pOffer(zero_session), UV_EINVAL));

  P2pCapabilitySet nine;
  const P2pTransport transports[] = {P2pTransport::kKcp, P2pTransport::kQuic, P2pTransport::kTcp};
  const P2pSecurityMode securities[] = {P2pSecurityMode::kAead, P2pSecurityMode::kTransportNative,
                                        P2pSecurityMode::kPlainTag, P2pSecurityMode::kPlain};
  for (int i = 0; i < 9; ++i) {
    auto added = nine.Add(Cap(transports[i % 3], securities[i / 3]));
    if (i < 8) CHECK(static_cast<bool>(added));
    else CHECK(uvpp::IsError(added, UV_E2BIG));
  }
  CHECK_EQ(nine.size, 8u);
  CHECK(uvpp::IsError(nine.Add(Cap(P2pTransport::kKcp, P2pSecurityMode::kAead)), UV_EEXIST));
}

UVPP_TEST(p2p_negotiate, capability_intersection_recomputes_and_environment_gates) {
  P2pOffer offer = MakeOffer();
  P2pAnswer answer = MakeAnswer(offer);
  CHECK_EQ(uvpp::P2pIntersectDataModes(offer, answer, Env()), std::uint8_t{0x0F});

  // Forged advertisement: answer claims every mode but only actually supports KCP.
  P2pAnswer forged = answer;
  forged.modes = 0x0F;
  forged.capabilities = MakeP2pCapabilities({Cap(P2pTransport::kKcp, P2pSecurityMode::kAead)});
  CHECK_EQ(uvpp::P2pIntersectDataModes(offer, forged, Env()),
           std::uint8_t{uvpp::kP2pModeBitKcpCipher});
  auto forged_mode = uvpp::ChooseP2pInitialMode(offer, forged, DefaultPolicy(), Env());
  CHECK(static_cast<bool>(forged_mode));
  CHECK(*forged_mode == P2pDataMode::kKcpCipher);

  // No FEC capability on either side removes the FEC bit even with the environment.
  P2pAnswer no_fec = answer;
  no_fec.capabilities = MakeP2pCapabilities({
      Cap(P2pTransport::kQuic, P2pSecurityMode::kTransportNative),
      Cap(P2pTransport::kKcp, P2pSecurityMode::kAead, false, false),
  });
  no_fec.modes = 0x0F;
  CHECK_EQ(uvpp::P2pIntersectDataModes(offer, no_fec, Env()),
           std::uint8_t{uvpp::kP2pModeBitQuicCipher | uvpp::kP2pModeBitKcpCipher});

  // Disabling QUIC in the local environment eliminates QUIC even if both claim it.
  CHECK_EQ(uvpp::P2pIntersectDataModes(offer, answer, Env(false, true, true)),
           std::uint8_t{uvpp::kP2pModeBitKcpCipher | uvpp::kP2pModeBitKcpCipherFec |
                        uvpp::kP2pModeBitTcpDirect});

  P2pCapabilitySet duplicate = MakeP2pCapabilities({
      Cap(P2pTransport::kQuic, P2pSecurityMode::kAead),
      Cap(P2pTransport::kQuic, P2pSecurityMode::kAead),
  });
  CHECK_EQ(duplicate.size, 1u);
  CHECK(duplicate.Contains(P2pTransport::kQuic, P2pSecurityMode::kAead));
  CHECK(duplicate.Find(P2pTransport::kKcp, P2pSecurityMode::kAead) == nullptr);
}

UVPP_TEST(p2p_negotiate, initial_mode_precedence_tcp_direct_fec_and_errors) {
  P2pOffer offer = MakeOffer();
  P2pAnswer answer = MakeAnswer(offer);

  auto def = uvpp::ChooseP2pInitialMode(offer, answer, DefaultPolicy(), Env());
  CHECK(static_cast<bool>(def));
  CHECK(*def == P2pDataMode::kQuicCipher);

  P2pSelectionPolicy tcp_policy;
  tcp_policy.prefer_direct_public_tcp = true;
  auto tcp = uvpp::ChooseP2pInitialMode(offer, answer, tcp_policy, Env());
  CHECK(static_cast<bool>(tcp));
  CHECK(*tcp == P2pDataMode::kTcpDirect);

  P2pSelectionPolicy lossy;
  lossy.initial_loss_percent = 25.0;
  auto fec = uvpp::ChooseP2pInitialMode(offer, answer, lossy, Env());
  CHECK(static_cast<bool>(fec));
  CHECK(*fec == P2pDataMode::kKcpCipherFec);

  P2pAnswer no_fec = answer;
  no_fec.capabilities = MakeP2pCapabilities({
      Cap(P2pTransport::kQuic, P2pSecurityMode::kTransportNative),
      Cap(P2pTransport::kKcp, P2pSecurityMode::kAead, true, false),
  });
  no_fec.modes = 0xFF;
  auto lossy_quic = uvpp::ChooseP2pInitialMode(offer, no_fec, lossy, Env());
  CHECK(static_cast<bool>(lossy_quic));
  CHECK(*lossy_quic == P2pDataMode::kQuicCipher);

  // Environment without QUIC falls back to KCP cipher.
  auto kcp_only = uvpp::ChooseP2pInitialMode(offer, answer, DefaultPolicy(), Env(false, true, false));
  CHECK(static_cast<bool>(kcp_only));
  CHECK(*kcp_only == P2pDataMode::kKcpCipher);

  P2pAnswer no_common = answer;
  no_common.capabilities = MakeP2pCapabilities({Cap(P2pTransport::kKcp, P2pSecurityMode::kPlainTag)});
  no_common.modes = 0xFF;
  CHECK(uvpp::IsError(uvpp::ChooseP2pInitialMode(offer, no_common, DefaultPolicy(), Env()), UV_ENOTSUP));

  P2pSelectionPolicy conflict;
  conflict.allow_plaintext = true;  // require_secure defaults true
  CHECK(uvpp::IsError(uvpp::ChooseP2pInitialMode(offer, answer, conflict, Env()), UV_EINVAL));

  P2pAnswer refused = answer;
  refused.error_code = UV_EACCES;
  CHECK(uvpp::IsError(uvpp::ChooseP2pInitialMode(offer, refused, DefaultPolicy(), Env()), UV_EACCES));

  P2pOffer wrong_session = offer;
  wrong_session.session_id = 99;
  CHECK_EQ(uvpp::P2pIntersectDataModes(wrong_session, answer, Env()), std::uint8_t{0});
}

UVPP_TEST(p2p_negotiate, deterministic_selection_preferences_migration_and_tiebreak) {
  P2pOffer offer = MakeOffer();
  P2pAnswer answer = MakeAnswer(offer);
  auto first = uvpp::SelectP2pPath(offer, answer, DefaultPolicy(), Env());
  auto second = uvpp::SelectP2pPath(offer, answer, DefaultPolicy(), Env());
  CHECK(static_cast<bool>(first));
  CHECK(static_cast<bool>(second));
  CHECK(first->mode == P2pDataMode::kQuicCipher);
  CHECK(first->security == P2pSecurityMode::kTransportNative);
  CHECK_EQ(first->path_id, second->path_id);
  CHECK_EQ(first->score, second->score);
  // Direct candidate (1,7) is preferred over the relay pair (2,8) once relay cost is applied.
  CHECK_EQ(first->local_candidate_id, 1u);
  CHECK_EQ(first->remote_candidate_id, 7u);
  CHECK_EQ(first->path_id, (1u << 16) | 7u);

  // Tie-break: identical candidates, odd tie_breaker picks the highest path id,
  // even picks the lowest.
  P2pOffer tie_offer = offer;
  tie_offer.candidates.clear();
  tie_offer.candidates.push_back(Cand(10, 40010, uvpp::P2pTransportBit(P2pTransport::kQuic)));
  tie_offer.candidates.push_back(Cand(20, 40020, uvpp::P2pTransportBit(P2pTransport::kQuic)));
  P2pAnswer tie_answer = answer;
  tie_answer.candidates.clear();
  tie_answer.candidates.push_back(Cand(30, 41030, uvpp::P2pTransportBit(P2pTransport::kQuic)));
  tie_answer.candidates.push_back(Cand(40, 41040, uvpp::P2pTransportBit(P2pTransport::kQuic)));
  tie_offer.tie_breaker = 0;
  auto low = uvpp::SelectP2pPath(tie_offer, tie_answer, DefaultPolicy(), Env());
  CHECK(static_cast<bool>(low));
  CHECK_EQ(low->path_id, (10u << 16) | 30u);
  tie_offer.tie_breaker = 1;
  auto high = uvpp::SelectP2pPath(tie_offer, tie_answer, DefaultPolicy(), Env());
  CHECK(static_cast<bool>(high));
  CHECK_EQ(high->path_id, (20u << 16) | 40u);

  // accepted_candidate_ids restricts the offerer's candidate set.
  P2pAnswer restricted = answer;
  restricted.accepted_candidate_ids = {2};
  auto only2 = uvpp::SelectP2pPath(offer, restricted, DefaultPolicy(), Env());
  CHECK(static_cast<bool>(only2));
  CHECK_EQ(only2->local_candidate_id, 2u);

  // Local preference controls selection when no migration support exists.
  P2pOffer pref_offer = offer;
  pref_offer.capabilities = MakeP2pCapabilities({
      Cap(P2pTransport::kQuic, P2pSecurityMode::kTransportNative, false, false, 1),
      Cap(P2pTransport::kKcp, P2pSecurityMode::kAead, false, true, 9),
  });
  P2pAnswer pref_answer = answer;
  pref_answer.capabilities = pref_offer.capabilities;
  P2pOffer low_quic = pref_offer;
  low_quic.modes = 0x0F;
  P2pLocalEnvironment no_quic_env = Env(false, true, true);
  auto kcp_choice = uvpp::SelectP2pPath(low_quic, pref_answer, DefaultPolicy(), no_quic_env);
  CHECK(static_cast<bool>(kcp_choice));
  CHECK(kcp_choice->mode == P2pDataMode::kKcpCipher);
  CHECK_EQ(static_cast<int>(kcp_choice->security), static_cast<int>(P2pSecurityMode::kAead));
}

UVPP_TEST(p2p_negotiate, validate_select_rejects_forged_plaintext_and_mismatch) {
  P2pOffer offer = MakeOffer();
  P2pAnswer answer = MakeAnswer(offer);
  P2pSelect select = MakeValidSelect(offer, answer, Env());
  CHECK(static_cast<bool>(uvpp::ValidateP2pSelect(offer, answer, select, DefaultPolicy(), Env())));

  P2pSelect bad_path = select;
  bad_path.path_id = 0xDEADBEEF;
  CHECK(uvpp::IsError(uvpp::ValidateP2pSelect(offer, answer, bad_path, DefaultPolicy(), Env()),
                      UV_EINVAL));

  P2pSelect bad_session = select;
  bad_session.session_id = offer.session_id + 1;
  CHECK(uvpp::IsError(uvpp::ValidateP2pSelect(offer, answer, bad_session, DefaultPolicy(), Env()),
                      UV_EINVAL));

  P2pSelect plain = select;
  plain.security = P2pSecurityMode::kPlain;
  CHECK(uvpp::IsError(uvpp::ValidateP2pSelect(offer, answer, plain, DefaultPolicy(), Env()),
                      UV_EACCES));

  P2pAnswer restricted = answer;
  restricted.accepted_candidate_ids = {2};
  P2pSelect unaccepted = select;  // select was computed from unrestricted answer (id 1)
  CHECK(uvpp::IsError(uvpp::ValidateP2pSelect(offer, restricted, unaccepted, DefaultPolicy(), Env()),
                      UV_EACCES));

  P2pSelect tcp_direct;
  tcp_direct.session_id = offer.session_id;
  tcp_direct.mode = P2pDataMode::kTcpDirect;
  tcp_direct.transport = P2pTransport::kTcp;
  tcp_direct.security = P2pSecurityMode::kTransportNative;
  tcp_direct.local_candidate_id = 1;
  tcp_direct.remote_candidate_id = 7;
  tcp_direct.path_id = (1u << 16) | 7u;
  CHECK(uvpp::IsError(uvpp::ValidateP2pSelect(offer, answer, tcp_direct, DefaultPolicy(), Env()),
                      UV_ENOTSUP));
  P2pSelectionPolicy tcp_policy;
  tcp_policy.prefer_direct_public_tcp = true;
  CHECK(static_cast<bool>(
      uvpp::ValidateP2pSelect(offer, answer, tcp_direct, tcp_policy, Env())));

  P2pOffer no_quic = offer;
  no_quic.capabilities = MakeP2pCapabilities({Cap(P2pTransport::kKcp, P2pSecurityMode::kAead)});
  no_quic.modes = uvpp::P2pSupportedDataModes(no_quic.capabilities, Env());
  CHECK(uvpp::IsError(uvpp::ValidateP2pSelect(no_quic, answer, select, DefaultPolicy(), Env()),
                      UV_ENOTSUP));

  P2pSelectionPolicy conflict;
  conflict.allow_plaintext = true;
  CHECK(uvpp::IsError(uvpp::ValidateP2pSelect(offer, answer, select, conflict, Env()), UV_EINVAL));
}

UVPP_TEST(p2p_negotiate, negotiation_machine_happy_path_duplicates_and_transcript) {
  auto initiator = P2pNegotiationMachine::Create(42, true);
  auto responder = P2pNegotiationMachine::Create(42, false);
  CHECK(static_cast<bool>(initiator));
  CHECK(static_cast<bool>(responder));

  P2pOffer offer = MakeOffer();
  auto r1 = (*initiator)->SendOffer(offer);
  CHECK(static_cast<bool>(r1));
  CHECK(r1->state == P2pNegotiationState::kOfferSent);
  auto ro = (*responder)->ReceiveOffer(offer);
  CHECK(static_cast<bool>(ro));
  CHECK(ro->state == P2pNegotiationState::kOfferReceived);
  auto dup_offer = (*responder)->ReceiveOffer(offer);
  CHECK(static_cast<bool>(dup_offer));
  CHECK(dup_offer->kind == P2pTransitionKind::kDuplicate);

  P2pAnswer answer = MakeAnswer(offer);
  auto ra = (*responder)->SendAnswer(answer);
  CHECK(static_cast<bool>(ra));
  CHECK(ra->state == P2pNegotiationState::kAnswerSent);
  auto rans = (*initiator)->ReceiveAnswer(answer);
  CHECK(static_cast<bool>(rans));
  CHECK(rans->state == P2pNegotiationState::kAnswerReceived);
  auto dup_answer = (*initiator)->ReceiveAnswer(answer);
  CHECK(static_cast<bool>(dup_answer));
  CHECK(dup_answer->kind == P2pTransitionKind::kDuplicate);

  P2pCandidateSignal trickle;
  trickle.session_id = 42;
  trickle.candidate = offer.candidates[0];
  auto rt = (*initiator)->ReceiveCandidate(trickle);
  CHECK(static_cast<bool>(rt));
  CHECK(rt->kind == P2pTransitionKind::kAccepted);

  P2pSelect select = MakeValidSelect(offer, answer, Env());
  auto rs = (*initiator)->SendSelect(select);
  CHECK(static_cast<bool>(rs));
  CHECK(rs->state == P2pNegotiationState::kSelected);
  auto rrs = (*responder)->ReceiveSelect(select);
  CHECK(static_cast<bool>(rrs));
  CHECK(rrs->state == P2pNegotiationState::kSelected);
  auto dup_select = (*responder)->ReceiveSelect(select);
  CHECK(static_cast<bool>(dup_select));
  CHECK(dup_select->kind == P2pTransitionKind::kDuplicate);

  P2pCommit commit;
  commit.session_id = 42;
  commit.mode = select.mode;
  commit.transport = select.transport;
  commit.security = select.security;
  commit.path_id = select.path_id;
  commit.conv = 777;
  commit.session_tag = 0xAABBCCDD;
  auto rc = (*responder)->SendCommit(commit);
  CHECK(static_cast<bool>(rc));
  CHECK(rc->state == P2pNegotiationState::kCommitted);
  auto rrc = (*initiator)->ReceiveCommit(commit);
  CHECK(static_cast<bool>(rrc));
  CHECK(rrc->state == P2pNegotiationState::kCommitted);
  auto dup_commit = (*initiator)->ReceiveCommit(commit);
  CHECK(static_cast<bool>(dup_commit));
  CHECK(dup_commit->kind == P2pTransitionKind::kDuplicate);
  CHECK_EQ((*initiator)->last_error(), 0);

  auto transcript = uvpp::EncodeP2pTranscript(offer, answer, select, commit);
  CHECK(static_cast<bool>(transcript));
  P2pCommit changed = commit;
  changed.conv = 778;
  auto transcript2 = uvpp::EncodeP2pTranscript(offer, answer, select, changed);
  CHECK(static_cast<bool>(transcript2));
  CHECK(*transcript != *transcript2);

  // Committed machine refuses Cancel; Expire is a no-op.
  CHECK(uvpp::IsError((*initiator)->Cancel(), UV_EPROTO));
  auto ignored = (*initiator)->Expire(0);
  CHECK(static_cast<bool>(ignored));
  CHECK(ignored->kind == P2pTransitionKind::kIgnored);
}

UVPP_TEST(p2p_negotiate, negotiation_machine_order_nonce_abort_and_timeout) {
  auto responder = P2pNegotiationMachine::Create(42, false);
  auto initiator = P2pNegotiationMachine::Create(42, true);
  CHECK(static_cast<bool>(responder));
  CHECK(static_cast<bool>(initiator));

  P2pOffer offer = MakeOffer();
  P2pAnswer answer = MakeAnswer(offer);
  CHECK(uvpp::IsError((*responder)->SendAnswer(answer), UV_EPROTO));
  CHECK(uvpp::IsError((*initiator)->ReceiveOffer(offer), UV_EPERM));
  CHECK(uvpp::IsError((*responder)->SendOffer(offer), UV_EPERM));

  P2pOffer wrong_session = offer;
  wrong_session.session_id = 7;
  CHECK(uvpp::IsError((*responder)->ReceiveOffer(wrong_session), UV_EINVAL));

  CHECK(static_cast<bool>((*responder)->ReceiveOffer(offer)));
  P2pAnswer wrong_nonce = answer;
  wrong_nonce.nonce = 12345;
  CHECK(uvpp::IsError((*responder)->SendAnswer(wrong_nonce), UV_EPROTO));
  CHECK(static_cast<bool>((*responder)->SendAnswer(answer)));

  auto selection = uvpp::SelectP2pPath(offer, answer, DefaultPolicy(), Env());
  CHECK(static_cast<bool>(selection));
  P2pSelect select;
  select.session_id = 42;
  select.mode = selection->mode;
  select.transport = selection->transport;
  select.security = selection->security;
  select.local_candidate_id = selection->local_candidate_id;
  select.remote_candidate_id = selection->remote_candidate_id;
  select.path_id = selection->path_id;

  P2pSelect bad_path = select;
  bad_path.path_id = 1;
  CHECK(uvpp::IsError((*responder)->ReceiveSelect(bad_path), UV_EINVAL));
  CHECK(static_cast<bool>((*responder)->ReceiveSelect(select)));
  CHECK(uvpp::IsError((*responder)->SendSelect(select), UV_EPERM));
  P2pCommit mismatch;
  mismatch.session_id = 42;
  mismatch.mode = select.mode;
  mismatch.transport = select.transport;
  mismatch.security = select.security;
  mismatch.path_id = select.path_id + 1;
  CHECK(uvpp::IsError((*responder)->SendCommit(mismatch), UV_EINVAL));

  // A fresh responder fails on abort and keeps the peer's error code.
  auto aborted = P2pNegotiationMachine::Create(43, false);
  CHECK(static_cast<bool>(aborted));
  P2pOffer offer43 = offer;
  offer43.session_id = 43;
  CHECK(static_cast<bool>((*aborted)->ReceiveOffer(offer43)));
  P2pAbort abort;
  abort.session_id = 43;
  abort.error_code = UV_ECONNREFUSED;
  abort.reason = "peer busy";
  auto ab = (*aborted)->ReceiveAbort(abort);
  CHECK(static_cast<bool>(ab));
  CHECK(ab->state == P2pNegotiationState::kFailed);
  CHECK_EQ((*aborted)->last_error(), UV_ECONNREFUSED);
  auto dup_abort = (*aborted)->ReceiveAbort(abort);
  CHECK(static_cast<bool>(dup_abort));
  CHECK(dup_abort->kind == P2pTransitionKind::kDuplicate);

  // Expiry based on monotonic deadlines.
  P2pNegotiationTimeouts timeouts;
  timeouts.offer_answer = std::chrono::milliseconds(10);
  timeouts.committing = std::chrono::milliseconds(10);
  timeouts.handshake = std::chrono::milliseconds(20);
  auto shortm = P2pNegotiationMachine::Create(44, true, timeouts);
  CHECK(static_cast<bool>(shortm));
  P2pOffer offer44 = offer;
  offer44.session_id = 44;
  CHECK(static_cast<bool>((*shortm)->SendOffer(offer44)));
  auto early = (*shortm)->Expire(1);
  CHECK(static_cast<bool>(early));
  CHECK(early->kind == P2pTransitionKind::kIgnored);
  auto late = (*shortm)->Expire((*shortm)->deadline_ms() + 1);
  CHECK(static_cast<bool>(late));
  CHECK(late->kind == P2pTransitionKind::kAccepted);
  CHECK(late->state == P2pNegotiationState::kFailed);
  CHECK_EQ((*shortm)->last_error(), UV_ETIMEDOUT);
  CHECK(uvpp::IsError((*shortm)->SendOffer(offer44), UV_EPROTO));

  auto cancellable = P2pNegotiationMachine::Create(45, true);
  CHECK(static_cast<bool>(cancellable));
  auto cancelled = (*cancellable)->Cancel();
  CHECK(static_cast<bool>(cancelled));
  CHECK(cancelled->state == P2pNegotiationState::kClosed);
  auto again = (*cancellable)->Cancel();
  CHECK(static_cast<bool>(again));
  CHECK(again->kind == P2pTransitionKind::kDuplicate);

  auto bad_create = P2pNegotiationMachine::Create(0, true);
  CHECK_FALSE(bad_create);
  P2pNegotiationTimeouts zero;
  zero.handshake = std::chrono::milliseconds(0);
  CHECK_FALSE(P2pNegotiationMachine::Create(1, true, zero));
}

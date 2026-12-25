// v4.08: Protobuf signaling messages (identity/token/candidate/schedule/
// resource-index/error/keepalive), <=4KB fragmentation and bounded reassembly.
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::P2pCandidate;
using uvpp::P2pReachability;
using uvpp::P2pSignalingFragmentOptions;
using uvpp::P2pSignalingKind;
using uvpp::P2pSignalingMessage;
using uvpp::P2pSignalingReassembler;
using uvpp::P2pTlv;

P2pCandidate MakeCandidate(std::uint16_t id, unsigned short port) {
  P2pCandidate c;
  c.id = id;
  c.endpoint = Endpoint::LoopbackIpv4(port);
  c.priority = 77;
  c.transport_mask = 0x07;
  c.reachability = P2pReachability::kReflexive;
  c.relay_cost = 2;
  c.latency_ms = 19;
  c.loss_permille = 4;
  return c;
}

}  // namespace

UVPP_TEST(p2p_signaling_wire, protobuf_roundtrip_all_kinds_and_bounds) {
  const std::uint64_t sid = 0x0102030405060708ull;
  for (auto kind : {P2pSignalingKind::kIdentity, P2pSignalingKind::kToken,
                    P2pSignalingKind::kSchedule, P2pSignalingKind::kResourceIndex,
                    P2pSignalingKind::kError, P2pSignalingKind::kKeepalive}) {
    P2pSignalingMessage m;
    m.kind = kind;
    m.session_id = sid;
    m.peer_id = "peer-a";
    m.token = "ticket-abc";
    m.resource_id = "https://cdn.example/f/1";
    m.payload = "opaque-body";
    P2pTlv tlv;
    tlv.id = 9;
    tlv.value = "ext";
    m.extra_tlvs.push_back(tlv);
    auto bytes = uvpp::EncodeP2pSignalingMessage(m);
    CHECK(bytes.has_value());
    auto decoded = uvpp::DecodeP2pSignalingMessage(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bytes->data()), bytes->size()));
    CHECK(decoded.has_value());
    CHECK_EQ(static_cast<int>(decoded->kind), static_cast<int>(kind));
    CHECK_EQ(decoded->session_id, sid);
    CHECK_EQ(decoded->peer_id, std::string("peer-a"));
    CHECK_EQ(decoded->token, std::string("ticket-abc"));
    CHECK_EQ(decoded->resource_id, std::string("https://cdn.example/f/1"));
    CHECK_EQ(decoded->payload, std::string("opaque-body"));
    CHECK_EQ(decoded->extra_tlvs.size(), std::size_t{1});
    CHECK_EQ(decoded->extra_tlvs[0].id, std::uint16_t{9});
  }

  P2pSignalingMessage cand;
  cand.kind = P2pSignalingKind::kCandidate;
  cand.session_id = sid;
  cand.candidate = MakeCandidate(3, 6900);
  cand.has_candidate = true;
  auto encoded = uvpp::EncodeP2pSignalingMessage(cand);
  CHECK(encoded.has_value());
  auto decoded = uvpp::DecodeP2pSignalingMessage(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(encoded->data()), encoded->size()));
  CHECK(decoded.has_value());
  CHECK(decoded->has_candidate);
  CHECK_EQ(decoded->candidate.id, std::uint16_t{3});
  CHECK_EQ(decoded->candidate.endpoint.port(), static_cast<unsigned short>(6900));
  CHECK_EQ(decoded->candidate.priority, std::uint32_t{77});
  CHECK(decoded->candidate.reachability == P2pReachability::kReflexive);
  CHECK_EQ(decoded->candidate.latency_ms, std::uint16_t{19});

  // Critical extra TLV is rejected fail-closed.
  P2pSignalingMessage critical = cand;
  P2pTlv ct;
  ct.id = 10;
  ct.flags = uvpp::kP2pTlvFlagCritical;
  ct.value = "?";
  critical.extra_tlvs.push_back(ct);
  CHECK_EQ((uvpp::EncodeP2pSignalingMessage(critical)).error(), UV_ENOTSUP);

  // Missing candidate / zero session / unknown kind fail.
  P2pSignalingMessage bad = cand;
  bad.has_candidate = false;
  CHECK_EQ((uvpp::EncodeP2pSignalingMessage(bad)).error(), UV_EINVAL);
  bad = cand;
  bad.session_id = 0;
  CHECK_EQ((uvpp::EncodeP2pSignalingMessage(bad)).error(), UV_EINVAL);
  const std::uint8_t garbage[] = {0xFF, 0xFF, 0xFF};
  CHECK(!(uvpp::DecodeP2pSignalingMessage(garbage)).has_value());
}

UVPP_TEST(p2p_signaling_wire, fragments_within_4kb_out_of_order_and_reassembles) {
  const std::uint64_t sid = 0x8877665544332211ull;
  P2pSignalingMessage m;
  m.kind = P2pSignalingKind::kResourceIndex;
  m.session_id = sid;
  m.resource_id = "resource-big";
  m.payload.assign(1800, 'R');
  P2pSignalingFragmentOptions opts;
  opts.message_id = 0x42;
  opts.max_chunk_bytes = 500;
  auto packets = uvpp::FragmentP2pSignalingMessage(sid, m, opts);
  CHECK(packets.has_value());
  CHECK(packets->size() >= 4);
  for (const auto& pkt : *packets) {
    CHECK(pkt.size() <= 4096);
    auto hdr = uvpp::ParseUvnpHeader(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(pkt.data()), pkt.size()));
    CHECK(hdr.has_value());
    CHECK_EQ(hdr->type, static_cast<std::uint8_t>(uvpp::UvnpMsgType::kSignalingFirst));
    CHECK_EQ(hdr->session_id, sid);
    CHECK((hdr->flags & uvpp::kUvnpFlagProtobuf) != 0);
    CHECK(hdr->body_len <= uvpp::kUvnpMaxSignalingBytes);
  }

  P2pSignalingReassembler ra;
  // Deliver fragments in reverse order except the last; only completes at end.
  std::optional<P2pSignalingMessage> result;
  std::vector<std::size_t> order;
  for (std::size_t i = packets->size(); i > 0; --i) order.push_back(i - 1);
  for (std::size_t idx : order) {
    auto got = ra.AddPacket(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>((*packets)[idx].data()), (*packets)[idx].size()));
    CHECK(got.has_value());
    if (got->has_value()) result = **got;
  }
  CHECK(result.has_value());
  CHECK(result->kind == P2pSignalingKind::kResourceIndex);
  CHECK_EQ(result->session_id, sid);
  CHECK_EQ(result->resource_id, std::string("resource-big"));
  CHECK_EQ(result->payload.size(), std::size_t{1800});
  CHECK_EQ(ra.pending(), std::size_t{0});

  // Duplicate fragment is rejected.
  auto got = ra.AddPacket(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>((*packets)[0].data()), (*packets)[0].size()));
  CHECK(got.has_value());
  got = ra.AddPacket(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>((*packets)[0].data()), (*packets)[0].size()));
  CHECK(!(got).has_value());

  // Full packet exceeding 4KB is rejected before encoding.
  std::string huge(4080, 'x');
  auto over = uvpp::EncodeP2pSignalingFragment(
      sid, 1, 0, 1, std::span<const std::uint8_t>(
                       reinterpret_cast<const std::uint8_t*>(huge.data()), huge.size()));
  CHECK(!(over).has_value());
  std::string fits(4020, 'y');
  auto ok = uvpp::EncodeP2pSignalingFragment(
      sid, 2, 0, 1, std::span<const std::uint8_t>(
                      reinterpret_cast<const std::uint8_t*>(fits.data()), fits.size()));
  CHECK(ok.has_value());
  CHECK(ok->size() <= 4096);
}

UVPP_TEST(p2p_signaling_wire, candidate_list_completes_via_signaling_and_limits_hold) {
  const std::uint64_t sid = 0xDEADBEEFCAFEF00Dull;
  P2pSignalingReassembler ra;
  std::vector<P2pCandidate> candidates;
  for (std::uint16_t i = 1; i <= 6; ++i) {
    P2pSignalingMessage m;
    m.kind = P2pSignalingKind::kCandidate;
    m.session_id = sid;
    m.has_candidate = true;
    m.candidate = MakeCandidate(i, static_cast<unsigned short>(7000 + i));
    P2pSignalingFragmentOptions opts;
    opts.message_id = i;
    opts.max_chunk_bytes = 64;  // force multi-fragment candidates
    auto packets = uvpp::FragmentP2pSignalingMessage(sid, m, opts);
    CHECK(packets.has_value());
    for (const auto& pkt : *packets) {
      auto got = ra.AddPacket(std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(pkt.data()), pkt.size()));
      CHECK(got.has_value());
      if (got->has_value()) {
        CHECK((*got)->kind == P2pSignalingKind::kCandidate);
        candidates.push_back((*got)->candidate);
      }
    }
  }
  CHECK_EQ(candidates.size(), std::size_t{6});
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    CHECK_EQ(candidates[i].id, static_cast<std::uint16_t>(i + 1));
    CHECK_EQ(candidates[i].endpoint.port(), static_cast<unsigned short>(7001 + i));
  }

  // max_fragments and max_pending limits fail closed.
  P2pSignalingMessage m;
  m.kind = P2pSignalingKind::kToken;
  m.session_id = sid;
  m.token = "tok";
  P2pSignalingFragmentOptions opts;
  opts.message_id = 99;
  opts.max_chunk_bytes = 16;
  auto packets = uvpp::FragmentP2pSignalingMessage(sid, m, opts);
  CHECK(packets.has_value());
  CHECK(packets->size() > 1);
  P2pSignalingReassembler tiny(1024, 1, 1);
  CHECK_EQ(tiny.AddPacket(std::span<const std::uint8_t>(
                              reinterpret_cast<const std::uint8_t*>((*packets)[0].data()),
                              (*packets)[0].size()))
               .error(),
           UV_E2BIG);

  P2pSignalingReassembler pending_one(1024, 8, 1);
  auto first = pending_one.AddPacket(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>((*packets)[0].data()), (*packets)[0].size()));
  CHECK(first.has_value());
  P2pSignalingMessage other;
  other.kind = P2pSignalingKind::kIdentity;
  other.session_id = sid;
  other.peer_id = "peer-z";
  P2pSignalingFragmentOptions opts2;
  opts2.message_id = 100;
  opts2.max_chunk_bytes = 16;
  auto packets2 = uvpp::FragmentP2pSignalingMessage(sid, other, opts2);
  CHECK(packets2.has_value());
  CHECK_EQ(pending_one.AddPacket(std::span<const std::uint8_t>(
                                     reinterpret_cast<const std::uint8_t*>((*packets2)[0].data()),
                                     (*packets2)[0].size()))
               .error(),
           UV_E2BIG);
}

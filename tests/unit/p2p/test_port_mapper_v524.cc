// v5.24.0: PCP IPv6/ANNOUNCE/PEER (controlled), PortMapper auto renewal and
// mapping-lost callbacks, mapping candidate injection and port preservation.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::Udp;
using namespace uvpp::nat;

void AppendU16(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

void AppendU32(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24) & 0xFF));
  out.push_back(static_cast<char>((value >> 16) & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

std::string MappedIpv4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) {
  std::string out(16, '\0');
  out[10] = static_cast<char>(0xFF);
  out[11] = static_cast<char>(0xFF);
  out[12] = static_cast<char>(a);
  out[13] = static_cast<char>(b);
  out[14] = static_cast<char>(c);
  out[15] = static_cast<char>(d);
  return out;
}

}  // namespace

UVPP_TEST(port_mapper_v524, pcp_ipv6_map_codec_and_result_codes) {
  const Endpoint client = Endpoint::LoopbackIpv6(51820);
  CHECK_TRUE(client.valid());
  MappingRequest request;
  request.protocol = Protocol::kUdp;
  request.internal_port = 51820;
  request.suggested_external_port = 40000;
  request.lifetime_seconds = 3600;
  const std::string nonce(12, '\x11');
  const std::string wire = PcpEncodeMap(request, nonce, client);
  CHECK_EQ(wire.size(), 60u);
  CHECK_EQ(static_cast<unsigned char>(wire[0]), 2u);

  std::string reply;
  reply.push_back(2);
  reply.push_back(static_cast<char>(0x81));
  reply.push_back(0);
  reply.push_back(0);
  AppendU32(reply, 3600);
  reply.append(wire.substr(8, 16));  // echo client IPv6
  reply.append(nonce);
  reply.push_back(17);
  reply.append(3, '\0');
  AppendU16(reply, 51820);
  AppendU16(reply, 40000);
  const unsigned char v6[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7};
  reply.append(reinterpret_cast<const char*>(v6), sizeof(v6));

  auto decoded = PcpDecodeMap(nonce, client, reply);
  CHECK_TRUE(decoded.has_value());
  if (decoded.has_value()) {
    CHECK_EQ(decoded->result, 0);
    CHECK_TRUE(decoded->code == pcp_result_code::kSuccess);
    CHECK_EQ(decoded->lifetime, 3600u);
    CHECK_EQ(decoded->internal_port, 51820);
    CHECK_EQ(decoded->external_port, 40000);
    CHECK_TRUE(decoded->external_address.valid());
    CHECK_EQ(decoded->external_address.family(), AF_INET6);
    CHECK_EQ(decoded->external_address.port(), 40000);
    CHECK_TRUE(decoded->external_address.ToString().find("2001:db8") != std::string::npos);
  }

  CHECK_TRUE(PcpResultCode(8) == pcp_result_code::kNoResources);
  CHECK_TRUE(PcpResultCode(99) == pcp_result_code::kUnknown);
  CHECK_EQ(std::string(PcpResultName(pcp_result_code::kNoResources)), std::string("NO_RESOURCES"));
  CHECK_EQ(std::string(PcpResultName(pcp_result_code::kUnsupportedOpcode)),
           std::string("UNSUPP_OPCODE"));
  CHECK_EQ(PcpResultError(8), static_cast<int>(UV_ENOSPC));
}

UVPP_TEST(port_mapper_v524, pcp_announce_and_peer_codec_and_policy) {
  const Endpoint v4 = Endpoint::LoopbackIpv4(51820);
  const std::string nonce(12, '\x22');
  const std::string announce = PcpEncodeAnnounce(nonce, v4, 60);
  CHECK_EQ(announce.size(), 24u);
  CHECK_EQ(static_cast<unsigned char>(announce[1]), 0u);
  std::string announce_reply(24, '\0');
  announce_reply[0] = 2;
  announce_reply[1] = static_cast<char>(0x80);
  announce_reply[4] = 0;
  announce_reply[5] = 0;
  announce_reply[6] = 0;
  announce_reply[7] = 60;
  announce_reply.replace(8, 16, MappedIpv4(198, 51, 100, 33));
  auto decoded_announce = PcpDecodeAnnounce(nonce, v4, announce_reply);
  CHECK_TRUE(decoded_announce.has_value());
  if (decoded_announce.has_value()) {
    CHECK_EQ(decoded_announce->lifetime, 60u);
    CHECK_TRUE(decoded_announce->code == pcp_result_code::kSuccess);
    CHECK_EQ(decoded_announce->external_address.ToString(), std::string("198.51.100.33:51820"));
  }

  PcpPeerRequest peer_request;
  peer_request.protocol = Protocol::kUdp;
  peer_request.internal_port = 51820;
  peer_request.suggested_external_port = 40000;
  peer_request.lifetime_seconds = 600;
  peer_request.remote = Endpoint::FromString("203.0.113.9:3478", 0);
  peer_request.remote_port = 3478;
  CHECK_TRUE(peer_request.remote.valid());
  const std::string peer_wire = PcpEncodePeer(peer_request, nonce, v4);
  CHECK_EQ(peer_wire.size(), 80u);

  std::string peer_reply(80, '\0');
  peer_reply[0] = 2;
  peer_reply[1] = static_cast<char>(0x82);
  peer_reply[4] = 0;
  peer_reply[5] = 0;
  peer_reply[6] = 0x02;
  peer_reply[7] = 0x58;  // 600
  peer_reply.replace(8, 16, peer_wire.substr(8, 16));
  peer_reply.replace(24, 12, nonce);
  peer_reply.replace(40, 2, peer_wire.substr(40, 2));
  peer_reply[42] = static_cast<char>(0x9C);
  peer_reply[43] = static_cast<char>(0x40);  // 40000
  peer_reply.replace(44, 16, MappedIpv4(198, 51, 100, 34));
  peer_reply.replace(60, 16, peer_wire.substr(60, 16));
  peer_reply[76] = static_cast<char>(0x0D);
  peer_reply[77] = static_cast<char>(0x96);  // 3478
  auto decoded_peer = PcpDecodePeer(nonce, v4, peer_reply);
  CHECK_TRUE(decoded_peer.has_value());
  if (decoded_peer.has_value()) {
    CHECK_EQ(decoded_peer->lifetime, 600u);
    CHECK_EQ(decoded_peer->external_port, 40000);
    CHECK_EQ(decoded_peer->external_address.ToString(), std::string("198.51.100.34:40000"));
    CHECK_EQ(decoded_peer->remote_address.ToString(), std::string("203.0.113.9:3478"));
  }

  LoopThread thread("uvpp.port_mapper_v524.pcp");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<Udp> gateway;
  std::shared_ptr<Pcp> client;
  thread.RunInLoopSync([&]() {
    int rc = 0;
    gateway = Udp::Create(thread.loop(), &rc);
    CHECK_TRUE(gateway != nullptr);
    if (gateway) {
      CHECK_EQ(gateway->Bind(Endpoint::LoopbackIpv4(0)), 0);
    }
  });
  CHECK_TRUE(gateway != nullptr);
  std::weak_ptr<Udp> weak_gateway = gateway;
  CHECK_EQ(gateway->RecvStart([weak_gateway](int status, const Endpoint& from,
                                              std::string_view data) {
    if (status != 0) {
      return;
    }
    auto gw = weak_gateway.lock();
    if (!gw) {
      return;
    }
    const auto* b = reinterpret_cast<const unsigned char*>(data.data());
    std::string reply;
    if (data.size() == 24 && b[0] == 2 && (b[1] & 0x7F) == 0) {
      reply.assign(24, '\0');
      reply[0] = 2;
      reply[1] = static_cast<char>(0x80);
      reply[4] = b[4];
      reply[5] = b[5];
      reply[6] = b[6];
      reply[7] = b[7];
      reply.replace(8, 16, MappedIpv4(198, 51, 100, 33));
    } else if (data.size() == 80 && b[0] == 2 && (b[1] & 0x7F) == 2) {
      reply.assign(80, '\0');
      reply[0] = 2;
      reply[1] = static_cast<char>(0x82);
      reply.replace(4, 4, data.substr(4, 4));
      reply.replace(8, 16, data.substr(8, 16));
      reply.replace(24, 12, data.substr(24, 12));
      reply.replace(40, 2, data.substr(40, 2));
      reply[42] = static_cast<char>(0x9C);
      reply[43] = static_cast<char>(0x40);
      reply.replace(44, 16, MappedIpv4(198, 51, 100, 34));
      reply.replace(60, 16, data.substr(60, 16));
      reply.replace(76, 2, data.substr(76, 2));
    }
    if (!reply.empty()) {
      (void)gw->TrySend(from, reply);
    }
  }), 0);

  PcpOptions options;
  options.gateway = gateway->Local();
  options.initial_timeout = 20ms;
  options.attempts = 2;
  thread.RunInLoopSync([&]() {
    auto created = Pcp::Create(thread.loop(), options);
    CHECK_TRUE(created.has_value());
    if (created) {
      client = *created;
    }
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> denied{-2};
  uvpp_test::Guarded<PcpAnnounceReply> announce_out;
  uvpp_test::Guarded<PcpPeerReply> peer_out;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Pcp> pcp, PcpPeerRequest request,
                              uvpp_test::Cell<int>* st, uvpp_test::Cell<int>* denied_out,
                              uvpp_test::Guarded<PcpAnnounceReply>* a_out,
                              uvpp_test::Guarded<PcpPeerReply>* p_out) -> Task<void> {
      auto announced = co_await pcp->Announce(60);
      if (!announced) {
        *st = announced.error();
        co_return;
      }
      a_out->with([&](PcpAnnounceReply& slot) { slot = *announced; });
      auto rejected = co_await pcp->Peer(request);
      if (rejected) {
        *denied_out = 0;
      } else {
        *denied_out = rejected.error();
      }
      pcp_peer_policy policy;
      policy.allow_peer = true;
      policy.peer_allowlist = {Endpoint::FromString("203.0.113.9:3478", 0)};
      pcp->SetPeerPolicy(policy);
      auto peer = co_await pcp->Peer(request);
      if (!peer) {
        *st = peer.error();
        co_return;
      }
      p_out->with([&](PcpPeerReply& slot) { slot = *peer; });
      *st = 0;
    }(client, peer_request, &status, &denied, &announce_out, &peer_out));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(denied.get(), static_cast<int>(UV_EACCES));
  const PcpAnnounceReply announce_value = announce_out.with([](const PcpAnnounceReply& v) { return v; });
  CHECK_EQ(announce_value.lifetime, 60u);
  CHECK_TRUE(announce_value.external_address.valid());
  CHECK_EQ(announce_value.external_address.family(), AF_INET);
  CHECK_TRUE(announce_value.external_address.port() > 0);
  CHECK_TRUE(announce_value.external_address.ToString().find("198.51.100.33:") == 0);
  const PcpPeerReply peer_value = peer_out.with([](const PcpPeerReply& v) { return v; });
  CHECK_EQ(peer_value.external_address.ToString(), std::string("198.51.100.34:40000"));
  CHECK_EQ(peer_value.remote_address.ToString(), std::string("203.0.113.9:3478"));

  thread.RunInLoopSync([&]() {
    client.reset();
    if (gateway) {
      gateway->RecvStop();
      gateway.reset();
    }
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapper_v524, auto_renew_preserves_port_and_emits_lost) {
  LoopThread thread("uvpp.port_mapper_v524.auto");
  CHECK_EQ(thread.Start(), 0);

  uvpp_test::Cell<int> map_calls{0};
  uvpp_test::Cell<int> suggested_port{0};
  uvpp_test::Cell<int> updated_count{0};
  uvpp_test::Cell<int> lost_count{0};
  uvpp_test::Cell<int> lost_reason{0};
  uvpp_test::Guarded<int> lost_protocol;

  port_mapper_backend backend;
  backend.discover = [](const gateway_discovery_options&, uvpp::CancelToken)
      -> Task<Result<std::vector<gateway_device>>> {
    gateway_device device;
    device.protocol = mapping_protocol::kPcp;
    device.gateway = Endpoint::LoopbackIpv4(5351);
    device.control_endpoint = device.gateway;
    device.service_type = "pcp";
    device.supports_udp = true;
    device.supports_ipv4 = true;
    device.usable = true;
    device.priority = 20;
    co_return std::vector<gateway_device>{device};
  };
  backend.map = [&map_calls, &suggested_port](mapping_protocol, const MappingRequest& request,
                                             uvpp::CancelToken) -> Task<Result<Mapping>> {
    map_calls = map_calls.get() + 1;
    if (request.lifetime_seconds == 0) {
      Mapping unmapped;
      unmapped.protocol = request.protocol;
      unmapped.internal_port = request.internal_port;
      unmapped.external_port = request.suggested_external_port;
      unmapped.lifetime_seconds = 0;
      co_return unmapped;
    }
    if (map_calls.get() == 1) {
      suggested_port = request.suggested_external_port;
      Mapping mapping;
      mapping.protocol = request.protocol;
      mapping.external_address = Endpoint::FromString("198.51.100.20:45000", 0);
      mapping.internal_port = request.internal_port;
      mapping.external_port = 45000;
      mapping.lifetime_seconds = 1;
      co_return mapping;
    }
    co_return Error(UV_ETIMEDOUT);
  };

  port_mapper_options options;
  options.enable_pcp = true;
  options.enable_natpmp = false;
  options.enable_upnp = false;
  options.auto_renew = true;
  options.min_renewal_ns = 50ULL * 1000000ULL;
  options.max_renewal_ns = 100ULL * 1000000ULL;
  options.on_mapping_updated = [&updated_count](const mapping_lease&) {
    updated_count = updated_count.get() + 1;
  };
  options.on_mapping_lost = [&lost_count, &lost_reason, &lost_protocol](
                                const mapping_lost_event& event) {
    lost_count = lost_count.get() + 1;
    lost_reason = event.reason;
    lost_protocol.with([&](int& slot) { slot = static_cast<int>(event.protocol); });
  };

  std::shared_ptr<PortMapper> mapper;
  thread.RunInLoopSync([&]() {
    auto created = PortMapper::Create(thread.loop(), options, backend);
    CHECK_TRUE(created.has_value());
    if (created) {
      mapper = *created;
    }
  });
  CHECK_TRUE(mapper != nullptr);

  uvpp_test::Cell<int> map_status{-1};
  uvpp_test::Guarded<uint16_t> internal_port;
  uvpp_test::Guarded<uint32_t> renewal_at;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> pm, uvpp_test::Cell<int>* st,
                              uvpp_test::Guarded<uint16_t>* port_out,
                              uvpp_test::Guarded<uint32_t>* renewal_out) -> Task<void> {
      port_mapping_request request;
      request.preferred = mapping_protocol::kPcp;
      request.internal_port = 50000;
      request.lifetime_seconds = 3600;
      auto mapped = co_await pm->Map(request);
      if (!mapped) {
        *st = mapped.error();
        co_return;
      }
      port_out->with([&](uint16_t& slot) { slot = mapped->mapping.internal_port; });
      renewal_out->with([&](uint32_t& slot) {
        slot = static_cast<uint32_t>(mapped->renewal_at_ns - mapped->granted_at_ns);
      });
      *st = 0;
    }(mapper, &map_status, &internal_port, &renewal_at));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return map_status.get() != -1; }, 5s));
  CHECK_EQ(map_status.get(), 0);
  CHECK_EQ(suggested_port.get(), 50000);  // preserve_internal_port default
  CHECK_EQ(static_cast<int>(internal_port.with([](const uint16_t& v) { return v; })), 50000);
  CHECK_TRUE(renewal_at.with([](const uint32_t& v) { return v; }) <= 100000000u);
  CHECK_EQ(updated_count.get(), 1);

  // EmitLost 在回退 Map() 之前：lost 回调到时回退的 Map 还在路上（状态 kDiscovering），
  // 要等它走完才落到 kFailed——整机高负载下这两步之间的窗口会拉长，直接断言会偶发失败。
  CHECK_TRUE(uvpp_test::WaitFor(
      [&] { return lost_count.get() > 0 && mapper->state() == mapping_state::kFailed; }, 5s));
  CHECK_EQ(lost_count.get(), 1);
  CHECK_EQ(lost_reason.get(), static_cast<int>(UV_ETIMEDOUT));
  CHECK_EQ(lost_protocol.with([](const int& v) { return v; }),
           static_cast<int>(mapping_protocol::kPcp));
  CHECK_EQ(map_calls.get(), 2);
  CHECK_TRUE(mapper->state() == mapping_state::kFailed);
  CHECK_TRUE(mapper->stats().auto_renew_ticks >= 1ULL);
  CHECK_EQ(mapper->stats().lost_events, 1ULL);
  CHECK_TRUE(mapper->lease().last_error == UV_ETIMEDOUT);

  thread.RunInLoopSync([&]() { mapper.reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(port_mapper_v524, mapping_candidate_injection_dedup_and_remove) {
  mapping_lease lease;
  lease.protocol = mapping_protocol::kPcp;
  lease.state = mapping_state::kActive;
  lease.mapping.protocol = Protocol::kUdp;
  lease.mapping.internal_port = 40000;
  lease.mapping.external_port = 40000;
  lease.mapping.lifetime_seconds = 3600;
  lease.external_endpoint = Endpoint::FromString("198.51.100.8:40000", 0);
  lease.expires_at_ns = 123456;

  auto built = uvpp::p2p::BuildMappingCandidate(lease, 1);
  CHECK_TRUE(built.has_value());
  if (built) {
    CHECK_EQ(built->id, 1);
    CHECK_TRUE(built->reachability == uvpp::P2pReachability::kDirectPublic);
    CHECK_TRUE(built->direct_public);
    CHECK_EQ(built->priority, uvpp::p2p::kDirectMappingCandidatePriority);
    CHECK_TRUE((built->transport_mask & (1u << static_cast<unsigned>(uvpp::P2pTransport::kKcp))) != 0);
    CHECK_TRUE((built->transport_mask & (1u << static_cast<unsigned>(uvpp::P2pTransport::kQuic))) != 0);
    CHECK_TRUE((built->transport_mask & (1u << static_cast<unsigned>(uvpp::P2pTransport::kTcp))) == 0);
  }
  mapping_lease inactive = lease;
  inactive.state = mapping_state::kFailed;
  CHECK_FALSE(uvpp::p2p::BuildMappingCandidate(inactive, 1).has_value());

  std::vector<uvpp::P2pCandidate> candidates;
  uvpp::p2p::mapping_candidate_meta meta;
  CHECK_TRUE(uvpp::p2p::UpsertMappingCandidate(candidates, lease, 1, &meta));
  CHECK_EQ(candidates.size(), 1u);
  CHECK_TRUE(meta.protocol == mapping_protocol::kPcp);
  CHECK_EQ(meta.expires_at_ns, 123456ULL);
  CHECK_TRUE(meta.fixed_external_port);

  // Same (family, port) with worse priority must not displace the existing entry.
  uvpp::P2pCandidate better;
  better.id = 2;
  better.endpoint = lease.external_endpoint;
  better.priority = 10;
  better.reachability = uvpp::P2pReachability::kReflexive;
  candidates.push_back(better);
  // Incoming default priority (50) is worse than 10: reject and leave list as is.
  CHECK_FALSE(uvpp::p2p::UpsertMappingCandidate(candidates, lease, 1));
  CHECK_EQ(candidates.size(), 2u);
  // Better incoming priority (5) replaces both the same-id and same-port entries.
  auto stronger = uvpp::p2p::BuildMappingCandidate(lease, 1, 5);
  CHECK_TRUE(stronger.has_value());
  std::vector<uvpp::P2pCandidate> one{*stronger};
  uvpp::P2pCandidate other;
  other.id = 3;
  other.endpoint = Endpoint::FromString("198.51.100.9:41000", 0);
  other.priority = 100;
  one.push_back(other);
  CHECK_TRUE(uvpp::p2p::UpsertMappingCandidate(one, lease, 1, nullptr));
  CHECK_EQ(one.size(), 2u);
  bool saw_mapping = false;
  for (const auto& c : one) {
    if (c.id == 1) {
      saw_mapping = true;
      CHECK_EQ(c.priority, uvpp::p2p::kDirectMappingCandidatePriority);
    }
  }
  CHECK_TRUE(saw_mapping);
  CHECK_TRUE(uvpp::p2p::RemoveMappingCandidate(one, 1));
  CHECK_FALSE(uvpp::p2p::RemoveMappingCandidate(one, 1));
  CHECK_EQ(one.size(), 1u);
  CHECK_EQ(one[0].id, 3);
}

// v5.26.0: PCP THIRD_PARTY wire+policy, main-socket PCP IPv6 client address, and
// PortMapper -> NatProfileCache connect-result linkage.
//
// SPDX-License-Identifier: MIT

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

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using namespace uvpp::nat;
using uvpp::p2p::NatProfileCache;

void PutU16(std::string* out, std::uint16_t value) {
  out->push_back(static_cast<char>(value & 0xFF));
  out->push_back(static_cast<char>((value >> 8) & 0xFF));
}

void PutU32(std::string* out, std::uint32_t value) {
  for (int i = 0; i < 4; ++i) {
    out->push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
  }
}

std::string PcpNonce(std::uint8_t seed) {
  std::string nonce(12, '\0');
  for (std::size_t i = 0; i < nonce.size(); ++i) {
    nonce[i] = static_cast<char>(seed + i);
  }
  return nonce;
}

/// Build a THIRD_PARTY reply for |request_wire|: flip R, keep client echo + nonce,
/// then stamp the external and third-party addresses.
std::string MakeThirdPartyReply(const std::string& request_wire, const Endpoint& third,
                                std::uint16_t third_port) {
  (void)third;  // the caller asserts the plain-text form separately
  std::string reply = request_wire;
  reply[1] = static_cast<char>(static_cast<std::uint8_t>(reply[1]) | 0x80);
  reply[3] = 0;
  // External address: 192.0.2.9 as an IPv4-mapped IPv6 field.
  const std::string external = std::string("\0\0\0\0\0\0\0\0\0\0\xff\xff\xc0\0\x02\x09", 16);
  reply.replace(44, 16, external);
  // The callers' third party is documented as 10.1.2.3 in this test, so the
  // address field is written literally instead of poking at sockaddr internals.
  std::string third_bytes(16, '\0');
  third_bytes[10] = static_cast<char>(0xFF);
  third_bytes[11] = static_cast<char>(0xFF);
  third_bytes[12] = 10;
  third_bytes[13] = 1;
  third_bytes[14] = 2;
  third_bytes[15] = 3;
  reply.replace(60, 16, third_bytes);
  reply[76] = static_cast<char>((third_port >> 8) & 0xFF);  // PCP is big endian
  reply[77] = static_cast<char>(third_port & 0xFF);
  return reply;
}

gateway_device MakeDevice(mapping_protocol protocol) {
  gateway_device device;
  device.protocol = protocol;
  device.gateway = Endpoint::LoopbackIpv4(5351);
  device.control_endpoint = device.gateway;
  device.service_type = MappingProtocolName(protocol);
  device.supports_udp = true;
  device.supports_ipv4 = true;
  device.usable = true;
  device.priority = 10;
  return device;
}

}  // namespace

UVPP_TEST(port_mapping_v526, pcp_third_party_wire_roundtrip) {
  const Endpoint client = Endpoint::LoopbackIpv4(12345);
  const Endpoint third = Endpoint::FromString("10.1.2.3:6000", 0);
  CHECK_TRUE(third.valid());

  PcpThirdPartyRequest request;
  request.protocol = Protocol::kUdp;
  request.internal_port = 41000;
  request.suggested_external_port = 41000;
  request.lifetime_seconds = 7200;
  request.third_party = third;
  request.third_party_port = 6000;

  const std::string nonce = PcpNonce(0x11);
  const std::string wire = PcpEncodeThirdParty(request, nonce, client);
  CHECK_EQ(wire.size(), static_cast<std::size_t>(80));
  CHECK_EQ(static_cast<std::uint8_t>(wire[1]) & 0x7F, 3u);  // opcode THIRD_PARTY
  CHECK_EQ(static_cast<std::uint8_t>(wire[1]) & 0x80, 0u);  // R=0

  const std::string reply = MakeThirdPartyReply(wire, third, 6000);
  auto decoded = PcpDecodeThirdParty(nonce, client, reply);
  CHECK_TRUE(decoded.has_value());
  if (!decoded) {
    return;
  }
  CHECK_EQ(static_cast<int>((*decoded).result), 0);
  CHECK_EQ((*decoded).lifetime, 7200u);
  CHECK_EQ((*decoded).internal_port, 41000);
  CHECK_EQ((*decoded).external_port, 41000);
  CHECK_TRUE((*decoded).external_address.valid());
  CHECK_EQ((*decoded).third_party_port, 6000);
  CHECK_EQ((*decoded).third_party.ToString(), std::string("10.1.2.3:6000"));

  // Wrong nonce, wrong opcode and truncated payloads must all be rejected.
  CHECK_FALSE(PcpDecodeThirdParty(PcpNonce(0x22), client, reply).has_value());
  std::string bad_opcode = reply;
  bad_opcode[1] = static_cast<char>(0x82);  // R=1, opcode PEER
  CHECK_FALSE(PcpDecodeThirdParty(nonce, client, bad_opcode).has_value());
  CHECK_FALSE(PcpDecodeThirdParty(nonce, client, reply.substr(0, 79)).has_value());
  // A request-only wire is not a reply: R=0 is rejected by the decoder.
  CHECK_FALSE(PcpDecodeThirdParty(nonce, client, wire).has_value());
}

UVPP_TEST(port_mapping_v526, pcp_third_party_policy_gate) {
  LoopThread thread("uvpp.port_mapping_v526.third_party");
  CHECK_EQ(thread.Start(), 0);

  pcp_peer_policy policy;  // all off by default
  PcpOptions options;
  options.gateway = Endpoint::LoopbackIpv4(5351);
  options.gateway_port = 5351;
  options.initial_timeout = 20ms;
  options.attempts = 1;

  std::shared_ptr<Pcp> pcp;
  thread.RunInLoopSync([&]() {
    auto created = Pcp::Create(thread.loop(), options);
    CHECK_TRUE(created.has_value());
    if (created) {
      pcp = *created;
    }
    if (pcp) {
      pcp->SetPeerPolicy(policy);
    }
  });
  CHECK_TRUE(pcp != nullptr);

  const Endpoint third = Endpoint::FromString("10.1.2.3:6000", 0);
  PcpThirdPartyRequest request;
  request.internal_port = 41000;
  request.third_party = third;
  request.third_party_port = 6000;

  uvpp_test::Cell<int> closed{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Pcp> p, PcpThirdPartyRequest req,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto reply = co_await p->ThirdParty(req);
      *st = reply ? 0 : reply.error();
    }(pcp, request, &closed));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return closed.get() != -1; }, 5s));
  CHECK_EQ(closed.get(), static_cast<int>(UV_EACCES));

  // Enabled but the whitelist is empty: still refused.
  policy.allow_third_party = true;
  thread.RunInLoopSync([&]() { pcp->SetPeerPolicy(policy); });
  uvpp_test::Cell<int> empty_list{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Pcp> p, PcpThirdPartyRequest req,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto reply = co_await p->ThirdParty(req);
      *st = reply ? 0 : reply.error();
    }(pcp, request, &empty_list));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return empty_list.get() != -1; }, 5s));
  CHECK_EQ(empty_list.get(), static_cast<int>(UV_EACCES));

  // Whitelisted IP+port passes the gate and reaches the wire (no gateway answers
  // on loopback, so the exchange itself times out - that is the point: the packet
  // was allowed out).
  policy.third_party_allowlist.push_back(third);
  thread.RunInLoopSync([&]() { pcp->SetPeerPolicy(policy); });
  uvpp_test::Cell<int> sent{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Pcp> p, PcpThirdPartyRequest req,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto reply = co_await p->ThirdParty(req);
      *st = reply ? 0 : reply.error();
      if (reply) {
        *st = -2;  // unexpected: loopback has no PCP gateway
      }
    }(pcp, request, &sent));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return sent.get() != -1; }, 5s));
  CHECK_TRUE(sent.get() == static_cast<int>(UV_ETIMEDOUT) ||
             sent.get() == static_cast<int>(UV_ECANCELED));

  // A different port is not a whitelist hit even with the same address.
  policy.third_party_allowlist.clear();
  policy.third_party_allowlist.push_back(Endpoint::FromString("10.1.2.3:6001", 0));
  thread.RunInLoopSync([&]() { pcp->SetPeerPolicy(policy); });
  uvpp_test::Cell<int> wrong_port{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Pcp> p, PcpThirdPartyRequest req,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      auto reply = co_await p->ThirdParty(req);
      *st = reply ? 0 : reply.error();
    }(pcp, request, &wrong_port));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return wrong_port.get() != -1; }, 5s));
  CHECK_EQ(wrong_port.get(), static_cast<int>(UV_EACCES));
}

UVPP_TEST(port_mapping_v526, connect_result_sink_feeds_nat_cache) {
  LoopThread thread("uvpp.port_mapping_v526.sink");
  CHECK_EQ(thread.Start(), 0);

  NatProfileCache cache;
  uvpp_test::Guarded<std::vector<bool>> results;
  port_mapper_options options;
  options.enable_pcp = false;
  options.enable_upnp = false;
  options.auto_renew = false;
  options.on_connect_result = [&cache, &results](bool success, std::uint64_t now_ns) {
    results.with([&](std::vector<bool>& list) { list.push_back(success); });
    cache.RecordConnectResult(success, now_ns);  // mirrors connect_result_sink()
  };

  port_mapper_backend backend;
  backend.discover = [](const gateway_discovery_options&, uvpp::CancelToken)
      -> Task<Result<std::vector<gateway_device>>> {
    co_return std::vector<gateway_device>{MakeDevice(mapping_protocol::kNatPmp)};
  };
  backend.map = [](mapping_protocol, const MappingRequest&, uvpp::CancelToken)
      -> Task<Result<Mapping>> {
    co_return uvpp::Error(UV_EHOSTUNREACH);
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

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      port_mapping_request request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51820;
      request.lifetime_seconds = 3600;
      auto mapped = co_await m->Map(request);
      *st = mapped ? 0 : mapped.error();
    }(mapper, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), static_cast<int>(UV_EHOSTUNREACH));

  std::size_t failures = 0;
  results.with([&](const std::vector<bool>& list) { failures = list.size(); });
  CHECK_TRUE(failures >= 1);
  // The cache now carries the mapping failure, which is what drives a re-probe.
  const std::uint64_t now = uvpp::clock::uptime_ns().value_or(0);
  CHECK_TRUE(cache.consecutive_failures(now) >= 1);

  // A later success must reset the streak (one shared account, not two).
  cache.RecordConnectResult(true, now);
  CHECK_EQ(cache.consecutive_failures(now), 0u);
}

UVPP_TEST(port_mapping_v526, connect_result_sink_success_path) {
  LoopThread thread("uvpp.port_mapping_v526.sink_ok");
  CHECK_EQ(thread.Start(), 0);

  uvpp_test::Guarded<std::vector<bool>> results;
  port_mapper_options options;
  options.enable_pcp = false;
  options.enable_upnp = false;
  options.auto_renew = false;
  options.on_connect_result = [&results](bool success, std::uint64_t) {
    results.with([&](std::vector<bool>& list) { list.push_back(success); });
  };

  port_mapper_backend backend;
  backend.discover = [](const gateway_discovery_options&, uvpp::CancelToken)
      -> Task<Result<std::vector<gateway_device>>> {
    co_return std::vector<gateway_device>{MakeDevice(mapping_protocol::kNatPmp)};
  };
  backend.map = [](mapping_protocol, const MappingRequest& request, uvpp::CancelToken)
      -> Task<Result<Mapping>> {
    Mapping mapping;
    mapping.protocol = request.protocol;
    mapping.internal_port = request.internal_port;
    mapping.external_port = request.suggested_external_port;
    mapping.external_address = Endpoint::FromString("203.0.113.7:0", 0);
    mapping.lifetime_seconds = 3600;
    co_return mapping;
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

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<PortMapper> m, uvpp_test::Cell<int>* st) -> Task<void> {
      port_mapping_request request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51821;
      request.lifetime_seconds = 3600;
      auto mapped = co_await m->Map(request);
      *st = mapped ? 0 : mapped.error();
    }(mapper, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);

  bool saw_success = false;
  results.with([&](const std::vector<bool>& list) {
    for (bool ok : list) {
      if (ok) {
        saw_success = true;
      }
    }
  });
  CHECK_TRUE(saw_success);
}

UVPP_TEST(port_mapping_v526, pcp_map_over_an_ipv6_gateway) {
  // v5.26.0: the main socket's PCP path no longer bails out on an IPv6 gateway, so
  // pinholes (RFC 6887 §14.2) can be requested from the same socket that carries
  // P2P traffic. This drives the client half against a fake IPv6 gateway.
  LoopThread thread("uvpp.port_mapping_v526.pcp_v6");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::Udp> gateway;
  auto seen = std::make_shared<std::atomic<int>>(0);
  uvpp_test::Cell<int> bound{-1};
  thread.RunInLoopSync([&]() {
    int error = 0;
    gateway = uvpp::Udp::Create(thread.loop(), &error);
    if (!gateway) {
      bound = error != 0 ? error : -1;
      return;
    }
    bound = gateway->Bind(Endpoint::LoopbackIpv6(5351), 0);
    if (bound.get() < 0) {
      return;
    }
    const int rc = gateway->RecvStart([seen = seen,
                                       weak = std::weak_ptr<uvpp::Udp>(gateway)](
                                          int status, const Endpoint& from,
                                          std::string_view data) {
      seen->fetch_add(1);
      if (status != 0 || data.size() < 24) {
        return;
      }
      std::string reply(data);
      reply[1] = static_cast<char>(static_cast<std::uint8_t>(reply[1]) | 0x80);  // R=1
      reply[3] = 0;                                                             // SUCCESS
      // External address: 2001:db8::7 as a native IPv6 field (no IPv4 mapping).
      std::string external(16, '\0');
      external[0] = 0x20;
      external[1] = 0x01;
      external[2] = 0x0d;
      external[3] = static_cast<char>(0xb8);
      external[15] = 7;
      if (reply.size() >= 60) {
        reply.replace(44, 16, external);
      }
      if (reply.size() >= 44) {
        reply[42] = static_cast<char>((42000 >> 8) & 0xFF);
        reply[43] = static_cast<char>(42000 & 0xFF);
      }
      if (auto self = weak.lock()) {
        (void)self->SendTo(from, reply);
      }
    });
    (void)rc;
  });
  CHECK_EQ(bound.get(), 0);
  if (bound.get() != 0) {
    thread.Stop();
    thread.Join();
    return;
  }

  PcpOptions options;
  options.gateway = Endpoint::LoopbackIpv6(5351);
  options.gateway_port = 5351;
  options.initial_timeout = 20ms;
  options.attempts = 2;

  std::shared_ptr<Pcp> pcp;
  thread.RunInLoopSync([&]() {
    auto created = Pcp::Create(thread.loop(), options);
    CHECK_TRUE(created.has_value());
    if (created) {
      pcp = *created;
    }
  });
  CHECK_TRUE(pcp != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Text external;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](std::shared_ptr<Pcp> p, uvpp_test::Cell<int>* st,
                              uvpp_test::Text* text) -> Task<void> {
      MappingRequest request;
      request.protocol = Protocol::kUdp;
      request.internal_port = 51830;
      request.lifetime_seconds = 3600;
      auto mapped = co_await p->Map(request);
      if (!mapped) {
        *st = mapped.error();
        co_return;
      }
      *st = 0;
      const std::string address = mapped->external_address.ToString();
      text->assign(address.data(), address.size());
    }(pcp, &status, &external));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_TRUE(seen->load() > 0);  // the fake gateway did receive datagrams
  CHECK_EQ(status.get(), 0);
  // `Text::str()` returns by value: binding a string_view to it would dangle.
  const std::string text = external.str();
  CHECK_TRUE(text.find("2001:db8") != std::string::npos);

  thread.RunInLoopSync([&]() {
    if (gateway) {
      gateway->RecvStop();
    }
    pcp.reset();
    gateway.reset();
  });
  thread.Stop();
  thread.Join();
}

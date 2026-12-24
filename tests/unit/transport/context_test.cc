// v3.66: unified transport address and connection context.
//
// SPDX-License-Identifier: MIT

#include <string>

#include <uvpp/uvpp.h>

#include "../../test_framework.h"

using uvpp::Endpoint;
using uvpp::ice::Candidate;
using uvpp::ice::CandidateType;
using uvpp::transport::Address;
using uvpp::transport::AddressKind;
using uvpp::transport::CandidateOrigin;
using uvpp::transport::ConnectionContext;
using uvpp::transport::ConnectionRole;
using uvpp::transport::ConnectionTag;
using uvpp::transport::Kind;
using uvpp::transport::ParseAddress;
using uvpp::transport::ParseConnectionTag;
using uvpp::transport::TrafficPriority;

UVPP_TEST(transport_context, address_from_endpoint_and_parse) {
  Endpoint ip = Endpoint::FromString("127.0.0.1:8080");
  CHECK_TRUE(ip.valid());
  Address a = Address::FromEndpoint(ip);
  CHECK_TRUE(a.valid());
  CHECK_TRUE(a.is_ip());
  CHECK_EQ(static_cast<int>(a.kind()), static_cast<int>(AddressKind::kIp));
  CHECK_TRUE(a.endpoint() == ip);
  CHECK_EQ(a.port(), static_cast<std::uint16_t>(8080));
  CHECK_EQ(a.ToString(), std::string("127.0.0.1:8080"));
  auto endpoint = a.ToEndpoint();
  CHECK_TRUE(endpoint.has_value());
  CHECK_TRUE(endpoint.value() == ip);

  auto parsed_ip = ParseAddress("127.0.0.1:9090");
  CHECK_TRUE(parsed_ip.has_value());
  CHECK_TRUE(parsed_ip.value().is_ip());
  CHECK_EQ(parsed_ip.value().port(), static_cast<std::uint16_t>(9090));

  auto parsed_v6 = ParseAddress("[::1]:9090");
  CHECK_TRUE(parsed_v6.has_value());
  CHECK_TRUE(parsed_v6.value().is_ip());
  CHECK_EQ(parsed_v6.value().port(), static_cast<std::uint16_t>(9090));
  CHECK_EQ(parsed_v6.value().ToString(), std::string("[::1]:9090"));
  auto parsed_v6_default = ParseAddress("[::1]", 7443);
  CHECK_TRUE(parsed_v6_default.has_value());
  CHECK_EQ(parsed_v6_default.value().port(), static_cast<std::uint16_t>(7443));
  CHECK_TRUE(!ParseAddress("[::1]:bad").has_value());
  CHECK_TRUE(!ParseAddress("[]:80").has_value());

  auto parsed_domain = ParseAddress("example.com:443");
  CHECK_TRUE(parsed_domain.has_value());
  CHECK_TRUE(parsed_domain.value().is_domain());
  CHECK_EQ(std::string(parsed_domain.value().host()), std::string("example.com"));
  CHECK_EQ(parsed_domain.value().port(), static_cast<std::uint16_t>(443));
  CHECK_EQ(parsed_domain.value().ToString(), std::string("example.com:443"));
  auto unresolved = parsed_domain.value().ToEndpoint();
  CHECK_TRUE(!unresolved);
  CHECK_EQ(unresolved.error(), UV_EAI_NONAME);

  auto parsed_default = ParseAddress("example.com", 8443);
  CHECK_TRUE(parsed_default.has_value());
  CHECK_EQ(parsed_default.value().port(), static_cast<std::uint16_t>(8443));

  CHECK_TRUE(!ParseAddress("").has_value());
  CHECK_TRUE(!ParseAddress("bad host:80").has_value());
  CHECK_TRUE(!ParseAddress("host:notaport").has_value());
  CHECK_TRUE(!ParseAddress("host:70000").has_value());
  CHECK_TRUE(!ParseAddress(":80").has_value());
}

UVPP_TEST(transport_context, address_reflexive_relay_and_candidate) {
  Endpoint mapped = Endpoint::FromString("203.0.113.5:4000");
  Endpoint base = Endpoint::FromString("10.0.0.2:5000");
  Address reflexive = Address::FromReflexive(mapped, base);
  CHECK_TRUE(reflexive.valid());
  CHECK_TRUE(reflexive.is_reflexive());
  CHECK_TRUE(reflexive.endpoint() == mapped);
  CHECK_TRUE(reflexive.base() == base);
  CHECK_TRUE(reflexive.ToString().find("srflx(") == 0);
  CHECK_TRUE(reflexive.ToString().find("base=10.0.0.2:5000") != std::string::npos);
  auto re = reflexive.ToEndpoint();
  CHECK_TRUE(re.has_value());
  CHECK_TRUE(re.value() == mapped);

  Address relay = Address::FromRelay(mapped, "turn.example:3478");
  CHECK_TRUE(relay.valid());
  CHECK_TRUE(relay.is_relay());
  CHECK_EQ(std::string(relay.relay_via()), std::string("turn.example:3478"));
  CHECK_TRUE(relay.ToString().find("relay(") == 0);

  Candidate candidate;
  candidate.type = CandidateType::kServerReflexive;
  candidate.address = mapped;
  candidate.base = base;
  candidate.foundation = "abcd1234";
  Address from_candidate = Address::FromCandidate(candidate);
  CHECK_TRUE(from_candidate.valid());
  CHECK_TRUE(from_candidate.is_candidate());
  CHECK_EQ(static_cast<int>(from_candidate.candidate_origin()),
           static_cast<int>(CandidateOrigin::kServerReflexive));
  CHECK_EQ(std::string(from_candidate.foundation()), std::string("abcd1234"));
  CHECK_TRUE(from_candidate.endpoint() == mapped);
  CHECK_TRUE(from_candidate.ToString().find("candidate(srflx,") == 0);
  auto ce = from_candidate.ToEndpoint();
  CHECK_TRUE(ce.has_value());
  CHECK_TRUE(ce.value() == mapped);

  CHECK_TRUE(from_candidate != Address::FromEndpoint(mapped));
  Address copy = from_candidate;
  CHECK_TRUE(copy == from_candidate);

  Address empty;
  CHECK_TRUE(!empty.valid());
  auto empty_ep = empty.ToEndpoint();
  CHECK_TRUE(!empty_ep);
  CHECK_EQ(empty_ep.error(), UV_EINVAL);
}

UVPP_TEST(transport_context, context_labels_and_names) {
  ConnectionContext ctx;
  CHECK_EQ(std::string(uvpp::transport::RoleName(ctx.role)), std::string("dialed"));
  CHECK_EQ(std::string(uvpp::transport::TagName(ctx.tag)), std::string("unknown"));
  CHECK_EQ(std::string(uvpp::transport::PriorityName(ctx.priority)), std::string("normal"));
  CHECK_EQ(ctx.Labels(), std::string("tag=unknown,transport=tcp,priority=normal"));
  CHECK_TRUE(!ctx.valid());

  ctx.role = ConnectionRole::kAccepted;
  ctx.tag = ConnectionTag::kServerToServer;
  ctx.priority = TrafficPriority::kHigh;
  ctx.transport = Kind::kQuic;
  ctx.tenant = "acme,inc";
  ctx.local = Address::FromEndpoint(Endpoint::FromString("10.0.0.1:5000"));
  ctx.remote = Address::FromEndpoint(Endpoint::FromString("10.0.0.2:6000"));
  CHECK_TRUE(ctx.valid());
  CHECK_EQ(std::string(uvpp::transport::RoleName(ctx.role)), std::string("accepted"));
  CHECK_EQ(std::string(uvpp::transport::TagName(ctx.tag)), std::string("server_to_server"));
  CHECK_EQ(std::string(uvpp::transport::PriorityName(ctx.priority)), std::string("high"));
  CHECK_EQ(ctx.Labels(),
           std::string("tag=server_to_server,transport=quic,priority=high"));
  CHECK_EQ(ctx.Labels(true),
           std::string("tag=server_to_server,transport=quic,priority=high,tenant=acme_inc"));

  CHECK_EQ(static_cast<int>(ParseConnectionTag("client")), static_cast<int>(ConnectionTag::kClient));
  CHECK_EQ(static_cast<int>(ParseConnectionTag("p2p-peer")),
           static_cast<int>(ConnectionTag::kP2pPeer));
  CHECK_EQ(static_cast<int>(ParseConnectionTag("s2s")),
           static_cast<int>(ConnectionTag::kServerToServer));
  CHECK_EQ(static_cast<int>(ParseConnectionTag("bogus")),
           static_cast<int>(ConnectionTag::kUnknown));
  CHECK_EQ(std::string(uvpp::transport::KindName(Kind::kWs)), std::string("ws"));
  CHECK_EQ(std::string(uvpp::transport::KindName(Kind::kP2p)), std::string("p2p"));
  CHECK_EQ(std::string(uvpp::transport::AddressKindName(AddressKind::kDomain)),
           std::string("domain"));
}

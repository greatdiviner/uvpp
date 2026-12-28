// IPv4/IPv6 capability classification, NAT label derivation, RFC 5780 2x2
// responder, and p2p::Socket::DiscoverNatProfile over the single main socket.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::p2p::failure_attribution;
using uvpp::p2p::ipv6_address_class;
using uvpp::p2p::nat_label;
using uvpp::p2p::nat_profile;
using uvpp::p2p::NatProbeOptions;
using uvpp::p2p::P2pOptions;
using uvpp::p2p::probe_mode;
using uvpp::stun::Filtering;
using uvpp::stun::Mapping;
using uvpp::stun::Message;
using uvpp::stun::MessageType;
using uvpp::stun::Responder;
using uvpp::stun::ResponderSpec;
using uvpp::stun::Server;
using uvpp::stun::TransactionId;

TransactionId Transaction(std::uint8_t seed) {
  TransactionId id{};
  for (std::size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<std::uint8_t>(seed + i);
  }
  return id;
}

P2pOptions MainSocketOptions() {
  P2pOptions options;
  options.bind = Endpoint::AnyIpv4(0);
  return options;
}

/// Start a responder with all four 2x2 coordinates. The auto-completed A:P2
/// socket is accepted only when the loopback port pair happens to be free.
bool StartQuadResponder(LoopThread& thread, std::shared_ptr<Responder>* out, Server* server) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    for (unsigned port = 43400; port < 43480; ++port) {
      ResponderSpec spec;
      spec.primary.bind = Endpoint::FromString(("127.0.0.1:" + std::to_string(port)).c_str());
      spec.alternate_ip.bind = Endpoint::FromString(("127.0.0.2:" + std::to_string(port)).c_str());
      spec.alternate_port.bind = Endpoint::FromString("127.0.0.2:0");
      auto listened = Responder::Listen(thread.loop(), spec);
      if (!listened) {
        continue;
      }
      const ResponderSpec& bound = (*listened)->spec();
      if (!bound.complete_quad()) {
        (*listened)->Close();
        continue;
      }
      *out = *listened;
      server->primary = bound.primary.bind;
      server->alternate_ip = bound.alternate_ip.bind;
      server->alternate_port = bound.alternate_port.bind;
      server->primary_alternate_port = bound.primary_alternate_port.bind;
      ok = true;
      return;
    }
  });
  return ok;
}

bool StartPrimaryResponder(LoopThread& thread, std::shared_ptr<Responder>* out, Endpoint* primary) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    ResponderSpec spec;
    spec.primary.bind = Endpoint::LoopbackIpv4(0);
    auto listened = Responder::Listen(thread.loop(), spec);
    if (!listened) {
      return;
    }
    *out = *listened;
    *primary = (*out)->spec().primary.bind;
    ok = true;
  });
  return ok;
}

uvpp::p2p::P2pOptions MakeP2pOptions() {
  uvpp::p2p::P2pOptions options;
  options.bind = Endpoint::AnyIpv4(0);
  return options;
}

}  // namespace

UVPP_TEST(nat_discovery, capability_classIFICATION_and_label_axes) {
  using uvpp::p2p::ClassifyIpv6Address;
  CHECK_TRUE(ClassifyIpv6Address("::") == ipv6_address_class::kUnspecified);
  CHECK_TRUE(ClassifyIpv6Address("::1") == ipv6_address_class::kLoopback);
  CHECK_TRUE(ClassifyIpv6Address("fe80::1") == ipv6_address_class::kLinkLocal);
  CHECK_TRUE(ClassifyIpv6Address("fd00::1") == ipv6_address_class::kUniqueLocal);
  CHECK_TRUE(ClassifyIpv6Address("64:ff9b::a00:1") == ipv6_address_class::kNat64);
  CHECK_TRUE(ClassifyIpv6Address("::ffff:192.0.2.1") == ipv6_address_class::kIpv4Mapped);
  CHECK_TRUE(ClassifyIpv6Address("ff02::1") == ipv6_address_class::kMulticast);
  CHECK_TRUE(ClassifyIpv6Address("2001:4860:4860::8888") == ipv6_address_class::kGlobalUnicast);
  CHECK_TRUE(ClassifyIpv6Address("2001:db8::1") == ipv6_address_class::kOther);
  CHECK_TRUE(ClassifyIpv6Address("not-an-ip") == ipv6_address_class::kNone);
  CHECK_TRUE(std::string(uvpp::p2p::Name(ipv6_address_class::kGlobalUnicast)) == "global");

  using uvpp::p2p::DeriveNatLabel;
  CHECK_TRUE(DeriveNatLabel(Mapping::kEndpointIndependent, Filtering::kEndpointIndependent, true, false,
                            false, false) == nat_label::kOpenInternet);
  CHECK_TRUE(DeriveNatLabel(Mapping::kEndpointIndependent, Filtering::kEndpointIndependent, false, false,
                            false, false) == nat_label::kFullCone);
  CHECK_TRUE(DeriveNatLabel(Mapping::kEndpointIndependent, Filtering::kAddressDependent, false, false,
                            false, false) == nat_label::kRestrictedCone);
  CHECK_TRUE(DeriveNatLabel(Mapping::kEndpointIndependent, Filtering::kAddressAndPortDependent, false,
                            false, false, false) == nat_label::kPortRestrictedCone);
  CHECK_TRUE(DeriveNatLabel(Mapping::kAddressDependent, Filtering::kUnknown, false, false, false,
                            false) == nat_label::kSymmetric);
  CHECK_TRUE(DeriveNatLabel(Mapping::kEndpointIndependent, Filtering::kUnknown, true, false, false,
                            false) == nat_label::kUnknown);
  CHECK_TRUE(DeriveNatLabel(Mapping::kEndpointIndependent, Filtering::kEndpointIndependent, true, true,
                            false, false) == nat_label::kNat66);
  CHECK_TRUE(DeriveNatLabel(Mapping::kEndpointIndependent, Filtering::kEndpointIndependent, true, true,
                            true, false) == nat_label::kOpenInternet);
  CHECK_TRUE(DeriveNatLabel(Mapping::kUnknown, Filtering::kUnknown, false, false, false, true) ==
             nat_label::kUdpBlocked);

  const uvpp::p2p::local_ip_capability local = uvpp::p2p::ProbeLocalIpCapability();
  CHECK_TRUE(local.v4_socket_ok);
  CHECK_TRUE(local.sampled_at_ns > 0);
  CHECK_TRUE(std::string(uvpp::p2p::Name(failure_attribution::kProbeTimeout)) == "PROBE_TIMEOUT");
}

UVPP_TEST(nat_discovery, responder_four_socket_matrix_cache_timeout_and_dedup) {
  LoopThread thread("uvpp.nat.quad");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Responder> responder;
  Server server;
  CHECK_TRUE(StartQuadResponder(thread, &responder, &server));

  std::shared_ptr<uvpp::stun::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stun::Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> port_change_from_other{0};
  uvpp_test::Cell<int> both_from_alternate{0};
  uvpp_test::Cell<int> cache_timeout{0};
  uvpp_test::Cell<int> duplicate_answered{0};
  thread.RunInLoopSync([&]() {
    UVPP_GO(
        thread.loop(),
        [](uvpp::stun::Client* probe, Server target, const uvpp::stun::ResponderSpec& spec,
           uvpp_test::Cell<int>* st, uvpp_test::Cell<int>* port_other,
           uvpp_test::Cell<int>* both_alt, uvpp_test::Cell<int>* cache,
           uvpp_test::Cell<int>* duplicate) -> Task<void> {
          Message port_request(MessageType::kBindingRequest, Transaction(0x51));
          port_request.SetChangeRequest(false, true);
          auto port_reply = co_await probe->Exchange(target.primary, port_request);
          if (!port_reply) {
            *st = port_reply.error();
            co_return;
          }
          *port_other = (*port_reply).from == spec.primary_alternate_port.bind ? 1 : 0;
          *cache = (*port_reply).message.cache_timeout().value_or(0);

          Message both_request(MessageType::kBindingRequest, Transaction(0x61));
          both_request.SetChangeRequest(true, true);
          auto both_reply = co_await probe->Exchange(target.primary, both_request);
          if (!both_reply) {
            *st = both_reply.error();
            co_return;
          }
          *both_alt = (*both_reply).from == spec.alternate_port.bind ? 1 : 0;

          // Same transaction id again: the dedup cache must replay an answer.
          auto duplicate_reply = co_await probe->Exchange(target.primary, both_request);
          if (!duplicate_reply) {
            *st = duplicate_reply.error();
            co_return;
          }
          *duplicate = (*duplicate_reply).message.type() == MessageType::kBindingSuccess &&
                               (*duplicate_reply).from == spec.alternate_port.bind
                           ? 1
                           : 0;
          *st = 0;
        }(client.get(), server, responder->spec(), &status, &port_change_from_other,
          &both_from_alternate, &cache_timeout, &duplicate_answered));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(port_change_from_other.get(), 1);
  CHECK_EQ(both_from_alternate.get(), 1);
  CHECK_EQ(cache_timeout.get(), 600);
  CHECK_EQ(duplicate_answered.get(), 1);
  CHECK_EQ(responder->requests(), std::size_t{3});
  CHECK_EQ(responder->answered(), std::size_t{3});

  thread.RunInLoopSync([&]() { responder->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat_discovery, main_socket_profile_early_stop_and_fixed_port) {
  LoopThread thread("uvpp.nat.profile");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Responder> responder;
  Server server;
  CHECK_TRUE(StartQuadResponder(thread, &responder, &server));

  std::shared_ptr<uvpp::p2p::Socket> socket;
  std::uint16_t socket_port = 0;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::p2p::Socket::Create(
        thread.loop(), MakeP2pOptions());
    if (created) socket = *created;
    if (socket) socket_port = socket->port();
  });
  CHECK_TRUE(socket != nullptr);
  CHECK_TRUE(socket_port != 0);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<nat_profile> profile;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::p2p::Socket* main_socket, Server target,
                              uvpp_test::Guarded<nat_profile>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      NatProbeOptions options;
      options.per_probe_timeout = 120ms;
      options.total_budget = 600ms;
      auto result = co_await main_socket->DiscoverNatProfile(target, options);
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](nat_profile& slot) { slot = *result; });
      *st = 0;
    }(socket.get(), server, &profile, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  const nat_profile snapshot = profile.with([](const nat_profile& slot) { return slot; });
  CHECK_TRUE(snapshot.valid);
  CHECK_TRUE(snapshot.mode == probe_mode::kRfc5780SingleNode);
  CHECK_TRUE(snapshot.early_stopped);
  CHECK_TRUE(snapshot.mapped_equals_local);
  CHECK_TRUE(snapshot.behavior.mapping == Mapping::kEndpointIndependent);
  CHECK_TRUE(snapshot.behavior.filtering == Filtering::kEndpointIndependent);
  CHECK_TRUE(snapshot.label == nat_label::kOpenInternet);
  CHECK_TRUE(snapshot.failure == failure_attribution::kNone);
  CHECK_EQ(snapshot.behavior.reflexive.port(), socket_port);
  CHECK_EQ(snapshot.probes_sent, std::uint8_t{2});
  CHECK_EQ(snapshot.probes_answered, std::uint8_t{2});
  CHECK_EQ(socket->port(), socket_port);
  CHECK_TRUE(socket->stats().stun >= 2);

  thread.RunInLoopSync([&]() { responder->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat_discovery, udp_blocked_reports_value_and_respects_budget) {
  LoopThread thread("uvpp.nat.blocked");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::p2p::Socket> socket;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::p2p::Socket::Create(
        thread.loop(), MakeP2pOptions());
    if (created) socket = *created;
  });
  CHECK_TRUE(socket != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<nat_profile> profile;
  Server dead;
  dead.primary = Endpoint::LoopbackIpv4(1);
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::p2p::Socket* main_socket, Server target,
                              uvpp_test::Guarded<nat_profile>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      NatProbeOptions options;
      options.per_probe_timeout = 40ms;
      options.attempts = 1;
      options.total_budget = 500ms;
      auto result = co_await main_socket->DiscoverNatProfile(target, options);
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](nat_profile& slot) { slot = *result; });
      *st = 0;
    }(socket.get(), dead, &profile, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);

  const nat_profile snapshot = profile.with([](const nat_profile& slot) { return slot; });
  CHECK_TRUE(!snapshot.valid);
  CHECK_TRUE(snapshot.udp_blocked);
  CHECK_TRUE(snapshot.label == nat_label::kUdpBlocked);
  CHECK_TRUE(snapshot.failure == failure_attribution::kProbeTimeout);
  CHECK_EQ(snapshot.probes_sent, std::uint8_t{1});
  CHECK_TRUE(snapshot.total_ms < 500);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat_discovery, multi_node_mode_only_classifies_mapping) {
  LoopThread thread("uvpp.nat.multinode");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Responder> first;
  std::shared_ptr<Responder> second;
  Endpoint first_primary;
  Endpoint second_primary;
  CHECK_TRUE(StartPrimaryResponder(thread, &first, &first_primary));
  CHECK_TRUE(StartPrimaryResponder(thread, &second, &second_primary));

  std::shared_ptr<uvpp::p2p::Socket> socket;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::p2p::Socket::Create(
        thread.loop(), MakeP2pOptions());
    if (created) socket = *created;
  });
  CHECK_TRUE(socket != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<nat_profile> profile;
  Server single;
  single.primary = first_primary;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::p2p::Socket* main_socket, Server target, Endpoint other,
                              uvpp_test::Guarded<nat_profile>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      NatProbeOptions options;
      options.per_probe_timeout = 120ms;
      options.total_budget = 600ms;
      options.early_stop_open = false;
      options.alternative_nodes.push_back(other);
      auto result = co_await main_socket->DiscoverNatProfile(target, options);
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](nat_profile& slot) { slot = *result; });
      *st = 0;
    }(socket.get(), single, second_primary, &profile, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  const nat_profile snapshot = profile.with([](const nat_profile& slot) { return slot; });
  CHECK_TRUE(snapshot.valid);
  CHECK_TRUE(snapshot.mode == probe_mode::kMultiNode);
  CHECK_TRUE(snapshot.behavior.mapping == Mapping::kEndpointIndependent);
  CHECK_TRUE(snapshot.behavior.filtering == Filtering::kUnknown);
  CHECK_TRUE(snapshot.label == nat_label::kUnknown);

  thread.RunInLoopSync([&]() {
    first->Close();
    second->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat_discovery, response_origin_mismatch_is_attributed) {
  LoopThread thread("uvpp.nat.origin");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::Udp> fake;
  Endpoint fake_endpoint;
  thread.RunInLoopSync([&]() {
    int rc = 0;
    auto created = uvpp::Udp::Create(thread.loop(), &rc);
    if (!created) return;
    if (created->Bind(Endpoint::LoopbackIpv4(0)) < 0) return;
    fake = created;
    fake_endpoint = fake->Local();
    std::shared_ptr<uvpp::Udp> bound = fake;
    fake->RecvStart([bound](int status, const Endpoint& from, std::string_view data) {
      if (status != 0 || data.empty()) return;
      auto request = Message::Decode(data);
      if (!request || request->type() != MessageType::kBindingRequest) return;
      Message reply(MessageType::kBindingSuccess, request->transaction());
      reply.SetMappedAddress(from);
      reply.SetXorMappedAddress(from);
      // Deliberately lie about who sent this response.
      reply.SetResponseOrigin(Endpoint::FromString("127.0.0.2:9999"));
      (void)bound->TrySend(from, reply.Encode());
    });
  });
  CHECK_TRUE(fake != nullptr);

  std::shared_ptr<uvpp::p2p::Socket> socket;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::p2p::Socket::Create(
        thread.loop(), MakeP2pOptions());
    if (created) socket = *created;
  });
  CHECK_TRUE(socket != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<nat_profile> profile;
  Server target;
  target.primary = fake_endpoint;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::p2p::Socket* main_socket, Server server,
                              uvpp_test::Guarded<nat_profile>* out,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      NatProbeOptions options;
      options.per_probe_timeout = 80ms;
      options.attempts = 1;
      options.total_budget = 300ms;
      auto result = co_await main_socket->DiscoverNatProfile(server, options);
      if (!result) {
        *st = result.error();
        co_return;
      }
      out->with([&](nat_profile& slot) { slot = *result; });
      *st = 0;
    }(socket.get(), target, &profile, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), 0);

  const nat_profile snapshot = profile.with([](const nat_profile& slot) { return slot; });
  CHECK_TRUE(!snapshot.valid);
  CHECK_TRUE(snapshot.failure == failure_attribution::kProbeInconsistent);
  CHECK_TRUE(snapshot.p0.response_origin_ok == false || !snapshot.p0.answered);

  thread.RunInLoopSync([&]() { fake->RecvStop(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(nat_discovery, responder_rate_limit_drops_excess_without_reply) {
  LoopThread thread("uvpp.nat.rate");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Responder> responder;
  Endpoint primary;
  bool started = false;
  thread.RunInLoopSync([&]() {
    ResponderSpec spec;
    spec.primary.bind = Endpoint::LoopbackIpv4(0);
    uvpp::stun::ResponderOptions options;
    options.per_source_pps = 1.0;
    options.per_source_burst = 1.0;
    options.global_pps = 0.0;
    options.dedup = false;
    auto listened = Responder::Listen(thread.loop(), spec, options);
    if (!listened) return;
    responder = *listened;
    primary = responder->spec().primary.bind;
    started = true;
  });
  CHECK_TRUE(started);

  std::shared_ptr<uvpp::stun::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stun::Client::Create(
        thread.loop(), uvpp::stun::ClientOptions{.timeout = 60ms, .attempts = 1});
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::stun::Client* probe, Endpoint target,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      Message first(MessageType::kBindingRequest, Transaction(0x71));
      auto first_reply = co_await probe->Exchange(target, first);
      if (!first_reply) {
        *st = first_reply.error();
        co_return;
      }
      Message second(MessageType::kBindingRequest, Transaction(0x81));
      auto second_reply = co_await probe->Exchange(target, second);
      if (second_reply) {
        *st = 0;  // rate limit did not drop the second packet
        co_return;
      }
      *st = second_reply.error();
    }(client.get(), primary, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 5s));
  CHECK_EQ(status.get(), UV_ETIMEDOUT);
  CHECK_EQ(responder->requests(), std::size_t{1});
  CHECK_EQ(responder->answered(), std::size_t{1});

  thread.RunInLoopSync([&]() { responder->Close(); });
  thread.Stop();
  thread.Join();
}

namespace {

uvpp::p2p::local_ip_capability LocalCapability(bool v4, bool v6,
                                               ipv6_address_class v6_class) {
  uvpp::p2p::local_ip_capability local;
  local.v4_socket_ok = v4;
  local.v4_route_ok = v4;
  local.has_v4_non_loopback = v4;
  local.v6_socket_ok = v6;
  local.v6_route_ok = v6;
  local.has_v6_non_loopback = v6;
  local.strongest_v6 = v6_class;
  local.metered_known = true;
  return local;
}

nat_profile ProfileFor(nat_label label, bool ipv6 = false, std::uint32_t rtt = 0) {
  nat_profile profile;
  profile.family = ipv6 ? AF_INET6 : AF_INET;
  profile.ipv6 = ipv6;
  profile.valid = label != nat_label::kUdpBlocked && label != nat_label::kUnknown;
  profile.udp_blocked = label == nat_label::kUdpBlocked;
  profile.label = label;
  profile.rtt_ms = rtt;
  profile.probed_at_ns = 123456;
  profile.p0.rtt_ms = rtt;
  profile.failure = label == nat_label::kSymmetric && !ipv6 ? failure_attribution::kSymmetricV4
                                                            : failure_attribution::kNone;
  profile.mode = probe_mode::kRfc5780SingleNode;
  switch (label) {
    case nat_label::kOpenInternet:
      profile.behavior.mapping = Mapping::kEndpointIndependent;
      profile.behavior.filtering = Filtering::kEndpointIndependent;
      profile.mapped_equals_local = true;
      break;
    case nat_label::kFullCone:
      profile.behavior.mapping = Mapping::kEndpointIndependent;
      profile.behavior.filtering = Filtering::kEndpointIndependent;
      break;
    case nat_label::kRestrictedCone:
      profile.behavior.mapping = Mapping::kEndpointIndependent;
      profile.behavior.filtering = Filtering::kAddressDependent;
      break;
    case nat_label::kPortRestrictedCone:
      profile.behavior.mapping = Mapping::kEndpointIndependent;
      profile.behavior.filtering = Filtering::kAddressAndPortDependent;
      break;
    case nat_label::kSymmetric:
      profile.behavior.mapping = Mapping::kAddressAndPortDependent;
      profile.behavior.filtering = Filtering::kAddressAndPortDependent;
      break;
    case nat_label::kNat66:
      profile.behavior.mapping = Mapping::kEndpointIndependent;
      profile.behavior.filtering = Filtering::kUnknown;
      profile.mapped_equals_local = false;
      break;
    case nat_label::kUnknown:
    case nat_label::kUdpBlocked:
      break;
  }
  return profile;
}

}  // namespace

UVPP_TEST(nat_discovery, cache_ttl_network_invalidation_and_failure_trigger) {
  using uvpp::p2p::kNatProfileCacheTtlNs;
  using uvpp::p2p::kNatReprobeFailureWindowNs;
  using uvpp::p2p::NatProfileCache;
  using uvpp::p2p::nat_reprobe_reason;
  using uvpp::p2p::Name;

  NatProfileCache cache;
  CHECK_EQ(cache.options().ttl_ns, kNatProfileCacheTtlNs);
  CHECK_EQ(cache.options().failure_threshold, std::uint32_t{3});
  const std::uint64_t t0 = 1'000'000'000ULL;
  CHECK_TRUE(cache.ReprobeReason(false, t0) == nat_reprobe_reason::kNoCache);
  CHECK_TRUE(cache.NeedsReprobe(false, t0));
  CHECK_TRUE(!cache.Lookup(false, t0).has_value());

  const nat_profile open = ProfileFor(nat_label::kOpenInternet, false, 12);
  cache.Store(open, t0);
  auto hit = cache.Lookup(false, t0 + kNatProfileCacheTtlNs - 1);
  CHECK_TRUE(hit.has_value());
  CHECK_TRUE(hit->label == nat_label::kOpenInternet);
  CHECK_TRUE(cache.ReprobeReason(false, t0) == nat_reprobe_reason::kNone);
  CHECK_TRUE(!cache.NeedsReprobe(false, t0));
  // Other family stays missing; TTL expires exactly at the boundary.
  CHECK_TRUE(cache.ReprobeReason(true, t0) == nat_reprobe_reason::kNoCache);
  CHECK_TRUE(cache.ReprobeReason(false, t0 + kNatProfileCacheTtlNs) == nat_reprobe_reason::kExpired);
  CHECK_TRUE(!cache.Lookup(false, t0 + kNatProfileCacheTtlNs).has_value());

  // Network change invalidates both families and increments the generation.
  const nat_profile v6 = ProfileFor(nat_label::kNat66, true);
  cache.Store(v6, t0);
  CHECK_TRUE(cache.Lookup(true, t0).has_value());
  cache.InvalidateOnNetworkChange(t0 + 10);
  CHECK_EQ(cache.network_generation(), std::uint64_t{1});
  CHECK_EQ(cache.last_invalidation_ns(), t0 + 10);
  CHECK_TRUE(cache.ReprobeReason(false, t0 + 11) == nat_reprobe_reason::kNetworkChanged);
  CHECK_TRUE(cache.ReprobeReason(true, t0 + 11) == nat_reprobe_reason::kNetworkChanged);
  CHECK_TRUE(!cache.Lookup(false, t0 + 11).has_value());
  CHECK_TRUE(!cache.Lookup(true, t0 + 11).has_value());
  cache.Store(open, t0 + 12);
  CHECK_TRUE(cache.Lookup(false, t0 + 12).has_value());
  CHECK_TRUE(cache.ReprobeReason(true, t0 + 12) == nat_reprobe_reason::kNetworkChanged);
  CHECK_TRUE(std::string(Name(nat_reprobe_reason::kConsecutiveFailures)) ==
             "CONSECUTIVE_FAILURES");

  // Three consecutive failures in 60 s trigger a re-probe; success resets.
  const std::uint64_t f0 = 10 * kNatProfileCacheTtlNs;
  cache.Store(open, f0);
  cache.RecordConnectResult(false, f0);
  cache.RecordConnectResult(false, f0 + 10);
  CHECK_EQ(cache.consecutive_failures(f0 + 10), std::uint32_t{2});
  CHECK_TRUE(cache.ReprobeReason(false, f0 + 10) == nat_reprobe_reason::kNone);
  cache.RecordConnectResult(false, f0 + 20);
  CHECK_EQ(cache.consecutive_failures(f0 + 20), std::uint32_t{3});
  CHECK_TRUE(cache.ReprobeReason(false, f0 + 20) == nat_reprobe_reason::kConsecutiveFailures);
  CHECK_TRUE(cache.ReprobeReason(true, f0 + 20) == nat_reprobe_reason::kConsecutiveFailures);
  cache.RecordConnectResult(true, f0 + 21);
  CHECK_EQ(cache.consecutive_failures(f0 + 21), std::uint32_t{0});
  CHECK_TRUE(cache.ReprobeReason(false, f0 + 21) == nat_reprobe_reason::kNone);

  // Failures spread wider than the window do not accumulate.
  const std::uint64_t w0 = f0 + 100 * kNatProfileCacheTtlNs;
  cache.RecordConnectResult(false, w0);
  cache.RecordConnectResult(false, w0 + 1);
  cache.RecordConnectResult(false, w0 + kNatReprobeFailureWindowNs + 5);
  CHECK_EQ(cache.consecutive_failures(w0 + kNatReprobeFailureWindowNs + 5), std::uint32_t{1});
  // Storing a completed probe clears the failure trigger.
  cache.RecordConnectResult(false, w0 + kNatReprobeFailureWindowNs + 6);
  cache.RecordConnectResult(false, w0 + kNatReprobeFailureWindowNs + 7);
  CHECK_EQ(cache.consecutive_failures(w0 + kNatReprobeFailureWindowNs + 7), std::uint32_t{3});
  cache.Store(ProfileFor(nat_label::kPortRestrictedCone), w0 + kNatReprobeFailureWindowNs + 8);
  CHECK_EQ(cache.consecutive_failures(w0 + kNatReprobeFailureWindowNs + 8), std::uint32_t{0});
  CHECK_TRUE(cache.ReprobeReason(false, w0 + kNatReprobeFailureWindowNs + 8) ==
             nat_reprobe_reason::kNone);

  // Window expiry drops the trigger even without success.
  const std::uint64_t e0 = w0 + 100 * kNatProfileCacheTtlNs;
  cache.RecordConnectResult(false, e0);
  cache.RecordConnectResult(false, e0 + 1);
  cache.RecordConnectResult(false, e0 + 2);
  CHECK_TRUE(cache.ReprobeReason(false, e0 + 2) == nat_reprobe_reason::kConsecutiveFailures);
  CHECK_TRUE(cache.ReprobeReason(false, e0 + kNatReprobeFailureWindowNs + 1) !=
             nat_reprobe_reason::kConsecutiveFailures);
  CHECK_EQ(cache.consecutive_failures(e0 + kNatReprobeFailureWindowNs + 1), std::uint32_t{0});
}

UVPP_TEST(nat_discovery, report_fields_and_link_strategy_matrix) {
  using uvpp::p2p::ApplyNatPolicyToCandidates;
  using uvpp::p2p::BuildNatReport;
  using uvpp::p2p::EvaluateNatLinkStrategy;
  using uvpp::p2p::ipv6_address_class;
  using uvpp::P2pCandidate;

  const auto local_both = LocalCapability(true, true, ipv6_address_class::kGlobalUnicast);
  const auto local_v4 = LocalCapability(true, false, ipv6_address_class::kNone);
  const auto local_v6_ll = LocalCapability(true, true, ipv6_address_class::kLinkLocal);
  const auto local_v6_ula = LocalCapability(true, true, ipv6_address_class::kUniqueLocal);

  const nat_profile v4_open = ProfileFor(nat_label::kOpenInternet, false, 25);
  auto report = BuildNatReport(v4_open, local_both, true);
  CHECK_EQ(report.family, AF_INET);
  CHECK_TRUE(report.dual_stack);
  CHECK_TRUE(report.label == nat_label::kOpenInternet);
  CHECK_TRUE(report.mapping == Mapping::kEndpointIndependent);
  CHECK_TRUE(report.filtering == Filtering::kEndpointIndependent);
  CHECK_TRUE(report.mapped_equals_local);
  CHECK_EQ(report.rtt_ms, std::uint32_t{25});
  CHECK_EQ(report.generated_at_ns, std::uint64_t{123456});
  CHECK_TRUE(report.v6_class == ipv6_address_class::kGlobalUnicast);
  CHECK_TRUE(report.failure == failure_attribution::kNone);
  const nat_profile v6_profile = ProfileFor(nat_label::kNat66, true, 33);
  auto v6_report = BuildNatReport(v6_profile, local_both, true);
  CHECK_EQ(v6_report.family, AF_INET6);
  CHECK_TRUE(v6_report.label == nat_label::kNat66);
  CHECK_TRUE(!v6_report.mapped_equals_local);
  const nat_profile blocked = ProfileFor(nat_label::kUdpBlocked);
  auto blocked_report = BuildNatReport(blocked, local_v4, false);
  CHECK_TRUE(blocked_report.invalid);
  CHECK_TRUE(blocked_report.udp_blocked);
  CHECK_TRUE(blocked_report.label == nat_label::kUdpBlocked);

  // IPv4 open: direct IPv4 wins over IPv6.
  auto s = EvaluateNatLinkStrategy(v4_open, ProfileFor(nat_label::kNat66, true), local_both);
  CHECK_TRUE(s.ipv4.usable);
  CHECK_TRUE(s.ipv4.direct_public);
  CHECK_TRUE(!s.ipv4.hole_punching);
  CHECK_TRUE(s.ipv6.usable);
  CHECK_TRUE(s.ipv6.demoted);
  CHECK_TRUE(!s.prefer_ipv6);
  CHECK_TRUE(!s.relay_fallback);

  // IPv4 symmetric + IPv6 open: prefer IPv6 direct.
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kSymmetric), v4_open, local_both);
  CHECK_TRUE(s.ipv4.usable);
  CHECK_TRUE(s.ipv4.symmetric);
  CHECK_TRUE(s.ipv6.usable);
  CHECK_TRUE(s.ipv6.direct_public);
  CHECK_TRUE(s.prefer_ipv6);
  CHECK_TRUE(s.ipv6.priority > s.ipv4.priority);
  CHECK_TRUE(!s.relay_fallback);

  // IPv4 symmetric + IPv6 link-local/ULA: IPv6 unusable and relay fallback.
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kSymmetric), v4_open, local_v6_ll);
  CHECK_TRUE(!s.ipv6.usable);
  CHECK_TRUE(!s.ipv6.hole_punching);
  CHECK_TRUE(!s.prefer_ipv6);
  CHECK_TRUE(s.relay_fallback);
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kSymmetric), v4_open, local_v6_ula);
  CHECK_TRUE(!s.ipv6.usable);
  CHECK_TRUE(s.relay_fallback);

  // IPv4 port-restricted + IPv6 open: prefer IPv6, but still punch IPv4.
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kPortRestrictedCone), v4_open, local_both);
  CHECK_TRUE(s.prefer_ipv6);
  CHECK_TRUE(s.ipv4.hole_punching);
  CHECK_TRUE(!s.relay_fallback);

  // Nat66 is usable but demoted below a port-restricted IPv4 path.
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kPortRestrictedCone),
                              ProfileFor(nat_label::kNat66, true), local_both);
  CHECK_TRUE(s.ipv6.usable);
  CHECK_TRUE(s.ipv6.demoted);
  CHECK_TRUE(!s.prefer_ipv6);

  // Both sides symmetric or blocked: relay fallback, blocked family unusable.
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kSymmetric),
                              ProfileFor(nat_label::kSymmetric, true), local_both);
  CHECK_TRUE(s.relay_fallback);
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kUdpBlocked),
                              ProfileFor(nat_label::kUdpBlocked, true), local_both);
  CHECK_TRUE(!s.ipv4.usable);
  CHECK_TRUE(s.ipv4.udp_blocked);
  CHECK_TRUE(!s.ipv6.usable);
  CHECK_TRUE(s.relay_fallback);
  // Missing IPv4 local route: no IPv4 candidate.
  s = EvaluateNatLinkStrategy(v4_open, std::nullopt, local_v4);
  CHECK_TRUE(s.ipv4.usable);
  s = EvaluateNatLinkStrategy(v4_open, std::nullopt, LocalCapability(false, false,
                                                                      ipv6_address_class::kNone));
  CHECK_TRUE(!s.ipv4.usable);
  CHECK_TRUE(!s.ipv6.usable);
  CHECK_TRUE(s.relay_fallback);

  // Candidate marking: family filtering + priority folding.
  std::vector<P2pCandidate> candidates;
  P2pCandidate v4a;
  v4a.id = 1;
  v4a.endpoint = Endpoint::LoopbackIpv4(7001);
  v4a.priority = 5;
  P2pCandidate v4b = v4a;
  v4b.id = 2;
  v4b.priority = 9;
  P2pCandidate v6a;
  v6a.id = 3;
  v6a.endpoint = Endpoint::FromString("[::1]:7002");
  v6a.priority = 7;
  candidates = {v4a, v6a, v4b};
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kSymmetric), v4_open, local_v6_ll);
  auto applied = ApplyNatPolicyToCandidates(s, candidates);
  CHECK_EQ(applied.kept, std::size_t{2});
  CHECK_EQ(applied.removed, std::size_t{1});
  CHECK_TRUE(candidates[0].id == 1 && candidates[1].id == 2);
  CHECK_TRUE(candidates[0].priority < candidates[1].priority);
  CHECK_TRUE(candidates[1].priority >= 80000u && candidates[1].priority < 81000u);

  candidates = {v4a, v6a};
  s = EvaluateNatLinkStrategy(ProfileFor(nat_label::kSymmetric), v4_open, local_both);
  applied = ApplyNatPolicyToCandidates(s, candidates);
  CHECK_EQ(applied.kept, std::size_t{2});
  CHECK_EQ(applied.removed, std::size_t{0});
  CHECK_TRUE(candidates[1].id == 3);
  CHECK_TRUE(candidates[1].priority > candidates[0].priority);  // IPv6 preferred
}

UVPP_TEST(nat_discovery, cached_socket_probe_reuses_profile_and_invalidates) {
  using uvpp::p2p::NatProfileCache;

  LoopThread thread("uvpp.nat.cache");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<Responder> responder;
  Server server;
  CHECK_TRUE(StartQuadResponder(thread, &responder, &server));

  std::shared_ptr<uvpp::p2p::Socket> socket;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::p2p::Socket::Create(thread.loop(), MakeP2pOptions());
    if (created) socket = *created;
  });
  CHECK_TRUE(socket != nullptr);

  NatProfileCache cache;
  uvpp_test::Cell<int> status{-1};
  uvpp_test::Guarded<nat_profile> first;
  uvpp_test::Guarded<nat_profile> second;
  uvpp_test::Guarded<nat_profile> third;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::p2p::Socket* main_socket, Server target,
                              NatProfileCache* cache_ptr, uvpp_test::Guarded<nat_profile>* a,
                              uvpp_test::Guarded<nat_profile>* b,
                              uvpp_test::Guarded<nat_profile>* c,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      NatProbeOptions options;
      auto r1 = co_await main_socket->DiscoverNatProfileCached(target, options, *cache_ptr);
      if (!r1) {
        *st = r1.error();
        co_return;
      }
      a->with([&](nat_profile& slot) { slot = *r1; });
      auto r2 = co_await main_socket->DiscoverNatProfileCached(target, options, *cache_ptr);
      if (!r2) {
        *st = r2.error();
        co_return;
      }
      b->with([&](nat_profile& slot) { slot = *r2; });
      const std::uint64_t now = uvpp::clock::uptime_ns().value_or(0);
      cache_ptr->InvalidateOnNetworkChange(now);
      auto r3 = co_await main_socket->DiscoverNatProfileCached(target, options, *cache_ptr);
      if (!r3) {
        *st = r3.error();
        co_return;
      }
      c->with([&](nat_profile& slot) { slot = *r3; });
      *st = 0;
    }(socket.get(), server, &cache, &first, &second, &third, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  const nat_profile a = first.with([](const nat_profile& p) { return p; });
  const nat_profile b = second.with([](const nat_profile& p) { return p; });
  const nat_profile c = third.with([](const nat_profile& p) { return p; });
  CHECK_TRUE(a.valid);
  CHECK_EQ(a.family, AF_INET);
  CHECK_TRUE(a.probed_at_ns > 0);
  CHECK_TRUE(a.label == nat_label::kOpenInternet);
  CHECK_TRUE(a.label == b.label && a.probed_at_ns == b.probed_at_ns);
  CHECK_TRUE(c.valid);
  CHECK_TRUE(c.label == nat_label::kOpenInternet);
  CHECK_EQ(cache.network_generation(), std::uint64_t{1});
  // First probe sends P0 + P3 (early stop on mapped==local), second from cache
  // sends nothing, third after invalidation sends P0 + P3 again.
  CHECK_EQ(responder->requests(), std::size_t{4});
  CHECK_EQ(cache.consecutive_failures(uvpp::clock::uptime_ns().value_or(0)), std::uint32_t{0});

  thread.RunInLoopSync([&]() { responder->Close(); });
  thread.Stop();
  thread.Join();
}

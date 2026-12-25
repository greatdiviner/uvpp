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

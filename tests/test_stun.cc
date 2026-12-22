
// STUN: the wire format, the RFC 5780 classifiers, and the client/responder pair
// talking to each other over real loopback sockets.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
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

/// A responder with the classic 2x2 - primary 127.0.0.1:P, alternate IP 127.0.0.2:P
/// (same port, other address), alternate port 127.0.0.2:P2.
///
/// The port has to be the same for the first two, so it cannot be `:0`: scan a small
/// range instead and take the first one that binds all three.
bool StartFullResponder(LoopThread& thread, std::shared_ptr<Responder>* out, Server* server) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    for (unsigned port = 43210; port < 43260; ++port) {
      ResponderSpec spec;
      const std::string primary = "127.0.0.1:" + std::to_string(port);
      const std::string alternate_ip = "127.0.0.2:" + std::to_string(port);
      spec.primary.bind = Endpoint::FromString(primary.c_str());
      spec.alternate_ip.bind = Endpoint::FromString(alternate_ip.c_str());
      spec.alternate_port.bind = Endpoint::FromString("127.0.0.2:0");
      auto listened = Responder::Listen(thread.loop(), spec);
      if (!listened) {
        continue;
      }
      *out = *listened;
      const ResponderSpec& bound = (*out)->spec();
      server->primary = bound.primary.bind;
      server->alternate_ip = bound.alternate_ip.bind;
      server->alternate_port = bound.alternate_port.bind;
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

}  // namespace

UVPP_TEST(stun, binding_message_round_trip) {
  const TransactionId id = Transaction(0x10);
  Message request(MessageType::kBindingRequest, id);
  request.SetSoftware("uvpp");  // odd length: forces padding
  request.SetChangeRequest(true, false);
  request.SetResponsePort(9999);

  const std::string wire = request.Encode();
  CHECK_EQ(wire.size() % 4, std::size_t{0});
  CHECK_EQ(static_cast<unsigned char>(wire[0]), 0x00u);  // type 0x0001
  CHECK_EQ(static_cast<unsigned char>(wire[1]), 0x01u);
  CHECK_EQ(static_cast<unsigned char>(wire[4]), 0x21u);  // magic cookie
  CHECK_EQ(static_cast<unsigned char>(wire[7]), 0x42u);
  CHECK_EQ(static_cast<unsigned char>(wire[8]), 0x10u);  // transaction id starts here

  auto decoded = Message::Decode(wire);
  CHECK_TRUE(static_cast<bool>(decoded));
  CHECK_TRUE((*decoded).type() == MessageType::kBindingRequest);
  CHECK_TRUE((*decoded).transaction() == id);
  CHECK_EQ((*decoded).software().value_or(""), std::string("uvpp"));

  const auto change = (*decoded).change_request();
  CHECK_TRUE(change.has_value());
  CHECK_TRUE(change->change_ip);
  CHECK_FALSE(change->change_port);
  CHECK_EQ((*decoded).response_port().value_or(0), std::uint16_t{9999});

  // The four address attributes, IPv4 and IPv6, plain and XORed.
  Message reply(MessageType::kBindingSuccess, id);
  const Endpoint v4 = Endpoint::FromString("203.0.113.7:3478");
  const Endpoint v6 = Endpoint::FromString("[2001:db8::1]:3478");
  reply.SetXorMappedAddress(v4);
  reply.SetMappedAddress(v4);
  reply.SetResponseOrigin(v6);
  reply.SetOtherAddress(Endpoint::FromString("198.51.100.9:3479"));

  auto round = Message::Decode(reply.Encode());
  CHECK_TRUE(static_cast<bool>(round));
  CHECK_TRUE((*round).xor_mapped_address().has_value());
  CHECK_TRUE(*(*round).xor_mapped_address() == v4);
  CHECK_TRUE((*round).mapped_address().value_or(Endpoint()) == v4);
  CHECK_TRUE((*round).response_origin().value_or(Endpoint()) == v6);
  CHECK_TRUE((*round).other_address().value_or(Endpoint()) ==
             Endpoint::FromString("198.51.100.9:3479"));

  // ERROR-CODE keeps the class*100+number encoding and the reason phrase.
  Message failure(MessageType::kBindingError, id);
  failure.SetError(400, "Bad Request");
  auto parsed = Message::Decode(failure.Encode());
  CHECK_TRUE(static_cast<bool>(parsed));
  const auto error = (*parsed).error();
  CHECK_TRUE(error.has_value());
  CHECK_EQ(error->code, 400);
  CHECK_EQ(error->reason, std::string("Bad Request"));

  // A binding success with no XOR-MAPPED-ADDRESS is a protocol error, not a crash.
  Message bare(MessageType::kBindingSuccess, id);
  CHECK_TRUE(uvpp::IsError(bare.xor_mapped_address(), UV_EPROTO));
}

UVPP_TEST(stun, malformed_messages_are_rejected) {
  CHECK_TRUE(uvpp::IsError(Message::Decode(""), UV_EINVAL));
  CHECK_TRUE(uvpp::IsError(Message::Decode(std::string(19, '\0')), UV_EINVAL));

  Message request(MessageType::kBindingRequest, Transaction(1));
  request.SetSoftware("uvpp");
  std::string wire = request.Encode();
  CHECK_TRUE(static_cast<bool>(Message::Decode(wire)));

  std::string bad_cookie = wire;
  bad_cookie[4] = '\0';
  CHECK_TRUE(uvpp::IsError(Message::Decode(bad_cookie), UV_EINVAL));

  std::string truncated = wire;
  truncated.resize(wire.size() - 2);
  CHECK_TRUE(uvpp::IsError(Message::Decode(truncated), UV_EINVAL));

  // Declared length longer than the datagram.
  std::string over = wire;
  over[2] = static_cast<char>(0x7F);
  CHECK_TRUE(uvpp::IsError(Message::Decode(over), UV_EINVAL));

  // A trailing attribute that claims more bytes than remain.
  std::string inner;
  inner.push_back('\x80');
  inner.push_back('\x22');
  inner.push_back('\x00');
  inner.push_back('\x40');
  std::string liar;
  liar.push_back('\x00');
  liar.push_back('\x01');
  liar.push_back('\x00');
  liar.push_back(static_cast<char>(inner.size()));
  liar.append("\x21\x12\xA4\x42", 4);
  liar.append(12, '\0');
  liar.append(inner);
  CHECK_TRUE(uvpp::IsError(Message::Decode(liar), UV_EINVAL));

  // An attribute this header does not know survives a decode/encode round trip.
  Message unknown(MessageType::kBindingRequest, Transaction(2));
  std::string mystery;
  mystery.push_back('\x80');
  mystery.push_back('\x55');
  mystery.push_back('\x00');
  mystery.push_back('\x02');
  mystery.append("hi", 2);
  mystery.append(2, '\0');
  std::string composed;
  composed.push_back('\x00');
  composed.push_back('\x01');
  composed.push_back('\x00');
  composed.push_back(static_cast<char>(mystery.size()));
  composed.append("\x21\x12\xA4\x42", 4);
  composed.append(12, '\0');
  composed.append(mystery);
  auto carried = Message::Decode(composed);
  CHECK_TRUE(static_cast<bool>(carried));
  CHECK_EQ((*carried).size(), std::size_t{1});
  CHECK_EQ((*carried).Encode(), composed);
}

UVPP_TEST(stun, classifiers_follow_rfc_5780) {
  const Endpoint a = Endpoint::FromString("10.0.0.1:1000");
  const Endpoint b = Endpoint::FromString("10.0.0.2:2000");
  const Endpoint c = Endpoint::FromString("10.0.0.3:3000");

  // X1 = X2 = X3: nothing depends on the destination.
  {
    uvpp::stun::MappingProbe probe{a, a, a};
    CHECK_TRUE(uvpp::stun::ClassifyMapping(probe) == Mapping::kEndpointIndependent);
  }
  // A different destination IP already sees a different port, same for its other
  // port: address dependent.
  {
    uvpp::stun::MappingProbe probe{a, b, b};
    CHECK_TRUE(uvpp::stun::ClassifyMapping(probe) == Mapping::kAddressDependent);
  }
  // Three different ports: address and port dependent.
  {
    uvpp::stun::MappingProbe probe{a, b, c};
    CHECK_TRUE(uvpp::stun::ClassifyMapping(probe) == Mapping::kAddressAndPortDependent);
  }
  // Off-spec (same port for two IPs, different for the third) is bucketed with the
  // strictest behaviour rather than guessed.
  {
    uvpp::stun::MappingProbe probe{a, a, b};
    CHECK_TRUE(uvpp::stun::ClassifyMapping(probe) == Mapping::kAddressAndPortDependent);
  }
  // Incomplete probe set: unknown, never a guess.
  {
    uvpp::stun::MappingProbe probe{a, b, {}};
    CHECK_TRUE(uvpp::stun::ClassifyMapping(probe) == Mapping::kUnknown);
  }

  using uvpp::stun::FilteringProbe;
  FilteringProbe unanswered;
  unanswered.change_ip_probed = true;
  unanswered.change_port_probed = true;
  CHECK_TRUE(uvpp::stun::ClassifyFiltering(unanswered) == Filtering::kAddressAndPortDependent);

  FilteringProbe address_only;
  address_only.change_ip_probed = true;
  address_only.change_port_probed = true;
  address_only.change_port_answered = true;
  CHECK_TRUE(uvpp::stun::ClassifyFiltering(address_only) == Filtering::kAddressDependent);

  FilteringProbe open;
  open.change_ip_probed = true;
  open.change_ip_answered = true;
  CHECK_TRUE(uvpp::stun::ClassifyFiltering(open) == Filtering::kEndpointIndependent);

  // Only the first probe ran and it failed: the second half of the taxonomy was
  // never measured.
  FilteringProbe half;
  half.change_ip_probed = true;
  CHECK_TRUE(uvpp::stun::ClassifyFiltering(half) == Filtering::kUnknown);

  CHECK_TRUE(uvpp::stun::ClassifyFiltering(FilteringProbe{}) == Filtering::kUnknown);
}

UVPP_TEST(stun, client_binds_through_a_responder) {
  LoopThread thread("uvpp.stun.bind");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Responder> responder;
  Endpoint primary;
  CHECK_TRUE(StartPrimaryResponder(thread, &responder, &primary));

  std::shared_ptr<uvpp::stun::Client> client;
  uvpp_test::Guarded<Endpoint> local;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stun::Client::Create(thread.loop());
    if (!created) return;
    client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Guarded<Endpoint> mapped;
  uvpp_test::Cell<int> status{-1};
  Server server;
  server.primary = primary;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::stun::Client* probe, Server target,
                              uvpp_test::Guarded<Endpoint>* out,
                              uvpp_test::Cell<int>* result) -> Task<void> {
      auto answer = co_await probe->Bind(target);
      if (answer) {
        const Endpoint seen = *answer;
        out->with([&](Endpoint& slot) { slot = seen; });
        *result = 0;
      } else {
        *result = answer.error();
      }
    }(client.get(), server, &mapped, &status));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);

  // The socket exists now (the first probe created it), so the local address can be
  // compared with what the server saw.
  thread.RunInLoopSync([&]() {
    const Endpoint bound = client->local_endpoint();
    local.with([&](Endpoint& slot) { slot = bound; });
  });

  // On a flat host the mapping *is* the local socket: no NAT, nothing rewritten.
  const Endpoint bound = local.with([](const Endpoint& slot) { return slot; });
  const Endpoint seen = mapped.with([](const Endpoint& slot) { return slot; });
  CHECK_TRUE(seen.valid());
  // Same socket: the port matches. The address differs by design - a socket bound to
  // 0.0.0.0 reports the wildcard locally, while the server sees the interface the
  // packet actually left from.
  CHECK_EQ(seen.port(), bound.port());
  CHECK_EQ(seen.ToString(), std::string("127.0.0.1:") + std::to_string(bound.port()));

  // The responder saw exactly one request and answered it.
  CHECK_EQ(responder->requests(), std::size_t{1});
  CHECK_EQ(responder->answered(), std::size_t{1});
  CHECK_EQ(responder->malformed(), std::size_t{0});

  thread.RunInLoopSync([&]() { responder->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stun, discover_reports_a_flat_host_as_endpoint_independent) {
  LoopThread thread("uvpp.stun.discover");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Responder> responder;
  Server server;
  CHECK_TRUE(StartFullResponder(thread, &responder, &server));
  // The three coordinates are really three sockets of one service.
  CHECK_TRUE(server.complete());
  CHECK_EQ(server.primary.port(), server.alternate_ip.port());

  std::shared_ptr<uvpp::stun::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stun::Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> mapping{-1};
  uvpp_test::Cell<int> filtering{-1};
  uvpp_test::Guarded<Endpoint> reflexive;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::stun::Client* probe, Server target,
                              uvpp_test::Cell<int>* st, uvpp_test::Cell<int>* map,
                              uvpp_test::Cell<int>* filter,
                              uvpp_test::Guarded<Endpoint>* seen) -> Task<void> {
      auto behavior = co_await probe->Discover(target);
      if (!behavior) {
        *st = behavior.error();
        co_return;
      }
      *map = static_cast<int>(behavior->mapping);
      *filter = static_cast<int>(behavior->filtering);
      const Endpoint mapped_address = behavior->reflexive;
      seen->with([&](Endpoint& slot) { slot = mapped_address; });
      *st = 0;
    }(client.get(), server, &status, &mapping, &filtering, &reflexive));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 20s));
  CHECK_EQ(status.get(), 0);

  // Loopback has no NAT: one mapping for every destination, nothing filtered.
  CHECK_TRUE(static_cast<Mapping>(mapping.get()) == Mapping::kEndpointIndependent);
  CHECK_TRUE(static_cast<Filtering>(filtering.get()) == Filtering::kEndpointIndependent);
  CHECK_TRUE(reflexive.with([](const Endpoint& slot) { return slot.valid(); }));

  // Six probes: three mapping, one change-IP (answered, so no change-port probe).
  CHECK_EQ(responder->requests(), std::size_t{4});
  CHECK_EQ(responder->answered(), std::size_t{4});

  thread.RunInLoopSync([&]() { responder->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stun, responder_only_honours_change_request_when_it_has_alternates) {
  LoopThread thread("uvpp.stun.change");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<Responder> responder;
  Endpoint primary;
  CHECK_TRUE(StartPrimaryResponder(thread, &responder, &primary));

  std::shared_ptr<uvpp::stun::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stun::Client::Create(thread.loop());
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> status{-1};
  uvpp_test::Cell<int> same_source{0};
  uvpp_test::Cell<int> has_other_address{1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::stun::Client* probe, Endpoint target,
                              uvpp_test::Cell<int>* st, uvpp_test::Cell<int>* same,
                              uvpp_test::Cell<int>* other) -> Task<void> {
      Message request(MessageType::kBindingRequest, Transaction(0x42));
      request.SetChangeRequest(true, false);
      auto reply = co_await probe->Exchange(target, request);
      if (!reply) {
        *st = reply.error();
        co_return;
      }
      // The attribute was honoured only if the answer left from another socket;
      // a responder without alternates answers from where it received, which is
      // exactly what a client must treat as "not answered".
      *same = (*reply).from == target ? 1 : 0;
      *other = (*reply).message.other_address().has_value() ? 1 : 0;
      *st = 0;
    }(client.get(), primary, &status, &same_source, &has_other_address));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(same_source.get(), 1);
  CHECK_EQ(has_other_address.get(), 0);

  thread.RunInLoopSync([&]() { responder->Close(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stun, exchange_times_out_and_only_accepts_matching_transactions) {
  LoopThread thread("uvpp.stun.exchange");
  CHECK_EQ(thread.Start(), 0);

  // A plain UDP echo that answers with the transaction id intact, and a broken one
  // that flips its last byte.
  std::shared_ptr<uvpp::Udp> good;
  std::shared_ptr<uvpp::Udp> evil;
  Endpoint good_endpoint;
  Endpoint evil_endpoint;
  thread.RunInLoopSync([&]() {
    for (auto* slot : {&good, &evil}) {
      int rc = 0;
      auto socket = uvpp::Udp::Create(thread.loop(), &rc);
      if (!socket) return;
      if (socket->Bind(Endpoint::LoopbackIpv4(0)) < 0) return;
      std::shared_ptr<uvpp::Udp> bound = socket;
      const bool corrupt = slot == &evil;
      socket->RecvStart([bound, corrupt](int status, const Endpoint& from,
                                         std::string_view data) {
        if (status != 0 || data.empty()) return;
        std::string copy(data);
        // Turn the echoed request into a success response (type 0x0101): a request
        // is not an answer, and the client is right to keep waiting for one.
        if (copy.size() > 1) copy[0] = '\x01';  // 0x0001 -> 0x0101
        if (corrupt) copy.back() = static_cast<char>(copy.back() ^ 0x01);
        (void)bound->TrySend(from, copy);
      });
      *slot = bound;
    }
    if (good) good_endpoint = good->Local();
    if (evil) evil_endpoint = evil->Local();
  });
  CHECK_TRUE(good != nullptr);
  CHECK_TRUE(evil != nullptr);

  std::shared_ptr<uvpp::stun::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stun::Client::Create(
        thread.loop(), uvpp::stun::ClientOptions{.timeout = 60ms, .attempts = 1});
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp_test::Cell<int> matched{-1};
  uvpp_test::Cell<int> mismatched{-1};
  uvpp_test::Cell<int> silent{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::stun::Client* probe, Endpoint echo, Endpoint broken,
                              Endpoint dead, uvpp_test::Cell<int>* ok,
                              uvpp_test::Cell<int>* corrupt,
                              uvpp_test::Cell<int>* timeout) -> Task<void> {
      Message request(MessageType::kBindingRequest, Transaction(0x33));
      auto accepted = co_await probe->Exchange(echo, request);
      *ok = accepted ? 0 : accepted.error();

      auto rejected = co_await probe->Exchange(broken, request);
      *corrupt = rejected ? 0 : rejected.error();

      auto nothing = co_await probe->Exchange(dead, request);
      *timeout = nothing ? 0 : nothing.error();
    }(client.get(), good_endpoint, evil_endpoint, Endpoint::LoopbackIpv4(1), &matched,
      &mismatched, &silent));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return silent.get() != -1; }, 10s));
  CHECK_EQ(matched.get(), 0);
  // A wrong transaction id is not an answer: the probe keeps waiting and times out.
  CHECK_EQ(mismatched.get(), UV_ETIMEDOUT);
  CHECK_EQ(silent.get(), UV_ETIMEDOUT);

  thread.RunInLoopSync([&]() {
    good->RecvStop();
    evil->RecvStop();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(stun, cancelling_a_probe_returns_cancelled) {
  LoopThread thread("uvpp.stun.cancel");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<uvpp::stun::Client> client;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::stun::Client::Create(
        thread.loop(), uvpp::stun::ClientOptions{.timeout = 5s, .attempts = 1});
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  uvpp::CancelSource source;
  uvpp_test::Cell<int> status{-1};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](uvpp::stun::Client* probe, Endpoint dead,
                              uvpp::CancelToken token,
                              uvpp_test::Cell<int>* st) -> Task<void> {
      Message request(MessageType::kBindingRequest, Transaction(0x55));
      auto reply = co_await probe->Exchange(dead, request, std::move(token));
      *st = reply ? 0 : reply.error();
    }(client.get(), Endpoint::LoopbackIpv4(1), source.Token(), &status));
  });
  // The coroutine is parked in Exchange by now, so the cancel has something to hit.
  source.Cancel();
  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != -1; }, 10s));
  CHECK_EQ(status.get(), UV_ECANCELED);

  thread.Stop();
  thread.Join();
}

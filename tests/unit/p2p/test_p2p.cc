// p2p::Socket: one UDP port, one `RecvStart`, three tenants sharing it.
//
// The value of this suite is that it exercises the *sharing*: STUN behaviour
// discovery, a NAT-PMP mapping and live KCP traffic all run through the same socket,
// which is the only configuration a real NAT allows (a mapping is per local port, and
// a `uv_udp_t` accepts exactly one `RecvStart`).
//
// Every scenario here is a **free function taking one pointer**, never a lambda: a
// coroutine frame holds its closure only as a `this` pointer, and that closure is a
// temporary which dies the moment `go()` returns - a `[&]` scenario then reads freed
// memory on its first statement after the first suspension.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::Endpoint;
#if UVPP_HAS_KCP
using uvpp::KcpStream;
#endif  // UVPP_HAS_KCP
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::Udp;
using uvpp::p2p::Options;
using uvpp::p2p::Socket;
using uvpp::stun::Filtering;
using uvpp::stun::Mapping;
using uvpp::stun::Responder;
using uvpp::stun::ResponderSpec;
using uvpp::stun::Server;

/// "Not finished yet". `Cell<int>` defaults to 0, which is also "success", so a test
/// that reads the cell without waiting would pass even if the scenario never ran.
constexpr int kPending = 1 << 30;

std::shared_ptr<Socket> MakeSocket(Loop* loop, Options options = {}) {
  auto socket = Socket::Create(loop, std::move(options));
  return socket ? *socket : nullptr;
}

void Spawn(LoopThread& thread, Task<void> task) {
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), std::move(task)); });
}

/// Waits for a status cell to leave |kPending|.
bool Finished(const uvpp_test::Cell<int>& status) {
  return uvpp_test::WaitFor([&]() { return status.get() != kPending; }, 5s);
}

// --- creation ----------------------------------------------------------------

UVPP_TEST(p2p, create_binds_one_port) {
  LoopThread thread("p2p-create");
  thread.Start();
  std::shared_ptr<Socket> socket;
  thread.RunInLoopSync([&]() {
    socket = MakeSocket(thread.loop());
    CHECK_TRUE(socket != nullptr);
    if (socket == nullptr) {
      return;
    }
    // A `:0` bind must be readable back: everything downstream (mapping requests, what
    // we report to the signalling server) keys on this one port.
    CHECK_TRUE(socket->port() != 0);
    CHECK_TRUE(socket->local_endpoint().valid());
    CHECK_TRUE(socket->stats().datagrams == 0);
#if UVPP_HAS_KCP
    CHECK_EQ(socket->session_count(), std::size_t{0});
#endif
  });
  if (socket != nullptr) {
    thread.RunInLoopSync([&]() { socket.reset(); });
  }
  thread.Stop();
  thread.Join();
}

UVPP_TEST(p2p, reject_invalid_options) {
  LoopThread thread("p2p-invalid");
  thread.Start();
  thread.RunInLoopSync([&]() {
    Options options;
    options.bind = Endpoint{};
    auto socket = Socket::Create(thread.loop(), options);
    CHECK_FALSE(socket);
    if (!socket) {
      CHECK_EQ(socket.error(), UV_EINVAL);
    }
    CHECK_FALSE(Socket::Create(nullptr));
  });
  thread.Stop();
  thread.Join();
}

// --- STUN on the shared socket ----------------------------------------------

struct StunState {
  std::shared_ptr<Socket>* socket = nullptr;
  Server* server = nullptr;
  uvpp_test::Cell<int>* status = nullptr;
  uvpp_test::Cell<int>* mapping = nullptr;
  uvpp_test::Cell<int>* filtering = nullptr;
  uvpp_test::Cell<std::uint16_t>* reflexive_port = nullptr;
};

Task<void> StunScenario(StunState* state) {
  Result<uvpp::stun::Behavior> found =
      co_await (*state->socket)->DiscoverNat(*state->server, CancelToken{});
  if (found) {
    *state->mapping = static_cast<int>((*found).mapping);
    *state->filtering = static_cast<int>((*found).filtering);
    *state->reflexive_port = (*found).reflexive.port();
    *state->status = 0;
  } else {
    *state->status = found.error();
  }
  co_return;
}

/// The classic 2x2 on loopback: 127.0.0.1:P, 127.0.0.2:P and 127.0.0.2:P2. The first two
/// share a port, so the port cannot be `:0` - scan instead.
bool StartFullResponder(LoopThread& thread, std::shared_ptr<Responder>* out, Server* server) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    for (unsigned port = 43310; port < 43390; ++port) {
      ResponderSpec spec;
      spec.primary.bind = Endpoint::FromString(("127.0.0.1:" + std::to_string(port)).c_str());
      spec.alternate_ip.bind = Endpoint::FromString(("127.0.0.2:" + std::to_string(port)).c_str());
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
      ok = server->complete();
      return;
    }
  });
  return ok;
}

UVPP_TEST(p2p, stun_behaviour_on_shared_socket) {
  LoopThread thread("p2p-stun");
  thread.Start();
  std::shared_ptr<Responder> responder;
  Server server;
  const bool started = StartFullResponder(thread, &responder, &server);
  CHECK_TRUE(started);
  if (!started) {
    thread.Stop();
    thread.Join();
    return;
  }

  std::shared_ptr<Socket> socket;
  thread.RunInLoopSync([&]() { socket = MakeSocket(thread.loop()); });
  CHECK_TRUE(socket != nullptr);
  if (socket != nullptr) {
    uvpp_test::Cell<int> status;
    uvpp_test::Cell<int> mapping;
    uvpp_test::Cell<int> filtering;
    uvpp_test::Cell<std::uint16_t> reflexive_port;
    status = kPending;
    StunState state;
    state.socket = &socket;
    state.server = &server;
    state.status = &status;
    state.mapping = &mapping;
    state.filtering = &filtering;
    state.reflexive_port = &reflexive_port;
    Spawn(thread, StunScenario(&state));

    CHECK_TRUE(Finished(status));
    CHECK_EQ(status.get(), 0);
    if (status.get() == 0) {
      // One socket, three destinations, one mapping: that *is* endpoint independent.
      // With a socket per probe each probe would have had its own port and the
      // classification would read "address and port dependent" - exactly the bug this
      // case exists to catch.
      CHECK_EQ(reflexive_port.get(), socket->port());
      CHECK_TRUE(mapping.get() == static_cast<int>(Mapping::kEndpointIndependent));
      CHECK_TRUE(filtering.get() == static_cast<int>(Filtering::kEndpointIndependent));
    }
    thread.RunInLoopSync([&]() {
      const auto stats = socket->stats();
      CHECK_TRUE(stats.stun >= 3);
      // The pump keeps classifying: every datagram landed in exactly one bucket.
      CHECK_EQ(stats.datagrams, stats.stun + stats.nat + stats.kcp + stats.unknown);
      socket.reset();
    });
  }
  thread.RunInLoopSync([&]() { responder.reset(); });
  thread.Stop();
  thread.Join();
}

// --- KCP on the same socket --------------------------------------------------

#if UVPP_HAS_KCP
struct KcpState {
  std::shared_ptr<Socket>* server = nullptr;
  std::shared_ptr<Socket>* client = nullptr;
  uvpp_test::Cell<int>* status = nullptr;
  uvpp_test::Text* received = nullptr;
  /// The application's handle on the accepted session. The mux keeps only a weak
  /// reference: a socket that outlived its sessions' owners would leak them, so
  /// ownership is the caller's and this is where the test proves it.
  std::shared_ptr<KcpStream>* kept = nullptr;
  /// The dialer's handle. It has to stay alive too: a session whose last owner dropped it
  /// is unregistered from the mux, and its peer's ACKs then land in `kcp_rejected`
  /// instead of `kcp` - which is exactly what a session-less port should do.
  std::shared_ptr<KcpStream>* kept_client = nullptr;
  std::uint16_t server_port = 0;
};

Task<void> KcpScenario(KcpState* state) {
  Result<std::shared_ptr<KcpStream>> dialed = co_await (*state->client)->DialKcp(
      Endpoint::LoopbackIpv4(state->server_port), {}, CancelToken{});
  if (!dialed) {
    *state->status = dialed.error();
    co_return;
  }
  *state->kept_client = *dialed;
  // Write *before* accepting: the server only learns a passive session from the first
  // datagram, so a dialer that waits to be accepted deadlocks against a server that has
  // nothing to accept yet. (Same asymmetry as TCP: the SYN is what arrives.)
  Result<std::size_t> written = co_await (*dialed)->Write("p2p-payload", CancelToken{});
  if (!written) {
    *state->status = written.error();
    co_return;
  }
  Result<std::shared_ptr<KcpStream>> accepted =
      co_await (*state->server)->AcceptKcp(CancelToken{});
  if (!accepted) {
    *state->status = accepted.error();
    co_return;
  }
  Result<std::string> read = co_await (*accepted)->ReadExactly(11, CancelToken{});
  if (!read) {
    *state->status = read.error();
    co_return;
  }
  state->received->assign(read->data(), read->size());
  *state->kept = *accepted;
  *state->status = 0;
  co_return;
}

UVPP_TEST(p2p, kcp_dial_and_accept_on_one_port) {
  LoopThread thread("p2p-kcp");
  thread.Start();
  std::shared_ptr<Socket> server_socket;
  std::shared_ptr<Socket> client_socket;
  thread.RunInLoopSync([&]() {
    server_socket = MakeSocket(thread.loop());
    client_socket = MakeSocket(thread.loop());
    CHECK_TRUE(server_socket != nullptr);
    CHECK_TRUE(client_socket != nullptr);
    if (server_socket != nullptr) {
      server_socket->SetKcpServer();
    }
  });
  CHECK_TRUE(server_socket != nullptr);
  CHECK_TRUE(client_socket != nullptr);
  if (server_socket == nullptr || client_socket == nullptr) {
    thread.Stop();
    thread.Join();
    return;
  }

  uvpp_test::Cell<int> status;
  uvpp_test::Text received;
  std::shared_ptr<KcpStream> kept;
  std::shared_ptr<KcpStream> kept_client;
  status = kPending;
  KcpState state;
  state.server = &server_socket;
  state.client = &client_socket;
  state.status = &status;
  state.received = &received;
  state.kept = &kept;
  state.kept_client = &kept_client;
  state.server_port = server_socket->port();
  Spawn(thread, KcpScenario(&state));

  CHECK_TRUE(Finished(status));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(received, std::string("p2p-payload"));
  // Read the counters on the loop thread, assert on this one: a failing CHECK throws,
  // and a throw inside `RunInLoopSync` has nobody to catch it on the loop thread.
  uvpp_test::Cell<std::size_t> live_sessions;
  uvpp_test::Cell<std::uint64_t> server_kcp;
  uvpp_test::Cell<std::uint64_t> server_sessions;
  uvpp_test::Cell<std::uint64_t> client_kcp;
  thread.RunInLoopSync([&]() {
    live_sessions = server_socket->session_count();
    server_kcp = server_socket->stats().kcp;
    server_sessions = server_socket->stats().kcp_sessions;
    client_kcp = client_socket->stats().kcp;
  });
  CHECK_TRUE(kept != nullptr);
  // One live session while the application holds it - and the slot is counted by the mux.
  CHECK_EQ(live_sessions.get(), std::size_t{1});
  CHECK_TRUE(server_kcp.get() > 0);
  CHECK_TRUE(server_sessions.get() == 1);
  // The client's first *received* datagram is the server's ACK, which ikcp emits on its
  // next tick (100 ms by default) - so wait for it instead of sampling once.
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_socket->stats().kcp > 0; }, 2s));

  // Drop the application's handles: the mux must retire both slots instead of pinning
  // them - a mux that owned its sessions would leak every stream the app forgot.
  kept_client.reset();
  kept.reset();
  thread.RunInLoopSync([&]() { live_sessions = server_socket->session_count(); });
  CHECK_EQ(live_sessions.get(), std::size_t{0});
  thread.RunInLoopSync([&]() {
    client_socket.reset();
    server_socket.reset();
  });
  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_KCP

#if UVPP_HAS_KCP
struct AcceptGuardState {
  std::shared_ptr<Socket>* socket = nullptr;
  uvpp_test::Cell<int>* status = nullptr;
};

Task<void> AcceptGuardScenario(AcceptGuardState* state) {
  Result<std::shared_ptr<KcpStream>> accepted = co_await (*state->socket)->AcceptKcp(CancelToken{});
  *state->status = accepted ? 0 : accepted.error();
  co_return;
}

UVPP_TEST(p2p, accept_without_server_mode_fails_fast) {
  LoopThread thread("p2p-accept-guard");
  thread.Start();
  std::shared_ptr<Socket> socket;
  thread.RunInLoopSync([&]() { socket = MakeSocket(thread.loop()); });
  CHECK_TRUE(socket != nullptr);
  if (socket != nullptr) {
    uvpp_test::Cell<int> status;
    status = kPending;
    AcceptGuardState state;
    state.socket = &socket;
    state.status = &status;
    Spawn(thread, AcceptGuardScenario(&state));
    CHECK_TRUE(Finished(status));
    // Nothing can ever arrive on a client-only port: fail fast instead of parking a
    // coroutine until somebody cancels it.
    CHECK_EQ(status.get(), UV_EINVAL);
    thread.RunInLoopSync([&]() { socket.reset(); });
  }
  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_KCP

// --- NAT-PMP on the same socket ---------------------------------------------

std::string U16(std::uint16_t value) {
  std::string out(2, '\0');
  out[0] = static_cast<char>(value >> 8);
  out[1] = static_cast<char>(value & 0xFF);
  return out;
}

std::string U32(std::uint32_t value) {
  std::string out(4, '\0');
  out[0] = static_cast<char>((value >> 24) & 0xFF);
  out[1] = static_cast<char>((value >> 16) & 0xFF);
  out[2] = static_cast<char>((value >> 8) & 0xFF);
  out[3] = static_cast<char>(value & 0xFF);
  return out;
}

/// A fake NAT-PMP gateway: answers the address query and every mapping request with a
/// fixed external port, and records the internal port it was asked to map - which is the
/// assertion that matters (it must be the *socket's* port).
struct FakeGateway {
  std::shared_ptr<Udp> socket;
  uvpp_test::Cell<std::uint16_t> internal_port;
  uvpp_test::Cell<std::uint32_t> lifetime;
  uvpp_test::Cell<int> requests;
};

bool StartFakeGateway(LoopThread& thread, std::shared_ptr<FakeGateway>* out, Endpoint* address) {
  bool ok = false;
  thread.RunInLoopSync([&]() {
    auto gateway = std::make_shared<FakeGateway>();
    int error = 0;
    gateway->socket = Udp::Create(thread.loop(), &error);
    if (!gateway->socket) {
      return;
    }
    if (gateway->socket->Bind(Endpoint::LoopbackIpv4(0), 0) < 0) {
      return;
    }
    FakeGateway* raw = gateway.get();
    gateway->socket->RecvStart([raw](int status, const Endpoint& from, std::string_view data) {
      if (status != 0 || data.size() < 2) {
        return;
      }
      raw->requests = raw->requests.get() + 1;
      const auto opcode = static_cast<std::uint8_t>(data[1]);
      if (opcode == 0x00) {
        // Address reply: version 0, opcode|0x80, result, epoch, then the address.
        std::string reply;
        reply += '\0';
        reply += static_cast<char>(0x80);
        reply += U16(0);
        reply += U32(0);
        reply += std::string("\x7f\x00\x00\x01", 4);
        (void)raw->socket->SendTo(from, reply);
        return;
      }
      if (data.size() < 12) {
        return;
      }
      const auto byte = [&](std::size_t index) {
        return static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[index]));
      };
      const auto internal = static_cast<std::uint16_t>((byte(4) << 8) | byte(5));
      const std::uint32_t lifetime = (byte(8) << 24) | (byte(9) << 16) | (byte(10) << 8) | byte(11);
      raw->internal_port = internal;
      raw->lifetime = lifetime;
      std::string reply;
      reply += '\0';
      reply += static_cast<char>(opcode | 0x80);
      reply += U16(0);
      reply += U32(0);
      reply += U16(internal);
      reply += U16(40000);
      reply += U32(lifetime);
      (void)raw->socket->SendTo(from, reply);
    });
    *address = gateway->socket->Local();
    *out = gateway;
    ok = address->valid();
  });
  return ok;
}

struct PmpState {
  std::shared_ptr<Socket>* socket = nullptr;
  uvpp_test::Cell<int>* map_status = nullptr;
  uvpp_test::Cell<int>* unmap_status = nullptr;
  uvpp_test::Cell<std::uint16_t>* internal_port = nullptr;
  uvpp_test::Cell<std::uint16_t>* external_port = nullptr;
  uvpp_test::Cell<std::uint32_t>* lifetime = nullptr;
  uvpp_test::Cell<std::uint32_t>* unmap_lifetime = nullptr;
  uvpp_test::Cell<int>* has_address = nullptr;
  uvpp_test::Text* address = nullptr;
};

Task<void> PmpScenario(PmpState* state) {
  Result<uvpp::nat::Mapping> first =
      co_await (*state->socket)->MapPort(uvpp::nat::Protocol::kUdp, 0, 3600, CancelToken{});
  if (first) {
    *state->internal_port = first->internal_port;
    *state->external_port = first->external_port;
    *state->lifetime = first->lifetime_seconds;
    *state->has_address = first->external_address.valid() ? 1 : 0;
    const std::string text = first->external_address.ToString();
    state->address->assign(text.data(), text.size());
    *state->map_status = 0;
  } else {
    *state->map_status = first.error();
  }
  Result<uvpp::nat::Mapping> second =
      co_await (*state->socket)->UnmapPort(uvpp::nat::Protocol::kUdp, CancelToken{});
  if (second) {
    *state->unmap_lifetime = second->lifetime_seconds;
    *state->unmap_status = 0;
  } else {
    *state->unmap_status = second.error();
  }
  co_return;
}

UVPP_TEST(p2p, pmp_mapping_from_the_socket_port) {
  LoopThread thread("p2p-pmp");
  thread.Start();
  std::shared_ptr<FakeGateway> gateway;
  Endpoint gateway_address;
  const bool started = StartFakeGateway(thread, &gateway, &gateway_address);
  CHECK_TRUE(started);
  if (!started) {
    thread.Stop();
    thread.Join();
    return;
  }

  std::shared_ptr<Socket> socket;
  thread.RunInLoopSync([&]() {
    Options options;
    options.gateway = gateway_address;  // explicit: a unit test has no routing table
    socket = MakeSocket(thread.loop(), options);
  });
  CHECK_TRUE(socket != nullptr);
  if (socket != nullptr) {
    uvpp_test::Cell<int> map_status;
    uvpp_test::Cell<int> unmap_status;
    uvpp_test::Cell<std::uint16_t> internal_port;
    uvpp_test::Cell<std::uint16_t> external_port;
    uvpp_test::Cell<std::uint32_t> lifetime;
    uvpp_test::Cell<std::uint32_t> unmap_lifetime;
    uvpp_test::Cell<int> has_address;
    uvpp_test::Text address;
    map_status = kPending;
    unmap_status = kPending;
    const std::uint16_t our_port = socket->port();
    PmpState state;
    state.socket = &socket;
    state.map_status = &map_status;
    state.unmap_status = &unmap_status;
    state.internal_port = &internal_port;
    state.external_port = &external_port;
    state.lifetime = &lifetime;
    state.unmap_lifetime = &unmap_lifetime;
    state.has_address = &has_address;
    state.address = &address;
    Spawn(thread, PmpScenario(&state));

    CHECK_TRUE(Finished(map_status));
    CHECK_TRUE(Finished(unmap_status));
    CHECK_EQ(map_status.get(), 0);
    if (map_status.get() == 0) {
      // The gateway was asked to map the socket's own port - the whole reason the NAT-PMP
      // codec is public instead of being buried inside `nat::Pmp`.
      CHECK_EQ(internal_port.get(), our_port);
      CHECK_EQ(external_port.get(), std::uint16_t{40000});
      CHECK_EQ(lifetime.get(), std::uint32_t{3600});
      CHECK_EQ(gateway->internal_port.get(), our_port);
      // A mapping reply carries no address, so the implementation must have asked
      // separately - and the fake gateway answered 127.0.0.1.
      CHECK_EQ(has_address.get(), 1);
      CHECK_EQ(address, std::string("127.0.0.1:0"));
    }
    CHECK_EQ(unmap_status.get(), 0);
    if (unmap_status.get() == 0) {
      CHECK_EQ(unmap_lifetime.get(), std::uint32_t{0});
    }
    thread.RunInLoopSync([&]() {
      CHECK_TRUE(socket->stats().nat >= 2);
      socket.reset();
    });
  }
  thread.RunInLoopSync([&]() { gateway.reset(); });
  thread.Stop();
  thread.Join();
}

// --- demux hygiene -----------------------------------------------------------

UVPP_TEST(p2p, unknown_datagrams_are_counted_not_swallowed) {
  LoopThread thread("p2p-demux");
  thread.Start();
  std::shared_ptr<Socket> socket;
  std::shared_ptr<Udp> sender;
  thread.RunInLoopSync([&]() {
    socket = MakeSocket(thread.loop());
    int error = 0;
    sender = Udp::Create(thread.loop(), &error);
    CHECK_TRUE(sender != nullptr);
    if (sender != nullptr) {
      CHECK_GE(sender->Bind(Endpoint::LoopbackIpv4(0), 0), 0);
    }
  });
  CHECK_TRUE(socket != nullptr);
  CHECK_TRUE(sender != nullptr);
  if (socket == nullptr || sender == nullptr) {
    thread.Stop();
    thread.Join();
    return;
  }

  thread.RunInLoopSync([&]() {
    // Four bytes: too short for KCP, no STUN cookie, not from a gateway. It must land in
    // `unknown` - a demux that silently drops makes port scans invisible in production.
    (void)sender->SendTo(socket->local_endpoint(), "abcd");
  });

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return socket->stats().unknown > 0; }, 2s));
  thread.RunInLoopSync([&]() {
    CHECK_TRUE(socket->stats().datagrams >= 1);
    CHECK_TRUE(socket->stats().stun == 0);
    CHECK_TRUE(socket->stats().kcp == 0);
    socket.reset();
    sender.reset();
  });
  thread.Stop();
  thread.Join();
}


UVPP_TEST(p2p, unknown_flood_is_rate_limited_without_touching_legal_traffic) {
  uvpp::LoopThread thread("uvpp.p2p.unknown-flood");
  CHECK_EQ(thread.Start(), 0);
  uvpp::p2p::Options options;
  options.bind = Endpoint::LoopbackIpv4(0);
  options.unknown_rate_per_second = 50.0;
  options.unknown_burst = 5.0;
  std::shared_ptr<uvpp::p2p::Socket> socket;
  std::shared_ptr<uvpp::Udp> sender;
  thread.RunInLoopSync([&]() {
    auto created = uvpp::p2p::Socket::Create(thread.loop(), options);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) {
      socket = *created;
    }
    int error = 0;
    sender = uvpp::Udp::Create(thread.loop(), &error);
    if (sender != nullptr) {
      CHECK_GE(sender->Bind(Endpoint::LoopbackIpv4(0), 0), 0);
    }
  });
  CHECK_TRUE(socket != nullptr && sender != nullptr);
  if (socket == nullptr || sender == nullptr) {
    thread.Stop();
    thread.Join();
    return;
  }
  thread.RunInLoopSync([&]() {
    for (int i = 0; i < 100; ++i) {
      (void)sender->SendTo(socket->local_endpoint(), "abcd");
    }
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return socket->stats().unknown >= 100; }, 3s));
  auto stats = socket->stats();
  CHECK_TRUE(stats.unknown_rate_limited > 0);
  CHECK_TRUE(stats.unknown_rate_limited < stats.unknown);
  CHECK_TRUE(stats.unknown_rate_limited >= 90);
  thread.RunInLoopSync([&]() {
    socket.reset();
    sender.reset();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(p2p, cookie_guard_amplification_threshold_rotation) {
  // CookieGuard issues HMAC-style SHA-256 cookies; without OpenSSL SHA-256 is
  // unavailable, so the observable contract is an empty cookie and no verify.
  if (!uvpp::hash::Available(uvpp::hash::Algorithm::kSha256)) return;
  uvpp::p2p::CookieGuardOptions options;
  options.secret = "unit-test-secret";
  options.window_nanos = 1000;
  options.previous_windows = 1;
  options.large_response_threshold = 512;
  options.amplification_factor = 3;
  auto created = uvpp::p2p::CookieGuard::Create(options);
  CHECK_TRUE(static_cast<bool>(created));
  if (!created) {
    return;
  }
  auto& guard = *created;
  CHECK_FALSE(guard.RequiresProbe(100, 300));
  CHECK_FALSE(guard.RequiresProbe(100, 512));
  CHECK_TRUE(guard.RequiresProbe(100, 600));
  CHECK_FALSE(guard.RequiresProbe(400, 600));
  const Endpoint peer = Endpoint::LoopbackIpv4(4000);
  const Endpoint other = Endpoint::LoopbackIpv4(4001);
  const std::string cookie = guard.Issue(peer, 100);
  CHECK_EQ(cookie.size(), uvpp::p2p::CookieGuard::kCookieBytes);
  CHECK_TRUE(guard.Verify(peer, cookie, 100));
  CHECK_TRUE(guard.Verify(peer, cookie, 1100));
  CHECK_FALSE(guard.Verify(peer, cookie, 2100));
  CHECK_FALSE(guard.Verify(peer, cookie, 3100));
  CHECK_FALSE(guard.Verify(other, cookie, 100));
  CHECK_FALSE(guard.Verify(peer, "short", 100));
  CHECK_EQ(guard.stats().issued, std::uint64_t{1});
  CHECK_EQ(guard.stats().verified, std::uint64_t{2});
  CHECK_EQ(guard.stats().rejected, std::uint64_t{4});
}

}  // namespace

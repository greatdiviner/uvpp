// v4.11: optional multi-socket group (control + dedicated data/aux sockets)
// for high-isolation / multi-NIC PCDN-P2P deployments.
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/p2p/p2p_socket_group.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;
using namespace uvpp;
using namespace uvpp::p2p;

namespace {

using uvpp_test::Cell;

std::span<const std::uint8_t> Bytes(const std::string& s) {
  return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                       s.size());
}

P2pSocketSpec MakeSpec(std::string name, UdpSocketRole role) {
  P2pSocketSpec spec;
  spec.name = std::move(name);
  spec.role = role;
  spec.options.bind_address = Endpoint::LoopbackIpv4(0);
  spec.options.global_rate_per_second = 0.0;   // keep local loopback tests deterministic
  spec.options.per_source_rate_per_second = 0.0;
  return spec;
}

}  // namespace

UVPP_TEST(p2p_v411, multi_socket_group_defaults_and_validation) {
  if constexpr (!kP2pMultiSocketEnabled) {
    CHECK(true);
    return;
  }
  LoopThread thread("uvpp.p2p.v411.defaults");
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<P2pSocketGroup> group;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = P2pSocketGroup::Create(thread.loop());
    CHECK(created.has_value());
    group = *created;
    CHECK_EQ(group->socket_count(), 1u);
    CHECK(group->closed() == false);
    CHECK(group->Control() != nullptr);
    CHECK_EQ(group->role_count(UdpSocketRole::kControl), 1u);
    CHECK_EQ(group->role_count(UdpSocketRole::kData), 0u);
    CHECK(group->SocketFor(UdpSocketRole::kData) == nullptr);
    CHECK(group->Find("control") == group->Control());
    CHECK(group->Find("missing") == nullptr);
    CHECK(group->Control()->bound());
    CHECK(group->Control()->port() != 0);

    P2pSocketGroupOptions bad;
    bad.max_sockets = 0;
    CHECK_EQ(P2pSocketGroup::Create(thread.loop(), bad).error(), UV_EINVAL);
    bad.max_sockets = kP2pSocketGroupHardMaxSockets + 1;
    CHECK_EQ(P2pSocketGroup::Create(thread.loop(), bad).error(), UV_EINVAL);

    // Explicit lists must contain exactly one control socket.
    P2pSocketGroupOptions no_control;
    no_control.sockets.push_back(MakeSpec("data", UdpSocketRole::kData));
    CHECK_EQ(P2pSocketGroup::Create(thread.loop(), no_control).error(), UV_EINVAL);
    P2pSocketGroupOptions two_controls;
    two_controls.sockets.push_back(MakeSpec("c1", UdpSocketRole::kControl));
    two_controls.sockets.push_back(MakeSpec("c2", UdpSocketRole::kControl));
    CHECK_EQ(P2pSocketGroup::Create(thread.loop(), two_controls).error(), UV_EINVAL);
    P2pSocketGroupOptions too_many;
    too_many.max_sockets = 2;
    too_many.sockets.push_back(MakeSpec("control", UdpSocketRole::kControl));
    too_many.sockets.push_back(MakeSpec("d1", UdpSocketRole::kData));
    too_many.sockets.push_back(MakeSpec("d2", UdpSocketRole::kData));
    CHECK_EQ(P2pSocketGroup::Create(thread.loop(), too_many).error(), UV_ENOSPC);
    CHECK_EQ(P2pSocketGroup::Create(nullptr).error(), UV_EINVAL);

    group->Close();
    CHECK(group->closed());
    group->Close();  // idempotent
    CHECK_EQ(group->socket_count(), 0u);
    CHECK_EQ(group->stats().socket_count, 0u);
    CHECK_EQ(group->AddSocket(MakeSpec("late", UdpSocketRole::kData)).error(), UV_EBUSY);
  }));
  CHECK_TRUE(group != nullptr);
}

UVPP_TEST(p2p_v411, multi_socket_group_add_remove_collision_and_callbacks) {
  if constexpr (!kP2pMultiSocketEnabled) {
    CHECK(true);
    return;
  }
  LoopThread thread("uvpp.p2p.v411.add");
  CHECK_EQ(thread.Start(), 0);

  std::vector<std::string> selected_names;
  std::vector<UdpSocketRole> selected_roles;
  std::vector<std::uint16_t> selected_ports;
  int per_socket_calls = 0;
  std::shared_ptr<UdpMainSocket> data_socket;
  std::shared_ptr<P2pSocketGroup> group;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    P2pSocketGroupOptions options;
    options.sockets.push_back(MakeSpec("control", UdpSocketRole::kControl));
    options.on_port_selected = [&](std::string_view name, UdpSocketRole role,
                                   std::uint16_t port) {
      selected_names.emplace_back(name);
      selected_roles.push_back(role);
      selected_ports.push_back(port);
    };
    auto created = P2pSocketGroup::Create(thread.loop(), std::move(options));
    CHECK(created.has_value());
    group = *created;
    CHECK_EQ(group->socket_count(), 1u);
    CHECK_EQ(selected_names.size(), 1u);
    CHECK_EQ(selected_names[0], std::string("control"));
    CHECK(selected_roles[0] == UdpSocketRole::kControl);
    CHECK_EQ(selected_ports[0], group->Control()->port());

    // Dynamic dedicated data socket + generated names.
    auto data_spec = MakeSpec("data", UdpSocketRole::kData);
    data_spec.options.on_port_selected = [&](std::uint16_t) { ++per_socket_calls; };
    auto data_added = group->AddSocket(std::move(data_spec));
    CHECK(data_added.has_value());
    auto data = *data_added;
    data_socket = data;
    CHECK(data->bound());
    CHECK_EQ(group->socket_count(), 2u);
    CHECK_EQ(group->role_count(UdpSocketRole::kData), 1u);
    CHECK(group->Find("data") == data);
    CHECK(group->Control()->port() != data->port());
    CHECK_EQ(per_socket_calls, 1);
    CHECK_EQ(selected_names.size(), 2u);
    CHECK_EQ(selected_names[1], std::string("data"));
    CHECK(selected_roles[1] == UdpSocketRole::kData);
    CHECK_EQ(selected_ports[1], data->port());

    auto unnamed = group->AddSocket(MakeSpec("", UdpSocketRole::kData));
    CHECK(unnamed.has_value());
    CHECK(group->Find("data-1") == *unnamed);
    CHECK_EQ(group->socket_count(), 3u);
    auto unnamed2 = group->AddSocket(MakeSpec("", UdpSocketRole::kData));
    CHECK(unnamed2.has_value());
    CHECK(group->Find("data-2") == *unnamed2);

    // Duplicate names, extra control sockets and unknown removals fail closed.
    CHECK_EQ(group->AddSocket(MakeSpec("data", UdpSocketRole::kData)).error(), UV_EEXIST);
    CHECK_EQ(group->AddSocket(MakeSpec("control-2", UdpSocketRole::kControl)).error(),
             UV_EINVAL);
    CHECK_EQ(group->RemoveSocket("control").error(), UV_EBUSY);
    CHECK_EQ(group->RemoveSocket("missing").error(), UV_ENOENT);

    // A second socket trying to reuse the control socket's loopback endpoint
    // must fail with UV_EADDRINUSE and must not fire port callbacks.
    const std::size_t before_callbacks = selected_names.size();
    auto conflict = MakeSpec("conflict", UdpSocketRole::kData);
    conflict.options.bind_address = Endpoint::LoopbackIpv4(group->Control()->port());
    conflict.options.fallback_port_count = 0;
    CHECK_EQ(group->AddSocket(std::move(conflict)).error(), UV_EADDRINUSE);
    CHECK_EQ(selected_names.size(), before_callbacks);
    CHECK_EQ(group->socket_count(), 4u);

    // Removing a non-control socket closes and forgets it.
    CHECK(group->RemoveSocket("data-2").has_value());
    CHECK(group->Find("data-2") == nullptr);
    CHECK_EQ(group->socket_count(), 3u);

    // A group at max_sockets rejects further additions.
    P2pSocketGroupOptions small;
    small.max_sockets = 2;
    small.sockets.push_back(MakeSpec("control", UdpSocketRole::kControl));
    small.sockets.push_back(MakeSpec("data", UdpSocketRole::kData));
    auto full = P2pSocketGroup::Create(thread.loop(), std::move(small));
    CHECK(full.has_value());
    CHECK((*full)->socket_count() == 2u);
    CHECK_EQ((*full)->AddSocket(MakeSpec("extra", UdpSocketRole::kAux)).error(), UV_ENOSPC);
    (*full)->Close();

  }));
  // The dedicated data socket can be handed directly to the KCP data plane
  // while the control socket remains untouched.
  const bool drained = thread.RunInLoopSync([&]() {
#if defined(UVPP_HAS_P2P_KCP) && UVPP_HAS_P2P_KCP
    auto hub = P2pKcpHub::Create(thread.loop(), data_socket);
    CHECK(hub.has_value());
    CHECK((*hub)->loop() == thread.loop());
#endif
    group->Close();
    CHECK(!data_socket->bound());
  });
  CHECK_TRUE(drained);
}

UVPP_TEST(p2p_v411, multi_socket_group_sinks_send_isolation_and_stats) {
  if constexpr (!kP2pMultiSocketEnabled) {
    CHECK(true);
    return;
  }
  LoopThread thread("uvpp.p2p.v411.io");
  CHECK_EQ(thread.Start(), 0);

  std::atomic<int> data_rx{0};
  std::atomic<int> control_rx{0};
  std::string data_payload;
  std::shared_ptr<P2pSocketGroup> group;
  std::shared_ptr<UdpMainSocket> peer;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    P2pSocketGroupOptions options;
    options.sockets.push_back(MakeSpec("control", UdpSocketRole::kControl));
    options.sockets.push_back(MakeSpec("data", UdpSocketRole::kData));
    auto created = P2pSocketGroup::Create(thread.loop(), std::move(options));
    CHECK(created.has_value());
    group = *created;
    UdpMainSocketOptions peer_options;
    peer_options.bind_address = Endpoint::LoopbackIpv4(0);
    auto peer_created = UdpMainSocket::Create(thread.loop(), std::move(peer_options));
    CHECK(peer_created.has_value());
    peer = *peer_created;

    CHECK(group->SetSink("missing", UvnpMsgType::kKcpPayload,
                         [](const Endpoint&, std::span<const std::uint8_t>) {}).error() ==
          UV_ENOENT);
    CHECK_EQ(group->SetSink("data", UvnpMsgType::kKcpPayload,
                            [&](const Endpoint&, std::span<const std::uint8_t> packet) {
                              if (packet.size() > kUvnpHeaderBytes) {
                                data_payload.assign(
                                    reinterpret_cast<const char*>(packet.data() +
                                                                  kUvnpHeaderBytes),
                                    packet.size() - kUvnpHeaderBytes);
                              }
                              data_rx.fetch_add(1);
                            })
                 .error(),
             0);
    CHECK(group->SetSink("control", UvnpMsgType::kKcpPayload,
                         [&](const Endpoint&, std::span<const std::uint8_t>) {
                           control_rx.fetch_add(1);
                         })
              .has_value());
    CHECK(group->SetStunSink("control", [](const Endpoint&, std::span<const std::uint8_t>) {})
              .has_value());
    CHECK(group->SetSignalingSink("data", [](const Endpoint&, std::span<const std::uint8_t>) {})
              .has_value());
    CHECK_EQ(group->SetSignalingSink("missing",
                                     [](const Endpoint&, std::span<const std::uint8_t>) {})
                 .error(),
             UV_ENOENT);

    CHECK_EQ(group->SendRaw("missing", peer->local_endpoint(), "x"), UV_ENOENT);
    CHECK_EQ(group->SendPrivate("missing", peer->local_endpoint(), UvnpMsgType::kKcpPayload,
                                1, 0, {}),
             UV_ENOENT);
    CHECK_EQ(group->SendPacket("missing", peer->local_endpoint(), "x"), UV_ENOENT);
  }));

  // Send a private KCP packet to the dedicated data socket only.
  const std::string body = "v411-dedicated-data";
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(group->SendPrivate("data", group->Find("data")->local_endpoint(),
                                UvnpMsgType::kKcpPayload, 0x1111ull, 0, Bytes(body)),
             0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return data_rx.load() >= 1; }, 5s));
  CHECK_EQ(data_rx.load(), 1);
  CHECK_EQ(control_rx.load(), 0);
  CHECK_EQ(data_payload, body);

  // Sending the same packet through the control socket reaches only control.
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    CHECK_EQ(group->SendPrivate("control", group->Find("control")->local_endpoint(),
                                UvnpMsgType::kKcpPayload, 0x1112ull, 0, Bytes(body)),
             0);
  }));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return control_rx.load() >= 1; }, 5s));
  CHECK_EQ(control_rx.load(), 1);
  CHECK_EQ(data_rx.load(), 1);

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto stats = group->stats();
    CHECK_EQ(stats.socket_count, 2u);
    CHECK_EQ(stats.sockets.size(), 2u);
    CHECK_EQ(stats.sockets[0].name, std::string("control"));
    CHECK_EQ(stats.sockets[1].name, std::string("data"));
    CHECK(stats.sockets[1].role == UdpSocketRole::kData);
    CHECK(stats.total.datagrams >= 2u);
    CHECK(stats.total.kcp >= 2u);
    CHECK_EQ(stats.total.send_calls,
             stats.sockets[0].stats.send_calls + stats.sockets[1].stats.send_calls);
    CHECK_EQ(stats.total.datagrams,
             stats.sockets[0].stats.datagrams + stats.sockets[1].stats.datagrams);
    group->Close();
    peer->Close();
  }));
  uvpp_test::WaitFor([&]() { return thread.RunInLoopSync([&]() { return !peer->bound(); }); },
                     5s);
}

UVPP_TEST(p2p_v411, multi_socket_group_disabled_feature_is_fail_closed) {
  // In builds without UVPP_P2P_MULTI_SOCKET the public guarded surface is
  // intentionally absent; this test only pins the compile-time default flag
  // value so a future flip to ON is an explicit decision in CMake/CHANGELOG.
#if defined(UVPP_HAS_P2P_MULTI_SOCKET) && UVPP_HAS_P2P_MULTI_SOCKET
  CHECK(kP2pMultiSocketEnabled);
#else
  CHECK(!kP2pMultiSocketEnabled);
#endif
}

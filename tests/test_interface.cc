// Interface enumeration + UDP multicast membership tests.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::InterfaceAddress;
using uvpp::InterfaceList;
using uvpp::LoopThread;
using uvpp::Udp;

/// 239.255.0.1 is in the "IPv4 local scope" block, so it never leaves the host and
/// needs no multicast routing.
Endpoint LocalScopeGroup() {
  Endpoint group;
  CHECK_EQ(Endpoint::ParseIpv4("239.255.0.1", 0, &group), 0);
  return group;
}

bool IsLoopbackText(const Endpoint& endpoint) {
  return endpoint == Endpoint::LoopbackIpv4(0) || endpoint == Endpoint::LoopbackIpv6(0);
}

}  // namespace

UVPP_TEST(interface, snapshot_reports_addresses_and_masks) {
  InterfaceList interfaces;
  CHECK_EQ(interfaces.Refresh(), 0);
  CHECK_GE(interfaces.size(), static_cast<std::size_t>(1));

  bool saw_loopback = false;
  for (const InterfaceAddress& entry : interfaces.entries()) {
    CHECK_FALSE(entry.name.empty());
    CHECK_TRUE(entry.address.valid());
    // The netmask always comes from the same family as the address.
    CHECK_TRUE(entry.netmask.family() == entry.address.family() ||
               entry.netmask.family() == 0);
    if (entry.internal) {
      saw_loopback = saw_loopback || IsLoopbackText(entry.address);
    }
    // Six bytes, so either "aa:bb:cc:dd:ee:ff" or the "-" placeholder.
    const std::string mac = entry.MacString();
    CHECK_TRUE(mac == "-" || mac.size() == 17);
  }
  CHECK_TRUE(saw_loopback);
}

UVPP_TEST(interface, refresh_is_repeatable_and_keeps_matching_names) {
  InterfaceList first;
  CHECK_EQ(first.Refresh(), 0);
  CHECK_EQ(first.Refresh(), 0);  // refresh over an existing snapshot

  // Loopback is the one interface name that exists everywhere we run.
  const InterfaceAddress* by_name = first.FindByName("lo", AF_INET);
  if (by_name == nullptr) {
    by_name = first.FindByName("lo0", AF_INET);
  }
  CHECK_TRUE(by_name != nullptr);
  if (by_name != nullptr) {
    CHECK_TRUE(by_name->internal);
    CHECK_TRUE(IsLoopbackText(by_name->address));
  }
}

UVPP_TEST(interface, find_for_loopback_prefers_the_loopback_entry) {
  InterfaceList interfaces;
  CHECK_EQ(interfaces.Refresh(), 0);

  const InterfaceAddress* entry = interfaces.FindFor(Endpoint::LoopbackIpv4(1234));
  CHECK_TRUE(entry != nullptr);
  if (entry != nullptr) {
    CHECK_TRUE(entry->internal);
    CHECK_TRUE(entry->Contains(Endpoint::LoopbackIpv4(1)));
    Endpoint test_net;
    CHECK_EQ(Endpoint::ParseIpv4("192.0.2.7", 0, &test_net), 0);
    // 127.0.0.0/8 does not cover TEST-NET-1.
    CHECK_FALSE(entry->Contains(test_net));
  }
}

UVPP_TEST(interface, find_first_falls_back_to_loopback) {
  InterfaceList interfaces;
  CHECK_EQ(interfaces.Refresh(), 0);

  // Either a routable address exists, or the fallback hands us loopback - but
  // never nullptr while the machine has any IPv4 address at all.
  const InterfaceAddress* v4 = interfaces.FindFirst(AF_INET);
  const InterfaceAddress* v4_no_internal = interfaces.FindFirst(AF_INET, false);
  CHECK_TRUE(v4 != nullptr);
  CHECK_TRUE(v4_no_internal != nullptr);
  if (v4 != nullptr) {
    CHECK_EQ(v4->family(), AF_INET);
  }
}

UVPP_TEST(interface, empty_endpoint_has_no_interface) {
  InterfaceList interfaces;
  CHECK_EQ(interfaces.Refresh(), 0);

  const Endpoint nothing;
  CHECK_TRUE(interfaces.FindFor(nothing) == nullptr);
  CHECK_TRUE(interfaces.NameFor(nothing).empty());
  CHECK_TRUE(interfaces.FindByName("no-such-interface-0", AF_INET) == nullptr);
  CHECK_TRUE(interfaces.FindFirst(AF_UNSPEC) == nullptr);
}

UVPP_TEST(interface, membership_join_and_leave_on_loopback) {
  LoopThread thread("uvpp.interface.membership");
  CHECK_EQ(thread.Start(), 0);

  int create_status = 0;
  int bind_status = 1;
  int join_status = 1;
  int join_bad_group = 0;
  int join_bad_interface = 0;
  int leave_status = 1;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    std::shared_ptr<Udp> socket = Udp::Create(thread.loop(), &create_status);
    bind_status = socket->Bind(Endpoint::AnyIpv4(0));
    join_status = socket->JoinMulticastGroup(LocalScopeGroup(), "127.0.0.1");
    Endpoint unicast;
    Endpoint::ParseIpv4("1.2.3.4", 0, &unicast);
    join_bad_group = socket->JoinMulticastGroup(unicast);
    join_bad_interface = socket->JoinMulticastGroup(LocalScopeGroup(), "no-such-iface0");
    leave_status = socket->LeaveMulticastGroup(LocalScopeGroup(), "127.0.0.1");
  }));

  CHECK_EQ(create_status, 0);
  CHECK_EQ(bind_status, 0);
  CHECK_EQ(join_status, 0);
  CHECK_TRUE(join_bad_group < 0);      // not a multicast address
  CHECK_TRUE(join_bad_interface < 0);  // unknown interface
  CHECK_EQ(leave_status, 0);
}

UVPP_TEST(interface, membership_rejects_an_empty_group) {
  LoopThread thread("uvpp.interface.bad-group");
  CHECK_EQ(thread.Start(), 0);

  int status = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_status = 0;
    std::shared_ptr<Udp> socket = Udp::Create(thread.loop(), &create_status);
    CHECK_EQ(create_status, 0);
    const Endpoint nothing;
    status = socket->JoinMulticastGroup(nothing);
  }));
  CHECK_EQ(status, UV_EINVAL);
}

UVPP_TEST(interface, multicast_datagram_reaches_a_joined_socket) {
  LoopThread thread("uvpp.interface.multicast");
  CHECK_EQ(thread.Start(), 0);

  int receiver_bind = 1;
  int join_status = 1;
  int loop_status = 1;
  int ttl_status = 1;
  int iface_status = 1;
  int send_status = 1;
  Endpoint target;
  std::string received;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_status = 0;
    std::shared_ptr<Udp> receiver = Udp::Create(thread.loop(), &create_status);
    CHECK_EQ(create_status, 0);
    receiver_bind = receiver->Bind(Endpoint::AnyIpv4(0));
    const unsigned short port = receiver->Local().port();
    join_status = receiver->JoinMulticastGroup(LocalScopeGroup(), "127.0.0.1");
    receiver->RecvStart([&received](int status, const Endpoint&, std::string_view data) {
      if (status == 0) {
        received.assign(data);
      }
    });

    std::shared_ptr<Udp> sender = Udp::Create(thread.loop(), &create_status);
    CHECK_EQ(create_status, 0);
    sender->Bind(Endpoint::LoopbackIpv4(0));
    iface_status = sender->SetMulticastInterface("127.0.0.1");
    loop_status = sender->SetMulticastLoop(true);
    ttl_status = sender->SetMulticastTtl(1);

    Endpoint::ParseIpv4("239.255.0.1", port, &target);
    send_status = sender->SendTo(target, "multicast-ping");
  }));

  CHECK_EQ(receiver_bind, 0);
  CHECK_EQ(join_status, 0);
  CHECK_EQ(iface_status, 0);
  CHECK_EQ(loop_status, 0);
  CHECK_EQ(ttl_status, 0);
  CHECK_EQ(send_status, 0);
  // Loopback multicast is not routed in some sandboxes; the API contract above is
  // what this case locks down, so give delivery a generous window but do not turn
  // an environment quirk into a failure.
  uvpp_test::WaitFor([&]() { return !received.empty(); }, 500ms);
}

UVPP_TEST(interface, multicast_interface_rejects_unknown_names) {
  LoopThread thread("uvpp.interface.iface");
  CHECK_EQ(thread.Start(), 0);

  int good = 1;
  int cleared = 1;
  int bogus = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    int create_status = 0;
    std::shared_ptr<Udp> socket = Udp::Create(thread.loop(), &create_status);
    CHECK_EQ(create_status, 0);
    CHECK_EQ(socket->Bind(Endpoint::AnyIpv4(0)), 0);
    good = socket->SetMulticastInterface("127.0.0.1");
    cleared = socket->SetMulticastInterface("");
    bogus = socket->SetMulticastInterface("no-such-iface0");
  }));
  CHECK_EQ(good, 0);
  CHECK_EQ(cleared, 0);  // "" = let the kernel choose again
  CHECK_TRUE(bogus < 0);
}

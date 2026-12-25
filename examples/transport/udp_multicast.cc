// Multicast: a receiver that joins a group and a sender that publishes to it.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>

int main() {
  using namespace std::chrono_literals;
  using uvpp::Endpoint;
  using uvpp::InterfaceList;
  using uvpp::Udp;

  // 239.255.0.1 is in the "IPv4 local scope" block: the kernel never routes it off
  // the host, so an example can run on a machine with no multicast routing.
  Endpoint group;
  if (Endpoint::ParseIpv4("239.255.0.1", 0, &group) != 0) {
    std::printf("bad group address\n");
    return 1;
  }

  // Which interface should carry the traffic? Loopback keeps the demo hermetic;
  // a real deployment would ask for the NIC that faces its peers.
  InterfaceList interfaces;
  const int refresh = interfaces.Refresh();
  std::printf("interfaces: %d (%zu addresses)\n", refresh, interfaces.size());
  for (const auto& entry : interfaces.entries()) {
    std::printf("  %-10s %-24s internal=%d mac=%s\n", entry.name.c_str(),
                entry.address.ToString().c_str(), entry.internal ? 1 : 0,
                entry.MacString().c_str());
  }
  const char* interface_address = "127.0.0.1";

  uvpp::LoopThread thread("uvpp.example.multicast");
  int rc = thread.Start();
  if (rc < 0) {
    std::printf("LoopThread::Start failed: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }

  std::shared_ptr<Udp> receiver;
  std::shared_ptr<Udp> sender;
  std::string received;
  int status = 0;
  int port = 0;

  thread.RunInLoopSync([&]() {
    receiver = Udp::Create(thread.loop(), &status);
    if (!receiver) {
      return;
    }
    status = receiver->Bind(Endpoint::AnyIpv4(0));  // any port, any IPv4 address
    if (status != 0) {
      return;
    }
    port = receiver->Local().port();
    status = receiver->JoinMulticastGroup(group, interface_address);
    if (status != 0) {
      std::printf("join failed: %s\n", uvpp::StrError(status).c_str());
      return;
    }
    std::printf("receiver joined %s on %s (port %d)\n", group.ToString().c_str(),
                interface_address, port);
    receiver->RecvStart([&received](int recv_status, const Endpoint& from,
                                    std::string_view data) {
      if (recv_status != 0) {
        return;
      }
      std::printf("receiver got %zu bytes from %s: %.*s\n", data.size(),
                  from.ToString().c_str(), static_cast<int>(data.size()), data.data());
      received.assign(data);
    });

    sender = Udp::Create(thread.loop(), &status);
    if (!sender) {
      return;
    }
    // Outgoing multicast needs its own knobs: which interface to leave from, and
    // whether to loop the packet back to this host (needed when sender and
    // receiver are the same machine, as here).
    sender->Bind(Endpoint::LoopbackIpv4(0));
    sender->SetMulticastInterface(interface_address);
    sender->SetMulticastLoop(true);
    sender->SetMulticastTtl(1);

    Endpoint target;
    Endpoint::ParseIpv4("239.255.0.1", static_cast<unsigned short>(port), &target);
    status = sender->SendTo(target, "hello multicast");
  });

  // Give the datagram a moment to come back through the loop.
  for (int i = 0; i < 100 && received.empty(); ++i) {
    std::this_thread::sleep_for(10ms);
  }

  thread.RunInLoopSync([&]() {
    if (receiver) {
      receiver->LeaveMulticastGroup(group, interface_address);
    }
  });
  thread.Stop();

  if (!received.empty()) {
    std::printf("OK: multicast round trip\n");
    return 0;
  }
  std::printf("no datagram received (multicast loopback filtered?)\n");
  return 1;
}

// uvpp - local IPv4/IPv6 capability and NAT label derivation.
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/ip_capability.h>

#include <uvpp/core/clock.h>
#include <uvpp/platform/interface.h>

#include <cstring>
#include <string>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace uvpp::p2p {
namespace {

void ReadBytes(const in6_addr& address, std::uint8_t out[16]) noexcept {
  std::memcpy(out, &address, 16);
}

int SocketProbe(int family) noexcept {
#if defined(_WIN32)
  WSADATA wsa{};
  const bool started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  const SOCKET fd = WSASocketW(family, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_OVERLAPPED);
  int rc = 0;
  if (fd == INVALID_SOCKET) {
    rc = -1;
  } else {
    closesocket(fd);
  }
  if (started) {
    WSACleanup();
  }
  return rc;
#else
  const int fd = ::socket(family, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) {
    return -1;
  }
  ::close(fd);
  return 0;
#endif
}

/// UDP connect performs a route lookup without sending a datagram.  TEST-NET
/// literals make it clear this is reachability probing, not traffic.
bool RouteProbe(int family) noexcept {
#if defined(_WIN32)
  WSADATA wsa{};
  const bool started = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  const SOCKET fd = ::socket(family, SOCK_DGRAM, IPPROTO_UDP);
  if (fd == INVALID_SOCKET) {
    if (started) {
      WSACleanup();
    }
    return false;
  }
#else
  const int fd = ::socket(family, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) {
    return false;
  }
#endif
  sockaddr_storage storage{};
  int length = 0;
  if (family == AF_INET) {
    sockaddr_in* v4 = reinterpret_cast<sockaddr_in*>(&storage);
    v4->sin_family = AF_INET;
    v4->sin_port = htons(9);
    // 192.0.2.1 (TEST-NET-1): no packet is emitted by connect(), just a route check.
    v4->sin_addr.s_addr = htonl(0xC0000201u);
    length = static_cast<int>(sizeof(sockaddr_in));
  } else if (family == AF_INET6) {
    sockaddr_in6* v6 = reinterpret_cast<sockaddr_in6*>(&storage);
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(9);
    // 2001:db8::1 (documentation prefix) for the same route-only check.
    const std::uint8_t bytes[16] = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
                                    0,    0,    0,    0,    0, 0, 0, 1};
    std::memcpy(&v6->sin6_addr, bytes, 16);
    length = static_cast<int>(sizeof(sockaddr_in6));
  } else {
#if defined(_WIN32)
    closesocket(fd);
    if (started) {
      WSACleanup();
    }
#else
    ::close(fd);
#endif
    return false;
  }
  const int rc = ::connect(fd, reinterpret_cast<const sockaddr*>(&storage), length);
#if defined(_WIN32)
  closesocket(fd);
  if (started) {
    WSACleanup();
  }
#else
  ::close(fd);
#endif
  return rc == 0;
}

bool SameIpAddress(const Endpoint& lhs, const Endpoint& rhs) noexcept {
  if (!lhs.valid() || !rhs.valid() || lhs.family() != rhs.family()) {
    return false;
  }
  if (lhs.family() == AF_INET) {
    const auto* a = reinterpret_cast<const sockaddr_in*>(lhs.raw());
    const auto* b = reinterpret_cast<const sockaddr_in*>(rhs.raw());
    return std::memcmp(&a->sin_addr, &b->sin_addr, sizeof(a->sin_addr)) == 0;
  }
  if (lhs.family() == AF_INET6) {
    const auto* a = reinterpret_cast<const sockaddr_in6*>(lhs.raw());
    const auto* b = reinterpret_cast<const sockaddr_in6*>(rhs.raw());
    return std::memcmp(&a->sin6_addr, &b->sin6_addr, sizeof(a->sin6_addr)) == 0;
  }
  return false;
}

int Rank(ipv6_address_class value) noexcept {
  switch (value) {
    case ipv6_address_class::kGlobalUnicast:
      return 8;
    case ipv6_address_class::kNat64:
      return 7;
    case ipv6_address_class::kUniqueLocal:
      return 6;
    case ipv6_address_class::kOther:
      return 5;
    case ipv6_address_class::kIpv4Mapped:
      return 4;
    case ipv6_address_class::kLinkLocal:
      return 3;
    case ipv6_address_class::kLoopback:
      return 2;
    case ipv6_address_class::kUnspecified:
      return 1;
    case ipv6_address_class::kNone:
      return 0;
    case ipv6_address_class::kMulticast:
      return 0;
  }
  return 0;
}

}  // namespace

const char* Name(ipv6_address_class value) noexcept {
  switch (value) {
    case ipv6_address_class::kNone:
      return "none";
    case ipv6_address_class::kUnspecified:
      return "unspecified";
    case ipv6_address_class::kLoopback:
      return "loopback";
    case ipv6_address_class::kLinkLocal:
      return "link_local";
    case ipv6_address_class::kUniqueLocal:
      return "ula";
    case ipv6_address_class::kNat64:
      return "nat64";
    case ipv6_address_class::kIpv4Mapped:
      return "ipv4_mapped";
    case ipv6_address_class::kMulticast:
      return "multicast";
    case ipv6_address_class::kGlobalUnicast:
      return "global";
    case ipv6_address_class::kOther:
      return "other";
  }
  return "none";
}

const char* Name(nat_label value) noexcept {
  switch (value) {
    case nat_label::kUnknown:
      return "unknown";
    case nat_label::kOpenInternet:
      return "open_internet";
    case nat_label::kFullCone:
      return "full_cone";
    case nat_label::kRestrictedCone:
      return "restricted_cone";
    case nat_label::kPortRestrictedCone:
      return "port_restricted_cone";
    case nat_label::kSymmetric:
      return "symmetric";
    case nat_label::kNat66:
      return "nat66";
    case nat_label::kUdpBlocked:
      return "udp_blocked";
  }
  return "unknown";
}

const char* Name(failure_attribution value) noexcept {
  switch (value) {
    case failure_attribution::kNone:
      return "none";
    case failure_attribution::kNoAddrV4:
      return "NO_ADDR_V4";
    case failure_attribution::kNoAddrV6:
      return "NO_ADDR_V6";
    case failure_attribution::kV6LinkLocalOnly:
      return "V6_LINK_LOCAL_ONLY";
    case failure_attribution::kV6Nat66:
      return "V6_NAT66";
    case failure_attribution::kStunUnreachable:
      return "STUN_UNREACHABLE";
    case failure_attribution::kProbeTimeout:
      return "PROBE_TIMEOUT";
    case failure_attribution::kSymmetricV4:
      return "SYMMETRIC_V4";
    case failure_attribution::kBothSymmetric:
      return "BOTH_SYMMETRIC";
    case failure_attribution::kProbeInconsistent:
      return "PROBE_INCONSISTENT";
  }
  return "none";
}

const char* Name(probe_mode value) noexcept {
  switch (value) {
    case probe_mode::kUnknown:
      return "unknown";
    case probe_mode::kRfc5780SingleNode:
      return "rfc5780";
    case probe_mode::kMultiNode:
      return "multi_node";
  }
  return "unknown";
}

ipv6_address_class ClassifyIpv6Address(const in6_addr& address) noexcept {
  std::uint8_t b[16];
  ReadBytes(address, b);
  bool all_zero = true;
  for (std::uint8_t value : b) {
    if (value != 0) {
      all_zero = false;
      break;
    }
  }
  if (all_zero) {
    return ipv6_address_class::kUnspecified;
  }
  // ::1
  bool loopback = true;
  for (int i = 0; i < 15; ++i) {
    if (b[i] != 0) {
      loopback = false;
      break;
    }
  }
  if (loopback && b[15] == 1) {
    return ipv6_address_class::kLoopback;
  }
  // ::ffff:0:0/96
  bool v4mapped = true;
  for (int i = 0; i < 10; ++i) {
    if (b[i] != 0) {
      v4mapped = false;
      break;
    }
  }
  if (v4mapped && b[10] == 0xff && b[11] == 0xff) {
    return ipv6_address_class::kIpv4Mapped;
  }
  if (b[0] == 0xff) {
    return ipv6_address_class::kMulticast;
  }
  // fe80::/10
  if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) {
    return ipv6_address_class::kLinkLocal;
  }
  // fc00::/7
  if ((b[0] & 0xfe) == 0xfc) {
    return ipv6_address_class::kUniqueLocal;
  }
  // 64:ff9b::/96 and local-use 64:ff9b:1::/48
  const std::uint8_t nat64_head[4] = {0x00, 0x64, 0xff, 0x9b};
  if (std::memcmp(b, nat64_head, 4) == 0 && b[4] == 0 && b[5] == 0) {
    return ipv6_address_class::kNat64;
  }
  // 2001:db8::/32 documentation, 2001::/32 Teredo, 2002::/16 6to4 are not
  // advertised as plain global unicast by this classifier.
  if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8) {
    return ipv6_address_class::kOther;
  }
  if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x00) {
    return ipv6_address_class::kOther;
  }
  if (b[0] == 0x20 && b[1] == 0x02) {
    return ipv6_address_class::kOther;
  }
  // 2000::/3 global unicast.
  if ((b[0] & 0xe0) == 0x20) {
    return ipv6_address_class::kGlobalUnicast;
  }
  return ipv6_address_class::kOther;
}

ipv6_address_class ClassifyIpv6Address(const Endpoint& address) noexcept {
  if (!address.valid() || address.family() != AF_INET6) {
    return ipv6_address_class::kNone;
  }
  const auto* v6 = reinterpret_cast<const sockaddr_in6*>(address.raw());
  return ClassifyIpv6Address(v6->sin6_addr);
}

ipv6_address_class ClassifyIpv6Address(std::string_view address) noexcept {
  if (address.empty()) {
    return ipv6_address_class::kNone;
  }
  std::string text(address);
  if (text.size() >= 2 && text.front() == '[' && text.back() == ']') {
    text = text.substr(1, text.size() - 2);
  }
  Endpoint parsed;
  if (Endpoint::ParseIpv6(text.c_str(), 0, &parsed) != 0) {
    return ipv6_address_class::kNone;
  }
  return ClassifyIpv6Address(parsed);
}

nat_label DeriveNatLabel(stun::Mapping mapping, stun::Filtering filtering,
                         bool mapped_equals_local, bool ipv6, bool ipv6_global,
                         bool udp_blocked) {
  if (udp_blocked) {
    return nat_label::kUdpBlocked;
  }
  if (mapping == stun::Mapping::kUnknown || filtering == stun::Filtering::kUnknown) {
    // Mapping alone can still identify symmetric NAT; filtering is only needed
    // to split endpoint-independent mappings into cone types.
    if (mapping == stun::Mapping::kAddressDependent ||
        mapping == stun::Mapping::kAddressAndPortDependent) {
      return nat_label::kSymmetric;
    }
    return nat_label::kUnknown;
  }
  const bool endpoint_independent_mapping =
      mapping == stun::Mapping::kEndpointIndependent;
  if (!endpoint_independent_mapping) {
    return nat_label::kSymmetric;
  }
  switch (filtering) {
    case stun::Filtering::kEndpointIndependent:
      if (ipv6 && !ipv6_global) {
        return nat_label::kNat66;
      }
      return mapped_equals_local ? nat_label::kOpenInternet : nat_label::kFullCone;
    case stun::Filtering::kAddressDependent:
      return nat_label::kRestrictedCone;
    case stun::Filtering::kAddressAndPortDependent:
      return nat_label::kPortRestrictedCone;
    case stun::Filtering::kUnknown:
      return nat_label::kUnknown;
  }
  return nat_label::kUnknown;
}

local_ip_capability ProbeLocalIpCapability() {
  local_ip_capability report;
  report.v4_socket_ok = SocketProbe(AF_INET) == 0;
  report.v6_socket_ok = SocketProbe(AF_INET6) == 0;
  report.v4_route_ok = report.v4_socket_ok && RouteProbe(AF_INET);
  report.v6_route_ok = report.v6_socket_ok && RouteProbe(AF_INET6);

  InterfaceList interfaces;
  if (interfaces.Refresh() == 0) {
    for (const InterfaceAddress& entry : interfaces.entries()) {
      if (entry.family() == AF_INET) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(entry.address.raw());
        if (!entry.internal && v4->sin_addr.s_addr != htonl(0x7f000001u) &&
            v4->sin_addr.s_addr != 0) {
          report.has_v4_non_loopback = true;
        }
      } else if (entry.family() == AF_INET6) {
        const ipv6_address_class cls = ClassifyIpv6Address(entry.address);
        if (cls == ipv6_address_class::kGlobalUnicast) {
          report.has_v6_global = true;
        } else if (cls == ipv6_address_class::kUniqueLocal) {
          report.has_v6_ula = true;
        } else if (cls == ipv6_address_class::kNat64) {
          report.nat64_environment = true;
        }
        if (!entry.internal && cls != ipv6_address_class::kLinkLocal &&
            cls != ipv6_address_class::kLoopback &&
            cls != ipv6_address_class::kUnspecified) {
          report.has_v6_non_loopback = true;
        }
        if (Rank(cls) > Rank(report.strongest_v6)) {
          report.strongest_v6 = cls;
        }
      }
    }
  }
  report.v6_only_network =
      report.v6_route_ok && !report.v4_route_ok && report.has_v6_non_loopback;
  report.sampled_at_ns = clock::uptime_ns().value_or(0);
  return report;
}

bool IsLocalInterfaceAddress(const Endpoint& address) {
  if (!address.valid()) {
    return false;
  }
  InterfaceList interfaces;
  if (interfaces.Refresh() != 0) {
    return false;
  }
  for (const InterfaceAddress& entry : interfaces.entries()) {
    if (SameIpAddress(entry.address, address)) {
      return true;
    }
  }
  return false;
}

}  // namespace uvpp::p2p

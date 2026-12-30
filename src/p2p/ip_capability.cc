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

int Rank(Ipv6AddressClass value) noexcept {
  switch (value) {
    case Ipv6AddressClass::kGlobalUnicast:
      return 8;
    case Ipv6AddressClass::kNat64:
      return 7;
    case Ipv6AddressClass::kUniqueLocal:
      return 6;
    case Ipv6AddressClass::kOther:
      return 5;
    case Ipv6AddressClass::kIpv4Mapped:
      return 4;
    case Ipv6AddressClass::kLinkLocal:
      return 3;
    case Ipv6AddressClass::kLoopback:
      return 2;
    case Ipv6AddressClass::kUnspecified:
      return 1;
    case Ipv6AddressClass::kNone:
      return 0;
    case Ipv6AddressClass::kMulticast:
      return 0;
  }
  return 0;
}

}  // namespace

const char* Name(Ipv6AddressClass value) noexcept {
  switch (value) {
    case Ipv6AddressClass::kNone:
      return "none";
    case Ipv6AddressClass::kUnspecified:
      return "unspecified";
    case Ipv6AddressClass::kLoopback:
      return "loopback";
    case Ipv6AddressClass::kLinkLocal:
      return "link_local";
    case Ipv6AddressClass::kUniqueLocal:
      return "ula";
    case Ipv6AddressClass::kNat64:
      return "nat64";
    case Ipv6AddressClass::kIpv4Mapped:
      return "ipv4_mapped";
    case Ipv6AddressClass::kMulticast:
      return "multicast";
    case Ipv6AddressClass::kGlobalUnicast:
      return "global";
    case Ipv6AddressClass::kOther:
      return "other";
  }
  return "none";
}

const char* Name(NatLabel value) noexcept {
  switch (value) {
    case NatLabel::kUnknown:
      return "unknown";
    case NatLabel::kOpenInternet:
      return "open_internet";
    case NatLabel::kFullCone:
      return "full_cone";
    case NatLabel::kRestrictedCone:
      return "restricted_cone";
    case NatLabel::kPortRestrictedCone:
      return "port_restricted_cone";
    case NatLabel::kSymmetric:
      return "symmetric";
    case NatLabel::kNat66:
      return "nat66";
    case NatLabel::kUdpBlocked:
      return "udp_blocked";
  }
  return "unknown";
}

const char* Name(FailureAttribution value) noexcept {
  switch (value) {
    case FailureAttribution::kNone:
      return "none";
    case FailureAttribution::kNoAddrV4:
      return "NO_ADDR_V4";
    case FailureAttribution::kNoAddrV6:
      return "NO_ADDR_V6";
    case FailureAttribution::kV6LinkLocalOnly:
      return "V6_LINK_LOCAL_ONLY";
    case FailureAttribution::kV6Nat66:
      return "V6_NAT66";
    case FailureAttribution::kStunUnreachable:
      return "STUN_UNREACHABLE";
    case FailureAttribution::kProbeTimeout:
      return "PROBE_TIMEOUT";
    case FailureAttribution::kSymmetricV4:
      return "SYMMETRIC_V4";
    case FailureAttribution::kBothSymmetric:
      return "BOTH_SYMMETRIC";
    case FailureAttribution::kProbeInconsistent:
      return "PROBE_INCONSISTENT";
  }
  return "none";
}

const char* Name(ProbeMode value) noexcept {
  switch (value) {
    case ProbeMode::kUnknown:
      return "unknown";
    case ProbeMode::kRfc5780SingleNode:
      return "rfc5780";
    case ProbeMode::kMultiNode:
      return "multi_node";
  }
  return "unknown";
}

Ipv6AddressClass ClassifyIpv6Address(const in6_addr& address) noexcept {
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
    return Ipv6AddressClass::kUnspecified;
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
    return Ipv6AddressClass::kLoopback;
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
    return Ipv6AddressClass::kIpv4Mapped;
  }
  if (b[0] == 0xff) {
    return Ipv6AddressClass::kMulticast;
  }
  // fe80::/10
  if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) {
    return Ipv6AddressClass::kLinkLocal;
  }
  // fc00::/7
  if ((b[0] & 0xfe) == 0xfc) {
    return Ipv6AddressClass::kUniqueLocal;
  }
  // 64:ff9b::/96 and local-use 64:ff9b:1::/48
  const std::uint8_t nat64_head[4] = {0x00, 0x64, 0xff, 0x9b};
  if (std::memcmp(b, nat64_head, 4) == 0 && b[4] == 0 && b[5] == 0) {
    return Ipv6AddressClass::kNat64;
  }
  // 2001:db8::/32 documentation, 2001::/32 Teredo, 2002::/16 6to4 are not
  // advertised as plain global unicast by this classifier.
  if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0d && b[3] == 0xb8) {
    return Ipv6AddressClass::kOther;
  }
  if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x00 && b[3] == 0x00) {
    return Ipv6AddressClass::kOther;
  }
  if (b[0] == 0x20 && b[1] == 0x02) {
    return Ipv6AddressClass::kOther;
  }
  // 2000::/3 global unicast.
  if ((b[0] & 0xe0) == 0x20) {
    return Ipv6AddressClass::kGlobalUnicast;
  }
  return Ipv6AddressClass::kOther;
}

Ipv6AddressClass ClassifyIpv6Address(const Endpoint& address) noexcept {
  if (!address.valid() || address.family() != AF_INET6) {
    return Ipv6AddressClass::kNone;
  }
  const auto* v6 = reinterpret_cast<const sockaddr_in6*>(address.raw());
  return ClassifyIpv6Address(v6->sin6_addr);
}

Ipv6AddressClass ClassifyIpv6Address(std::string_view address) noexcept {
  if (address.empty()) {
    return Ipv6AddressClass::kNone;
  }
  std::string text(address);
  if (text.size() >= 2 && text.front() == '[' && text.back() == ']') {
    text = text.substr(1, text.size() - 2);
  }
  Endpoint parsed;
  if (Endpoint::ParseIpv6(text.c_str(), 0, &parsed) != 0) {
    return Ipv6AddressClass::kNone;
  }
  return ClassifyIpv6Address(parsed);
}

NatLabel DeriveNatLabel(stun::Mapping mapping, stun::Filtering filtering,
                         bool mapped_equals_local, bool ipv6, bool ipv6_global,
                         bool udp_blocked) {
  if (udp_blocked) {
    return NatLabel::kUdpBlocked;
  }
  if (mapping == stun::Mapping::kUnknown || filtering == stun::Filtering::kUnknown) {
    // Mapping alone can still identify symmetric NAT; filtering is only needed
    // to split endpoint-independent mappings into cone types.
    if (mapping == stun::Mapping::kAddressDependent ||
        mapping == stun::Mapping::kAddressAndPortDependent) {
      return NatLabel::kSymmetric;
    }
    return NatLabel::kUnknown;
  }
  const bool endpoint_independent_mapping =
      mapping == stun::Mapping::kEndpointIndependent;
  if (!endpoint_independent_mapping) {
    return NatLabel::kSymmetric;
  }
  switch (filtering) {
    case stun::Filtering::kEndpointIndependent:
      if (ipv6 && !ipv6_global) {
        return NatLabel::kNat66;
      }
      return mapped_equals_local ? NatLabel::kOpenInternet : NatLabel::kFullCone;
    case stun::Filtering::kAddressDependent:
      return NatLabel::kRestrictedCone;
    case stun::Filtering::kAddressAndPortDependent:
      return NatLabel::kPortRestrictedCone;
    case stun::Filtering::kUnknown:
      return NatLabel::kUnknown;
  }
  return NatLabel::kUnknown;
}

LocalIpCapability ProbeLocalIpCapability() {
  LocalIpCapability report;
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
        const Ipv6AddressClass cls = ClassifyIpv6Address(entry.address);
        if (cls == Ipv6AddressClass::kGlobalUnicast) {
          report.has_v6_global = true;
        } else if (cls == Ipv6AddressClass::kUniqueLocal) {
          report.has_v6_ula = true;
        } else if (cls == Ipv6AddressClass::kNat64) {
          report.nat64_environment = true;
        }
        if (!entry.internal && cls != Ipv6AddressClass::kLinkLocal &&
            cls != Ipv6AddressClass::kLoopback &&
            cls != Ipv6AddressClass::kUnspecified) {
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

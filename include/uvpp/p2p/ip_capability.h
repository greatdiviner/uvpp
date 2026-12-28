// uvpp - IPv4/IPv6 capability and NAT behaviour vocabulary (v5.4.0).
//
// Two independent axes, never collapsed into one label:
//   * IPv4/IPv6 availability: which address families a socket and route can use;
//   * NAT behaviour: RFC 5780 mapping × filtering, plus UDP blocked.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/p2p/stun.h>
#include <uvpp/transport/endpoint.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace uvpp::p2p {

/// IPv6 address classification used by the capability report.  A documentation
/// prefix (2001:db8::/32) is deliberately `kOther`, not `kGlobalUnicast`: it must
/// never be advertised as a reachable public address.
enum class ipv6_address_class : std::uint8_t {
  kNone = 0,
  kUnspecified,
  kLoopback,
  kLinkLocal,
  kUniqueLocal,
  kNat64,
  kIpv4Mapped,
  kMulticast,
  kGlobalUnicast,
  kOther,
};

/// High-level NAT label derived from the two RFC 5780 axes.  `kOpenInternet` is
/// reserved for a host whose mapping equals its local address on a public address.
enum class nat_label : std::uint8_t {
  kUnknown = 0,
  kOpenInternet,
  kFullCone,
  kRestrictedCone,
  kPortRestrictedCone,
  kSymmetric,
  kNat66,
  kUdpBlocked,
};

/// Structured reason a discovery failed or produced a degraded result.
enum class failure_attribution : std::uint8_t {
  kNone = 0,
  kNoAddrV4,
  kNoAddrV6,
  kV6LinkLocalOnly,
  kV6Nat66,
  kStunUnreachable,
  kProbeTimeout,
  kSymmetricV4,
  kBothSymmetric,
  kProbeInconsistent,
};

enum class probe_mode : std::uint8_t {
  kUnknown = 0,
  kRfc5780SingleNode,
  kMultiNode,
};

UVPP_API const char* Name(ipv6_address_class value) noexcept;
UVPP_API const char* Name(nat_label value) noexcept;
UVPP_API const char* Name(failure_attribution value) noexcept;
UVPP_API const char* Name(probe_mode value) noexcept;

/// Classify an IPv6 address (network byte order).
UVPP_API ipv6_address_class ClassifyIpv6Address(const in6_addr& address) noexcept;
/// Convenience overload for a numeric endpoint (AF_INET6); other families and
/// invalid endpoints return `kNone`.
UVPP_API ipv6_address_class ClassifyIpv6Address(const Endpoint& address) noexcept;
/// Convenience overload for a numeric IPv6 literal; malformed input returns `kNone`.
UVPP_API ipv6_address_class ClassifyIpv6Address(std::string_view address) noexcept;

/// Pure label derivation from the two axes.  `mapped_equals_local` says the STUN
/// server observed the socket's own address/port (no NAT on that path).
/// `ipv6_global` must be true only for a global unicast IPv6 address.
UVPP_API nat_label DeriveNatLabel(stun::Mapping mapping, stun::Filtering filtering,
                                  bool mapped_equals_local = false, bool ipv6 = false,
                                  bool ipv6_global = false, bool udp_blocked = false);

/// Local capability snapshot.  It performs local-only probes (socket creation,
/// interface enumeration, route reachability) and never sends a packet.
struct local_ip_capability {
  bool v4_socket_ok = false;
  bool v4_route_ok = false;
  bool v6_socket_ok = false;
  bool v6_route_ok = false;
  bool has_v4_non_loopback = false;
  bool has_v6_non_loopback = false;
  bool has_v6_global = false;
  bool has_v6_ula = false;
  /// No usable IPv4 path but a usable IPv6 path exists: an IPv6-only network.
  bool v6_only_network = false;
  /// A 64:ff9b::/96 or 64:ff9b:1::/48 address is assigned locally.
  bool nat64_environment = false;
  /// Strongest non-link-local IPv6 class found on local interfaces.
  ipv6_address_class strongest_v6 = ipv6_address_class::kNone;
  /// Link cost flags.  `metered_known == false` means unknown, not free.
  bool metered = false;
  bool metered_known = false;
  /// Monotonic timestamp used to age cached snapshots (600 s TTL at callers).
  std::uint64_t sampled_at_ns = 0;
};

/// Probe local socket/address-family/route capability synchronously.
UVPP_API local_ip_capability ProbeLocalIpCapability();

/// True when |address| is one of this machine's interface addresses (for a
/// wildcard-bound UDP socket, the STUN mapped address should be local).
UVPP_API bool IsLocalInterfaceAddress(const Endpoint& address);

/// A single successful/failed STUN probe record, kept for diagnostics and for
/// tests that need to distinguish "no answer" from "answer from the wrong source".
struct nat_probe_result {
  bool answered = false;
  bool response_origin_ok = true;
  Endpoint from;
  Endpoint mapped;
  std::uint32_t rtt_ms = 0;
};

/// Result of a NAT discovery run.  It is always a value: even a completely
/// blocked UDP path is reported as `udp_blocked`/`kUdpBlocked`, not as an error.
struct nat_profile {
  probe_mode mode = probe_mode::kUnknown;
  bool valid = false;
  bool udp_blocked = false;
  bool mapped_equals_local = false;
  bool early_stopped = false;
  bool ipv6 = false;
  std::uint8_t probes_sent = 0;
  std::uint8_t probes_answered = 0;
  std::uint32_t total_ms = 0;
  stun::Behavior behavior;
  nat_label label = nat_label::kUnknown;
  failure_attribution failure = failure_attribution::kNone;
  nat_probe_result p0;
  nat_probe_result p1;
  nat_probe_result p2;
  nat_probe_result p3;
  nat_probe_result filter_change_port;
  /// Address family of the probed socket (AF_INET / AF_INET6; 0 if unknown).
  int family = 0;
  /// RTT of the base P0 binding probe; 0 when unanswered.
  std::uint32_t rtt_ms = 0;
  /// clock::uptime_ns() timestamp when the probe finished (0 if unavailable).
  std::uint64_t probed_at_ns = 0;
};

}  // namespace uvpp::p2p

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uvpp/transport/endpoint.h>

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace uvpp {

/// One local network interface address, as `uv_interface_addresses` reports it.
///
/// A value type: names are owned strings, addresses are `Endpoint`s. There is one
/// entry per *address*, so a dual-stack interface appears twice (once AF_INET,
/// once AF_INET6) with the same |name| and |mac|.
struct InterfaceAddress {
  std::string name;                    ///< "eth0", "en0", "Wi-Fi"
  bool internal = false;               ///< loopback (or otherwise not routable)
  std::array<unsigned char, 6> mac{};  ///< all zero when the OS reports none
  Endpoint address;                    ///< host address, port 0
  Endpoint netmask;                    ///< same family as |address|

  /// AF_INET / AF_INET6.
  int family() const noexcept { return address.family(); }
  bool IsIpv6() const noexcept;

  /// "aa:bb:cc:dd:ee:ff", or "-" when there is no hardware address.
  std::string MacString() const;

  /// True when |peer| (same family) falls inside this interface's subnet. Used to
  /// answer "which interface would reach this host" without a route lookup.
  bool Contains(const Endpoint& peer) const noexcept;
};

/// A snapshot of the machine's interfaces (`uv_interface_addresses`).
///
///     uvpp::InterfaceList interfaces;
///     interfaces.Refresh();
///     const uvpp::InterfaceAddress* eth = interfaces.FindByName("eth0", AF_INET);
///
/// Snapshot semantics on purpose: interfaces come and go (VPN up/down, Wi-Fi
/// roaming), and a cached list that silently goes stale is worse than an explicit
/// `Refresh()`. The object is copyable and holds no libuv memory once filled.
class UVPP_API InterfaceList {
 public:
  InterfaceList() = default;

  /// Re-reads the OS table. Returns 0 or a negative libuv code; on failure the
  /// previous contents are kept, so a transient error does not erase a good list.
  int Refresh();

  const std::vector<InterfaceAddress>& entries() const noexcept { return entries_; }
  std::size_t size() const noexcept { return entries_.size(); }
  bool empty() const noexcept { return entries_.empty(); }

  /// First entry of |family|; |include_internal| lets loopback win when nothing
  /// else is up (the common case in a container).
  const InterfaceAddress* FindFirst(int family, bool include_internal = false) const;

  /// The entry called |name| with |family|, or nullptr.
  const InterfaceAddress* FindByName(const std::string& name, int family) const;

  /// The interface that would carry traffic to |peer|: same family, not internal,
  /// subnet contains |peer|. Falls back to nullptr.
  const InterfaceAddress* FindFor(const Endpoint& peer) const;

  /// Name of the interface for |peer| ("" when none). This is the string that
  /// `Udp::JoinMulticastGroup()` and `uv_udp_set_multicast_interface()` want.
  std::string NameFor(const Endpoint& peer) const;

 private:
  std::vector<InterfaceAddress> entries_;
};

}  // namespace uvpp

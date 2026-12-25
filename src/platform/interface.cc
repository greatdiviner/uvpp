// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/platform/interface.h>

#include <cstdint>
#include <cstring>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace uvpp {
namespace {

/// (addr & mask) == (peer & mask), byte-wise. One implementation for both
/// families: an IPv4 prefix is 4 bytes, an IPv6 prefix 16. An unreported netmask
/// degenerates to a host route (/32 or /128) - the only claim we can defend when
/// the OS did not say what the prefix is.
bool PrefixMatches(const Endpoint& iface, const Endpoint& mask, const Endpoint& peer) noexcept {
  if (iface.family() != peer.family() || iface.family() == 0) {
    return false;
  }
  const sockaddr* a = iface.raw();
  const sockaddr* m = mask.valid() ? mask.raw() : nullptr;
  const sockaddr* p = peer.raw();
  if (a->sa_family == AF_INET) {
    const auto* a4 = reinterpret_cast<const sockaddr_in*>(a);
    const auto* p4 = reinterpret_cast<const sockaddr_in*>(p);
    const std::uint32_t mask_bits =
        m != nullptr && m->sa_family == AF_INET
            ? reinterpret_cast<const sockaddr_in*>(m)->sin_addr.s_addr
            : 0xffffffffu;
    return (a4->sin_addr.s_addr & mask_bits) == (p4->sin_addr.s_addr & mask_bits);
  }
  const auto* a6 = reinterpret_cast<const sockaddr_in6*>(a);
  const auto* p6 = reinterpret_cast<const sockaddr_in6*>(p);
  const std::uint32_t* mask_words =
      m != nullptr && m->sa_family == AF_INET6
          ? reinterpret_cast<const std::uint32_t*>(
                &reinterpret_cast<const sockaddr_in6*>(m)->sin6_addr)
          : nullptr;
  const std::uint32_t* a_words = reinterpret_cast<const std::uint32_t*>(&a6->sin6_addr);
  const std::uint32_t* p_words = reinterpret_cast<const std::uint32_t*>(&p6->sin6_addr);
  for (int i = 0; i < 4; ++i) {
    const std::uint32_t bits = mask_words != nullptr ? mask_words[i] : 0xffffffffu;
    if ((a_words[i] & bits) != (p_words[i] & bits)) {
      return false;
    }
  }
  return true;
}

Endpoint EndpointFromSockaddr(const struct sockaddr* sa) {
  Endpoint out;
  if (sa == nullptr) {
    return out;
  }
  if (sa->sa_family == AF_INET) {
    Endpoint::FromSockaddr(sa, sizeof(struct sockaddr_in), &out);
  } else if (sa->sa_family == AF_INET6) {
    Endpoint::FromSockaddr(sa, sizeof(struct sockaddr_in6), &out);
  }
  return out;
}

}  // namespace

bool InterfaceAddress::IsIpv6() const noexcept { return address.family() == AF_INET6; }

std::string InterfaceAddress::MacString() const {
  static const char* kHex = "0123456789abcdef";
  bool any = false;
  for (unsigned char byte : mac) {
    any = any || byte != 0;
  }
  if (!any) {
    return "-";
  }
  std::string text;
  text.reserve(17);
  for (std::size_t i = 0; i < mac.size(); ++i) {
    if (i != 0) {
      text += ':';
    }
    text += kHex[mac[i] >> 4];
    text += kHex[mac[i] & 0x0f];
  }
  return text;
}

bool InterfaceAddress::Contains(const Endpoint& peer) const noexcept {
  return PrefixMatches(address, netmask, peer);
}

int InterfaceList::Refresh() {
  uv_interface_address_t* raw = nullptr;
  int count = 0;
  const int rc = uv_interface_addresses(&raw, &count);
  if (rc < 0) {
    return rc;  // keep the previous snapshot
  }

  std::vector<InterfaceAddress> fresh;
  if (raw != nullptr && count > 0) {
    fresh.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
      const uv_interface_address_t& item = raw[i];
      InterfaceAddress entry;
      if (item.name != nullptr) {
        entry.name = item.name;
      }
      entry.internal = item.is_internal != 0;
      for (std::size_t b = 0; b < entry.mac.size(); ++b) {
        entry.mac[b] = static_cast<unsigned char>(item.phys_addr[b]);
      }
      entry.address = EndpointFromSockaddr(reinterpret_cast<const struct sockaddr*>(&item.address));
      // libuv reports the netmask in a union member of the same family. A netmask
      // we could not parse stays invalid, and PrefixMatches then falls back to
      // "same address" rather than pretending to know the subnet.
      if (entry.address.family() == AF_INET) {
        entry.netmask =
            EndpointFromSockaddr(reinterpret_cast<const struct sockaddr*>(&item.netmask));
      } else if (entry.address.family() == AF_INET6) {
        entry.netmask =
            EndpointFromSockaddr(reinterpret_cast<const struct sockaddr*>(&item.netmask));
      }
      if (entry.address.valid()) {
        fresh.push_back(std::move(entry));
      }
    }
  }
  uv_free_interface_addresses(raw, count);
  entries_ = std::move(fresh);
  return 0;
}

const InterfaceAddress* InterfaceList::FindFirst(int family, bool include_internal) const {
  for (const InterfaceAddress& entry : entries_) {
    if (entry.family() == family && (include_internal || !entry.internal)) {
      return &entry;
    }
  }
  if (!include_internal) {
    // Nothing routable: loopback is still better than nullptr for callers that
    // just need "an address of this family".
    for (const InterfaceAddress& entry : entries_) {
      if (entry.family() == family) {
        return &entry;
      }
    }
  }
  return nullptr;
}

const InterfaceAddress* InterfaceList::FindByName(const std::string& name, int family) const {
  for (const InterfaceAddress& entry : entries_) {
    if (entry.name == name && entry.family() == family) {
      return &entry;
    }
  }
  return nullptr;
}

const InterfaceAddress* InterfaceList::FindFor(const Endpoint& peer) const {
  if (!peer.valid()) {
    return nullptr;
  }
  for (const InterfaceAddress& entry : entries_) {
    if (entry.internal) {
      continue;
    }
    if (entry.Contains(peer)) {
      return &entry;
    }
  }
  for (const InterfaceAddress& entry : entries_) {
    if (entry.Contains(peer)) {
      return &entry;
    }
  }
  return nullptr;
}

std::string InterfaceList::NameFor(const Endpoint& peer) const {
  const InterfaceAddress* entry = FindFor(peer);
  return entry != nullptr ? entry->name : std::string();
}

}  // namespace uvpp

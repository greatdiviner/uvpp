// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <cstdint>
#include <string>

namespace uvpp {

/// Access transport capability bits shared by registry::NodeInfo and
/// signaling::EndpointList.  Bit order is stable and matches
/// signaling::TransportType's numbering (offset by one).
inline constexpr std::uint32_t kTransportFlagTlsTcp = 1u << 0;
inline constexpr std::uint32_t kTransportFlagQuic = 1u << 1;
inline constexpr std::uint32_t kTransportFlagWss = 1u << 2;
inline constexpr std::uint32_t kTransportFlagsAll =
    kTransportFlagTlsTcp | kTransportFlagQuic | kTransportFlagWss;

/// An IPv4/IPv6 socket address: address + port.
///
/// A plain value type - copyable, no allocation, no ownership, no libuv handle.
/// It never performs DNS lookups: use numeric literals here, or resolve a name
/// with uvpp::Resolver and build the endpoint from the numeric address.
///
///     uvpp::Endpoint addr;
///     int rc = uvpp::Endpoint::Parse("127.0.0.1:8080", 0, &addr);
class UVPP_API Endpoint {
 public:
  Endpoint() noexcept = default;
  Endpoint(const Endpoint&) noexcept = default;
  Endpoint& operator=(const Endpoint&) noexcept = default;

  /// "127.0.0.1" + port. Returns 0 or a negative libuv code (UV_EINVAL).
  static int ParseIpv4(const char* ip, unsigned short port, Endpoint* out) noexcept;
  /// "::1" + port.
  static int ParseIpv6(const char* ip, unsigned short port, Endpoint* out) noexcept;

  /// Accepts "1.2.3.4:80", "[::1]:80", "1.2.3.4" and "[::1]"; a missing port is
  /// filled with |default_port|. |out| is untouched on failure.
  static int Parse(const char* text, unsigned short default_port, Endpoint* out) noexcept;

  /// Expression form of Parse(): returns an empty endpoint (valid() == false)
  /// for malformed text. Handy where an out-parameter is awkward, e.g.
  /// `co_await ConnectTo(tcp, Endpoint::FromString("127.0.0.1:8080"))`.
  static Endpoint FromString(const char* text, unsigned short default_port = 0) noexcept;

  /// Copies |len| bytes of |sa| (struct sockaddr / sockaddr_in / sockaddr_in6).
  static int FromSockaddr(const sockaddr* sa, unsigned len, Endpoint* out) noexcept;

  /// 0.0.0.0:port - every IPv4 interface.
  static Endpoint AnyIpv4(unsigned short port) noexcept;
  /// [::]:port - every IPv6 interface.
  static Endpoint AnyIpv6(unsigned short port) noexcept;
  /// 127.0.0.1:port
  static Endpoint LoopbackIpv4(unsigned short port) noexcept;
  /// [::1]:port
  static Endpoint LoopbackIpv6(unsigned short port) noexcept;

  bool valid() const noexcept { return length_ != 0; }

  /// AF_INET / AF_INET6 (0 when the endpoint is empty).
  int family() const noexcept;
  unsigned short port() const noexcept;

  const sockaddr* raw() const noexcept { return reinterpret_cast<const sockaddr*>(&storage_); }
  unsigned length() const noexcept { return length_; }

  /// Same address and same port.
  bool operator==(const Endpoint& other) const noexcept;
  bool operator!=(const Endpoint& other) const noexcept { return !(*this == other); }

  /// "1.2.3.4:80" or "[::1]:80"; "?" for an empty endpoint.
  std::string ToString() const;

 private:
  sockaddr_storage storage_{};
  unsigned length_ = 0;
};

}  // namespace uvpp

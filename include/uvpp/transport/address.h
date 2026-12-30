// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/address.h
/// @brief One address abstraction for IPv4/IPv6, domains, STUN-reflexive,
/// TURN-relay and P2P candidate addresses.
///
/// `Endpoint` stays the wire-level numeric socket address (it is used by
/// libuv-facing APIs everywhere); `Address` is the routing/identity view above
/// it.  Converting `Address` to `Endpoint` is deliberately fallible: a domain
/// must be resolved through `Resolver` first, so `ToEndpoint()` returns
/// `UV_EAI_NONAME` instead of silently doing blocking DNS.

#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace uvpp {
namespace ice {
struct Candidate;
}

namespace transport {

/// What an `Address` represents.
enum class AddressKind : std::uint8_t {
  kIp = 0,         ///< numeric IPv4/IPv6 endpoint
  kDomain = 1,     ///< hostname + port (requires Resolver to become an Endpoint)
  kReflexive = 2,  ///< STUN server-reflexive address (+ base)
  kRelay = 3,      ///< TURN relay address (+ via/relay server)
  kCandidate = 4,  ///< ICE candidate (origin + foundation + endpoint)
};

/// P2P candidate origin, mirroring RFC 8445 candidate types without making
/// this header depend on the full ICE agent implementation.
enum class CandidateOrigin : std::uint8_t {
  kHost = 0,
  kServerReflexive = 1,
  kPeerReflexive = 2,
  kRelay = 3,
};

UVPP_API const char* AddressKindName(AddressKind kind) noexcept;
UVPP_API const char* CandidateOriginName(CandidateOrigin origin) noexcept;

/// An immutable value type: copyable, no ownership, no libuv handle.
class UVPP_API Address {
 public:
  Address() noexcept = default;
  Address(const Address&) = default;
  Address& operator=(const Address&) = default;
  Address(Address&&) noexcept = default;
  Address& operator=(Address&&) noexcept = default;
  ~Address() = default;

  /// A numeric endpoint (valid() mirrors `endpoint.valid()`).
  static Address FromEndpoint(const Endpoint& endpoint);

  /// A hostname + port.  The host is kept as supplied; `Resolver` performs the
  /// actual lookup.  `valid()` is false for an empty host or an out-of-range port.
  static Address FromDomain(std::string host, std::uint16_t port);

  /// A STUN-discovered reflexive address, optionally keeping the base address
  /// it was mapped from.
  static Address FromReflexive(const Endpoint& reflexive, const Endpoint& base = {});

  /// A relay address, optionally naming the relay server/tag in `via`.
  static Address FromRelay(const Endpoint& relay, std::string via = {});

  /// Convert an `ice::Candidate` (host/srflx/prflx/relay) into the unified form.
  static Address FromCandidate(const ice::Candidate& candidate);

  AddressKind kind() const noexcept { return kind_; }
  bool valid() const noexcept;
  bool IsIp() const noexcept { return kind_ == AddressKind::kIp && valid(); }
  bool IsDomain() const noexcept { return kind_ == AddressKind::kDomain && valid(); }
  bool IsReflexive() const noexcept { return kind_ == AddressKind::kReflexive && valid(); }
  bool IsRelay() const noexcept { return kind_ == AddressKind::kRelay && valid(); }
  bool IsCandidate() const noexcept { return kind_ == AddressKind::kCandidate && valid(); }
  [[deprecated("use IsIp")]] bool is_ip() const noexcept { return IsIp(); }
  [[deprecated("use IsDomain")]] bool is_domain() const noexcept { return IsDomain(); }
  [[deprecated("use IsReflexive")]] bool is_reflexive() const noexcept { return IsReflexive(); }
  [[deprecated("use IsRelay")]] bool is_relay() const noexcept { return IsRelay(); }
  [[deprecated("use IsCandidate")]] bool is_candidate() const noexcept { return IsCandidate(); }

  /// Numeric endpoint for every kind except kDomain (which returns an empty
  /// endpoint).  This is the non-fallible accessor; use `ToEndpoint()` when the
  /// domain error must be propagated.
  const Endpoint& endpoint() const noexcept { return endpoint_; }
  /// Hostname for kDomain; empty otherwise.
  std::string_view host() const noexcept { return host_; }
  /// Port: the numeric endpoint's port, or the domain port.
  std::uint16_t port() const noexcept;
  /// Base address of a reflexive candidate (empty when unknown).
  const Endpoint& base() const noexcept { return base_; }
  /// Relay server/tag associated with kRelay (empty when unknown).
  std::string_view relay_via() const noexcept { return via_; }
  /// ICE candidate origin for kCandidate.
  CandidateOrigin candidate_origin() const noexcept { return origin_; }
  /// ICE foundation string for kCandidate (empty when not set).
  std::string_view foundation() const noexcept { return foundation_; }

  /// Numeric endpoint ready for libuv.  kDomain returns `UV_EAI_NONAME` (resolve
  /// the name first); an empty address returns `UV_EINVAL`.
  Result<Endpoint> ToEndpoint() const;

  /// "1.2.3.4:80", "[::1]:80", "example.com:443",
  /// "srflx(1.2.3.4:80, base=10.0.0.2:5000)", "relay(1.2.3.4:3478, via=...)",
  /// "candidate(srflx, 1.2.3.4:80, foundation=abcd1234)".
  std::string ToString() const;

  bool operator==(const Address& other) const noexcept;
  bool operator!=(const Address& other) const noexcept { return !(*this == other); }

 private:
  AddressKind kind_ = AddressKind::kIp;
  Endpoint endpoint_{};
  Endpoint base_{};
  std::string host_;
  std::string via_;
  std::string foundation_;
  std::uint16_t domain_port_ = 0;
  CandidateOrigin origin_ = CandidateOrigin::kHost;
};

/// Parse numeric "ip:port"/"[ipv6]:port" (port may be omitted and filled from
/// `default_port`) or a domain "host[:port]".  Returns `UV_EINVAL` for malformed
/// or empty input; numeric input is returned as `kIp`, otherwise `kDomain`.
UVPP_API Result<Address> ParseAddress(std::string_view text,
                                      std::uint16_t default_port = 0);

}  // namespace transport
}  // namespace uvpp

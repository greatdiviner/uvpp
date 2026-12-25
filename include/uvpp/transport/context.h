// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/context.h
/// @brief Unified per-connection identity and labels shared by client, P2P and
/// server-to-server scenarios.
///
/// `ConnectionContext` is deliberately a plain value type: no ownership, no
/// callbacks, no policy.  Connection managers, metrics and access policies can
/// attach it to a connection without every transport having to know what a
/// "tenant" or "traffic priority" means.

#include <uvpp/core/export.h>
#include <uvpp/transport/address.h>
#include <uvpp/transport/kind.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace uvpp {
namespace transport {

/// How this side of a connection was established.
enum class ConnectionRole : std::uint8_t {
  kDialed = 0,   ///< local side initiated the connection
  kAccepted = 1, ///< local side accepted an inbound connection
  kP2p = 2,      ///< established through a P2P/ICE path
};

/// Business scenario tag; low-cardinality so it is safe as a metric label.
enum class ConnectionTag : std::uint8_t {
  kUnknown = 0,
  kClient = 1,         ///< terminal client <-> server
  kP2pPeer = 2,        ///< peer-to-peer node
  kServerToServer = 3, ///< cluster / server-to-server link
};

/// Coarse traffic priority understood by QoS policies; not a wire field.
enum class TrafficPriority : std::uint8_t {
  kBackground = 0,
  kLow = 1,
  kNormal = 2,
  kHigh = 3,
  kSignaling = 4,
};

UVPP_API const char* RoleName(ConnectionRole role) noexcept;
UVPP_API const char* TagName(ConnectionTag tag) noexcept;
UVPP_API const char* PriorityName(TrafficPriority priority) noexcept;

/// Parse a stable tag spelling ("client", "p2p_peer", "server_to_server").
/// Unrecognized input returns kUnknown instead of throwing.
UVPP_API ConnectionTag ParseConnectionTag(std::string_view text) noexcept;

/// Metadata carried with a connection from creation to close.
struct UVPP_API ConnectionContext {
  ConnectionRole role = ConnectionRole::kDialed;
  ConnectionTag tag = ConnectionTag::kUnknown;
  TrafficPriority priority = TrafficPriority::kNormal;
  Kind transport = Kind::kTcp;

  /// Optional tenant/account label.  Never included in `Labels()` by default:
  /// tenants are usually high-cardinality and must be opted into per sink.
  std::string tenant;

  Address local;
  Address remote;

  /// Monotonic-ish identifier assigned by the connection manager; 0 = unset.
  std::uint64_t connection_id = 0;
  /// Unix epoch nanoseconds at creation; 0 = unset.
  std::uint64_t created_at_unix_ns = 0;

  /// True when at least one side of the address pair is valid.
  bool valid() const noexcept { return local.valid() || remote.valid(); }

  /// Low-cardinality metric label string:
  /// `"tag=client,transport=tcp,priority=normal"`.
  /// With `include_tenant=true` and a non-empty tenant, appends
  /// `",tenant=<sanitized>"`; callers must keep tenant cardinality bounded.
  std::string Labels(bool include_tenant = false) const;
};

}  // namespace transport
}  // namespace uvpp

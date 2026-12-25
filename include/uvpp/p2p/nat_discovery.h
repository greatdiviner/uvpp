// uvpp - NAT discovery options for p2p::Socket.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/p2p/ip_capability.h>

#include <chrono>
#include <vector>

namespace uvpp::p2p {

/// Knobs for Socket::DiscoverNatProfile().  Defaults follow the RFC 5780
/// single-node profile: 400 ms per probe, one retry, 1500 ms total budget,
/// and an early exit when P0 proves the socket's own address is its mapping.
struct NatProbeOptions {
  std::chrono::milliseconds per_probe_timeout{400};
  /// Per probe attempt count (1 = no retry, 2 = one retry).
  int attempts = 2;
  std::chrono::milliseconds total_budget{1500};
  bool early_stop_open = true;
  /// Optional additional STUN server primary endpoints for mode B (multi-node
  /// mapping-only measurement when the primary server has no alternates).
  std::vector<Endpoint> alternative_nodes;
};

}  // namespace uvpp::p2p

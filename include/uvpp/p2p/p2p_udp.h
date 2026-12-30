// uvpp - single UDP main socket for PCDN-P2P (UVNP v4.07).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/p2p/p2p_metrics.h>
#include <uvpp/p2p/p2p_wire.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>

namespace uvpp {

class Loop;
class Udp;

namespace p2p {

#if defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

inline constexpr std::uint16_t kUdpMainDefaultFallbackPorts = 8;
inline constexpr std::size_t kUdpMainDefaultMaxSources = 4096;

struct UVPP_API UdpMainSocketOptions {
  /// Preferred bind address.  Port 0 asks the OS for an ephemeral port; a
  /// non-zero port is tried first and, on conflict, rotated inside the fallback
  /// range (the final port is reported through the callback below).
  Endpoint bind_address = Endpoint::AnyIpv4(0);
  std::uint16_t fallback_port_count = kUdpMainDefaultFallbackPorts;
  /// First fallback port; 0 derives it from bind_address.port() + 1 (wrapping
  /// inside the unprivileged range 1024..65535).
  std::uint16_t fallback_port_start = 0;
  unsigned bind_flags = 0;

  /// Pre-dispatch token buckets.  0 disables the corresponding bucket.
  double global_rate_per_second = 50000.0;
  double global_burst = 10000.0;
  double per_source_rate_per_second = 5000.0;
  double per_source_burst = 1000.0;
  std::size_t max_tracked_sources = kUdpMainDefaultMaxSources;

  /// Invoked once after a successful bind with the final local port so the
  /// caller can regenerate host candidates for signaling.
  std::function<void(std::uint16_t)> on_port_selected;
  /// Optional fixed-cardinality observability hook (drops + port rotation).
  EventCallback observer;
};

struct UVPP_API UdpMainSocketStats {
  std::uint64_t datagrams = 0;
  std::uint64_t stun = 0;
  std::uint64_t binder = 0;
  std::uint64_t probe = 0;
  std::uint64_t negotiate = 0;
  std::uint64_t kcp = 0;
  std::uint64_t quic = 0;
  std::uint64_t signaling = 0;
  std::uint64_t too_short = 0;
  std::uint64_t unknown_magic = 0;
  std::uint64_t unknown_type = 0;
  std::uint64_t malformed = 0;
  std::uint64_t unsupported = 0;
  std::uint64_t rate_limited = 0;
  std::uint64_t per_source_limited = 0;
  std::uint64_t dropped_no_sink = 0;
  std::uint64_t recv_errors = 0;
  std::uint64_t send_calls = 0;
  std::uint64_t send_failures = 0;
  std::uint32_t port_rotations = 0;
};

using UvnpDatagramSink =
    std::function<void(const Endpoint& from, std::span<const std::uint8_t> packet)>;

/// One unconnected UDP socket shared by STUN/TURN, hole punching, link probing,
/// KCP and QUIC.  Incoming datagrams are dispatched in a strict order:
///   length -> (token buckets) -> STUN magic passthrough -> UVNP magic ->
///   header/version/flags/type -> per-type sink.
/// STUN/TURN traffic is passed through untouched without a private header.
class UVPP_API UdpMainSocket final : public std::enable_shared_from_this<UdpMainSocket> {
 public:
  static Result<std::shared_ptr<UdpMainSocket>> Create(Loop* loop,
                                                       UdpMainSocketOptions options = {});

  ~UdpMainSocket();

  UdpMainSocket(const UdpMainSocket&) = delete;
  UdpMainSocket& operator=(const UdpMainSocket&) = delete;

  Loop* loop() const noexcept { return loop_; }
  const Endpoint& local_endpoint() const noexcept { return local_; }
  std::uint16_t port() const noexcept { return local_.port(); }
  bool bound() const noexcept { return udp_ != nullptr && local_.valid(); }

  /// Sink for raw standard STUN/TURN datagrams (unchanged bytes).
  void SetStunSink(UvnpDatagramSink sink);
  /// Sink for one private message type (v2 type; version-1 negotiation packets
  /// are routed to kP2pNegotiate).
  void SetSink(UvnpMsgType type, UvnpDatagramSink sink);
  /// Sink for the signaling range 0x20..0x3F (sessions/protobuf handled above).
  void SetSignalingSink(UvnpDatagramSink sink);

  /// Send standard STUN/TURN bytes: no UVNP header is added.
  int SendRaw(const Endpoint& to, std::string_view data);
  /// Build a version-2 UVNP packet around |body| and send it.
  int SendPrivate(const Endpoint& to, UvnpMsgType type, std::uint64_t session_id,
                  std::uint16_t flags, std::span<const std::uint8_t> body);
  /// Send an already encoded UVNP/STUN datagram through the same socket.
  int SendPacket(const Endpoint& to, std::string_view packet);

  UdpMainSocketStats stats() const noexcept { return stats_; }
  void Close();

 private:
  struct SourceState {
    double tokens = 0.0;
    std::uint64_t last_ns = 0;
    std::uint64_t last_seen_ns = 0;
  };

  UdpMainSocket(Loop* loop, UdpMainSocketOptions options);

  Result<void> BindAndStart();
  int BindWithRotation();
  static Endpoint WithPort(const Endpoint& base, std::uint16_t port) noexcept;
  int BindCandidate(const Endpoint& candidate);

  void OnRecv(int status, const Endpoint& from, std::string_view data);
  void DispatchVersion2(const Endpoint& from, std::span<const std::uint8_t> packet,
                        const UvnpHeader& header, std::uint64_t now_ns);
  bool AllowGlobal(std::uint64_t now_ns);
  bool AllowSource(const Endpoint& from, std::uint64_t now_ns);

  Loop* loop_ = nullptr;
  UdpMainSocketOptions options_;
  std::shared_ptr<Udp> udp_;
  Endpoint local_;
  UvnpDatagramSink stun_sink_;
  UvnpDatagramSink binder_sink_;
  UvnpDatagramSink probe_sink_;
  UvnpDatagramSink negotiate_sink_;
  UvnpDatagramSink kcp_sink_;
  UvnpDatagramSink quic_sink_;
  UvnpDatagramSink signaling_sink_;
  SourceState global_;
  std::unordered_map<std::uint64_t, SourceState> sources_;
  UdpMainSocketStats stats_{};
  bool closed_ = false;
};

#endif  // UVPP_HAS_P2P_UDP

}  // namespace p2p
}  // namespace uvpp
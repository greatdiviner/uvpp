// uvpp - optional multi-socket group for high-isolation / multi-NIC PCDN-P2P
// deployments (UVPP_P2P_MULTI_SOCKET, default OFF).
//
// The default P2P data path keeps one UdpMainSocket so STUN/TURN, hole
// punching and every data transport share the same NAT mapping.  This group is
// the explicit opt-in escape hatch for deployments that need traffic isolation
// or per-NIC queues: the caller binds a control socket plus one or more
// dedicated data/auxiliary sockets, then hands each socket to the transport
// that should use it (for example KcpHub::Create(loop, data_socket)).
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/p2p/p2p_metrics.h>
#include <uvpp/p2p/p2p_udp.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;

namespace p2p {

#if defined(UVPP_HAS_P2P_MULTI_SOCKET) && UVPP_HAS_P2P_MULTI_SOCKET && \
    defined(UVPP_HAS_P2P_UDP) && UVPP_HAS_P2P_UDP

inline constexpr bool kP2pMultiSocketEnabled = true;
inline constexpr std::size_t kP2pSocketGroupDefaultMaxSockets = 8;
inline constexpr std::size_t kP2pSocketGroupHardMaxSockets = 64;

/// Logical role of a socket in a SocketGroup.
enum class UdpSocketRole : std::uint8_t {
  kControl = 0,  ///< STUN/TURN, binder/probe/negotiate and signaling (exactly one)
  kData = 1,     ///< dedicated KCP / QUIC data traffic (zero or more)
  kAux = 2,      ///< extra isolated sockets (zero or more)
};

/// One socket to bind as part of a group.
struct UVPP_API SocketSpec {
  /// Unique non-empty name; empty asks the group to generate one from the role
  /// ("control", "data", "data-1", "aux", ...).
  std::string name;
  UdpSocketRole role = UdpSocketRole::kData;
  /// Standard UdpMainSocket options (bind address, fallback ports, local token
  /// buckets, per-socket observer and on_port_selected callback).  The group
  /// on_port_selected callback is invoked in addition to the per-socket one;
  /// the group observer is used only when the per-socket observer is empty.
  UdpMainSocketOptions options{};
};
using P2pSocketSpec [[deprecated("use SocketSpec")]] = SocketSpec;


struct UVPP_API SocketGroupOptions {
  /// Explicit socket list.  Empty creates a single control socket on
  /// Endpoint::AnyIpv4(0), preserving the v4.10 single-socket default.
  std::vector<SocketSpec> sockets;
  /// Maximum number of live sockets (1..kP2pSocketGroupHardMaxSockets).
  std::size_t max_sockets = kP2pSocketGroupDefaultMaxSockets;
  /// Called once per socket after a successful bind with the final port.
  /// Receives the socket name and role so the caller can publish candidates.
  std::function<void(std::string_view name, UdpSocketRole role, std::uint16_t port)>
      on_port_selected;
  /// Fallback observer for sockets whose own options.observer is empty.
  EventCallback observer;
};
using P2pSocketGroupOptions [[deprecated("use SocketGroupOptions")]] = SocketGroupOptions;


struct UVPP_API SocketStatsEntry {
  std::string name;
  UdpSocketRole role = UdpSocketRole::kControl;
  UdpMainSocketStats stats{};
};
using P2pSocketStatsEntry [[deprecated("use SocketStatsEntry")]] = SocketStatsEntry;


struct UVPP_API SocketGroupStats {
  std::size_t socket_count = 0;
  UdpMainSocketStats total{};
  std::vector<SocketStatsEntry> sockets;
};
using P2pSocketGroupStats [[deprecated("use SocketGroupStats")]] = SocketGroupStats;


/// Owns a control socket plus optional dedicated data/auxiliary sockets on one
/// Loop.  All methods are loop-thread calls, matching UdpMainSocket; sockets
/// are not shared across threads.  The group never reuses a local endpoint
/// within itself (same address + port is rejected with UV_EADDRINUSE), and
/// closing the group closes every socket.
class UVPP_API SocketGroup final : public std::enable_shared_from_this<SocketGroup> {
 public:
  static Result<std::shared_ptr<SocketGroup>> Create(Loop* loop,
                                                        SocketGroupOptions options = {});
  ~SocketGroup();

  SocketGroup(const SocketGroup&) = delete;
  SocketGroup& operator=(const SocketGroup&) = delete;

  Loop* loop() const noexcept { return loop_; }
  std::size_t socket_count() const noexcept { return sockets_.size(); }
  std::size_t role_count(UdpSocketRole role) const noexcept;
  bool closed() const noexcept { return closed_; }

  /// The unique control socket (present after Create succeeds).
  std::shared_ptr<UdpMainSocket> Control() const noexcept;
  /// First socket with |role|, or nullptr when no such socket exists.
  std::shared_ptr<UdpMainSocket> SocketFor(UdpSocketRole role,
                                           std::size_t index = 0) const noexcept;
  /// Socket by name, or nullptr when absent.
  std::shared_ptr<UdpMainSocket> Find(std::string_view name) const noexcept;

  /// Bind and add one extra data/auxiliary socket at runtime.  Empty name is
  /// auto-generated; duplicate names return UV_EEXIST, a second control socket
  /// returns UV_EINVAL, exceeding max_sockets returns UV_ENOSPC, and a local
  /// endpoint collision returns UV_EADDRINUSE after closing the new socket.
  Result<std::shared_ptr<UdpMainSocket>> AddSocket(SocketSpec spec);

  /// Close and remove a data/auxiliary socket.  Removing the control socket
  /// returns UV_EBUSY; unknown names return UV_ENOENT.
  Result<void> RemoveSocket(std::string_view name);

  /// Convenience sink/send routing by socket name.  Unknown names return
  /// UV_ENOENT (or the UdpMainSocket error code for the int-returning sends).
  Result<void> SetStunSink(std::string_view name, UvnpDatagramSink sink);
  Result<void> SetSignalingSink(std::string_view name, UvnpDatagramSink sink);
  Result<void> SetSink(std::string_view name, UvnpMsgType type, UvnpDatagramSink sink);
  int SendRaw(std::string_view name, const Endpoint& to, std::string_view data);
  int SendPrivate(std::string_view name, const Endpoint& to, UvnpMsgType type,
                  std::uint64_t session_id, std::uint16_t flags,
                  std::span<const std::uint8_t> body);
  int SendPacket(std::string_view name, const Endpoint& to, std::string_view packet);

  /// Aggregated counters across all live sockets, plus one entry per socket in
  /// creation order.
  SocketGroupStats stats() const;

  /// Close every socket and clear the group (idempotent).
  void Close();

 private:
  struct Entry {
    std::string name;
    UdpSocketRole role = UdpSocketRole::kControl;
    std::shared_ptr<UdpMainSocket> socket;
  };

  SocketGroup(Loop* loop, SocketGroupOptions options);

  Result<std::shared_ptr<UdpMainSocket>> AddSocketInternal(SocketSpec spec,
                                                           bool required_control);
  std::string MakeName(UdpSocketRole role) const;
  bool HasName(std::string_view name) const noexcept;
  bool HasLocalEndpoint(const Endpoint& ep) const noexcept;
  Entry* FindEntry(std::string_view name) noexcept;
  const Entry* FindEntry(std::string_view name) const noexcept;

  Loop* loop_ = nullptr;
  SocketGroupOptions options_;
  std::vector<Entry> sockets_;
  std::uint64_t next_auto_id_ = 0;
  bool closed_ = false;
};
using P2pSocketGroup [[deprecated("use SocketGroup")]] = SocketGroup;


#endif  // UVPP_HAS_P2P_MULTI_SOCKET && UVPP_HAS_P2P_UDP

}  // namespace p2p
}  // namespace uvpp

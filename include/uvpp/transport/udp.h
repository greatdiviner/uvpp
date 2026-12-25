// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>

#include <uvpp/transport/endpoint.h>
#include <uvpp/core/handle.h>
#include <uvpp/platform/socket_options.h>

namespace uvpp {

/// uv_udp_t wrapped for both roles.
///
/// Server (one socket, many peers)
/// -------------------------------
///     int rc = 0;
///     auto server = Udp::Create(loop, &rc);
///     rc = server->Bind(Endpoint::AnyIpv4(5353));
///     rc = server->RecvStart([server](int status, const Endpoint& from,
///                                     std::string_view data) {
///       server->SendTo(from, data);   // echo
///     });
///
/// Client (connected socket)
/// -------------------------
///     auto client = Udp::Create(loop, &rc);
///     rc = client->Connect(Endpoint::Parse("127.0.0.1:5353"));
///     client->RecvStart(...);   // replies arrive as a normal receive
///     client->Send("ping");
///
/// A client that never calls Bind() gets an ephemeral local port on the first
/// Send()/SendTo(). Datagrams are not a stream: one callback == one datagram,
/// and the buffer is only valid during the callback.
class UVPP_API Udp : public Handle {
 public:
  /// |status| == 0: one datagram; |from| is the sender. UV_EMSGSIZE: the
  /// datagram was truncated to our buffer. Other negative values: error.
  using RecvCallback =
      std::function<void(int status, const Endpoint& from, std::string_view data)>;
  using SendCallback = std::function<void(int status)>;

  /// Returns null and writes the negative libuv code to |error| on failure.
  static std::shared_ptr<Udp> Create(Loop* loop, int* error = nullptr);

  /// Binds to |local|. |flags| may contain UV_UDP_REUSEADDR / UV_UDP_IPV6ONLY.
  int Bind(const Endpoint& local, unsigned flags = 0);

  /// Fixes the peer: later Send() needs no address, the kernel filters incoming
  /// datagrams to that peer, and ICMP errors are reported on the socket.
  int Connect(const Endpoint& remote);

  int RecvStart(RecvCallback on_recv);
  void RecvStop();

  /// To the connected peer (Connect() first).
  int Send(std::string_view data, SendCallback done = {});
  /// To an explicit peer; |done| reports the datagram being handed to the NIC.
  int SendTo(const Endpoint& to, std::string_view data, SendCallback done = {});
  /// Non-queuing variant: returns the number of bytes sent, or UV_EAGAIN.
  int TrySend(const Endpoint& to, std::string_view data);
  int TrySend(std::string_view data);

  int SetBroadcast(bool enable);
  int SetTtl(int ttl);
  int SetMulticastTtl(int ttl);
  int SetMulticastLoop(bool enable);

  /// Joins |group| (239.x.x.x or ff00::/8 style; the port is ignored - membership
  /// is per address). Call after `Bind()`: the kernel attaches the membership to
  /// the bound socket, and a bind afterwards would move the socket to another
  /// port while the membership stays. |interface_address| is a local address
  /// ("192.168.1.10", "::1") or an interface name ("eth0"); empty means "let the
  /// kernel pick", which is right for a single-homed host and wrong on a box with
  /// several NICs - use `InterfaceList::NameFor()` to pick deliberately.
  ///
  /// Returns 0, UV_EINVAL for a bad address, or the OS error (UV_ENODEV when the
  /// interface has no IPv4/IPv6 membership support, UV_ENOPROTOOPT when the group
  /// is not multicast, UV_EADDRINUSE for a duplicate join).
  int JoinMulticastGroup(const Endpoint& group, const std::string& interface_address = {});
  /// Leaves a group joined with the same pair. Not an error to leave twice on
  /// most kernels, but the returned code is the OS's, so check it if it matters.
  int LeaveMulticastGroup(const Endpoint& group, const std::string& interface_address = {});

  /// Default interface for *outgoing* multicast (IP_MULTICAST_IF). Unlike the
  /// membership call this takes the address the packets leave from; on a host
  /// with one NIC it is a no-op, with two it decides which way the traffic goes.
  int SetMulticastInterface(const std::string& interface_address);

  /// Kernel socket buffer (SO_SNDBUF / SO_RCVBUF), *not* the uvpp receive buffer
  /// above. |bytes| == 0 asks the OS for its default. Datagram sockets silently
  /// drop what does not fit, so this is the one to grow for bursts.
  int SetKernelSendBufferSize(std::size_t bytes);
  int SetKernelRecvBufferSize(std::size_t bytes);

  /// Bytes queued for sending (uv_udp_t::send_queue_size): what libuv accepted
  /// from Send() but the kernel has not taken yet.
  std::size_t SendQueueSize() const;
  /// Number of send requests still waiting (uv_udp_t::send_queue_count).
  std::size_t SendQueueCount() const;

  /// Applies |options| to the underlying socket (see uvpp/platform/socket_options.h):
  /// `broadcast`, buffers, `type_of_service`, `no_sig_pipe`, ... Needs the socket
  /// to exist (after Bind()/Connect()); UV_EBADF before that. `reuse_address` /
  /// `reuse_port` are bind-time knobs - pass them to `Bind(endpoint, flags)`.
  int SetOptions(const SocketOptions& options, SocketOptionsReport* report = nullptr);

  /// The raw socket, for setsockopt() (IP_ADD_MEMBERSHIP, SO_REUSEPORT, ...).
  int NativeSocket(uv_os_sock_t* socket) const noexcept;

  Endpoint Local() const;
  Endpoint Remote() const;

  /// Size of the per-socket receive buffer (default 64 KiB, the maximum UDP
  /// payload). Datagrams larger than this are truncated and reported as
  /// UV_EMSGSIZE.
  void SetRecvBufferSize(std::size_t bytes);

 private:
  Udp(Loop* loop, int* error) noexcept;

  static void OnAlloc(uv_handle_t* handle, std::size_t suggested_size, uv_buf_t* buf);
  static void OnRecv(uv_udp_t* handle, ssize_t nread, const uv_buf_t* buf, const sockaddr* addr,
                     unsigned flags);
  static void OnSend(uv_udp_send_t* request, int status);
};

}  // namespace uvpp

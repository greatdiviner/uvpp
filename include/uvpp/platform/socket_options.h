// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <uv.h>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace uvpp {

/// One knob, as a value - used for reporting what happened and for queries.
///
/// The enum exists so a batch apply can say *which* option failed instead of just
/// "setsockopt returned EINVAL". It is not the input format: setting goes through
/// `SocketOptions`, whose fields are `std::optional` (unset = do not touch).
enum class SocketOption {
  kReuseAddress,
  kExclusiveAddressUse,
  kReusePort,
  kIpv6Only,
  kNoDelay,
  kKeepAlive,
  kKeepAliveIdle,
  kKeepAliveInterval,
  kKeepAliveCount,
  kLinger,
  kSendBuffer,
  kRecvBuffer,
  kRecvLowWater,
  kSendLowWater,
  kBroadcast,
  kNoSigPipe,
  kUserTimeout,
  kTypeOfService,
  kFastOpen,
  kFastOpenConnect,
  kMaxSegment,
  kNotSentLowWater,
};

/// "kNoDelay" style text, for logs. Never null.
UVPP_API const char* SocketOptionName(SocketOption option) noexcept;

/// SO_LINGER: |enabled| with a non-zero |seconds| is "close() blocks until the
/// data is flushed, or the timeout expires"; that timeout is what turns a silently
/// dropped connection into a visible RST.
struct Linger {
  bool enabled = false;
  int seconds = 0;

  friend bool operator==(const Linger& a, const Linger& b) {
    return a.enabled == b.enabled && a.seconds == b.seconds;
  }
};

/// A set of socket options, declaratively: only the fields you assign are applied.
///
/// Portability is part of the contract. An option the platform cannot express is
/// reported as `UV_ENOTSUP` in the report **without stopping the rest of the
/// batch** - a server that wants SO_LINGER and TCP_USER_TIMEOUT should still get
/// the linger on Windows.
///
/// Two classes of option, and the difference matters:
///
///  * **bind-time**: `reuse_address`, `exclusive_address_use`, `reuse_port`,
///    `ipv6_only`. The kernel reads them when the socket is bound, so setting them
///    afterwards is accepted and has no effect. For uvpp handles use
///    `Tcp::Bind(endpoint, UV_TCP_REUSEPORT | UV_TCP_IPV6ONLY)` /
///    `Udp::Bind(endpoint, UV_UDP_REUSEADDR | UV_UDP_REUSEPORT)`, which is where
///    libuv already applies them; the fields exist here for sockets you create
///    yourself and for the query side.
///  * **any time**: everything else. On a listening socket they are inherited by
///    the connections it accepts (a kernel behaviour worth using: `no_delay` and
///    keep-alive tuning set once on the listener).
struct SocketOptions {
  // --- bind-time ------------------------------------------------------------
  std::optional<bool> reuse_address;          ///< SO_REUSEADDR
  std::optional<bool> exclusive_address_use;  ///< SO_EXCLUSIVEADDRUSE (Windows only)
  std::optional<bool> reuse_port;             ///< SO_REUSEPORT (POSIX only)
  std::optional<bool> ipv6_only;              ///< IPV6_V6ONLY

  // --- transport ------------------------------------------------------------
  std::optional<bool> no_delay;         ///< TCP_NODELAY
  std::optional<bool> keep_alive;       ///< SO_KEEPALIVE
  std::optional<int> keep_alive_idle;   ///< seconds before the first probe
  std::optional<int> keep_alive_interval;  ///< seconds between probes
  std::optional<int> keep_alive_count;     ///< failed probes before the socket dies
  std::optional<Linger> linger;            ///< SO_LINGER
  std::optional<int> user_timeout_ms;      ///< TCP_USER_TIMEOUT (Linux/Android)

  // --- buffers --------------------------------------------------------------
  std::optional<int> send_buffer;     ///< SO_SNDBUF, bytes (0 = let the OS decide)
  std::optional<int> recv_buffer;     ///< SO_RCVBUF, bytes
  std::optional<int> recv_low_water;  ///< SO_RCVLOWAT: readable() at this many bytes
  std::optional<int> send_low_water;  ///< SO_SNDLOWAT (Linux; macOS rejects it)

  // --- datagram / ipproto ---------------------------------------------------
  std::optional<bool> broadcast;    ///< SO_BROADCAST
  std::optional<bool> no_sig_pipe;  ///< SO_NOSIGPIPE (Apple); Linux uses MSG_NOSIGNAL
  std::optional<int> type_of_service;  ///< IP_TOS on v4, IPV6_TCLASS on v6

  // --- tuning beyond the portable set --------------------------------------
  std::optional<int> fast_open;          ///< TCP_FASTOPEN: listener backlog
  std::optional<bool> fast_open_connect;  ///< TCP_FASTOPEN_CONNECT: client 0-RTT SYN
  std::optional<int> max_segment;         ///< TCP_MAXSEG
  std::optional<int> not_sent_low_water;  ///< TCP_NOTSENT_LOWAT (Linux)

  /// How many options are requested (i.e. how many entries a report will hold).
  std::size_t size() const noexcept;

  /// True when nothing is set - Apply() then does nothing and returns 0.
  bool empty() const noexcept { return size() == 0; }
};

/// What one option did: `status == 0` applied, `UV_ENOTSUP` cannot be expressed on
/// this platform, anything else the translated `setsockopt` error.
struct OptionReport {
  SocketOption option = SocketOption::kNoDelay;
  int status = 0;
};

/// Per-option outcome of one Apply() call, in the order the options were applied.
class UVPP_API SocketOptionsReport {
 public:
  SocketOptionsReport() = default;

  bool empty() const noexcept { return entries_.empty(); }
  std::size_t size() const noexcept { return entries_.size(); }
  const std::vector<OptionReport>& entries() const noexcept { return entries_; }

  /// Status of |option|, or nullopt when that option was not requested.
  std::optional<int> Status(SocketOption option) const;

  /// True when |option| was requested and the result was UV_ENOTSUP.
  bool unsupported(SocketOption option) const;

  /// How many requested options were applied / refused as unsupported / failed
  /// for another reason.
  std::size_t applied() const noexcept;
  std::size_t unsupported_count() const noexcept;
  std::size_t failed() const noexcept;

  /// "applied 5, unsupported 1 (kUserTimeout), failed 0: ..." - one line for logs.
  std::string Summary() const;

 private:
  friend int ApplySocketOptions(uv_os_sock_t socket, const SocketOptions& options,
                                SocketOptionsReport* report);

  void Add(SocketOption option, int status);

  std::vector<OptionReport> entries_;
};

/// Applies |options| to |socket|.
///
/// Returns 0 when every requested option was applied, otherwise the status of the
/// **first** failure in the order below (which includes `UV_ENOTSUP`), after
/// making a best effort at the remaining ones. |report| (optional) receives one
/// entry per requested option, so a caller that cannot act on `UV_ENOTSUP` can
/// still tell which knob was refused and why.
///
/// Order: reuse_address, exclusive_address_use, reuse_port, ipv6_only, no_delay,
/// keep_alive (+ idle/interval/count), linger, send/recv buffer, recv/send low
/// water, broadcast, no_sig_pipe, user_timeout, type_of_service, fast_open,
/// fast_open_connect, max_segment, not_sent_low_water.
///
/// The socket must already exist (`uv_os_sock_t` from `Tcp::NativeSocket()` or
/// `Udp::NativeSocket()`; those succeed once the handle is bound or connected).
/// Thread safety is the OS's: `setsockopt` on a live socket is fine anywhere, but
/// getting the descriptor needs the loop thread - `Tcp::SetOptions()` wraps that.
UVPP_API int ApplySocketOptions(uv_os_sock_t socket, const SocketOptions& options,
                                SocketOptionsReport* report = nullptr);

/// Reads back one integer-valued option.
///
/// Returns `UV_ENOTSUP` for options that are not integer-shaped (`kLinger`, see
/// `GetLinger`) or not readable on this platform, and the translated `getsockopt`
/// error otherwise. Booleans come back as 0/1, buffers as the kernel's rounded
/// value (**not** the value you asked for: both Linux and Windows double it).
UVPP_API int GetSocketOption(uv_os_sock_t socket, SocketOption option, int* out);

/// Reads SO_LINGER.
UVPP_API int GetLinger(uv_os_sock_t socket, Linger* out);

}  // namespace uvpp

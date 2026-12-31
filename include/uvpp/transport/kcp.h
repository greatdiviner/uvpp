// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/features.h>

#if UVPP_HAS_KCP

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/kcp_wire.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace uvpp {

/// The ARQ engine speaks the same 29-byte header as every other KCP layer; the
/// layout (and its size constant) lives in `kcp_wire.h`, so there is exactly one
/// definition of it.

/// Tuning profiles, named exactly like kcptun's `-mode` because that is the
/// vocabulary operators already use when they say "we run fast2".
///
/// | mode     | nodelay | interval | fast_resend | no_congestion_control |
/// | -------- | ------- | -------- | ----------- | --------------------- |
/// | kNormal  | 0       | 40 ms    | 2           | yes                   |
/// | kFast    | 0       | 30 ms    | 2           | yes                   |
/// | kFast2   | 1       | 20 ms    | 2           | yes                   |
/// | kFast3   | 1       | 10 ms    | 2           | yes                   |
/// | kManual  | whatever `KcpOptions` says                            ||
///
/// `nodelay = 1` means: no delayed ACK (every ACK goes out immediately), the
/// retransmit timeout never backs off by doubling, and the minimum RTO drops to
/// 30 ms. `fast_resend = 2` means: retransmit a segment when two later segments
/// have been ACKed, without waiting for the RTO. Together those two are what
/// "aggressive retransmission" means in practice - and they are why KCP feels
/// fast on a lossy link and rude on a shared one.
enum class KcpMode {
  kNormal = 0,
  kFast = 1,
  kFast2 = 2,
  kFast3 = 3,
  kManual = 4,
};

/// Human readable mode name ("fast3"), for logs and CLI flags.
UVPP_API std::string_view KcpModeName(KcpMode mode) noexcept;

/// Everything the ARQ state machine needs. Values out of ikcp's accepted range
/// are clamped (never rejected) at `KcpConn::Create`, because a config that a
/// user typed by hand should degrade, not fail to start.
struct KcpOptions {
  /// 64-bit conversation id (PLAN-CONV64 v1.0; nonzero). Both ends must agree;
  /// the listener demuxes incoming 29-byte v2 frame headers by it, so it doubles
  /// as the session key on a shared socket. 0 is rejected. There is no 32-bit
  /// KCP conv path or v1 compatibility mode: every KCP datagram uses the
  /// 29-byte header (conv64 | ctrl | cmd | frg | wnd | ts | sn | una | len).
  std::uint64_t conv = 1;

  /// Path MTU. 1200 is the safe default: it survives IPv6's 1280 minimum after
  /// the UDP/IPv6 headers, PPPoE, and most tunnels; ikcp stores `mtu - 29` as MSS.
  int mtu = 1200;

  /// Segment windows. 1024 is kcptun's default and roughly 1 MB in flight at
  /// MTU 1200 - enough to keep a 100 ms RTT link busy at ~80 Mbit/s.
  int send_window = 1024;
  int recv_window = 1024;

  KcpMode mode = KcpMode::kFast;

  // Only read when `mode == kManual`; otherwise `Preset` fills them.
  int nodelay = 0;
  int interval_ms = 30;
  int fast_resend = 2;

  /// kcptun sets this in every profile. See the class comment on `KcpConn` for
  /// when turning it off is the right call.
  bool no_congestion_control = true;

  /// Floor for the retransmit timeout. nodelay=1 already implies 30 ms.
  int min_rto_ms = 30;

  /// Give up after this many consecutive retransmit rounds of the same segment.
  int dead_link = 20;

  /// `stream = 1`: the receiver concatenates segments into a byte stream (what a
  /// `Stream` wants). `stream = 0`: every `Send` keeps its message boundary, and
  /// `Recv` returns whole messages - the shape a datagram-ish protocol wants.
  bool stream_mode = true;

  /// Refuse to queue more than this many segments ahead of the send window, so a
  /// writer that ignores backpressure cannot grow the queue without bound.
  /// 0 means "same as send_window".
  int max_queued_segments = 0;

  /// Fill nodelay/interval/fast_resend/nc from |mode|. For `kManual` the fields
  /// are left exactly as they are.
  static KcpOptions Preset(KcpMode mode);
};

/// Name used by everything before 3.21.0. Kept so existing code compiles; new
/// code should say `KcpOptions`, because every other knobs struct in the library
/// is `XxxOptions` (docs/DESIGN.md, "Entry-point contract").

/// A snapshot of the ARQ state, cheap enough to log once a second.
struct KcpStats {
  std::uint32_t rtt_ms = 0;      ///< last measured round trip
  std::uint32_t srtt_ms = 0;     ///< smoothed round trip
  std::uint32_t rto_ms = 0;      ///< current retransmit timeout
  std::uint32_t cwnd = 0;        ///< congestion window in segments (0 when nc)
  std::uint32_t snd_wnd = 0;     ///< our send window
  std::uint32_t rcv_wnd = 0;     ///< our receive window
  std::uint32_t remote_wnd = 0;  ///< peer's advertised window
  std::uint32_t snd_queued = 0;  ///< segments waiting for the window
  std::uint32_t snd_buffered = 0;///< segments sent, not yet ACKed
  std::uint32_t rcv_queued = 0;  ///< segments waiting for the reader
  std::uint32_t rcv_buffered = 0;///< segments received out of order
  std::uint32_t waitsnd = 0;     ///< snd_queued + snd_buffered: what `Send` must drain
  /// Monotone retransmit counter: the increase of `sum(xmit) - nsnd_buf` seen so
  /// far. It never double counts, and because ikcp drops a segment from `snd_buf`
  /// once it is ACKed, it can under-report - a floor, which is the safe direction
  /// for an alarm threshold.
  std::uint32_t retransmits = 0;
  std::uint64_t datagrams_sent = 0;
  std::uint64_t datagrams_received = 0;
  std::uint64_t bytes_sent = 0;      ///< payload handed to the ARQ
  std::uint64_t bytes_received = 0;  ///< payload delivered to the reader
  bool no_congestion_control = false;
  bool dead = false;             ///< dead_link reached: the peer is gone
};

/// One KCP endpoint: the ARQ state machine, without a socket.
///
/// Why socket-free: KCP is an algorithm over a lossy datagram pipe, and the pipe
/// can be a `Udp`, a relay, a recorded trace, or - most useful of all - a
/// simulated link inside a test. `OutputFn` is the only egress, so a 30% loss
/// test runs in microseconds, deterministically, with no kernel in the loop.
/// `KcpStream` (in `uvpp/transport/kcp_stream.h`) is the thin glue that points `OutputFn`
/// at a `Udp` and drives `Update` from a timer.
///
///     auto conn = uvpp::KcpConn::Create(uvpp::KcpOptions::Preset(uvpp::KcpMode::kFast3));
///     conn->SetOutput([&](std::span<const std::uint8_t> dg) {
///       socket->SendTo(peer, std::string_view((const char*)dg.data(), dg.size()));
///       return 0;
///     });
///     conn->Send(payload);              // queues, may flush immediately
///     conn->Update(uvpp::MonotonicNanos());
///
/// Thread rules: one connection belongs to one thread (the one driving
/// `Update`). Nothing here is thread safe, and nothing here needs to be.
class UVPP_API KcpConn {
 public:
  /// Hands one datagram to the transport. Must return 0 on success or a negative
  /// libuv error code; a failing output means the datagram is lost, which KCP
  /// already knows how to survive.
  using OutputFn = std::function<int(std::span<const std::uint8_t> datagram)>;

  /// Returns null and writes the negative code to |error| when ikcp cannot
  /// allocate. |config| is clamped to ikcp's accepted ranges.
  static std::unique_ptr<KcpConn> Create(const KcpOptions& config, int* error = nullptr);

  ~KcpConn();
  KcpConn(const KcpConn&) = delete;
  KcpConn& operator=(const KcpConn&) = delete;

  /// The egress hook. Set it before the first `Update`/`Send`; an unset hook
  /// makes every flush a no-op (the data stays queued, which is what a test that
  /// only exercises the receiving side wants).
  void SetOutput(OutputFn output);

  const KcpOptions& config() const noexcept;
  std::uint64_t conv() const noexcept;

  /// Feeds one datagram from the peer. Returns 0, `UV_EINVAL` (not a KCP
  /// datagram), `UV_EMSGSIZE` (larger than our MTU allows), or `UV_ENOBUFS`
  /// (peer exceeded our receive window - the datagram is dropped, which is what
  /// the protocol expects).
  int Input(std::span<const std::uint8_t> datagram);

  /// Queues bytes for the peer. Returns how many were accepted; less than asked
  /// means the queue is full and the caller must wait (`Waitsnd()`) - this is the
  /// backpressure signal, and treating it as "wrote everything" is how a proxy
  /// turns a slow link into an OOM.
  Result<std::size_t> Send(std::span<const std::uint8_t> bytes);

  /// Size of the next readable message, 0 when nothing is queued, -1 for a
  /// non-stream message that was fragmented (only possible in stream_mode=0 with
  /// a peer that reassembled differently - treat it as a protocol error).
  std::ptrdiff_t PeekSize() const;

  /// Copies the next message into |out|. Returns its size, 0 when nothing is
  /// queued, or a negative libuv code.
  std::ptrdiff_t Recv(std::vector<std::uint8_t>* out);

  /// Drives the state machine: flush pending ACKs and retransmissions, advance
  /// timers. Pass `MonotonicNanos()` - the same time base as every other uvpp
  /// deadline - every `interval_ms` and after each `Input`, or use `Check()` to
  /// learn when the next call is actually needed. (ikcp's 32-bit millisecond
  /// clock is derived internally; its wraparound is handled there.)
  void Update(std::uint64_t now_nanos);

  /// Absolute nanosecond time (same base as `Update`) at which the next `Update`
  /// has work to do. Compare with "now" and arm a timer for the difference;
  /// a return value in the past means "call it now".
  std::uint64_t Check(std::uint64_t now_nanos) const;

  /// Segments not yet ACKed (queued + in flight): the backpressure gauge.
  std::uint32_t Waitsnd() const;

  /// Segments the peer may still accept on top of what we have in flight.
  std::uint32_t RemoteWindow() const;

  KcpStats Stats() const;

  /// Runtime retuning, the same knobs kcptun exposes through its flags.
  int SetNoDelay(int nodelay, int interval_ms, int fast_resend, bool no_congestion_control);
  int SetWindow(int send_window, int recv_window);
  int SetMtu(int mtu);
  /// 当前 MTU（字节，含 KCP 头）。
  int Mtu() const;
  int SetMinRto(int min_rto_ms);
  int SetDeadLink(int dead_link);
  int SetStreamMode(bool stream_mode);
  /// Applies a preset (or the manual fields) in one call.
  int ApplyMode(const KcpOptions& config);

 private:
  explicit KcpConn(const KcpOptions& config);

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace uvpp

#endif  // UVPP_HAS_KCP

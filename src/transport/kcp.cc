// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/kcp.h>

#include <uvpp/core/util/codec.h>

#include <uvpp/core/error.h>

#include <uv.h>

#include <algorithm>
#include <cstring>
#include <utility>

// The vendored ARQ. Kept in third_party/kcp so its provenance stays visible;
// every field uvpp touches that has no setter (stream, dead_link, rx_minrto) is
// documented in DESIGN.md 17.24 as "public struct, deliberately".
extern "C" {
#include "ikcp.h"
}

namespace uvpp {
namespace {

constexpr std::uint32_t kMs = 1000000;
constexpr int kMinIntervalMs = 10;   // ikcp clamps to this; ikcp_update assumes it
constexpr int kMinMtu = 50;          // IKCP_MTU_DEF-based floor in ikcp_setmtu
constexpr int kMaxWindow = 65535;

std::uint32_t ToKcpMs(std::uint64_t now_nanos) {
  return static_cast<std::uint32_t>(now_nanos / kMs);
}

}  // namespace

std::string_view KcpModeName(KcpMode mode) noexcept {
  switch (mode) {
    case KcpMode::kNormal: return "normal";
    case KcpMode::kFast:   return "fast";
    case KcpMode::kFast2:  return "fast2";
    case KcpMode::kFast3:  return "fast3";
    case KcpMode::kManual: return "manual";
  }
  return "manual";
}

KcpOptions KcpOptions::Preset(KcpMode mode) {
  KcpOptions config;
  config.mode = mode;
  switch (mode) {
    case KcpMode::kNormal: config.nodelay = 0; config.interval_ms = 40; config.fast_resend = 2; break;
    case KcpMode::kFast:   config.nodelay = 0; config.interval_ms = 30; config.fast_resend = 2; break;
    case KcpMode::kFast2:  config.nodelay = 1; config.interval_ms = 20; config.fast_resend = 2; break;
    case KcpMode::kFast3:  config.nodelay = 1; config.interval_ms = 10; config.fast_resend = 2; break;
    case KcpMode::kManual: break;
  }
  config.no_congestion_control = true;
  return config;
}

struct KcpConn::Impl {
  ikcpcb* kcp = nullptr;
  KcpOptions config;
  std::uint64_t conv = 0;
  OutputFn output;

  // Cumulative retransmissions. ikcp keeps `xmit` per segment but the segment
  // disappears from snd_buf once it is ACKed, so summing live segments only ever
  // tells you about the packets still in flight. What an operator wants is "how
  // many extra copies did this link cost me", so the deltas of
  // `sum(xmit) - nsnd_buf` are accumulated here (a segment joining the buffer
  // adds 1 to both sides, a retransmission adds only to the left, a removal only
  // to the right).
  mutable std::uint32_t retransmits = 0;
  mutable std::uint32_t extra_xmit_seen = 0;

  std::uint64_t datagrams_sent = 0;
  std::uint64_t datagrams_received = 0;
  std::uint64_t bytes_sent = 0;
  std::uint64_t bytes_received = 0;

  static int Trampoline(const char* buf, int len, ikcpcb* /*kcp*/, void* user) {
    auto* self = static_cast<Impl*>(user);
    if (self == nullptr || self->output == nullptr) {
      return 0;  // no sink: the flush is dropped, exactly as if the NIC said no
    }
    if (buf == nullptr || len <= 0) {
      return 0;
    }
    // The kernel may pack several segments into one flush buffer. One datagram is
    // one frame, so split on 29 + len boundaries and invoke the caller once per
    // frame; a malformed tail is dropped rather than forwarded. The header is
    // decoded by the shared wire codec - a hand-written offset here is how a
    // layout change silently starts dropping large packets.
    const auto* p = reinterpret_cast<const std::uint8_t*>(buf);
    int remaining = len;
    int rc = 0;
    while (remaining >= static_cast<int>(kKcpWireHeaderSize)) {
      KcpWireHeader header;
      if (!DecodeKcpWireHeader(std::span<const std::uint8_t>(
                                   p, static_cast<std::size_t>(remaining)),
                               &header)) {
        break;
      }
      const std::size_t frame_len = kKcpWireHeaderSize + static_cast<std::size_t>(header.len);
      if (frame_len > static_cast<std::size_t>(remaining)) {
        break;
      }
      ++self->datagrams_sent;
      const int out_rc = self->output(std::span<const std::uint8_t>(p, frame_len));
      if (out_rc < 0 && rc == 0) {
        rc = out_rc;
      }
      p += frame_len;
      remaining -= static_cast<int>(frame_len);
    }
    return rc < 0 ? rc : 0;
  }

  int Apply() {
    // Order matters only in that ikcp_nodelay clamps interval to >= 10 and
    // rewrites rx_minrto; set the floor after it.
    ikcp_nodelay(kcp, config.nodelay ? 1 : 0, std::max(config.interval_ms, kMinIntervalMs),
                 std::max(config.fast_resend, 0), config.no_congestion_control ? 1 : 0);
    kcp->rx_minrto = static_cast<IINT32>(std::max(config.min_rto_ms, 10));
    kcp->dead_link = static_cast<IUINT32>(std::max(config.dead_link, 1));
    kcp->stream = config.stream_mode ? 1 : 0;
    return ikcp_wndsize(kcp, config.send_window, config.recv_window);
  }

  void RefreshRetransmits() const {
    if (kcp == nullptr) {
      return;
    }
    std::uint64_t xmit_sum = 0;
    for (iqueue_head* node = kcp->snd_buf.next; node != &kcp->snd_buf; node = node->next) {
      xmit_sum += reinterpret_cast<IKCPSEG*>(node)->xmit;
    }
    const std::uint64_t extra = xmit_sum >= kcp->nsnd_buf ? xmit_sum - kcp->nsnd_buf : 0;
    if (extra > extra_xmit_seen) {
      retransmits += static_cast<std::uint32_t>(extra - extra_xmit_seen);
    }
    extra_xmit_seen = static_cast<std::uint32_t>(extra);
  }

  std::uint32_t QueueLimit() const {
    const int limit = config.max_queued_segments > 0 ? config.max_queued_segments : config.send_window;
    return static_cast<std::uint32_t>(std::max(limit, 1));
  }
};

KcpConn::KcpConn(const KcpOptions& config) : impl_(std::make_unique<Impl>()) {
  impl_->config = config;
}

KcpConn::~KcpConn() {
  if (impl_ && impl_->kcp != nullptr) {
    ikcp_release(impl_->kcp);
    impl_->kcp = nullptr;
  }
}

std::unique_ptr<KcpConn> KcpConn::Create(const KcpOptions& config, int* error) {
  if (error != nullptr) {
    *error = 0;
  }
  const std::uint64_t conv = config.conv;
  if (conv == 0) {
    if (error != nullptr) {
      *error = UV_EINVAL;
    }
    return nullptr;
  }

  KcpOptions clamped = config;
  if (clamped.mode != KcpMode::kManual) {
    const KcpOptions preset = KcpOptions::Preset(clamped.mode);
    clamped.nodelay = preset.nodelay;
    clamped.interval_ms = preset.interval_ms;
    clamped.fast_resend = preset.fast_resend;
    clamped.no_congestion_control = preset.no_congestion_control;
  }
  clamped.mtu = std::clamp(clamped.mtu, kMinMtu, 65535);
  clamped.send_window = std::clamp(clamped.send_window, 1, kMaxWindow);
  clamped.recv_window = std::clamp(clamped.recv_window, 1, kMaxWindow);
  clamped.interval_ms = std::max(clamped.interval_ms, kMinIntervalMs);
  clamped.fast_resend = std::clamp(clamped.fast_resend, 0, 255);

  auto conn = std::unique_ptr<KcpConn>(new KcpConn(clamped));
  conn->impl_->conv = conv;
  ikcpcb* kcp = ikcp_create(conv, conn->impl_.get());
  if (kcp == nullptr) {
    if (error != nullptr) {
      *error = UV_ENOMEM;
    }
    return nullptr;
  }
  conn->impl_->kcp = kcp;
  ikcp_setoutput(kcp, &Impl::Trampoline);
  // ikcp_setmtu reallocates the output buffer, so it goes before the first flush.
  ikcp_setmtu(kcp, clamped.mtu);
  if (conn->impl_->Apply() < 0) {
    if (error != nullptr) {
      *error = UV_EINVAL;
    }
    return nullptr;  // conn's destructor releases the control block
  }
  return conn;
}

void KcpConn::SetOutput(OutputFn output) { impl_->output = std::move(output); }

const KcpOptions& KcpConn::config() const noexcept { return impl_->config; }

std::uint64_t KcpConn::conv() const noexcept { return impl_->conv; }

int KcpConn::Input(std::span<const std::uint8_t> datagram) {
  ++impl_->datagrams_received;
  const int rc = ikcp_input(impl_->kcp, reinterpret_cast<const char*>(datagram.data()),
                             static_cast<long>(datagram.size()));
  switch (rc) {
    case 0: return 0;
    case -1: return UV_EPROTO;  // short / wrong conv
    case -2: return UV_EINVAL;  // truncated payload
    case -3: return UV_EPROTO;  // invalid cmd
    case -4: return UV_EPROTO;  // reserved ctrl bits non-zero
    default: return UV_EINVAL;
  }
}

Result<std::size_t> KcpConn::Send(std::span<const std::uint8_t> bytes) {
  if (bytes.empty()) {
    return std::size_t{0};
  }
  const std::uint32_t waitsnd = static_cast<std::uint32_t>(ikcp_waitsnd(impl_->kcp));
  const std::uint32_t limit = impl_->QueueLimit();
  if (waitsnd >= limit) {
    return std::size_t{0};  // full: caller waits, we do not grow past the cap
  }
  // Accept whole messages up to what the queue can hold. The mss is the real
  // accounting unit inside ikcp, so converting the remaining segment budget to
  // bytes is exact for stream mode and a safe upper bound for message mode.
  const std::uint32_t room_segments = limit - waitsnd;
  std::size_t room_bytes = static_cast<std::size_t>(room_segments) * impl_->kcp->mss;
  // ikcp has a second, harder cap: one ikcp_send() may not need IKCP_WND_RCV
  // segments, and it answers -2 when it would. That constant lives in ikcp.c
  // (a `const`, not a macro - ikcp.c:37), so it is mirrored here: 128 segments,
  // i.e. 127 whole ones plus what the odd tail needs.
  constexpr std::size_t kIkcpSegmentsPerSend = 127;
  room_bytes = std::min(room_bytes, kIkcpSegmentsPerSend * static_cast<std::size_t>(impl_->kcp->mss));
  const std::size_t take = std::min(bytes.size(), room_bytes);
  if (take == 0) {
    return std::size_t{0};
  }
  if (!impl_->config.stream_mode && take < bytes.size()) {
    // Message mode: half a message is worse than waiting - the peer would read a
    // truncated record with no way to tell.
    return std::size_t{0};
  }
  const int rc = ikcp_send(impl_->kcp, reinterpret_cast<const char*>(bytes.data()),
                           static_cast<int>(take));
  if (rc < 0) {
    return Error(rc == -2 ? UV_EINVAL : UV_ENOMEM);
  }
  impl_->bytes_sent += take;
  return take;
}

std::ptrdiff_t KcpConn::PeekSize() const { return ikcp_peeksize(impl_->kcp); }

std::ptrdiff_t KcpConn::Recv(std::vector<std::uint8_t>* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  // ikcp_peeksize() answers -1 for "nothing queued" *and* for "a message whose
  // fragments have not all arrived", so the queue depth is what tells them apart:
  // an empty queue is a clean 0, a partial message is "try again later".
  if (impl_->kcp->nrcv_que == 0) {
    out->clear();
    return 0;
  }
  const int size = ikcp_peeksize(impl_->kcp);
  if (size <= 0) {
    out->clear();
    return UV_EAGAIN;  // fragments still missing: call again after more Input
  }
  out->resize(static_cast<std::size_t>(size));
  const int rc = ikcp_recv(impl_->kcp, reinterpret_cast<char*>(out->data()), size);
  if (rc < 0) {
    out->clear();
    return rc == -2 ? UV_EAGAIN : UV_EINVAL;
  }
  out->resize(static_cast<std::size_t>(rc));
  impl_->bytes_received += static_cast<std::uint64_t>(rc);
  return rc;
}

void KcpConn::Update(std::uint64_t now_nanos) {
  // Sample before the flush: that is the moment the counters move.
  impl_->RefreshRetransmits();
  ikcp_update(impl_->kcp, ToKcpMs(now_nanos));
  impl_->RefreshRetransmits();
}

std::uint64_t KcpConn::Check(std::uint64_t now_nanos) const {
  const std::uint32_t next_ms = ikcp_check(impl_->kcp, ToKcpMs(now_nanos));
  // ikcp answers in its own 32-bit millisecond clock; rebuild an absolute
  // nanosecond instant on the same epoch the caller is using, keeping the
  // wraparound in the low 32 bits.
  const std::uint64_t now_ms = now_nanos / kMs;
  const std::uint64_t now32 = static_cast<std::uint32_t>(now_ms);
  const std::uint64_t delta = static_cast<std::uint32_t>(next_ms - static_cast<std::uint32_t>(now32));
  return (now_ms + delta) * kMs;
}

std::uint32_t KcpConn::Waitsnd() const { return static_cast<std::uint32_t>(ikcp_waitsnd(impl_->kcp)); }

std::uint32_t KcpConn::RemoteWindow() const { return static_cast<std::uint32_t>(impl_->kcp->rmt_wnd); }

KcpStats KcpConn::Stats() const {
  const ikcpcb* kcp = impl_->kcp;
  KcpStats stats;
  // ikcp keeps only the smoothed value (rx_srtt) and its variance; there is no
  // "last sample" field, so rtt_ms mirrors srtt_ms rather than pretending to be
  // something else.
  stats.rtt_ms = static_cast<std::uint32_t>(std::max(kcp->rx_srtt, 0));
  stats.srtt_ms = stats.rtt_ms;
  stats.rto_ms = static_cast<std::uint32_t>(std::max(kcp->rx_rto, 0));
  stats.cwnd = kcp->cwnd;
  stats.snd_wnd = kcp->snd_wnd;
  stats.rcv_wnd = kcp->rcv_wnd;
  stats.remote_wnd = kcp->rmt_wnd;
  stats.snd_queued = kcp->nsnd_que;
  stats.snd_buffered = kcp->nsnd_buf;
  stats.rcv_queued = kcp->nrcv_que;
  stats.rcv_buffered = kcp->nrcv_buf;
  stats.waitsnd = stats.snd_queued + stats.snd_buffered;
  stats.datagrams_sent = impl_->datagrams_sent;
  stats.datagrams_received = impl_->datagrams_received;
  stats.bytes_sent = impl_->bytes_sent;
  stats.bytes_received = impl_->bytes_received;
  stats.no_congestion_control = kcp->nocwnd != 0;
  stats.dead = kcp->state != 0;

  impl_->RefreshRetransmits();
  stats.retransmits = impl_->retransmits;
  return stats;
}

int KcpConn::SetNoDelay(int nodelay, int interval_ms, int fast_resend, bool no_congestion_control) {
  impl_->config.nodelay = nodelay ? 1 : 0;
  impl_->config.interval_ms = std::max(interval_ms, kMinIntervalMs);
  impl_->config.fast_resend = std::clamp(fast_resend, 0, 255);
  impl_->config.no_congestion_control = no_congestion_control;
  impl_->config.mode = KcpMode::kManual;  // an explicit call wins over the preset
  return impl_->Apply();
}

int KcpConn::SetWindow(int send_window, int recv_window) {
  impl_->config.send_window = std::clamp(send_window, 1, kMaxWindow);
  impl_->config.recv_window = std::clamp(recv_window, 1, kMaxWindow);
  return ikcp_wndsize(impl_->kcp, impl_->config.send_window, impl_->config.recv_window);
}

int KcpConn::SetMtu(int mtu) {
  impl_->config.mtu = std::clamp(mtu, kMinMtu, 65535);
  return ikcp_setmtu(impl_->kcp, impl_->config.mtu);
}

int KcpConn::Mtu() const { return impl_->config.mtu; }

int KcpConn::SetMinRto(int min_rto_ms) {
  impl_->config.min_rto_ms = std::max(min_rto_ms, 10);
  impl_->kcp->rx_minrto = static_cast<IINT32>(impl_->config.min_rto_ms);
  return 0;
}

int KcpConn::SetDeadLink(int dead_link) {
  impl_->config.dead_link = std::max(dead_link, 1);
  impl_->kcp->dead_link = static_cast<IUINT32>(impl_->config.dead_link);
  return 0;
}

int KcpConn::SetStreamMode(bool stream_mode) {
  impl_->config.stream_mode = stream_mode;
  impl_->kcp->stream = stream_mode ? 1 : 0;
  return 0;
}

int KcpConn::ApplyMode(const KcpOptions& config) {
  impl_->config.mode = config.mode;
  if (config.mode != KcpMode::kManual) {
    const KcpOptions preset = KcpOptions::Preset(config.mode);
    impl_->config.nodelay = preset.nodelay;
    impl_->config.interval_ms = preset.interval_ms;
    impl_->config.fast_resend = preset.fast_resend;
    impl_->config.no_congestion_control = preset.no_congestion_control;
  } else {
    impl_->config.nodelay = config.nodelay ? 1 : 0;
    impl_->config.interval_ms = std::max(config.interval_ms, kMinIntervalMs);
    impl_->config.fast_resend = std::clamp(config.fast_resend, 0, 255);
    impl_->config.no_congestion_control = config.no_congestion_control;
  }
  impl_->config.min_rto_ms = std::max(config.min_rto_ms, 10);
  impl_->config.dead_link = std::max(config.dead_link, 1);
  impl_->config.stream_mode = config.stream_mode;
  impl_->config.max_queued_segments = config.max_queued_segments;
  const int rc = impl_->Apply();
  SetMinRto(impl_->config.min_rto_ms);
  SetDeadLink(impl_->config.dead_link);
  SetStreamMode(impl_->config.stream_mode);
  return rc;
}

}  // namespace uvpp

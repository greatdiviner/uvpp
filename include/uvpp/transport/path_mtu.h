// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/clock.h>
#include <uvpp/core/export.h>
#if UVPP_HAS_KCP
#include <uvpp/transport/kcp_stream.h>
#endif  // UVPP_HAS_KCP
#include <uvpp/core/result.h>
#include <uvpp/transport/udp.h>

#include <cstddef>
#include <cstdint>
#include <optional>

namespace uvpp {
namespace net {

/// 路径 MTU 探测控制器（DF 探测 + 阶梯回退 + 闲时门控）。
///
/// 它不自己建 socket：调用方在业务空闲时通过 `NextProbe(now)` 取下一档探测尺寸，
/// 用带 DF 的 UDP socket（`SetDontFragment(socket, true)`）发送一个该尺寸的探测报文；
/// 成功（收到对端应答）调 `OnProbeResult(size, true, now)`，超时/EMSGSIZE 调
/// `OnProbeResult(size, false, now)`。失败立即按 `step` 阶梯下调 `current_mtu()`
/// （防止 PMTU 黑洞继续丢大包），直到某档成功或降到 `min_mtu`。
///
/// 探测只在 `now - last_activity >= idle_gate_nanos` 时放行，且两次探测至少间隔
/// `probe_interval_nanos`；有业务流量时 `NextProbe` 返回 nullopt 并累加
/// `idle_deferred`，避免探测报文与业务抢带宽或在拥塞时误判。
struct UVPP_API PathMtuOptions {
  /// 起始 MTU（字节，UDP 载荷/可用 KCP MTU 口径）。默认 1500。
  std::size_t initial_mtu = 1500;
  /// 回退下限。默认 576。
  std::size_t min_mtu = 576;
  /// 每档回退步长。默认 20。
  std::size_t step = 20;
  /// 业务空闲多久才允许发探测（纳秒）。默认 2 秒。
  std::uint64_t idle_gate_nanos = 2'000'000'000ULL;
  /// 两次探测的最小间隔（纳秒）。默认 200 毫秒。
  std::uint64_t probe_interval_nanos = 200'000'000ULL;
};

struct UVPP_API PathMtuStats {
  std::uint64_t probes_sent = 0;
  std::uint64_t probes_succeeded = 0;
  std::uint64_t probes_failed = 0;
  std::uint64_t fallback_steps = 0;
  std::uint64_t idle_deferred = 0;
  std::uint64_t blackholes = 0;
};

class UVPP_API PathMtu {
 public:
  static Result<PathMtu> Create(PathMtuOptions options = {});

  /// 记录一次业务流量：重置空闲计时，探测会被推迟到再次空闲之后。
  void OnActivity(std::uint64_t now_nanos = MonotonicNanos()) noexcept;
  /// 当前是否允许发探测（空闲且已过探测间隔）。
  bool Idle(std::uint64_t now_nanos = MonotonicNanos()) const noexcept;

  /// 下一档待探测尺寸；收敛、未空闲或未到间隔时返回 nullopt。
  /// 未空闲时每次调用累加 `idle_deferred`。
  std::optional<std::size_t> NextProbe(std::uint64_t now_nanos = MonotonicNanos());

  /// 上报 `NextProbe` 返回尺寸的探测结果：成功确认该档 MTU；失败按步长阶梯回退。
  void OnProbeResult(std::size_t probe_size, bool success,
                     std::uint64_t now_nanos = MonotonicNanos());

  /// 当前生效 MTU（失败时已立即下调，供发送侧马上使用）。
  std::size_t current_mtu() const noexcept { return current_mtu_; }
  /// 已确认可用的最大 MTU；尚未成功探测过为 0。
  std::size_t confirmed_mtu() const noexcept { return confirmed_mtu_; }
  /// 是否已收敛（确认成功或降到下限仍失败）。
  bool converged() const noexcept { return converged_; }
  /// 是否曾探测失败并触发回退（疑似 PMTU 黑洞/隧道压缩）。
  bool blackhole_detected() const noexcept { return blackhole_detected_; }
  std::size_t candidate_mtu() const noexcept { return candidate_mtu_; }
  const PathMtuStats& stats() const noexcept { return stats_; }

#if UVPP_HAS_KCP
  /// 把当前 MTU 应用到一条 KCP 会话语义（`KcpStream::SetMtu`），返回其返回码。
  int Apply(KcpStream& stream) const;
#endif  // UVPP_HAS_KCP

 private:
  PathMtu() = default;

  PathMtuOptions options_;
  std::size_t current_mtu_ = 0;
  std::size_t candidate_mtu_ = 0;
  std::size_t confirmed_mtu_ = 0;
  bool converged_ = false;
  bool blackhole_detected_ = false;
  std::uint64_t last_activity_ = 0;
  std::uint64_t next_probe_at_ = 0;
  PathMtuStats stats_;
};

/// 在 UDP socket 上开启/关闭 DF（Don't Fragment）。POSIX 使用
/// IP_MTU_DISCOVER/IP_DONTFRAG，Windows 使用 IP_DONTFRAGMENT；平台不支持返回
/// `UV_ENOTSUP`，socket 非法返回 `UV_EBADF`。
UVPP_API int SetDontFragment(Udp& socket, bool enable) noexcept;

}  // namespace net
}  // namespace uvpp

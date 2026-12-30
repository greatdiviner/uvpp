// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/path_mtu.h>

#include <algorithm>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace uvpp {
namespace net {

Result<PathMtu> PathMtu::Create(PathMtuOptions options) {
  if (options.min_mtu < 64 || options.initial_mtu < options.min_mtu || options.step == 0 ||
      options.idle_gate_nanos == 0 || options.probe_interval_nanos == 0) {
    return Error(UV_EINVAL);
  }
  PathMtu mtu;
  mtu.options_ = options;
  mtu.current_mtu_ = options.initial_mtu;
  mtu.candidate_mtu_ = options.initial_mtu;
  mtu.last_activity_ = 0;
  mtu.next_probe_at_ = 0;
  return mtu;
}

void PathMtu::OnActivity(std::uint64_t now_nanos) noexcept { last_activity_ = now_nanos; }

bool PathMtu::Idle(std::uint64_t now_nanos) const noexcept {
  if (converged_) return false;
  if (now_nanos < next_probe_at_) return false;
  return last_activity_ == 0 || now_nanos - last_activity_ >= options_.idle_gate_nanos;
}

std::optional<std::size_t> PathMtu::NextProbe(std::uint64_t now_nanos) {
  if (converged_) return std::nullopt;
  if (now_nanos < next_probe_at_) return std::nullopt;
  if (last_activity_ != 0 && now_nanos - last_activity_ < options_.idle_gate_nanos) {
    ++stats_.idle_deferred;
    return std::nullopt;
  }
  next_probe_at_ = now_nanos + options_.probe_interval_nanos;
  ++stats_.probes_sent;
  return candidate_mtu_;
}

void PathMtu::OnProbeResult(std::size_t probe_size, bool success, std::uint64_t now_nanos) {
  (void)now_nanos;
  if (converged_) return;
  if (success) {
    ++stats_.probes_succeeded;
    confirmed_mtu_ = probe_size;
    current_mtu_ = probe_size;
    candidate_mtu_ = probe_size;
    converged_ = true;
    return;
  }
  ++stats_.probes_failed;
  blackhole_detected_ = true;
  ++stats_.blackholes;
  if (probe_size <= options_.min_mtu) {
    current_mtu_ = options_.min_mtu;
    candidate_mtu_ = options_.min_mtu;
    converged_ = true;
    return;
  }
  ++stats_.fallback_steps;
  const std::size_t next =
      probe_size > options_.step ? probe_size - options_.step : options_.min_mtu;
  candidate_mtu_ = std::max(options_.min_mtu, next);
  current_mtu_ = candidate_mtu_;
}

int PathMtu::Apply(KcpStream& stream) const {
#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
  return stream.SetMtu(static_cast<int>(current_mtu_));
#else
  // Trim build (`-DUVPP_KCP=OFF`): there is no KCP MTU to set.
  (void)stream;
  return UV_ENOTSUP;
#endif
}

int SetDontFragment(Udp& socket, bool enable) noexcept {
  uv_os_sock_t fd = -1;
  if (socket.NativeSocket(&fd) < 0 || fd == -1) return UV_EBADF;
  const int on = enable ? 1 : 0;
#if defined(_WIN32)
  // Windows 的 IP_DONTFRAGMENT 是布尔选项（IPPROTO_IP 级别）。
  constexpr int kDontFragment = 14;
  if (setsockopt(fd, IPPROTO_IP, kDontFragment, reinterpret_cast<const char*>(&on),
                 sizeof(on)) != 0) {
    return UV_ENOTSUP;
  }
  return 0;
#elif defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DO)
  // Linux：IP_PMTUDISC_DO 强制 DF；关闭时恢复内核默认 WANT。
  (void)on;
  const int mode = enable ? IP_PMTUDISC_DO : IP_PMTUDISC_WANT;
  if (setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &mode, sizeof(mode)) != 0) {
    return UV_ENOTSUP;
  }
  return 0;
#elif defined(IP_DONTFRAG)
  if (setsockopt(fd, IPPROTO_IP, IP_DONTFRAG, &on, sizeof(on)) != 0) {
    return UV_ENOTSUP;
  }
  return 0;
#else
  (void)fd;
  (void)on;
  return UV_ENOTSUP;
#endif
}

}  // namespace net
}  // namespace uvpp

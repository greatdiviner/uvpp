// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/platform/socket_options.h>

#include <cerrno>
#include <cstddef>
#include <cstring>

#include <uvpp/core/error.h>

#if defined(_WIN32)
// winsock2.h first: uv.h already pulls it in the right order, and ws2tcpip.h brings
// IPV6_* while mstcpip.h carries SIO_KEEPALIVE_VALS / tcp_keepalive.
#include <winsock2.h>
#include <ws2tcpip.h>
#if defined(__has_include)
#if __has_include(<mstcpip.h>)
#include <mstcpip.h>
#endif
#endif
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace uvpp {
namespace {

#if defined(_WIN32)
using SockLen = int;
#else
using SockLen = socklen_t;
#endif

int LastSocketError() noexcept {
#if defined(_WIN32)
  return WSAGetLastError();
#else
  return errno;
#endif
}

/// One place where a syscall failure becomes a libuv code, so every option in the
/// batch reports the same vocabulary as the rest of the library.
int TranslateSocketError(int sys_errno) noexcept {
  return uv_translate_sys_error(sys_errno);
}

int SetInt(uv_os_sock_t socket, int level, int name, int value) noexcept {
  // The cast also covers POSIX: `const char*` converts to `const void*`.
  if (::setsockopt(socket, level, name, reinterpret_cast<const char*>(&value),
                   static_cast<SockLen>(sizeof(value))) != 0) {
    return TranslateSocketError(LastSocketError());
  }
  return 0;
}

int GetIntOpt(uv_os_sock_t socket, int level, int name, int* out) noexcept {
  SockLen length = static_cast<SockLen>(sizeof(*out));
  if (::getsockopt(socket, level, name, reinterpret_cast<char*>(out), &length) != 0) {
    return TranslateSocketError(LastSocketError());
  }
  return 0;
}

/// AF_INET / AF_INET6 of a live socket, or 0 when it cannot be determined (an
/// unbound socket has no local address yet). Needed because IP_TOS and
/// IPV6_TCLASS are the same knob on two different levels.
int SocketFamily(uv_os_sock_t socket) noexcept {
  sockaddr_storage storage{};
  SockLen length = static_cast<SockLen>(sizeof(storage));
  if (::getsockname(socket, reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
    return 0;
  }
  return storage.ss_family;
}

int SetLinger(uv_os_sock_t socket, const Linger& linger) noexcept {
  struct linger native {};
  native.l_onoff = linger.enabled ? 1 : 0;
  native.l_linger = static_cast<decltype(native.l_linger)>(linger.seconds);
  if (::setsockopt(socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&native),
                   static_cast<SockLen>(sizeof(native))) != 0) {
    return TranslateSocketError(LastSocketError());
  }
  return 0;
}

[[maybe_unused]] int SetTypeOfService(uv_os_sock_t socket, int value) noexcept {
  const int family = SocketFamily(socket);
#if defined(IPV6_TCLASS)
  if (family == AF_INET6) {
    return SetInt(socket, IPPROTO_IPV6, IPV6_TCLASS, value);
  }
#endif
#if defined(IP_TOS)
  return SetInt(socket, IPPROTO_IP, IP_TOS, value);
#else
  (void)value;
  return UV_ENOTSUP;
#endif
}

[[maybe_unused]] int GetTypeOfService(uv_os_sock_t socket, int* out) noexcept {
  const int family = SocketFamily(socket);
#if defined(IPV6_TCLASS)
  if (family == AF_INET6) {
    return GetIntOpt(socket, IPPROTO_IPV6, IPV6_TCLASS, out);
  }
#endif
#if defined(IP_TOS)
  return GetIntOpt(socket, IPPROTO_IP, IP_TOS, out);
#else
  (void)out;
  return UV_ENOTSUP;
#endif
}

// --- keep-alive tuning -------------------------------------------------------
//
// Three different worlds:
//   * Linux/Android: TCP_KEEPIDLE / TCP_KEEPINTVL / TCP_KEEPCNT, seconds.
//   * Apple:         the idle knob is called TCP_KEEPALIVE, the rest match.
//   * Windows:       Win10 1709+ knows the three names; before that the only API is
//                    WSAIoctl(SIO_KEEPALIVE_VALS), which sets idle *and* interval
//                    together in milliseconds.

[[maybe_unused]] int SetKeepAliveIdle(uv_os_sock_t socket, int seconds) noexcept {
#if defined(_WIN32) && !defined(TCP_KEEPIDLE)
  (void)socket;
  (void)seconds;
  return UV_ENOTSUP;  // needs SIO_KEEPALIVE_VALS; see ApplyKeepAliveTuning()
#elif defined(__APPLE__)
  return SetInt(socket, IPPROTO_TCP, TCP_KEEPALIVE, seconds);
#else
  return SetInt(socket, IPPROTO_TCP, TCP_KEEPIDLE, seconds);
#endif
}

[[maybe_unused]] int SetKeepAliveInterval(uv_os_sock_t socket, int seconds) noexcept {
#if defined(_WIN32) && !defined(TCP_KEEPINTVL)
  (void)socket;
  (void)seconds;
  return UV_ENOTSUP;
#else
  return SetInt(socket, IPPROTO_TCP, TCP_KEEPINTVL, seconds);
#endif
}

[[maybe_unused]] int SetKeepAliveCount(uv_os_sock_t socket, int count) noexcept {
#if defined(TCP_KEEPCNT)
  return SetInt(socket, IPPROTO_TCP, TCP_KEEPCNT, count);
#else
  (void)socket;
  (void)count;
  return UV_ENOTSUP;
#endif
}

#if defined(_WIN32) && (!defined(TCP_KEEPIDLE) || !defined(TCP_KEEPINTVL)) && \
    defined(SIO_KEEPALIVE_VALS)
/// The pre-1709 fallback: one ioctl carries both knobs, so it can only be used
/// when both were requested (otherwise it would silently overwrite the other one).
int SetKeepAliveTuningIoctl(uv_os_sock_t socket, const SocketOptions& options) noexcept {
  if (!options.keep_alive_idle.has_value() || !options.keep_alive_interval.has_value()) {
    return UV_ENOTSUP;
  }
  tcp_keepalive native{};
  native.onoff = 1;
  native.keepalivetime = static_cast<ULONG>(*options.keep_alive_idle) * 1000u;
  native.keepaliveinterval = static_cast<ULONG>(*options.keep_alive_interval) * 1000u;
  DWORD returned = 0;
  if (WSAIoctl(socket, SIO_KEEPALIVE_VALS, &native, sizeof(native), nullptr, 0, &returned,
               nullptr, nullptr) != 0) {
    return TranslateSocketError(LastSocketError());
  }
  return 0;
}
#endif

}  // namespace

const char* SocketOptionName(SocketOption option) noexcept {
  switch (option) {
    case SocketOption::kReuseAddress:
      return "kReuseAddress";
    case SocketOption::kExclusiveAddressUse:
      return "kExclusiveAddressUse";
    case SocketOption::kReusePort:
      return "kReusePort";
    case SocketOption::kIpv6Only:
      return "kIpv6Only";
    case SocketOption::kNoDelay:
      return "kNoDelay";
    case SocketOption::kKeepAlive:
      return "kKeepAlive";
    case SocketOption::kKeepAliveIdle:
      return "kKeepAliveIdle";
    case SocketOption::kKeepAliveInterval:
      return "kKeepAliveInterval";
    case SocketOption::kKeepAliveCount:
      return "kKeepAliveCount";
    case SocketOption::kLinger:
      return "kLinger";
    case SocketOption::kSendBuffer:
      return "kSendBuffer";
    case SocketOption::kRecvBuffer:
      return "kRecvBuffer";
    case SocketOption::kRecvLowWater:
      return "kRecvLowWater";
    case SocketOption::kSendLowWater:
      return "kSendLowWater";
    case SocketOption::kBroadcast:
      return "kBroadcast";
    case SocketOption::kNoSigPipe:
      return "kNoSigPipe";
    case SocketOption::kUserTimeout:
      return "kUserTimeout";
    case SocketOption::kTypeOfService:
      return "kTypeOfService";
    case SocketOption::kFastOpen:
      return "kFastOpen";
    case SocketOption::kFastOpenConnect:
      return "kFastOpenConnect";
    case SocketOption::kMaxSegment:
      return "kMaxSegment";
    case SocketOption::kNotSentLowWater:
      return "kNotSentLowWater";
  }
  return "kUnknown";
}

std::size_t SocketOptions::size() const noexcept {
  std::size_t count = 0;
  const auto bump = [&count](const auto& field) {
    if (field.has_value()) {
      ++count;
    }
  };
  bump(reuse_address);
  bump(exclusive_address_use);
  bump(reuse_port);
  bump(ipv6_only);
  bump(no_delay);
  bump(keep_alive);
  bump(keep_alive_idle);
  bump(keep_alive_interval);
  bump(keep_alive_count);
  bump(linger);
  bump(send_buffer);
  bump(recv_buffer);
  bump(recv_low_water);
  bump(send_low_water);
  bump(broadcast);
  bump(no_sig_pipe);
  bump(user_timeout_ms);
  bump(type_of_service);
  bump(fast_open);
  bump(fast_open_connect);
  bump(max_segment);
  bump(not_sent_low_water);
  return count;
}

std::optional<int> SocketOptionsReport::Status(SocketOption option) const {
  for (const OptionReport& entry : entries_) {
    if (entry.option == option) {
      return entry.status;
    }
  }
  return std::nullopt;
}

bool SocketOptionsReport::unsupported(SocketOption option) const {
  const std::optional<int> status = Status(option);
  return status.has_value() && *status == UV_ENOTSUP;
}

std::size_t SocketOptionsReport::applied() const noexcept {
  std::size_t count = 0;
  for (const OptionReport& entry : entries_) {
    if (entry.status == 0) {
      ++count;
    }
  }
  return count;
}

std::size_t SocketOptionsReport::unsupported_count() const noexcept {
  std::size_t count = 0;
  for (const OptionReport& entry : entries_) {
    if (entry.status == UV_ENOTSUP) {
      ++count;
    }
  }
  return count;
}

std::size_t SocketOptionsReport::failed() const noexcept {
  return entries_.size() - applied() - unsupported_count();
}

std::string SocketOptionsReport::Summary() const {
  std::string text = "applied " + std::to_string(applied()) + ", unsupported " +
                     std::to_string(unsupported_count()) + ", failed " +
                     std::to_string(failed());
  std::string detail;
  for (const OptionReport& entry : entries_) {
    if (entry.status == 0) {
      continue;
    }
    if (!detail.empty()) {
      detail += ", ";
    }
    detail += SocketOptionName(entry.option);
    detail += "=";
    detail += ErrorName(entry.status);
  }
  if (!detail.empty()) {
    text += " (";
    text += detail;
    text += ")";
  }
  return text;
}

void SocketOptionsReport::Add(SocketOption option, int status) { entries_.push_back({option, status}); }

int ApplySocketOptions(uv_os_sock_t socket, const SocketOptions& options,
                       SocketOptionsReport* report) {
  if (report != nullptr) {
    report->entries_.clear();
    report->entries_.reserve(options.size());
  }

  int first_error = 0;
  const auto note = [&](SocketOption option, int status) {
    if (report != nullptr) {
      report->Add(option, status);
    }
    if (status != 0 && first_error == 0) {
      first_error = status;
    }
  };
  const auto apply_bool = [&](const std::optional<bool>& field, SocketOption option, int level,
                              int name) {
    if (!field.has_value()) {
      return;
    }
    note(option, SetInt(socket, level, name, *field ? 1 : 0));
  };
  const auto apply_int = [&](const std::optional<int>& field, SocketOption option, int level,
                             int name) {
    if (!field.has_value()) {
      return;
    }
    note(option, SetInt(socket, level, name, *field));
  };

  // Bind-time options first: on a socket that is still unbound they are the ones
  // that actually change behaviour.
  apply_bool(options.reuse_address, SocketOption::kReuseAddress, SOL_SOCKET, SO_REUSEADDR);
#if defined(SO_EXCLUSIVEADDRUSE)
  apply_bool(options.exclusive_address_use, SocketOption::kExclusiveAddressUse, SOL_SOCKET,
             SO_EXCLUSIVEADDRUSE);
#else
  if (options.exclusive_address_use.has_value()) {
    note(SocketOption::kExclusiveAddressUse, UV_ENOTSUP);
  }
#endif
#if defined(SO_REUSEPORT)
  apply_bool(options.reuse_port, SocketOption::kReusePort, SOL_SOCKET, SO_REUSEPORT);
#else
  if (options.reuse_port.has_value()) {
    note(SocketOption::kReusePort, UV_ENOTSUP);  // no SO_REUSEPORT on Windows
  }
#endif
#if defined(IPV6_V6ONLY)
  apply_bool(options.ipv6_only, SocketOption::kIpv6Only, IPPROTO_IPV6, IPV6_V6ONLY);
#else
  if (options.ipv6_only.has_value()) {
    note(SocketOption::kIpv6Only, UV_ENOTSUP);
  }
#endif

  apply_bool(options.no_delay, SocketOption::kNoDelay, IPPROTO_TCP, TCP_NODELAY);
  apply_bool(options.keep_alive, SocketOption::kKeepAlive, SOL_SOCKET, SO_KEEPALIVE);

#if defined(_WIN32) && (!defined(TCP_KEEPIDLE) || !defined(TCP_KEEPINTVL)) && \
    defined(SIO_KEEPALIVE_VALS)
  // One ioctl for both knobs: take it when both were requested, otherwise fall
  // through to the per-knob path (which will report what it cannot do).
  const bool both_knobs =
      options.keep_alive_idle.has_value() && options.keep_alive_interval.has_value();
  int ioctl_status = UV_ENOTSUP;
  if (both_knobs) {
    ioctl_status = SetKeepAliveTuningIoctl(socket, options);
  }
  if (options.keep_alive_idle.has_value()) {
    note(SocketOption::kKeepAliveIdle,
         both_knobs ? ioctl_status : SetKeepAliveIdle(socket, *options.keep_alive_idle));
  }
  if (options.keep_alive_interval.has_value()) {
    note(SocketOption::kKeepAliveInterval,
         both_knobs ? ioctl_status
                    : SetKeepAliveInterval(socket, *options.keep_alive_interval));
  }
#else
  if (options.keep_alive_idle.has_value()) {
    note(SocketOption::kKeepAliveIdle, SetKeepAliveIdle(socket, *options.keep_alive_idle));
  }
  if (options.keep_alive_interval.has_value()) {
    note(SocketOption::kKeepAliveInterval,
         SetKeepAliveInterval(socket, *options.keep_alive_interval));
  }
#endif
  if (options.keep_alive_count.has_value()) {
    note(SocketOption::kKeepAliveCount, SetKeepAliveCount(socket, *options.keep_alive_count));
  }

  if (options.linger.has_value()) {
    note(SocketOption::kLinger, SetLinger(socket, *options.linger));
  }
  apply_int(options.send_buffer, SocketOption::kSendBuffer, SOL_SOCKET, SO_SNDBUF);
  apply_int(options.recv_buffer, SocketOption::kRecvBuffer, SOL_SOCKET, SO_RCVBUF);

#if defined(SO_RCVLOWAT)
  apply_int(options.recv_low_water, SocketOption::kRecvLowWater, SOL_SOCKET, SO_RCVLOWAT);
#else
  if (options.recv_low_water.has_value()) {
    note(SocketOption::kRecvLowWater, UV_ENOTSUP);
  }
#endif
#if defined(SO_SNDLOWAT) && !defined(__APPLE__)
  apply_int(options.send_low_water, SocketOption::kSendLowWater, SOL_SOCKET, SO_SNDLOWAT);
#else
  if (options.send_low_water.has_value()) {
    note(SocketOption::kSendLowWater, UV_ENOTSUP);  // macOS rejects it, Windows lacks it
  }
#endif

  apply_bool(options.broadcast, SocketOption::kBroadcast, SOL_SOCKET, SO_BROADCAST);

#if defined(SO_NOSIGPIPE)
  apply_bool(options.no_sig_pipe, SocketOption::kNoSigPipe, SOL_SOCKET, SO_NOSIGPIPE);
#else
  if (options.no_sig_pipe.has_value()) {
    // Linux/Android have no such option: libuv writes with MSG_NOSIGNAL instead,
    // so "no SIGPIPE" is already the behaviour and there is nothing to set.
    note(SocketOption::kNoSigPipe, *options.no_sig_pipe ? UV_ENOTSUP : 0);
  }
#endif

#if defined(TCP_USER_TIMEOUT)
  apply_int(options.user_timeout_ms, SocketOption::kUserTimeout, IPPROTO_TCP, TCP_USER_TIMEOUT);
#else
  if (options.user_timeout_ms.has_value()) {
    note(SocketOption::kUserTimeout, UV_ENOTSUP);
  }
#endif

  if (options.type_of_service.has_value()) {
    note(SocketOption::kTypeOfService, SetTypeOfService(socket, *options.type_of_service));
  }

#if defined(TCP_FASTOPEN)
  apply_int(options.fast_open, SocketOption::kFastOpen, IPPROTO_TCP, TCP_FASTOPEN);
#else
  if (options.fast_open.has_value()) {
    note(SocketOption::kFastOpen, UV_ENOTSUP);
  }
#endif
#if defined(TCP_FASTOPEN_CONNECT)
  apply_bool(options.fast_open_connect, SocketOption::kFastOpenConnect, IPPROTO_TCP,
             TCP_FASTOPEN_CONNECT);
#else
  if (options.fast_open_connect.has_value()) {
    note(SocketOption::kFastOpenConnect, UV_ENOTSUP);
  }
#endif
#if defined(TCP_MAXSEG)
  apply_int(options.max_segment, SocketOption::kMaxSegment, IPPROTO_TCP, TCP_MAXSEG);
#else
  if (options.max_segment.has_value()) {
    note(SocketOption::kMaxSegment, UV_ENOTSUP);
  }
#endif
#if defined(TCP_NOTSENT_LOWAT)
  apply_int(options.not_sent_low_water, SocketOption::kNotSentLowWater, IPPROTO_TCP,
            TCP_NOTSENT_LOWAT);
#else
  if (options.not_sent_low_water.has_value()) {
    note(SocketOption::kNotSentLowWater, UV_ENOTSUP);
  }
#endif

  return first_error;
}

int GetSocketOption(uv_os_sock_t socket, SocketOption option, int* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  switch (option) {
    case SocketOption::kReuseAddress:
      return GetIntOpt(socket, SOL_SOCKET, SO_REUSEADDR, out);
#if defined(SO_EXCLUSIVEADDRUSE)
    case SocketOption::kExclusiveAddressUse:
      return GetIntOpt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, out);
#endif
#if defined(SO_REUSEPORT)
    case SocketOption::kReusePort:
      return GetIntOpt(socket, SOL_SOCKET, SO_REUSEPORT, out);
#endif
#if defined(IPV6_V6ONLY)
    case SocketOption::kIpv6Only:
      return GetIntOpt(socket, IPPROTO_IPV6, IPV6_V6ONLY, out);
#endif
    case SocketOption::kNoDelay:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_NODELAY, out);
    case SocketOption::kKeepAlive:
      return GetIntOpt(socket, SOL_SOCKET, SO_KEEPALIVE, out);
#if defined(TCP_KEEPCNT)
    case SocketOption::kKeepAliveCount:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_KEEPCNT, out);
#endif
#if defined(__APPLE__)
    case SocketOption::kKeepAliveIdle:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_KEEPALIVE, out);
#elif defined(TCP_KEEPIDLE)
    case SocketOption::kKeepAliveIdle:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_KEEPIDLE, out);
#endif
#if defined(TCP_KEEPINTVL)
    case SocketOption::kKeepAliveInterval:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_KEEPINTVL, out);
#endif
    case SocketOption::kSendBuffer:
      return GetIntOpt(socket, SOL_SOCKET, SO_SNDBUF, out);
    case SocketOption::kRecvBuffer:
      return GetIntOpt(socket, SOL_SOCKET, SO_RCVBUF, out);
#if defined(SO_RCVLOWAT)
    case SocketOption::kRecvLowWater:
      return GetIntOpt(socket, SOL_SOCKET, SO_RCVLOWAT, out);
#endif
#if defined(SO_BROADCAST)
    case SocketOption::kBroadcast:
      return GetIntOpt(socket, SOL_SOCKET, SO_BROADCAST, out);
#endif
#if defined(SO_NOSIGPIPE)
    case SocketOption::kNoSigPipe:
      return GetIntOpt(socket, SOL_SOCKET, SO_NOSIGPIPE, out);
#endif
#if defined(TCP_USER_TIMEOUT)
    case SocketOption::kUserTimeout:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_USER_TIMEOUT, out);
#endif
    case SocketOption::kTypeOfService:
      return GetTypeOfService(socket, out);
#if defined(TCP_FASTOPEN)
    case SocketOption::kFastOpen:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_FASTOPEN, out);
#endif
#if defined(TCP_FASTOPEN_CONNECT)
    case SocketOption::kFastOpenConnect:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_FASTOPEN_CONNECT, out);
#endif
#if defined(TCP_MAXSEG)
    case SocketOption::kMaxSegment:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_MAXSEG, out);
#endif
#if defined(TCP_NOTSENT_LOWAT)
    case SocketOption::kNotSentLowWater:
      return GetIntOpt(socket, IPPROTO_TCP, TCP_NOTSENT_LOWAT, out);
#endif
    default:
      // kLinger is a struct (see GetLinger); the rest simply do not exist here.
      return UV_ENOTSUP;
  }
}

int GetLinger(uv_os_sock_t socket, Linger* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  struct linger native {};
  SockLen length = static_cast<SockLen>(sizeof(native));
  if (::getsockopt(socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<char*>(&native), &length) != 0) {
    return TranslateSocketError(LastSocketError());
  }
  out->enabled = native.l_onoff != 0;
  out->seconds = static_cast<int>(native.l_linger);
  return 0;
}

}  // namespace uvpp

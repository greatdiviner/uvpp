// Tests for the socket option utilities: apply, read back, and the honest answer
// on platforms that cannot express an option.
//
// SPDX-License-Identifier: MIT

#include <memory>
#include <optional>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::Endpoint;
using uvpp::GetLinger;
using uvpp::GetSocketOption;
using uvpp::Linger;
using uvpp::Loop;
using uvpp::SocketOption;
using uvpp::SocketOptions;
using uvpp::SocketOptionsReport;
using uvpp::Tcp;
using uvpp::Udp;

/// A bound TCP socket on an idle loop: enough for every option that needs a real
/// descriptor, without running anything.
struct BoundTcp {
  std::shared_ptr<Loop> loop;
  std::shared_ptr<Tcp> tcp;
  uv_os_sock_t fd = static_cast<uv_os_sock_t>(0);
  bool ok = false;
};

BoundTcp MakeBoundTcp() {
  BoundTcp bound;
  int rc = 0;
  bound.loop = Loop::Create(&rc);
  if (bound.loop == nullptr) {
    return bound;
  }
  bound.tcp = Tcp::Create(bound.loop.get(), &rc);
  if (bound.tcp == nullptr) {
    return bound;
  }
  if (bound.tcp->Bind(Endpoint::AnyIpv4(0)) != 0) {
    return bound;
  }
  bound.ok = bound.tcp->NativeSocket(&bound.fd) == 0;
  return bound;
}

}  // namespace

UVPP_TEST(socket_options, empty_batch_is_a_noop) {
  BoundTcp bound = MakeBoundTcp();
  CHECK_TRUE(bound.ok);
  if (!bound.ok) {
    return;
  }
  SocketOptionsReport report;
  CHECK_EQ(uvpp::ApplySocketOptions(bound.fd, SocketOptions{}, &report), 0);
  CHECK_TRUE(report.empty());
  CHECK_EQ(report.applied(), std::size_t{0});
  CHECK_EQ(report.Summary(), std::string("applied 0, unsupported 0, failed 0"));
}

UVPP_TEST(socket_options, transport_options_apply_and_read_back) {
  BoundTcp bound = MakeBoundTcp();
  CHECK_TRUE(bound.ok);
  if (!bound.ok) {
    return;
  }

  SocketOptions options;
  options.no_delay = true;
  options.keep_alive = true;
  options.send_buffer = 64 * 1024;
  options.recv_buffer = 64 * 1024;

  SocketOptionsReport report;
  CHECK_EQ(uvpp::ApplySocketOptions(bound.fd, options, &report), 0);
  CHECK_EQ(report.size(), std::size_t{4});
  CHECK_EQ(report.applied(), std::size_t{4});
  CHECK_EQ(report.failed(), std::size_t{0});

  int value = -1;
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kNoDelay, &value), 0);
  CHECK_EQ(value, 1);
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kKeepAlive, &value), 0);
  CHECK_EQ(value, 1);

  // The kernel rounds buffers up (Linux and Windows both double them), so the read
  // back is "at least what was asked", never the exact number.
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kSendBuffer, &value), 0);
  CHECK_GE(value, 64 * 1024);
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kRecvBuffer, &value), 0);
  CHECK_GE(value, 64 * 1024);

  // Turning them off again is the same call with the other value.
  SocketOptions off;
  off.no_delay = false;
  CHECK_EQ(uvpp::ApplySocketOptions(bound.fd, off, nullptr), 0);
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kNoDelay, &value), 0);
  CHECK_EQ(value, 0);
}

UVPP_TEST(socket_options, linger_round_trip) {
  BoundTcp bound = MakeBoundTcp();
  CHECK_TRUE(bound.ok);
  if (!bound.ok) {
    return;
  }

  SocketOptions options;
  options.linger = Linger{true, 5};
  CHECK_EQ(uvpp::ApplySocketOptions(bound.fd, options, nullptr), 0);

  Linger read{};
  CHECK_EQ(GetLinger(bound.fd, &read), 0);
  CHECK_TRUE(read.enabled);
  CHECK_EQ(read.seconds, 5);

  SocketOptions off;
  off.linger = Linger{false, 0};
  CHECK_EQ(uvpp::ApplySocketOptions(bound.fd, off, nullptr), 0);
  CHECK_EQ(GetLinger(bound.fd, &read), 0);
  CHECK_FALSE(read.enabled);
}

UVPP_TEST(socket_options, keep_alive_tuning) {
  BoundTcp bound = MakeBoundTcp();
  CHECK_TRUE(bound.ok);
  if (!bound.ok) {
    return;
  }

  SocketOptions options;
  options.keep_alive = true;
  options.keep_alive_idle = 30;
  options.keep_alive_interval = 5;
  options.keep_alive_count = 3;

  SocketOptionsReport report;
  const int rc = uvpp::ApplySocketOptions(bound.fd, options, &report);
#if defined(_WIN32)
  // Windows before 10 1709 can only set idle and interval together through
  // SIO_KEEPALIVE_VALS, and has no probe count at all: an honest ENOTSUP is the
  // expected answer there, not a silent no-op.
  CHECK_TRUE(rc == 0 || rc == UV_ENOTSUP);
  CHECK_TRUE(report.unsupported(SocketOption::kKeepAlive) == false);
#else
  CHECK_EQ(rc, 0);
  int idle = -1;
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kKeepAliveIdle, &idle), 0);
  CHECK_EQ(idle, 30);
  int interval = -1;
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kKeepAliveInterval, &interval), 0);
  CHECK_EQ(interval, 5);
  int count = -1;
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kKeepAliveCount, &count), 0);
  CHECK_EQ(count, 3);
#endif
}

UVPP_TEST(socket_options, reuse_flags_are_platform_honest) {
  BoundTcp bound = MakeBoundTcp();
  CHECK_TRUE(bound.ok);
  if (!bound.ok) {
    return;
  }

  SocketOptions options;
  options.reuse_address = true;
  options.reuse_port = true;

  SocketOptionsReport report;
  const int rc = uvpp::ApplySocketOptions(bound.fd, options, &report);
#if defined(_WIN32)
  CHECK_EQ(rc, static_cast<int>(UV_ENOTSUP));  // no SO_REUSEPORT on Windows
  CHECK_TRUE(report.unsupported(SocketOption::kReusePort));
  // Read into a local: `*report.Status(...)` dereferences an optional *temporary*,
  // whose storage is dead by the time a comparison helper reads the int.
  const std::optional<int> reuse_address = report.Status(SocketOption::kReuseAddress);
  CHECK_TRUE(reuse_address.has_value());  // the batch continued
  CHECK_EQ(*reuse_address, 0);
#else
  CHECK_EQ(rc, 0);
  const std::optional<int> reuse_port = report.Status(SocketOption::kReusePort);
  CHECK_TRUE(reuse_port.has_value());
  CHECK_EQ(*reuse_port, 0);
#endif
}

UVPP_TEST(socket_options, unsupported_option_does_not_stop_the_batch) {
  BoundTcp bound = MakeBoundTcp();
  CHECK_TRUE(bound.ok);
  if (!bound.ok) {
    return;
  }

  SocketOptions options;
  options.no_delay = true;
  options.exclusive_address_use = true;  // Windows only

  SocketOptionsReport report;
  const int rc = uvpp::ApplySocketOptions(bound.fd, options, &report);
#if defined(_WIN32)
  CHECK_EQ(rc, 0);  // SO_EXCLUSIVEADDRUSE exists here, so nothing is refused
  const std::optional<int> exclusive = report.Status(SocketOption::kExclusiveAddressUse);
  CHECK_TRUE(exclusive.has_value());
  CHECK_EQ(*exclusive, 0);
#else
  CHECK_EQ(rc, static_cast<int>(UV_ENOTSUP));
  CHECK_TRUE(report.unsupported(SocketOption::kExclusiveAddressUse));
#endif
  // Either way the other option was attempted and applied.
  const std::optional<int> no_delay = report.Status(SocketOption::kNoDelay);
  CHECK_TRUE(no_delay.has_value());
  CHECK_EQ(*no_delay, 0);
  int value = -1;
  CHECK_EQ(GetSocketOption(bound.fd, SocketOption::kNoDelay, &value), 0);
  CHECK_EQ(value, 1);
}

UVPP_TEST(socket_options, summary_names_the_refused_option) {
  BoundTcp bound = MakeBoundTcp();
  CHECK_TRUE(bound.ok);
  if (!bound.ok) {
    return;
  }

  SocketOptions options;
#if defined(_WIN32)
  options.reuse_port = true;
#else
  options.exclusive_address_use = true;
#endif
  SocketOptionsReport report;
  (void)uvpp::ApplySocketOptions(bound.fd, options, &report);

  const std::string summary = report.Summary();
  CHECK_TRUE(summary.find("applied 0") != std::string::npos);
  CHECK_TRUE(summary.find("unsupported 1") != std::string::npos);
  CHECK_TRUE(summary.find("ENOTSUP") != std::string::npos);
  CHECK_TRUE(report.Status(SocketOption::kNoDelay) == std::nullopt);  // not requested
}

UVPP_TEST(socket_options, invalid_socket_reports_the_os_error) {
  SocketOptions options;
  options.no_delay = true;
  SocketOptionsReport report;
  const int rc = uvpp::ApplySocketOptions(static_cast<uv_os_sock_t>(-1), options, &report);
  CHECK_TRUE(rc != 0);
  CHECK_EQ(report.size(), std::size_t{1});
  CHECK_EQ(report.failed(), std::size_t{1});
  CHECK_TRUE(report.Summary().find("kNoDelay") != std::string::npos);
}

UVPP_TEST(socket_options, handle_helper_fails_before_the_socket_exists) {
  int rc = 0;
  auto loop = Loop::Create(&rc);
  CHECK_TRUE(loop != nullptr);
  auto tcp = Tcp::Create(loop.get(), &rc);
  CHECK_TRUE(tcp != nullptr);

  SocketOptions options;
  options.no_delay = true;
  SocketOptionsReport report;
  // No descriptor until Bind()/Connect(): that is a real error, not a silent no-op.
  CHECK_EQ(tcp->SetOptions(options, &report), static_cast<int>(UV_EBADF));
  CHECK_TRUE(report.empty());

  CHECK_EQ(tcp->Bind(Endpoint::AnyIpv4(0)), 0);
  CHECK_EQ(tcp->SetOptions(options, &report), 0);
  CHECK_EQ(report.applied(), std::size_t{1});
}

UVPP_TEST(socket_options, udp_broadcast_and_buffers) {
  int rc = 0;
  auto loop = Loop::Create(&rc);
  CHECK_TRUE(loop != nullptr);
  auto udp = Udp::Create(loop.get(), &rc);
  CHECK_TRUE(udp != nullptr);
  CHECK_EQ(udp->Bind(Endpoint::AnyIpv4(0)), 0);

  SocketOptions options;
  options.broadcast = true;
  options.recv_buffer = 32 * 1024;
  SocketOptionsReport report;
  CHECK_EQ(udp->SetOptions(options, &report), 0);
  CHECK_EQ(report.applied(), std::size_t{2});

  uv_os_sock_t fd = static_cast<uv_os_sock_t>(0);
  CHECK_EQ(udp->NativeSocket(&fd), 0);
  int value = -1;
  CHECK_EQ(GetSocketOption(fd, SocketOption::kBroadcast, &value), 0);
  CHECK_EQ(value, 1);
  CHECK_EQ(GetSocketOption(fd, SocketOption::kRecvBuffer, &value), 0);
  CHECK_GE(value, 32 * 1024);
}

UVPP_TEST(socket_options, type_of_service_is_privilege_dependent) {
  BoundTcp bound = MakeBoundTcp();
  CHECK_TRUE(bound.ok);
  if (!bound.ok) {
    return;
  }

  SocketOptions options;
  options.type_of_service = 0x10;  // IPTOS_LOWDELAY
  SocketOptionsReport report;
  const int rc = uvpp::ApplySocketOptions(bound.fd, options, &report);
  // Non-zero TOS needs CAP_NET_ADMIN on some kernels, and the platform may not
  // have the knob at all: all three are legitimate answers, silently ignoring the
  // option is not.
  CHECK_TRUE(rc == 0 || rc == static_cast<int>(UV_EACCES) || rc == static_cast<int>(UV_ENOTSUP));
  CHECK_EQ(report.size(), std::size_t{1});
}

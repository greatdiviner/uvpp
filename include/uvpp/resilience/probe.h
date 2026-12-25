// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/clock.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/resilience/throttle.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace uvpp {

class Loop;

namespace probe {

/// What kind of diagnostic produced a Report.
enum class Kind : std::uint8_t {
  kTcp,
  kUdp,
  kDns,
  kTls,
  kHttp,
  kIcmp,
  kTracert,
};

/// Options shared by every probe. All probes go through the optional
/// `throttle::Limiter` at `Priority::kBackground`, so a burst of diagnostics
/// cannot steal bandwidth from foreground traffic.
struct UVPP_API Options {
  std::chrono::milliseconds timeout{2000};
  /// Number of packets for UDP probes (and echo requests for ICMP).
  std::size_t attempts = 3;
  /// Payload size of UDP probes.
  std::size_t payload_bytes = 32;
  /// DNS service / port when the caller does not pass one.
  std::string service = "80";
  /// Verify TLS certificates (and the peer name when server_name is set).
  bool verify_peer = true;
  /// Optional PEM root for TLS/TLS probes. When empty and verify_peer is true,
  /// the platform trust store is loaded.
  std::string ca_pem;
  /// Optional shared background budget. Null means no limiting.
  std::shared_ptr<throttle::Limiter> limiter;
};

/// Result of one diagnostic run. `status == 0 && ok` is success; a negative
/// `status` is a libuv error code; `UV_ENOTSUP` means the probe capability is
/// unavailable on this build/host (see `capability_unavailable`).
struct UVPP_API Report {
  Kind kind = Kind::kTcp;
  std::string target;
  bool ok = false;
  int status = 0;
  std::uint64_t started_ns = 0;
  std::uint64_t duration_ns = 0;
  std::uint64_t rtt_min_ns = 0;
  std::uint64_t rtt_avg_ns = 0;
  std::uint64_t rtt_max_ns = 0;
  std::uint64_t sent = 0;
  std::uint64_t received = 0;
  std::uint64_t lost = 0;
  std::uint64_t bytes = 0;
  int http_status = 0;
  bool capability_unavailable = false;
  std::string detail;
};

struct UVPP_API Capabilities {
  bool icmp = false;
  std::string reason;
};

/// Reports whether the optional ICMP capability is compiled in and permitted
/// by the host (raw sockets usually need root / CAP_NET_RAW).
UVPP_API Capabilities DetectCapabilities();

/// Loop-bound diagnostic runner. One instance can run many probes; concurrent
/// probes are allowed and share the optional background budget.
class UVPP_API Prober final : public std::enable_shared_from_this<Prober> {
 public:
  static Result<std::shared_ptr<Prober>> Create(Loop* loop, Options options = {});

  Prober(const Prober&) = delete;
  Prober& operator=(const Prober&) = delete;
  ~Prober();

  const Options& options() const noexcept { return options_; }
  Loop* loop() const noexcept { return loop_; }

  /// TCP connect time (`duration_ns`), no application bytes exchanged.
  Task<Report> Tcp(const Endpoint& target, CancelToken token = {});
  /// UDP request/response probes: `sent`, `received`, `lost`, RTT min/avg/max.
  Task<Report> Udp(const Endpoint& target, CancelToken token = {});
  /// DNS lookup time and answer count (`bytes` = address count).
  Task<Report> Dns(std::string host, std::string service = {}, CancelToken token = {});
  /// TCP connect + TLS handshake time (SNI / verification via options).
  Task<Report> Tls(const Endpoint& target, std::string server_name = {}, CancelToken token = {});
  /// HTTP/HTTPS request total time, `http_status`, response body bytes.
  Task<Report> Http(std::string url, CancelToken token = {});
  /// Optional ICMP echo (requires `UVPP_PROBE_ICMP` and raw-socket permission).
  Task<Report> Icmp(std::string host, CancelToken token = {});
  /// Optional traceroute; unavailable together with ICMP.
  Task<Report> Tracert(std::string host, int max_hops = 16, CancelToken token = {});

 private:
  Prober(Loop* loop, Options options);

  Loop* loop_ = nullptr;
  Options options_;
};

}  // namespace probe
}  // namespace uvpp
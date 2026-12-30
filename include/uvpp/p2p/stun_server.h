// uvpp - multi-worker STUN service (PLAN-PCDN-SERVICES S7).
//
// SPDX-License-Identifier: MIT
//
// `stun::Responder` is one loop, one socket set, one bucket table: enough for a
// single-core test responder, not for a public service. This wraps N of them -
// one per loop thread - all bound to the same 2x2 address set through
// SO_REUSEPORT, and adds the counters an operator needs.
//
//     uvpp::stun::ServiceOptions options;
//     options.workers = 4;                             // 0 = hardware_concurrency
//     options.responder.per_source_pps = 2000.0;       // per-IP admission (default)
//     uvpp::stun::ResponderSpec spec;
//     spec.primary.bind = Endpoint::FromString("203.0.113.1:3478");
//     spec.alternate_ip.bind = Endpoint::FromString("203.0.113.2:3478");
//     spec.alternate_port.bind = Endpoint::FromString("203.0.113.2:3479");
//     auto service = uvpp::stun::Service::Listen(spec, options);
//
// Why not `stun::Server`: that name has been the client-side coordinate set
// (primary / alternate_ip / alternate_port) since the STUN client landed; a
// multi-worker listener is a different thing and renaming the old type would be
// a breaking API change.
//
// Scope note: this file is the transport-side service (workers, admission,
// optional MESSAGE-INTEGRITY, counters). Writing `nat:prof:{node}` to Redis and
// serving `/metrics` over HTTP are composition concerns that belong to `uvppd`
// (S8): it owns the store and the HTTP server. `PrometheusMetrics()` renders
// the same `stun_binding_total{mapped_family,behavior}` families so the HTTP
// layer only has to emit the string.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstddef>
#include <memory>
#include <string>

#include <uvpp/p2p/stun.h>

namespace uvpp {
namespace stun {

/// Knobs for `Service::Listen`.
struct ServiceOptions {
  /// Worker count. 0 = hardware_concurrency clamped to [1, 64]. Windows has no
  /// SO_REUSEPORT: `Listen` returns UV_ENOTSUP for workers > 1 there.
  unsigned workers = 0;

  /// Passed to every worker's `Responder`. Unlike `ResponderOptions`'s own
  /// defaults (50 pps per source, the loopback/test protection), the service
  /// default is 2000 pps per source with burst 4000 and no global cap - the
  /// S7 admission numbers. Callers can still lower or raise them.
  ResponderOptions responder;

  ServiceOptions() noexcept;
};

/// Counters summed over every worker. Everything is monotonic until `Close()`.
struct ServiceStats {
  unsigned workers = 0;
  std::size_t requests = 0;
  std::size_t answered = 0;
  std::size_t answered_ipv4 = 0;
  std::size_t answered_ipv6 = 0;
  std::size_t malformed = 0;
  /// Dropped by per-source or global admission control (no reply is sent).
  std::size_t rate_limited = 0;
  /// Dropped because MESSAGE-INTEGRITY was missing or invalid.
  std::size_t unauthorized = 0;
};

/// A multi-worker STUN service: N loop threads, each owning one Responder.
///
/// All workers bind the same addresses: worker 0 binds first (a `:0` port is
/// resolved there), the rest reuse worker 0's bound spec with SO_REUSEPORT, so
/// `spec()` reports what the kernel actually handed out. From there every
/// datagram is handled by exactly one worker.
class UVPP_API Service {
 public:
  /// `spec.primary` is required; alternates are optional (same contract as
  /// `Responder`). Partial failure tears down the workers already started and
  /// returns the failing error.
  static Result<std::shared_ptr<Service>> Listen(const ResponderSpec& spec,
                                                 ServiceOptions options = {});

  Service(const Service&) = delete;
  Service& operator=(const Service&) = delete;
  ~Service();

  /// Stops every worker on its own loop thread, then stops and joins the
  /// threads. Idempotent; `stats()` keeps reporting the last snapshot afterwards.
  void Close() noexcept;

  bool closed() const noexcept;

  /// Worker 0's bound spec with every `bind` replaced by the actual address
  /// (so `:0` ports are filled in). Valid until Close().
  const ResponderSpec& spec() const noexcept;

  unsigned workers() const noexcept;

  /// Sum of all workers' counters; after Close() returns the snapshot taken
  /// while shutting down.
  ServiceStats stats() const noexcept;

  /// Prometheus text for the S7 families:
  ///   stun_binding_total{mapped_family,behavior}, stun_requests_total,
  ///   stun_malformed_total, stun_rate_limited_total, stun_unauthorized_total
  /// A single Binding datagram cannot tell the client's NAT behaviour (that is
  /// a 2x2 `Discover` result), so `behavior` is always "unknown" here; the
  /// probe service fills it in when it stores `nat:prof:{node}`.
  std::string PrometheusMetrics() const;

 private:
  struct Impl;
  explicit Service(std::shared_ptr<Impl> impl) noexcept;
  std::shared_ptr<Impl> impl_;
};

}  // namespace stun
}  // namespace uvpp
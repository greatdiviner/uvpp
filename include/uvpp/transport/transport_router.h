// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/resilience/bandwidth_estimator.h>
#include <uvpp/core/cancel.h>
#include <uvpp/transport/connection_state.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/context.h>
#include <uvpp/transport/kind.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace uvpp {

class Loop;

namespace transport {


/// One candidate route: a transport and the endpoint it should dial.
struct Route {
  Kind kind = Kind::kTcp;
  Endpoint endpoint;
};

struct Options {
  /// Preferred order used by Dial(Endpoint). Unsupported kinds are skipped or
  /// reported as an attempt failure depending on `fallback`.
  std::vector<Kind> order{Kind::kTcp, Kind::kKcp, Kind::kQuic};
  bool fallback = true;
  int attempts_per_route = 1;
  std::chrono::milliseconds connect_timeout{5000};
  std::chrono::milliseconds retry_delay{100};
  /// KCP conversation id used for routed KCP sessions.
  std::uint64_t kcp_conv = 1;
  /// QUIC client knobs (used only when UVPP_HAS_QUIC is enabled).
  std::string quic_alpn = "uvpp";
  std::string quic_ca_file;
  bool quic_verify_peer = false;
  bool quic_allow_plaintext = false;
  /// Optional metrics sink (counters: attempts/success/failures/fallbacks).
  std::shared_ptr<metrics::MetricSink> sink;
  /// Optional explicit order. When non-empty Dial(Endpoint) uses these routes
  /// verbatim instead of expanding `order` against the target endpoint.
  std::vector<Route> routes;
  OnStateChange on_state_change;

  /// Business context filled into every DialResult and used in metric labels.
  ConnectionTag tag = ConnectionTag::kUnknown;
  TrafficPriority priority = TrafficPriority::kNormal;
  /// Optional tenant label; omitted from default low-cardinality metrics.
  std::string tenant;
};

struct DialResult {
  std::shared_ptr<Stream> stream;
  Kind kind = Kind::kTcp;
  Endpoint remote;
  int attempts = 0;
  /// Comma-separated route trail ("tcp:error,tcp:ok") for diagnostics.
  std::string trail;
  /// Unified connection identity/labels for the established stream.
  ConnectionContext context;
};

struct Stats {
  std::uint64_t attempts = 0;
  std::uint64_t successes = 0;
  std::uint64_t failures = 0;
  std::uint64_t fallbacks = 0;
};

/// Policy router + fallback. All routes return a plain `Stream`, so a business
/// message written with Write()/Read() runs unchanged on TCP, KCP or QUIC.
///
/// State transitions are reported on `Options::on_state_change`: Idle ->
/// Connecting -> Connected, or Connecting -> Degraded (between failed routes) ->
/// Connecting, and Failed when every route is exhausted. Close()/EOF on the
/// returned stream moves the shared state to Closing -> Closed.
class UVPP_API Router final : public std::enable_shared_from_this<Router> {
 public:
  static Result<std::shared_ptr<Router>> Create(Loop* loop, Options options = {});

  Router(const Router&) = delete;
  Router& operator=(const Router&) = delete;
  ~Router();

  /// Dial the preferred order (`Options::routes` if set, else `order`) against
  /// `target`. With fallback off, the first failure is returned.
  Task<Result<DialResult>> Dial(Endpoint target, CancelToken token = {});
  /// Dial explicit routes; `Options::fallback` still controls whether later
  /// routes are attempted after a failure.
  Task<Result<DialResult>> Dial(std::vector<Route> routes, CancelToken token = {});

  Loop* loop() const noexcept;
  const Options& options() const noexcept;
  ConnectionState state() const noexcept;
  const Stats& stats() const noexcept;
  BandwidthEstimator& bandwidth() noexcept;

 private:
  struct Impl;
  explicit Router(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace transport
}  // namespace uvpp

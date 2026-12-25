// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/manager.h
/// @brief Unified connection manager for dialed, accepted and P2P streams.
///
/// The manager owns the connection table, a shared cancellation root, idle
/// eviction, optional peer circuit breaking and low-cardinality metrics.  It is
/// transport-agnostic: TCP/KCP/QUIC/P2P streams are adopted through the same
/// `Stream` interface and carry a `ConnectionContext`.
#include <uvpp/core/cancel.h>
#include <uvpp/resilience/circuit_breaker.h>
#include <uvpp/transport/connection_state.h>
#include <uvpp/core/export.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/context.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace uvpp {

class Loop;

namespace transport {

using ConnectionId = std::uint64_t;

/// Exponential backoff with deterministic jitter (no global RNG state).
struct ReconnectPolicy {
  std::chrono::milliseconds initial_delay{200};
  std::chrono::milliseconds max_delay{5000};
  double multiplier = 2.0;
  /// Fraction in [0, 1]; 0 = no jitter, 1 = ±100%.
  double jitter = 0.2;
  std::uint32_t max_attempts = 3;
  std::uint64_t seed = 0x9e3779b97f4a7c15ull;

  /// Delay before retry |attempt| (0-based). Deterministic pseudo-random jitter
  /// derived from (seed, attempt) so tests can set jitter=0 and assert exactly.
  std::chrono::milliseconds Delay(std::uint32_t attempt) const noexcept;
  /// Same with an injected random in [0, 1) (for tests or caller-owned RNG).
  std::chrono::milliseconds Delay(std::uint32_t attempt, double unit_random) const noexcept;
  bool Valid() const noexcept;
};

/// Pluggable policy hooks.  Default implementations are no-ops; the manager
/// still handles cancellation, closed-stream pruning and idle timeout.
class UVPP_API ConnectionPolicy {
 public:
  virtual ~ConnectionPolicy() = default;
  virtual void OnConnected(const ConnectionContext& context) { (void)context; }
  virtual void OnDisconnected(const ConnectionContext& context, int reason) {
    (void)context;
    (void)reason;
  }
  /// Return true to evict an otherwise-open connection. `idle` is measured
  /// from the last read/write observed through the managed stream wrapper.
  virtual bool ShouldEvict(const ConnectionContext& context, std::chrono::milliseconds idle,
                           std::uint64_t bytes_read, std::uint64_t bytes_written) {
    (void)context;
    (void)idle;
    (void)bytes_read;
    (void)bytes_written;
    return false;
  }
  /// Reconnect delay hook; override to customize backoff per connection tag.
  virtual std::chrono::milliseconds ReconnectDelay(const ReconnectPolicy& policy,
                                                   std::uint32_t attempt) const {
    return policy.Delay(attempt);
  }
};

struct ManagerOptions {
  /// Hard cap on active connections; Adopt returns UV_EMFILE beyond it.
  std::size_t max_connections = 4096;
  /// 0 disables idle eviction (recommended when callers use raw streams without
  /// the managed wrapper's activity tracking).
  std::chrono::milliseconds idle_timeout{0};
  /// Background sweep period for closed/idle connections.
  std::chrono::milliseconds sweep_interval{1000};
  bool enable_circuit_breaker = true;
  circuit::Options circuit;
  std::shared_ptr<ConnectionPolicy> policy;
  ReconnectPolicy reconnect;
  std::shared_ptr<metrics::MetricSink> sink;
};

struct ManagerStats {
  std::uint64_t opened = 0;
  std::uint64_t closed = 0;
  std::uint64_t evicted = 0;   ///< idle/policy-triggered close
  std::uint64_t pruned = 0;    ///< streams found already closed by peer/business
  std::uint64_t rejected = 0;  ///< Adopt refused (cap, cancellation, invalid stream)
  std::uint64_t bytes_read = 0;
  std::uint64_t bytes_written = 0;
  std::uint64_t active = 0;
  std::uint64_t active_by_tag[4] = {0, 0, 0, 0};  ///< indexed by ConnectionTag
};

/// Opaque handle returned when a stream is adopted.  `stream` is a managed
/// wrapper that records read/write activity and closes the underlying stream.
struct ConnectionHandle {
  ConnectionId id = 0;
  std::shared_ptr<Stream> stream;
  ConnectionContext context;
  /// Child of the manager's cancellation root.  Cancelled on Close()/Shutdown().
  CancelToken token;
};

/// Unified connection manager.  Loop-affine for operations that touch streams
/// (Adopt/Sweep/Close), while stats/Find and Shutdown are thread-safe.
class UVPP_API ConnectionManager final
    : public std::enable_shared_from_this<ConnectionManager> {
 public:
  static Result<std::shared_ptr<ConnectionManager>> Create(Loop* loop,
                                                            ManagerOptions options = {});

  ConnectionManager(const ConnectionManager&) = delete;
  ConnectionManager& operator=(const ConnectionManager&) = delete;
  ~ConnectionManager();

  /// Adopt a stream into the manager, assigning a fresh connection id and
  /// filling missing context fields from the stream and current time.  The
  /// returned stream is a managed wrapper; the caller owns that shared_ptr and
  /// the manager also keeps it alive until closed/evicted.
  Result<ConnectionHandle> Adopt(std::shared_ptr<Stream> stream, ConnectionContext context);

  Result<std::shared_ptr<Stream>> Find(ConnectionId id) const;
  Result<ConnectionContext> Context(ConnectionId id) const;

  /// Close and remove one connection immediately.
  bool Close(ConnectionId id, int reason = 0);
  /// Close all active connections; returns how many were closed.
  std::size_t CloseAll(int reason = 0);
  /// Cancel root token, close the admission path and close all connections.
  void Shutdown(int reason = 0);
  bool shutdown() const noexcept;

  /// Prune peer-closed and policy-evicted connections.  `now_ns == 0` uses the
  /// monotonic clock; tests may pass a future value to simulate idle time.
  std::size_t Sweep(std::uint64_t now_ns = 0);

  std::size_t Count() const;
  std::size_t Count(ConnectionTag tag) const;
  ManagerStats Stats() const;
  CancelToken token() const noexcept;
  Loop* loop() const noexcept;
  const ManagerOptions& options() const noexcept;
  const ReconnectPolicy& reconnect_policy() const noexcept;

  /// Circuit-breaker gate keyed by (peer, transport).  Acquire returns
  /// UV_EAGAIN when open/cooling; RecordPeer reports the final outcome.
  Result<void> AcquirePeer(std::string_view peer, std::string_view transport);
  void RecordPeer(std::string_view peer, std::string_view transport,
                  circuit::Outcome outcome);
  const circuit::Breaker& breaker() const noexcept;

  // Called by the managed stream wrapper; public so custom adapters can report
  // activity without duplicating the stream wrapper.
  void RecordRead(ConnectionId id, std::size_t bytes) noexcept;
  void RecordWrite(ConnectionId id, std::size_t bytes) noexcept;

 private:
  struct Impl;
  explicit ConnectionManager(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace transport
}  // namespace uvpp

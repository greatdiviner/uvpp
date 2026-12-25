// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/path_set.h
/// @brief Multi-path evaluation, primary/backup selection and a switchable Stream.
///
/// `PathSet` probes a list of candidate routes (in parallel when a custom probe
/// is supplied; the default probe times a single-route `transport::Router`
/// dial), scores them by RTT / loss / bandwidth / cost, keeps a healthy primary
/// and ordered backups, and switches automatically when the primary degrades or
/// fails. `PathStream` is the upper-layer-facing `Stream`: it hides the switch
/// and retries an interrupted read/write on the new active stream without
/// replaying bytes that were already delivered.
#include <uvpp/core/cancel.h>
#include <uvpp/transport/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/kind.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace uvpp {

class Loop;

namespace transport {

using PathId = std::uint32_t;

enum class PathHealth : std::uint8_t {
  kUnknown = 0,
  kHealthy = 1,
  kDegraded = 2,
  kFailed = 3,
};
UVPP_API const char* PathHealthName(PathHealth health) noexcept;

/// One probe/report sample for a path. `reachable == false` means the path is
/// unusable; `status` carries the last error code for diagnostics.
struct PathMetrics {
  bool reachable = false;
  double rtt_ms = 0.0;
  double loss_rate = 0.0;      ///< 0..1
  double bandwidth_mbps = 0.0;
  int status = 0;
};

/// A candidate route. `id == 0` asks PathSet to assign one.
struct PathCandidate {
  PathId id = 0;
  std::string name;
  Endpoint endpoint;
  Kind kind = Kind::kTcp;
  double cost = 0.0;  ///< business cost (relay/egress price), higher = worse
};

struct PathSnapshot {
  PathCandidate candidate;
  PathMetrics metrics;
  PathHealth health = PathHealth::kUnknown;
  double score = 0.0;  ///< lower is better
  std::uint32_t consecutive_failures = 0;
};

enum class SwitchReason : std::uint8_t {
  kNone = 0,
  kInitial = 1,
  kDegraded = 2,
  kFailed = 3,
  kBetterScore = 4,
};
UVPP_API const char* SwitchReasonName(SwitchReason reason) noexcept;

struct PathSelection {
  PathId primary = 0;  ///< 0 when no path is currently viable
  std::vector<PathId> backups;
  PathId previous = 0;
  bool switched = false;
  SwitchReason reason = SwitchReason::kNone;
};

struct PathSwitchEvent {
  PathId previous = 0;
  PathId primary = 0;
  SwitchReason reason = SwitchReason::kNone;
};

struct PathSetOptions {
  /// Score = rtt_ms*rtt_weight + loss_rate*1000*loss_weight
  ///         + candidate.cost*cost_weight - bandwidth_mbps*bandwidth_weight.
  double rtt_weight = 1.0;
  double loss_weight = 1000.0;
  double bandwidth_weight = 0.1;
  double cost_weight = 10.0;

  double max_rtt_ms = 800.0;
  double max_loss_rate = 0.2;
  double min_bandwidth_mbps = 0.0;
  std::uint32_t max_consecutive_failures = 2;

  /// When false a still-viable primary is kept even if a backup scores better;
  /// failover still happens if the primary stops being viable.
  bool auto_switch = true;
  std::chrono::milliseconds probe_timeout{2000};

  /// Custom probe; when empty PathSet times a single-route Router dial.
  using ProbeFn =
      std::function<Task<Result<PathMetrics>>(const PathCandidate&, CancelToken)>;
  ProbeFn probe;

  /// Invoked on the loop thread whenever the primary changes.
  std::function<void(const PathSwitchEvent&)> on_switch;
};

struct PathSetStats {
  std::uint64_t evaluations = 0;
  std::uint64_t probes = 0;
  std::uint64_t probe_failures = 0;
  std::uint64_t reports = 0;
  std::uint64_t switches = 0;
};

/// Loop-affine multi-path selector. `Evaluate()` probes every path in parallel
/// and recomputes primary/backups; `Report()` feeds an incremental sample (for
/// example from runtime telemetry) that can trigger an immediate switch.
class UVPP_API PathSet final : public std::enable_shared_from_this<PathSet> {
 public:
  static Result<std::shared_ptr<PathSet>> Create(Loop* loop, PathSetOptions options = {});

  PathSet(const PathSet&) = delete;
  PathSet& operator=(const PathSet&) = delete;
  ~PathSet();

  Result<PathId> AddPath(PathCandidate candidate);
  bool RemovePath(PathId id);
  void Clear();

  std::vector<PathSnapshot> snapshot() const;
  Result<PathSnapshot> Get(PathId id) const;

  /// Probe all paths in parallel (bounded by `probe_timeout`) and select.
  Task<Result<PathSelection>> Evaluate(CancelToken token = {});

  /// Feed metrics for one path and re-evaluate the selection immediately.
  Result<PathSelection> Report(PathId id, PathMetrics metrics);

  PathId primary() const noexcept;
  std::optional<PathSelection> selection() const;
  const PathSetOptions& options() const noexcept;
  PathSetStats stats() const;
  Loop* loop() const noexcept;
  void Close();

 private:
  struct Impl;
  explicit PathSet(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

/// Upper-layer-facing switchable `Stream`. All calls delegate to the current
/// active stream; switching cancels an in-flight operation on the old stream
/// and transparently retries it on the new one (bytes already returned are
/// never replayed, so a switch cannot duplicate data).
class UVPP_API PathStream final : public Stream,
                                  public std::enable_shared_from_this<PathStream> {
 public:
  static Result<std::shared_ptr<PathStream>> Create(Loop* loop,
                                                    std::shared_ptr<Stream> initial);

  PathStream(const PathStream&) = delete;
  PathStream& operator=(const PathStream&) = delete;
  ~PathStream() override;

  /// Replace the active stream. The old stream is cancelled and closed after
  /// the swap; a parked Read/Write/Drain/WaitClosed on it is retried on `next`.
  Result<void> SwitchTo(std::shared_ptr<Stream> next);

  std::shared_ptr<Stream> current() const noexcept;
  std::uint64_t generation() const noexcept;

  Loop* loop() const noexcept override;
  bool IsOpen() const noexcept override;
  std::string LocalName() const override;
  std::string PeerName() const override;
  Endpoint local_endpoint() const override;
  Endpoint peer_endpoint() const override;

  Task<Result<std::string>> ReadChunk(CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteV(std::span<const std::string_view> parts,
                                   CancelToken token = {}) override;
  Task<Result<std::size_t>> WriteShared(std::shared_ptr<const ByteBuffer> owner,
                                        std::string_view slice = {},
                                        CancelToken token = {}) override;
  std::size_t WriteQueueSize() const noexcept override;
  Task<Result<void>> Drain(std::size_t low = 0, CancelToken token = {}) override;
  void SetWritePool(std::shared_ptr<ByteBufferPool> pool) override;
  Task<Result<void>> Shutdown(CancelToken token = {}) override;
  Task<Result<void>> WaitClosed(CancelToken token = {}) override;
  void Close() noexcept override;

 private:
  struct Impl;
  explicit PathStream(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace transport
}  // namespace uvpp

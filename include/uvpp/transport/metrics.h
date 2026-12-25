// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/metrics.h
/// @brief Tagged, fixed-cardinality observability for the three transport scenarios.
///
/// `ScenarioMetrics` is both a small atomic read-model and a `metrics::MetricSink`:
/// Router/ConnectionManager events (which already carry `tag=` / `transport=`
/// labels) and optional ICE events are folded into four fixed `ConnectionTag`
/// buckets (unknown/client/p2p_peer/server_to_server), with an additional
/// transport-kind breakdown kept in the in-memory snapshot.  No tenant or remote
/// address enters a label, so cardinality is strictly bounded.
///
/// When constructed with a `metrics::Registry`, the same numbers are registered as
/// labelled metrics (`labels = "tag=client"` etc.) so `Reporter` can emit deltas
/// with labels while hot paths stay lock-free atomic increments.

#include <uvpp/core/export.h>
#include <uvpp/observability/metric_sink.h>
#include <uvpp/core/result.h>
#include <uvpp/transport/context.h>
#include <uvpp/transport/kind.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

#if !defined(UVPP_HAS_TRANSPORT_METRICS)
#define UVPP_HAS_TRANSPORT_METRICS 1
#endif

#if UVPP_HAS_TRANSPORT_METRICS

namespace uvpp {
namespace metrics {
class Registry;
}
namespace transport {

inline constexpr std::size_t kConnectionTagCount = 4;
inline constexpr std::size_t kTransportKindCount = 7;
inline constexpr std::size_t kP2pSelectedModeCount = 5;      ///< 0 none, 1 QUIC, 2 KCP, 3 KCP+FEC, 4 TCP direct
inline constexpr std::size_t kP2pNegotiationPhaseCount = 9;  ///< P2pNegotiationState 0..8
inline constexpr std::size_t kP2pUdpDropReasonCount = 9;     ///< P2pUdpDropReason 1..9 (0 unused)

/// One fixed `(tag, transport)` counter bucket.  Plain values; copied out by value.
struct ScenarioCellSnapshot {
  ConnectionTag tag = ConnectionTag::kUnknown;
  Kind transport = Kind::kTcp;
  std::uint64_t connections_attempted = 0;
  std::uint64_t connections_opened = 0;
  std::int64_t connections_active = 0;
  std::uint64_t connections_closed = 0;
  std::uint64_t connections_failed = 0;
  std::uint64_t connections_timeouts = 0;
  std::uint64_t dial_attempts = 0;
  std::uint64_t dial_successes = 0;
  std::uint64_t dial_failures = 0;
  std::uint64_t tx_bytes = 0;
  std::uint64_t rx_bytes = 0;
  std::uint64_t tx_packets = 0;
  std::uint64_t rx_packets = 0;
  std::uint64_t retransmits = 0;
  std::uint64_t packet_loss = 0;
  std::uint64_t rtt_count = 0;
  double rtt_sum_ms = 0.0;
  std::uint64_t hole_punch_stun_requests = 0;
  std::uint64_t hole_punch_pairs_succeeded = 0;
  std::uint64_t hole_punch_pairs_failed = 0;
  std::uint64_t hole_punch_check_count = 0;
  double hole_punch_check_sum_ms = 0.0;
  std::uint64_t hole_punch_relay_fallbacks = 0;
  std::uint64_t streams_closed = 0;
  std::uint64_t kcp_migrate_secure = 0;
  std::uint64_t kcp_migrate_tag = 0;
  std::uint64_t kcp_migrate_refused_plain = 0;
  std::uint64_t kcp_migrate_invalid_tag = 0;
  std::int64_t pending_requests = 0;
};

/// Aggregated view of one `ConnectionTag` plus its per-transport breakdown.
struct ScenarioTagSnapshot {
  ConnectionTag tag = ConnectionTag::kUnknown;
  std::array<ScenarioCellSnapshot, kTransportKindCount> by_transport{};
  std::uint64_t connections_attempted = 0;
  std::uint64_t connections_opened = 0;
  std::int64_t connections_active = 0;
  std::uint64_t connections_closed = 0;
  std::uint64_t connections_failed = 0;
  std::uint64_t connections_timeouts = 0;
  std::uint64_t dial_attempts = 0;
  std::uint64_t dial_successes = 0;
  std::uint64_t dial_failures = 0;
  std::uint64_t tx_bytes = 0;
  std::uint64_t rx_bytes = 0;
  std::uint64_t tx_packets = 0;
  std::uint64_t rx_packets = 0;
  std::uint64_t retransmits = 0;
  std::uint64_t packet_loss = 0;
  std::uint64_t rtt_count = 0;
  double rtt_sum_ms = 0.0;
  std::uint64_t hole_punch_stun_requests = 0;
  std::uint64_t hole_punch_pairs_succeeded = 0;
  std::uint64_t hole_punch_pairs_failed = 0;
  std::uint64_t hole_punch_check_count = 0;
  double hole_punch_check_sum_ms = 0.0;
  std::uint64_t hole_punch_relay_fallbacks = 0;
  std::uint64_t streams_closed = 0;
  std::uint64_t kcp_migrate_secure = 0;
  std::uint64_t kcp_migrate_tag = 0;
  std::uint64_t kcp_migrate_refused_plain = 0;
  std::uint64_t kcp_migrate_invalid_tag = 0;
  std::int64_t pending_requests = 0;

  // --- v4.10 unified P2P / UVNP observability (fixed low-cardinality buckets) ---
  std::uint64_t stun_success = 0;
  std::uint64_t stun_failure = 0;
  std::uint64_t stun_count = 0;
  double stun_sum_ms = 0.0;
  std::uint64_t binder_tx = 0;
  std::uint64_t binder_rx = 0;
  std::uint64_t punch_success = 0;
  std::uint64_t punch_failure = 0;
  std::uint64_t punch_count = 0;
  double punch_sum_ms = 0.0;
  std::uint64_t path_probe_sent = 0;
  std::uint64_t path_probe_received = 0;
  std::uint64_t path_probe_timeout = 0;
  std::uint64_t path_probe_failed = 0;
  std::uint64_t path_probe_pmtu_fallback = 0;
  std::uint64_t path_probe_rtt_count = 0;
  double path_probe_rtt_sum_ms = 0.0;
  std::array<std::uint64_t, kP2pSelectedModeCount> negotiate_selected_modes{};
  std::uint64_t mode_switch_requested = 0;
  std::uint64_t mode_switch_accepted = 0;
  std::uint64_t mode_switch_rejected = 0;
  std::uint64_t mode_switch_rollback = 0;
  std::uint64_t migrate_success = 0;
  std::uint64_t migrate_failure = 0;
  std::uint64_t migrate_rollback = 0;
  std::uint64_t socket_port_rotated = 0;
  std::uint16_t last_rotated_port = 0;
  std::array<std::uint64_t, kP2pUdpDropReasonCount> udp_drops{};
  std::array<std::uint64_t, kP2pNegotiationPhaseCount> negotiation_phases{};

  double AverageStunMs() const noexcept {
    return stun_count == 0 ? 0.0 : stun_sum_ms / static_cast<double>(stun_count);
  }
  double AveragePunchMs() const noexcept {
    return punch_count == 0 ? 0.0 : punch_sum_ms / static_cast<double>(punch_count);
  }
  double AveragePathProbeRttMs() const noexcept {
    return path_probe_rtt_count == 0
               ? 0.0
               : path_probe_rtt_sum_ms / static_cast<double>(path_probe_rtt_count);
  }

  /// RTT 均值（ms）；没有样本时为 0。
  double AverageRttMs() const noexcept {
    return rtt_count == 0 ? 0.0 : rtt_sum_ms / static_cast<double>(rtt_count);
  }
  double AverageHolePunchCheckMs() const noexcept {
    return hole_punch_check_count == 0
               ? 0.0
               : hole_punch_check_sum_ms / static_cast<double>(hole_punch_check_count);
  }
  /// 重传率 = retransmits / tx_packets，夹在 [0, 1]；无发送时为 0。
  double RetransmitRate() const noexcept {
    if (tx_packets == 0) return 0.0;
    const double ratio = static_cast<double>(retransmits) / static_cast<double>(tx_packets);
    return ratio > 1.0 ? 1.0 : ratio;
  }
  /// 打洞成功率 = succeeded / (succeeded + failed)；无结果时为 0。
  double HolePunchSuccessRate() const noexcept {
    const std::uint64_t total = hole_punch_pairs_succeeded + hole_punch_pairs_failed;
    if (total == 0) return 0.0;
    return static_cast<double>(hole_punch_pairs_succeeded) / static_cast<double>(total);
  }
};

struct ScenarioSnapshot {
  std::array<ScenarioTagSnapshot, kConnectionTagCount> by_tag{};
  const ScenarioTagSnapshot& Tag(ConnectionTag tag) const noexcept {
    const auto raw = static_cast<std::size_t>(tag);
    return by_tag[raw < kConnectionTagCount ? raw : 0];
  }
};

class UVPP_API ScenarioMetrics final : public metrics::MetricSink {
 public:
  struct Options {
    /// 可选：把同一批按 tag 聚合的指标注册进既有 Registry（Registry 须比本对象活得久）。
    metrics::Registry* registry = nullptr;
  };

  static Result<std::shared_ptr<ScenarioMetrics>> Create();
  static Result<std::shared_ptr<ScenarioMetrics>> Create(Options options);

  ScenarioMetrics(const ScenarioMetrics&) = delete;
  ScenarioMetrics& operator=(const ScenarioMetrics&) = delete;
  ~ScenarioMetrics() override;

  // --- MetricSink ingestion (Router / ConnectionManager / ICE) ----------------
  void OnCounter(std::string_view name, double value, std::string_view labels,
                 std::string_view unit) override;
  void OnGauge(std::string_view name, double value, std::string_view labels,
               std::string_view unit) override;
  void OnHistogram(std::string_view name, double value, std::string_view labels,
                   std::string_view unit) override;
  void OnEvent(std::string_view name, std::string_view labels,
               std::string_view detail) override;

  // --- Direct producer API (usable without a MetricSink) ----------------------
  void RecordConnectionAttempt(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  /// 打开一条连接：opened +1，active +1。
  void RecordConnectionOpened(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  /// 正常关闭：closed +1，active 非负 -1。
  void RecordConnectionClosed(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  /// 连接失败/拒绝；timeout=true 时额外计 timeouts。
  void RecordConnectionFailed(ConnectionTag tag, Kind kind, bool timeout = false,
                              std::uint64_t count = 1) noexcept;
  void RecordTimeout(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordBytes(ConnectionTag tag, Kind kind, std::uint64_t rx_bytes,
                   std::uint64_t tx_bytes) noexcept;
  void RecordPacketsSent(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordPacketsReceived(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordRetransmits(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordPacketLoss(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordRtt(ConnectionTag tag, Kind kind, double rtt_ms) noexcept;
  void RecordHolePunchStunRequest(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordHolePunchSuccess(ConnectionTag tag, Kind kind, double check_ms = -1.0) noexcept;
  void RecordHolePunchFailure(ConnectionTag tag, Kind kind, double check_ms = -1.0) noexcept;
  void RecordHolePunchCheck(ConnectionTag tag, Kind kind, double check_ms) noexcept;
  void RecordHolePunchRelayFallback(ConnectionTag tag, Kind kind,
                                    std::uint64_t count = 1) noexcept;

  /// KCP（或统一 P2P 数据面）地址迁移计数，按连接标签与传输类型分桶。
  void RecordKcpMigrateSecure(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordKcpMigrateTag(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordKcpMigrateRefusedPlain(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;
  void RecordKcpMigrateInvalidTag(ConnectionTag tag, Kind kind, std::uint64_t count = 1) noexcept;

  // --- v4.10 P2P/UVNP direct producer API (bucketed by tag, no high-cardinality labels) ---
  void RecordP2pStunResult(ConnectionTag tag, bool success, double duration_ms = -1.0) noexcept;
  void RecordP2pBinderTx(ConnectionTag tag, std::uint64_t count = 1) noexcept;
  void RecordP2pBinderRx(ConnectionTag tag, std::uint64_t count = 1) noexcept;
  void RecordP2pPunchResult(ConnectionTag tag, bool success, double check_ms = -1.0) noexcept;
  void RecordP2pPathProbeSent(ConnectionTag tag, std::uint64_t count = 1) noexcept;
  void RecordP2pPathProbeReceived(ConnectionTag tag, double rtt_ms = -1.0) noexcept;
  void RecordP2pPathProbeTimeout(ConnectionTag tag, std::uint64_t count = 1) noexcept;
  void RecordP2pPathProbeFailed(ConnectionTag tag, std::uint64_t count = 1) noexcept;
  void RecordP2pPathProbePmtuFallback(ConnectionTag tag, std::uint64_t count = 1) noexcept;
  /// phase: P2pNegotiationState numeric value (0..8).
  void RecordP2pNegotiationPhase(ConnectionTag tag, std::uint8_t phase) noexcept;
  /// mode: P2pDataMode numeric value (0..4).
  void RecordP2pNegotiationSelectedMode(ConnectionTag tag, std::uint8_t mode) noexcept;
  void RecordP2pModeSwitchRequested(ConnectionTag tag, std::uint64_t count = 1) noexcept;
  void RecordP2pModeSwitchResult(ConnectionTag tag, bool accepted, bool rollback = false) noexcept;
  void RecordP2pMigrateResult(ConnectionTag tag, bool success, bool rollback = false) noexcept;
  void RecordP2pSocketPortRotated(ConnectionTag tag, std::uint16_t port) noexcept;
  /// reason: P2pUdpDropReason numeric value (1..9).
  void RecordP2pUdpDrop(ConnectionTag tag, std::uint8_t reason) noexcept;

  /// pending 请求计数（客户端在途请求 / 服务端活动请求）。Add 后不会小于 0。
  void AddPendingRequests(ConnectionTag tag, Kind kind, std::int64_t delta) noexcept;
  void SetPendingRequests(ConnectionTag tag, Kind kind, std::int64_t value) noexcept;
  std::int64_t PendingRequests(ConnectionTag tag) const noexcept;

  // --- Reads ------------------------------------------------------------------
  ScenarioTagSnapshot TagSnapshot(ConnectionTag tag) const noexcept;
  ScenarioSnapshot Snapshot() const noexcept;

  struct Stats {
    std::uint64_t mapped = 0;
    std::uint64_t unmapped = 0;
  };
  Stats stats() const noexcept;

  /// 清空所有桶和已注册句柄（Registry 条目保留）。
  void Reset() noexcept;

  metrics::Registry* registry() const noexcept;

  /// RAII pending 请求作用域：构造 +1，析构 -1；metrics 可为空。
  class PendingScope {
   public:
    PendingScope(ScenarioMetrics* metrics, ConnectionTag tag, Kind kind) noexcept
        : metrics_(metrics), tag_(tag), kind_(kind) {
      if (metrics_ != nullptr) metrics_->AddPendingRequests(tag_, kind_, 1);
    }
    ~PendingScope() {
      if (metrics_ != nullptr) metrics_->AddPendingRequests(tag_, kind_, -1);
    }
    PendingScope(const PendingScope&) = delete;
    PendingScope& operator=(const PendingScope&) = delete;

   private:
    ScenarioMetrics* metrics_ = nullptr;
    ConnectionTag tag_ = ConnectionTag::kUnknown;
    Kind kind_ = Kind::kTcp;
  };

 private:
  struct Impl;
  explicit ScenarioMetrics(Options options);
  std::unique_ptr<Impl> impl_;
};

}  // namespace transport
}  // namespace uvpp

#endif  // UVPP_HAS_TRANSPORT_METRICS

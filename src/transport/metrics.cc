// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/metrics.h>

#include <uvpp/observability/metrics.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>
#include <string_view>

namespace uvpp {
namespace transport {
namespace {

constexpr std::size_t kRttBoundCount = 9;
constexpr double kRttBounds[kRttBoundCount] = {1, 5, 10, 20, 50, 100, 250, 500, 1000};
constexpr std::size_t kCheckBoundCount = 8;
constexpr double kCheckBounds[kCheckBoundCount] = {5, 10, 25, 50, 100, 250, 500, 1000};

std::size_t TagIndex(ConnectionTag tag) noexcept {
  const auto raw = static_cast<std::size_t>(tag);
  return raw < kConnectionTagCount ? raw : 0;
}

std::size_t KindIndex(Kind kind) noexcept {
  const auto raw = static_cast<std::size_t>(kind);
  return raw < kTransportKindCount ? raw : 0;
}

ConnectionTag TagForIndex(std::size_t index) noexcept {
  return static_cast<ConnectionTag>(index < kConnectionTagCount ? index : 0);
}

Kind KindForIndex(std::size_t index) noexcept {
  return static_cast<Kind>(index < kTransportKindCount ? index : 0);
}

std::string_view FindLabel(std::string_view labels, std::string_view key) noexcept {
  std::size_t pos = 0;
  while (pos < labels.size()) {
    const std::size_t end = labels.find(',', pos);
    const std::string_view part =
        labels.substr(pos, end == std::string_view::npos ? labels.size() - pos : end - pos);
    const std::size_t eq = part.find('=');
    if (eq != std::string_view::npos && part.substr(0, eq) == key) {
      return part.substr(eq + 1);
    }
    if (end == std::string_view::npos) break;
    pos = end + 1;
  }
  return {};
}

Kind ParseKindLabel(std::string_view labels, bool hole_punch) noexcept {
  std::string_view value = FindLabel(labels, "transport");
  if (value.empty()) value = FindLabel(labels, "kind");
  if (!value.empty()) {
    for (std::size_t i = 0; i < kTransportKindCount; ++i) {
      const Kind candidate = KindForIndex(i);
      if (value == KindName(candidate)) return candidate;
    }
  }
  return hole_punch ? Kind::kP2p : Kind::kTcp;
}

ConnectionTag ParseTagLabel(std::string_view labels) noexcept {
  return ParseConnectionTag(FindLabel(labels, "tag"));
}

std::uint64_t CountFromDouble(double value) noexcept {
  if (!(value > 0.0) || !std::isfinite(value)) return 0;
  return static_cast<std::uint64_t>(value + 0.5);
}

std::int64_t SignedFromDouble(double value) noexcept {
  if (!std::isfinite(value)) return 0;
  return static_cast<std::int64_t>(value);
}

void AddNonNegative(std::atomic<std::int64_t>& value, std::int64_t delta) noexcept {
  if (delta == 0) return;
  std::int64_t current = value.load(std::memory_order_relaxed);
  for (;;) {
    std::int64_t next = current + delta;
    if (next < 0) next = 0;
    if (value.compare_exchange_weak(current, next, std::memory_order_relaxed)) return;
  }
}

void DecNonNegative(std::atomic<std::int64_t>& value, std::uint64_t count) noexcept {
  if (count == 0) return;
  std::int64_t current = value.load(std::memory_order_relaxed);
  for (;;) {
    std::int64_t next = current - static_cast<std::int64_t>(count);
    if (next < 0) next = 0;
    if (value.compare_exchange_weak(current, next, std::memory_order_relaxed)) return;
  }
}

void AddDouble(std::atomic<double>& value, double delta) noexcept {
  if (!std::isfinite(delta) || delta <= 0.0) return;
  double current = value.load(std::memory_order_relaxed);
  for (;;) {
    const double next = current + delta;
    if (value.compare_exchange_weak(current, next, std::memory_order_relaxed)) return;
  }
}

std::uint32_t ParseUIntLabel(std::string_view labels, std::string_view key,
                             std::uint32_t fallback = 0) noexcept {
  const std::string_view value = FindLabel(labels, key);
  if (value.empty()) return fallback;
  std::uint32_t out = 0;
  for (char ch : value) {
    if (ch < '0' || ch > '9') return fallback;
    out = out * 10u + static_cast<std::uint32_t>(ch - '0');
    if (out > 100000u) return fallback;
  }
  return out;
}

struct P2pTagCell {
  std::atomic<std::uint64_t> stun_success{0};
  std::atomic<std::uint64_t> stun_failure{0};
  std::atomic<std::uint64_t> stun_count{0};
  std::atomic<double> stun_sum_ms{0.0};
  std::atomic<std::uint64_t> binder_tx{0};
  std::atomic<std::uint64_t> binder_rx{0};
  std::atomic<std::uint64_t> punch_success{0};
  std::atomic<std::uint64_t> punch_failure{0};
  std::atomic<std::uint64_t> punch_count{0};
  std::atomic<double> punch_sum_ms{0.0};
  std::atomic<std::uint64_t> path_probe_sent{0};
  std::atomic<std::uint64_t> path_probe_received{0};
  std::atomic<std::uint64_t> path_probe_timeout{0};
  std::atomic<std::uint64_t> path_probe_failed{0};
  std::atomic<std::uint64_t> path_probe_pmtu_fallback{0};
  std::atomic<std::uint64_t> path_probe_rtt_count{0};
  std::atomic<double> path_probe_rtt_sum_ms{0.0};
  std::array<std::atomic<std::uint64_t>, kP2pSelectedModeCount> selected_modes{};
  std::atomic<std::uint64_t> mode_switch_requested{0};
  std::atomic<std::uint64_t> mode_switch_accepted{0};
  std::atomic<std::uint64_t> mode_switch_rejected{0};
  std::atomic<std::uint64_t> mode_switch_rollback{0};
  std::atomic<std::uint64_t> migrate_success{0};
  std::atomic<std::uint64_t> migrate_failure{0};
  std::atomic<std::uint64_t> migrate_rollback{0};
  std::atomic<std::uint64_t> socket_port_rotated{0};
  std::atomic<std::uint32_t> last_rotated_port{0};
  std::array<std::atomic<std::uint64_t>, kP2pUdpDropReasonCount> udp_drops{};
  std::array<std::atomic<std::uint64_t>, kP2pNegotiationPhaseCount> negotiation_phases{};

  void Reset() noexcept {
    for (auto* counter : {&stun_success, &stun_failure, &stun_count, &binder_tx, &binder_rx,
                          &punch_success, &punch_failure, &punch_count, &path_probe_sent,
                          &path_probe_received, &path_probe_timeout, &path_probe_failed,
                          &path_probe_pmtu_fallback, &path_probe_rtt_count,
                          &mode_switch_requested, &mode_switch_accepted,
                          &mode_switch_rejected, &mode_switch_rollback, &migrate_success,
                          &migrate_failure, &migrate_rollback, &socket_port_rotated}) {
      counter->store(0, std::memory_order_relaxed);
    }
    for (auto& c : selected_modes) c.store(0, std::memory_order_relaxed);
    for (auto& c : udp_drops) c.store(0, std::memory_order_relaxed);
    for (auto& c : negotiation_phases) c.store(0, std::memory_order_relaxed);
    last_rotated_port.store(0, std::memory_order_relaxed);
    stun_sum_ms.store(0.0, std::memory_order_relaxed);
    punch_sum_ms.store(0.0, std::memory_order_relaxed);
    path_probe_rtt_sum_ms.store(0.0, std::memory_order_relaxed);
  }

  void CopyTo(ScenarioTagSnapshot* out) const noexcept {
    out->stun_success = stun_success.load(std::memory_order_relaxed);
    out->stun_failure = stun_failure.load(std::memory_order_relaxed);
    out->stun_count = stun_count.load(std::memory_order_relaxed);
    out->stun_sum_ms = stun_sum_ms.load(std::memory_order_relaxed);
    out->binder_tx = binder_tx.load(std::memory_order_relaxed);
    out->binder_rx = binder_rx.load(std::memory_order_relaxed);
    out->punch_success = punch_success.load(std::memory_order_relaxed);
    out->punch_failure = punch_failure.load(std::memory_order_relaxed);
    out->punch_count = punch_count.load(std::memory_order_relaxed);
    out->punch_sum_ms = punch_sum_ms.load(std::memory_order_relaxed);
    out->path_probe_sent = path_probe_sent.load(std::memory_order_relaxed);
    out->path_probe_received = path_probe_received.load(std::memory_order_relaxed);
    out->path_probe_timeout = path_probe_timeout.load(std::memory_order_relaxed);
    out->path_probe_failed = path_probe_failed.load(std::memory_order_relaxed);
    out->path_probe_pmtu_fallback = path_probe_pmtu_fallback.load(std::memory_order_relaxed);
    out->path_probe_rtt_count = path_probe_rtt_count.load(std::memory_order_relaxed);
    out->path_probe_rtt_sum_ms = path_probe_rtt_sum_ms.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kP2pSelectedModeCount; ++i) {
      out->negotiate_selected_modes[i] = selected_modes[i].load(std::memory_order_relaxed);
    }
    out->mode_switch_requested = mode_switch_requested.load(std::memory_order_relaxed);
    out->mode_switch_accepted = mode_switch_accepted.load(std::memory_order_relaxed);
    out->mode_switch_rejected = mode_switch_rejected.load(std::memory_order_relaxed);
    out->mode_switch_rollback = mode_switch_rollback.load(std::memory_order_relaxed);
    out->migrate_success = migrate_success.load(std::memory_order_relaxed);
    out->migrate_failure = migrate_failure.load(std::memory_order_relaxed);
    out->migrate_rollback = migrate_rollback.load(std::memory_order_relaxed);
    out->socket_port_rotated = socket_port_rotated.load(std::memory_order_relaxed);
    out->last_rotated_port =
        static_cast<std::uint16_t>(last_rotated_port.load(std::memory_order_relaxed));
    for (std::size_t i = 0; i < kP2pUdpDropReasonCount; ++i) {
      out->udp_drops[i] = udp_drops[i].load(std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < kP2pNegotiationPhaseCount; ++i) {
      out->negotiation_phases[i] = negotiation_phases[i].load(std::memory_order_relaxed);
    }
  }
};

struct Cell {
  std::atomic<std::uint64_t> connections_attempted{0};
  std::atomic<std::uint64_t> connections_opened{0};
  std::atomic<std::int64_t> connections_active{0};
  std::atomic<std::uint64_t> connections_closed{0};
  std::atomic<std::uint64_t> connections_failed{0};
  std::atomic<std::uint64_t> connections_timeouts{0};
  std::atomic<std::uint64_t> dial_attempts{0};
  std::atomic<std::uint64_t> dial_successes{0};
  std::atomic<std::uint64_t> dial_failures{0};
  std::atomic<std::uint64_t> tx_bytes{0};
  std::atomic<std::uint64_t> rx_bytes{0};
  std::atomic<std::uint64_t> tx_packets{0};
  std::atomic<std::uint64_t> rx_packets{0};
  std::atomic<std::uint64_t> retransmits{0};
  std::atomic<std::uint64_t> packet_loss{0};
  std::atomic<std::uint64_t> rtt_count{0};
  std::atomic<double> rtt_sum_ms{0.0};
  std::atomic<std::uint64_t> hole_punch_stun_requests{0};
  std::atomic<std::uint64_t> hole_punch_pairs_succeeded{0};
  std::atomic<std::uint64_t> hole_punch_pairs_failed{0};
  std::atomic<std::uint64_t> hole_punch_check_count{0};
  std::atomic<double> hole_punch_check_sum_ms{0.0};
  std::atomic<std::uint64_t> hole_punch_relay_fallbacks{0};
  std::atomic<std::uint64_t> streams_closed{0};
  std::atomic<std::uint64_t> kcp_migrate_secure{0};
  std::atomic<std::uint64_t> kcp_migrate_tag{0};
  std::atomic<std::uint64_t> kcp_migrate_refused_plain{0};
  std::atomic<std::uint64_t> kcp_migrate_invalid_tag{0};
  std::atomic<std::int64_t> pending_requests{0};

  void Reset() noexcept {
    for (auto* counter : {&connections_attempted, &connections_opened, &connections_closed,
                          &connections_failed, &connections_timeouts, &dial_attempts,
                          &dial_successes, &dial_failures, &tx_bytes, &rx_bytes, &tx_packets,
                          &rx_packets, &retransmits, &packet_loss, &rtt_count,
                          &hole_punch_stun_requests, &hole_punch_pairs_succeeded,
                          &hole_punch_pairs_failed, &hole_punch_check_count,
                          &hole_punch_relay_fallbacks, &streams_closed,
                          &kcp_migrate_secure, &kcp_migrate_tag, &kcp_migrate_refused_plain,
                          &kcp_migrate_invalid_tag}) {
      counter->store(0, std::memory_order_relaxed);
    }
    connections_active.store(0, std::memory_order_relaxed);
    pending_requests.store(0, std::memory_order_relaxed);
    rtt_sum_ms.store(0.0, std::memory_order_relaxed);
    hole_punch_check_sum_ms.store(0.0, std::memory_order_relaxed);
  }
};

struct TagHandles {
  metrics::Counter* connections_attempts = nullptr;
  metrics::Counter* connections_opened = nullptr;
  metrics::Gauge* connections_active = nullptr;
  metrics::Counter* connections_closed = nullptr;
  metrics::Counter* connections_failed = nullptr;
  metrics::Counter* connections_timeouts = nullptr;
  metrics::Counter* tx_bytes = nullptr;
  metrics::Counter* rx_bytes = nullptr;
  metrics::Counter* tx_packets = nullptr;
  metrics::Counter* rx_packets = nullptr;
  metrics::Counter* retransmits = nullptr;
  metrics::Counter* packet_loss = nullptr;
  metrics::Gauge* retransmit_rate_permille = nullptr;
  metrics::Histogram* rtt_ms = nullptr;
  metrics::Counter* hole_punch_stun_requests = nullptr;
  metrics::Counter* hole_punch_pairs_succeeded = nullptr;
  metrics::Counter* hole_punch_pairs_failed = nullptr;
  metrics::Counter* hole_punch_relay_fallbacks = nullptr;
  metrics::Histogram* hole_punch_check_ms = nullptr;
  metrics::Gauge* hole_punch_success_rate_permille = nullptr;
  metrics::Counter* streams_closed = nullptr;
  metrics::Counter* kcp_migrate_secure = nullptr;
  metrics::Counter* kcp_migrate_tag = nullptr;
  metrics::Counter* kcp_migrate_refused_plain = nullptr;
  metrics::Counter* kcp_migrate_invalid_tag = nullptr;
  metrics::Gauge* pending_requests = nullptr;

  bool Valid() const noexcept {
    return connections_attempts != nullptr && connections_opened != nullptr &&
           connections_active != nullptr && connections_closed != nullptr &&
           connections_failed != nullptr && connections_timeouts != nullptr && tx_bytes != nullptr &&
           rx_bytes != nullptr && tx_packets != nullptr && rx_packets != nullptr &&
           retransmits != nullptr && packet_loss != nullptr &&
           retransmit_rate_permille != nullptr && rtt_ms != nullptr &&
           hole_punch_stun_requests != nullptr && hole_punch_pairs_succeeded != nullptr &&
           hole_punch_pairs_failed != nullptr && hole_punch_relay_fallbacks != nullptr &&
           hole_punch_check_ms != nullptr && hole_punch_success_rate_permille != nullptr &&
           streams_closed != nullptr && kcp_migrate_secure != nullptr &&
           kcp_migrate_tag != nullptr && kcp_migrate_refused_plain != nullptr &&
           kcp_migrate_invalid_tag != nullptr && pending_requests != nullptr;
  }

  void Reset() noexcept {
    for (auto* counter : {connections_attempts, connections_opened, connections_closed,
                          connections_failed, connections_timeouts, tx_bytes, rx_bytes,
                          tx_packets, rx_packets, retransmits, packet_loss,
                          hole_punch_stun_requests, hole_punch_pairs_succeeded,
                          hole_punch_pairs_failed, hole_punch_relay_fallbacks, streams_closed,
                          kcp_migrate_secure, kcp_migrate_tag, kcp_migrate_refused_plain,
                          kcp_migrate_invalid_tag}) {
      if (counter != nullptr) counter->Reset();
    }
    for (auto* gauge : {connections_active, retransmit_rate_permille,
                        hole_punch_success_rate_permille, pending_requests}) {
      if (gauge != nullptr) gauge->Reset();
    }
    for (auto* hist : {rtt_ms, hole_punch_check_ms}) {
      if (hist != nullptr) hist->Reset();
    }
  }
};

std::int64_t Permille(double ratio) noexcept {
  if (!std::isfinite(ratio) || ratio <= 0.0) return 0;
  if (ratio > 1.0) ratio = 1.0;
  return static_cast<std::int64_t>(ratio * 1000.0 + 0.5);
}

}  // namespace

struct ScenarioMetrics::Impl {
  explicit Impl(Options opts) : options(opts) {
    for (std::size_t t = 0; t < kConnectionTagCount; ++t) {
      for (std::size_t k = 0; k < kTransportKindCount; ++k) {
        (void)k;
      }
    }
  }

  Options options;
  std::array<std::array<Cell, kTransportKindCount>, kConnectionTagCount> cells;
  std::array<TagHandles, kConnectionTagCount> handles;
  std::array<P2pTagCell, kConnectionTagCount> p2p;
  std::atomic<std::uint64_t> mapped{0};
  std::atomic<std::uint64_t> unmapped{0};

  bool RegisterHandles() {
    if (options.registry == nullptr) return true;
    for (std::size_t t = 0; t < kConnectionTagCount; ++t) {
      const ConnectionTag tag = TagForIndex(t);
      const std::string labels = std::string("tag=") + TagName(tag);
      auto* registry = options.registry;
      TagHandles& h = handles[t];
      using C = metrics::CoreCategory;
      h.connections_attempts = registry->AddLabeledCounter(
          "uvpp.transport.connections.attempts", labels, "连接尝试数（按 tag）", C::kConnection);
      h.connections_opened = registry->AddLabeledCounter(
          "uvpp.transport.connections.opened", labels, "连接打开数（按 tag）", C::kConnection);
      h.connections_active = registry->AddLabeledGauge(
          "uvpp.transport.connections.active", labels, "活跃连接数（按 tag）", C::kConnection);
      h.connections_closed = registry->AddLabeledCounter(
          "uvpp.transport.connections.closed", labels, "正常关闭连接数（按 tag）", C::kConnection);
      h.connections_failed = registry->AddLabeledCounter(
          "uvpp.transport.connections.failed", labels, "连接失败数（按 tag）", C::kConnection);
      h.connections_timeouts = registry->AddLabeledCounter(
          "uvpp.transport.connections.timeouts", labels, "连接超时数（按 tag）", C::kConnection);
      h.tx_bytes = registry->AddLabeledCounter(
          "uvpp.transport.tx_bytes", labels, "发送字节数（按 tag）", C::kTransport);
      h.rx_bytes = registry->AddLabeledCounter(
          "uvpp.transport.rx_bytes", labels, "接收字节数（按 tag）", C::kTransport);
      h.tx_packets = registry->AddLabeledCounter(
          "uvpp.transport.tx_packets", labels, "发送包数（按 tag）", C::kTransport);
      h.rx_packets = registry->AddLabeledCounter(
          "uvpp.transport.rx_packets", labels, "接收包数（按 tag）", C::kTransport);
      h.retransmits = registry->AddLabeledCounter(
          "uvpp.transport.retransmits", labels, "重传包数（按 tag）", C::kTransport);
      h.packet_loss = registry->AddLabeledCounter(
          "uvpp.transport.packet_loss", labels, "丢包数（按 tag）", C::kTransport);
      h.retransmit_rate_permille = registry->AddLabeledGauge(
          "uvpp.transport.retransmit_rate_permille", labels, "重传率千分比（按 tag）",
          C::kTransport);
      h.rtt_ms = registry->AddLabeledHistogram(
          "uvpp.transport.rtt_ms", labels, std::vector<double>(kRttBounds, kRttBounds + kRttBoundCount),
          "RTT（ms，按 tag）", C::kTransport);
      h.hole_punch_stun_requests = registry->AddLabeledCounter(
          "uvpp.hole_punch.stun_requests", labels, "STUN/ICE 请求数（按 tag）", C::kHolePunch);
      h.hole_punch_pairs_succeeded = registry->AddLabeledCounter(
          "uvpp.hole_punch.pairs_succeeded", labels, "打洞成功候选对数（按 tag）", C::kHolePunch);
      h.hole_punch_pairs_failed = registry->AddLabeledCounter(
          "uvpp.hole_punch.pairs_failed", labels, "打洞失败候选对数（按 tag）", C::kHolePunch);
      h.hole_punch_relay_fallbacks = registry->AddLabeledCounter(
          "uvpp.hole_punch.relay_fallbacks", labels, "relay 降级次数（按 tag）", C::kHolePunch);
      h.hole_punch_check_ms = registry->AddLabeledHistogram(
          "uvpp.hole_punch.check_ms", labels,
          std::vector<double>(kCheckBounds, kCheckBounds + kCheckBoundCount),
          "连通性检查耗时（ms，按 tag）", C::kHolePunch);
      h.hole_punch_success_rate_permille = registry->AddLabeledGauge(
          "uvpp.hole_punch.success_rate_permille", labels, "打洞成功率千分比（按 tag）",
          C::kHolePunch);
      h.streams_closed = registry->AddLabeledCounter(
          "uvpp.transport.streams_closed", labels, "路由层流关闭事件数（按 tag）", C::kConnection);
      h.kcp_migrate_secure = registry->AddLabeledCounter(
          "uvpp.kcp.migrate_secure", labels, "KCP 密文认证迁移成功数（按 tag）", C::kTransport);
      h.kcp_migrate_tag = registry->AddLabeledCounter(
          "uvpp.kcp.migrate_tag", labels, "KCP 明文 Tag 迁移成功数（按 tag）", C::kTransport);
      h.kcp_migrate_refused_plain = registry->AddLabeledCounter(
          "uvpp.kcp.migrate_refused_plain", labels, "KCP 明文拒绝迁移数（按 tag）", C::kTransport);
      h.kcp_migrate_invalid_tag = registry->AddLabeledCounter(
          "uvpp.kcp.migrate_invalid_tag", labels, "KCP 明文 Tag 不匹配数（按 tag）", C::kTransport);
      h.pending_requests = registry->AddLabeledGauge(
          "uvpp.transport.pending_requests", labels, "在途/活动请求数（按 tag）", C::kTransport);
      if (!h.Valid()) return false;
    }
    return true;
  }

  Cell& cell(ConnectionTag tag, Kind kind) noexcept {
    return cells[TagIndex(tag)][KindIndex(kind)];
  }
  const Cell& cell(ConnectionTag tag, Kind kind) const noexcept {
    return cells[TagIndex(tag)][KindIndex(kind)];
  }
  TagHandles& handle(ConnectionTag tag) noexcept { return handles[TagIndex(tag)]; }
  P2pTagCell& p2p_cell(ConnectionTag tag) noexcept { return p2p[TagIndex(tag)]; }
  const P2pTagCell& p2p_cell(ConnectionTag tag) const noexcept { return p2p[TagIndex(tag)]; }

  std::int64_t SumPending(std::size_t tag_index) const noexcept {
    std::int64_t sum = 0;
    for (std::size_t k = 0; k < kTransportKindCount; ++k) {
      sum += cells[tag_index][k].pending_requests.load(std::memory_order_relaxed);
    }
    return sum;
  }

  std::uint64_t SumRetransmits(std::size_t tag_index) const noexcept {
    std::uint64_t sum = 0;
    for (std::size_t k = 0; k < kTransportKindCount; ++k) {
      sum += cells[tag_index][k].retransmits.load(std::memory_order_relaxed);
    }
    return sum;
  }

  std::uint64_t SumTxPackets(std::size_t tag_index) const noexcept {
    std::uint64_t sum = 0;
    for (std::size_t k = 0; k < kTransportKindCount; ++k) {
      sum += cells[tag_index][k].tx_packets.load(std::memory_order_relaxed);
    }
    return sum;
  }

  void RefreshRates(std::size_t tag_index) noexcept {
    TagHandles& h = handles[tag_index];
    if (h.retransmit_rate_permille == nullptr) return;
    const std::uint64_t tx = SumTxPackets(tag_index);
    const std::uint64_t retrans = SumRetransmits(tag_index);
    const double ratio = tx == 0 ? 0.0 : static_cast<double>(retrans) / static_cast<double>(tx);
    h.retransmit_rate_permille->Set(Permille(ratio));

    std::uint64_t ok = 0;
    std::uint64_t failed = 0;
    for (std::size_t k = 0; k < kTransportKindCount; ++k) {
      ok += cells[tag_index][k].hole_punch_pairs_succeeded.load(std::memory_order_relaxed);
      failed += cells[tag_index][k].hole_punch_pairs_failed.load(std::memory_order_relaxed);
    }
    const std::uint64_t total = ok + failed;
    h.hole_punch_success_rate_permille->Set(
        total == 0 ? 0 : Permille(static_cast<double>(ok) / static_cast<double>(total)));
  }

  void RefreshPending(std::size_t tag_index) noexcept {
    TagHandles& h = handles[tag_index];
    if (h.pending_requests != nullptr) h.pending_requests->Set(SumPending(tag_index));
  }

  ScenarioCellSnapshot CopyCell(std::size_t tag_index, std::size_t kind_index) const noexcept {
    const Cell& c = cells[tag_index][kind_index];
    ScenarioCellSnapshot out;
    out.tag = TagForIndex(tag_index);
    out.transport = KindForIndex(kind_index);
    out.connections_attempted = c.connections_attempted.load(std::memory_order_relaxed);
    out.connections_opened = c.connections_opened.load(std::memory_order_relaxed);
    out.connections_active = c.connections_active.load(std::memory_order_relaxed);
    out.connections_closed = c.connections_closed.load(std::memory_order_relaxed);
    out.connections_failed = c.connections_failed.load(std::memory_order_relaxed);
    out.connections_timeouts = c.connections_timeouts.load(std::memory_order_relaxed);
    out.dial_attempts = c.dial_attempts.load(std::memory_order_relaxed);
    out.dial_successes = c.dial_successes.load(std::memory_order_relaxed);
    out.dial_failures = c.dial_failures.load(std::memory_order_relaxed);
    out.tx_bytes = c.tx_bytes.load(std::memory_order_relaxed);
    out.rx_bytes = c.rx_bytes.load(std::memory_order_relaxed);
    out.tx_packets = c.tx_packets.load(std::memory_order_relaxed);
    out.rx_packets = c.rx_packets.load(std::memory_order_relaxed);
    out.retransmits = c.retransmits.load(std::memory_order_relaxed);
    out.packet_loss = c.packet_loss.load(std::memory_order_relaxed);
    out.rtt_count = c.rtt_count.load(std::memory_order_relaxed);
    out.rtt_sum_ms = c.rtt_sum_ms.load(std::memory_order_relaxed);
    out.hole_punch_stun_requests = c.hole_punch_stun_requests.load(std::memory_order_relaxed);
    out.hole_punch_pairs_succeeded = c.hole_punch_pairs_succeeded.load(std::memory_order_relaxed);
    out.hole_punch_pairs_failed = c.hole_punch_pairs_failed.load(std::memory_order_relaxed);
    out.hole_punch_check_count = c.hole_punch_check_count.load(std::memory_order_relaxed);
    out.hole_punch_check_sum_ms = c.hole_punch_check_sum_ms.load(std::memory_order_relaxed);
    out.hole_punch_relay_fallbacks = c.hole_punch_relay_fallbacks.load(std::memory_order_relaxed);
    out.streams_closed = c.streams_closed.load(std::memory_order_relaxed);
    out.kcp_migrate_secure = c.kcp_migrate_secure.load(std::memory_order_relaxed);
    out.kcp_migrate_tag = c.kcp_migrate_tag.load(std::memory_order_relaxed);
    out.kcp_migrate_refused_plain = c.kcp_migrate_refused_plain.load(std::memory_order_relaxed);
    out.kcp_migrate_invalid_tag = c.kcp_migrate_invalid_tag.load(std::memory_order_relaxed);
    out.pending_requests = c.pending_requests.load(std::memory_order_relaxed);
    return out;
  }
};

ScenarioMetrics::ScenarioMetrics(Options options) : impl_(std::make_unique<Impl>(options)) {}
ScenarioMetrics::~ScenarioMetrics() = default;

Result<std::shared_ptr<ScenarioMetrics>> ScenarioMetrics::Create() {
  return Create(Options{});
}

Result<std::shared_ptr<ScenarioMetrics>> ScenarioMetrics::Create(Options options) {
  std::shared_ptr<ScenarioMetrics> metrics(new ScenarioMetrics(options));
  if (!metrics->impl_->RegisterHandles()) {
    return Error(UV_EEXIST);
  }
  return metrics;
}

metrics::Registry* ScenarioMetrics::registry() const noexcept { return impl_->options.registry; }

void ScenarioMetrics::RecordConnectionAttempt(ConnectionTag tag, Kind kind,
                                              std::uint64_t count) noexcept {
  impl_->cell(tag, kind).connections_attempted.fetch_add(count, std::memory_order_relaxed);
  impl_->cell(tag, kind).dial_attempts.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).connections_attempts) c->Add(count);
}

void ScenarioMetrics::RecordConnectionOpened(ConnectionTag tag, Kind kind,
                                             std::uint64_t count) noexcept {
  Cell& c = impl_->cell(tag, kind);
  c.connections_opened.fetch_add(count, std::memory_order_relaxed);
  AddNonNegative(c.connections_active, static_cast<std::int64_t>(count));
  auto& h = impl_->handle(tag);
  if (h.connections_opened != nullptr) h.connections_opened->Add(count);
  if (h.connections_active != nullptr) h.connections_active->Add(static_cast<std::int64_t>(count));
}

void ScenarioMetrics::RecordConnectionClosed(ConnectionTag tag, Kind kind,
                                             std::uint64_t count) noexcept {
  Cell& c = impl_->cell(tag, kind);
  c.connections_closed.fetch_add(count, std::memory_order_relaxed);
  DecNonNegative(c.connections_active, count);
  auto& h = impl_->handle(tag);
  if (h.connections_closed != nullptr) h.connections_closed->Add(count);
  if (h.connections_active != nullptr) {
    for (std::uint64_t i = 0; i < count; ++i) h.connections_active->DecNonNegative();
  }
  impl_->RefreshRates(TagIndex(tag));
}

void ScenarioMetrics::RecordConnectionFailed(ConnectionTag tag, Kind kind, bool timeout,
                                             std::uint64_t count) noexcept {
  Cell& c = impl_->cell(tag, kind);
  c.connections_failed.fetch_add(count, std::memory_order_relaxed);
  if (timeout) c.connections_timeouts.fetch_add(count, std::memory_order_relaxed);
  auto& h = impl_->handle(tag);
  if (h.connections_failed != nullptr) h.connections_failed->Add(count);
  if (timeout && h.connections_timeouts != nullptr) h.connections_timeouts->Add(count);
  impl_->RefreshRates(TagIndex(tag));
}

void ScenarioMetrics::RecordTimeout(ConnectionTag tag, Kind kind, std::uint64_t count) noexcept {
  RecordConnectionFailed(tag, kind, true, count);
}

void ScenarioMetrics::RecordBytes(ConnectionTag tag, Kind kind, std::uint64_t rx_bytes,
                                  std::uint64_t tx_bytes) noexcept {
  Cell& c = impl_->cell(tag, kind);
  c.rx_bytes.fetch_add(rx_bytes, std::memory_order_relaxed);
  c.tx_bytes.fetch_add(tx_bytes, std::memory_order_relaxed);
  auto& h = impl_->handle(tag);
  if (h.rx_bytes != nullptr) h.rx_bytes->Add(rx_bytes);
  if (h.tx_bytes != nullptr) h.tx_bytes->Add(tx_bytes);
}

void ScenarioMetrics::RecordPacketsSent(ConnectionTag tag, Kind kind,
                                        std::uint64_t count) noexcept {
  impl_->cell(tag, kind).tx_packets.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).tx_packets) c->Add(count);
  impl_->RefreshRates(TagIndex(tag));
}

void ScenarioMetrics::RecordPacketsReceived(ConnectionTag tag, Kind kind,
                                            std::uint64_t count) noexcept {
  impl_->cell(tag, kind).rx_packets.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).rx_packets) c->Add(count);
}

void ScenarioMetrics::RecordRetransmits(ConnectionTag tag, Kind kind,
                                        std::uint64_t count) noexcept {
  impl_->cell(tag, kind).retransmits.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).retransmits) c->Add(count);
  impl_->RefreshRates(TagIndex(tag));
}

void ScenarioMetrics::RecordPacketLoss(ConnectionTag tag, Kind kind,
                                       std::uint64_t count) noexcept {
  impl_->cell(tag, kind).packet_loss.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).packet_loss) c->Add(count);
}

void ScenarioMetrics::RecordRtt(ConnectionTag tag, Kind kind, double rtt_ms) noexcept {
  if (!std::isfinite(rtt_ms) || rtt_ms < 0.0) return;
  Cell& c = impl_->cell(tag, kind);
  c.rtt_count.fetch_add(1, std::memory_order_relaxed);
  c.rtt_sum_ms.fetch_add(rtt_ms, std::memory_order_relaxed);
  if (auto* h = impl_->handle(tag).rtt_ms) h->Observe(rtt_ms);
}

void ScenarioMetrics::RecordHolePunchStunRequest(ConnectionTag tag, Kind kind,
                                                 std::uint64_t count) noexcept {
  impl_->cell(tag, kind).hole_punch_stun_requests.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).hole_punch_stun_requests) c->Add(count);
}

void ScenarioMetrics::RecordHolePunchSuccess(ConnectionTag tag, Kind kind,
                                             double check_ms) noexcept {
  Cell& c = impl_->cell(tag, kind);
  c.hole_punch_pairs_succeeded.fetch_add(1, std::memory_order_relaxed);
  auto& h = impl_->handle(tag);
  if (h.hole_punch_pairs_succeeded != nullptr) h.hole_punch_pairs_succeeded->Add(1);
  if (check_ms >= 0.0) RecordHolePunchCheck(tag, kind, check_ms);
  impl_->RefreshRates(TagIndex(tag));
}

void ScenarioMetrics::RecordHolePunchFailure(ConnectionTag tag, Kind kind,
                                             double check_ms) noexcept {
  Cell& c = impl_->cell(tag, kind);
  c.hole_punch_pairs_failed.fetch_add(1, std::memory_order_relaxed);
  auto& h = impl_->handle(tag);
  if (h.hole_punch_pairs_failed != nullptr) h.hole_punch_pairs_failed->Add(1);
  if (check_ms >= 0.0) RecordHolePunchCheck(tag, kind, check_ms);
  impl_->RefreshRates(TagIndex(tag));
}

void ScenarioMetrics::RecordHolePunchCheck(ConnectionTag tag, Kind kind,
                                           double check_ms) noexcept {
  if (!std::isfinite(check_ms) || check_ms < 0.0) return;
  Cell& c = impl_->cell(tag, kind);
  c.hole_punch_check_count.fetch_add(1, std::memory_order_relaxed);
  c.hole_punch_check_sum_ms.fetch_add(check_ms, std::memory_order_relaxed);
  if (auto* h = impl_->handle(tag).hole_punch_check_ms) h->Observe(check_ms);
}

void ScenarioMetrics::RecordHolePunchRelayFallback(ConnectionTag tag, Kind kind,
                                                   std::uint64_t count) noexcept {
  impl_->cell(tag, kind).hole_punch_relay_fallbacks.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).hole_punch_relay_fallbacks) c->Add(count);
}

void ScenarioMetrics::RecordKcpMigrateSecure(ConnectionTag tag, Kind kind,
                                             std::uint64_t count) noexcept {
  impl_->cell(tag, kind).kcp_migrate_secure.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).kcp_migrate_secure) c->Add(count);
}

void ScenarioMetrics::RecordKcpMigrateTag(ConnectionTag tag, Kind kind,
                                          std::uint64_t count) noexcept {
  impl_->cell(tag, kind).kcp_migrate_tag.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).kcp_migrate_tag) c->Add(count);
}

void ScenarioMetrics::RecordKcpMigrateRefusedPlain(ConnectionTag tag, Kind kind,
                                                   std::uint64_t count) noexcept {
  impl_->cell(tag, kind).kcp_migrate_refused_plain.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).kcp_migrate_refused_plain) c->Add(count);
}

void ScenarioMetrics::RecordKcpMigrateInvalidTag(ConnectionTag tag, Kind kind,
                                                 std::uint64_t count) noexcept {
  impl_->cell(tag, kind).kcp_migrate_invalid_tag.fetch_add(count, std::memory_order_relaxed);
  if (auto* c = impl_->handle(tag).kcp_migrate_invalid_tag) c->Add(count);
}

void ScenarioMetrics::RecordP2pStunResult(ConnectionTag tag, bool success,
                                           double duration_ms) noexcept {
  auto& c = impl_->p2p_cell(tag);
  if (success) {
    c.stun_success.fetch_add(1, std::memory_order_relaxed);
  } else {
    c.stun_failure.fetch_add(1, std::memory_order_relaxed);
  }
  if (std::isfinite(duration_ms) && duration_ms >= 0.0) {
    c.stun_count.fetch_add(1, std::memory_order_relaxed);
    AddDouble(c.stun_sum_ms, duration_ms);
  }
}

void ScenarioMetrics::RecordP2pBinderTx(ConnectionTag tag, std::uint64_t count) noexcept {
  impl_->p2p_cell(tag).binder_tx.fetch_add(count, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pBinderRx(ConnectionTag tag, std::uint64_t count) noexcept {
  impl_->p2p_cell(tag).binder_rx.fetch_add(count, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pPunchResult(ConnectionTag tag, bool success,
                                           double check_ms) noexcept {
  auto& c = impl_->p2p_cell(tag);
  if (success) {
    c.punch_success.fetch_add(1, std::memory_order_relaxed);
  } else {
    c.punch_failure.fetch_add(1, std::memory_order_relaxed);
  }
  if (std::isfinite(check_ms) && check_ms >= 0.0) {
    c.punch_count.fetch_add(1, std::memory_order_relaxed);
    AddDouble(c.punch_sum_ms, check_ms);
  }
}

void ScenarioMetrics::RecordP2pPathProbeSent(ConnectionTag tag, std::uint64_t count) noexcept {
  impl_->p2p_cell(tag).path_probe_sent.fetch_add(count, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pPathProbeReceived(ConnectionTag tag, double rtt_ms) noexcept {
  auto& c = impl_->p2p_cell(tag);
  c.path_probe_received.fetch_add(1, std::memory_order_relaxed);
  if (std::isfinite(rtt_ms) && rtt_ms >= 0.0) {
    c.path_probe_rtt_count.fetch_add(1, std::memory_order_relaxed);
    AddDouble(c.path_probe_rtt_sum_ms, rtt_ms);
  }
}

void ScenarioMetrics::RecordP2pPathProbeTimeout(ConnectionTag tag, std::uint64_t count) noexcept {
  impl_->p2p_cell(tag).path_probe_timeout.fetch_add(count, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pPathProbeFailed(ConnectionTag tag, std::uint64_t count) noexcept {
  impl_->p2p_cell(tag).path_probe_failed.fetch_add(count, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pPathProbePmtuFallback(ConnectionTag tag,
                                                     std::uint64_t count) noexcept {
  impl_->p2p_cell(tag).path_probe_pmtu_fallback.fetch_add(count, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pNegotiationPhase(ConnectionTag tag, std::uint8_t phase) noexcept {
  if (phase >= kP2pNegotiationPhaseCount) phase = 0;
  impl_->p2p_cell(tag).negotiation_phases[phase].fetch_add(1, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pNegotiationSelectedMode(ConnectionTag tag,
                                                        std::uint8_t mode) noexcept {
  if (mode >= kP2pSelectedModeCount) mode = 0;
  impl_->p2p_cell(tag).selected_modes[mode].fetch_add(1, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pModeSwitchRequested(ConnectionTag tag,
                                                    std::uint64_t count) noexcept {
  impl_->p2p_cell(tag).mode_switch_requested.fetch_add(count, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pModeSwitchResult(ConnectionTag tag, bool accepted,
                                                bool rollback) noexcept {
  auto& c = impl_->p2p_cell(tag);
  if (rollback) {
    c.mode_switch_rollback.fetch_add(1, std::memory_order_relaxed);
  } else if (accepted) {
    c.mode_switch_accepted.fetch_add(1, std::memory_order_relaxed);
  } else {
    c.mode_switch_rejected.fetch_add(1, std::memory_order_relaxed);
  }
}

void ScenarioMetrics::RecordP2pMigrateResult(ConnectionTag tag, bool success,
                                             bool rollback) noexcept {
  auto& c = impl_->p2p_cell(tag);
  if (success) {
    c.migrate_success.fetch_add(1, std::memory_order_relaxed);
  } else {
    c.migrate_failure.fetch_add(1, std::memory_order_relaxed);
  }
  if (rollback) c.migrate_rollback.fetch_add(1, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pSocketPortRotated(ConnectionTag tag,
                                                 std::uint16_t port) noexcept {
  auto& c = impl_->p2p_cell(tag);
  c.socket_port_rotated.fetch_add(1, std::memory_order_relaxed);
  c.last_rotated_port.store(port, std::memory_order_relaxed);
}

void ScenarioMetrics::RecordP2pUdpDrop(ConnectionTag tag, std::uint8_t reason) noexcept {
  if (reason >= kP2pUdpDropReasonCount) reason = kP2pUdpDropReasonCount - 1;
  impl_->p2p_cell(tag).udp_drops[reason].fetch_add(1, std::memory_order_relaxed);
}

void ScenarioMetrics::AddPendingRequests(ConnectionTag tag, Kind kind,
                                         std::int64_t delta) noexcept {
  AddNonNegative(impl_->cell(tag, kind).pending_requests, delta);
  impl_->RefreshPending(TagIndex(tag));
}

void ScenarioMetrics::SetPendingRequests(ConnectionTag tag, Kind kind,
                                         std::int64_t value) noexcept {
  impl_->cell(tag, kind).pending_requests.store(value < 0 ? 0 : value, std::memory_order_relaxed);
  impl_->RefreshPending(TagIndex(tag));
}

std::int64_t ScenarioMetrics::PendingRequests(ConnectionTag tag) const noexcept {
  return impl_->SumPending(TagIndex(tag));
}

ScenarioTagSnapshot ScenarioMetrics::TagSnapshot(ConnectionTag tag) const noexcept {
  const std::size_t t = TagIndex(tag);
  ScenarioTagSnapshot out;
  out.tag = TagForIndex(t);
  for (std::size_t k = 0; k < kTransportKindCount; ++k) {
    out.by_transport[k] = impl_->CopyCell(t, k);
    const ScenarioCellSnapshot& c = out.by_transport[k];
    out.connections_attempted += c.connections_attempted;
    out.connections_opened += c.connections_opened;
    out.connections_active += c.connections_active;
    out.connections_closed += c.connections_closed;
    out.connections_failed += c.connections_failed;
    out.connections_timeouts += c.connections_timeouts;
    out.dial_attempts += c.dial_attempts;
    out.dial_successes += c.dial_successes;
    out.dial_failures += c.dial_failures;
    out.tx_bytes += c.tx_bytes;
    out.rx_bytes += c.rx_bytes;
    out.tx_packets += c.tx_packets;
    out.rx_packets += c.rx_packets;
    out.retransmits += c.retransmits;
    out.packet_loss += c.packet_loss;
    out.rtt_count += c.rtt_count;
    out.rtt_sum_ms += c.rtt_sum_ms;
    out.hole_punch_stun_requests += c.hole_punch_stun_requests;
    out.hole_punch_pairs_succeeded += c.hole_punch_pairs_succeeded;
    out.hole_punch_pairs_failed += c.hole_punch_pairs_failed;
    out.hole_punch_check_count += c.hole_punch_check_count;
    out.hole_punch_check_sum_ms += c.hole_punch_check_sum_ms;
    out.hole_punch_relay_fallbacks += c.hole_punch_relay_fallbacks;
    out.streams_closed += c.streams_closed;
    out.kcp_migrate_secure += c.kcp_migrate_secure;
    out.kcp_migrate_tag += c.kcp_migrate_tag;
    out.kcp_migrate_refused_plain += c.kcp_migrate_refused_plain;
    out.kcp_migrate_invalid_tag += c.kcp_migrate_invalid_tag;
    out.pending_requests += c.pending_requests;
  }
  impl_->p2p_cell(tag).CopyTo(&out);
  return out;
}

ScenarioSnapshot ScenarioMetrics::Snapshot() const noexcept {
  ScenarioSnapshot out;
  for (std::size_t t = 0; t < kConnectionTagCount; ++t) {
    out.by_tag[t] = TagSnapshot(TagForIndex(t));
  }
  return out;
}

ScenarioMetrics::Stats ScenarioMetrics::stats() const noexcept {
  Stats out;
  out.mapped = impl_->mapped.load(std::memory_order_relaxed);
  out.unmapped = impl_->unmapped.load(std::memory_order_relaxed);
  return out;
}

void ScenarioMetrics::Reset() noexcept {
  for (std::size_t t = 0; t < kConnectionTagCount; ++t) {
    for (std::size_t k = 0; k < kTransportKindCount; ++k) impl_->cells[t][k].Reset();
    impl_->handles[t].Reset();
    impl_->p2p[t].Reset();
  }
  impl_->mapped.store(0, std::memory_order_relaxed);
  impl_->unmapped.store(0, std::memory_order_relaxed);
}

void ScenarioMetrics::OnCounter(std::string_view name, double value, std::string_view labels,
                                std::string_view /*unit*/) {
  const bool hole = name.substr(0, 10) == std::string_view("holepunch.") ||
                    name.substr(0, 11) == std::string_view("hole_punch.");
  const ConnectionTag tag = ParseTagLabel(labels);
  const Kind kind = ParseKindLabel(labels, hole);
  const std::uint64_t count = CountFromDouble(value);
  impl_->mapped.fetch_add(1, std::memory_order_relaxed);

  if (name == "transport.dial.attempts") {
    impl_->cell(tag, kind).dial_attempts.fetch_add(count, std::memory_order_relaxed);
    impl_->cell(tag, kind).connections_attempted.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).connections_attempts) c->Add(count);
  } else if (name == "transport.dial.success") {
    impl_->cell(tag, kind).dial_successes.fetch_add(count, std::memory_order_relaxed);
  } else if (name == "transport.dial.failures") {
    impl_->cell(tag, kind).dial_failures.fetch_add(count, std::memory_order_relaxed);
    impl_->cell(tag, kind).connections_failed.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).connections_failed) c->Add(count);
  } else if (name == "transport.dial.timeouts") {
    impl_->cell(tag, kind).connections_timeouts.fetch_add(count, std::memory_order_relaxed);
    impl_->cell(tag, kind).connections_failed.fetch_add(count, std::memory_order_relaxed);
    auto& h = impl_->handle(tag);
    if (h.connections_timeouts != nullptr) h.connections_timeouts->Add(count);
    if (h.connections_failed != nullptr) h.connections_failed->Add(count);
  } else if (name == "transport.connection.opened") {
    // manager 还会单独发 active gauge，这里只计 opened，避免 active 加两次。
    impl_->cell(tag, kind).connections_opened.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).connections_opened) c->Add(count);
  } else if (name == "transport.connection.closed" || name == "transport.closed") {
    impl_->cell(tag, kind).connections_closed.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).connections_closed) c->Add(count);
  } else if (name == "transport.connection.failed") {
    impl_->cell(tag, kind).connections_failed.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).connections_failed) c->Add(count);
  } else if (name == "transport.connection.timeout" || name == "transport.timeout") {
    impl_->cell(tag, kind).connections_timeouts.fetch_add(count, std::memory_order_relaxed);
    impl_->cell(tag, kind).connections_failed.fetch_add(count, std::memory_order_relaxed);
    auto& h = impl_->handle(tag);
    if (h.connections_timeouts != nullptr) h.connections_timeouts->Add(count);
    if (h.connections_failed != nullptr) h.connections_failed->Add(count);
  } else if (name == "transport.bytes_written") {
    impl_->cell(tag, kind).tx_bytes.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).tx_bytes) c->Add(count);
  } else if (name == "transport.bytes_read") {
    impl_->cell(tag, kind).rx_bytes.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).rx_bytes) c->Add(count);
  } else if (name == "transport.packets_sent") {
    impl_->cell(tag, kind).tx_packets.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).tx_packets) c->Add(count);
    impl_->RefreshRates(TagIndex(tag));
  } else if (name == "transport.packets_received") {
    impl_->cell(tag, kind).rx_packets.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).rx_packets) c->Add(count);
  } else if (name == "transport.retransmits") {
    impl_->cell(tag, kind).retransmits.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).retransmits) c->Add(count);
    impl_->RefreshRates(TagIndex(tag));
  } else if (name == "transport.packet_loss") {
    impl_->cell(tag, kind).packet_loss.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).packet_loss) c->Add(count);
  } else if (name == "holepunch.stun.requests" || name == "hole_punch.stun_requests") {
    impl_->cell(tag, kind).hole_punch_stun_requests.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).hole_punch_stun_requests) c->Add(count);
  } else if (name == "holepunch.pairs.succeeded" || name == "hole_punch.pairs_succeeded") {
    impl_->cell(tag, kind).hole_punch_pairs_succeeded.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).hole_punch_pairs_succeeded) c->Add(count);
    impl_->RefreshRates(TagIndex(tag));
  } else if (name == "holepunch.pairs.failed" || name == "hole_punch.pairs_failed") {
    impl_->cell(tag, kind).hole_punch_pairs_failed.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).hole_punch_pairs_failed) c->Add(count);
    impl_->RefreshRates(TagIndex(tag));
  } else if (name == "holepunch.relay.fallbacks" || name == "hole_punch.relay_fallbacks" ||
             name == "holepunch.relay_fallback") {
    impl_->cell(tag, kind).hole_punch_relay_fallbacks.fetch_add(count, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).hole_punch_relay_fallbacks) c->Add(count);
  } else if (name == "transport.pending_requests") {
    AddPendingRequests(tag, kind, static_cast<std::int64_t>(count));
  } else if (name == "p2p.stun.success") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pStunResult(tag, true);
  } else if (name == "p2p.stun.failure") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pStunResult(tag, false);
  } else if (name == "p2p.binder.tx" || name == "p2p.binder_tx") {
    RecordP2pBinderTx(tag, count);
  } else if (name == "p2p.binder.rx" || name == "p2p.binder_rx") {
    RecordP2pBinderRx(tag, count);
  } else if (name == "p2p.punch.success") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pPunchResult(tag, true);
  } else if (name == "p2p.punch.failure") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pPunchResult(tag, false);
  } else if (name == "p2p.path_probe.sent") {
    RecordP2pPathProbeSent(tag, count);
  } else if (name == "p2p.path_probe.received") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pPathProbeReceived(tag);
  } else if (name == "p2p.path_probe.timeout") {
    RecordP2pPathProbeTimeout(tag, count);
  } else if (name == "p2p.path_probe.failed") {
    RecordP2pPathProbeFailed(tag, count);
  } else if (name == "p2p.path_probe.pmtu_fallback") {
    RecordP2pPathProbePmtuFallback(tag, count);
  } else if (name == "p2p.negotiation.phase") {
    const auto phase = static_cast<std::uint8_t>(ParseUIntLabel(labels, "phase", 0));
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pNegotiationPhase(tag, phase);
  } else if (name == "p2p.negotiation.selected_mode") {
    const auto mode = static_cast<std::uint8_t>(ParseUIntLabel(labels, "mode", 0));
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pNegotiationSelectedMode(tag, mode);
  } else if (name == "p2p.mode_switch.requested") {
    RecordP2pModeSwitchRequested(tag, count);
  } else if (name == "p2p.mode_switch.accepted") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pModeSwitchResult(tag, true);
  } else if (name == "p2p.mode_switch.rejected") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pModeSwitchResult(tag, false);
  } else if (name == "p2p.mode_switch.rollback") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pModeSwitchResult(tag, true, true);
  } else if (name == "p2p.migrate.success") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pMigrateResult(tag, true);
  } else if (name == "p2p.migrate.failure") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pMigrateResult(tag, false);
  } else if (name == "p2p.migrate.rollback") {
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pMigrateResult(tag, false, true);
  } else if (name == "p2p.socket_port_rotated") {
    for (std::uint64_t i = 0; i < count; ++i) {
      RecordP2pSocketPortRotated(tag, static_cast<std::uint16_t>(
                                          ParseUIntLabel(labels, "port", 0)));
    }
  } else if (name == "p2p.udp_drop") {
    const auto reason = static_cast<std::uint8_t>(ParseUIntLabel(labels, "reason", 9));
    for (std::uint64_t i = 0; i < count; ++i) RecordP2pUdpDrop(tag, reason);
  } else {
    impl_->mapped.fetch_sub(1, std::memory_order_relaxed);
    impl_->unmapped.fetch_add(1, std::memory_order_relaxed);
  }
}

void ScenarioMetrics::OnGauge(std::string_view name, double value, std::string_view labels,
                              std::string_view /*unit*/) {
  const ConnectionTag tag = ParseTagLabel(labels);
  const Kind kind = ParseKindLabel(labels, false);
  if (name == "transport.connections.active") {
    // ConnectionManager 以 delta(+1/-1) 形式发该 gauge。
    const std::int64_t delta = SignedFromDouble(value);
    AddNonNegative(impl_->cell(tag, kind).connections_active, delta);
    if (auto* g = impl_->handle(tag).connections_active) g->Add(delta);
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else if (name == "transport.pending_requests") {
    SetPendingRequests(tag, kind, SignedFromDouble(value));
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else {
    impl_->unmapped.fetch_add(1, std::memory_order_relaxed);
  }
}

void ScenarioMetrics::OnHistogram(std::string_view name, double value, std::string_view labels,
                                  std::string_view /*unit*/) {
  if (name == "transport.rtt_ms") {
    RecordRtt(ParseTagLabel(labels), ParseKindLabel(labels, false), value);
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else if (name == "holepunch.check_ms" || name == "hole_punch.check_ms") {
    RecordHolePunchCheck(ParseTagLabel(labels), ParseKindLabel(labels, true), value);
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else if (name == "p2p.stun.duration_ms" || name == "p2p.punch.check_ms" ||
             name == "p2p.path_probe.rtt_ms") {
    const ConnectionTag tag = ParseTagLabel(labels);
    if (name == "p2p.stun.duration_ms") {
      RecordP2pStunResult(tag, true, value);
    } else if (name == "p2p.punch.check_ms") {
      RecordP2pPunchResult(tag, true, value);
    } else {
      RecordP2pPathProbeReceived(tag, value);
    }
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else {
    impl_->unmapped.fetch_add(1, std::memory_order_relaxed);
  }
}

void ScenarioMetrics::OnEvent(std::string_view name, std::string_view labels,
                              std::string_view /*detail*/) {
  const bool hole = name.substr(0, 10) == std::string_view("holepunch.") ||
                    name.substr(0, 11) == std::string_view("hole_punch.");
  const ConnectionTag tag = ParseTagLabel(labels);
  const Kind kind = ParseKindLabel(labels, hole);
  if (name == "transport.closed") {
    // RouterStream 的 legacy 事件；Node/Manager 场景下它不代表统一连接关闭，
    // 单独计入 streams_closed，避免与 transport.connection.closed 重复。
    impl_->cell(tag, kind).streams_closed.fetch_add(1, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).streams_closed) c->Add(1);
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else if (name == "transport.connection.opened" || name == "transport.connection.closed") {
    // ConnectionManager 在同一时刻还会发同名校验计数器；OnCounter 已记账。
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else if (name == "transport.timeout" || name == "transport.connection.timeout") {
    impl_->cell(tag, kind).connections_timeouts.fetch_add(1, std::memory_order_relaxed);
    impl_->cell(tag, kind).connections_failed.fetch_add(1, std::memory_order_relaxed);
    auto& h = impl_->handle(tag);
    if (h.connections_timeouts != nullptr) h.connections_timeouts->Add(1);
    if (h.connections_failed != nullptr) h.connections_failed->Add(1);
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else if (name == "holepunch.relay.fallback" || name == "holepunch.relay.fallbacks") {
    impl_->cell(tag, kind).hole_punch_relay_fallbacks.fetch_add(1, std::memory_order_relaxed);
    if (auto* c = impl_->handle(tag).hole_punch_relay_fallbacks) c->Add(1);
    impl_->mapped.fetch_add(1, std::memory_order_relaxed);
  } else {
    impl_->unmapped.fetch_add(1, std::memory_order_relaxed);
  }
}

}  // namespace transport
}  // namespace uvpp

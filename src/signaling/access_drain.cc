// uvpp - Access 排空与滚动升级实现（PLAN-SIGNALING §14 L7）。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/access_drain.h>

#include <uvpp/core/clock.h>
#include <uvpp/core/coro_io.h>

#include <algorithm>
#include <random>

namespace uvpp {
namespace signaling {
namespace {

std::uint64_t NowMillis() { return MonotonicNanos() / 1000000ULL; }

/// 单调时钟下的绝对 deadline；`deadline_ms == 0` 时用 `now + deadline_after`。
std::uint64_t ResolveDeadline(const AccessDrainOptions& options, std::uint64_t now_ms) {
  if (options.deadline_ms != 0) return options.deadline_ms;
  const auto after = static_cast<std::uint64_t>(std::max<std::int64_t>(
      options.deadline_after.count(), 0));
  return now_ms + after;
}

/// 归一化延迟区间：`max < min` 夹成 `min`。
std::pair<std::uint32_t, std::uint32_t> DelayRange(const AccessDrainOptions& options) {
  const std::uint32_t lo = options.delay_min_ms;
  const std::uint32_t hi = options.delay_max_ms < lo ? lo : options.delay_max_ms;
  return {lo, hi};
}

wire::Packet MakeMigratePacket(const wire::MigrateNotify& notify, std::uint64_t packet_id) {
  wire::Packet packet;
  packet.header.version = wire::kProtocolVersion;
  packet.header.type = wire::PacketType::kMigrateNotify;
  packet.header.packet_id = packet_id;
  packet.header.payload_encoding = wire::kPayloadProtobuf;
  auto payload = wire::EncodeMigrateNotify(notify);
  if (payload) packet.payload = *payload;
  return packet;
}

}  // namespace

// ---------------------------------------------------------------------------
// 状态机
// ---------------------------------------------------------------------------

std::string_view AccessPhaseName(AccessPhase phase) noexcept {
  switch (phase) {
    case AccessPhase::kRegistered:
      return "REGISTERED";
    case AccessPhase::kActive:
      return "ACTIVE";
    case AccessPhase::kDraining:
      return "DRAINING";
    case AccessPhase::kEmpty:
      return "EMPTY";
    case AccessPhase::kStopped:
      return "STOPPED";
  }
  return "UNKNOWN";
}

AccessLifecycle::AccessLifecycle() { Reset(0); }
AccessLifecycle::AccessLifecycle(std::uint64_t now_ms) { Reset(now_ms); }

bool AccessLifecycle::IsLegal(AccessPhase from, AccessPhase to) noexcept {
  if (from == to) return true;
  switch (from) {
    case AccessPhase::kRegistered:
      return to == AccessPhase::kActive || to == AccessPhase::kDraining;
    case AccessPhase::kActive:
      return to == AccessPhase::kDraining;
    case AccessPhase::kDraining:
      return to == AccessPhase::kEmpty;
    case AccessPhase::kEmpty:
      return to == AccessPhase::kStopped || to == AccessPhase::kRegistered;
    case AccessPhase::kStopped:
      return to == AccessPhase::kRegistered;
  }
  return false;
}

bool AccessLifecycle::Transition(AccessPhase next, std::uint64_t now_ms) {
  if (next == phase_) return true;  // 幂等 no-op：不追加 history、不计数
  if (!IsLegal(phase_, next)) {
    ++illegal_transitions_;
    return false;
  }
  phase_ = next;
  since_ms_ = now_ms;
  ++transitions_;
  history_.push_back(AccessPhaseChange{next, now_ms});
  return true;
}

void AccessLifecycle::Reset(std::uint64_t now_ms) {
  phase_ = AccessPhase::kRegistered;
  since_ms_ = now_ms;
  transitions_ = 0;
  illegal_transitions_ = 0;
  history_.clear();
  history_.push_back(AccessPhaseChange{AccessPhase::kRegistered, now_ms});
}

// ---------------------------------------------------------------------------
// 排空条件
// ---------------------------------------------------------------------------

AccessDrainConditions EvaluateDrainConditions(const AccessServer& access,
                                               const PushAckLedger* ack_ledger,
                                               const AccessRouteReconciler& reconciler,
                                               int* route_error) {
  if (route_error != nullptr) *route_error = 0;

  AccessDrainConditions conditions;
  const auto snapshot = access.connections().Snapshot();
  conditions.connections = snapshot.size();
  for (const auto& connection : snapshot) {
    if (!connection) continue;
    const auto stats = connection->send_queue_stats();
    conditions.queue_frames += stats.count;
    conditions.queue_bytes += stats.bytes;
  }
  if (ack_ledger != nullptr) conditions.ack_pending = ack_ledger->size();
  if (reconciler) {
    auto routes = reconciler();
    if (routes) {
      conditions.stale_routes = *routes;
    } else if (route_error != nullptr) {
      *route_error = routes.error();
      // 对账失败不当成 0：保守地留 1 条（“还有没数清的”），阻止 EMPTY。
      conditions.stale_routes = 1;
    }
  }
  return conditions;
}

// ---------------------------------------------------------------------------
// 通知 / 排空
// ---------------------------------------------------------------------------

wire::MigrateNotify MakeMigrateNotify(const AccessDrainOptions& options,
                                      std::uint32_t chosen_delay_ms) {
  (void)chosen_delay_ms;  // 只用于报告/指标；wire 上只下发区间
  const auto range = DelayRange(options);
  wire::MigrateNotify notify;
  notify.reason = options.reason;
  notify.delay_min_ms = range.first;
  notify.delay_max_ms = range.second;
  notify.endpoint_list_version = options.endpoint_list_version;
  notify.preferred_endpoints = options.endpoint_provider ? options.endpoint_provider()
                                                         : options.preferred_endpoints;
  return notify;
}

Task<Result<AccessDrainReport>> AccessDrainer::Drain(AccessServer& access,
                                                     AccessLifecycle& lifecycle,
                                                     AccessDrainOptions options) {
  AccessDrainReport report;
  report.started_phase = lifecycle.phase();
  report.final_phase = report.started_phase;

  if (lifecycle.phase() == AccessPhase::kEmpty || lifecycle.phase() == AccessPhase::kStopped) {
    co_return Error(UV_EINVAL);
  }

  const std::uint64_t started_ms = NowMillis();
  report.deadline_ms = ResolveDeadline(options, started_ms);

  // 摘注册：新连接不再被调度到本节点。
  if (options.on_deregister) {
    options.on_deregister();
    report.deregistered = true;
  }

  // REGISTERED → DRAINING 是合法迁移（还没 ACTIVE 就收到 SIGTERM）。
  if (!lifecycle.Transition(AccessPhase::kDraining, started_ms)) {
    co_return Error(UV_EINVAL);
  }

  // 逐连接下发 MigrateNotify；每条连接在区间内独立取随机延迟。
  std::mt19937_64 generator(options.random_seed != 0 ? options.random_seed
                                                     : NowMillis() ^ 0x9e3779b97f4a7c15ULL);
  const auto range = DelayRange(options);
  std::uniform_int_distribution<std::uint32_t> default_distribution(range.first, range.second);
  const auto sample_delay = [&]() -> std::uint32_t {
    if (options.random_between) {
      const std::uint32_t value = options.random_between(range.first, range.second);
      return std::min(std::max(value, range.first), range.second);
    }
    if (range.second <= range.first) return range.first;
    return default_distribution(generator);
  };

  std::uint64_t packet_id = 1;
  for (const auto& connection : access.connections().Snapshot()) {
    if (!connection || !connection->open()) continue;
    const std::uint32_t delay = sample_delay();
    report.delays_ms.push_back(delay);
    auto notify = MakeMigrateNotify(options, delay);
    notify.deadline_ms = report.deadline_ms;
    auto sent = connection->SendPacket(MakeMigratePacket(notify, packet_id++), /*droppable=*/false);
    if (!sent) {
      ++report.migrate_failed;
      continue;
    }
    ++report.migrated;
    if (options.close_after_flush) connection->CloseAfterFlush();
  }
  if (!report.delays_ms.empty()) {
    const auto observed = std::minmax_element(report.delays_ms.begin(), report.delays_ms.end());
    report.delay_min_observed = *observed.first;
    report.delay_max_observed = *observed.second;
  }

  // 轮询四条件，直到满足或到 deadline。
  for (;;) {
    int route_error = 0;
    auto conditions = EvaluateDrainConditions(access, options.ack_ledger,
                                              options.route_reconciler, &route_error);
    if (route_error != 0) {
      ++report.route_reconcile_errors;
      report.route_reconcile_failed = true;
    }
    const std::uint64_t now_ms = NowMillis();
    report.remaining = conditions;
    if (conditions.satisfied()) {
      report.emptied = true;
      break;
    }
    if (now_ms >= report.deadline_ms) {
      report.timed_out = true;
      break;
    }
    const auto wait_ms = static_cast<std::uint64_t>(std::max<std::int64_t>(
        options.poll.count(), 1));
    const std::uint64_t remaining_ms = report.deadline_ms - now_ms;
    co_await SleepFor(std::chrono::milliseconds(
        static_cast<std::int64_t>(std::min(wait_ms, remaining_ms))));
  }

  // deadline 强关：把「关不掉的连接」变成明确的强制动作，并如实写残留。
  if (report.timed_out && options.force_close_on_deadline) {
    for (const auto& connection : access.connections().Snapshot()) {
      if (!connection) continue;
      if (!connection->open()) continue;
      connection->Close();
      ++report.forced_closed;
    }
    if (options.discard_unacked_on_deadline && options.ack_ledger != nullptr) {
      report.unacked_discarded = options.ack_ledger->size();
      options.ack_ledger->Clear();
    }
    // Close() 是异步的（读/写协程要各自收尾）；给连接表一点时间退场，再取真实残留。
    const std::uint64_t force_deadline = NowMillis() + 2000;
    while (NowMillis() < force_deadline && !access.connections().empty()) {
      co_await SleepFor(std::chrono::milliseconds(5));
    }
    int route_error = 0;
    auto conditions = EvaluateDrainConditions(access, options.ack_ledger,
                                              options.route_reconciler, &route_error);
    if (route_error != 0) ++report.route_reconcile_errors;
    report.remaining = conditions;
    if (conditions.satisfied()) report.emptied = true;
  }

  const std::uint64_t finished_ms = NowMillis();
  report.waited_ms = finished_ms >= started_ms ? finished_ms - started_ms : 0;

  if (report.emptied) {
    lifecycle.MarkEmpty(finished_ms);
    if (options.stop_after_empty) {
      report.stopped = lifecycle.Stop(finished_ms);
    }
  }
  report.final_phase = lifecycle.phase();
  co_return report;
}

// ---------------------------------------------------------------------------
// SIGTERM 接线
// ---------------------------------------------------------------------------

void AccessShutdownSignals::Stop() {
  if (sigterm) sigterm->Stop();
  if (sigint) sigint->Stop();
}

Result<AccessShutdownSignals> InstallShutdownSignals(Loop* loop,
                                                     std::function<void(int)> handler,
                                                     bool include_sigint) {
  if (loop == nullptr) return Error(UV_EINVAL);
  if (!handler) return Error(UV_EINVAL);

  AccessShutdownSignals signals;
  int first_error = 0;
  int error = 0;
  signals.sigterm = Signal::Create(loop, SIGTERM, handler, /*oneshot=*/true, &error);
  if (!signals.sigterm) first_error = error != 0 ? error : UV_ENOSYS;
  if (include_sigint) {
    error = 0;
    signals.sigint = Signal::Create(loop, SIGINT, handler, /*oneshot=*/true, &error);
    if (!signals.sigint && first_error == 0) first_error = error != 0 ? error : UV_ENOSYS;
  }
  if (!signals.armed()) return Error(first_error);
  return signals;
}

}  // namespace signaling
}  // namespace uvpp

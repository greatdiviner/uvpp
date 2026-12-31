// uvpp - Access 排空与滚动升级（任务书 v1.1 §7.4 / §10；PLAN-SIGNALING §14 L7）。
//
// SPDX-License-Identifier: MIT
//
// L2 的 `AccessServer` 只会在 `Shutdown()` 里「先关监听再关连接」，L7 要补的是
// **可排空迁移**这一条生产路径：
//
//   REGISTERED → ACTIVE → DRAINING → EMPTY → STOPPED
//
// 1. 摘注册：`on_deregister` 把本节点从 registry / 接入点列表里摘掉，之后新连接
//    不再被调度到本节点（L4 的 `EndpointList` 不再下发 DRAINING 节点）。
// 2. 发 `MigrateNotify`：给每条在线连接下发随机延迟范围
//    (`delay_min_ms..delay_max_ms`)、`deadline_ms` 与 `preferred_endpoints`，客户端
//    自己在这个区间里取随机值等待后重连；服务端随后 `CloseAfterFlush()` 让队列里
//    已经在排的帧先写出，而不是像 `Shutdown()` 那样硬断。
// 3. 排空判定：只有 **连接 0 + 发送队列空 + 未 ACK 清 + 路由对账 0** 四条同时满足
//    才进 `EMPTY`（`AccessDrainConditions::satisfied()`）。未 ACK 账本直接复用 L6
//    的 `PushAckLedger`；路由对账通过 `AccessRouteReconciler` 注入（Redis 实现由
//    L8 的 `sig:conn` CAS 收尾，本层只负责「数清楚还剩几条指向本节点的路由」）。
// 4. `deadline` 强关：到 `deadline_ms` 仍不满足条件时，强制关闭剩余连接（可配
//    `discard_unacked_on_deadline` 放弃未确认投递），并把真实残留写进报告；路由
//    对账残留不当成 0，因此**不会**在这种情况下降级成 EMPTY。
//
// 与 S6 的关系：`signaling_cluster.h` 的 `ClusterDrainer` 是「会话内核」视角
// （`Server` + `policy{reconnect_to}` + `bye{kMigrate}`），本层是「Access 连接面」
// 视角（`AccessConnection` + `MigrateNotify` + 本地发送队列/ACK 账本）。两者由
// 部署层按需选择：P0 模块化单体用本层，P1 物理拆分 Signaling 后再由 S6 排会话。
//
// 线程模型：`AccessDrainer::Drain` 在 `AccessServer` 的 `Loop` 线程上执行（要读
// `LocalConnectionTable` 与 `SendQueue`）；`AccessLifecycle` 只存纯数据，可在
// 任意线程读 `phase()`（写入仍应在 loop 线程）。
//

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/signal.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/access.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/signaling_wire.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {

class Loop;

namespace signaling {

// ---------------------------------------------------------------------------
// 节点生命周期状态机
// ---------------------------------------------------------------------------

/// Access 节点的对外状态（任务书 §7.4 的滚动升级口径）。
///
/// * `kRegistered`：已注册但还没开始接业务（进程刚起来 / 升级后重启的第一步）；
/// * `kActive`：正常接客，registry 里报道 ACTIVE，接入点列表可下发；
/// * `kDraining`：摘注册、发 `MigrateNotify`、等排空；
/// * `kEmpty`：四条排空条件都满足，可以退出；
/// * `kStopped`：监听已停/进程即将退出，不再接受任何状态推进（除重启）。
enum class AccessPhase : std::uint8_t {
  kRegistered = 0,
  kActive = 1,
  kDraining = 2,
  kEmpty = 3,
  kStopped = 4,
};

/// `"REGISTERED"` / `"ACTIVE"` / `"DRAINING"` / `"EMPTY"` / `"STOPPED"`；未知值 `"UNKNOWN"`。
UVPP_API std::string_view AccessPhaseName(AccessPhase phase) noexcept;

/// 一次状态迁移记录（`at_ms` 是调用方传进来的单调毫秒）。
struct UVPP_API AccessPhaseChange {
  AccessPhase phase = AccessPhase::kRegistered;
  std::uint64_t at_ms = 0;
};

/// Access 节点状态机。
///
/// 合法迁移（`IsLegal`）：
///   REGISTERED → ACTIVE、REGISTERED → DRAINING（还没 ACTIVE 就收到 SIGTERM）、
///   ACTIVE → DRAINING、DRAINING → EMPTY、EMPTY → STOPPED、
///   EMPTY/STOPPED → REGISTERED（升级后重新注册）。
/// 同状态是幂等 no-op（返回 true，不追加 history）。其他一律拒绝并计
/// `illegal_transitions`——**不允许**从 DRAINING 直接跳到 STOPPED，否则会掩盖
/// 「还没排空就退出」这件事。
class UVPP_API AccessLifecycle {
 public:
  AccessLifecycle();
  explicit AccessLifecycle(std::uint64_t now_ms);

  static bool IsLegal(AccessPhase from, AccessPhase to) noexcept;

  AccessPhase phase() const noexcept { return phase_; }

  /// 合法则迁移并记录，返回 true；非法返回 false 且不改状态。
  bool Transition(AccessPhase next, std::uint64_t now_ms);

  bool Activate(std::uint64_t now_ms) { return Transition(AccessPhase::kActive, now_ms); }
  bool BeginDrain(std::uint64_t now_ms) { return Transition(AccessPhase::kDraining, now_ms); }
  bool MarkEmpty(std::uint64_t now_ms) { return Transition(AccessPhase::kEmpty, now_ms); }
  bool Stop(std::uint64_t now_ms) { return Transition(AccessPhase::kStopped, now_ms); }

  /// 升级后重新注册：EMPTY/STOPPED → REGISTERED（保留 history，便于审计）。
  bool Restart(std::uint64_t now_ms) { return Transition(AccessPhase::kRegistered, now_ms); }

  /// 回到初始 REGISTERED 并清空 history / 计数（新建节点对象用；不走迁移检查）。
  void Reset(std::uint64_t now_ms = 0);

  std::uint64_t since_ms() const noexcept { return since_ms_; }
  std::uint64_t transitions() const noexcept { return transitions_; }
  std::uint64_t illegal_transitions() const noexcept { return illegal_transitions_; }
  const std::vector<AccessPhaseChange>& history() const noexcept { return history_; }

 private:
  AccessPhase phase_ = AccessPhase::kRegistered;
  std::uint64_t since_ms_ = 0;
  std::uint64_t transitions_ = 0;
  std::uint64_t illegal_transitions_ = 0;
  std::vector<AccessPhaseChange> history_;
};

// ---------------------------------------------------------------------------
// 排空条件
// ---------------------------------------------------------------------------

/// 排空四条件快照。四条全部为 0 才 `satisfied()`：
///   * `connections`：本地连接表里还剩几条连接；
///   * `queue_frames` / `queue_bytes`：这些连接的单连接发送队列合计（没写出去的帧）；
///   * `ack_pending`：L6 `PushAckLedger` 里还没被 ACK 的投递条目；
///   * `stale_routes`：`AccessRouteReconciler` 报回来的、仍指向本节点的路由条数。
struct UVPP_API AccessDrainConditions {
  std::size_t connections = 0;
  std::size_t queue_frames = 0;
  std::size_t queue_bytes = 0;
  std::size_t ack_pending = 0;
  std::size_t stale_routes = 0;

  bool satisfied() const noexcept {
    return connections == 0 && queue_frames == 0 && queue_bytes == 0 && ack_pending == 0 &&
           stale_routes == 0;
  }
};

/// 路由对账端口：返回「仍指向本节点的路由条数」（`sig:route` / `sig:conn` 视角）。
/// 返回错误时排空不把这条当成 0，而是保守地按「还没对完」处理（记
/// `route_reconcile_errors` 并保持 DRAINING）。P0 由部署层注入实现；L8 会把
/// `sig:conn:{client}` 的 CAS 删除接进来。
using AccessRouteReconciler = std::function<Result<std::size_t>()>;

/// 采一次排空条件。`ack_ledger` 可为 null（没有推送链路时视为已清空）；
/// `reconciler` 为空视为对账通过（0）。`route_error` 非空时写入对账错误码。
UVPP_API AccessDrainConditions EvaluateDrainConditions(const AccessServer& access,
                                                        const PushAckLedger* ack_ledger,
                                                        const AccessRouteReconciler& reconciler,
                                                        int* route_error = nullptr);

// ---------------------------------------------------------------------------
// 迁移通知 / 排空配置 / 报告
// ---------------------------------------------------------------------------

struct UVPP_API AccessDrainOptions {
  /// 写进 `MigrateNotify.reason`，例如 `"rolling_upgrade"` / `"sigterm"`。
  std::string reason = "rolling_upgrade";

  /// 下发给客户端的随机延迟区间（闭区间，毫秒）。`delay_max_ms < delay_min_ms`
  /// 会被夹成等于 `delay_min_ms`；两者都为 0 表示「立即重连」。
  std::uint32_t delay_min_ms = 0;
  std::uint32_t delay_max_ms = 5'000;

  /// 绝对截止时间（单调毫秒）；0 = 用 `now + deadline_after`。
  std::uint64_t deadline_ms = 0;
  std::chrono::milliseconds deadline_after{30'000};

  /// 轮询排空条件的间隔。
  std::chrono::milliseconds poll{50};

  /// `MigrateNotify.preferred_endpoints` 静态列表与版本号；`endpoint_provider`
  /// 非空时每次发通知都重新取一遍（接 L4 `EndpointList` 的动态快照）。
  std::vector<wire::Endpoint> preferred_endpoints;
  std::uint64_t endpoint_list_version = 0;
  std::function<std::vector<wire::Endpoint>()> endpoint_provider;

  /// 摘注册回调（registry 报道 DRAINING / 把节点移出接入点列表）；在 DRAINING
  /// 之前调用一次，失败由调用方自行重试（本层不重试）。
  std::function<void()> on_deregister;

  /// L6 的未 ACK 账本；非空时「未 ACK 清」纳入排空条件。非 const：强关时按
  /// `discard_unacked_on_deadline` 调用 `Clear()`。
  PushAckLedger* ack_ledger = nullptr;

  /// 路由对账端口；为空时视为对账通过。
  AccessRouteReconciler route_reconciler;

  /// `MigrateNotify` 发完后是否 `CloseAfterFlush()`（推荐 true：让已经在排的帧
  /// 先写出去再断）。false 时连接留给对端/客户端主动断开（测试与 P1 会话内核
  /// 接管场景用）。
  bool close_after_flush = true;

  /// 到 deadline 是否强制关闭剩余连接。
  bool force_close_on_deadline = true;

  /// 强关后是否放弃未 ACK 投递（`PushAckLedger::Clear()`）：退出路径上这些
  /// 投递已经不可能完成，留着只会阻止 EMPTY。报告里计 `unacked_discarded`。
  bool discard_unacked_on_deadline = true;

  /// 进 EMPTY 后是否继续推进到 STOPPED（SIGTERM 路径用 true）。
  bool stop_after_empty = false;

  /// 随机数种子；0 = 用时钟。测试里给固定种子可复现。
  std::uint64_t random_seed = 0;

  /// 自定义「闭区间随机」，为空时用内部 `mt19937_64`。测试可注入以断言区间。
  std::function<std::uint32_t(std::uint32_t lo, std::uint32_t hi)> random_between;
};

struct UVPP_API AccessDrainReport {
  AccessPhase started_phase = AccessPhase::kRegistered;
  AccessPhase final_phase = AccessPhase::kRegistered;

  bool deregistered = false;
  /// 四条条件都满足过（进入 EMPTY）。
  bool emptied = false;
  /// 继续推进到了 STOPPED（`stop_after_empty`）。
  bool stopped = false;
  /// 到 deadline 还没排空。
  bool timed_out = false;
  /// 路由对账返回过错误（保守保持 DRAINING）。
  bool route_reconcile_failed = false;

  std::size_t migrated = 0;        ///< 成功下发 MigrateNotify 的连接数
  std::size_t migrate_failed = 0;  ///< 发送/编码失败
  std::size_t forced_closed = 0;   ///< deadline 强关的连接数
  std::size_t unacked_discarded = 0;

  /// 结束时（或强关后）的残留条件。
  AccessDrainConditions remaining;
  std::size_t route_reconcile_errors = 0;

  std::uint64_t waited_ms = 0;
  std::uint64_t deadline_ms = 0;

  /// 每条连接实际上被分配到的随机延迟（毫秒），顺序与连接表快照一致。
  std::vector<std::uint32_t> delays_ms;
  std::uint32_t delay_min_observed = 0;
  std::uint32_t delay_max_observed = 0;
};

/// 组装一条 `MigrateNotify`（`reason` / `delay_min_ms` / `delay_max_ms` /
/// `deadline_ms` / `endpoint_list_version` / `preferred_endpoints`；`chosen_delay_ms`
/// 只用于测试断言与指标，不进 wire——协议里下发的是区间，由客户端取随机值）。
UVPP_API wire::MigrateNotify MakeMigrateNotify(const AccessDrainOptions& options,
                                                std::uint32_t chosen_delay_ms);

// ---------------------------------------------------------------------------
// 排空执行器
// ---------------------------------------------------------------------------

/// 把一台 Access 节点从 ACTIVE 排到 EMPTY：
///   摘注册 → DRAINING → 逐连接 MigrateNotify(+CloseAfterFlush) → 轮询四条件
///   → 满足则 EMPTY（可选 STOPPED），deadline 则强关并如实报告残留。
///
/// `lifecycle` 由调用方持有（进程级单例）：本层**不做** REGISTERED→ACTIVE 的
/// 自动推进，只有在收到排空请求时，如果节点还停在 REGISTERED 就按
/// 「还没 ACTIVE 就收到 SIGTERM」处理（直接进 DRAINING）。
///
/// 返回错误：`UV_EINVAL`（参数非法 / lifecycle 已经 EMPTY/STOPPED）、
/// `UV_ECANCELED`（`access` 已停止）；排空超时**不是**错误，看 `timed_out`。
class UVPP_API AccessDrainer {
 public:
  static Task<Result<AccessDrainReport>> Drain(AccessServer& access, AccessLifecycle& lifecycle,
                                               AccessDrainOptions options = {});
};

// ---------------------------------------------------------------------------
// SIGTERM 接线
// ---------------------------------------------------------------------------

/// SIGTERM/SIGINT 监听句柄。`Signal` 在 loop 线程回调；`Stop()` 之后不再触发。
struct UVPP_API AccessShutdownSignals {
  std::shared_ptr<Signal> sigterm;
  std::shared_ptr<Signal> sigint;

  bool armed() const noexcept { return sigterm != nullptr || sigint != nullptr; }
  void Stop();
};

/// 把 SIGTERM（和可选 SIGINT）接到 |handler|（通常是「起一次
/// `AccessDrainer::Drain`，完成后退出进程」）。两者都注册失败才返回错误；
/// 单个失败（例如 Windows 的 SIGTERM 被 libuv 模拟、SIGINT 可用）仍返回已装上的
/// 那一个，由 `armed()` 判断。
UVPP_API Result<AccessShutdownSignals> InstallShutdownSignals(Loop* loop,
                                                              std::function<void(int)> handler,
                                                              bool include_sigint = true);

}  // namespace signaling
}  // namespace uvpp

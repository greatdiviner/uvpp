// uvpp - pcdn::deploy::Dispatcher：部署任务下发（S5，PLAN-PCDN-SERVICES §3.5）。
//
// SPDX-License-Identifier: MIT
//
// 服务端把 `resource::Planner` 产出的 `DeployTask` 下发到目标节点：
//
//   pending ──Dispatch──▶ dispatched ──Ack / Pull──▶ running ──Complete(ok)──▶ done
//      │                      │                        └──Complete(!ok)────▶ failed
//      │                      ├── deadline 到（未被接单）──────────────▶ expired
//      │                      └── 3 次租约失效 ──▶ 回收重派（attempts+1，≤3 次）──▶ 第 4 次进 dead_letter（failed）
//
// 两条下发通道：
//   * **push**：`TaskPushChannel`（生产由 S6 的 `signaling::ClusterRouter` 实现，把任务定向投到在线会话）；
//     返回 false（节点不在线/无法直达）或通道报错 → 退回 pull；
//   * **pull**：`TaskQueue::PushPull(node, task_id, ttl)`（Redis `task:pull:{node}` LIST，TTL 10 min），
//     节点下次 `Pull(node)` 取走。
//
// 租约：`task:lease:{task_id}`（`SET 1 NX PX 60 s`）——Dispatch 时由服务端取得；节点 `Ack` 续租
// （`SET 1 XX PX 60 s`，键已过期/不存在则续租失败）；`Sweep(now)` 发现活跃任务租约已死就记一次
// `lease_misses`，连续 `max_lease_misses`（默认 3）次 → 回收重派。
//
// 所有状态迁移落 `TaskStore`（PG 实现 `PgTaskStore`：`task` / `task_event` / `task_dead_letter`），
// 队列与租约走 `TaskQueue`（Redis 实现 `RedisTaskQueue`）；两者都有内存实现（`MemoryTaskStore` /
// `MemoryTaskQueue`）供单测与单进程使用。时间一律由调用方传入（`now_unix_ms`）。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/planner.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace deploy {

/// 租约默认 TTL（60 s，PLAN §3.5）。
inline constexpr std::uint32_t kDefaultLeaseTtlMs = 60u * 1000u;
/// 重派上限：最多重派 3 次，第 4 次进 `task_dead_letter`。
inline constexpr std::uint32_t kDefaultMaxAttempts = 3;
/// 连续租约失效（续租失败）多少次触发回收重派。
inline constexpr std::uint32_t kDefaultMaxLeaseMisses = 3;
/// `task:pull:{node}` 的 TTL（10 min）。
inline constexpr std::uint32_t kDefaultPullTtlMs = 600u * 1000u;

enum class DispatchState : std::uint8_t {
  kPending = 0,
  kDispatched = 1,
  kRunning = 2,
  kDone = 3,
  kFailed = 4,
  kExpired = 5,
};

UVPP_API std::string_view StateName(DispatchState state) noexcept;
UVPP_API bool IsTerminal(DispatchState state) noexcept;
/// 方便日志/测试断言：打印状态名（pending/dispatched/...）。
UVPP_API std::ostream& operator<<(std::ostream& os, DispatchState state);

/// 一条部署任务的持久化记录（PG `task` 一行 + `spec` jsonb 里的 source_nodes）。
struct UVPP_API TaskRecord {
  std::string task_id;
  std::uint64_t group = 0;
  std::string target_node;
  std::vector<std::string> source_nodes;
  std::int32_t priority = 0;
  std::uint64_t deadline_unix_ms = 0;
  DispatchState state = DispatchState::kPending;
  std::uint32_t attempts = 0;       ///< 已重派次数（0 起）
  std::uint32_t lease_misses = 0;   ///< 连续租约失效次数（重派/接单后清零）
  std::string detail;               ///< 最近一次路由/原因（"push" / "pull" / 失败原因 ...）
  std::uint64_t created_unix_ms = 0;
  std::uint64_t updated_unix_ms = 0;
};

/// 任务状态与事件的存储端口。`Insert` 返回 false 表示 `task_id` 已存在（幂等，不覆盖）。
class UVPP_API TaskStore {
 public:
  virtual ~TaskStore() = default;
  virtual Task<Result<bool>> Insert(const TaskRecord& record) = 0;
  virtual Task<Result<std::optional<TaskRecord>>> Get(std::string_view task_id) = 0;
  virtual Task<Result<void>> Save(const TaskRecord& record) = 0;
  /// `detail_json` 是合法 JSON 文本（如 `{"route":"push"}`），写 `task_event.detail`。
  virtual Task<Result<void>> AppendEvent(std::string_view task_id, std::string_view kind,
                                         std::string_view detail_json, std::uint64_t ts_ms) = 0;
  virtual Task<Result<void>> DeadLetter(std::string_view task_id, std::string_view reason,
                                        std::uint64_t ts_ms) = 0;
  /// 活跃任务（dispatched / running），按 priority 降序、created 升序。
  virtual Task<Result<std::vector<TaskRecord>>> ListActive(std::size_t limit) = 0;
};

/// 拉取队列与租约端口。Redis 实现：`<p>:pull:{node}` LIST（LPUSH + RPOP + PEXPIRE）、
/// `<p>:lease:{task_id}` STRING（SET NX PX / SET XX PX / EXISTS / DEL）。
class UVPP_API TaskQueue {
 public:
  virtual ~TaskQueue() = default;
  virtual Task<Result<void>> PushPull(std::string_view node_id, std::string_view task_id,
                                       std::uint32_t ttl_ms) = 0;
  virtual Task<Result<std::optional<std::string>>> PopPull(std::string_view node_id) = 0;
  /// `SET NX PX`：没人持有（或已过期）才能拿到。
  virtual Task<Result<bool>> TryLease(std::string_view task_id, std::uint32_t ttl_ms,
                                       std::uint64_t now_ms) = 0;
  /// `SET XX PX`：键存在（租约还活着）才续租成功；键没了/过期返回 false。
  virtual Task<Result<bool>> RenewLease(std::string_view task_id, std::uint32_t ttl_ms,
                                         std::uint64_t now_ms) = 0;
  virtual Task<Result<bool>> LeaseAlive(std::string_view task_id, std::uint64_t now_ms) = 0;
  virtual Task<Result<void>> ReleaseLease(std::string_view task_id) = 0;
};

/// push 通道端口。`true` = 已投到节点在线会话；`false` = 节点不在线/无法直达；错误 = 通道故障
/// （两类失败都退回 pull 队列，不丢任务）。
class UVPP_API TaskPushChannel {
 public:
  virtual ~TaskPushChannel() = default;
  virtual Task<Result<bool>> Push(const resource::DeployTask& task) = 0;
};

struct UVPP_API DispatcherOptions {
  std::uint32_t lease_ttl_ms = kDefaultLeaseTtlMs;
  std::uint32_t max_attempts = kDefaultMaxAttempts;
  std::uint32_t max_lease_misses = kDefaultMaxLeaseMisses;
  std::uint32_t pull_ttl_ms = kDefaultPullTtlMs;
  std::size_t sweep_batch = 256;
  Result<void> Validate() const;
};

struct UVPP_API DispatcherDeps {
  std::shared_ptr<TaskStore> store;
  std::shared_ptr<TaskQueue> queue;
  std::shared_ptr<TaskPushChannel> push;  ///< 可空：无 push 通道时一律落 pull 队列
  DispatcherOptions options;
};

struct UVPP_API DispatchOutcome {
  bool created = false;   ///< false = 同 task_id 已存在（幂等返回当前状态，不重下发）
  bool pushed = false;    ///< true = 走 push 送达；false = 落 pull 队列
  DispatchState state = DispatchState::kPending;
};

struct UVPP_API SweepResult {
  std::size_t scanned = 0;
  std::size_t expired = 0;
  std::size_t lease_misses = 0;
  std::size_t requeued = 0;
  std::size_t dead_lettered = 0;
};

struct UVPP_API DispatcherStats {
  std::uint64_t tasks_created = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t push_ok = 0;
  std::uint64_t push_fallback_pull = 0;
  std::uint64_t pulled = 0;
  std::uint64_t acked = 0;
  std::uint64_t done = 0;
  std::uint64_t failed = 0;
  std::uint64_t expired = 0;
  std::uint64_t retried = 0;
  std::uint64_t dead_lettered = 0;
  std::uint64_t lease_misses = 0;
  std::uint64_t sweep_calls = 0;
};

class UVPP_API Dispatcher {
 public:
  static Result<std::shared_ptr<Dispatcher>> Create(DispatcherDeps deps);

  /// 下发一条规划任务（幂等：同 task_id 再调只返回现有状态）。
  Task<Result<DispatchOutcome>> Dispatch(const resource::DeployTask& task,
                                         std::uint64_t now_unix_ms);
  /// 节点接单 / 续租。返回 true = 租约续期成功（状态进 running）；false = 续租失败（已计 miss，
  /// 达到 `max_lease_misses` 时当场回收重派或进死信）或任务已终态。
  Task<Result<bool>> Ack(std::string_view task_id, std::uint64_t now_unix_ms);
  /// 节点执行结果回报。
  Task<Result<DispatchState>> Complete(std::string_view task_id, bool ok,
                                       std::string_view detail, std::uint64_t now_unix_ms);
  /// 定时清扫：deadline 过期、租约失效计数、回收重派、死信。
  Task<Result<SweepResult>> Sweep(std::uint64_t now_unix_ms);
  /// 节点拉取一条待办任务（`task:pull:{node}` → 拿租约 → running）。
  Task<Result<std::optional<resource::DeployTask>>> Pull(std::string_view node_id,
                                                         std::uint64_t now_unix_ms);
  DispatcherStats Stats() const;

 private:
  Dispatcher(DispatcherDeps deps);
  Task<Result<bool>> Route(const TaskRecord& record, const resource::DeployTask& task,
                           std::uint64_t now_unix_ms);
  Task<Result<SweepResult>> HandleDeadLease(TaskRecord record, std::uint64_t now_unix_ms,
                                            SweepResult* out);

  std::shared_ptr<TaskStore> store_;
  std::shared_ptr<TaskQueue> queue_;
  std::shared_ptr<TaskPushChannel> push_;
  DispatcherOptions options_;
  mutable std::mutex stats_mutex_;
  DispatcherStats stats_;
};

/// 进程内 `TaskStore`（单测 / 单进程）。事件与死信记录公开可查。
class UVPP_API MemoryTaskStore final : public TaskStore {
 public:
  struct Event {
    std::string task_id;
    std::string kind;
    std::string detail_json;
    std::uint64_t ts_ms = 0;
  };
  struct DeadLetterRecord {
    std::string task_id;
    std::string reason;
    std::uint64_t ts_ms = 0;
  };

  Task<Result<bool>> Insert(const TaskRecord& record) override;
  Task<Result<std::optional<TaskRecord>>> Get(std::string_view task_id) override;
  Task<Result<void>> Save(const TaskRecord& record) override;
  Task<Result<void>> AppendEvent(std::string_view task_id, std::string_view kind,
                                 std::string_view detail_json, std::uint64_t ts_ms) override;
  Task<Result<void>> DeadLetter(std::string_view task_id, std::string_view reason,
                                std::uint64_t ts_ms) override;
  Task<Result<std::vector<TaskRecord>>> ListActive(std::size_t limit) override;

  std::map<std::string, TaskRecord> records;
  std::vector<Event> events;
  std::vector<DeadLetterRecord> dead_letters;
};

/// 进程内 `TaskQueue`（按调用方传入的 `now_ms` 判租约是否过期）。
class UVPP_API MemoryTaskQueue final : public TaskQueue {
 public:
  Task<Result<void>> PushPull(std::string_view node_id, std::string_view task_id,
                              std::uint32_t ttl_ms) override;
  Task<Result<std::optional<std::string>>> PopPull(std::string_view node_id) override;
  Task<Result<bool>> TryLease(std::string_view task_id, std::uint32_t ttl_ms,
                              std::uint64_t now_ms) override;
  Task<Result<bool>> RenewLease(std::string_view task_id, std::uint32_t ttl_ms,
                                std::uint64_t now_ms) override;
  Task<Result<bool>> LeaseAlive(std::string_view task_id, std::uint64_t now_ms) override;
  Task<Result<void>> ReleaseLease(std::string_view task_id) override;

  std::map<std::string, std::deque<std::string>> pull_lists;  ///< node_id → 待办 FIFO
  std::map<std::string, std::uint64_t> lease_expire_ms;       ///< task_id → 过期时刻
};

}  // namespace deploy
}  // namespace pcdn
}  // namespace uvpp

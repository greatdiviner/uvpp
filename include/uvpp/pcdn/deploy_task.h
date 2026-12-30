// SPDX-License-Identifier: MIT
// deploy::TaskManager —— 部署任务的队列、状态机、取消回收、断点跳过与增量上报。
//
// 设计取向与 `pcdn::Scheduler` 一致：**不做 IO、时间由调用方传入**。调度器/传输层把
// `OnBlock(ok, transport, now)` 交回来；任务管理器负责"下一步该取哪一块""任务算不算完成"
// "要不要给信令报进度""重试间隔到了没有"。这样所有断言都能在单测里用一个数字当时钟逐条验。
//
// 状态机（单向门，终态不可再变）：
//
//   pending ──StartNext──▶ running ──最后一块成功──▶ success
//      │                     │
//      │                     ├──重试次数用尽──▶ failed
//      │                     └──Cancel──▶ cancelled
//      ├──Cancel──▶ cancelled
//      └──提交时所有块已 Sealed（断点跳过）──▶ success
//
// ```cpp
// uvpp::deploy::TaskManager mgr(*store, uvpp::deploy::TaskManagerOptions{.max_running = 4});
// auto id = mgr.Submit({.file_id = file_id, .first_group = 0, .block_count = 128,
//                       .block_size = 64u << 20, .priority = 10});
// while (auto started = mgr.StartNext()) {
//   while (auto block = mgr.NextBlock(*started)) {
//     // 交给 Scheduler / 传输层去取 block->group；
//     mgr.OnBlock(*started, block->group, /*ok=*/true, "kcp", "", now);  // 取完回执
//   }
// }
// if (auto report = mgr.NextReport(now)) send_to_signaling(*report);   // 失败就 OnReport(seq,false,now)
// mgr.OnReport(report->seq, /*ok=*/true, now);                         // 成功才换下一个 seq
// ```
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uv.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <uvpp/pcdn/block.h>
#include <uvpp/pcdn/resource.h>
#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace deploy {

using Group = block::Group;

/// 任务 id（管理器内单调递增，从 1 开始）。
using TaskId = std::uint64_t;

/// 任务状态。终态：`kSuccess` / `kFailed` / `kCancelled`。
enum class TaskState : std::uint8_t {
  kPending = 0,    ///< 已提交，等并发名额
  kRunning = 1,    ///< 正在跑
  kSuccess = 2,    ///< 所有块到齐（含断点跳过的）
  kFailed = 3,     ///< 某一块重试次数用尽（或显式失败），带原因
  kCancelled = 4,  ///< 被取消；在途块作废、资源已归还
};

inline const char* Name(TaskState state) noexcept {
  switch (state) {
    case TaskState::kPending:
      return "pending";
    case TaskState::kRunning:
      return "running";
    case TaskState::kSuccess:
      return "success";
    case TaskState::kFailed:
      return "failed";
    case TaskState::kCancelled:
      return "cancelled";
  }
  return "unknown";
}

inline bool IsTerminal(TaskState state) noexcept {
  return state == TaskState::kSuccess || state == TaskState::kFailed ||
         state == TaskState::kCancelled;
}

/// 提交一个部署任务的描述。
struct TaskSpec {
  /// 资源 id（URL 规范化后的唯一字符串；也是 `catalog` 的资源键）。
  std::string file_id;
  /// `hex(sha256(file_id))`（64 位小写 hex）。留空时 `Submit` 自动由 `file_id` 求摘要。
  std::string file_id_sha256_hex;
  /// 第一个块的块号；任务覆盖 [first_group, first_group + block_count)。
  Group first_group = 0;
  /// 这个任务包含多少块。
  std::uint32_t block_count = 0;
  /// 每块字节数（只用于进度里的 bytes_done / bytes_total；块实际字节数以 store 为准）。
  std::uint64_t block_size = 0;
  /// 优先级：**越大越先**；同优先级按提交先后（TaskId 小的先）。
  int priority = 0;
  /// 这个任务同时在途的块数上限（0 = 用管理器默认 `max_inflight_per_task`）。
  std::size_t max_inflight_blocks = 0;
};

/// 任务对外可见的快照。
struct TaskStatus {
  TaskId id = 0;
  TaskState state = TaskState::kPending;
  std::string file_id;
  Group first_group = 0;
  std::uint32_t block_count = 0;
  std::uint64_t block_size = 0;
  int priority = 0;
  std::uint32_t blocks_done = 0;     ///< 已成功的块数（不含跳过的）
  std::uint32_t blocks_skipped = 0;  ///< 提交时发现已发布、直接跳过的块数
  std::uint32_t blocks_failed = 0;   ///< 失败过的块数（含后来重试成功的）
  std::uint32_t inflight = 0;        ///< 当前在途块数
  std::uint64_t bytes_done = 0;      ///< (blocks_done + blocks_skipped) × block_size
  std::uint64_t bytes_total = 0;     ///< block_count × block_size
  std::string failure;               ///< `kFailed` 时的原因；`kCancelled` 为 "cancelled"
  std::string transport;             ///< 最近一次回执带的传输名
};

/// `NextBlock` 交出去的取块请求。
struct BlockRequest {
  TaskId task = 0;
  std::string file_id;
  Group group = 0;
  std::uint32_t attempt = 1;  ///< 第几次尝试（1 起）
};

/// 进度上报：一条快照 + 单调递增的 `seq` + 当前重试次数。
struct Report {
  std::uint64_t seq = 0;       ///< 全局单调递增；重试时不变，接收方按它去重
  std::uint32_t attempts = 0;  ///< 该 seq 已失败的次数
  TaskId task = 0;
  TaskState state = TaskState::kPending;
  std::string file_id;
  std::uint32_t blocks_done = 0;
  std::uint32_t blocks_skipped = 0;
  std::uint32_t blocks_total = 0;
  std::uint64_t bytes_done = 0;
  std::uint64_t bytes_total = 0;
  std::string failure;
  std::string transport;
};

struct TaskManagerOptions {
  /// 同时 `running` 的任务数上限（0 = 不限）。
  std::size_t max_running = 4;
  /// 每任务在途块数默认值（`TaskSpec::max_inflight_blocks == 0` 时用）。
  std::size_t max_inflight_per_task = 8;
  /// 单块最多尝试几次，超过则整个任务 `kFailed`。
  std::uint32_t max_block_attempts = 3;
  /// 进度上报失败后的退避基数（纳秒）。
  std::uint64_t report_backoff_base_nanos = 200'000'000;
  /// 退避上限（纳秒）。
  std::uint64_t report_backoff_max_nanos = 10'000'000'000;
};

struct TaskManagerStats {
  std::uint64_t submitted = 0;
  std::uint64_t started = 0;
  std::uint64_t succeeded = 0;
  std::uint64_t failed = 0;
  std::uint64_t cancelled = 0;
  std::uint64_t blocks_done = 0;
  std::uint64_t blocks_skipped = 0;  ///< 断点跳过
  std::uint64_t blocks_retried = 0;
  std::uint64_t blocks_rejected = 0;  ///< 未知/非 running/重复回执
  std::uint64_t denied_resource = 0;  ///< 资源名额不足，任务留在 pending
  std::uint64_t reports_created = 0;  ///< 分配过的 seq 数
  std::uint64_t reports_sent = 0;     ///< `NextReport` 交出去的次数（含重试）
  std::uint64_t reports_acked = 0;
  std::uint64_t reports_failed = 0;
};

/// 部署任务管理器（非线程安全：一个实例归一个 loop 线程）。
class TaskManager {
 public:
  explicit TaskManager(block::Store* store, TaskManagerOptions options = {},
                       resource::Registry* registry = nullptr)
      : store_(store), options_(options), registry_(registry) {
    if (options_.max_inflight_per_task == 0) {
      options_.max_inflight_per_task = 1;
    }
    if (options_.max_block_attempts == 0) {
      options_.max_block_attempts = 1;
    }
    if (options_.report_backoff_base_nanos == 0) {
      options_.report_backoff_base_nanos = 1;
    }
    if (options_.report_backoff_max_nanos < options_.report_backoff_base_nanos) {
      options_.report_backoff_max_nanos = options_.report_backoff_base_nanos;
    }
  }

  /// 提交任务。若 `store` 非空，提交时扫描区间内已 `kSealed` 的块直接计入完成（断点跳过）；
  /// 全部块都跳过时任务立即 `kSuccess`，不用再 `StartNext`。
  Result<TaskId> Submit(TaskSpec spec);

  /// 启动下一个任务：从 pending 里挑优先级最高（同优先级 TaskId 最小）且资源名额拿得到的，
  /// 转 `running` 并返回它的 id。没有可启动的就返回空。
  std::optional<TaskId> StartNext();

  /// 取该任务下一个缺失块的请求；在途已达该任务上限返回 `UV_EAGAIN`，
  /// 没有待取的块返回 `UV_EOF`，任务不存在 `UV_ENOENT`，任务不是 running `UV_EINVAL`。
  Result<BlockRequest> NextBlock(TaskId task);

  /// 回执某一块的结果：
  /// - `ok`：块完成；所有块都完成则任务 `kSuccess`。
  /// - `!ok`：`blocks_failed++`，未超 `max_block_attempts` 则块回到待取队列（`blocks_retried++`），
  ///   否则任务 `kFailed`、`failure = reason`。
  /// - 未知任务/非 running/这块不在途 → `UV_EINVAL` 或 `UV_ENOENT`，状态不变。
  Result<void> OnBlock(TaskId task, Group group, bool ok, std::string_view transport,
                       std::string_view reason = {}, std::uint64_t now_nanos = 0);

  /// 取消任务：`pending`/`running` → `cancelled`（在途块作废、资源名额归还）；
  /// 已是 `cancelled` 幂等返回成功；已是 `success`/`failed` 返回 `UV_EINVAL`。
  Result<void> Cancel(TaskId task);

  /// 状态快照。
  Result<TaskStatus> Query(TaskId task) const;
  /// 全部任务 id（按提交顺序）。
  std::vector<TaskId> Tasks() const;
  /// 当前 `running` 的任务数；`pending` 的任务数。
  std::size_t RunningCount() const noexcept { return running_.size(); }
  std::size_t PendingCount() const noexcept { return start_order_.size(); }
  const TaskManagerStats& stats() const noexcept { return stats_; }
  const TaskManagerOptions& options() const noexcept { return options_; }

  // ---- 进度上报：seq + 指数退避 ----

  /// 取一条要上报的快照：
  /// - 没有新进度、也没有未确认的 -> 空；
  /// - 有未确认的且还没到退避时间 -> 空；
  /// - 否则：没有未确认的就分配新 `seq`（取最新状态），有未确认的就把同一条重发（`seq` 不变）。
  std::optional<Report> NextReport(std::uint64_t now_nanos);

  /// 回执：`ok` → 该 `seq` 完成（之后有积压进度会分配新 `seq`）；`!ok` → 指数退避后同 `seq` 重发。
  /// `seq` 不是当前未确认的那一条（重复回执、旧回执）一律忽略并返回 `UV_EINVAL`。
  Result<void> OnReport(std::uint64_t seq, bool ok, std::uint64_t now_nanos);

  /// 是否有未确认的上报；当前要重试的 `seq`（没有则 0）。
  bool HasPendingReport() const noexcept { return has_pending_report_; }
  std::uint64_t PendingReportSeq() const noexcept { return has_pending_report_ ? outgoing_.seq : 0; }
  /// 本次上报已失败次数（`attempts`）。
  std::uint32_t ReportAttempts() const noexcept { return attempts_; }

 private:
  struct Task {
    TaskId id = 0;
    TaskSpec spec;
    TaskState state = TaskState::kPending;
    std::uint32_t blocks_done = 0;
    std::uint32_t blocks_skipped = 0;
    std::uint32_t blocks_failed = 0;
    std::uint64_t bytes_done = 0;
    std::string failure;
    std::string transport;
    bool dirty = false;  ///< 有未上报的进度变化
    /// 还没完成（也没被跳过）的块号，小号优先。取走即删，失败则插回。
    std::set<Group> missing;
    /// 在途块：块号 → 第几次尝试（1 起）。数量就是在途数。
    std::map<Group, std::uint32_t> inflight;
    /// 失败过的块的尝试次数（含在途那次）；成功后删掉。
    std::map<Group, std::uint32_t> attempts;
    /// running 期间持有的资源名额；任务到终态 / 被取消时释放（Slot 析构即归还）。
    resource::Slot slot;
  };

  /// 启动顺序：priority 大的先；同 priority 按 TaskId 小的先。
  struct PendingOrder {
    bool operator()(const std::pair<int, TaskId>& a,
                    const std::pair<int, TaskId>& b) const noexcept {
      if (a.first != b.first) {
        return a.first > b.first;
      }
      return a.second < b.second;
    }
  };

  Task* Find(TaskId id) noexcept;
  const Task* Find(TaskId id) const noexcept;
  std::size_t CapFor(const Task& task) const noexcept;
  void Finish(Task& task, TaskState state, const std::string& reason);
  void MarkDirty(Task& task);
  std::uint64_t BackoffFor(std::uint32_t attempts) const noexcept;
  void CoalesceDirty();

  block::Store* store_ = nullptr;
  TaskManagerOptions options_;
  resource::Registry* registry_ = nullptr;
  TaskManagerStats stats_;
  TaskId next_id_ = 1;
  std::map<TaskId, std::unique_ptr<Task>> tasks_;
  std::set<std::pair<int, TaskId>, PendingOrder> start_order_;  ///< pending 任务的启动顺序
  std::set<TaskId> running_;

  // 上报状态
  bool has_pending_report_ = false;
  Report outgoing_;
  std::uint64_t next_due_nanos_ = 0;
  std::uint32_t attempts_ = 0;
  std::uint64_t last_seq_ = 0;
  /// 尚未分配 seq 的积压：每任务最多一条（后来的进度覆盖前面的快照，位置不变）。
  std::map<TaskId, Report> queued_reports_;
  std::deque<TaskId> queued_order_;
};

// ---------------------------------------------------------------------------
// 实现
// ---------------------------------------------------------------------------

inline TaskManager::Task* TaskManager::Find(TaskId id) noexcept {
  const auto it = tasks_.find(id);
  return it == tasks_.end() ? nullptr : it->second.get();
}

inline const TaskManager::Task* TaskManager::Find(TaskId id) const noexcept {
  const auto it = tasks_.find(id);
  return it == tasks_.end() ? nullptr : it->second.get();
}

inline std::size_t TaskManager::CapFor(const Task& task) const noexcept {
  return task.spec.max_inflight_blocks != 0 ? task.spec.max_inflight_blocks
                                            : options_.max_inflight_per_task;
}

inline std::uint64_t TaskManager::BackoffFor(std::uint32_t attempts) const noexcept {
  // attempts=1 -> base, 2 -> 2×base, 3 -> 4×base …，夹到上限；溢出前就夹。
  std::uint64_t delay = options_.report_backoff_base_nanos;
  for (std::uint32_t i = 1; i < attempts; ++i) {
    if (delay >= options_.report_backoff_max_nanos / 2) {
      delay = options_.report_backoff_max_nanos;
      break;
    }
    delay *= 2;
  }
  return std::min(delay, options_.report_backoff_max_nanos);
}

inline void TaskManager::Finish(Task& task, TaskState state, const std::string& reason) {
  task.state = state;
  if (state == TaskState::kFailed) {
    task.failure = reason;
    ++stats_.failed;
  } else if (state == TaskState::kCancelled) {
    task.failure = "cancelled";
    ++stats_.cancelled;
  } else if (state == TaskState::kSuccess) {
    ++stats_.succeeded;
  }
  // 在途块作废（取消/失败都不再等它们回执）；资源名额归还。
  task.inflight.clear();
  resource::Slot released = std::move(task.slot);
  running_.erase(task.id);
  start_order_.erase({task.spec.priority, task.id});
  (void)released;  // 析构即向 Registry 归还
  MarkDirty(task);
}

inline void TaskManager::MarkDirty(Task& task) {
  task.dirty = true;
  queued_order_.push_back(task.id);  // 可能重复；CoalesceDirty 以 dirty 位去重
}

inline Result<TaskId> TaskManager::Submit(TaskSpec spec) {
  if (spec.file_id.empty()) {
    return Error(UV_EINVAL);
  }
  if (spec.block_count == 0) {
    return Error(UV_EINVAL);
  }
  // 块号区间 [first_group, first_group + block_count) 不能在 uint32 上回绕。
  if (static_cast<std::uint64_t>(spec.first_group) + spec.block_count > 0xFFFFFFFFull + 1ull) {
    return Error(UV_EINVAL);
  }
  auto task = std::make_unique<Task>();
  task->id = next_id_++;
  task->spec = std::move(spec);
  ++stats_.submitted;

  // 新 Store 以 `bid = file_id_sha256_hex "." block_id` 为键：摘要缺失时从 file_id 现算。
  if (task->spec.file_id_sha256_hex.empty()) {
    Result<pcdn::resource::Digest> digest = pcdn::resource::FileIdSha256(task->spec.file_id);
    if (!digest) {
      return Error(UV_EINVAL);
    }
    static constexpr char kHex[] = "0123456789abcdef";
    task->spec.file_id_sha256_hex.resize(digest.value().size() * 2);
    for (std::size_t i = 0; i < digest.value().size(); ++i) {
      task->spec.file_id_sha256_hex[i * 2] = kHex[digest.value()[i] >> 4];
      task->spec.file_id_sha256_hex[i * 2 + 1] = kHex[digest.value()[i] & 0x0f];
    }
  }
  auto block_key = [&](std::uint32_t block_id) {
    block::BlockKey key;
    std::copy(task->spec.file_id_sha256_hex.begin(),
              task->spec.file_id_sha256_hex.begin() + block::kBidHexChars,
              key.file_id_sha256_hex.begin());
    key.block_id = block_id;
    return key;
  };
  // 断点跳过：已发布（存在即已发布）的块直接算完成。
  if (store_ != nullptr) {
    for (std::uint32_t i = 0; i < task->spec.block_count; ++i) {
      const Group group = static_cast<Group>(task->spec.first_group + i);
      Result<block::Info> info = store_->Get(block_key(group).ToBid());
      if (info) {
        ++task->blocks_skipped;
        ++stats_.blocks_skipped;
      } else {
        task->missing.insert(group);
      }
    }
  } else {
    for (std::uint32_t i = 0; i < task->spec.block_count; ++i) {
      task->missing.insert(static_cast<Group>(task->spec.first_group + i));
    }
  }
  task->bytes_done =
      static_cast<std::uint64_t>(task->blocks_skipped) * task->spec.block_size;

  const TaskId id = task->id;
  const bool all_done = task->missing.empty();
  if (all_done) {
    task->state = TaskState::kSuccess;
    ++stats_.succeeded;
    task->dirty = true;
    queued_order_.push_back(id);
  } else {
    start_order_.insert({task->spec.priority, id});
  }
  tasks_.emplace(id, std::move(task));
  return id;
}

inline std::optional<TaskId> TaskManager::StartNext() {
  if (options_.max_running != 0 && running_.size() >= options_.max_running) {
    return std::nullopt;
  }
  // start_order_ 已经把优先级与提交序排好；从队首依次试资源名额。
  for (auto it = start_order_.begin(); it != start_order_.end(); ++it) {
    const TaskId id = it->second;
    Task* task = Find(id);
    if (task == nullptr || task->state != TaskState::kPending) {
      continue;
    }
    resource::Slot slot;
    if (registry_ != nullptr) {
      Result<resource::Slot> reserved =
          registry_->Reserve(resource::Kind::kConnection, task->spec.file_id);
      if (!reserved) {
        ++stats_.denied_resource;
        return std::nullopt;  // 名额不足：不跳过它去启动低优先级的，保持优先级语义
      }
      slot = std::move(reserved.value());
    }
    start_order_.erase(it);
    task->slot = std::move(slot);
    task->state = TaskState::kRunning;
    running_.insert(id);
    ++stats_.started;
    return id;
  }
  return std::nullopt;
}

inline Result<BlockRequest> TaskManager::NextBlock(TaskId task_id) {
  Task* task = Find(task_id);
  if (task == nullptr) {
    return Error(UV_ENOENT);
  }
  if (task->state != TaskState::kRunning) {
    return Error(UV_EINVAL);
  }
  if (task->inflight.size() >= CapFor(*task)) {
    return Error(UV_EAGAIN);
  }
  if (task->missing.empty()) {
    return Error(UV_EOF);
  }
  const Group group = *task->missing.begin();  // 小号优先
  task->missing.erase(task->missing.begin());
  const std::uint32_t attempt = ++task->attempts[group];
  task->inflight.emplace(group, attempt);
  BlockRequest request;
  request.task = task->id;
  request.file_id = task->spec.file_id;
  request.group = group;
  request.attempt = attempt;
  return request;
}

inline Result<void> TaskManager::OnBlock(TaskId task_id, Group group, bool ok,
                                         std::string_view transport, std::string_view reason,
                                         std::uint64_t /*now_nanos*/) {
  Task* task = Find(task_id);
  if (task == nullptr) {
    ++stats_.blocks_rejected;
    return Error(UV_ENOENT);
  }
  if (task->state != TaskState::kRunning) {
    ++stats_.blocks_rejected;
    return Error(UV_EINVAL);
  }
  const auto held = task->inflight.find(group);
  if (held == task->inflight.end()) {
    ++stats_.blocks_rejected;
    return Error(UV_EINVAL);  // 不在途（重复回执 / 从没取过）
  }
  task->inflight.erase(held);
  if (!transport.empty()) {
    task->transport.assign(transport.data(), transport.size());
  }

  if (ok) {
    ++task->blocks_done;
    ++stats_.blocks_done;
    task->bytes_done += task->spec.block_size;
    task->attempts.erase(group);  // 成功即清尝试记录
    if (task->missing.empty() && task->inflight.empty()) {
      Finish(*task, TaskState::kSuccess, {});
    } else {
      MarkDirty(*task);
    }
    return Result<void>();
  }

  // 失败：尝试次数已经记在 attempts[group]（NextBlock 分配时 +1）。
  ++task->blocks_failed;
  if (task->attempts[group] >= options_.max_block_attempts) {
    Finish(*task, TaskState::kFailed,
           reason.empty() ? std::string("block attempts exhausted")
                          : std::string(reason.data(), reason.size()));
    return Result<void>();
  }
  ++stats_.blocks_retried;
  task->missing.insert(group);  // 放回待取集合（小号优先，下一次还会先取它）
  MarkDirty(*task);
  return Result<void>();
}

inline Result<void> TaskManager::Cancel(TaskId task_id) {
  Task* task = Find(task_id);
  if (task == nullptr) {
    return Error(UV_ENOENT);
  }
  if (task->state == TaskState::kCancelled) {
    return Result<void>();  // 幂等
  }
  if (IsTerminal(task->state)) {
    return Error(UV_EINVAL);  // 已经成功/失败，不能再取消
  }
  Finish(*task, TaskState::kCancelled, "cancelled");
  return Result<void>();
}

inline Result<TaskStatus> TaskManager::Query(TaskId task_id) const {
  const Task* task = Find(task_id);
  if (task == nullptr) {
    return Error(UV_ENOENT);
  }
  TaskStatus out;
  out.id = task->id;
  out.state = task->state;
  out.file_id = task->spec.file_id;
  out.first_group = task->spec.first_group;
  out.block_count = task->spec.block_count;
  out.block_size = task->spec.block_size;
  out.priority = task->spec.priority;
  out.blocks_done = task->blocks_done;
  out.blocks_skipped = task->blocks_skipped;
  out.blocks_failed = task->blocks_failed;
  out.inflight = static_cast<std::uint32_t>(task->inflight.size());
  out.bytes_done = task->bytes_done;
  out.bytes_total = static_cast<std::uint64_t>(task->spec.block_count) * task->spec.block_size;
  out.failure = task->failure;
  out.transport = task->transport;
  return out;
}

inline std::vector<TaskId> TaskManager::Tasks() const {
  std::vector<TaskId> ids;
  ids.reserve(tasks_.size());
  for (const auto& entry : tasks_) {
    ids.push_back(entry.first);
  }
  return ids;
}

inline void TaskManager::CoalesceDirty() {
  while (!queued_order_.empty()) {
    const TaskId id = queued_order_.front();
    queued_order_.pop_front();
    Task* task = Find(id);
    if (task == nullptr || !task->dirty) {
      continue;
    }
    task->dirty = false;
    Report report;
    report.task = task->id;
    report.state = task->state;
    report.file_id = task->spec.file_id;
    report.blocks_done = task->blocks_done + task->blocks_skipped;
    report.blocks_skipped = task->blocks_skipped;
    report.blocks_total = task->spec.block_count;
    report.bytes_done = task->bytes_done;
    report.bytes_total = static_cast<std::uint64_t>(task->spec.block_count) * task->spec.block_size;
    report.failure = task->failure;
    report.transport = task->transport;
    queued_reports_[id] = std::move(report);  // 同任务已有积压就就地更新（最新快照覆盖旧值）
  }
}

inline std::optional<Report> TaskManager::NextReport(std::uint64_t now_nanos) {
  if (!has_pending_report_) {
    CoalesceDirty();
    if (queued_reports_.empty()) {
      return std::nullopt;
    }
    const TaskId head = queued_reports_.begin()->first;
    Report next = std::move(queued_reports_.begin()->second);
    queued_reports_.erase(queued_reports_.begin());
    (void)head;
    outgoing_ = std::move(next);
    outgoing_.seq = ++last_seq_;
    outgoing_.attempts = 0;
    ++stats_.reports_created;
    has_pending_report_ = true;
    attempts_ = 0;
    next_due_nanos_ = now_nanos;
  }
  if (now_nanos < next_due_nanos_) {
    return std::nullopt;  // 退避时间没到：同一条还没到重发的时候
  }
  outgoing_.attempts = attempts_;
  ++stats_.reports_sent;
  return outgoing_;
}

inline Result<void> TaskManager::OnReport(std::uint64_t seq, bool ok, std::uint64_t now_nanos) {
  if (!has_pending_report_ || seq != outgoing_.seq) {
    return Error(UV_EINVAL);  // 重复回执 / 旧回执：忽略，不动状态
  }
  if (ok) {
    has_pending_report_ = false;
    attempts_ = 0;
    ++stats_.reports_acked;
    return Result<void>();
  }
  ++stats_.reports_failed;
  ++attempts_;
  next_due_nanos_ = now_nanos + BackoffFor(attempts_);
  return Result<void>();
}

}  // namespace deploy
}  // namespace uvpp

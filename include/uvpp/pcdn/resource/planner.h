// uvpp - pcdn::resource::Planner：部署任务规划（纯函数，无 IO，S5）。
//
// SPDX-License-Identifier: MIT
//
// 输入：热度 TopN 候选块 + 现有副本 + 节点画像（zone / 在线 / 容量 / 负载 / 优先级 / RTT）+ 目标冗余度 R。
// 输出：`DeployTask{ task_id, group, target_node, source_nodes[], priority, deadline_unix_ms }` 列表。
//
// 约束（PLAN-PCDN-SERVICES §3.5）：
//   * 同 zone 优先源：`source_nodes` 里与目标节点同 zone 的排在前面；
//   * 跨 zone 源占比 ≤ `cross_zone_percent`%（默认 30%）：同 zone 源为 S、跨 zone 源为 C 时
//     `C ≤ floor(S * pct / (100 - pct))`（默认 S=1→C=0、S=3→C=1、S=6→C=2）；
//   * 单节点并发任务 ≤ `max_tasks_per_node`（默认 4）：`inflight_tasks + 本轮已派 ≤ 上限`；
//   * 单块副本数不超 R+1：目标副本数 R，已有 ≥ R 不再派；本轮最多补到 R（不会把已有副本推到 R+1 以上）；
//   * `task_id = H(group, target_node, round)`（XXH64 的 16 位小写 hex）：同一轮重复规划得到同一批 id，天然幂等。
//
// 纯函数：不读时钟、不碰存储；`now_unix_ms` 由调用方传入（只用于 `deadline_unix_ms = now + deadline_ms`）。
// 候选按「热度分降序、group 升序」处理；节点按「load 升、priority 降、rtt 升（未知最后）、node_id 升」
// 排序，目标节点先挑与源同 zone 的、再全场 —— 同一输入重复调用结果逐字节一致。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace resource {

/// 单节点并发部署任务上限（PLAN §3.5：4）。
inline constexpr std::uint32_t kPlannerMaxTasksPerNode = 4;
/// 跨 zone 源占比上限（百分数）。
inline constexpr std::uint32_t kPlannerCrossZonePercent = 30;
/// 目标副本数 R 的默认值。
inline constexpr std::uint32_t kPlannerDefaultRedundancy = 2;
/// 任务截止时间相对规划时刻的默认预算（10 min）。
inline constexpr std::uint64_t kPlannerDefaultDeadlineMs = 10u * 60u * 1000u;
/// priority 的上限（0..1000，由热度分折算：1 hit = 1000 分 → 每 1000 分 1 级）。
inline constexpr std::int32_t kPlannerMaxPriority = 1000;

/// 一个待部署的热块（来自 `heat::Aggregator::Top()`）。`group` 是 `block::Group`（XXH64）。
struct UVPP_API PlanCandidate {
  std::uint64_t group = 0;
  std::uint64_t score = 0;  ///< 热度定点分（1 hit = 1000 分）
};

/// 某个块已有的一个副本（来自 PG `block_replica` / `IndexService`）。
struct UVPP_API PlanReplica {
  std::uint64_t group = 0;
  std::string node_id;
};

/// 候选节点画像（`node_load` + registry 在线态 + 在网质量）。
struct UVPP_API PlanNode {
  std::string node_id;
  std::string zone;
  bool online = true;        ///< 注册租约在网
  bool can_serve = true;     ///< 可接收部署任务（存储/带宽/角色允许）
  std::uint32_t inflight_tasks = 0;  ///< 该节点当前已占用的并发任务数
  /// 单节点并发上限；0 = 用 `PlanInput::max_tasks_per_node`。
  std::uint32_t max_tasks = 0;
  std::uint32_t load = 0;    ///< 0..1000，小好
  std::uint32_t rtt_ms = 0;  ///< 0 = 未知（排序排最后）
  std::int32_t priority = 0; ///< 大写优先
  std::uint32_t capacity_blocks = 0;  ///< 0 = 不限
  std::uint32_t used_blocks = 0;
};

struct UVPP_API PlanInput {
  std::vector<PlanCandidate> candidates;
  std::vector<PlanReplica> replicas;
  std::vector<PlanNode> nodes;
  std::uint32_t redundancy = kPlannerDefaultRedundancy;  ///< 目标副本数 R（0 当 1）
  std::uint64_t round = 0;          ///< 规划轮次（进 task_id）
  std::uint64_t now_unix_ms = 0;    ///< 规划时刻（进 deadline）
  std::uint32_t max_tasks_per_node = kPlannerMaxTasksPerNode;  ///< 0 = 不限并发
  std::uint32_t cross_zone_percent = kPlannerCrossZonePercent;
  std::uint64_t deadline_ms = kPlannerDefaultDeadlineMs;
  std::size_t max_tasks = 0;        ///< 本轮最多产出多少任务；0 = 不限
};

/// 规划产出的一个部署任务（一块 → 一个目标节点）。
struct UVPP_API DeployTask {
  std::string task_id;                     ///< `PlanTaskId(group, target_node, round)`
  std::uint64_t group = 0;
  std::string target_node;
  std::vector<std::string> source_nodes;   ///< 同 zone 源在前，跨 zone 源在后
  std::int32_t priority = 0;               ///< 0..1000
  std::uint64_t deadline_unix_ms = 0;
};

struct UVPP_API PlanStats {
  std::uint64_t candidates = 0;             ///< 输入候选条数（去重前）
  std::uint64_t duplicate_groups = 0;       ///< 同一 group 的重复候选（只取最高分那条）
  std::uint64_t already_satisfied = 0;      ///< 已有副本数 ≥ R，不派
  std::uint64_t no_eligible_node = 0;       ///< 没有可用目标节点（离线/满并发/超容量/都已有副本）
  std::uint64_t tasks = 0;                  ///< 产出任务数
};

struct UVPP_API PlanResult {
  std::vector<DeployTask> tasks;
  PlanStats stats;
};

/// 确定性 task_id：`XXH64("<group>:<target_node>:<round>")` 的 16 位小写 hex。
UVPP_API std::string PlanTaskId(std::uint64_t group, std::string_view target_node,
                                std::uint64_t round);

/// 规划主函数（纯函数）。
UVPP_API PlanResult Plan(const PlanInput& input);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

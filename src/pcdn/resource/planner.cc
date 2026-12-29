// uvpp - pcdn::resource::Plan / PlanTaskId 实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/planner.h>

#include <uvpp/core/hash.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

std::string FormatHex16(std::uint64_t value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(16, '0');
  for (std::size_t i = 0; i < 16; ++i) {
    out[15 - i] = kHex[(value >> (i * 4)) & 0x0Fu];
  }
  return out;
}

/// 节点排序键：load 升、priority 降、rtt 升（未知 0 排最后）、node_id 升。
bool NodeLess(const PlanNode& a, const PlanNode& b) {
  if (a.load != b.load) return a.load < b.load;
  if (a.priority != b.priority) return a.priority > b.priority;
  const std::uint32_t ra = a.rtt_ms == 0 ? std::numeric_limits<std::uint32_t>::max() : a.rtt_ms;
  const std::uint32_t rb = b.rtt_ms == 0 ? std::numeric_limits<std::uint32_t>::max() : b.rtt_ms;
  if (ra != rb) return ra < rb;
  return a.node_id < b.node_id;
}

}  // namespace

std::string PlanTaskId(std::uint64_t group, std::string_view target_node, std::uint64_t round) {
  std::string preimage;
  preimage.reserve(24 + target_node.size());
  preimage.append(std::to_string(group));
  preimage.push_back(':');
  preimage.append(target_node);
  preimage.push_back(':');
  preimage.append(std::to_string(round));
  auto sum = hash::Xxh64Sum(std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(preimage.data()), preimage.size()));
  return FormatHex16(sum ? sum.value() : 0);
}

PlanResult Plan(const PlanInput& input) {
  PlanResult out;
  out.stats.candidates = input.candidates.size();

  const std::uint32_t redundancy = input.redundancy == 0 ? 1u : input.redundancy;

  // 现有副本：group -> 已持有副本的节点集合。
  std::unordered_map<std::uint64_t, std::set<std::string>> existing;
  for (const PlanReplica& replica : input.replicas) {
    if (replica.node_id.empty()) continue;
    existing[replica.group].insert(replica.node_id);
  }

  // 节点表（只保留 node_id 非空、在网、可接收的节点）；排序一次，后续按序挑。
  std::vector<const PlanNode*> enabled;
  enabled.reserve(input.nodes.size());
  std::unordered_map<std::string, std::size_t> node_index;  // node_id -> index in `enabled`
  for (const PlanNode& node : input.nodes) {
    if (node.node_id.empty() || !node.online || !node.can_serve) continue;
    if (node_index.count(node.node_id) != 0) continue;  // 重复 node_id 只取第一条
    node_index.emplace(node.node_id, enabled.size());
    enabled.push_back(&node);
  }
  std::sort(enabled.begin(), enabled.end(),
            [](const PlanNode* a, const PlanNode* b) { return NodeLess(*a, *b); });
  // 排序后重建 node_id → 下标（下标要跟着排序后的顺序走）。
  node_index.clear();
  for (std::size_t i = 0; i < enabled.size(); ++i) node_index.emplace(enabled[i]->node_id, i);

  // 本轮各节点已派任务数（按 enabled 下标计数）。
  std::vector<std::uint32_t> planned(enabled.size(), 0);
  // zone -> 该 zone 内排序后的节点下标（同 zone 优先挑选时只扫这一列）。
  std::unordered_map<std::string, std::vector<std::size_t>> by_zone;
  for (std::size_t i = 0; i < enabled.size(); ++i) by_zone[enabled[i]->zone].push_back(i);

  auto node_limit = [&input](const PlanNode& node) {
    const std::uint32_t limit = node.max_tasks != 0 ? node.max_tasks : input.max_tasks_per_node;
    return limit;  // 0 = 不限
  };
  auto node_has_room = [&node_limit, &planned](const PlanNode& node, std::size_t idx) {
    const std::uint32_t limit = node_limit(node);
    if (limit != 0 && node.inflight_tasks + planned[idx] >= limit) return false;
    if (node.capacity_blocks != 0 && node.used_blocks >= node.capacity_blocks) return false;
    return true;
  };

  // 候选：按 score 降序、group 升序；同 group 只保留第一条（最高分）。
  std::vector<PlanCandidate> candidates = input.candidates;
  std::sort(candidates.begin(), candidates.end(), [](const PlanCandidate& a, const PlanCandidate& b) {
    if (a.score != b.score) return a.score > b.score;
    return a.group < b.group;
  });
  std::unordered_set<std::uint64_t> seen_groups;
  std::vector<PlanCandidate> ordered;
  ordered.reserve(candidates.size());
  for (const PlanCandidate& candidate : candidates) {
    if (!seen_groups.insert(candidate.group).second) {
      ++out.stats.duplicate_groups;
      continue;
    }
    ordered.push_back(candidate);
  }

  for (const PlanCandidate& candidate : ordered) {
    if (input.max_tasks != 0 && out.tasks.size() >= input.max_tasks) break;

    const auto existing_it = existing.find(candidate.group);
    const std::set<std::string>* replicas =
        existing_it == existing.end() ? nullptr : &existing_it->second;
    const std::size_t have = replicas == nullptr ? 0 : replicas->size();
    if (have >= redundancy) {
      ++out.stats.already_satisfied;
      continue;
    }
    // 单块副本数不超 R+1：本轮最多补到 R（have < R 时 need = R - have）。
    std::size_t need = redundancy - have;

    // 首选 zone：已有副本里 node_id 字典序最小的那个节点的 zone（没有副本则空）。
    std::string preferred_zone;
    if (replicas != nullptr && !replicas->empty()) {
      const std::string& first = *replicas->begin();
      for (const PlanNode& node : input.nodes) {
        if (node.node_id == first) {
          preferred_zone = node.zone;
          break;
        }
      }
    }

    // 本轮为这个 group 选出的目标节点（不能与已有副本/同组其它目标重复）。
    std::vector<std::string> chosen;
    std::uint32_t priority = 0;
    {
      const std::uint64_t hits = candidate.score / 1000;
      priority = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(hits, static_cast<std::uint64_t>(kPlannerMaxPriority)));
    }

    while (need > 0) {
      if (input.max_tasks != 0 && out.tasks.size() >= input.max_tasks) break;
      std::size_t pick = enabled.size();
      std::uint64_t pick_load = 0;
      auto eligible = [&](std::size_t idx) {
        const PlanNode& node = *enabled[idx];
        if (replicas != nullptr && replicas->count(node.node_id) != 0) return false;
        if (std::find(chosen.begin(), chosen.end(), node.node_id) != chosen.end()) return false;
        return node_has_room(node, idx);
      };
      // 候选里先比"当前并发占用（inflight + 本轮已派）"少，再按排序序（load/priority/rtt/id）。
      auto consider = [&](std::size_t idx) {
        if (!eligible(idx)) return;
        const std::uint64_t busy =
            static_cast<std::uint64_t>(enabled[idx]->inflight_tasks) + planned[idx];
        if (pick == enabled.size() || busy < pick_load) {
          pick = idx;
          pick_load = busy;
        }
      };
      // 第一遍：与首选 zone 相同的节点（同 zone 优先）；区域内也必须可用才取。
      if (!preferred_zone.empty()) {
        const auto zt = by_zone.find(preferred_zone);
        if (zt != by_zone.end()) {
          for (std::size_t idx : zt->second) consider(idx);
        }
      }
      // 第二遍：同 zone 没有可用节点（或没有首选 zone）时全场挑。
      if (pick == enabled.size()) {
        for (std::size_t idx = 0; idx < enabled.size(); ++idx) consider(idx);
      }
      if (pick == enabled.size()) {
        ++out.stats.no_eligible_node;
        break;
      }

      const PlanNode& target = *enabled[pick];
      DeployTask task;
      task.group = candidate.group;
      task.target_node = target.node_id;
      task.task_id = PlanTaskId(candidate.group, target.node_id, input.round);
      task.priority = static_cast<std::int32_t>(priority);
      task.deadline_unix_ms = input.now_unix_ms + input.deadline_ms;

      // 源节点：已有副本里与目标同 zone 的在前（按 node_id 升序），跨 zone 的按配额截断。
      std::vector<std::string> same_zone;
      std::vector<std::string> cross_zone;
      if (replicas != nullptr) {
        for (const std::string& replica_node : *replicas) {
          const auto nt = node_index.find(replica_node);
          std::string zone;
          if (nt != node_index.end()) {
            zone = enabled[nt->second]->zone;
          } else {
            // 不在候选节点表里的副本（离线/未知）：按 zone 未知处理，归到跨 zone。
            zone = std::string();
          }
          if (!zone.empty() && zone == target.zone) {
            same_zone.push_back(replica_node);
          } else {
            cross_zone.push_back(replica_node);
          }
        }
      }
      std::sort(same_zone.begin(), same_zone.end());
      std::sort(cross_zone.begin(), cross_zone.end());
      task.source_nodes = same_zone;
      if (!cross_zone.empty() && input.cross_zone_percent > 0) {
        const std::uint64_t pct = std::min<std::uint64_t>(input.cross_zone_percent, 100);
        std::size_t cap = 0;
        if (pct >= 100) {
          cap = cross_zone.size();
        } else {
          // C ≤ floor(S * pct / (100 - pct))
          cap = static_cast<std::size_t>(
              (static_cast<std::uint64_t>(same_zone.size()) * pct) / (100 - pct));
        }
        const std::size_t take = std::min(cap, cross_zone.size());
        task.source_nodes.insert(task.source_nodes.end(), cross_zone.begin(),
                                 cross_zone.begin() + static_cast<std::ptrdiff_t>(take));
      }

      planned[pick] += 1;
      chosen.push_back(target.node_id);
      out.tasks.push_back(std::move(task));
      ++out.stats.tasks;
      --need;
    }
  }

  return out;
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
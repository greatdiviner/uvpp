// v5.75.0: 部署任务规划（`uvpp::pcdn::resource::Plan` / `PlanTaskId`，PLAN-PCDN-SERVICES §3.5 / S5）。
//
// 纯函数，OFF 树可跑：
//   1. task_id 确定性（16 位小写 hex，随 group/target/round 变化）；
//   2. 输入乱序不影响输出；同 group 重复候选只取最高分；
//   3. 已有副本数 ≥ R 跳过；单块本轮最多补到 R（不超 R+1）；
//   4. 目标节点选择排序（load/priority/rtt 未知最后/node_id）与同 zone 优先；
//   5. 源节点同 zone 在前、跨 zone 占比 ≤ 30%（C ≤ floor(S*pct/(100-pct))）；
//   6. 单节点并发 ≤ 4（含 inflight）、容量上限、离线/不可用节点跳过、priority 截断 1000、deadline；
//   7. 1 万块 × 200 节点单核 < 200 ms。
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/planner.h>

#include "test_framework.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace {

namespace resource = uvpp::pcdn::resource;
using resource::DeployTask;
using resource::Plan;
using resource::PlanCandidate;
using resource::PlanInput;
using resource::PlanNode;
using resource::PlanReplica;
using resource::PlanTaskId;

PlanNode MakeNode(std::string id, std::string zone, std::uint32_t load = 0) {
  PlanNode node;
  node.node_id = std::move(id);
  node.zone = std::move(zone);
  node.load = load;
  node.rtt_ms = 10;
  node.capacity_blocks = 0;
  return node;
}

bool IsHex16(const std::string& text) {
  if (text.size() != 16) return false;
  for (char c : text) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!ok) return false;
  }
  return true;
}

}  // namespace

UVPP_TEST(planner, task_id_deterministic_and_distinct) {
  const std::string a = PlanTaskId(42, "node-1", 7);
  CHECK_TRUE(IsHex16(a));
  CHECK_EQ(a, PlanTaskId(42, "node-1", 7));
  CHECK_TRUE(a != PlanTaskId(43, "node-1", 7));
  CHECK_TRUE(a != PlanTaskId(42, "node-2", 7));
  CHECK_TRUE(a != PlanTaskId(42, "node-1", 8));
}

UVPP_TEST(planner, determinism_dedup_and_basic_plan) {
  PlanInput input;
  input.now_unix_ms = 1'000'000;
  input.round = 1;
  input.redundancy = 1;
  input.deadline_ms = 30'000;
  input.candidates = {{10, 5000}, {11, 5000}, {10, 9000}, {12, 1000}};
  input.nodes = {MakeNode("n1", "z1"), MakeNode("n2", "z2"), MakeNode("n3", "z3")};
  const auto r1 = Plan(input);
  CHECK_EQ(r1.stats.candidates, 4u);
  CHECK_EQ(r1.stats.duplicate_groups, 1u);  // group 10 重复（取 9000 那条）
  CHECK_EQ(r1.tasks.size(), 3u);            // group 10(9000) / 11(5000) / 12(1000)
  CHECK_EQ(r1.stats.tasks, 3u);

  // 乱序输入 → 同结果（逐字段一致）。
  std::reverse(input.candidates.begin(), input.candidates.end());
  std::reverse(input.nodes.begin(), input.nodes.end());
  const auto r2 = Plan(input);
  CHECK_EQ(r2.tasks.size(), r1.tasks.size());
  for (std::size_t i = 0; i < r1.tasks.size(); ++i) {
    CHECK_EQ(r2.tasks[i].task_id, r1.tasks[i].task_id);
    CHECK_EQ(r2.tasks[i].group, r1.tasks[i].group);
    CHECK_EQ(r2.tasks[i].target_node, r1.tasks[i].target_node);
    CHECK_EQ(r2.tasks[i].priority, r1.tasks[i].priority);
    CHECK_EQ(r2.tasks[i].deadline_unix_ms, r1.tasks[i].deadline_unix_ms);
  }

  // 排序：score 降序（group 10=9000 → 11=5000 → 12=1000），三块均摊到 n1/n2/n3。
  CHECK_EQ(r1.tasks[0].group, 10u);
  CHECK_EQ(r1.tasks[0].priority, 9);
  CHECK_EQ(r1.tasks[0].target_node, "n1");
  CHECK_EQ(r1.tasks[1].group, 11u);
  CHECK_EQ(r1.tasks[1].priority, 5);
  CHECK_EQ(r1.tasks[1].target_node, "n2");
  CHECK_EQ(r1.tasks[2].group, 12u);
  CHECK_EQ(r1.tasks[2].priority, 1);
  CHECK_EQ(r1.tasks[2].target_node, "n3");
  CHECK_EQ(r1.tasks[0].deadline_unix_ms, 1'030'000u);
  CHECK_EQ(r1.tasks[0].task_id, PlanTaskId(10, "n1", 1));
}

UVPP_TEST(planner, redundancy_skip_and_r_plus_one_cap) {
  PlanInput input;
  input.now_unix_ms = 1000;
  input.round = 2;
  input.redundancy = 2;
  input.candidates = {{1, 1000}, {2, 2000}, {3, 3000}};
  input.nodes = {MakeNode("n1", "z1"), MakeNode("n2", "z1"), MakeNode("n3", "z1")};
  // group 1：已有 2 个副本（≥ R）→ 跳过
  input.replicas = {{1, "n1"}, {1, "n2"}};
  // group 2：已有 1 个副本 → 只补 1 个（到 R=2，不会到 R+1）
  input.replicas.push_back({2, "n1"});
  const auto r = Plan(input);
  CHECK_EQ(r.stats.already_satisfied, 1u);
  std::size_t group1 = 0, group2 = 0, group3 = 0;
  for (const DeployTask& t : r.tasks) {
    if (t.group == 1) ++group1;
    if (t.group == 2) ++group2;
    if (t.group == 3) ++group3;
    if (t.group == 2) {
      CHECK_TRUE(t.target_node != "n1");       // 不会派到已有副本的节点
      CHECK_EQ(t.source_nodes.size(), 1u);
      CHECK_EQ(t.source_nodes[0], "n1");
      CHECK_EQ(t.priority, 2);
    }
  }
  CHECK_EQ(group1, 0u);
  CHECK_EQ(group2, 1u);
  CHECK_EQ(group3, 2u);  // 新块补满 R=2

  // redundancy = 0 当 1 处理。
  PlanInput zero = input;
  zero.redundancy = 0;
  const auto rz = Plan(zero);
  // R 当 1：group1(2 副本) 与 group2(1 副本) 都满足；只有 group3 补 1 个。
  CHECK_EQ(rz.tasks.size(), 1u);
  CHECK_EQ(rz.tasks[0].group, 3u);
}

UVPP_TEST(planner, zone_preference_and_cross_zone_cap) {
  // 目标区 za 的 t1 可选；已有副本：3 个在 za（s1..s3，容量已满不会被选为目标）+ 2 个在 zb（c1,c2）。
  PlanInput input;
  input.now_unix_ms = 5000;
  input.round = 3;
  input.redundancy = 6;
  input.candidates = {{7, 10'000}};
  PlanNode t1 = MakeNode("t1", "za");
  PlanNode s1 = MakeNode("s1", "za");
  PlanNode s2 = MakeNode("s2", "za");
  PlanNode s3 = MakeNode("s3", "za");
  PlanNode c1 = MakeNode("c1", "zb");
  PlanNode c2 = MakeNode("c2", "zb");
  s1.capacity_blocks = 1; s1.used_blocks = 1;
  s2.capacity_blocks = 1; s2.used_blocks = 1;
  s3.capacity_blocks = 1; s3.used_blocks = 1;
  c1.capacity_blocks = 1; c1.used_blocks = 1;
  c2.capacity_blocks = 1; c2.used_blocks = 1;
  input.nodes = {t1, s1, s2, s3, c1, c2};
  input.replicas = {{7, "s1"}, {7, "s2"}, {7, "s3"}, {7, "c1"}, {7, "c2"}};
  const auto r = Plan(input);
  CHECK_EQ(r.tasks.size(), 1u);  // R=6，已有 5 → 补 1（不超 R）
  const DeployTask& t = r.tasks[0];
  CHECK_EQ(t.target_node, "t1");  // 首选 za 区
  // 同 zone 源在前：[s1,s2,s3]；跨 zone 配额 floor(3*30/70)=1 → 只带 c1。
  CHECK_EQ(t.source_nodes.size(), 4u);
  CHECK_EQ(t.source_nodes[0], "s1");
  CHECK_EQ(t.source_nodes[1], "s2");
  CHECK_EQ(t.source_nodes[2], "s3");
  CHECK_EQ(t.source_nodes[3], "c1");
  CHECK_EQ(t.priority, 10);
  CHECK_EQ(t.deadline_unix_ms, 5000u + resource::kPlannerDefaultDeadlineMs);
}

UVPP_TEST(planner, node_order_concurrency_and_capacity) {
  PlanInput input;
  input.now_unix_ms = 1;
  input.round = 1;
  input.redundancy = 1;
  input.max_tasks_per_node = 4;
  input.candidates = {{1, 1000}, {2, 1000}, {3, 1000}, {4, 1000}, {5, 1000}, {6, 1000}};
  PlanNode a = MakeNode("a", "z", 500);         // load 500
  PlanNode b = MakeNode("b", "z", 100);         // load 100 先选
  PlanNode c = MakeNode("c", "z", 100);
  c.priority = 5;                               // 同 load，priority 高先选
  PlanNode d = MakeNode("d", "z", 100);
  d.priority = 5;
  d.rtt_ms = 0;                                 // rtt 未知排最后
  PlanNode e = MakeNode("e", "z", 100);
  e.priority = 5;
  e.rtt_ms = 0;
  e.node_id = "e";
  PlanNode off = MakeNode("off", "z", 0);
  off.online = false;
  PlanNode noserve = MakeNode("ns", "z", 0);
  noserve.can_serve = false;
  PlanNode small = MakeNode("small", "z", 0);
  small.capacity_blocks = 2;
  small.used_blocks = 2;                        // 容量已满
  input.nodes = {a, b, c, d, e, off, noserve, small};
  const auto r = Plan(input);
  // 6 个任务：先比"当前并发占用"（空着的节点优先：b/c/d/e 各 1 个后轮空着无任务的 a），
  // 占用相同再按 load/priority/rtt/node_id：c(load100 prio5 rtt10) → d/e(prio5 rtt 未知，node_id 升)
  // → b(load100 prio0) → a(load500，唯一空节点) → 第二轮 c。
  CHECK_EQ(r.tasks.size(), 6u);
  CHECK_EQ(r.tasks[0].target_node, "c");
  CHECK_EQ(r.tasks[1].target_node, "d");
  CHECK_EQ(r.tasks[2].target_node, "e");
  CHECK_EQ(r.tasks[3].target_node, "b");
  CHECK_EQ(r.tasks[4].target_node, "a");
  CHECK_EQ(r.tasks[5].target_node, "c");
  for (const DeployTask& t : r.tasks) {
    CHECK_TRUE(t.target_node != "off");
    CHECK_TRUE(t.target_node != "ns");
    CHECK_TRUE(t.target_node != "small");
  }

  // 并发上限：只有 1 个节点，上限 4 → 10 个块只派 4 个。
  PlanInput cap;
  cap.now_unix_ms = 1;
  cap.round = 1;
  cap.redundancy = 1;
  cap.max_tasks_per_node = 4;
  for (std::uint64_t g = 1; g <= 10; ++g) cap.candidates.push_back({g, 1000});
  PlanNode only = MakeNode("only", "z");
  only.inflight_tasks = 2;  // 已占 2 → 只剩 2 个名额
  cap.nodes = {only};
  const auto rc = Plan(cap);
  CHECK_EQ(rc.tasks.size(), 2u);
  CHECK_TRUE(rc.stats.no_eligible_node >= 8u);

  // 单节点 max_tasks 覆盖 input 上限；priority 截断 1000；max_tasks 限输出条数。
  PlanInput lim;
  lim.now_unix_ms = 1;
  lim.round = 1;
  lim.redundancy = 1;
  lim.max_tasks_per_node = 10;
  lim.max_tasks = 3;
  lim.candidates = {{1, 50'000'000}, {2, 2000}, {3, 1000}, {4, 900}};
  PlanNode nd = MakeNode("nd", "z");
  nd.max_tasks = 2;  // 覆盖 input 的 10
  lim.nodes = {nd};
  const auto rl = Plan(lim);
  CHECK_EQ(rl.tasks.size(), 2u);
  CHECK_EQ(rl.tasks[0].priority, 1000);  // 50000 hits 截断到 1000
  CHECK_EQ(rl.tasks[1].priority, 2);
}

UVPP_TEST(planner, ten_thousand_blocks_under_200ms) {
  constexpr std::size_t kBlocks = 10'000;
  constexpr std::size_t kNodes = 200;
  PlanInput input;
  input.now_unix_ms = 1'000'000'000;
  input.round = 9;
  input.redundancy = 3;
  input.cross_zone_percent = 30;
  input.max_tasks = 0;
  input.candidates.reserve(kBlocks);
  for (std::size_t i = 0; i < kBlocks; ++i) {
    input.candidates.push_back({static_cast<std::uint64_t>(i + 1), 100'000 + (i % 97)});
  }
  input.nodes.reserve(kNodes);
  for (std::size_t i = 0; i < kNodes; ++i) {
    PlanNode node = MakeNode("node-" + std::to_string(i), "zone-" + std::to_string(i % 8),
                             static_cast<std::uint32_t>((i * 37) % 1000));
    node.rtt_ms = static_cast<std::uint32_t>(5 + (i % 40));
    node.capacity_blocks = 0;  // 不限容量
    input.nodes.push_back(std::move(node));
  }
  input.replicas.reserve(kBlocks);
  for (std::size_t i = 0; i < kBlocks; ++i) {
    input.replicas.push_back({static_cast<std::uint64_t>(i + 1),
                              "node-" + std::to_string(i % kNodes)});
  }
  const auto begin = std::chrono::steady_clock::now();
  const auto result = Plan(input);
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - begin);
  CHECK_TRUE(result.tasks.size() > 0u);
  // 每块已有 1 副本，R=3 → 每块补 2 = 2 万任务；单节点并发上限 4 → 200 节点只能派 800 个任务。
  CHECK_TRUE(result.tasks.size() <= kNodes * resource::kPlannerMaxTasksPerNode);
  CHECK_TRUE(result.stats.no_eligible_node > 0u);
  CHECK_TRUE(elapsed.count() < 200);
}

UVPP_TEST(planner, empty_and_no_nodes) {
  PlanInput empty;
  const auto r0 = Plan(empty);
  CHECK_EQ(r0.tasks.size(), 0u);
  PlanInput no_nodes;
  no_nodes.candidates = {{1, 1000}};
  const auto r1 = Plan(no_nodes);
  CHECK_EQ(r1.tasks.size(), 0u);
  CHECK_EQ(r1.stats.no_eligible_node, 1u);
  // 候选全部已满足要求
  PlanInput done;
  done.candidates = {{1, 1000}};
  done.redundancy = 1;
  done.replicas = {{1, "n1"}};
  done.nodes = {MakeNode("n1", "z")};
  const auto r2 = Plan(done);
  CHECK_EQ(r2.tasks.size(), 0u);
  CHECK_EQ(r2.stats.already_satisfied, 1u);
}
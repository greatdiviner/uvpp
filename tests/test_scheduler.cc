// 取片调度测试（uvpp::pcdn::Scheduler）。
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <optional>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

namespace pcdn = uvpp::pcdn;
using uvpp::piece::Key;

constexpr std::uint64_t kPeerA = 1001;
constexpr std::uint64_t kPeerB = 1002;
constexpr std::uint64_t kOrigin = 1;

pcdn::SourceInfo Peer(std::uint64_t id, double base, std::uint32_t max_inflight = 4) {
  pcdn::SourceInfo info;
  info.id = id;
  info.kind = pcdn::SourceKind::kPeer;
  info.base_score = base;
  info.max_inflight = max_inflight;
  return info;
}

pcdn::SourceInfo Origin(double base = 0.8) {
  pcdn::SourceInfo info;
  info.id = kOrigin;
  info.kind = pcdn::SourceKind::kOrigin;
  info.base_score = base;
  info.max_inflight = 2;
  return info;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 按分数挑源：先验高的先上
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, dispatches_to_the_best_scored_source) {
  pcdn::Scheduler scheduler;
  scheduler.AddSource(Peer(kPeerA, 1.0));
  scheduler.AddSource(Peer(kPeerB, 0.4));

  scheduler.Demand(Key{1, 0}, 0);
  auto dispatch = scheduler.Next(0);
  CHECK_TRUE(dispatch.has_value());
  CHECK_EQ(dispatch->source, kPeerA);
  CHECK_EQ(dispatch->keys.size(), static_cast<std::size_t>(1));
  CHECK_EQ(scheduler.stats().dispatched, static_cast<std::uint64_t>(1));
  CHECK_EQ(scheduler.stats().pieces_dispatched, static_cast<std::uint64_t>(1));
  CHECK_EQ(scheduler.pending(), static_cast<std::size_t>(0));
  CHECK_EQ(scheduler.inflight_batches(), static_cast<std::size_t>(1));

  scheduler.OnResult(dispatch->token, true, 1000);
  CHECK_EQ(scheduler.stats().completed, static_cast<std::uint64_t>(1));
  CHECK_FALSE(scheduler.Contains(Key{1, 0}));
  CHECK_EQ(scheduler.inflight_batches(), static_cast<std::size_t>(0));
}

// ---------------------------------------------------------------------------
// 2. 组批只取连续片，且不超过 range_batch
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, batches_only_contiguous_pieces) {
  pcdn::Options options;
  options.range_batch = 4;
  pcdn::Scheduler scheduler(options);
  scheduler.AddSource(Peer(kPeerA, 1.0));

  scheduler.DemandRange(7, 0, 6, 0);
  CHECK_EQ(scheduler.pending(), static_cast<std::size_t>(6));

  auto first = scheduler.Next(0);
  CHECK_TRUE(first.has_value());
  CHECK_EQ(first->keys.size(), static_cast<std::size_t>(4));
  CHECK_EQ(first->keys.front().index, static_cast<uvpp::piece::Index>(0));
  CHECK_EQ(first->keys.back().index, static_cast<uvpp::piece::Index>(3));

  auto second = scheduler.Next(0);
  CHECK_TRUE(second.has_value());
  CHECK_EQ(second->keys.size(), static_cast<std::size_t>(2));
  CHECK_EQ(second->keys.front().index, static_cast<uvpp::piece::Index>(4));

  // 缺口打断组批：0、2 之间没有 1，所以第二批只带 1 片。
  pcdn::Scheduler gap_scheduler(options);
  gap_scheduler.AddSource(Peer(kPeerA, 1.0));
  gap_scheduler.Demand(Key{8, 0}, 0);
  gap_scheduler.Demand(Key{8, 2}, 0);
  gap_scheduler.Demand(Key{8, 3}, 0);
  auto gap_first = gap_scheduler.Next(0);
  CHECK_TRUE(gap_first.has_value());
  CHECK_EQ(gap_first->keys.size(), static_cast<std::size_t>(1));
}

// ---------------------------------------------------------------------------
// 3. 同一片在途时重复需求被合并（一片只能有一个 owner）
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, duplicate_demand_while_inflight_is_deduped) {
  pcdn::Scheduler scheduler;
  scheduler.AddSource(Peer(kPeerA, 1.0));

  scheduler.Demand(Key{2, 5}, 0);
  auto dispatch = scheduler.Next(0);
  CHECK_TRUE(dispatch.has_value());

  scheduler.Demand(Key{2, 5}, 10);  // 播放器重试 / 另一个调用方也要同一片
  CHECK_EQ(scheduler.stats().deduped_inflight, static_cast<std::uint64_t>(1));
  CHECK_FALSE(scheduler.Next(10).has_value());  // 不会为它再派一次
  CHECK_EQ(scheduler.stats().dispatched, static_cast<std::uint64_t>(1));

  // 队列里的重复需求同样只排一次。
  scheduler.Demand(Key{2, 6}, 20);
  scheduler.Demand(Key{2, 6}, 30);
  CHECK_EQ(scheduler.stats().deduped_queued, static_cast<std::uint64_t>(1));
  CHECK_EQ(scheduler.pending(), static_cast<std::size_t>(1));
}

// ---------------------------------------------------------------------------
// 4. 失败换源，并排除刚失败的源
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, failed_source_is_excluded_on_retry) {
  pcdn::Scheduler scheduler;
  scheduler.AddSource(Peer(kPeerA, 1.0));
  scheduler.AddSource(Peer(kPeerB, 0.9));

  scheduler.Demand(Key{3, 0}, 0);
  auto first = scheduler.Next(0);
  CHECK_TRUE(first.has_value());
  CHECK_EQ(first->source, kPeerA);

  scheduler.OnResult(first->token, false, 1000);
  CHECK_EQ(scheduler.stats().failed, static_cast<std::uint64_t>(1));
  CHECK_EQ(scheduler.stats().retries, static_cast<std::uint64_t>(1));
  CHECK_EQ(scheduler.pending(), static_cast<std::size_t>(1));

  auto second = scheduler.Next(1000);
  CHECK_TRUE(second.has_value());
  CHECK_EQ(second->source, kPeerB);  // 不再找刚失败的那个
  CHECK_EQ(second->attempt, static_cast<std::uint32_t>(1));

  scheduler.OnResult(second->token, true, 2000);
  CHECK_EQ(scheduler.stats().completed, static_cast<std::uint64_t>(1));
}

// ---------------------------------------------------------------------------
// 5. P2P 全失败：自动回源
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, all_peers_failing_falls_back_to_origin) {
  pcdn::Options options;
  options.max_attempts = 4;
  pcdn::Scheduler scheduler(options);
  scheduler.AddSource(Peer(kPeerA, 1.0));
  scheduler.AddSource(Peer(kPeerB, 0.9));
  scheduler.AddSource(Origin(0.5));

  scheduler.Demand(Key{4, 1}, 0);

  auto first = scheduler.Next(0);
  CHECK_TRUE(first.has_value());
  CHECK_EQ(static_cast<int>(first->kind), static_cast<int>(pcdn::SourceKind::kPeer));
  scheduler.OnResult(first->token, false, 10);

  auto second = scheduler.Next(10);
  CHECK_TRUE(second.has_value());
  CHECK_EQ(static_cast<int>(second->kind), static_cast<int>(pcdn::SourceKind::kPeer));
  CHECK_EQ(second->source, kPeerB);
  scheduler.OnResult(second->token, false, 20);

  // 两个对端都被排除 → 只剩回源，哪怕它的先验分数更低。
  auto third = scheduler.Next(20);
  CHECK_TRUE(third.has_value());
  CHECK_EQ(static_cast<int>(third->kind), static_cast<int>(pcdn::SourceKind::kOrigin));
  CHECK_EQ(third->source, kOrigin);
  CHECK_EQ(scheduler.stats().origin_dispatches, static_cast<std::uint64_t>(1));
  CHECK_TRUE(scheduler.stats().exhaustions >= 1);

  scheduler.OnResult(third->token, true, 30);
  CHECK_EQ(scheduler.stats().completed, static_cast<std::uint64_t>(1));
}

// ---------------------------------------------------------------------------
// 6. 每源在途上限：慢源只给一个槽位，负载自动分散
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, per_source_inflight_cap_spreads_load) {
  pcdn::Scheduler scheduler;
  scheduler.AddSource(Peer(kPeerA, 1.0, /*max_inflight=*/1));
  scheduler.AddSource(Peer(kPeerB, 0.9, /*max_inflight=*/1));

  scheduler.Demand(Key{5, 0}, 0);
  scheduler.Demand(Key{5, 1}, 0);

  auto first = scheduler.Next(0);
  CHECK_TRUE(first.has_value());
  CHECK_EQ(first->source, kPeerA);
  auto second = scheduler.Next(0);
  CHECK_TRUE(second.has_value());
  CHECK_EQ(second->source, kPeerB);  // A 满了，哪怕它分更高

  auto third = scheduler.Next(0);
  CHECK_FALSE(third.has_value());  // 两个源都满
  CHECK_EQ(scheduler.Inflight(kPeerA), static_cast<std::uint32_t>(1));
}

// ---------------------------------------------------------------------------
// 7. 全局在途上限
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, global_inflight_cap_limits_dispatch) {
  pcdn::Options options;
  options.max_inflight = 1;
  options.range_batch = 1;
  pcdn::Scheduler scheduler(options);
  scheduler.AddSource(Peer(kPeerA, 1.0));

  scheduler.Demand(Key{6, 0}, 0);
  scheduler.Demand(Key{6, 1}, 0);
  auto first = scheduler.Next(0);
  CHECK_TRUE(first.has_value());
  CHECK_FALSE(scheduler.Next(0).has_value());

  scheduler.OnResult(first->token, true, 1);
  CHECK_TRUE(scheduler.Next(1).has_value());
}

// ---------------------------------------------------------------------------
// 8. 超时收回：慢源被降权，片换源重派
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, slow_source_times_out_and_the_key_moves) {
  pcdn::Options options;
  options.deadline_nanos = 1000;  // 1 µs，用例里"超时"就是一个数字
  options.range_batch = 1;
  pcdn::Scheduler scheduler(options);
  scheduler.AddSource(Peer(kPeerA, 1.0));
  scheduler.AddSource(Peer(kPeerB, 0.6));

  scheduler.Demand(Key{9, 0}, 0);
  auto stuck = scheduler.Next(0);
  CHECK_TRUE(stuck.has_value());
  CHECK_EQ(stuck->source, kPeerA);

  CHECK_EQ(scheduler.Tick(500), static_cast<std::size_t>(0));  // 还没到
  CHECK_EQ(scheduler.Tick(1000), static_cast<std::size_t>(1));  // 到点了，收回
  CHECK_EQ(scheduler.stats().timeouts, static_cast<std::uint64_t>(1));
  CHECK_EQ(scheduler.inflight_batches(), static_cast<std::size_t>(0));
  CHECK_EQ(scheduler.pending(), static_cast<std::size_t>(1));

  CHECK_TRUE(scheduler.Score(kPeerA) < scheduler.Score(kPeerB));
  auto retry = scheduler.Next(1000);
  CHECK_TRUE(retry.has_value());
  CHECK_EQ(retry->source, kPeerB);

  // 迟到的结果按幂等忽略，不会把已重排的片"完成"掉。
  scheduler.OnResult(stuck->token, true, 1200);
  CHECK_EQ(scheduler.stats().completed, static_cast<std::uint64_t>(0));
  CHECK_TRUE(scheduler.Contains(Key{9, 0}));
}

// ---------------------------------------------------------------------------
// 9. 关掉回源：宁可不服务，也不打源站
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, origin_fallback_can_be_disabled) {
  pcdn::Options options;
  options.origin_fallback = false;
  pcdn::Scheduler scheduler(options);
  scheduler.AddSource(Peer(kPeerA, 1.0));
  scheduler.AddSource(Origin(0.5));

  scheduler.Demand(Key{10, 0}, 0);
  auto first = scheduler.Next(0);
  CHECK_TRUE(first.has_value());
  CHECK_EQ(first->source, kPeerA);
  scheduler.OnResult(first->token, false, 10);

  CHECK_FALSE(scheduler.Next(10).has_value());  // 只剩回源，但回源被关掉
  CHECK_EQ(scheduler.pending(), static_cast<std::size_t>(1));
  CHECK_EQ(scheduler.stats().origin_dispatches, static_cast<std::uint64_t>(0));
}

// ---------------------------------------------------------------------------
// 10. 注销一个源：它手上的在途片立刻回到队列
// ---------------------------------------------------------------------------

UVPP_TEST(pcdn_scheduler, removing_a_source_requeues_its_inflight_keys) {
  pcdn::Scheduler scheduler;
  scheduler.AddSource(Peer(kPeerA, 1.0));
  scheduler.AddSource(Peer(kPeerB, 0.5));

  scheduler.Demand(Key{11, 0}, 0);
  auto dispatch = scheduler.Next(0);
  CHECK_TRUE(dispatch.has_value());
  CHECK_EQ(dispatch->source, kPeerA);

  scheduler.RemoveSource(kPeerA);
  CHECK_EQ(scheduler.sources(), static_cast<std::size_t>(1));
  CHECK_EQ(scheduler.stats().retries, static_cast<std::uint64_t>(1));
  CHECK_EQ(scheduler.pending(), static_cast<std::size_t>(1));
  CHECK_EQ(scheduler.inflight_batches(), static_cast<std::size_t>(0));

  auto again = scheduler.Next(10);
  CHECK_TRUE(again.has_value());
  CHECK_EQ(again->source, kPeerB);

  // 旧 token 的结果不再有任何效果。
  scheduler.OnResult(dispatch->token, true, 20);
  CHECK_EQ(scheduler.stats().completed, static_cast<std::uint64_t>(0));
}

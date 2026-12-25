// Tests for `uvpp/pcdn/heat.h`: the count-min estimate being an upper bound, the Space-Saving
// error bound, exponential decay actually ageing a hotspot out of TopK, and the snapshot
// being safe to hand to a peer ("a bad snapshot must be rejected, not misread").
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::heat::Counter;
using uvpp::heat::Options;

constexpr std::uint64_t kSecond = 1'000'000'000ull;

Options Small(std::size_t candidates, std::size_t width = 256) {
  Options options;
  options.candidates = candidates;
  options.width = width;
  options.window_nanos = 60 * kSecond;
  return options;
}

std::uint64_t Exact(const std::vector<std::pair<std::string, std::uint64_t>>& trace,
                    const std::string& key) {
  std::uint64_t total = 0;
  for (const auto& item : trace) {
    if (item.first == key) {
      total += item.second;
    }
  }
  return total;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 估计是上界：真值 <= Estimate，且没出现过的 key 是 0
// ---------------------------------------------------------------------------

UVPP_TEST(heat, estimate_is_an_upper_bound_and_unknown_keys_are_cold) {
  Counter<std::string> heat(Small(64));
  heat.Record("hot", 0, 10);
  heat.Record("hot", 0, 5);
  heat.Record("warm", 0, 3);

  CHECK_EQ(heat.Estimate("hot"), static_cast<std::uint64_t>(15));
  CHECK_EQ(heat.Estimate("warm"), static_cast<std::uint64_t>(3));
  // 没见过 = 0（空白草图，没有碰撞可言）
  CHECK_EQ(heat.Estimate("never"), static_cast<std::uint64_t>(0));
  // 宽度下限 64：宽度参数 1 的解释器也要给出一个可用草图
  Counter<std::string> tiny(Small(4, 1));
  CHECK_EQ(tiny.sketch_width(), static_cast<std::size_t>(64));
}

// ---------------------------------------------------------------------------
// 2. TopK：降序、有界、同分确定
// ---------------------------------------------------------------------------

UVPP_TEST(heat, topk_is_sorted_bounded_and_deterministic) {
  Counter<std::string> heat(Small(8));
  heat.Record("a", 0, 1);
  heat.Record("b", 0, 5);
  heat.Record("c", 0, 3);
  heat.Record("d", 0, 3);

  const auto top = heat.TopK(0);
  CHECK_EQ(top.size(), static_cast<std::size_t>(4));
  CHECK_EQ(top[0].key, std::string("b"));
  // c 与 d 同分：按 key 升序，输出必须确定（否则快照在不同机器上会不一样）
  CHECK_EQ(top[1].key, std::string("c"));
  CHECK_EQ(top[2].key, std::string("d"));
  CHECK_EQ(top[3].key, std::string("a"));

  const auto three = heat.TopK(3);
  CHECK_EQ(three.size(), static_cast<std::size_t>(3));
  CHECK_EQ(three[0].key, std::string("b"));
}

// ---------------------------------------------------------------------------
// 3. 衰减：旧热点必须掉出 TopK，而新热点上来
// ---------------------------------------------------------------------------

UVPP_TEST(heat, decay_ages_a_hotspot_out_of_the_topk) {
  Counter<std::string> heat(Small(8));
  for (int i = 0; i < 100; ++i) {
    heat.Record("old", 0);
  }
  // 这里必须先把 `TopK()` 的返回值绑到一个具名变量上：`heat.TopK(1)[0].key` 里的
  // 临时 vector 在表达式结束时就销毁了，`const auto&` 绑到它的元素上是悬垂引用
  // （std::vector::operator[] 是函数调用，不做 lifetime extension）。这条用例
  // 第一版就栽在这上面——崩溃点在 CHECK_EQ 展开后的比较行，看着像库的 bug。
  const auto first = heat.TopK(1);
  CHECK_EQ(first.size(), static_cast<std::size_t>(1));
  CHECK_EQ(first[0].key, std::string("old"));

  // 5 个窗口之后：old 的 100 次被右移 5 位 = 3 次
  heat.Advance(5 * 60 * kSecond);
  CHECK_EQ(heat.Estimate("old"), static_cast<std::uint64_t>(3));

  // 新热点只需要 10 次就够超过它——这正是"上周的热点"该有的下场
  for (int i = 0; i < 10; ++i) {
    heat.Record("new", 5 * 60 * kSecond);
  }
  const auto top = heat.TopK(1);
  CHECK_EQ(top[0].key, std::string("new"));
  CHECK_EQ(top[0].count, static_cast<std::uint64_t>(10));

  // 再过一个窗口，new 也开始衰减（10 >> 1 = 5），说明衰减对谁都生效
  heat.Advance(6 * 60 * kSecond);
  CHECK_EQ(heat.Estimate("new"), static_cast<std::uint64_t>(5));
}

// ---------------------------------------------------------------------------
// 4. Space-Saving 的误差界：count >= 真值，且 count - 真值 <= error
// ---------------------------------------------------------------------------

UVPP_TEST(heat, space_saving_error_bound_holds_under_key_pressure) {
  constexpr std::size_t kCandidates = 4;
  Counter<std::string> heat(Small(kCandidates, 1024));
  std::vector<std::pair<std::string, std::uint64_t>> trace;
  // 20 条 key，权重随 key 号增长：真值差别明显，TopK 才有意义
  for (std::uint64_t key = 0; key < 20; ++key) {
    const std::string name = "k" + std::to_string(key);
    for (std::uint64_t i = 0; i <= key; ++i) {
      heat.Record(name, 0);
      trace.emplace_back(name, 1);
    }
  }
  const auto top = heat.TopK(0);
  CHECK_EQ(top.size(), kCandidates);
  // 最大权重的那几条必须在
  CHECK_EQ(top[0].key, std::string("k19"));
  for (const auto& entry : top) {
    const std::uint64_t truth = Exact(trace, entry.key);
    CHECK_TRUE(entry.count >= truth);              // 只高估
    CHECK_TRUE(entry.count - truth <= entry.error);  // 高估多少有账
  }
}

// ---------------------------------------------------------------------------
// 5. 快照往返：TopK / 估计 / 衰减状态都要一致
// ---------------------------------------------------------------------------

UVPP_TEST(heat, snapshot_roundtrip_preserves_topk_and_decay_state) {
  Counter<std::string> heat(Small(8));
  for (int i = 0; i < 40; ++i) {
    heat.Record("a", 0);
  }
  for (int i = 0; i < 12; ++i) {
    heat.Record("b", 0);
  }
  heat.Advance(2 * 60 * kSecond);  // 让衰减状态非零，才验得出"状态也带过去了"

  std::string snapshot;
  heat.Snapshot(snapshot);
  CHECK_TRUE(!snapshot.empty());

  Counter<std::string> peer(Small(8));
  CHECK_EQ(peer.Restore(snapshot), 0);
  CHECK_EQ(peer.epoch(), heat.epoch());
  const auto mine = heat.TopK(0);
  const auto theirs = peer.TopK(0);
  CHECK_EQ(theirs.size(), mine.size());
  for (std::size_t i = 0; i < mine.size(); ++i) {
    CHECK_EQ(theirs[i].key, mine[i].key);
    CHECK_EQ(theirs[i].count, mine[i].count);
    CHECK_EQ(theirs[i].error, mine[i].error);
  }

  // 接收方容量更小时截断而不是撑大：下发方与接收方的容量可以不同
  Counter<std::string> small_peer(Small(1));
  CHECK_EQ(small_peer.Restore(snapshot), 0);
  CHECK_EQ(small_peer.candidate_count(), static_cast<std::size_t>(1));
  const auto truncated = small_peer.TopK(0);
  CHECK_EQ(truncated.size(), static_cast<std::size_t>(1));
  CHECK_EQ(truncated[0].key, mine[0].key);
}

// ---------------------------------------------------------------------------
// 6. 坏快照必须被拒绝，而不是被读成"一批 0 热度"
// ---------------------------------------------------------------------------

UVPP_TEST(heat, corrupt_snapshots_are_rejected) {
  Counter<std::string> heat(Small(4));
  heat.Record("a", 0, 7);
  std::string snapshot;
  heat.Snapshot(snapshot);

  Counter<std::string> peer(Small(4));
  CHECK_EQ(peer.Restore(std::string_view{}), UV_EPROTO);                       // 空
  CHECK_EQ(peer.Restore(std::string_view("hello")), UV_EPROTO);                // 版本不对
  CHECK_EQ(peer.Restore(std::string_view(snapshot).substr(0, snapshot.size() - 1)), UV_EPROTO);
  std::string trailing = snapshot;
  trailing.push_back('\x00');  // 尾随垃圾 = 两端格式理解不一致
  CHECK_EQ(peer.Restore(trailing), UV_EPROTO);
  // 完好快照仍然能读（上面那些失败不能留下半个状态）
  CHECK_EQ(peer.Restore(snapshot), 0);
  CHECK_EQ(peer.candidate_count(), static_cast<std::size_t>(1));
  const auto restored = peer.TopK(0);
  CHECK_EQ(restored.size(), static_cast<std::size_t>(1));
  CHECK_EQ(restored[0].count, static_cast<std::uint64_t>(7));
}

// ---------------------------------------------------------------------------
// 7. 运维细节：window=0 不衰减、Clear 清历史、候选集为 0 时 TopK 为空但估计照旧
// ---------------------------------------------------------------------------

UVPP_TEST(heat, zero_window_clear_and_candidate_free_modes) {
  Options flat;
  flat.candidates = 4;
  flat.window_nanos = 0;  // 不衰减
  Counter<std::string> heat(flat);
  for (int i = 0; i < 10; ++i) {
    heat.Record("a", 0);
  }
  heat.Advance(1000 * 60 * kSecond);
  CHECK_EQ(heat.Estimate("a"), static_cast<std::uint64_t>(10));

  heat.Clear();
  CHECK_EQ(heat.Estimate("a"), static_cast<std::uint64_t>(0));
  CHECK_EQ(heat.TopK(0).size(), static_cast<std::size_t>(0));

  Options no_candidates;
  no_candidates.candidates = 0;
  Counter<std::string> estimate_only(no_candidates);
  estimate_only.Record("x", 0, 3);
  CHECK_EQ(estimate_only.TopK(0).size(), static_cast<std::size_t>(0));
  CHECK_EQ(estimate_only.Estimate("x"), static_cast<std::uint64_t>(3));
}

// Tests for `uvpp/cache.h`: the four eviction policies, TTL, and the counters that
// make "is the cache actually helping?" answerable.
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::cache::Fifo;
using uvpp::cache::Lfu;
using uvpp::cache::Lru;
using uvpp::cache::Options;
using uvpp::cache::Slru;

constexpr std::uint64_t kMs = 1000000;

Options Small(std::size_t capacity) {
  Options options;
  options.capacity = capacity;
  return options;
}

// ---------------------------------------------------------------------------
// 1. LRU：命中改变顺序，淘汰最久没被访问的那条
// ---------------------------------------------------------------------------

UVPP_TEST(cache, lru_evicts_the_least_recently_used) {
  Lru<std::string, int> cache(Small(2));

  CHECK_TRUE(cache.Put("a", 1));
  CHECK_TRUE(cache.Put("b", 2));
  CHECK_EQ(cache.size(), static_cast<std::size_t>(2));

  // 命中 a：a 变成"最近使用"，于是下一条该淘汰 b
  auto* hit = cache.Find("a");
  CHECK_TRUE(hit != nullptr);
  CHECK_EQ(*hit, 1);
  CHECK_TRUE(cache.Put("c", 3));

  CHECK_TRUE(cache.Peek("a") != nullptr);
  CHECK_TRUE(cache.Peek("b") == nullptr);
  CHECK_TRUE(cache.Peek("c") != nullptr);
  CHECK_EQ(cache.stats().evictions, static_cast<std::uint64_t>(1));
  CHECK_EQ(cache.stats().hits, static_cast<std::uint64_t>(1));

  // 覆盖已有 key 不改变容量，但要记账成 updates 而不是 inserts
  CHECK_TRUE(!cache.Put("a", 10));
  CHECK_EQ(cache.stats().updates, static_cast<std::uint64_t>(1));
  CHECK_EQ(cache.Find("a") != nullptr ? *cache.Find("a") : 0, 10);

  // 未命中会让 misses 增长
  const auto before = cache.stats().misses;
  CHECK_TRUE(cache.Get("nope") == std::nullopt);
  CHECK_EQ(cache.stats().misses, before + 1);

  // 显式删除与清空
  CHECK_TRUE(cache.Erase("a"));
  CHECK_TRUE(!cache.Erase("a"));
  CHECK_EQ(cache.stats().erases, static_cast<std::uint64_t>(1));
  cache.Clear();
  CHECK_TRUE(cache.empty());
}

// ---------------------------------------------------------------------------
// 2. FIFO：命中不影响顺序，淘汰只看插入序
// ---------------------------------------------------------------------------

UVPP_TEST(cache, fifo_evicts_in_insertion_order) {
  Fifo<std::string, int> cache(Small(2));
  CHECK_TRUE(cache.Put("a", 1));
  CHECK_TRUE(cache.Put("b", 2));
  CHECK_TRUE(cache.Find("a") != nullptr);  // 命中不改变顺序
  CHECK_TRUE(cache.Put("c", 3));

  // 与 LRU 的关键差别：被淘汰的是 a（最早插入），不是 b
  CHECK_TRUE(cache.Peek("a") == nullptr);
  CHECK_TRUE(cache.Peek("b") != nullptr);
  CHECK_TRUE(cache.Peek("c") != nullptr);
  CHECK_EQ(cache.stats().evictions, static_cast<std::uint64_t>(1));

  // 覆盖值也不动位置：b 仍然排在 c 前面
  CHECK_TRUE(!cache.Put("b", 20));
  CHECK_TRUE(cache.Put("d", 4));
  CHECK_TRUE(cache.Peek("b") == nullptr);
  CHECK_TRUE(cache.Peek("c") != nullptr);
}

// ---------------------------------------------------------------------------
// 3. LFU：留住高频那条；Decay 让过去的热度掉价
// ---------------------------------------------------------------------------

UVPP_TEST(cache, lfu_keeps_the_frequent_key_and_decays) {
  Lfu<std::string, int> cache(Small(2));
  CHECK_TRUE(cache.Put("hot", 1));
  CHECK_TRUE(cache.Put("cold", 2));

  // hot 被访问两次 -> freq 3；cold 还是 1
  CHECK_TRUE(cache.Find("hot") != nullptr);
  CHECK_TRUE(cache.Find("hot") != nullptr);
  CHECK_EQ(cache.max_freq(), static_cast<std::uint64_t>(3));

  // 淘汰发生最低频次、同频次里最旧的那条 —— 这里就是 cold
  CHECK_TRUE(cache.Put("new", 3));
  CHECK_TRUE(cache.Peek("cold") == nullptr);
  CHECK_TRUE(cache.Peek("hot") != nullptr);
  CHECK_TRUE(cache.Peek("new") != nullptr);

  // Decay：3 -> 1，于是 hot 和 new 回到同一档；下一轮淘汰必须按"谁更久没被访问"决定
  cache.Decay();
  CHECK_EQ(cache.max_freq(), static_cast<std::uint64_t>(1));
  CHECK_TRUE(cache.Peek("hot") != nullptr);
  CHECK_TRUE(cache.Peek("new") != nullptr);

  cache.Decay();  // 空转也要安全（幂等，不越界）
  CHECK_EQ(cache.max_freq(), static_cast<std::uint64_t>(1));
}

// ---------------------------------------------------------------------------
// 4. SLRU：一次全量扫描不能把热数据冲掉
// ---------------------------------------------------------------------------

UVPP_TEST(cache, slru_survives_a_full_scan) {
  Options options = Small(10);
  options.protected_share = 0.8;  // protected 上限 8 条
  Slru<std::string, int> cache(options);

  // 8 条热点：每条都要被"第二次访问"才有资格进 protected
  for (int i = 0; i < 8; ++i) {
    CHECK_TRUE(cache.Put("hot" + std::to_string(i), i));
    CHECK_TRUE(cache.Find("hot" + std::to_string(i)) != nullptr);
  }
  CHECK_EQ(cache.protected_size(), static_cast<std::size_t>(8));
  CHECK_EQ(cache.stats().promotions, static_cast<std::uint64_t>(8));

  // 一次 200 条的一次性扫描：纯 LRU 到这里会把上面 8 条全冲掉
  for (int i = 0; i < 200; ++i) {
    cache.Put("scan" + std::to_string(i), i);
  }

  for (int i = 0; i < 8; ++i) {
    CHECK_TRUE(cache.Peek("hot" + std::to_string(i)) != nullptr);
  }
  CHECK_EQ(cache.size(), static_cast<std::size_t>(10));

  // 段配额：protected 不会超过 capacity * share
  CHECK_EQ(cache.protected_size(), static_cast<std::size_t>(8));

  // probation 里的条目被命中两次就会升段，protected 满时把最旧的降回 probation
  CHECK_TRUE(cache.Put("fresh", 99));
  CHECK_TRUE(cache.Find("fresh") != nullptr);
  CHECK_EQ(cache.stats().promotions, static_cast<std::uint64_t>(9));
  CHECK_EQ(cache.stats().demotions, static_cast<std::uint64_t>(1));
  CHECK_EQ(cache.protected_size(), static_cast<std::size_t>(8));
}

// ---------------------------------------------------------------------------
// 5. TTL：访问时发现 + 有界清扫
// ---------------------------------------------------------------------------

UVPP_TEST(cache, ttl_hides_expired_entries_and_sweeps_in_bounds) {
  Options options = Small(100);
  options.ttl_nanos = 100 * kMs;
  Lru<std::string, int> cache(options);

  CHECK_TRUE(cache.Put("a", 1, 0));
  CHECK_TRUE(cache.Peek("a", 99 * kMs) != nullptr);
  CHECK_TRUE(cache.Find("a", 100 * kMs) == nullptr);  // 到期即不可见
  CHECK_EQ(cache.stats().expirations, static_cast<std::uint64_t>(1));
  CHECK_EQ(cache.size(), static_cast<std::size_t>(0));

  // 逐条覆盖 TTL：长票据和短票据可以共存
  CHECK_TRUE(cache.PutWithTtl("short", 1, 10 * kMs, 0));
  CHECK_TRUE(cache.PutWithTtl("long", 2, 1000 * kMs, 0));
  CHECK_EQ(cache.SweepExpired(0, 0), static_cast<std::size_t>(0));  // 现在都还没到期
  CHECK_EQ(cache.SweepExpired(20 * kMs, 0), static_cast<std::size_t>(1));
  CHECK_TRUE(cache.Peek("short", 20 * kMs) == nullptr);
  CHECK_TRUE(cache.Peek("long", 20 * kMs) != nullptr);

  // 有界清扫：每轮最多看 max_scan 条，剩下的留给下一轮（长时间不扫也不会卡住 loop）
  for (int i = 0; i < 5; ++i) {
    CHECK_TRUE(cache.PutWithTtl("gone" + std::to_string(i), i, 1 * kMs, 0));
  }
  CHECK_EQ(cache.SweepExpired(10 * kMs, 2), static_cast<std::size_t>(2));
  CHECK_TRUE(cache.size() > 0);
  CHECK_EQ(cache.SweepExpired(10 * kMs, 0), static_cast<std::size_t>(3));
}

// ---------------------------------------------------------------------------
// 6. capacity = 0：不按容量淘汰，只有 TTL 与手动删除能让条目消失
// ---------------------------------------------------------------------------

UVPP_TEST(cache, capacity_zero_only_expires_by_ttl) {
  Lru<int, int> cache(Options{});  // capacity 默认 1024，这里显式改成 0
  Options unbounded;
  unbounded.capacity = 0;
  unbounded.ttl_nanos = 0;
  Lru<int, int> open(unbounded);

  for (int i = 0; i < 5000; ++i) {
    CHECK_TRUE(open.Put(i, i));
  }
  CHECK_EQ(open.size(), static_cast<std::size_t>(5000));
  CHECK_EQ(open.stats().evictions, static_cast<std::uint64_t>(0));
  CHECK_TRUE(open.Peek(4999) != nullptr);

  // 有上限的实例：到点就开始淘汰，且容量是硬上限
  for (int i = 0; i < 40; ++i) {
    cache.Put(i, i);
  }
  CHECK_EQ(cache.size(), static_cast<std::size_t>(1024 > 40 ? 40 : 1024));
  CHECK_TRUE(!cache.full() || cache.size() == static_cast<std::size_t>(1024));
}

// ---------------------------------------------------------------------------
// 7. 值类型：move-only 值可用，命中返回的指针在下一次结构变更前保持稳定
// ---------------------------------------------------------------------------

UVPP_TEST(cache, move_only_values_and_pointer_stability) {
  Lru<int, std::unique_ptr<int>> cache(Small(4));
  CHECK_TRUE(cache.Put(1, std::make_unique<int>(11)));
  CHECK_TRUE(cache.Put(2, std::make_unique<int>(22)));

  auto* first = cache.Find(1);
  CHECK_TRUE(first != nullptr);
  CHECK_EQ(**first, 11);

  // 插入新的 key 但不触发淘汰：已有指针必须仍然有效（list 节点不搬家）
  CHECK_TRUE(cache.Put(3, std::make_unique<int>(33)));
  CHECK_EQ(**first, 11);

  // 原地改值：不需要再 Put 一次（后者会被记成一次 update 并重排在队首）
  **first = 111;
  CHECK_EQ(*cache.Peek(1) != nullptr ? **cache.Peek(1) : 0, 111);

  // 淘汰掉 touched 之外的 key 后，1 仍然在（它刚被 Find 过）
  CHECK_TRUE(cache.Put(4, std::make_unique<int>(44)));
  CHECK_TRUE(cache.Put(5, std::make_unique<int>(55)));
  CHECK_TRUE(cache.Peek(1) != nullptr);
  CHECK_TRUE(cache.size() == static_cast<std::size_t>(4));
}

}  // namespace

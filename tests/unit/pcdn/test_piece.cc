// Tests for `uvpp/pcdn/piece.h`: the byte/count dual budget, cascading group erase, and the
// prefetch planner's three promises ("only sequential reads prefetch", "prefetch yields to
// demand", "a failure must not disturb the sequential cursor").
//
// SPDX-License-Identifier: MIT

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include <uvpp/observability/metrics.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::piece::Blob;
using uvpp::piece::Cache;
using uvpp::piece::CacheOptions;
using uvpp::piece::Key;
using uvpp::piece::Reader;
using uvpp::piece::ReaderOptions;

Blob Bytes(std::size_t size, std::byte value = std::byte{0xAB}) {
  return Blob(size, value);
}

CacheOptions Pieces(std::size_t pieces) {
  CacheOptions options;
  options.pieces = pieces;
  options.bytes = 0;  // 只按条数，先把两套预算分开验
  return options;
}

CacheOptions BytesOnly(std::uint64_t bytes) {
  CacheOptions options;
  options.pieces = 0;
  options.bytes = bytes;
  return options;
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 基本读写 + LRU：命中提权，超条数淘汰最久未用
// ---------------------------------------------------------------------------

UVPP_TEST(piece, cache_lru_hit_promotes_and_count_budget_evicts) {
  Cache cache(Pieces(2));
  const Blob a = Bytes(4, std::byte{1});
  const Blob b = Bytes(4, std::byte{2});
  const Blob c = Bytes(4, std::byte{3});
  CHECK_TRUE(cache.Put(Key{1, 0}, a));
  CHECK_TRUE(cache.Put(Key{1, 1}, b));
  CHECK_EQ(cache.size(), static_cast<std::size_t>(2));

  // 命中 0 之后，最久未用的是 1
  CHECK_TRUE(cache.Find(Key{1, 0}) != nullptr);
  CHECK_TRUE(cache.Put(Key{1, 2}, c));
  CHECK_TRUE(cache.Peek(Key{1, 0}) != nullptr);
  CHECK_TRUE(cache.Peek(Key{1, 1}) == nullptr);
  CHECK_TRUE(cache.Peek(Key{1, 2}) != nullptr);
  CHECK_EQ(cache.stats().evictions, static_cast<std::uint64_t>(1));
  CHECK_EQ(cache.stats().hits, static_cast<std::uint64_t>(1));
  CHECK_EQ(cache.stats().misses, static_cast<std::uint64_t>(0));
  // Peek 不计命中：上面两次 Peek 之后命中数仍然是 1
  CHECK_TRUE(cache.Find(Key{9, 9}) == nullptr);
  CHECK_EQ(cache.stats().misses, static_cast<std::uint64_t>(1));
}

// ---------------------------------------------------------------------------
// 2. 字节预算：evicted_bytes / bytes_resident 与实际淘汰一致
// ---------------------------------------------------------------------------

UVPP_TEST(piece, cache_byte_budget_accounts_evicted_and_resident_bytes) {
  Cache cache(BytesOnly(250));
  const Blob piece = Bytes(100);
  CHECK_TRUE(cache.Put(Key{1, 0}, piece));
  CHECK_TRUE(cache.Put(Key{1, 1}, piece));
  CHECK_EQ(cache.bytes(), static_cast<std::uint64_t>(200));
  CHECK_TRUE(cache.Put(Key{1, 2}, piece));  // 300 > 250 → 淘汰最久未用的 0
  CHECK_EQ(cache.bytes(), static_cast<std::uint64_t>(200));
  CHECK_EQ(cache.stats().evicted_bytes, static_cast<std::uint64_t>(100));
  CHECK_TRUE(cache.Peek(Key{1, 0}) == nullptr);

  // 覆盖同一片：字节账目要"先减后加"，不能累加
  CHECK_TRUE(cache.Put(Key{1, 1}, Bytes(50)));
  CHECK_EQ(cache.bytes(), static_cast<std::uint64_t>(150));
  CHECK_EQ(cache.stats().updates, static_cast<std::uint64_t>(1));

  // 单片比整个字节预算还大：收下它，然后把别人全淘汰
  CHECK_TRUE(cache.Put(Key{1, 3}, Bytes(240)));
  CHECK_EQ(cache.size(), static_cast<std::size_t>(1));
  CHECK_EQ(cache.bytes(), static_cast<std::uint64_t>(240));
  CHECK_EQ(cache.stats().rejected_too_large, static_cast<std::uint64_t>(0));
}

// ---------------------------------------------------------------------------
// 3. 单片上限：拒收，且不引发一次全局淘汰
// ---------------------------------------------------------------------------

UVPP_TEST(piece, cache_rejects_an_oversized_piece_without_evicting_anything) {
  CacheOptions options = Pieces(8);
  options.max_piece_bytes = 16;
  Cache cache(options);
  CHECK_TRUE(cache.Put(Key{1, 0}, Bytes(16)));
  const std::uint64_t before_bytes = cache.bytes();

  CHECK_FALSE(cache.Put(Key{1, 1}, Bytes(17)));
  CHECK_EQ(cache.stats().rejected_too_large, static_cast<std::uint64_t>(1));
  CHECK_EQ(cache.size(), static_cast<std::size_t>(1));
  CHECK_EQ(cache.bytes(), before_bytes);
  CHECK_EQ(cache.stats().evictions, static_cast<std::uint64_t>(0));

  // 预算全为 0 = 什么都不收（而不是"无上限"：分片缓存必须显式给预算）
  CacheOptions nothing;
  nothing.pieces = 0;
  nothing.bytes = 0;
  Cache closed(nothing);
  CHECK_FALSE(closed.Put(Key{1, 0}, Bytes(1)));
}

// ---------------------------------------------------------------------------
// 4. 按块级联删除：只删这个块的片，别块的片一片不动
// ---------------------------------------------------------------------------

UVPP_TEST(piece, cache_erase_group_is_cascading_and_scoped) {
  Cache cache(Pieces(16));
  for (uvpp::piece::Index index = 0; index < 4; ++index) {
    CHECK_TRUE(cache.Put(Key{100, index}, Bytes(8)));
    CHECK_TRUE(cache.Put(Key{200, index}, Bytes(8)));
  }
  CHECK_EQ(cache.GroupSize(100), static_cast<std::size_t>(4));
  CHECK_EQ(cache.GroupSize(200), static_cast<std::size_t>(4));

  CHECK_EQ(cache.EraseGroup(100), static_cast<std::size_t>(4));
  CHECK_EQ(cache.GroupSize(100), static_cast<std::size_t>(0));
  CHECK_EQ(cache.GroupSize(200), static_cast<std::size_t>(4));
  CHECK_EQ(cache.stats().group_erases, static_cast<std::uint64_t>(1));
  CHECK_EQ(cache.stats().pieces_erased, static_cast<std::uint64_t>(4));
  CHECK_TRUE(cache.Peek(Key{200, 3}) != nullptr);
  // 重复删同一个块：0，而不是报错
  CHECK_EQ(cache.EraseGroup(100), static_cast<std::size_t>(0));

  // 删到块空了之后 GroupSize 自动消失，重新写回同一块也没问题
  CHECK_TRUE(cache.Put(Key{100, 0}, Bytes(8)));
  CHECK_EQ(cache.GroupSize(100), static_cast<std::size_t>(1));
  CHECK_TRUE(cache.Erase(Key{100, 0}));
  CHECK_EQ(cache.GroupSize(100), static_cast<std::size_t>(0));
  CHECK_FALSE(cache.Erase(Key{100, 0}));

  cache.Clear();
  CHECK_EQ(cache.size(), static_cast<std::size_t>(0));
  CHECK_EQ(cache.bytes(), static_cast<std::uint64_t>(0));
}

// ---------------------------------------------------------------------------
// 5. 顺序访问：预读窗口按 max_inflight 铺满，且不重复要已经在缓存的片
// ---------------------------------------------------------------------------

UVPP_TEST(piece, reader_prefetches_a_window_on_sequential_access) {
  Cache cache(Pieces(64));
  ReaderOptions options;
  options.preread = 3;
  options.max_inflight = 8;
  Reader reader(cache, options);
  const Blob piece = Bytes(8);

  auto plan = reader.Begin(7, 0);
  CHECK_TRUE(plan.data == nullptr);
  // 需求 + 3 片预读
  CHECK_EQ(plan.fetch.size(), static_cast<std::size_t>(4));
  CHECK_TRUE(plan.fetch[0] == (Key{7, 0}));
  CHECK_TRUE(plan.fetch[1] == (Key{7, 1}));
  for (const Key& key : plan.fetch) {
    CHECK_TRUE(reader.OnFetched(key.group, key.index, piece));
  }
  CHECK_EQ(reader.inflight(), static_cast<std::size_t>(0));

  // 第 1 片已经在缓存里（上一轮预读带回来的）：命中，且不再要预读 2..4 之外的
  auto second = reader.Begin(7, 1);
  CHECK_TRUE(second.data != nullptr);
  CHECK_EQ(second.fetch.size(), static_cast<std::size_t>(0));
  CHECK_FALSE(second.random_mode);
}

// ---------------------------------------------------------------------------
// 6. 随机访问：不预读；连续随机进入随机模式并可被顺序访问解除
// ---------------------------------------------------------------------------

UVPP_TEST(piece, reader_suppresses_prefetch_when_access_is_random) {
  Cache cache(Pieces(64));
  ReaderOptions options;
  options.preread = 4;
  options.max_inflight = 8;
  options.random_after = 1;  // 一次非顺序就切随机模式
  Reader reader(cache, options);
  const Blob piece = Bytes(8);

  auto first = reader.Begin(7, 0);   // 冷启动：没有游标，算非顺序
  CHECK_TRUE(first.random_mode);
  CHECK_EQ(first.fetch.size(), static_cast<std::size_t>(1));  // 只有需求，没有预读
  reader.OnFetched(7, 0, piece);
  CHECK_EQ(reader.stats().preread_suppressed, static_cast<std::uint64_t>(1));

  // seek 到别处：随机模式下仍然只有需求
  auto seek = reader.Begin(7, 40);
  CHECK_TRUE(seek.random_mode);
  CHECK_EQ(seek.fetch.size(), static_cast<std::size_t>(1));
  reader.OnFetched(7, 40, piece);

  // 回到顺序：41 是 40 的下一片 → 退出随机模式并预读
  auto back = reader.Begin(7, 41);
  CHECK_FALSE(back.random_mode);
  CHECK_TRUE(back.fetch.size() > 1);
}

// ---------------------------------------------------------------------------
// 7. 预读给需求让路 + 在途去重
// ---------------------------------------------------------------------------

UVPP_TEST(piece, reader_prefetch_yields_to_demand_and_dedupes_inflight) {
  Cache cache(Pieces(64));
  ReaderOptions options;
  options.preread = 8;
  options.max_inflight = 2;  // 在途只能有 2 条：需求 + 1 片预读
  Reader reader(cache, options);
  const Blob piece = Bytes(8);

  auto plan = reader.Begin(1, 0);
  CHECK_EQ(plan.fetch.size(), static_cast<std::size_t>(2));
  CHECK_EQ(reader.stats().preread, static_cast<std::uint64_t>(1));
  CHECK_EQ(reader.stats().preread_dropped, static_cast<std::uint64_t>(1));

  // 同一个片再要一次：还在途，不重复发起
  auto again = reader.Begin(1, 0);
  CHECK_TRUE(again.data == nullptr);
  CHECK_EQ(again.fetch.size(), static_cast<std::size_t>(0));
  CHECK_EQ(reader.stats().deduped, static_cast<std::uint64_t>(1));

  reader.OnFetched(1, 0, piece);
  reader.OnFetched(1, 1, piece);
  CHECK_EQ(reader.inflight(), static_cast<std::size_t>(0));
}

// ---------------------------------------------------------------------------
// 8. 失败不推进游标：重试同一片仍按顺序处理，预读窗口不会被打乱
// ---------------------------------------------------------------------------

UVPP_TEST(piece, reader_failure_keeps_the_sequential_cursor) {
  Cache cache(Pieces(64));
  ReaderOptions options;
  options.preread = 2;
  options.max_inflight = 8;
  Reader reader(cache, options);
  const Blob piece = Bytes(8);

  auto plan = reader.Begin(3, 10);
  CHECK_EQ(plan.fetch.size(), static_cast<std::size_t>(3));  // 需求 10 + 预读 11、12
  // 需求与预读全部失败：每一条都要报告，否则在途表会漏项（这正是"由调用方
  // 决定是否放弃预读"的代价——拿到的 fetch 列表必须逐条回执）。
  for (const Key& key : plan.fetch) {
    reader.OnFailed(key.group, key.index);
  }
  CHECK_EQ(reader.stats().failures, static_cast<std::uint64_t>(3));
  CHECK_EQ(reader.inflight(), static_cast<std::size_t>(0));

  // 重试 10：它仍然是"9 的下一片"吗？不是（上一次是 10），但游标没被推进，
  // 所以下一次 11 仍然算顺序访问，预读照常。
  auto retry = reader.Begin(3, 10);
  CHECK_TRUE(retry.data == nullptr);
  reader.OnFetched(3, 10, piece);
  auto next = reader.Begin(3, 11);
  CHECK_FALSE(next.random_mode);
  CHECK_TRUE(next.fetch.size() > 1);
}

// ---------------------------------------------------------------------------
// 9. 末片不越界：预读窗口在 uint32 序号上不回绕
// ---------------------------------------------------------------------------

UVPP_TEST(piece, reader_prefetch_stops_at_the_last_index) {
  Cache cache(Pieces(64));
  ReaderOptions options;
  options.preread = 4;
  Reader reader(cache, options);

  // 从 2^32-2 开始：只能预读 2^32-1 这一片，再往前就必须停（回绕到第 0 片是错的）。
  const auto max = std::numeric_limits<uvpp::piece::Index>::max();
  auto plan = reader.Begin(1, max - 1);
  CHECK_EQ(plan.fetch.size(), static_cast<std::size_t>(2));
  CHECK_EQ(plan.fetch[0].index, max - 1);
  CHECK_EQ(plan.fetch[1].index, max);
  CHECK_EQ(reader.inflight(), static_cast<std::size_t>(2));

  // 末片本身：没有可预读的下一片，也不产生回绕的请求。
  Reader fresh(cache, options);
  auto last = fresh.Begin(2, std::numeric_limits<uvpp::piece::Index>::max());
  CHECK_EQ(last.fetch.size(), static_cast<std::size_t>(1));
  CHECK_EQ(fresh.stats().preread_dropped, static_cast<std::uint64_t>(0));
}

#if UVPP_HAS_METRICS
UVPP_TEST(piece, cache_updates_core_metrics_on_hit_miss_eviction_and_erase) {
  uvpp::metrics::Registry registry;
  const auto& core = registry.core();
  CacheOptions options = Pieces(2);
  options.metrics = &core;
  Cache cache(options);

  const Blob piece = Bytes(10);
  CHECK_TRUE(cache.Put(Key{1, 0}, piece));
  CHECK_EQ(core.cache_resident_bytes->value(), std::int64_t{10});
  CHECK_TRUE(cache.Put(Key{1, 1}, piece));
  CHECK_EQ(core.cache_resident_bytes->value(), std::int64_t{20});

  CHECK_TRUE(cache.Find(Key{1, 0}) != nullptr);
  CHECK_TRUE(cache.Find(Key{9, 9}) == nullptr);
  CHECK_EQ(core.cache_hits->value(), std::uint64_t{1});
  CHECK_EQ(core.cache_misses->value(), std::uint64_t{1});

  CHECK_TRUE(cache.Put(Key{1, 2}, piece));  // 淘汰最久未用的 {1,1}
  CHECK_EQ(core.cache_evictions->value(), std::uint64_t{1});
  CHECK_EQ(core.cache_resident_bytes->value(), std::int64_t{20});

  CHECK_TRUE(cache.Erase(Key{1, 0}));
  CHECK_EQ(core.cache_resident_bytes->value(), std::int64_t{10});
  CHECK_TRUE(cache.EraseGroup(1) >= 1);
  CHECK_EQ(core.cache_resident_bytes->value(), std::int64_t{0});

  CHECK_TRUE(cache.Put(Key{2, 0}, piece));
  cache.Clear();
  CHECK_EQ(core.cache_resident_bytes->value(), std::int64_t{0});
  CHECK_EQ(cache.stats().hits, core.cache_hits->value());
  CHECK_EQ(cache.stats().misses, core.cache_misses->value());
  CHECK_EQ(cache.stats().evictions, core.cache_evictions->value());
}
#endif  // UVPP_HAS_METRICS

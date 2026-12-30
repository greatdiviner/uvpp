// uvpp - pcdn::heat::RedisHeatStaging：热度汇聚的 Redis 暂存 / 窗口 / TopN 投影（S4）。
//
// SPDX-License-Identifier: MIT
//
// 键计划（`<p>` = `AggregatorOptions::key_prefix`，默认 `uvpp:heat`；`<lp>` = `lock_prefix`，
// 默认 `lock:heat`；`<s>` = 分片号十进制）：
//
//   <p>:dedup:{node_id}:{epoch}     SET    — 去重 seq 集合（`SADD` + `PEXPIRE` dedup_ttl_ms）
//   <p>:in:{s}:{key}                HASH   — 暂存增量 `hits` / `bytes`（`HINCRBY`，带 TTL）
//   <p>:ink:{s}                     SET    — 暂存索引（哪些 key 有待排空增量）
//   <p>:z:{60s|300s|3600s}:{s}      ZSET   — 三个衰减窗口，score = 定点热度分（整数）
//   <p>:meta:{s}                    HASH   — `t60/t300/t3600/top/rollup`（分片时钟，ms）
//   <p>:top:{s}                     ZSET   — TopN 投影（容量 `top_n_per_shard`）
//   <p>:bkt:{s}                     HASH   — 当前 5 分钟桶的 key→bytes 累计（不衰减）
//   <lp>:<s>                        STRING — 分片单写者锁（`SET 1 NX PX lock_ttl_ms`）
//
// 与 PLAN §4.1 的两处差异（落地记录里写明）：
//   1. 暂存键按分片带前缀（`in:{s}:{key}`）：`lock:heat:{s}` 是分片锁，写者按分片推进，
//      键名带分片号才与锁的作用域一致；`key` 本体仍是规范热度键文本，不改口径。
//   2. 窗口分数是整数定点（1 hit = `kScoreScale` 分），不是浮点：衰减就是右移，
//      两个实现（内存 / Redis）逐位一致，测试可断言精确值。
//
// 只在 `UVPP_HAS_REDIS=1` 时可见/编译。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/heat_aggregate.h>
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/store/redis/redis_resp.h>

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace heat {

// ---------------------------------------------------------------------------
// 键计划（纯函数，单测直接断言字符串）
// ---------------------------------------------------------------------------

UVPP_API std::string HeatDedupKey(std::string_view prefix, std::string_view node_id,
                                  std::uint64_t epoch);
UVPP_API std::string HeatStageKey(std::string_view prefix, std::uint32_t shard,
                                  std::string_view key_text);
UVPP_API std::string HeatStageIndexKey(std::string_view prefix, std::uint32_t shard);
UVPP_API std::string HeatWindowKey(std::string_view prefix, HeatWindow window,
                                   std::uint32_t shard);
UVPP_API std::string HeatMetaKey(std::string_view prefix, std::uint32_t shard);
UVPP_API std::string HeatTopKey(std::string_view prefix, std::uint32_t shard);
UVPP_API std::string HeatBucketBytesKey(std::string_view prefix, std::uint32_t shard);
UVPP_API std::string HeatLockKey(std::string_view lock_prefix, std::uint32_t shard);

/// 最窄执行端口：单条 + pipeline（与 `pcdn::resource::IndexRedisExecutor` 同形）。
/// 生产实现是 `ClientHeatRedisExecutor`；测试用进程内假件直接回 `Reply`。
class UVPP_API HeatRedisExecutor {
 public:
  virtual ~HeatRedisExecutor() = default;
  virtual Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) = 0;
  /// 逐条 outcome；`outcome.error != 0` 表示该条没拿到最终回复（`reply` 无意义）。
  virtual Task<Result<std::vector<store::redis::CommandOutcome>>> Pipeline(
      std::span<const store::redis::Command> commands) = 0;
};

/// 生产实现：包一个 `store::redis::Client`。
class UVPP_API ClientHeatRedisExecutor final : public HeatRedisExecutor {
 public:
  explicit ClientHeatRedisExecutor(std::shared_ptr<store::redis::Client> client)
      : client_(std::move(client)) {}
  Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) override;
  Task<Result<std::vector<store::redis::CommandOutcome>>> Pipeline(
      std::span<const store::redis::Command> commands) override;

 private:
  std::shared_ptr<store::redis::Client> client_;
};

/// Redis 实现。语义与 `MemoryHeatStaging` 逐项对齐（同一套命令序列在假 Redis 上可断言）。
class UVPP_API RedisHeatStaging final : public HeatStaging {
 public:
  /// `executor` 为空或 `options.Validate()` 失败返回错误。
  static Result<std::shared_ptr<RedisHeatStaging>> Create(
      std::shared_ptr<HeatRedisExecutor> executor, AggregatorOptions options = {});

  Task<Result<bool>> MarkReport(std::string_view node_id, std::uint64_t epoch,
                                std::uint64_t seq, std::uint32_t ttl_ms,
                                std::uint64_t now_unix_ms) override;
  Task<Result<void>> UnmarkReport(std::string_view node_id, std::uint64_t epoch,
                                  std::uint64_t seq) override;
  Task<Result<void>> Stage(std::uint32_t shard, std::span<const StagedDelta> deltas,
                           std::uint32_t ttl_ms, std::uint64_t now_unix_ms) override;
  Task<Result<std::vector<StagedDelta>>> Drain(std::uint32_t shard) override;
  Task<Result<std::vector<WindowItem>>> WindowAll(HeatWindow window, std::uint32_t shard) override;
  Task<Result<void>> WindowAdd(HeatWindow window, std::uint32_t shard,
                               std::span<const WindowDelta> deltas) override;
  Task<Result<void>> WindowSet(HeatWindow window, std::uint32_t shard,
                               std::span<const WindowDelta> updates) override;
  Task<Result<ShardMeta>> Meta(std::uint32_t shard) override;
  Task<Result<void>> SetMeta(std::uint32_t shard, const ShardMeta& meta) override;
  Task<Result<void>> SetTop(std::uint32_t shard, std::span<const WindowItem> entries) override;
  Task<Result<std::vector<WindowItem>>> GetTop(std::uint32_t shard) override;
  Task<Result<void>> AddBucketBytes(std::uint32_t shard,
                                    std::span<const StagedDelta> deltas) override;
  Task<Result<std::vector<WindowItem>>> TakeBucketBytes(std::uint32_t shard) override;
  Task<Result<bool>> TryLock(std::uint32_t shard, std::uint32_t ttl_ms,
                             std::uint64_t now_unix_ms) override;
  Task<Result<void>> Unlock(std::uint32_t shard) override;

  const std::string& key_prefix() const noexcept { return prefix_; }
  const std::string& lock_prefix() const noexcept { return lock_prefix_; }

 private:
  RedisHeatStaging(std::shared_ptr<HeatRedisExecutor> executor, AggregatorOptions options);

  Task<Result<void>> RunChecked(std::span<const store::redis::Command> commands);

  std::shared_ptr<HeatRedisExecutor> executor_;
  AggregatorOptions options_;
  std::string prefix_;
  std::string lock_prefix_;
};

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
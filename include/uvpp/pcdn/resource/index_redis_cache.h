// uvpp - pcdn::resource::RedisIndexCache：资源索引的 Redis 投影（S3）。
//
// SPDX-License-Identifier: MIT
//
// 键计划（`<prefix>` = `IndexOptions::key_prefix`，默认 `uvpp:index`）：
//
//   <prefix>:b:{group}       SET  — 块的副本节点集（`SADD` / `SREM` / `SMEMBERS`）
//   <prefix>:bf:{file_hex}   HASH — 文件块 → group（`HSET` + `PEXPIRE`）
//   <prefix>:lease:{node_id} ZSET — member = `<file_hex>.<block_id>`，score = 到期 ms
//   <prefix>:miss:{file_hex} STRING — 负缓存（`SET ... PX`）
//
// 与规划文本（PLAN §4.1）的两处差异，都在落地记录里写明：
//   1. **不加 hash tag `{file_id}`**：`b:{group}` 被不同文件共用，加 `{file}` 会把
//      同一个副本集撕成 N 个 key；批量一律逐 key pipeline，也不需要同 slot。
//   2. `bf:{file}` 的"过期"交给 Redis 原生 `PEXPIRE`（内存实现用逻辑时间模拟淘汰）；
//      租约永远**读时判断**（`ZSCORE > now`），Redis 里的 lease 分数可能比权威新也可能旧。
//
// 只在 `UVPP_HAS_REDIS=1` 时可见/编译。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/index_service.h>
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/store/redis/redis_resp.h>

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace resource {

/// 最窄执行端口：单条 + pipeline。生产实现是 `ClientIndexRedisExecutor`；
/// 测试用一个进程内假件直接回 `Reply`，不需要真 Redis。
class UVPP_API IndexRedisExecutor {
 public:
  virtual ~IndexRedisExecutor() = default;
  virtual Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) = 0;
  /// 逐条 outcome；`outcome.error != 0` 表示该条没拿到最终回复（`reply` 无意义）。
  virtual Task<Result<std::vector<store::redis::CommandOutcome>>> Pipeline(
      std::span<const store::redis::Command> commands) = 0;
};

/// 生产实现：包一个 `store::redis::Client`（`Execute` 借一次连接，`Pipeline` 批量走一条）。
class UVPP_API ClientIndexRedisExecutor final : public IndexRedisExecutor {
 public:
  explicit ClientIndexRedisExecutor(std::shared_ptr<store::redis::Client> client)
      : client_(std::move(client)) {}
  Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) override;
  Task<Result<std::vector<store::redis::CommandOutcome>>> Pipeline(
      std::span<const store::redis::Command> commands) override;

 private:
  std::shared_ptr<store::redis::Client> client_;
};

/// Redis 投影实现。语义与 `MemoryIndexCache` 对齐：写投影可失败（由服务层计数降级），
/// 读时过滤租约。
class UVPP_API RedisIndexCache final : public IndexCache {
 public:
  /// `executor` 为空或 `options.Validate()` 失败返回错误。
  static Result<std::shared_ptr<RedisIndexCache>> Create(
      std::shared_ptr<IndexRedisExecutor> executor, IndexOptions options = {});

  Task<Result<void>> Project(std::string_view node_id, const Digest& file,
                             std::span<const ProjectItem> items,
                             std::uint64_t lease_expire_unix_ms,
                             std::uint32_t file_index_ttl_ms,
                             std::uint64_t now_unix_ms) override;
  Task<Result<void>> Remove(std::string_view node_id, const Digest& file,
                            std::span<const std::uint32_t> block_ids) override;
  Task<Result<std::vector<std::pair<std::uint32_t, std::string>>>> BlockGroups(
      const Digest& file, std::uint64_t now_unix_ms) override;
  Task<Result<std::vector<std::string>>> GroupNodes(std::string_view group_hex) override;
  Task<Result<std::optional<std::uint64_t>>> LeaseExpire(std::string_view node_id,
                                                         const Digest& file,
                                                         std::uint32_t block_id) override;
  Task<Result<void>> MarkMiss(const Digest& file, std::uint32_t ttl_ms,
                              std::uint64_t now_unix_ms) override;
  Task<Result<bool>> IsMiss(const Digest& file, std::uint64_t now_unix_ms) override;
  Task<Result<std::size_t>> SweepExpired(std::string_view node_id, std::uint64_t now_unix_ms,
                                         std::size_t batch) override;

  const std::string& key_prefix() const noexcept { return prefix_; }

 private:
  RedisIndexCache(std::shared_ptr<IndexRedisExecutor> executor, IndexOptions options);

  Task<Result<void>> RunChecked(std::span<const store::redis::Command> commands);

  std::shared_ptr<IndexRedisExecutor> executor_;
  IndexOptions options_;
  std::string prefix_;
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
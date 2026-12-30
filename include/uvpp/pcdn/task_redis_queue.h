// uvpp - pcdn::deploy::RedisTaskQueue：部署下发的 Redis 拉取队列与租约（S5）。
//
// SPDX-License-Identifier: MIT
//
// 键计划（`<p>` = `key_prefix`，默认 `task`；PLAN-PCDN-SERVICES §4.1）：
//
//   <p>:pull:{node_id}    LIST   — 节点待办任务队列（`LPUSH` 入、`RPOP` 出，FIFO；
//                                 每次 `PushPull` 的 `PEXPIRE` 刷新 TTL=10 min，`LTRIM 0 255` 限长）
//   <p>:lease:{task_id}   STRING — 任务租约（`SET 1 NX PX 60s` 取得 / `SET 1 XX PX 60s` 续租 /
//                                  `EXISTS` 判活 / `DEL` 释放）
//
// `now_ms` 只用于内存实现的判断；Redis 侧由 `PX` 与 Redis 服务端时钟决定，`now_ms` 不参与
// 命令拼装（避免各实例时钟漂移）。
//
// 只在 `UVPP_HAS_REDIS=1` 时可见/编译。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/deploy_dispatcher.h>
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/store/redis/redis_resp.h>

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace pcdn {
namespace deploy {

/// `<p>:pull:{node_id}`
UVPP_API std::string TaskPullKey(std::string_view prefix, std::string_view node_id);
/// `<p>:lease:{task_id}`
UVPP_API std::string TaskLeaseKey(std::string_view prefix, std::string_view task_id);

/// `task:pull:{node}` 队列的限长与默认 TTL。
inline constexpr std::size_t kTaskPullMaxLen = 256;

/// 最窄执行端口：单条 + pipeline（与 `pcdn::heat::HeatRedisExecutor` 同形）。
class UVPP_API TaskRedisExecutor {
 public:
  virtual ~TaskRedisExecutor() = default;
  virtual Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) = 0;
  virtual Task<Result<std::vector<store::redis::CommandOutcome>>> Pipeline(
      std::span<const store::redis::Command> commands) = 0;
};

/// 生产实现：包一个 `store::redis::Client`。
class UVPP_API ClientTaskRedisExecutor final : public TaskRedisExecutor {
 public:
  explicit ClientTaskRedisExecutor(std::shared_ptr<store::redis::Client> client)
      : client_(std::move(client)) {}
  Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) override;
  Task<Result<std::vector<store::redis::CommandOutcome>>> Pipeline(
      std::span<const store::redis::Command> commands) override;

 private:
  std::shared_ptr<store::redis::Client> client_;
};

class UVPP_API RedisTaskQueue final : public TaskQueue {
 public:
  static Result<std::shared_ptr<RedisTaskQueue>> Create(
      std::shared_ptr<TaskRedisExecutor> executor, std::string key_prefix = "task");

  Task<Result<void>> PushPull(std::string_view node_id, std::string_view task_id,
                              std::uint32_t ttl_ms) override;
  Task<Result<std::optional<std::string>>> PopPull(std::string_view node_id) override;
  Task<Result<bool>> TryLease(std::string_view task_id, std::uint32_t ttl_ms,
                              std::uint64_t now_ms) override;
  Task<Result<bool>> RenewLease(std::string_view task_id, std::uint32_t ttl_ms,
                                std::uint64_t now_ms) override;
  Task<Result<bool>> LeaseAlive(std::string_view task_id, std::uint64_t now_ms) override;
  Task<Result<void>> ReleaseLease(std::string_view task_id) override;

  const std::string& key_prefix() const noexcept { return key_prefix_; }

 private:
  RedisTaskQueue(std::shared_ptr<TaskRedisExecutor> executor, std::string key_prefix);

  std::shared_ptr<TaskRedisExecutor> executor_;
  std::string key_prefix_;
};

}  // namespace deploy
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS
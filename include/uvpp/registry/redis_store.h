// uvpp - registry::RedisStore：把 `RegistryStore` 落到 Redis。
//
// SPDX-License-Identifier: MIT
//
// 分三层，各自都能被单独测试：
//   1. `PlanPut()/PlanErase()`（在 `store.h`，纯函数）—— 命令形状；
//   2. `RedisStore` —— argv → `Command` → 执行 → 解析（`HGETALL` 应答重新拼成
//      `k=v` 交给同一个 `DecodeRecord()`，避免"写用一种格式、读用另一种"的漂移）；
//   3. `RedisCommandExecutor` —— 最窄的执行端口。生产实现是 `ClientExecutor`
//      （一条命令借一次池连接），测试实现是一个记录命令的小假件。
//
// 之所以要第 3 层：`store::redis::Client` 需要真 Redis 才能跑，而"命令拼错"恰恰是
// 这一层最容易犯的错（TTL 单位、HGETALL 交替、SADD 集合名）。有了端口，这些用例
// 在 `UVPP_REDIS=ON` 的构建里不需要任何外部服务就能跑。
//
// 仅在 `UVPP_HAS_REDIS=1` 时编译。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/registry/options.h>
#include <uvpp/registry/registry.h>
#include <uvpp/registry/store.h>
#include <uvpp/store/redis/redis_client.h>
#include <uvpp/store/redis/redis_resp.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace uvpp {
namespace registry {

/// 一条命令的执行端口。语义：返回 `Result<Reply>`；Redis 应答是 error 时由
/// `RedisStore` 翻成 `UV_EIO`，端口本身不解释业务语义。
class UVPP_API RedisCommandExecutor {
 public:
  virtual ~RedisCommandExecutor() = default;
  virtual Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) = 0;
};

/// 生产实现：每条命令借一次池连接（`Client::Execute` 自带借还）。
class UVPP_API ClientExecutor final : public RedisCommandExecutor {
 public:
  explicit ClientExecutor(std::shared_ptr<store::redis::Client> client) : client_(std::move(client)) {}
  Task<Result<store::redis::Reply>> Execute(const store::redis::Command& command) override;

 private:
  std::shared_ptr<store::redis::Client> client_;
};

class UVPP_API RedisStore final : public RegistryStore {
 public:
  static std::shared_ptr<RedisStore> CreateWithExecutor(
      std::shared_ptr<RedisCommandExecutor> executor, RegistryOptions options);
  /// 便捷形态：内部包一层 `ClientExecutor`。
  static std::shared_ptr<RedisStore> Create(std::shared_ptr<store::redis::Client> client,
                                            RegistryOptions options);

  Task<Result<void>> Put(const NodeRecord& record, std::chrono::milliseconds ttl) override;
  Task<Result<std::optional<NodeRecord>>> Get(std::string_view node_id) override;
  Task<Result<void>> Erase(const NodeRecord& record) override;
  Task<Result<void>> AddMember(std::string_view key, std::string_view member) override;
  Task<Result<void>> RemoveMember(std::string_view key, std::string_view member) override;
  Task<Result<std::vector<std::string>>> Members(std::string_view key) override;
  Task<Result<void>> Publish(std::string_view channel, std::string_view payload) override;

 private:
  RedisStore(std::shared_ptr<RedisCommandExecutor> executor, RegistryOptions options)
      : executor_(std::move(executor)), options_(std::move(options)) {}

  Task<Result<void>> Run(const std::vector<PlannedCommand>& plan);
  // 按 const 引用接收：`Command` 不可拷贝，而 `Command::Of(...).Arg(...)` 返回的是指向
  // 临时对象的引用，按值传参会触发拷贝构造。
  Task<Result<store::redis::Reply>> Exec(const store::redis::Command& command);

  std::shared_ptr<RedisCommandExecutor> executor_;
  RegistryOptions options_;
};

/// 便捷工厂：语义与内存实现完全一致，只是介质换成 Redis。
UVPP_API Result<std::shared_ptr<Registry>> CreateRedisRegistry(
    std::shared_ptr<store::redis::Client> client, RegistryOptions options = {});

/// 同上，但由调用方给执行端口（测试用假件）。
UVPP_API Result<std::shared_ptr<Registry>> CreateRedisRegistryWithExecutor(
    std::shared_ptr<RedisCommandExecutor> executor, RegistryOptions options = {});

}  // namespace registry
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS

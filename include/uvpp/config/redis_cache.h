// uvpp - config::RedisConfigCache：配置中心的 Redis 投影（只读快路径 + 变更通知）。
//
// SPDX-License-Identifier: MIT
//
// 权威在 PG（`ConfigStore`），Redis 里只有"最近一版"的投影：
//
//   cfg:rev:{ns}             STRING  当前 revision
//   cfg:doc:{ns}:{key}       STRING  "<revision> <schema_ver>\n<doc 原文>"
//   cfg:chan:{ns}            PUB/SUB  "rev <revision> <changed,keys>"（空则 "-"）
//
// 三条口径：
//
// 1. **缓存未命中不是错误**，回查权威再回填；权威也查不到才是 `UV_ENOENT`。
// 2. **投影可以过期，不能撒谎**：命中时把记录里的 revision 与 `cfg:rev:{ns}` 比对，
//    低于当前 revision 的文档视为未命中（避免"旧文档 + 新 revision"被当真）。
// 3. 写路径先写权威、再删/写投影、最后发通知；任一步失败都只降级成"下次回源"，
//    不向调用方报错——发布已经成功，投影只是加速层。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/config/config.h>
#include <uvpp/config/options.h>
#include <uvpp/core/task.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace uvpp {
namespace store {
namespace redis {
class Client;  // 必须在 `uvpp::` 作用域里前置声明：放进 config 里会变成 config::store::redis
}  // namespace redis
}  // namespace store

namespace config {

/// 投影层需要的最小 Redis 能力。真实现包 `store::redis::Client`，测试用内存假实现。
class RedisCacheExecutor {
 public:
  virtual ~RedisCacheExecutor() = default;

  virtual Task<Result<std::optional<std::string>>> Get(std::string key) = 0;
  virtual Task<Result<void>> Set(std::string key, std::string value, std::uint32_t ttl_ms) = 0;
  virtual Task<Result<void>> Del(std::string key) = 0;
  /// `channel` 上的消息体即事件摘要；订阅端处理见 `ConfigService::Subscribe` 的桥接。
  virtual Task<Result<void>> Publish(std::string channel, std::string payload) = 0;
};

/// 键计划（纯函数，方便单测直接断言字符串）。
std::string CacheRevisionKey(std::string_view prefix, std::string_view ns);
std::string CacheDocKey(std::string_view prefix, std::string_view ns, std::string_view key);
std::string CacheChannel(std::string_view prefix, std::string_view ns);

/// 值编码：`"<entry_revision> <current_revision> <schema_ver>\n<doc>"`。
///
/// 两个 revision 都要带：`entry_revision` 是这份文档最后一次被写的版本（对外语义），
/// `current_revision` 是写投影时该 ns 的当前版本（**判新用**）。只带前者会把"r1 写的键
/// 在 r2 未变"误判成过期，导致每次读都回源——投影就白做了。
/// doc 原文里的换行不影响解码（只切第一行）。
std::string EncodeCacheValue(const ConfigEntry& entry, std::uint64_t current_revision);
Result<ConfigEntry> DecodeCacheValue(std::string_view ns, std::string_view key,
                                     std::string_view value);

/// 装饰器：在任意 `ConfigService` 之上叠加 Redis 投影。
///
/// * `Get` / `Snapshot` 先看投影（Snapshot 仍走权威：覆盖解析需要全量）；
/// * `Publish` / `Delete` / `Rollback` 成功后刷新 `cfg:rev` 并发通知；
/// * 其余方法原样转发。
class UVPP_API RedisConfigCache final : public ConfigService {
 public:
  RedisConfigCache(std::shared_ptr<ConfigService> inner,
                   std::shared_ptr<RedisCacheExecutor> executor, ConfigOptions options = {});

  Task<Result<std::uint64_t>> Publish(std::string_view ns, std::span<const ConfigEntry> entries,
                                      PublishOptions options) override;
  Task<Result<std::uint64_t>> Delete(std::string_view ns, std::span<const std::string> keys,
                                     PublishOptions options) override;
  Task<Result<std::uint64_t>> Rollback(std::string_view ns, std::uint64_t to_revision,
                                       std::string note) override;
  Task<Result<std::uint64_t>> CurrentRevision(std::string_view ns) override;
  Task<Result<std::vector<ConfigEntry>>> Fetch(std::string_view ns, std::uint64_t since_revision,
                                               std::size_t limit) override;
  Task<Result<std::optional<ConfigEntry>>> Get(std::string_view ns,
                                               std::string_view key) override;
  Task<Result<std::vector<ConfigEntry>>> Snapshot(std::string_view ns,
                                                  const NodeIdentity& who) override;
  Task<Result<void>> PutOverride(const ConfigOverride& override) override;
  Task<Result<void>> RemoveOverride(std::string_view ns, std::string_view key) override;
  Result<SubscriptionId> Subscribe(std::string_view ns, ConfigEventHandler handler) override;
  Result<void> Unsubscribe(SubscriptionId id) override;
  ConfigStats Stats() const override { return inner_->Stats(); }

  const ConfigOptions& options() const noexcept { return options_; }

 private:
  /// 发布成功后的投影维护：失败只计数，不改变返回给调用方结果。
  Task<void> Sync(std::string_view ns, std::uint64_t revision,
                  std::span<const std::string> changed);

  std::shared_ptr<ConfigService> inner_;
  std::shared_ptr<RedisCacheExecutor> executor_;
  ConfigOptions options_;
};

/// 便捷工厂：权威 + 投影。`executor` 为空时**原样返回 `inner`**（不套空壳），
/// 因此"关掉 Redis 也照常跑内存/PG"不需要调用方分支。
UVPP_API Result<std::shared_ptr<ConfigService>> AttachRedisCache(
    std::shared_ptr<ConfigService> inner, std::shared_ptr<RedisCacheExecutor> executor,
    ConfigOptions options = {});

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS
/// 真实现：包一个 `store::redis::Client`（GET / SET PX / DEL / PUBLISH）。
UVPP_API std::shared_ptr<RedisCacheExecutor> MakeRedisCacheExecutor(
    std::shared_ptr<store::redis::Client> client);
#endif

}  // namespace config
}  // namespace uvpp

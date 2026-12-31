// uvpp - registry::RegistryStore：注册中心的存储端口（内存 / Redis 两种实现）。
//
// SPDX-License-Identifier: MIT
//
// 为什么要一个端口，而不是"内存实现 + Redis 实现"两份逻辑：
// 注册中心的语义（epoch 单调、读时过期、角色索引、事件顺序）与介质无关，
// 只有**持久化形态**与**命令形状**与介质有关。把语义写在 `RegistryCore`，
// 介质写在 `RegistryStore`，两边各自都能被测试：
//   * 语义：`MemoryStore` + 单元测试，不起 loop、不要 Redis；
//   * 命令：`Plan*()` 是纯函数，产出 argv，测试直接比对（`test_registry.cc`）；
//   * 真实 Redis：`RedisStore` 只做「argv → `store::redis::Client`」的翻译。
//
// 编码是**行式 `k=v`**，不是 JSON：
//   * 本模块不依赖 `integrations`（JSON 解析在那个可选模块里），也不该为一个
//     十几个字段的结构引一个新依赖；
//   * `ValidateNodeInfo()` 已经把字段限制成"可打印 ASCII 且不含 `=`、换行"，
//     所以不存在转义问题——这是编码简单的前提，也是它的代价（字段里不许放
//     `=`，要放就先改校验）。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/registry/event.h>
#include <uvpp/registry/node_info.h>
#include <uvpp/registry/options.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace uvpp {
namespace registry {

// ---------------------------------------------------------------------------
// 存储记录
// ---------------------------------------------------------------------------

/// `NodeInfo` 的持久化外壳：多了两个只有注册中心关心的字段。
///   * `lease_epoch` —— 每次注册/续期递增。旧进程（被 kill 后复活、时钟错的副本）
///     拿着旧 epoch 写回时会被拒，避免"僵尸覆盖活人"；
///   * `lease_expire_unix_ms` —— 用 Unix 毫秒，别用单调时钟：这个数要跨机器比较。
struct UVPP_API NodeRecord {
  NodeInfo info;
  std::uint64_t lease_epoch = 0;
  std::uint64_t lease_expire_unix_ms = 0;

  bool expired(std::uint64_t now_unix_ms) const noexcept {
    return lease_expire_unix_ms <= now_unix_ms;
  }
};

/// 行式编码（末尾带 `\n`）。字段顺序固定，解码按 key 取值，不按位置。
UVPP_API std::string EncodeRecord(const NodeRecord& record);

/// 解码。缺字段 / 未知 key / 值非法都返回 `UV_EINVAL`：宁可整条拒，
/// 也不要"部分字段默认值"拼出一个半真半假的节点（它会被调度器当真）。
UVPP_API Result<NodeRecord> DecodeRecord(std::string_view text);

/// 事件摘要（Pub/Sub 用）。只带 id/epoch/序号/时间，不带完整节点：
/// 消息要小，且"消息即权威"会和"节点数据另存"打架。
UVPP_API std::string EncodeEventSummary(const RegistryEventType& type, std::string_view node_id,
                                        std::uint64_t lease_epoch, std::uint64_t event_seq,
                                        std::uint64_t event_unix_ms);

// ---------------------------------------------------------------------------
// 命令计划（纯函数，供测试与 RedisStore 共用）
// ---------------------------------------------------------------------------

/// 一条待执行命令：argv[0] 是命令名。
struct UVPP_API PlannedCommand {
  std::vector<std::string> argv;
};

/// 注册/续期：`HSET` 全量字段 + `EXPIRE` + 两个 `SADD`。
/// 全量 `HSET` 而不是逐字段更新：一条命令写完，避免"半新半旧"的中间态。
UVPP_API std::vector<PlannedCommand> PlanPut(const NodeRecord& record,
                                             std::chrono::milliseconds ttl,
                                             const RegistryOptions& options);

/// 注销：`DEL` + 两个 `SREM`。
UVPP_API std::vector<PlannedCommand> PlanErase(const NodeRecord& record,
                                               const RegistryOptions& options);

/// 键构造（唯一的拼键处，Redis 实现与命令计划共用；外部输入只作为**成员**出现，
/// 从不直接当键的一部分以外的结构）。
UVPP_API std::string NodeKey(const RegistryOptions& options, std::string_view node_id);
/// `key` 是逻辑名：`nodes` / `role:signaling`。
UVPP_API std::string SetKey(const RegistryOptions& options, std::string_view logical_key);
/// 角色位掩码 → 逻辑集合名列表（`role:signaling`…）。
UVPP_API std::vector<std::string> RoleSetNames(NodeRole roles);

// ---------------------------------------------------------------------------
// 存储端口
// ---------------------------------------------------------------------------

class UVPP_API RegistryStore {
 public:
  virtual ~RegistryStore() = default;

  /// 写入并设置 TTL。`ttl` 是介质侧的最终清理时间，逻辑过期由 `lease_expire_unix_ms`
  /// 决定（两者不一致是设计如此：TTL 只管"数据别永远留着"）。
  virtual Task<Result<void>> Put(const NodeRecord& record, std::chrono::milliseconds ttl) = 0;
  virtual Task<Result<std::optional<NodeRecord>>> Get(std::string_view node_id) = 0;
  virtual Task<Result<void>> Erase(const NodeRecord& record) = 0;

  /// 集合成员操作（节点全集、角色索引）。`key` 是**逻辑名**（`nodes` / `role:signaling`），
  /// 前缀由实现补，调用方不拼 Redis 键。
  virtual Task<Result<void>> AddMember(std::string_view key, std::string_view member) = 0;
  virtual Task<Result<void>> RemoveMember(std::string_view key, std::string_view member) = 0;
  virtual Task<Result<std::vector<std::string>>> Members(std::string_view key) = 0;

  /// 事件外发（Redis 是 `PUBLISH`；内存实现是 no-op，本地订阅者由 core 直接分发）。
  virtual Task<Result<void>> Publish(std::string_view channel, std::string_view payload) = 0;
};

/// 进程内实现：单进程一致，多进程不一致。用于单测、单机开发、无 Redis 场景。
/// **不是**生产集群注册中心，文档与注释都要这么说，避免被误用。
class UVPP_API MemoryStore final : public RegistryStore {
 public:
  static std::shared_ptr<MemoryStore> Create();

  Task<Result<void>> Put(const NodeRecord& record, std::chrono::milliseconds ttl) override;
  Task<Result<std::optional<NodeRecord>>> Get(std::string_view node_id) override;
  Task<Result<void>> Erase(const NodeRecord& record) override;
  Task<Result<void>> AddMember(std::string_view key, std::string_view member) override;
  Task<Result<void>> RemoveMember(std::string_view key, std::string_view member) override;
  Task<Result<std::vector<std::string>>> Members(std::string_view key) override;
  Task<Result<void>> Publish(std::string_view channel, std::string_view payload) override;

  /// 测试钩子：介质侧（模拟 Redis TTL）自己清掉的条数。逻辑过期的清理由 core 负责。
  std::size_t expired_by_ttl() const;

 private:
  MemoryStore() = default;

  struct Entry {
    NodeRecord record;
    std::uint64_t store_expire_unix_ms = 0;  ///< 模拟 TTL
  };

  mutable std::mutex mutex_;
  std::unordered_map<std::string, Entry> nodes_;
  std::unordered_map<std::string, std::vector<std::string>> sets_;
  std::size_t expired_by_ttl_ = 0;
};

}  // namespace registry
}  // namespace uvpp

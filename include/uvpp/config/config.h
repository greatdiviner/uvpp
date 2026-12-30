// uvpp - config:: 配置中心：版本化文档、原子发布、订阅回查、覆盖与回滚。
//
// SPDX-License-Identifier: MIT
//
// 语义要点（实现与测试都按这几条写）：
//
//   1. **PostgreSQL 是权威，Redis 是投影**。`ConfigStore` 端口只承诺"原子追加一个
//      revision"与"按 revision 增量读"，介质换成内存、PG、还是未来的对象存储都不影响
//      语义层。Redis 缓存与通知永远只是提示，读路径必须能回落到权威存储。
//   2. **读者只认 revision**。一次发布写多条文档 + 一条 release，事务提交后才对外可见；
//      不存在"读到新 key、还没读到另一个新 key"的中间态——读者要么拿到旧 revision 全集，
//      要么拿到新 revision 全集。
//   3. **回滚是"再发布一次老内容"，不是移动指针**。历史 revision 只追加不改写：
//      `Rollback(ns, r)` 读出 r 的内容，以新的 revision 重新写入。否则审计链会在
//      "谁在什么时候把值改回去了"这件事上失去证据。
//   4. **订阅是通知，不是数据**。回调只带 `revision + 变更/删除键名`，消费者收到后
//      自己 `Fetch(ns, since)` 拉差异。Redis Pub/Sub 会丢，靠 30 s 轮询兜底。
//   5. **覆盖（override）按特异性解析**：`node_ids` > `zones` > `roles` > 空选择器，
//      同级按 revision 新者优先。解析结果是纯函数，可单测，不经 IO。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace config {

/// 订阅句柄（与 `registry::SubscriptionId` 同一形状，但两者不互通）。
using SubscriptionId = std::uint64_t;

/// 一条配置文档。`doc` 是**不透明文本**（约定为 JSON）：配置中心不解析业务配置，
/// 只保证"同一 revision 内多条原子可见"。校验只做长度与字符集，不做 schema。
struct UVPP_API ConfigEntry {
  std::string ns;         ///< 命名空间，如 `signaling` / `pcdn` / `secret`
  std::string key;        ///< 文档键，如 `capacity.max_connections`
  std::string doc;        ///< 文档正文（不透明，通常 JSON）
  std::uint64_t revision = 0;   ///< 写入后由存储分配；调用方填 0
  std::uint32_t schema_ver = 1; ///< 业务自己的 schema 版本，配置中心只透传
};

/// 覆盖选择器。空选择器 = 对所有节点生效（等价于基线，但优先级最低，用于灰度）。
struct UVPP_API ConfigSelector {
  std::vector<std::string> node_ids;
  std::vector<std::string> zones;
  std::vector<std::string> roles;

  bool empty() const noexcept {
    return node_ids.empty() && zones.empty() && roles.empty();
  }
  /// 特异性：node_ids(4) > zones(2) > roles(1) > 空(0)。数值只用于比较，不对外承诺。
  /// 特异性：维度权重**求和**（`node_ids` 4、`zones` 2、`roles` 1）。
  ///
  /// 不取"最高维度"是为了让"node + zone 双匹配"压过"仅 node 匹配"——同一台机器
  /// 同时被 zone 级和 node 级覆盖时，更具体的那条应该赢；求和让这件事自然成立，
  /// 也让同级比较退化成整数大小比较。
  std::uint32_t specificity() const noexcept {
    std::uint32_t score = 0;
    if (!node_ids.empty()) score += 4;
    if (!zones.empty()) score += 2;
    if (!roles.empty()) score += 1;
    return score;
  }
};

/// 解析覆盖时要问"你是谁"。
struct UVPP_API NodeIdentity {
  std::string node_id;
  std::string zone;
  std::string role;
};

/// 一条覆盖：把 `entry` 的内容套到匹配 `selector` 的节点上。
struct UVPP_API ConfigOverride {
  ConfigEntry entry;
  ConfigSelector selector;
};

/// `Publish` 的附加信息。
struct UVPP_API PublishOptions {
  std::string note;         ///< 写进 `config_release.note`，回滚与排障都靠它
  std::string updated_by;   ///< 审计字段：人还是服务
};

struct UVPP_API ConfigEvent {
  std::string ns;
  std::uint64_t revision = 0;
  std::vector<std::string> changed_keys;  ///< 本次写入的键
  std::vector<std::string> removed_keys;  ///< 本次显式删除的键（`Delete` 产生）
  std::uint64_t event_unix_ms = 0;
  std::uint64_t event_seq = 0;            ///< 仅进程内调试用途
};

using ConfigEventHandler = std::function<void(const ConfigEvent&)>;

struct UVPP_API ConfigStats {
  std::uint64_t publishes = 0;
  std::uint64_t rollbacks = 0;
  std::uint64_t fetches = 0;
  std::uint64_t subscribers = 0;
  std::uint64_t rejected = 0;   ///< 校验失败（超长、重键、空 ns/key）
};

/// 存储端口：**权威**。语义层只通过它读写，因此内存实现与 PG 实现共享同一套语义。
class UVPP_API ConfigStore {
 public:
  virtual ~ConfigStore() = default;

  /// 原子追加：分配 `ns` 的下一个 revision，同一事务内写 `entries` 与一条 release。
  /// 返回新 revision。任何一条失败则整个发布不可见（内存实现用暂存副本，PG 实现用事务）。
  virtual Task<Result<std::uint64_t>> Append(std::string_view ns,
                                             std::span<const ConfigEntry> entries,
                                             const PublishOptions& options) = 0;

  /// 删除一批键（同样是一次原子发布，返回新 revision）。
  virtual Task<Result<std::uint64_t>> Remove(std::string_view ns,
                                             std::span<const std::string> keys,
                                             const PublishOptions& options) = 0;

  /// 把 `ns` 整体替换成 `entries`（并删掉 `removed`），**同一个 revision** 内完成。
  ///
  /// 这是回滚的正确原语：回滚既要"把旧内容写回来"，也要"把旧版本里没有、现在还在的键
  /// 删掉"。拆成 `Append` + `Remove` 会得到两个 revision，中间那一刻的配置是
  /// "旧内容 + 本该死掉的键"的混合态，读者会看到谁都不想要的状态。
  virtual Task<Result<std::uint64_t>> Replace(std::string_view ns,
                                              std::span<const ConfigEntry> entries,
                                              std::span<const std::string> removed,
                                              const PublishOptions& options) = 0;

  virtual Task<Result<std::uint64_t>> CurrentRevision(std::string_view ns) = 0;

  /// 增量读：返回 `revision > since` 的最新行，按键去重（同键取版本最高）。
  virtual Task<Result<std::vector<ConfigEntry>>> Since(std::string_view ns,
                                                       std::uint64_t since_revision,
                                                       std::size_t limit) = 0;

  virtual Task<Result<std::optional<ConfigEntry>>> Latest(std::string_view ns,
                                                          std::string_view key) = 0;

  /// 某个历史 revision 的全量内容（回滚用）。未知 revision 返回 `UV_ENOENT`。
  virtual Task<Result<std::vector<ConfigEntry>>> At(std::string_view ns,
                                                    std::uint64_t revision) = 0;

  virtual Task<Result<std::vector<std::string>>> Namespaces() = 0;

  virtual Task<Result<void>> PutOverride(const ConfigOverride& override) = 0;
  virtual Task<Result<void>> RemoveOverride(std::string_view ns, std::string_view key) = 0;
  virtual Task<Result<std::vector<ConfigOverride>>> ListOverrides(std::string_view ns) = 0;
};

/// 配置中心对外接口。
class UVPP_API ConfigService {
 public:
  virtual ~ConfigService() = default;

  /// 发布。`entries` 的 `revision` 字段被忽略（由存储分配）。
  /// 校验：`ns`/`key` 非空且不含控制字符、单键 ≤ `max_key_length`、
  /// 单文档 ≤ `max_doc_bytes`、条数 ≤ `max_entries_per_publish`、键不重复。
  virtual Task<Result<std::uint64_t>> Publish(std::string_view ns,
                                              std::span<const ConfigEntry> entries,
                                              PublishOptions options = {}) = 0;

  /// 删除一批键。返回新 revision；不存在的键静默忽略（幂等）。
  virtual Task<Result<std::uint64_t>> Delete(std::string_view ns,
                                             std::span<const std::string> keys,
                                             PublishOptions options = {}) = 0;

  /// 回滚：把 `to_revision` 的内容以**新 revision** 重新发布。`to_revision` 不存在
  /// 返回 `UV_ENOENT`；回滚本身也留下一条可审计的 release。
  virtual Task<Result<std::uint64_t>> Rollback(std::string_view ns, std::uint64_t to_revision,
                                               std::string note = {}) = 0;

  virtual Task<Result<std::uint64_t>> CurrentRevision(std::string_view ns) = 0;

  /// 增量拉取（`revision > since`）。订阅者断线重连就是靠它补差。
  virtual Task<Result<std::vector<ConfigEntry>>> Fetch(std::string_view ns,
                                                       std::uint64_t since_revision,
                                                       std::size_t limit = 1000) = 0;

  virtual Task<Result<std::optional<ConfigEntry>>> Get(std::string_view ns,
                                                       std::string_view key) = 0;

  /// 生效视图：基线 + 覆盖按特异性解析后的全量。`who` 的字段为空表示"不匹配任何
  /// 基于该维度的选择器"。
  virtual Task<Result<std::vector<ConfigEntry>>> Snapshot(std::string_view ns,
                                                          const NodeIdentity& who) = 0;

  virtual Task<Result<void>> PutOverride(const ConfigOverride& override) = 0;
  virtual Task<Result<void>> RemoveOverride(std::string_view ns, std::string_view key) = 0;

  /// 订阅某个 ns 的发布事件。回调在释放内部锁之后调用，回调里可安全 `Fetch()`。
  virtual Result<SubscriptionId> Subscribe(std::string_view ns, ConfigEventHandler handler) = 0;
  virtual Result<void> Unsubscribe(SubscriptionId id) = 0;

  virtual ConfigStats Stats() const = 0;
};

/// 进程内实现：单进程可见，进程重启即丢。只能用于测试与 MVP。
UVPP_API Result<std::shared_ptr<ConfigService>> CreateInMemoryConfig();

/// 由任意存储端口构造（测试注入假存储，生产注入 PG 存储 + Redis 投影）。
UVPP_API Result<std::shared_ptr<ConfigService>> CreateConfigWithStore(
    std::shared_ptr<ConfigStore> store);

/// 覆盖解析的纯函数（`Snapshot` 与测试共用）：`base` 里被匹配覆盖替换后的结果，
/// 结果按 key 升序，`revision` 保留基线各自的值。
UVPP_API std::vector<ConfigEntry> ResolveOverrides(const std::vector<ConfigEntry>& base,
                                                   const std::vector<ConfigOverride>& overrides,
                                                   const NodeIdentity& who);

/// 选择器的行式编解码（纯函数，与介质无关）：
/// `node_ids=a,b` / `zones=z1` / `roles=signaling,stun`，空选择器编码为空串。
/// 解码遇到未知维度整条拒（`UV_EINVAL`）——拼错的 selector 不能退化成"匹配所有人"。
UVPP_API std::string EncodeSelector(const ConfigSelector& selector);
UVPP_API Result<ConfigSelector> DecodeSelector(std::string_view text);

}  // namespace config
}  // namespace uvpp

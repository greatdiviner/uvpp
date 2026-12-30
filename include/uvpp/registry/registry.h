// uvpp - registry::Registry：注册中心的对外接口。
//
// SPDX-License-Identifier: MIT
//
// 语义要点（实现与测试都按这几条写）：
//
//   1. **注册 = 租约**。没有"永久注册"：`Register()` 拿一个 `lease_epoch`，
//      之后 `Heartbeat()` 必须带同一个 epoch。租约到期即视为不可用。
//   2. **epoch 单调**。每次 `Register()`（重复注册也算）把 epoch 加一；旧 epoch
//      的所有写操作返回 `UV_EPERM`。这是"被 kill 的旧进程复活后不要覆盖新状态"
//      的唯一保障，比加时间戳可靠。
//   3. **过期是读时行为**。`Get()/List()` 自己过滤 `lease_expire_unix_ms`；
//      `RunMaintenance()` 只负责补发 `kExpired` 事件与清理残留。理由与
//      `signaling::CatalogService` 一样：清扫循环一停，死节点就重新变活。
//   4. **事件在锁外分发**。回调可能重入 `Get()`；拿锁调用必然死锁。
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
#include <string>
#include <vector>

namespace uvpp {
namespace registry {

/// 一个节点参与租约的参数。`ttl` 留零表示用 `RegistryOptions::lease_ttl`。
struct UVPP_API LeaseOptions {
  std::chrono::milliseconds ttl{0};
  std::chrono::milliseconds heartbeat_interval{0};
};

struct UVPP_API RegistryStats {
  std::uint64_t nodes = 0;               ///< 当前未过期节点数（最近一次统计口径）
  std::uint64_t registered_total = 0;
  std::uint64_t deregistered_total = 0;
  std::uint64_t expired_total = 0;
  std::uint64_t heartbeat_failures = 0;  ///< epoch 不符 / 记录不存在 / 已过期
  std::uint64_t events_total = 0;
  std::uint64_t subscribers = 0;
};

class UVPP_API Registry {
 public:
  virtual ~Registry() = default;

  /// 首次注册或重复注册（同一 node_id 再注册 = 换代次，epoch 加一）。
  /// 成功后 `LeaseManager` 拿到的 epoch 是**本次**的，旧 epoch 立刻失效。
  virtual Task<Result<std::uint64_t>> Register(const NodeInfo& info, LeaseOptions lease = {}) = 0;

  /// 续租 + 刷新负载。epoch 不符返回 `UV_EPERM`；记录不存在或已过期返回 `UV_ENOENT`。
  virtual Task<Result<void>> Heartbeat(std::string_view node_id, std::uint64_t lease_epoch,
                                       const NodeLoad& load) = 0;

  /// 改状态（`kDraining`/`kStopping` 也走这里，事件类型会区分）。
  virtual Task<Result<void>> UpdateStatus(std::string_view node_id, std::uint64_t lease_epoch,
                                          NodeStatus status) = 0;

  /// 主动注销。epoch 不符返回 `UV_EPERM`；已经不存在返回 `UV_ENOENT`（幂等语义交给调用方）。
  virtual Task<Result<void>> Deregister(std::string_view node_id, std::uint64_t lease_epoch) = 0;

  virtual Task<Result<std::optional<NodeInfo>>> Get(std::string_view node_id) = 0;
  virtual Task<Result<std::vector<NodeInfo>>> List() = 0;
  virtual Task<Result<std::vector<NodeInfo>>> ListByRole(NodeRole role) = 0;

  /// 订阅本地事件。`max_subscribers` 满了返回 `UV_ENOSPC`。
  virtual Result<SubscriptionId> Subscribe(RegistryEventHandler handler) = 0;
  /// 取消订阅。未知 id（重复取消、或已在回调里自取消）返回 `UV_ENOENT`：
  /// 让"多取消了一次"变成可观测的调用方 bug，而不是静默成功。
  virtual Result<void> Unsubscribe(SubscriptionId id) = 0;

  /// 清理过期残留并补发 `kExpired`。返回本次清理条数。
  virtual Task<Result<std::size_t>> RunMaintenance() = 0;

  virtual RegistryStats Stats() const = 0;
};

/// 内存实现工厂。单进程可见；多进程场景必须用 Redis 实现。
UVPP_API Result<std::shared_ptr<Registry>> CreateInMemoryRegistry(RegistryOptions options = {});

class RegistryStore;

/// 由任意存储端口构造注册中心。测试用假实现注入（记录命令、回放应答），
/// 生产用 `redis_store.h` 里的 `CreateRedisRegistry()`。
UVPP_API Result<std::shared_ptr<Registry>> CreateRegistryWithStore(
    std::shared_ptr<RegistryStore> store, RegistryOptions options = {});

}  // namespace registry
}  // namespace uvpp

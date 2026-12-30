// uvpp - registry::NodeProvider：给"需要节点列表的模块"的最小只读视图。
//
// SPDX-License-Identifier: MIT
//
// 存在的理由：`signaling::Discovery` 已经有一个 `NodeProvider`（DNS/静态/回调三种
// 来源），S6 的信令集群路由要的是同一件事——"现在有哪些信令节点、地址是什么、
// 变了没"。如果让 signaling 直接依赖 `Registry` 接口，它会连 `Register/Deregister`
// 一起看到（只读模块不该有写能力），而 `registry::RegistryNodeProvider` 把写面
// 藏起来，只暴露三个读方法。
//
// 注意：这里**不做**分片归属与一致性哈希。S1 只保证"能按角色列出节点、能收到变更"；
// 选哪个节点由 S6 的路由策略决定，理由是一个进程可能同时被选为多个角色的落点，
// 把策略塞进注册中心会让它同时承担"成员表"和"路由表"两种职责。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/registry/event.h>
#include <uvpp/registry/node_info.h>
#include <uvpp/registry/registry.h>

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace uvpp {
namespace registry {

/// 节点变更回调：收到事件后由调用方按需回查（事件不是权威数据）。
using NodeChangeCallback = std::function<void(const RegistryEvent&)>;

class UVPP_API NodeProvider {
 public:
  virtual ~NodeProvider() = default;

  virtual Task<Result<std::optional<NodeInfo>>> Find(std::string_view node_id) = 0;
  virtual Task<Result<std::vector<NodeInfo>>> FindByRole(NodeRole role) = 0;

  /// 订阅变更。`role` 为 `kNone` 表示全部类型的节点变更都回调（按 role 过滤在
  /// 适配层做，因为下游常常只关心自己那一种角色）。
  virtual Result<SubscriptionId> Watch(NodeChangeCallback callback, NodeRole role = NodeRole::kNone) = 0;
  virtual Result<void> Unwatch(SubscriptionId id) = 0;
};

/// 基于 `Registry` 的只读适配：`Find/FindByRole` 直接转发，`Watch` 在适配层按角色过滤。
class UVPP_API RegistryNodeProvider final : public NodeProvider {
 public:
  static std::shared_ptr<RegistryNodeProvider> Create(std::shared_ptr<Registry> registry);

  Task<Result<std::optional<NodeInfo>>> Find(std::string_view node_id) override;
  Task<Result<std::vector<NodeInfo>>> FindByRole(NodeRole role) override;
  Result<SubscriptionId> Watch(NodeChangeCallback callback, NodeRole role = NodeRole::kNone) override;
  Result<void> Unwatch(SubscriptionId id) override;

 private:
  explicit RegistryNodeProvider(std::shared_ptr<Registry> registry) : registry_(std::move(registry)) {}

  std::shared_ptr<Registry> registry_;
  /// 本地 id → 注册中心订阅 id。要给 `Unwatch()` 一个"适配层自己的"句柄，
  /// 否则两个消费者会拿到同一个注册中心 id 并互相取消。
  std::mutex mutex_;
  SubscriptionId next_local_id_ = 1;
  std::map<SubscriptionId, SubscriptionId> bindings_;
};

}  // namespace registry
}  // namespace uvpp

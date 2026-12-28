// uvpp - registry::RegistryNodeProvider 实现（只读视图 + 角色过滤）。
//
// 过滤放在适配层而不是 `Registry::Subscribe` 的理由：同一个进程里可能有多个
// 消费者关心不同角色（信令关心 `kSignaling`，调度关心 `kResource`），让注册中心
// 按订阅者角色过滤会把"事件是什么"变成"事件对谁有意义"，那是消费者的事。
//
// SPDX-License-Identifier: MIT

#include <uvpp/registry/node_provider.h>

#include <uvpp/core/error.h>

#include <mutex>
#include <utility>

namespace uvpp {
namespace registry {

std::shared_ptr<RegistryNodeProvider> RegistryNodeProvider::Create(std::shared_ptr<Registry> registry) {
  if (!registry) return nullptr;
  return std::shared_ptr<RegistryNodeProvider>(new RegistryNodeProvider(std::move(registry)));
}

Task<Result<std::optional<NodeInfo>>> RegistryNodeProvider::Find(std::string_view node_id) {
  co_return co_await registry_->Get(node_id);
}

Task<Result<std::vector<NodeInfo>>> RegistryNodeProvider::FindByRole(NodeRole role) {
  co_return co_await registry_->ListByRole(role);
}

Result<SubscriptionId> RegistryNodeProvider::Watch(NodeChangeCallback callback, NodeRole role) {
  if (!callback) return Result<SubscriptionId>{Error(UV_EINVAL)};
  auto subscribed =
      registry_->Subscribe([callback = std::move(callback), role](const RegistryEvent& event) {
        if (role != NodeRole::kNone && !HasRole(event.node.roles, role)) return;
        callback(event);
      });
  if (!subscribed) return subscribed;

  std::lock_guard<std::mutex> lock(mutex_);
  const auto local_id = next_local_id_++;
  bindings_.emplace(local_id, subscribed.value());
  return local_id;
}

Result<void> RegistryNodeProvider::Unwatch(SubscriptionId id) {
  std::uint64_t registry_id = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = bindings_.find(id);
    if (it == bindings_.end()) return Result<void>{Error(UV_ENOENT)};
    registry_id = it->second;
    bindings_.erase(it);
  }
  return registry_->Unsubscribe(registry_id);
}

}  // namespace registry
}  // namespace uvpp

// uvpp - registry::RegistryEvent：注册中心的状态变更事件。
//
// 事件只是**通知**，不是权威数据：消费者收到后应回查 `Registry::Get()`，因为
//   * Redis Pub/Sub 不保证投递（订阅者掉线期间的变更会丢）；
//   * 事件可能乱序到达（不同进程各自 publish）。
// 所以 `event_seq` 只用于单进程内调试与日志串联，**不是全局序号**；跨进程顺序
// 由"回查 + 全量对账"提供。这条约束写在 `docs/REGISTRY-DESIGN.md` §4。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/registry/node_info.h>

#include <cstdint>
#include <functional>

namespace uvpp {
namespace registry {

enum class RegistryEventType : std::uint8_t {
  kRegistered = 0,
  kUpdated,
  kStatusChanged,
  kDraining,
  kDeregistered,
  kExpired,
};

UVPP_API std::string_view EventTypeName(RegistryEventType type) noexcept;

/// 事件里带完整 `NodeInfo` 的**快照**：内存实现零成本，Redis 实现里事件体只带
/// 摘要、快照由回查补齐（见 `Subscription` 的说明）。消费者不要假设它一定是最新。
struct UVPP_API RegistryEvent {
  RegistryEventType type = RegistryEventType::kRegistered;
  NodeInfo node;
  std::uint64_t event_unix_ms = 0;
  std::uint64_t event_seq = 0;
};

using RegistryEventHandler = std::function<void(const RegistryEvent&)>;
using SubscriptionId = std::uint64_t;

}  // namespace registry
}  // namespace uvpp

// uvpp - registry::RegistryOptions：注册中心的键空间、租约与维护节奏。
//
// 两个数决定行为，且必须成对看：
//   * `lease_ttl`   —— 别的节点"多久看不到心跳就当你死了"；
//   * `heartbeat_interval` —— 你自己多久敲一次。
// 约束 `lease_ttl >= 2 * heartbeat_interval`（甚至 3 倍更稳）写在 `Validate()` 里：
// 心跳抖一次就掉线的注册中心在生产上等于没有注册中心。
//
// 键前缀必须可配：同一套 Redis 跑 dev/staging/prod 时，靠前缀隔离而不是靠实例隔离
// （实例隔离在小团队里最容易被"临时连一下生产"打破）。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <chrono>
#include <cstddef>
#include <string>

namespace uvpp {
namespace registry {

struct UVPP_API RegistryOptions {
  /// 键前缀，最终键形如 `uvpp:registry:node:{id}`。
  std::string key_prefix = "uvpp:registry";
  /// 事件通道（Redis Pub/Sub），形如 `uvpp:registry:events`。
  std::string events_channel = "uvpp:registry:events";

  std::chrono::milliseconds lease_ttl{15000};
  std::chrono::milliseconds heartbeat_interval{5000};
  /// 维护扫描周期：发现"逻辑已过期但还没被 Redis TTL 清掉"的行并补发 `kExpired`。
  std::chrono::milliseconds maintenance_interval{3000};

  /// 单次 `List()`/`ListByRole()` 返回上限，防止一次拉全表打爆内存。
  std::size_t max_list_nodes = 20000;
  /// 订阅者上限：内部容器是 map，数量失控属于调用方 bug，宁可拒绝。
  std::size_t max_subscribers = 256;

  /// 前缀合法性、时长下界与倍数关系。失败返回 `UV_EINVAL`。
  Result<void> Validate() const;
};

}  // namespace registry
}  // namespace uvpp

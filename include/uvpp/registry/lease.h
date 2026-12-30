// uvpp - registry::LeaseManager：把"注册 + 定时心跳 + 排空 + 注销"收成一个对象。
//
// SPDX-License-Identifier: MIT
//
// 为什么要有它：租约的正确用法有三个容易写错的点，让每个服务各写一遍必然出事：
//
//   1. **心跳间隔与 TTL 的关系**。间隔必须显著小于 TTL（`RegistryOptions::Validate()`
//      强制 `ttl >= 2 * interval`），否则一次抖动就被判定下线；
//   2. **epoch 世代**。注册成功后必须用返回的 epoch 心跳；重注册会换 epoch，
//      抓着旧 epoch 心跳会一直 `UV_EPERM`，而如果此时实现"失败就重注册"，
//      就会变成两个进程互相踢（split-brain 的注册中心版本）；
//   3. **排空**。SIGTERM 时先 `kDraining`（别人不再给你派活）再注销，
//      中间留出在途请求的时间窗。
//
// 世代的处理策略写在 `Run()` 里：`UV_EPERM` **不自动重注册**，只计数并继续
// 用当前 epoch 尝试——真被顶替了，那是"同 node_id 起了第二个进程"，属于部署事故，
// 应该让它持续报错被人看见，而不是替它把对方踢掉。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/registry/node_info.h>
#include <uvpp/registry/registry.h>

#include <cstdint>
#include <functional>
#include <memory>

namespace uvpp {
namespace registry {

class UVPP_API LeaseManager final {
 public:
  /// 负载来源。为空表示"只续租不报负载"（`NodeLoad{}` 会覆盖已有负载，
  /// 所以为空时心跳里不带负载字段的更新——见 `Run()` 的实现）。
  using LoadProvider = std::function<NodeLoad()>;

  static Result<std::shared_ptr<LeaseManager>> Create(std::shared_ptr<Registry> registry,
                                                      NodeInfo info, LeaseOptions lease = {},
                                                      LoadProvider load = {});

  /// 注册一次（幂等：已注册则退化为心跳）。成功后可读 `epoch()`。
  Task<Result<void>> RegisterOnce(CancelToken token = {});

  /// 循环：每隔 `heartbeat_interval` 心跳一次，直到取消（返回 `UV_ECANCELED`）。
  /// 单次心跳失败不退出——网络抖一下就自杀的服务不叫服务；失败计数在 `Stats()`。
  Task<Result<void>> Run(CancelToken token = {});

  /// 进入排空：状态置 `kDraining`（事件会让信令/调度停止派新活）。
  Task<Result<void>> BeginDraining();

  /// 注销。失败不抛也不阻塞退出流程，错误如实返回。
  Task<Result<void>> Deregister();

  std::uint64_t epoch() const noexcept { return epoch_; }
  const NodeInfo& info() const noexcept { return info_; }
  NodeInfo& mutable_info() noexcept { return info_; }

  struct Stats {
    std::uint64_t heartbeats = 0;
    std::uint64_t heartbeat_failures = 0;
    std::uint64_t epoch_conflicts = 0;
  };
  Stats stats() const noexcept { return stats_; }

 private:
  LeaseManager(std::shared_ptr<Registry> registry, NodeInfo info, LeaseOptions lease,
               LoadProvider load)
      : registry_(std::move(registry)), info_(std::move(info)), lease_(lease), load_(std::move(load)) {}

  std::shared_ptr<Registry> registry_;
  NodeInfo info_;
  LeaseOptions lease_;
  LoadProvider load_;
  std::uint64_t epoch_ = 0;
  Stats stats_{};
};

}  // namespace registry
}  // namespace uvpp

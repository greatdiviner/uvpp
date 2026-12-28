// uvpp - registry::LeaseManager 实现。
//
// 这里刻意不做的事：`UV_EPERM`（epoch 被别人顶掉）**不自动重新注册**。
// 自动重注册会让"同一个 node_id 起了两个进程"变成两个进程互相踢的活锁，
// 而且每次踢都会让别的节点看到一次 `deregistered` + `registered` 抖动。
// 正确的处理是持续报错、让人看到——部署事故应该有部署事故的样子。
//
// SPDX-License-Identifier: MIT

#include <uvpp/registry/lease.h>

#include <uvpp/core/error.h>
#include <uvpp/core/task.h>

#include <chrono>
#include <utility>

namespace uvpp {
namespace registry {

Result<std::shared_ptr<LeaseManager>> LeaseManager::Create(std::shared_ptr<Registry> registry,
                                                           NodeInfo info, LeaseOptions lease,
                                                           LoadProvider load) {
  if (!registry) return Result<std::shared_ptr<LeaseManager>>{Error(UV_EINVAL)};
  if (auto rc = ValidateNodeInfo(info); !rc) {
    return Result<std::shared_ptr<LeaseManager>>{Error(rc.error())};
  }
  if (lease.ttl.count() > 0 && lease.heartbeat_interval.count() > 0 &&
      lease.ttl < lease.heartbeat_interval * 2) {
    return Result<std::shared_ptr<LeaseManager>>{Error(UV_EINVAL)};
  }
  return std::shared_ptr<LeaseManager>(
      new LeaseManager(std::move(registry), std::move(info), lease, std::move(load)));
}

Task<Result<void>> LeaseManager::RegisterOnce(CancelToken token) {
  if (token.cancelled()) co_return Error(UV_ECANCELED);
  if (epoch_ == 0) {
    auto registered = co_await registry_->Register(info_, lease_);
    if (!registered) co_return Error(registered.error());
    epoch_ = registered.value();
    co_return Result<void>{};
  }
  // 已注册：退化为一次心跳，避免重复注册把 epoch 顶掉（自己顶自己也会让其它
  // 节点看到一次 registered 抖动）。
  if (load_) info_.load = load_();
  auto beat = co_await registry_->Heartbeat(info_.node_id, epoch_, info_.load);
  if (!beat) {
    ++stats_.heartbeat_failures;
    co_return Error(beat.error());
  }
  ++stats_.heartbeats;
  co_return Result<void>{};
}

Task<Result<void>> LeaseManager::Run(CancelToken token) {
  if (epoch_ == 0) {
    auto registered = co_await RegisterOnce(token);
    if (!registered) co_return Error(registered.error());
  }

  const auto interval = lease_.heartbeat_interval.count() > 0 ? lease_.heartbeat_interval
                                                             : std::chrono::milliseconds(5000);
  while (true) {
    if (token.cancelled()) co_return Error(UV_ECANCELED);
    auto slept = co_await SleepFor(interval, token);
    if (!slept) co_return Error(slept.error());

    if (load_) info_.load = load_();
    auto beat = co_await registry_->Heartbeat(info_.node_id, epoch_, info_.load);
    if (beat) {
      ++stats_.heartbeats;
      continue;
    }
    ++stats_.heartbeat_failures;
    if (beat.error() == UV_EPERM) ++stats_.epoch_conflicts;
    // 单次失败不退出：网络抖一下就自杀的服务不叫服务。持续失败由调用方的
    // 监控看 `stats()` / `RegistryStats::heartbeat_failures` 决定要不要摘流量。
  }
}

Task<Result<void>> LeaseManager::BeginDraining() {
  if (epoch_ == 0) co_return Error(UV_EINVAL);
  info_.status = NodeStatus::kDraining;
  auto updated = co_await registry_->UpdateStatus(info_.node_id, epoch_, NodeStatus::kDraining);
  if (!updated) co_return Error(updated.error());
  co_return Result<void>{};
}

Task<Result<void>> LeaseManager::Deregister() {
  if (epoch_ == 0) co_return Result<void>{};
  auto removed = co_await registry_->Deregister(info_.node_id, epoch_);
  if (!removed) co_return Error(removed.error());
  epoch_ = 0;
  co_return Result<void>{};
}

}  // namespace registry
}  // namespace uvpp

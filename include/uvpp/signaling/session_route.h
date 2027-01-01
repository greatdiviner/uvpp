// uvpp - `sig:route:{peer_id}` 的写侧（会话路由表：peer 现在挂在哪个节点）。
//
// SPDX-License-Identifier: MIT
//
// 读侧早就有：`PushRouteResolver` / `RedisPushRouteResolver`（`MGET sig:route:*`），
// 房间扇出与 push 协调器都在用它。但**从来没有人写**——跨节点扇出因此在真集群里永远把
// 对端当成 offline。本模块补那一半：
//
//   * `PushRouteWriter`         —— 最窄写端口：`Put` / `Touch` / `Retract`。
//   * `MemoryPushRouteWriter`   —— 进程内实现（单机 / `MemoryBus` 部署 / 单测）。
//   * `RedisPushRouteWriter`    —— `SET key node PX ttl`；续期与释放都是 CAS 脚本，
//                                  只有"值仍是本节点"才动手（旧断开不得删新路由）。
//   * `SessionRouteKeeper`      —— 把"注册 / 心跳 / 断开"翻译成上面的三种写，并负责：
//                                  续期节流、失败记账、本进程在线集合（排空对账用）。
//
// 为什么 TTL 而不是显式清理：节点被 kill -9 时没人能删自己的键。TTL（默认 60 s）+ 周期
// 续期（默认 20 s）保证崩溃残留最多活一个 TTL；显式 `Retract` 只是把窗口压到 0，不是
// 正确性的唯一依赖。

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

#include <uvpp/core/error.h>
#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/core/export.h>
#include <uvpp/features.h>
#include <uvpp/signaling/push_delivery.h>
#include <uvpp/signaling/redis_media.h>

namespace uvpp {
namespace signaling {

/// `sig:route` 的默认 TTL 与续期间隔（与 `sig:conn` 的 45 s / 心跳 15 s 错开，
/// 不留同一个到期时刻，避免一次 Redis 抖动同时掉两套键）。
inline constexpr std::chrono::milliseconds kSessionRouteTtl{60'000};
inline constexpr std::chrono::milliseconds kSessionRouteRefresh{20'000};

/// 写侧端口。语义与 `PushRouteResolver` 对称：一个 peer 在某一时刻只应该有一个"主节点"。
class UVPP_API PushRouteWriter {
 public:
  virtual ~PushRouteWriter() = default;

  /// 写入或覆盖（`SET key node PX ttl`）。注册时调用。
  virtual Task<Result<void>> Put(std::string_view peer_id, std::string_view node_id,
                                 std::chrono::milliseconds ttl) = 0;

  /// 续期：只有值仍是 `node_id` 时才续。`false` = 已被别的节点接管。
  virtual Task<Result<bool>> Touch(std::string_view peer_id, std::string_view node_id,
                                   std::chrono::milliseconds ttl) = 0;

  /// 按 owner 释放：`false` = 已被接管（旧连接的断开事件不得删新路由）。
  virtual Task<Result<bool>> Retract(std::string_view peer_id, std::string_view node_id) = 0;
};

/// 进程内实现：直接写 `MemoryPushRouteResolver` 的那张表。
/// 没有 TTL（进程内表与进程同寿命），`Touch` 只核对 owner。
class UVPP_API MemoryPushRouteWriter final : public PushRouteWriter {
 public:
  static std::shared_ptr<MemoryPushRouteWriter> Create(
      std::shared_ptr<MemoryPushRouteResolver> routes);

  Task<Result<void>> Put(std::string_view peer_id, std::string_view node_id,
                         std::chrono::milliseconds ttl) override;
  Task<Result<bool>> Touch(std::string_view peer_id, std::string_view node_id,
                           std::chrono::milliseconds ttl) override;
  Task<Result<bool>> Retract(std::string_view peer_id, std::string_view node_id) override;

  std::shared_ptr<MemoryPushRouteResolver> routes() const noexcept { return routes_; }

 private:
  explicit MemoryPushRouteWriter(std::shared_ptr<MemoryPushRouteResolver> routes)
      : routes_(std::move(routes)) {}

  std::shared_ptr<MemoryPushRouteResolver> routes_;
};

#if UVPP_HAS_REDIS

/// `sig:route:{peer}` 的脚本计划（对外暴露，便于单测断言 KEYS/ARGV 形状）。
UVPP_API PlannedRedisCommand PlanRoutePut(std::string_view key, std::string_view node_id,
                                          std::chrono::milliseconds ttl);
UVPP_API PlannedRedisCommand PlanRouteTouch(std::string_view key, std::string_view node_id,
                                            std::chrono::milliseconds ttl);
UVPP_API PlannedRedisCommand PlanRouteRetract(std::string_view key, std::string_view node_id);

/// Redis 实现：`Put` 是单条 `SET ... PX`；`Touch` / `Retract` 是"只有仍是我的才动手"
/// 的 CAS 脚本——和 `sig:conn` 同一套理由：并发重连下 get-then-set 必然撕裂。
class UVPP_API RedisPushRouteWriter final : public PushRouteWriter {
 public:
  static std::shared_ptr<RedisPushRouteWriter> Create(
      std::shared_ptr<SignalingRedisExecutor> executor, PushDeliveryKeys keys = {});
  static std::shared_ptr<RedisPushRouteWriter> Create(std::shared_ptr<store::redis::Client> client,
                                                      PushDeliveryKeys keys = {});

  Task<Result<void>> Put(std::string_view peer_id, std::string_view node_id,
                         std::chrono::milliseconds ttl) override;
  Task<Result<bool>> Touch(std::string_view peer_id, std::string_view node_id,
                           std::chrono::milliseconds ttl) override;
  Task<Result<bool>> Retract(std::string_view peer_id, std::string_view node_id) override;

  const PushDeliveryKeys& keys() const noexcept { return keys_; }

 private:
  RedisPushRouteWriter(std::shared_ptr<SignalingRedisExecutor> executor, PushDeliveryKeys keys)
      : executor_(std::move(executor)), keys_(std::move(keys)) {}

  Task<Result<store::redis::Reply>> Exec(const store::redis::Command& command);
  Task<Result<bool>> ExecCas(const store::redis::Command& command);

  std::shared_ptr<SignalingRedisExecutor> executor_;
  PushDeliveryKeys keys_;
};

#endif  // UVPP_HAS_REDIS

/// 会话路由记账（与 loop 同线程读写；`stats()` 给指标/排障用）。
struct UVPP_API SessionRouteStats {
  std::uint64_t published = 0;
  std::uint64_t refreshed = 0;
  std::uint64_t reclaimed = 0;        ///< 续期时发现被别人占，重新写回自己
  std::uint64_t retracted = 0;
  std::uint64_t retract_skipped = 0;  ///< 断开时发现已被接管（没删别人的路由）
  std::uint64_t publish_failures = 0;
  std::uint64_t refresh_failures = 0;
  std::uint64_t retract_failures = 0;
  std::uint64_t throttled = 0;        ///< 续期被节流掉（距上次不足 `refresh`）
  std::uint64_t sweeps = 0;
};

struct UVPP_API SessionRouteOptions {
  /// 本节点 id，写进 `sig:route:{peer}` 的值。
  std::string node_id;
  std::chrono::milliseconds ttl = kSessionRouteTtl;
  std::chrono::milliseconds refresh = kSessionRouteRefresh;
  /// `ttl < refresh` 是配置错误（键会先过期），`Create()` 会拒绝。
  bool validate() const noexcept {
    return !node_id.empty() && ttl.count() > 0 && refresh.count() > 0 && ttl > refresh;
  }
};

/// 把"注册 / 心跳 / 断开"翻译成 `sig:route` 的写操作。
///
/// 线程模型：与 loop 同线程（所有方法都是协程，内部 `co_await` 端口）。
class UVPP_API SessionRouteKeeper {
 public:
  static std::shared_ptr<SessionRouteKeeper> Create(std::shared_ptr<PushRouteWriter> writer,
                                                    SessionRouteOptions options);

  /// 注册成功后调用：始终写一次（幂等覆盖），并把 peer 记进在线集合。
  Task<Result<void>> OnRegistered(std::string_view peer_id, std::uint64_t now_ms);
  /// 路由**已经被别人写进去**时调用（合并认领脚本：`ConnLease` 把 `sig:route` 和
  /// `sig:conn` 在同一条 `EVAL` 里写了）。这里只更新本进程的在线集合，不再多发一次 SET：
  /// `live()` / `tracked()` / `Sweep()` 都靠这个集合，它必须和真实现场一致。
  void MarkPublished(std::string_view peer_id, std::uint64_t now_ms);
  /// 续期**已经**在合并心跳脚本里做完了（`ConnLease::OnHeartbeat` 的 `route` 位为真）：
  /// 只推进节流时钟并记账，不再发命令。
  void MarkRefreshed(std::string_view peer_id, std::uint64_t now_ms);
  /// 合并心跳发现路由键不在/被别人占了，而我们的连接还活着：必须抢回来。
  /// 这是**唯一**会因为心跳而发 `Put` 的路径（正常续期只 `Touch`）。
  Task<Result<void>> MarkReclaimed(std::string_view peer_id, std::uint64_t now_ms);

  /// 心跳/任意上行包调用：距上次不足 `refresh` 直接返回 `true`（节流），否则续期；
  /// 续期时发现被接管则重新写回自己（我们的连接还活着，路由必须指向我们）。
  Task<Result<bool>> OnHeartbeat(std::string_view peer_id, std::uint64_t now_ms);
  /// 连接关闭后调用：按 owner 释放。
  Task<Result<bool>> OnDetached(std::string_view peer_id);
  /// 定时扫描：把所有"该续期"的 peer 续一遍。返回本次续期成功的条数。
  Task<Result<std::size_t>> Sweep(std::uint64_t now_ms);
  /// 停服收尾：尽力把在线集合里的路由全删掉（失败只记账）。
  Task<void> RetractAll();

  bool tracked(std::string_view peer_id) const {
    return last_refresh_ms_.find(std::string(peer_id)) != last_refresh_ms_.end();
  }
  /// 本进程认为仍在线的路由条数——`AccessRouteReconciler` 的口径。
  std::size_t live() const noexcept { return last_refresh_ms_.size(); }
  const SessionRouteStats& stats() const noexcept { return stats_; }
  const SessionRouteOptions& options() const noexcept { return options_; }
  std::shared_ptr<PushRouteWriter> writer() const noexcept { return writer_; }

 private:
  SessionRouteKeeper(std::shared_ptr<PushRouteWriter> writer, SessionRouteOptions options)
      : writer_(std::move(writer)), options_(std::move(options)) {}

  std::shared_ptr<PushRouteWriter> writer_;
  SessionRouteOptions options_;
  SessionRouteStats stats_{};
  /// peer_id → 上次写成功（Put/Touch）的毫秒时刻。它是"在线集合"而不是缓存：
  /// 只有它非空时排空对账才认为没有残留路由。
  std::map<std::string, std::uint64_t, std::less<>> last_refresh_ms_;
};

}  // namespace signaling
}  // namespace uvpp

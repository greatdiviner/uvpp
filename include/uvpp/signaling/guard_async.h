// uvpp - 准入流水线的协程版（幂等走 `AsyncIdempotencyStore`）。
//
// SPDX-License-Identifier: MIT
//
// 只在 `UVPP_HAS_REDIS=1` 时编译：本头的全部意义是把 `AsyncIdempotencyStore`
// （`redis_media.h`）接进 `SignalingGuard` 的租户包路径。
//
// 为什么不是把 `SignalingGuard` 改成协程类：`SignalingGuard` 的限流、nonce、序号窗口
// 都是纯内存判定、微秒级，没有 IO；真正会阻塞的只有幂等那一步。把整类协程化会让
// 「只做限流」的调用方也被迫进协程。所以用适配器把「有 IO 的那一段」单独拎出来。

#pragma once

#include <uvpp/core/export.h>

#if UVPP_HAS_REDIS

#include <uvpp/core/result.h>
#include <uvpp/core/task.h>
#include <uvpp/signaling/guard.h>
#include <uvpp/signaling/redis_media.h>

#include <memory>
#include <string>
#include <string_view>

namespace uvpp {
namespace signaling {

/// 租户包准入的协程版：幂等 `Begin()` 走异步端口，序号窗口仍由 `SignalingGuard` 判定。
///
/// 语义与 `SignalingGuard::OnTenantPacket` 逐条对齐（`process`/`duplicate`/`gap`/
/// `resync_required`/`error`），差别只有两处：
///   1. 幂等命中/缺口时用异步端口 `Abort()`，不会在 loop 线程上等一次往返；
///   2. Redis 出错时返回 `Result` 错误而不是当作「新消息」放行——宁可 503 也不能
///      把同一条消息执行两遍。
class UVPP_API SignalingGuardAsync {
 public:
  SignalingGuardAsync(SignalingGuard& guard, std::shared_ptr<AsyncIdempotencyStore> idempotency)
      : guard_(guard), idempotency_(std::move(idempotency)) {}

  /// 上行租户包：先幂等（异步）、再序号（同步内存判定）。
  Task<Result<TenantGuardOutcome>> OnTenantPacket(std::string_view scope,
                                                  const wire::TenantPacket& packet,
                                                  std::uint64_t now_ms);

  /// 业务成功：落幂等结果（24 h）。
  Task<Result<void>> CompleteTenantPacket(std::string_view client_msg_id, std::string result,
                                          std::uint64_t now_ms);
  /// 业务失败且可安全重试：释放占位。
  Task<Result<void>> FailTenantPacket(std::string_view client_msg_id);

  SignalingGuard& guard() noexcept { return guard_; }
  AsyncIdempotencyStore* idempotency() noexcept { return idempotency_.get(); }

 private:
  SignalingGuard& guard_;
  std::shared_ptr<AsyncIdempotencyStore> idempotency_;
};

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS

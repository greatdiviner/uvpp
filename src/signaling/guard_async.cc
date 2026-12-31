// uvpp - 准入流水线协程版实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/signaling/guard_async.h>

#if UVPP_HAS_REDIS

namespace uvpp {
namespace signaling {

Task<Result<TenantGuardOutcome>> SignalingGuardAsync::OnTenantPacket(
    std::string_view scope, const wire::TenantPacket& packet, std::uint64_t now_ms) {
  TenantGuardOutcome outcome;
  const std::string& msg_id = packet.header.client_msg_id;

  // 1) 幂等：没有 client_msg_id 时跳过（与同步路径一致）。
  if (!msg_id.empty() && idempotency_ != nullptr) {
    auto begun = co_await idempotency_->Begin(msg_id, now_ms);
    if (!begun) co_return Error(begun.error());
    outcome.idempotency = *begun;
    if (!outcome.idempotency.should_process()) {
      outcome.process = false;
      outcome.duplicate = outcome.idempotency.duplicate();
      if (outcome.duplicate) {
        outcome.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kUnspecified);
      } else {
        outcome.error.code = static_cast<std::uint32_t>(wire::ErrorCode::kServerBusy);
        outcome.error.retryable = true;
        outcome.error.retry_after_ms = outcome.idempotency.retry_after_ms;
      }
      co_return outcome;
    }
  }

  // 2) 序号窗口（纯内存）：判定逻辑只有一份，见 `SignalingGuard::ObserveTenantSeq`。
  TenantGuardOutcome seq_outcome = guard_.ObserveTenantSeq(scope, packet.header.tenant_seq, now_ms);
  outcome.seq = seq_outcome.seq;
  outcome.process = seq_outcome.process;
  outcome.duplicate = seq_outcome.duplicate;
  outcome.gap = seq_outcome.gap;
  outcome.resync_required = seq_outcome.resync_required;
  outcome.error = seq_outcome.error;

  // 序号层判死时释放占位，客户端可用同一 msg_id 重试；释放失败不影响判定结果
  // （占位有 30 s TTL 兜底），所以这里只吞掉错误。
  if (!outcome.process && !msg_id.empty() && idempotency_ != nullptr) {
    (void)co_await idempotency_->Abort(msg_id);
  }
  co_return outcome;
}

Task<Result<void>> SignalingGuardAsync::CompleteTenantPacket(std::string_view client_msg_id,
                                                            std::string result,
                                                            std::uint64_t now_ms) {
  if (client_msg_id.empty() || idempotency_ == nullptr) co_return Result<void>{};
  co_return co_await idempotency_->Commit(client_msg_id, std::move(result), now_ms);
}

Task<Result<void>> SignalingGuardAsync::FailTenantPacket(std::string_view client_msg_id) {
  if (client_msg_id.empty() || idempotency_ == nullptr) co_return Result<void>{};
  co_return co_await idempotency_->Abort(client_msg_id);
}

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_REDIS

// uvpp - 租户上行消息的分发与回包映射（PLAN-SIGNALING §14 L9 第八片）。
//
// SPDX-License-Identifier: MIT
//
// 两件事：把 `PacketType::kTenantMessage` 的 payload 解成 `TenantPacket`，以及把准入结论
// （`TenantGuardOutcome`）翻成回包（`Ack` 回放 / `Error` 可重试）。都是纯函数，没有 IO，
// 因此可以在没有真实连接的情况下断言——进程外壳只负责「解 → 准入 → 交业务 → 回包」这条链。

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/signaling/guard.h>
#include <uvpp/signaling/signaling_wire.h>

#include <string>
#include <string_view>

namespace uvpp {
namespace signaling {

/// 从上行 `Packet` 解出 `TenantPacket`。
///
/// 只接受 `kTenantMessage`；类型不对回 `UV_EINVAL`，payload 解不开回 `UV_EPROTO`。
UVPP_API Result<wire::TenantPacket> DecodeTenantRequest(const wire::Packet& packet);

/// 准入结论 → 回包。
///
/// - `process == true` 且 `result` 非空：回 `Ack{code=0, message=result}`；
/// - `duplicate`：同上，`result` 用调用方回放的上次结果（0 长也照样回 Ack）；
/// - `gap`：回 `Error{kUnspecified, retryable=true}`，提示客户端补拉后重发；
/// - `resync_required`：回 `Error{kSessionInvalid, retryable=false}`；
/// - 其余（非法序号等）：回 `Error{outcome.error}`。
///
/// 返回的 `Packet` 已经填好 `request_id` / `trace_id` / `packet_id`，可直接 `SendPacket`。
UVPP_API Result<wire::Packet> BuildTenantReply(const wire::Packet& request,
                                               const TenantGuardOutcome& outcome,
                                               std::string_view result);

}  // namespace signaling
}  // namespace uvpp

// uvpp - `rpc::Frame` 的 payload 定为 `uvpp.v1.Envelope`（PLAN-PROTOBUF §5 P5）。
//
// SPDX-License-Identifier: MIT
//
// 24 字节 UVR1 头**保留**：它承担的是传输层职责（分帧、请求/响应配对、取消帧、并发上限），
// 这些语义不属于信封，搬进 Envelope 只会让"取消一个还没 decode 的帧"变成不可能。
// 换掉的是 payload：以前是 opaque bytes，现在约定为 `Envelope` 字节，于是所有走 rpc 的
// 服务（PCDN 后端进程间调用、uvppd 角色间调用）自动拿到 module / msg_type / trace_id /
// 租户（再套一层 ModulePacket 时）/ 状态码，不用各自再编一套。
//
// 兼容：`method` 字符串**保留**。它承担 rpc 层的路由与日志可读性（"谁在调谁"），
// 与 `header.module + msg_type` 是两套坐标——前者面向运维日志，后者面向协议演进。
// 旧对端（读 opaque payload 的）在 `UVPP_WIRE_PROTOBUF=OFF` 构型下照旧工作。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/rpc/rpc.h>

#if defined(UVPP_HAS_RPC) && UVPP_HAS_RPC && defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <cstdint>
#include <string>
#include <string_view>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/proto/envelope.h>

namespace uvpp {
namespace rpc {

/// 一次调用在信封里需要的元数据。`module`/`msg_type` 是必填（`EnvelopeHeader` 的
/// 校验规则：`MODULE_UNSPECIFIED`、`msg_type == 0` 都会被拒）。
struct UVPP_API CallEnvelope {
  v1::Module module = v1::MODULE_UNSPECIFIED;
  std::uint32_t msg_type = 0;
  std::string trace_id;
  std::uint64_t seq = 0;
  /// 额外置位（例如 `kReliable`）；`kResponse` 由 `SetEnvelopePayload` 按 `frame.type` 自动补。
  std::uint32_t flags = 0;
};

/// 把 `body` 封成 `Envelope` 塞进 `frame->payload`；`request_id` 取 `frame->id`。
/// 响应帧额外把 `Frame::status` 镜像到 `header.status`（业务侧读一个地方就够）。
/// 校验失败 `UV_EINVAL`（module/msg_type 缺失、trace_id 超长），超限 `UV_EMSGSIZE`。
UVPP_API Result<void> SetEnvelopePayload(Frame* frame, const CallEnvelope& meta,
                                         std::string_view body);

/// 从 `frame.payload` 解出信封。坏字节 `UV_EPROTO`；版本/编码/未知 module `UV_ENOTSUP`。
/// 订阅通知（`kNotify`）与请求/响应走同一套解析。
UVPP_API Result<v1::Envelope> GetEnvelopePayload(const Frame& frame);

}  // namespace rpc
}  // namespace uvpp

#endif  // UVPP_HAS_RPC && UVPP_HAS_WIRE_PROTOBUF

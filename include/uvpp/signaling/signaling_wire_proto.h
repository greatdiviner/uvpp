// uvpp - signaling 帧 ↔ uvpp.v1.Envelope 的外层映射（PLAN-PROTOBUF §5 P5）。
//
// SPDX-License-Identifier: MIT
//
// 目的只有一个：让 signaling 的对外帧和 PCDN 后端各服务走**同一套外层信封**
// （`uvpp.v1.Envelope`，module = `MODULE_SIGNALING`），网关/限流/审计/转发因此不必
// 认识第二套帧格式；而 signaling 自己的 TLV 体**一个字节都不动**——`Fields()` 之后
// 各 op 的解析代码、以及所有 S6/S6b 用例继续按原样工作。
//
// 映射表（signaling::flags -> uvpp::proto::envelope_flags）：
//
//   | signaling    | 位   | uvpp.v1      | 位   |
//   | ------------ | ---- | ------------ | ---- |
//   | kReliable    | 0x01 | kReliable    | 0x04 |
//   | kAckRequested| 0x02 | kAckRequired | 0x01 |
//   | kResponse    | 0x04 | kResponse    | 0x02 |
//   | kControl     | 0x08 | kControl     | 0x08 |
//   | kEncrypted   | 0x10 | （无对应位） |  —   |
//
// 位号不同（两张表各自冻结，谁也不能为了对齐去改对方），所以是**逐位搬运**而不是整字拷贝；
// `kEncrypted` 在统一信封里没有对应位，留在 `SignalingFrame.flags` 里原样保存。
//
// 解码侧对 `msg_type` **宽容**：signaling 协议本身允许业务扩展类型（0x80 起），
// 未知类型由上层按 `Status::kUnsupported` 回，而不是让传输层拒帧——这一点与
// P3b（资源面：未知 msg_type 即 `UV_ENOTSUP`）有意不同，因为那边 msg_type 是闭集。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/signaling/signaling.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace signaling {

/// `Envelope::type` 是 `uint8_t`；统一信封的 `msg_type` 是 `uint32`，越界即视为坏帧。
inline constexpr std::uint32_t kMaxSignalMsgType = 0xFFu;

/// signaling::flags -> `uvpp::proto::envelope_flags`（见头注释的映射表）。
UVPP_API std::uint32_t ToEnvelopeFlags(std::uint8_t signal_flags) noexcept;

/// `envelope_flags` -> signaling::flags 的语义位；`kEncrypted` 等没有对应位的
/// 位由 `original`（`SignalingFrame.flags`）补齐。
UVPP_API std::uint8_t FromEnvelopeFlags(std::uint32_t envelope_flags,
                                        std::uint8_t original) noexcept;

/// 一帧 -> `uvpp.v1.Envelope` 字节。
/// 上限：整包 > `proto::kMaxEnvelopeBytes` 时 `UV_EMSGSIZE`；`body` 超过
/// `kDefaultMaxMessageBytes` 时同样 `UV_EMSGSIZE`（与旧帧解码器同一把尺子）。
UVPP_API Result<std::string> EncodeSignalingEnvelope(const Envelope& frame);

/// `uvpp.v1.Envelope` 字节 -> 一帧。
/// 坏字节 `UV_EPROTO`；`module != MODULE_SIGNALING` 或版本/编码不认识 `UV_ENOTSUP`；
/// `msg_type > 0xFF` `UV_EPROTO`（`type` 只有 8 位，超了没法保真）。
UVPP_API Result<Envelope> DecodeSignalingEnvelope(std::string_view bytes);

/// `EncodeSignalingEnvelope` 的 `std::vector` 版本（与其它 wire bridge 保持一致）。
UVPP_API Result<std::vector<std::uint8_t>> EncodeSignalingEnvelopeBytes(const Envelope& frame);

}  // namespace signaling
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF

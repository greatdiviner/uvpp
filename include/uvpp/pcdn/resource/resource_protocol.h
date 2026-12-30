// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file resource_protocol.h
/// @brief PCDN 资源面统一控制信封（`docs/PLAN-PROTOBUF.md` §5 P3b）。
///
/// 同一套 C++ 接口（`Header`/`Envelope`/`PeekHeader`/`DecodeEnvelope`/`EncodeEnvelope`）
/// 对应两种线上格式，由 `UVPP_PROTOBUF` 决定：
///
/// | 构型 | 线上格式 |
/// | --- | --- |
/// | `UVPP_PROTOBUF=ON`（v5.84.0 起默认路径） | `uvpp.v1.Envelope{ header{module=MODULE_INDEX, msg_type, request_id, status, wire_version, flags}, payload=<裸字节> }` |
/// | `UVPP_PROTOBUF=OFF` | v1 定长头（`Magic u16 = 0x5550 | Version u8 | Flags u8 | MessageType u16 | RequestId u64 | Status u16 | PayloadLength u32`）+ payload |
///
/// **payload 不二次封装**（PLAN §9 例外清单）：`BlockRequest`/`PieceResponse` 的体是块/片裸字节，
/// 逐字节原样放进 `Envelope.payload`，不再套一层业务消息。控制头（类型、请求号、结果码）
/// 则收进 `EnvelopeHeader`，与其它控制面服务共用同一套信封，网关/限流/审计读同一批字段。
///
/// `MessageType` 的数值直接作为 `EnvelopeHeader.msg_type`（`0x0010`～`0x0061`），`Status` 作为
/// `EnvelopeHeader.status`（0～18）：两个枚举的值保持不变，所以抓包、日志、既有实现对照仍按原表，
/// 同时 `status` 与其它模块的控制面结果码共用一个字段。`flags` 在 v1 必须为 0
/// （`EnvelopeHeader.flags` 的 bit0～bit3 本协议不使用）。
///
/// 解码的 payload **不再指向输入缓冲**：protobuf 解析会把 `payload` 拷进消息对象，
/// 所以 `Envelope::payload` 指向 `Envelope::owned_payload`（构造它的那条消息），
/// 生命周期与 `Envelope` 相同。OFF 构型仍是零拷贝指向输入。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace pcdn {
namespace resource {

/// 旧定长头的魔数（`0x55 0x50` = "UP"）。**仅 `UVPP_PROTOBUF=OFF` 的线上格式使用**；
/// protobuf 构型下它只作为文档与迁移对照保留，不再出现在字节里。
inline constexpr std::uint16_t kMagic = 0x5550;
/// 协议版本。两种构型都固定 1（protobuf 构型写进 `EnvelopeHeader.wire_version`）；
/// 不兼容版本直接 `UV_ENOTSUP`，不做隐式降级。
inline constexpr std::uint8_t kVersion = 1;
/// 旧定长头长度：2 + 1 + 1 + 2 + 8 + 2 + 4。**仅 OFF 构型使用**：protobuf 构型没有定长头，
/// payload 的偏移由 protobuf 自身携带（`kEnvelopeHeaderBytes` 在此构型下为 0）。
#if defined(UVPP_HAS_PROTOBUF) && UVPP_HAS_PROTOBUF
inline constexpr std::size_t kEnvelopeHeaderBytes = 0;
#else
inline constexpr std::size_t kEnvelopeHeaderBytes = 20;
#endif
/// 单条消息上限 4 MiB（§3.2）。piece 批量响应也受这条约束。
inline constexpr std::uint32_t kMaxMessageBytes = 4u << 20;

/// 消息类型（§3.4）。`0x0030/0x0031` 是 v1 保留位，不强制使用。
enum class MessageType : std::uint16_t {
  kDeployBlockRequest = 0x0010,       ///< 索引服务 → 节点
  kDeployBlockResponse = 0x0011,      ///< 节点 → 索引服务
  kResourceNodeListRequest = 0x0020,  ///< 客户端 → 索引服务
  kResourceNodeListResponse = 0x0021, ///< 索引服务 → 客户端
  kResourceBindRequest = 0x0030,      ///< 保留
  kResourceBindResponse = 0x0031,     ///< 保留
  kBlockRequest = 0x0040,             ///< 客户端 → 节点
  kBlockResponse = 0x0041,            ///< 节点 → 客户端
  kPieceRequest = 0x0050,             ///< 客户端 → 节点
  kPieceResponse = 0x0051,            ///< 节点 → 客户端（可分片多条）
  kDeleteBlockCommandRequest = 0x0060,  ///< 索引服务 → 节点
  kDeleteBlockCommandResponse = 0x0061, ///< 节点 → 索引服务
};

/// 业务状态码（§3.5）。请求的 `Status` 必须为 0，响应携带结果。
enum class Status : std::uint16_t {
  kOk = 0,
  kError = 1,
  kBadArgument = 2,
  kResourceNotFound = 3,
  kResourceIdentityMismatch = 4,
  kBlockNotFound = 5,
  kPieceNotFound = 6,
  kLayoutError = 7,
  kHashMismatch = 8,
  kTicketInvalid = 9,
  kTicketExpired = 10,
  kPermissionDenied = 11,
  kNodeUnavailable = 12,
  kNodeOverloaded = 13,
  kDataIncomplete = 14,
  kInternal = 15,
  kRetryRequired = 16,
  kRateLimited = 17,
  kUnsupported = 18,
};

/// 定长头解出来的字段。`payload_length` 是线上声明的长度，不是剩余字节数。
struct UVPP_API Header {
  std::uint8_t version = kVersion;
  std::uint8_t flags = 0;
  MessageType type = MessageType::kDeployBlockRequest;
  std::uint64_t request_id = 0;
  Status status = Status::kOk;
  std::uint32_t payload_length = 0;
};


/// 一条完整消息。
///
/// `payload` 是只读视图：OFF 构型指向解码输入缓冲；protobuf 构型指向 `owned_payload`
/// （`DecodeEnvelope` 从解析出的消息里搬出来的那份拷贝）。两种情形下 `Envelope` 都必须活得比
/// `payload` 长，不要把 `payload` 单独存起来。
struct UVPP_API Envelope {
  std::uint8_t version = kVersion;
  std::uint8_t flags = 0;
  MessageType type = MessageType::kDeployBlockRequest;
  std::uint64_t request_id = 0;
  Status status = Status::kOk;
  std::span<const std::uint8_t> payload;
  /// protobuf 构型的 payload 宿主；OFF 构型为空。`EncodeEnvelope` 忽略它。
  std::shared_ptr<const std::string> owned_payload;
};

struct UVPP_API Limits {
  std::uint32_t max_message_bytes = kMaxMessageBytes;
};

/// 消息类型是否在 v1 定义范围内。未知类型**不是解码错误**：上层应回 `kUnsupported`。
UVPP_API bool IsKnownMessageType(std::uint16_t type) noexcept;

/// 日志/审计用名字；未知值返回 `"unknown"`，不返回 nullptr。
UVPP_API const char* MessageTypeName(std::uint16_t type) noexcept;
UVPP_API const char* StatusName(std::uint16_t status) noexcept;

/// 只校验并读取定长头，越过版本判定。
///
/// 存在的原因是一个具体需求：客户端用了 v2，服务端必须能回一条
/// `Status = kUnsupported` 的**同版本**错误消息，而不是静默断连。
/// 所以 `PeekHeader` 对 `version` 宽容，对 `magic` / 长度 / flags 仍严格。
///
/// 错误：`UV_EPROTO`（短包、magic 不符、flags 非 0、垃圾尾字节；protobuf 构型为：解析失败、
/// `flags` 非 0、`msg_type`/`status` 超出 u16）、`UV_EMSGSIZE`（声明长度或总长越过 `limits`）。
UVPP_API Result<Header> PeekHeader(std::span<const std::uint8_t> in, Limits limits = {});

/// 解码一条完整消息。版本不符返回 `UV_ENOTSUP`；protobuf 构型下模块不是 `MODULE_INDEX`
/// 或 `payload_encoding` 不是 0 也返回 `UV_ENOTSUP`；其余错误同 `PeekHeader`。
///
/// 未知 `MessageType` 不报错（前向兼容），由上层决定回 `kUnsupported`。
UVPP_API Result<Envelope> DecodeEnvelope(std::span<const std::uint8_t> in, Limits limits = {});

/// 编码。`out` 被清空后写入完整消息（头 + payload）。
///
/// 错误：`UV_EMSGSIZE`（payload 超过 4 MiB - 头长）、`UV_EINVAL`（`out` 为空指针）。
UVPP_API Result<void> EncodeEnvelope(const Envelope& envelope, std::vector<std::uint8_t>* out);

/// 便利重载：返回新缓冲。热路径用上面的 `out` 版本复用缓冲。
UVPP_API Result<std::vector<std::uint8_t>> EncodeEnvelope(const Envelope& envelope);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

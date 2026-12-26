// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_RESOURCE_RESOURCE_PROTOCOL_H_
#define UVPP_PCDN_RESOURCE_RESOURCE_PROTOCOL_H_

/// @file resource_protocol.h
/// @brief PCDN v1 资源面统一信封（《PCDN v1 资源索引缓存与数据面协议》§3.3）。
///
/// ```text
/// Magic u16 = 0x5550 | Version u8 | Flags u8 | MessageType u16
/// RequestId u64 | Status u16 | PayloadLength u32 | Payload(TLV)
/// ```
///
/// 为什么资源面不复用 `uvpp::tlv` 与 `uvnp_v2` 的 proto3 wire：
///
/// | 格式 | 现状 | 为什么不能用在这里 |
/// | --- | --- | --- |
/// | `uvpp::tlv` | tag(varint) + len(varint) | 资源面要求 `Tag u16 / Length u32` 定长大端，抓包与跨语言实现都要照文档逐字节对照；varint 会改变字节布局 |
/// | `uvnp_v2` proto wire | 字段号 + wire type，无消息级状态 | 资源面每条消息都要带 `RequestId` 与 `Status`（业务结果码 0～18），proto wire 只能把它们塞成字段，等于自造一套信封 |
///
/// 所以：**两个域并存、互不复用**。`uvnp_v2` 继续只管 p2p 协商，
/// 部署 / 节点列表 / 数据面 / 删除命令全部走本信封。
///
/// 解码是**零拷贝**：`Envelope::payload` 指向调用方缓冲。缓冲活多久，payload 就活多久。

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace pcdn {
namespace resource {

/// 信封魔数。前两字节 `0x55 0x50`（ASCII "UP"）。
inline constexpr std::uint16_t kMagic = 0x5550;
/// 协议版本。v1 固定 1；不兼容版本直接 `UV_ENOTSUP`，不做隐式降级。
inline constexpr std::uint8_t kVersion = 1;
/// 信封定长头：2 + 1 + 1 + 2 + 8 + 2 + 4。
inline constexpr std::size_t kEnvelopeHeaderBytes = 20;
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

/// 一条完整消息。`payload` 指向解码输入缓冲，不拥有数据。
struct UVPP_API Envelope {
  std::uint8_t version = kVersion;
  std::uint8_t flags = 0;
  MessageType type = MessageType::kDeployBlockRequest;
  std::uint64_t request_id = 0;
  Status status = Status::kOk;
  std::span<const std::uint8_t> payload;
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
/// 错误：`UV_EPROTO`（短包、magic 不符、flags 非 0、垃圾尾字节）、
/// `UV_EMSGSIZE`（声明长度或总长越过 `limits`）。
UVPP_API Result<Header> PeekHeader(std::span<const std::uint8_t> in, Limits limits = {});

/// 解码一条完整消息。版本不符返回 `UV_ENOTSUP`；其余错误同 `PeekHeader`。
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

#endif  // UVPP_PCDN_RESOURCE_RESOURCE_PROTOCOL_H_

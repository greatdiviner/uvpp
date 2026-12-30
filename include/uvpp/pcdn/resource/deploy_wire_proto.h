// uvpp - deploy 消息的 Protobuf 编码（`v1::DeployBlockRequest` / `v1::DeployBlockResponse`，P4）。
//
// SPDX-License-Identifier: MIT
//
// 线上形态（`resources_protocol` 的 envelope payload）：
//
//     <旧 TLV 字段…> <tag 0x00FF | len u32_be | v1::DeployBlockRequest 字节>
//
// 与 P3a 的资源索引值同一套"副本骑在额外 TLV 字段上"的做法：老节点按 §3.2 规则 1
// 「未知 Tag 跳过」照旧读到完整旧记录，新节点先扫 `0x00FF` 命中就按 protobuf 解。
//
// 与索引值的差别在**上限**：deploy 的旧 TLV 层给单字段 64 KiB / 整包 1 MiB
// （`DeployLimits()`），所以副本一旦超过 64 KiB 就**不追加**——否则老读侧会
// 把整条请求判成超限（`field_length_above_limit_is_msgsize`），滚动升级期间直接断服务。
// 请求 64 个源节点约 8 KB，正常远低于该线；只有异常构造才会撞到。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/pcdn/resource/deploy.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace pcdn {
namespace resource {

/// 副本字段的天花板：旧 TLV 层的单字段上限（64 KiB）。超过就不追加副本。
inline constexpr std::size_t kDeployProtoCopyMaxBytes = 64u << 10;

/// `DeployBlockRequest` → `v1::DeployBlockRequest` 字节。写侧校验与
/// `ValidateDeployRequest` 同口径（类型/布局常量/块号/源节点数/必填字段）。
UVPP_API Result<std::vector<std::uint8_t>> EncodeDeployRequestProto(
    const DeployBlockRequest& request);

/// `v1::DeployBlockRequest` 字节 → `DeployBlockRequest`。坏字节 `UV_EPROTO`、
/// 未知 `DeployType` `UV_ENOTSUP`、不满足 `ValidateDeployRequest` `UV_EINVAL`。
UVPP_API Result<DeployBlockRequest> DecodeDeployRequestProto(
    std::span<const std::uint8_t> bytes);

/// `DeployBlockResponse` → `v1::DeployBlockResponse` 字节。
UVPP_API Result<std::vector<std::uint8_t>> EncodeDeployResponseProto(
    const DeployBlockResponse& response);

/// `v1::DeployBlockResponse` 字节 → `DeployBlockResponse`（含 `ValidateDeployResponse` 的字段级检查）。
UVPP_API Result<DeployBlockResponse> DecodeDeployResponseProto(
    std::span<const std::uint8_t> bytes);

/// 旧 TLV 值尾部追加副本；副本超过 `kDeployProtoCopyMaxBytes` 或总长超过 1 MiB 时
/// **原样返回旧值**（宁可少一份副本，也不能让老读侧判超限）。
UVPP_API Result<std::vector<std::uint8_t>> AppendDeployProtoCopy(
    std::span<const std::uint8_t> legacy, std::span<const std::uint8_t> proto_body);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF

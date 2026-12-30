// uvpp - registry 的 Protobuf 值编码（`v1::NodeRecord`，P2）。
//
// SPDX-License-Identifier: MIT
//
// 存储形态（Redis HASH）：
//
//     HSET <prefix>:node:<node_id> v2 <v1::NodeRecord>
//
// * 写：**单写 `v2`**（P6 起，5.88.0）。5.80.0–5.87.x 是过渡期双写（同一 `HSET` 里
//   `k=v` + `v2` 都写），P6 到期收掉。
// * 读：**只认 `v2`**（5.92.0 起，旧 `k=v` 读路径已删除）：`HGETALL` 里没有 `v2`
//   的行返回 `UV_EPROTO`（未迁移的旧行）；`v2` 解不开按错误返回，不回落拼装。
//   读策略落在 `DecodeStoredRecordFields()` 一处，`RedisStore::Get()` 只调它。
// * 开关：`UVPP_WIRE_PROTOBUF=OFF`（或 `UVPP_PROTOBUF=OFF`）时本头整体为空，
//   `PlanPut()` 只写旧字段、`RedisStore::Get()` 只读旧字段——与 v5.78.0 完全一致。
//
// 字段号与枚举值冻结在 `proto/uvpp/v1/registry.proto`，由 `check_proto_frozen.py` 守。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/registry/event.h>
#include <uvpp/registry/store.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace uvpp {
namespace registry {

/// `HSET` 里承载整条记录的字段名。与 `k=v` 字段并存，扫到一个就知道有新编码。
inline constexpr std::string_view kRecordProtoField = "v2";
/// 单条记录的上限（节点描述是几十个短字段；超过就是坏数据，不是大对象）。
inline constexpr std::size_t kRecordProtoMaxBytes = 16u << 10;

/// `NodeRecord` → `v1::NodeRecord` 字节。缺 `node_id` / 非法 `public_endpoint`
/// 返回 `UV_EINVAL`；超过 `kRecordProtoMaxBytes` 返回 `UV_EMSGSIZE`。
UVPP_API Result<std::string> EncodeRecordProto(const NodeRecord& record);

/// 字节 → `NodeRecord`。坏字节/截断 `UV_EPROTO`，缺必填 `UV_EINVAL`，
/// 未知角色/状态枚举 `UV_ENOTSUP`（与信封同口径：不认识就拒，不猜）。
UVPP_API Result<NodeRecord> DecodeRecordProto(std::string_view bytes);

/// HGETALL 的扁平 field/value 序列 → `std::optional<NodeRecord>`（5.92.0 起唯一读入口）。
///
/// * 空序列 → `std::nullopt`（键不存在）；
/// * 奇数长度 → `UV_EPROTO`（应答畸形）；
/// * 有字段但**没有 `v2`** → `UV_EPROTO`（5.88.0 前写入、未迁移的旧行；旧读路径已删除，
///   调用方按损坏/未迁移处理，不再尝试 `k=v` 拼装）；
/// * 有 `v2` → `DecodeRecordProto(v2)`，错误原样带回。
UVPP_API Result<std::optional<NodeRecord>> DecodeStoredRecordFields(
    std::span<const std::string_view> fields);

}  // namespace registry
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF
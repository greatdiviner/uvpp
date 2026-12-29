// uvpp - registry 的 Protobuf 值编码（`v1::NodeRecord`，P2）。
//
// 存储形态（Redis HASH）：
//
//     HSET <prefix>:node:<node_id> <legacy k=v fields…> v2 <v1::NodeRecord>
//
// * 新读：HGETALL 里存在 `v2` 字段就按 protobuf 解（不信任逐字段拼装）；
// * 旧读：老进程只认 `k=v` 字段，因此过渡期**双写**（同一 `HSET` 里两类字段都写）。
//   这不是"永久双写"：`docs/PLAN-PROTOBUF.md` §5 的单写目标在 P6 删旧字段时达成，
//   在那之前双写是同版本滚动升级不瞎眼的唯一办法（老副本读不到新编码就等于节点消失）。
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

}  // namespace registry
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF
// uvpp - heat 上报与分片元数据的 Protobuf 编码（`v1::HeatReport` / `v1::HeatShardMeta`，P4）。
//
// 两处形态：
//
// * **上报**：`EncodeHeatReport`/`DecodeHeatReport` 是这版新增的线上编码
//   （此前 `HeatReport` 只存在于进程内，没有字节契约），直接就是 protobuf 字节。
// * **分片元数据**：Redis HASH 里旧文本字段 `t60/t300/t3600/top/rollup` 继续写（双写），
//   副本放进额外的 `v2` 字段——与 registry（P2）同形，滚动升级期间老副本读文本仍能拿到 tick 时钟。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/pcdn/resource/heat_aggregate.h>

#include <string_view>

namespace uvpp {
namespace pcdn {
namespace heat {

/// 分片元数据副本在 Redis HASH 里的字段名（v2；即使 WIRE_PROTOBUF=OFF 也要用于跳过旧读）。
inline constexpr std::string_view kShardMetaProtoField = "v2";

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace pcdn {
namespace heat {

/// 单条上报上限（4 MiB，与资源面消息上限同一把尺子）。
inline constexpr std::size_t kHeatReportMaxBytes = 4u << 20;

/// 一条上报 → protobuf 字节。空 `node_id`、非法 `HeatKey`（kind 不在 1/2、file 键摘要全零）
/// 或条数超限 `UV_EINVAL`。
UVPP_API Result<std::vector<std::uint8_t>> EncodeHeatReport(const HeatReport& report);

/// protobuf 字节 → 上报。坏字节/超限见上；未知枚举无（本消息不含枚举）。
UVPP_API Result<HeatReport> DecodeHeatReport(std::span<const std::uint8_t> bytes);

/// `ShardMeta` → protobuf 字节（写进 HASH 的 `v2` 字段）。
UVPP_API Result<std::vector<std::uint8_t>> EncodeShardMetaProto(const ShardMeta& meta);

/// protobuf 字节 → `ShardMeta`。
UVPP_API Result<ShardMeta> DecodeShardMetaProto(std::span<const std::uint8_t> bytes);

}  // namespace heat
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF

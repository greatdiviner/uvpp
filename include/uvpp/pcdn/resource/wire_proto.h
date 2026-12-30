// uvpp - 资源索引值的 Protobuf 编码（`v1::BlockEntry` / `v1::FileMeta`，P3a）。
//
// SPDX-License-Identifier: MIT
//
// 存储形态（Redis STRING，见 `proto/uvpp/v1/index.proto` 头注释）：
//
//     <旧 TLV 字段…> <tag 0x00FF | len u32_be | v1::BlockEntry 字节>
//
// 为什么把 protobuf 副本**当成一个额外 TLV 字段**追加，而不是单独一个键或做一个新前缀：
//
// * 旧读侧按 §3.2 规则 1「未知 Tag 跳过」处理，扫到 `0x00FF` 直接 continue，后面的旧字段
//   照旧解析——滚动升级期间老副本读到的仍是完整记录，不会把索引条目当成不存在；
// * 新读侧先扫 `0x00FF`：找到就按 protobuf 解（不再拼十几个 tag），没找到就回落旧 TLV；
// * 一次写、一个键、一条 TTL，不需要维护两份键的原子性。
//
// 代价是过渡期每条值多存一份（约一倍）。这是有意的：资源索引在 Redis-only 部署里就是权威存储，
// 让老副本"读不到"等于丢数据，比多占一份内存昂贵得多。
//
// **P6 定案**：`0x00FF` 不再改名成正式字段号（曾考虑 `0x000F`）。它已经是冻结的线上常量——
// 改名换来的是"看着整齐"，代价是要再开一段双读窗口与一次全量数据重写，收益为零。
// 旧字段继续随写（双写）；何时只留副本由后续版本按数据迁移进度决定，接口不变。
//
// 开关：`UVPP_WIRE_PROTOBUF=OFF`（或 `UVPP_PROTOBUF=OFF`）时本头整体为空，值编码与 v5.80.0 一致。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/pcdn/resource/redis_index.h>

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

/// 承载"整条 protobuf 副本"的 TLV tag。旧 tag 表最大到 `0x010C`，`0x00FF` 是空档。
inline constexpr std::uint16_t kProtoCopyTag = 0x00FF;
/// 单条值的上限（与资源面单消息上限同一把尺子）。
inline constexpr std::size_t kIndexValueMaxBytes = 4u << 20;

/// `BlockEntry` → `v1::BlockEntry` 字节。写侧自洽检查与 `EncodeBlockEntry` 相同
/// （`replica_count`、`index_version`、`LayoutAccepts`），另外校验字符串长度上限。
UVPP_API Result<std::vector<std::uint8_t>> EncodeBlockEntryProto(const BlockEntry& entry);

/// `v1::BlockEntry` 字节 → `BlockEntry`。坏字节/截断 `UV_EPROTO`；未知枚举 `UV_ENOTSUP`；
/// 必填缺失或自洽检查不过 `UV_EINVAL`（与旧解码器的拒绝口径一致：一期不一致就当 miss）。
UVPP_API Result<BlockEntry> DecodeBlockEntryProto(std::span<const std::uint8_t> bytes);

/// `FileMeta` → `v1::FileMeta` 字节。`block_size`/`piece_size` 必须是常量，
/// 否则 `UV_EINVAL`（旧编码同样拒绝）。
UVPP_API Result<std::vector<std::uint8_t>> EncodeFileMetaProto(const FileMeta& meta);

/// `v1::FileMeta` 字节 → `FileMeta`。
UVPP_API Result<FileMeta> DecodeFileMetaProto(std::span<const std::uint8_t> bytes);

/// 在旧 TLV 值尾部追加 protobuf 副本字段（`tag | len | body`）。`legacy` 必须是
/// `EncodeBlockEntry`/`EncodeFileMeta` 的产出，本函数只追加、不重排。
UVPP_API Result<std::vector<std::uint8_t>> AppendProtoCopy(
    std::span<const std::uint8_t> legacy, std::span<const std::uint8_t> proto_body);

/// 扫值里的 TLV 帧，找出 `kProtoCopyTag` 的 payload（零拷贝视图）。
///
/// 返回 `UV_ENOENT` 表示"旧值，没有副本"（调用方回落旧解码）；截断/长度越界 `UV_EPROTO`
/// （值已被破坏，宁可当损坏也不当成旧值猜）。
UVPP_API Result<std::span<const std::uint8_t>> FindProtoCopy(
    std::span<const std::uint8_t> value);

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF
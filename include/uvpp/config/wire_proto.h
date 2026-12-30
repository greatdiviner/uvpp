// uvpp - config 的 Protobuf 值编码（`v1::ConfigCacheValue`，P2）。
//
// SPDX-License-Identifier: MIT
//
// 存储形态（Redis STRING）：
//
//     SET <prefix>:doc:<ns>:<key> <0x00 || v1::ConfigCacheValue> PX <ttl>
//
// 开头那一个 `0x00` 是"这是 protobuf 值"的标记：旧文本形态永远以十进制数字开头
// （`"<entry_rev> <cur_rev> <schema>\n<doc>"`）。5.92.0 起 WIRE=ON 时读侧**只认**
// protobuf 值（没有 `0x00` 前缀的旧文本值按损坏处理 → 当未命中回源），写侧只写新。
// 旧文本 API（`EncodeCacheValue`/`DecodeCacheValue`）保留给 OFF 构型与对外兼容。
//
// 开关：`UVPP_WIRE_PROTOBUF=OFF`（或 `UVPP_PROTOBUF=OFF`）时本头整体为空，
// `RedisConfigCache` 回到文本编码/解码，行为与 v5.78.0 一致。
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/config/config.h>

#if defined(UVPP_HAS_WIRE_PROTOBUF) && UVPP_HAS_WIRE_PROTOBUF

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uvpp {
namespace config {

/// 新编码值的前缀字节。旧文本值以数字开头（`0x30`–`0x39`），不会撞上它。
inline constexpr char kProtoValuePrefix = '\x00';

/// `ConfigEntry` + 写入时的 ns 当前 revision → 带前缀字节的值。
/// `ns`/`key` 超过 `kMaxNamespaceLength`/`kMaxKeyLength`、`doc` 超过
/// `kMaxDocBytes` 返回 `UV_EMSGSIZE`。
UVPP_API Result<std::string> EncodeCacheValueProto(const ConfigEntry& entry,
                                                   std::uint64_t current_revision);

/// 带前缀字节的值 → `ConfigEntry`（`ns`/`key` 以参数为准，值里带了就必须一致，
/// 不一致按 `UV_EINVAL` 拒：键下挂着别人的文档是数据损坏，不是"以文档为准"）。
UVPP_API Result<ConfigEntry> DecodeCacheValueProto(std::string_view ns, std::string_view key,
                                                   std::string_view value);

/// 只取"写入时的当前 revision"（判新用），不构造 `ConfigEntry`。
UVPP_API Result<std::uint64_t> DecodeCacheStampProto(std::string_view value);

}  // namespace config
}  // namespace uvpp

#endif  // UVPP_HAS_WIRE_PROTOBUF
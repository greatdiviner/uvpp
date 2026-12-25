// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transfer/range.h
/// @brief 通用范围表达式：字节 / 分片 / 块三种单位，支持切分、裁剪与 HTTP Range。
///
/// `Range` 是通用传输层的坐标基础：客户端下载用分片（piece）坐标，回源或
/// 服务器间同步用字节坐标，块同步用 block 坐标；三者共享同一套切分、交集、
/// 裁剪与校验语义，不依赖 PCDN 命名。

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace transfer {

enum class RangeUnit : std::uint8_t {
  kBytes = 0,
  kPieces = 1,
  kBlocks = 2,
};

UVPP_API const char* RangeUnitName(RangeUnit unit) noexcept;

/// 半开区间 `[offset, offset + length)`，单位由 `unit` 指定。
struct Range {
  std::uint64_t offset = 0;
  std::uint64_t length = 0;
  RangeUnit unit = RangeUnit::kBytes;

  static Range Bytes(std::uint64_t offset, std::uint64_t length) noexcept {
    return Range{offset, length, RangeUnit::kBytes};
  }
  static Range Pieces(std::uint64_t first_index, std::uint64_t count) noexcept {
    return Range{first_index, count, RangeUnit::kPieces};
  }
  static Range Blocks(std::uint64_t first_block, std::uint64_t count) noexcept {
    return Range{first_block, count, RangeUnit::kBlocks};
  }

  /// 长度不超过 `UINT64_MAX - offset`（无加法溢出）。
  bool Valid() const noexcept;
  bool Empty() const noexcept { return length == 0; }
  /// 排他结束位置；`Valid()` 为假时返回 `UINT64_MAX`。
  std::uint64_t End() const noexcept;
  bool Contains(std::uint64_t point) const noexcept;
  bool Contains(const Range& other) const noexcept;
  bool Intersects(const Range& other) const noexcept;

  /// 求交集；单位不同或任一方非法返回 `UV_EINVAL`；不相交返回空 Range。
  Result<Range> Intersect(const Range& other) const;
  /// 裁剪到 `[0, total)`；`offset >= total` 返回空 Range。
  Result<Range> Clamp(std::uint64_t total) const;
  /// 按 `max_length` 顺序切分；`max_length == 0` / 非法 Range 返回 `UV_EINVAL`。
  Result<std::vector<Range>> Split(std::uint64_t max_length) const;
  /// 相对切片；越界返回 `UV_ERANGE`，`offset + length` 溢出返回 `UV_EINVAL`。
  Result<Range> Slice(std::uint64_t relative_offset, std::uint64_t length) const;

  /// 仅字节范围：输出 `bytes=start-end`（end 为闭区间末字节）。
  Result<std::string> ToHttpHeaderValue() const;
  /// 解析单个 `Range: bytes=...` 头（start-end / start- / -suffix）；多段返回 `UV_ENOTSUP`，
  /// 语法错误 `UV_EINVAL`，不可满足（含 total==0）`UV_ERANGE`。结果已按 `total_size` 裁剪。
  static Result<Range> ParseHttpHeader(std::string_view header, std::uint64_t total_size);
};

}  // namespace transfer
}  // namespace uvpp

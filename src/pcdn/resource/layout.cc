// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/layout.h>

#include <uv.h>

#include <limits>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

/// `ceil(value / unit)`，先判 0 再算，避免 `value - 1` 下溢。
Result<std::uint64_t> CeilDiv(std::uint64_t value, std::uint64_t unit) {
  if (value == 0) return Error(UV_EINVAL);
  return (value + unit - 1) / unit;
}

Result<std::uint32_t> ToIdCount(std::uint64_t count) {
  if (count > std::numeric_limits<std::uint32_t>::max()) return Error(UV_EOVERFLOW);
  return static_cast<std::uint32_t>(count);
}

}  // namespace

Result<std::uint32_t> BlockLayout::Count(std::uint64_t total_size) {
  auto count = CeilDiv(total_size, kBlockSize);
  if (!count) return Error(count.error());
  return ToIdCount(*count);
}

Result<BlockSpan> BlockLayout::At(std::uint64_t total_size, std::uint32_t block_id) {
  auto count = Count(total_size);
  if (!count) return Error(count.error());
  if (block_id >= *count) return Error(UV_EINVAL);

  BlockSpan span;
  span.id = block_id;
  // 先提升到 uint64 再乘：32 位乘法在这里一定会溢出。
  span.offset = static_cast<std::uint64_t>(block_id) * kBlockSize;
  const std::uint64_t remaining = total_size - span.offset;
  span.length = remaining < kBlockSize ? remaining : kBlockSize;
  return span;
}

Result<std::uint32_t> BlockLayout::PieceCount(std::uint64_t total_size, std::uint32_t block_id) {
  auto span = At(total_size, block_id);
  if (!span) return Error(span.error());
  auto count = CeilDiv(span->length, kPieceSize);
  if (!count) return Error(count.error());
  // 块内片数必然 <= 8192，不可能溢出；这里仍然走同一套检查以免将来改常量时漏掉。
  return ToIdCount(*count);
}

Result<std::uint32_t> PieceLayout::Count(std::uint64_t total_size) {
  auto count = CeilDiv(total_size, kPieceSize);
  if (!count) return Error(count.error());
  return ToIdCount(*count);
}

Result<PieceSpan> PieceLayout::At(std::uint64_t total_size, std::uint32_t piece_id) {
  auto count = Count(total_size);
  if (!count) return Error(count.error());
  if (piece_id >= *count) return Error(UV_EINVAL);

  PieceSpan span;
  span.id = piece_id;
  span.block_id = BlockOf(piece_id);
  span.index_in_block = IndexInBlock(piece_id);
  span.offset = static_cast<std::uint64_t>(piece_id) * kPieceSize;

  const std::uint64_t remaining = total_size - span.offset;
  span.length = remaining < kPieceSize ? static_cast<std::uint32_t>(remaining) : kPieceSize;
  return span;
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#ifndef UVPP_PCDN_RESOURCE_LAYOUT_H_
#define UVPP_PCDN_RESOURCE_LAYOUT_H_

/// @file layout.h
/// @brief 块/片布局的唯一换算入口（任务书 §2.1、§2.3、§2.4）。
///
/// ```text
/// BLOCK_SIZE = 67108864        PIECE_SIZE = 8192        PIECES_PER_BLOCK = 8192
/// block_offset = uint64(block_id) * BLOCK_SIZE
/// piece_global_offset = uint64(piece_id) * PIECE_SIZE
/// block_id_from_piece = piece_id / PIECES_PER_BLOCK
/// ```
///
/// 为什么这些常量必须只有一处定义、且业务代码禁止手写乘除：
///
/// * **`piece_id` 是全局编号，不是块内编号**。同一条链路上如果有人按块内序号发包、
///   另一条按全局序号写盘，症状是"偶发 hash 失败、重下就好"——最难归因的一类线上问题。
/// * 所有 offset 计算**先提升到 `uint64`**。`uint32 * 8192` 在 512 KiB 以上就会溢出，
///   而 `block_id` 最大到 4G，32 位乘法必然错。
/// * 常量是**永久固定**的：不提供配置、不提供协商。要改只能开 `v2`。
///
/// @code
/// auto block = uvpp::pcdn::resource::BlockLayout::At(total_size, block_id);
/// if (!block) co_return Error(block.error());
/// auto piece = uvpp::pcdn::resource::PieceLayout::At(total_size, piece_id);
/// @endcode

#include <cstdint>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

namespace uvpp {
namespace pcdn {
namespace resource {

/// 64 MiB。**永久固定**。
inline constexpr std::uint64_t kBlockSize = 67108864ull;
/// 8 KiB。**永久固定**。
inline constexpr std::uint32_t kPieceSize = 8192u;
/// 一个完整 block 的片数。**永久固定**。
inline constexpr std::uint32_t kPiecesPerBlock = 8192u;

static_assert(kPiecesPerBlock * static_cast<std::uint64_t>(kPieceSize) == kBlockSize,
              "PIECE_SIZE * PIECES_PER_BLOCK must equal BLOCK_SIZE");

/// 一个块在文件中的位置。`length` 由 `total_size` 推导，不存权威字段。
struct UVPP_API BlockSpan {
  std::uint32_t id = 0;
  std::uint64_t offset = 0;
  std::uint64_t length = 0;
};

/// 一个片在文件中的位置。`block_id` / `index_in_block` 由全局 `piece_id` 推导。
struct UVPP_API PieceSpan {
  std::uint32_t id = 0;
  std::uint32_t block_id = 0;
  std::uint32_t index_in_block = 0;
  std::uint64_t offset = 0;
  std::uint32_t length = 0;
};

class UVPP_API BlockLayout {
 public:
  /// `ceil(total_size / BLOCK_SIZE)`。
  ///
  /// 错误：`UV_EINVAL`（`total_size == 0`）、`UV_EOVERFLOW`（块数超过 `UINT32_MAX`，
  /// v1 不允许静默截断 ID，必须拒绝建索引）。
  static Result<std::uint32_t> Count(std::uint64_t total_size);

  /// 指定块的 offset/length。`block_id >= Count()` 时 `UV_EINVAL`。
  ///
  /// 边界语义：文件大小正好是 64 MiB 的整数倍时，最后一个块仍是完整 64 MiB，
  /// **不存在额外的空块**；小于 64 MiB 的文件只有 `block_id = 0`。
  static Result<BlockSpan> At(std::uint64_t total_size, std::uint32_t block_id);

  /// 该块实际包含的片数：`ceil(block_length / PIECE_SIZE)`，完整块为 8192。
  static Result<std::uint32_t> PieceCount(std::uint64_t total_size, std::uint32_t block_id);
};

class UVPP_API PieceLayout {
 public:
  /// `ceil(total_size / PIECE_SIZE)`。错误同 `BlockLayout::Count`。
  static Result<std::uint32_t> Count(std::uint64_t total_size);

  /// 全局 `piece_id` → 位置。片在文件外或所属块不存在时 `UV_EINVAL`。
  static Result<PieceSpan> At(std::uint64_t total_size, std::uint32_t piece_id);

  /// `piece_id / PIECES_PER_BLOCK`。纯算术，不会失败。
  static std::uint32_t BlockOf(std::uint32_t piece_id) noexcept {
    return piece_id / kPiecesPerBlock;
  }

  /// `piece_id % PIECES_PER_BLOCK`。纯算术，不会失败。
  static std::uint32_t IndexInBlock(std::uint32_t piece_id) noexcept {
    return piece_id % kPiecesPerBlock;
  }
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp

#endif  // UVPP_PCDN_RESOURCE_LAYOUT_H_

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file cache_source.h
/// @brief 把节点块缓存（`block::Store`）接成通用传输层的 `transfer::PieceSource`。
///
/// 边界：本文件只做"适配"，不做调度、不做网络。
///
/// - **一个源对应一个块**：`piece::Key` 的 `group` 是 `XXH64(bid)` 的内存别名，
///   而 `Store::Read` 要的是 `BlockKey`（`file_id_sha256_hex "." block_id`）。
///   `group` 不可逆，所以这里的做法是把一个已发布块绑成一个源：源对外声明自己的
///   `group`，收到不匹配的 `group` 直接判为未命中，不做猜测式映射。
///   多块共享一个源的场景由调用方按块各建一个源，交给 `transfer::PieceFetcher`
///   （它按 id / 在途负载选源，本来就是多源模型）。
/// - **校验钩子留空**：块的权威校验在 `Store::Seal`（块级 SHA-256）；`Read` 路径
///   现算 `piece_xxh64` 只进热度统计，不落盘。这里再挂一层校验会重复读盘却没有
///   额外的可信锚点。需要片级诊断时用 `Store::Verify(key, expected_piece_xxh64)`。
/// - **线程**：`Store` 非线程安全，所有 `FetchPiece` / `FetchRange` 必须在持有该
///   `Store` 的那条 `Loop` 线程上调用（`PieceFetcher` 的回调就落在这里）。

#include <memory>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>
#include <uvpp/pcdn/block.h>
#include <uvpp/pcdn/transfer/piece_source.h>

namespace uvpp {
namespace pcdn {

struct BlockSourceOptions {
  /// 源的 id（`PieceFetcher` 内唯一）；0 表示由调用方稍后按需重设。
  std::uint64_t id = 0;
  /// 源名；空则用 `"cache:<bid>"`。
  std::string name;
  /// 先验分数，交给上层策略排序用。
  double base_score = 1.0;
};

/// 把一个块的读路径暴露成 `transfer::PieceSource`。
///
/// - 支持分片：`FetchPiece` 按 `(group, index)` 读一片；`group` 不是本块的
///   不是 `XXH64(bid)` 时返回 `UV_ENOENT`（不是本源的块）；`index` 落在块尾之后
///   也是 `UV_ENOENT`，只有超出单块片号上限（`kPiecesPerBlock`）才是 `UV_EINVAL`
///   ——这两条都沿用 `Store::Read` 的口径，适配层不改写错误码。
/// - 支持范围：只接受 `RangeUnit::kBytes`，越界返回 `UV_ERANGE`，末端自动裁到块尾；
///   其它单位返回 `UV_ENOTSUP`。
/// - 块尚未发布（只有 `.tmp`）或已在黑名单/被淘汰时，由 `Store` 给出 `UV_ENOENT`。
UVPP_API Result<std::shared_ptr<transfer::PieceSource>> MakeBlockSource(
    block::Store& store, block::BlockKey key, BlockSourceOptions options = {});

}  // namespace pcdn
}  // namespace uvpp

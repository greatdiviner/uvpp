// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/cache_source.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/core/cancel.h>
#include <uvpp/core/task.h>
#include <uvpp/pcdn/resource/layout.h>

namespace uvpp {
namespace pcdn {
namespace {

using BlockStore = ::uvpp::block::Store;

piece::Blob ToBlob(std::vector<std::byte>&& bytes) {
  return piece::Blob(std::move(bytes));
}

/// 一次 `Range` 读取：先把 `[offset, offset + length)` 裁到块内，再按片拼接。
Task<Result<piece::Blob>> FetchBlockRange(BlockStore& store, const block::BlockKey& key,
                                          const std::uint64_t block_bytes,
                                          transfer::Range range) {
  if (range.unit != transfer::RangeUnit::kBytes) {
    co_return Result<piece::Blob>(Error(UV_ENOTSUP));
  }
  if (range.length == 0) co_return Result<piece::Blob>(Error(UV_EINVAL));
  if (range.offset >= block_bytes) co_return Result<piece::Blob>(Error(UV_ERANGE));
  const std::uint64_t length = std::min<std::uint64_t>(range.length, block_bytes - range.offset);
  const std::uint64_t piece_size = ::uvpp::pcdn::resource::kPieceSize;

  piece::Blob out;
  out.reserve(static_cast<std::size_t>(length));
  std::uint64_t cursor = range.offset;
  const std::uint64_t end = range.offset + length;
  while (cursor < end) {
    const std::uint64_t piece_offset = cursor - (cursor % piece_size);
    const auto index = static_cast<piece::Index>(piece_offset / piece_size);
    auto piece_bytes = store.Read(key, index);
    if (!piece_bytes) co_return Result<piece::Blob>(Error(piece_bytes.error()));
    const std::uint64_t in_piece = cursor - piece_offset;
    if (in_piece >= piece_bytes->size()) co_return Result<piece::Blob>(Error(UV_EIO));
    const std::uint64_t take =
        std::min<std::uint64_t>(piece_bytes->size() - in_piece, end - cursor);
    const auto* begin = piece_bytes->data() + static_cast<std::size_t>(in_piece);
    out.insert(out.end(), begin, begin + static_cast<std::size_t>(take));
    cursor += take;
  }
  co_return Result<piece::Blob>(std::move(out));
}

}  // namespace

Result<std::shared_ptr<transfer::PieceSource>> MakeBlockSource(block::Store& store,
                                                              block::BlockKey key,
                                                              BlockSourceOptions options) {
  const std::string bid = key.ToBid();
  if (bid.empty()) return Error(UV_EINVAL);
  const block::Group group = block::GroupOf(bid);

  // 建源时就要求块已发布：源声明"我能供这个块"，不能连自己供什么都说不清。
  auto info = store.Get(bid);
  if (!info) return Error(info.error());
  const std::uint64_t block_bytes = info->bytes;

  transfer::PieceSourceInfo source_info;
  source_info.id = options.id;
  source_info.kind = transfer::SourceKind::kLocal;
  source_info.base_score = options.base_score;
  source_info.name = options.name.empty() ? ("cache:" + bid) : options.name;

  auto fetch_piece = [&store, key, group](const piece::Key& request,
                                          CancelToken token) -> Task<Result<piece::Blob>> {
    if (token.cancelled()) co_return Result<piece::Blob>(Error(token.reason()));
    if (request.group != group) co_return Result<piece::Blob>(Error(UV_ENOENT));
    auto bytes = store.Read(key, request.index);
    if (!bytes) co_return Result<piece::Blob>(Error(bytes.error()));
    co_return Result<piece::Blob>(ToBlob(std::move(*bytes)));
  };
  auto fetch_range = [&store, key, block_bytes](const transfer::Range& range,
                                                CancelToken token) -> Task<Result<piece::Blob>> {
    if (token.cancelled()) co_return Result<piece::Blob>(Error(token.reason()));
    co_return co_await FetchBlockRange(store, key, block_bytes, range);
  };

  return transfer::PieceSource::Create(std::move(source_info), std::move(fetch_piece),
                                       std::move(fetch_range));
}

}  // namespace pcdn
}  // namespace uvpp

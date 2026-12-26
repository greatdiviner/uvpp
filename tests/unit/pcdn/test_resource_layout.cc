// Tests for pcdn::resource's identity and layout layer: file_id_rule_v1,
// SHA-256 digest, and the fixed 64 MiB / 8 KiB block-piece mapping.
//
// Pure functions over strings and integers: no loop, no coroutines, no I/O.
// Case numbering follows the spec (docs/PLAN-PCDN.md §7, 任务书 §17.1-17.3).
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/pcdn/resource/file_id.h>
#include <uvpp/pcdn/resource/layout.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

using uvpp::pcdn::resource::BlockLayout;
using uvpp::pcdn::resource::BuildFileId;
using uvpp::pcdn::resource::kBlockSize;
using uvpp::pcdn::resource::kPieceSize;
using uvpp::pcdn::resource::kPiecesPerBlock;
using uvpp::pcdn::resource::FileIdSha256;
using uvpp::pcdn::resource::PieceLayout;

constexpr std::uint64_t kOne = 1;

std::string IdOf(const char* url) {
  auto id = BuildFileId(url);
  CHECK_TRUE(id.has_value());
  return id ? id->file_id : std::string("<error>");
}

}  // namespace

// ---------------------------------------------------------------------------
// §17.1 URL 和摘要
// ---------------------------------------------------------------------------

UVPP_TEST(resource_file_id, plain_http_url_keeps_host_and_path) {
  auto id = BuildFileId("http://example.com/a/b");
  CHECK_TRUE(id.has_value());
  CHECK_EQ(id->file_id, std::string("example.com/a/b"));
  CHECK_EQ(id->scheme, std::string("http"));
  CHECK_EQ(id->host, std::string("example.com"));
}

UVPP_TEST(resource_file_id, plain_https_url_keeps_host_and_path) {
  auto id = BuildFileId("https://example.com/a/b");
  CHECK_TRUE(id.has_value());
  CHECK_EQ(id->file_id, std::string("example.com/a/b"));
  CHECK_EQ(id->scheme, std::string("https"));
}

UVPP_TEST(resource_file_id, default_port_is_removed) {
  CHECK_EQ(IdOf("http://example.com:80/a"), std::string("example.com/a"));
  CHECK_EQ(IdOf("https://example.com:443/a"), std::string("example.com/a"));
  // 默认端口出现在 https 的 80 上就不是默认端口了。
  auto bad = BuildFileId("https://example.com:80/a");
  CHECK_FALSE(bad.has_value());
  CHECK_EQ(bad.error(), UV_EINVAL);
}

UVPP_TEST(resource_file_id, non_default_port_is_rejected) {
  auto id = BuildFileId("http://example.com:8080/a");
  CHECK_FALSE(id.has_value());
  CHECK_EQ(id.error(), UV_EINVAL);
}

UVPP_TEST(resource_file_id, query_is_removed) {
  CHECK_EQ(IdOf("https://example.com/a/b?x=1&y=2"), std::string("example.com/a/b"));
  // query 里带斜杠也不能跑进 path。
  CHECK_EQ(IdOf("https://example.com/a?next=/b/c"), std::string("example.com/a"));
}

UVPP_TEST(resource_file_id, fragment_is_removed) {
  CHECK_EQ(IdOf("https://example.com/a/b#section"), std::string("example.com/a/b"));
  CHECK_EQ(IdOf("https://example.com/a/b?x=1#section"), std::string("example.com/a/b"));
  // 只有 fragment 没有 query。
  CHECK_EQ(IdOf("https://example.com/a#x?y=1"), std::string("example.com/a"));
}

UVPP_TEST(resource_file_id, scheme_is_matched_case_insensitively) {
  CHECK_EQ(IdOf("HTTP://example.com/a"), std::string("example.com/a"));
  CHECK_EQ(IdOf("HtTpS://example.com/a"), std::string("example.com/a"));
  auto id = BuildFileId("HTTPS://example.com/a");
  CHECK_TRUE(id.has_value());
  CHECK_EQ(id->scheme, std::string("https"));
}

UVPP_TEST(resource_file_id, host_is_lowercased) {
  CHECK_EQ(IdOf("https://Example.COM/a"), std::string("example.com/a"));
  CHECK_EQ(IdOf("https://WWW.Example.Co.Uk/a"), std::string("www.example.co.uk/a"));
}

UVPP_TEST(resource_file_id, path_case_is_preserved) {
  CHECK_EQ(IdOf("https://example.com/A/B/C.TXT"), std::string("example.com/A/B/C.TXT"));
}

UVPP_TEST(resource_file_id, percent_encoding_is_preserved_verbatim) {
  CHECK_EQ(IdOf("https://example.com/%E4%B8%AD%E6%96%87/%2f"),
           std::string("example.com/%E4%B8%AD%E6%96%87/%2f"));
}

UVPP_TEST(resource_file_id, duplicate_slashes_are_not_merged) {
  CHECK_EQ(IdOf("https://example.com/a//b"), std::string("example.com/a//b"));
  CHECK_EQ(IdOf("https://example.com//a"), std::string("example.com//a"));
}

UVPP_TEST(resource_file_id, trailing_slash_is_neither_added_nor_removed) {
  CHECK_EQ(IdOf("https://example.com/a/"), std::string("example.com/a/"));
  CHECK_EQ(IdOf("https://example.com/a"), std::string("example.com/a"));
  CHECK_EQ(IdOf("https://example.com"), std::string("example.com"));
  CHECK_EQ(IdOf("https://example.com/"), std::string("example.com/"));
}

UVPP_TEST(resource_file_id, userinfo_is_rejected) {
  auto id = BuildFileId("https://user:pass@example.com/a");
  CHECK_FALSE(id.has_value());
  CHECK_EQ(id.error(), UV_EINVAL);
  auto bare_user = BuildFileId("https://user@example.com/a");
  CHECK_FALSE(bare_user.has_value());
  CHECK_EQ(bare_user.error(), UV_EINVAL);
}

UVPP_TEST(resource_file_id, http_and_https_share_one_identity) {
  // §17.1-14（rev28 语义）：scheme 不参与身份，所以两者必须产出相同 file_id 与 digest。
  auto http = BuildFileId("http://example.com/a/b");
  auto https = BuildFileId("https://example.com:443/a/b");
  CHECK_TRUE(http.has_value());
  CHECK_TRUE(https.has_value());
  CHECK_EQ(http->file_id, https->file_id);
  CHECK_TRUE(http->digest == https->digest);
  // 但 scheme 字段不同，调用方据此决定实际下载方式。
  CHECK_EQ(http->scheme, std::string("http"));
  CHECK_EQ(https->scheme, std::string("https"));
}

UVPP_TEST(resource_file_id, digest_matches_direct_hash_of_file_id) {
  // §17.1-15：所有模块必须用同一个 FileIdBuilder —— 结构体里的 digest
  // 必须等于对 file_id 原文单独求摘要的结果，否则说明有两套归一化。
  auto id = BuildFileId("https://Example.com/A/%2f?q=1#f");
  CHECK_TRUE(id.has_value());
  auto again = FileIdSha256(id->file_id);
  CHECK_TRUE(again.has_value());
  CHECK_TRUE(*again == id->digest);
  // 摘要不是十六进制文本：32 字节原始二进制。
  CHECK_EQ(id->digest.size(), static_cast<std::size_t>(32));
}

UVPP_TEST(resource_file_id, malformed_inputs_are_rejected) {
  for (const char* bad : {"", "example.com/a", "ftp://example.com/a", "http:/example.com/a",
                          "http://", "http:///a", "https://:443/a"}) {
    auto id = BuildFileId(bad);
    CHECK_FALSE(id.has_value());
    CHECK_EQ(id.error(), UV_EINVAL);
  }
}

// ---------------------------------------------------------------------------
// §17.2 block 布局
// ---------------------------------------------------------------------------

UVPP_TEST(resource_layout, file_smaller_than_one_block_has_single_block) {
  const std::uint64_t total = 1000;
  auto count = BlockLayout::Count(total);
  CHECK_TRUE(count.has_value());
  CHECK_EQ(*count, static_cast<std::uint32_t>(1));
  auto span = BlockLayout::At(total, 0);
  CHECK_TRUE(span.has_value());
  CHECK_EQ(span->offset, static_cast<std::uint64_t>(0));
  CHECK_EQ(span->length, total);
}

UVPP_TEST(resource_layout, exact_block_multiple_has_no_extra_empty_block) {
  const std::uint64_t total = kBlockSize;
  auto count = BlockLayout::Count(total);
  CHECK_TRUE(count.has_value());
  CHECK_EQ(*count, static_cast<std::uint32_t>(1));
  auto span = BlockLayout::At(total, 0);
  CHECK_TRUE(span.has_value());
  CHECK_EQ(span->length, kBlockSize);
  // 第 1 块不存在：不能出现"空块"。
  auto second = BlockLayout::At(total, 1);
  CHECK_FALSE(second.has_value());
  CHECK_EQ(second.error(), UV_EINVAL);
}

UVPP_TEST(resource_layout, file_larger_than_one_block_splits_with_short_tail) {
  const std::uint64_t total = 2 * kBlockSize + 12345;
  auto count = BlockLayout::Count(total);
  CHECK_TRUE(count.has_value());
  CHECK_EQ(*count, static_cast<std::uint32_t>(3));

  auto first = BlockLayout::At(total, 0);
  auto second = BlockLayout::At(total, 1);
  auto tail = BlockLayout::At(total, 2);
  CHECK_TRUE(first.has_value());
  CHECK_TRUE(second.has_value());
  CHECK_TRUE(tail.has_value());
  CHECK_EQ(first->offset, static_cast<std::uint64_t>(0));
  CHECK_EQ(first->length, kBlockSize);
  CHECK_EQ(second->offset, kBlockSize);
  CHECK_EQ(second->length, kBlockSize);
  CHECK_EQ(tail->offset, 2 * kBlockSize);
  CHECK_EQ(tail->length, static_cast<std::uint64_t>(12345));
}

UVPP_TEST(resource_layout, block_ids_are_contiguous_and_cover_the_file) {
  const std::uint64_t total = 5 * kBlockSize - 7;  // 最后一块不满
  auto count = BlockLayout::Count(total);
  CHECK_TRUE(count.has_value());
  std::uint64_t expected_offset = 0;
  for (std::uint32_t id = 0; id < *count; ++id) {
    auto span = BlockLayout::At(total, id);
    CHECK_TRUE(span.has_value());
    CHECK_EQ(span->id, id);
    CHECK_EQ(span->offset, expected_offset);
    CHECK_TRUE(span->length > 0);
    expected_offset += span->length;
  }
  CHECK_EQ(expected_offset, total);
}

UVPP_TEST(resource_layout, illegal_block_id_is_rejected) {
  const std::uint64_t total = kBlockSize + 1;
  auto at_count = BlockLayout::At(total, 2);
  CHECK_FALSE(at_count.has_value());
  CHECK_EQ(at_count.error(), UV_EINVAL);
  auto huge = BlockLayout::At(total, std::numeric_limits<std::uint32_t>::max());
  CHECK_FALSE(huge.has_value());
  CHECK_EQ(huge.error(), UV_EINVAL);
}

UVPP_TEST(resource_layout, zero_total_size_is_rejected) {
  auto count = BlockLayout::Count(0);
  CHECK_FALSE(count.has_value());
  CHECK_EQ(count.error(), UV_EINVAL);
  auto piece_count = PieceLayout::Count(0);
  CHECK_FALSE(piece_count.has_value());
  CHECK_EQ(piece_count.error(), UV_EINVAL);
}

UVPP_TEST(resource_layout, block_count_above_uint32_is_rejected_not_truncated) {
  // 2^32 个块需要 2^32 * 64 MiB = 2^58 字节，仍在 uint64 范围内。
  const std::uint64_t total = (static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1) * kBlockSize;
  auto count = BlockLayout::Count(total);
  CHECK_FALSE(count.has_value());
  CHECK_EQ(count.error(), UV_EOVERFLOW);
}

// ---------------------------------------------------------------------------
// §17.3 piece 布局
// ---------------------------------------------------------------------------

UVPP_TEST(resource_layout, global_piece_id_maps_to_block_and_index) {
  CHECK_EQ(PieceLayout::BlockOf(0), static_cast<std::uint32_t>(0));
  CHECK_EQ(PieceLayout::BlockOf(8191), static_cast<std::uint32_t>(0));
  CHECK_EQ(PieceLayout::BlockOf(8192), static_cast<std::uint32_t>(1));
  CHECK_EQ(PieceLayout::IndexInBlock(8192), static_cast<std::uint32_t>(0));
  CHECK_EQ(PieceLayout::IndexInBlock(8193), static_cast<std::uint32_t>(1));
  CHECK_EQ(PieceLayout::IndexInBlock(8191), static_cast<std::uint32_t>(8191));
}

UVPP_TEST(resource_layout, piece_offsets_use_uint64_and_do_not_overflow) {
  // 高位 piece_id * 8192 一旦用 32 位就会回绕；这里必须算出真实偏移。
  const std::uint32_t id = 1000000;
  auto span = PieceLayout::At(static_cast<std::uint64_t>(id) * kPieceSize + 10, id);
  CHECK_TRUE(span.has_value());
  CHECK_EQ(span->offset, static_cast<std::uint64_t>(id) * kPieceSize);
  CHECK_EQ(span->length, static_cast<std::uint32_t>(10));
  CHECK_EQ(span->block_id, static_cast<std::uint32_t>(id / kPiecesPerBlock));
  CHECK_EQ(span->index_in_block, static_cast<std::uint32_t>(id % kPiecesPerBlock));
}

UVPP_TEST(resource_layout, full_block_has_exactly_8192_pieces) {
  const std::uint64_t total = kBlockSize;
  auto pieces = BlockLayout::PieceCount(total, 0);
  CHECK_TRUE(pieces.has_value());
  CHECK_EQ(*pieces, static_cast<std::uint32_t>(8192));
  auto total_pieces = PieceLayout::Count(total);
  CHECK_TRUE(total_pieces.has_value());
  CHECK_EQ(*total_pieces, static_cast<std::uint32_t>(8192));
}

UVPP_TEST(resource_layout, last_piece_of_file_has_short_length) {
  const std::uint64_t total = kPieceSize + 100;
  auto count = PieceLayout::Count(total);
  CHECK_TRUE(count.has_value());
  CHECK_EQ(*count, static_cast<std::uint32_t>(2));
  auto last = PieceLayout::At(total, 1);
  CHECK_TRUE(last.has_value());
  CHECK_EQ(last->offset, static_cast<std::uint64_t>(kPieceSize));
  CHECK_EQ(last->length, static_cast<std::uint32_t>(100));
}

UVPP_TEST(resource_layout, last_block_holds_a_partial_piece_count) {
  // 一个完整块 + 1 个片 + 5 字节：最后一块 2 个片，第 2 片只有 5 字节。
  const std::uint64_t total = kBlockSize + kPieceSize + 5;
  auto count = BlockLayout::PieceCount(total, 1);
  CHECK_TRUE(count.has_value());
  CHECK_EQ(*count, static_cast<std::uint32_t>(2));
  auto last = PieceLayout::At(total, 8192 + 1);
  CHECK_TRUE(last.has_value());
  CHECK_EQ(last->block_id, static_cast<std::uint32_t>(1));
  CHECK_EQ(last->index_in_block, static_cast<std::uint32_t>(1));
  CHECK_EQ(last->length, static_cast<std::uint32_t>(5));
}

UVPP_TEST(resource_layout, pieces_of_a_block_are_contiguous_without_gaps_or_overlap) {
  // §17.3-7/8/9 的布局级保证：一个块的片按全局 ID 递增时，
  // 偏移必须首尾相接、无空洞、无重叠，正好覆盖块长度。
  const std::uint64_t total = 2 * kBlockSize - 4096;
  auto block = BlockLayout::At(total, 1);
  auto count = BlockLayout::PieceCount(total, 1);
  CHECK_TRUE(block.has_value());
  CHECK_TRUE(count.has_value());

  std::uint64_t expected = block->offset;
  for (std::uint32_t i = 0; i < *count; ++i) {
    const std::uint32_t piece_id = 8192u + i;
    auto span = PieceLayout::At(total, piece_id);
    CHECK_TRUE(span.has_value());
    CHECK_EQ(span->block_id, static_cast<std::uint32_t>(1));
    CHECK_EQ(span->index_in_block, i);
    CHECK_EQ(span->offset, expected);
    expected += span->length;
  }
  CHECK_EQ(expected, block->offset + block->length);
}

UVPP_TEST(resource_layout, piece_out_of_range_is_rejected) {
  const std::uint64_t total = kPieceSize + 1;  // 2 个片：0、1
  auto at_count = PieceLayout::At(total, 2);
  CHECK_FALSE(at_count.has_value());
  CHECK_EQ(at_count.error(), UV_EINVAL);
}

UVPP_TEST(resource_layout, piece_count_above_uint32_is_rejected_not_truncated) {
  // 2^32 个片需要 2^32 * 8 KiB = 2^45 字节。
  const std::uint64_t total = (static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1) * kPieceSize;
  auto count = PieceLayout::Count(total);
  CHECK_FALSE(count.has_value());
  CHECK_EQ(count.error(), UV_EOVERFLOW);
  // 同一个总大小在块维度上是合法的（2^32 片 = 2^19 块），说明两条边界各自独立。
  auto blocks = BlockLayout::Count(total);
  CHECK_TRUE(blocks.has_value());
}

UVPP_TEST(resource_layout, multi_piece_batch_maps_each_id_independently) {
  // §17.3-7：批量请求的每个全局 ID 都独立换算，不依赖顺序、不去重。
  const std::uint64_t total = 3 * kBlockSize;
  const std::vector<std::uint32_t> ids = {0, 5, 8191, 8192, 100, 20000};  // 3 个块共 24576 片
  std::vector<std::uint64_t> offsets;
  for (std::uint32_t id : ids) {
    auto span = PieceLayout::At(total, id);
    CHECK_TRUE(span.has_value());
    offsets.push_back(span->offset);
  }
  CHECK_EQ(offsets.size(), ids.size());
  CHECK_EQ(offsets[0], static_cast<std::uint64_t>(0));
  CHECK_EQ(offsets[1], static_cast<std::uint64_t>(5) * kPieceSize);
  CHECK_EQ(offsets[2], static_cast<std::uint64_t>(8191) * kPieceSize);
  CHECK_EQ(offsets[3], kBlockSize);
  CHECK_EQ(offsets[5], static_cast<std::uint64_t>(20000) * kPieceSize);
}

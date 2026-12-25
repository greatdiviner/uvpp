// Tests for `uvpp/core/hash.h`: the XXH64 core against the reference vectors produced by
// upstream libxxhash, the streaming/chunking equivalence, SHA-256 via OpenSSL, and the
// two-level verify policy whose counters keep "random bit flip" and "content tampered"
// apart.
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::hash::Algorithm;

// 参考向量来自上游 libxxhash 的 XXH64（seed=0 / seed=12345），
// 输入是 `(i*7+3) & 0xFF` 生成的 8 KB 模式串的前 n 个字节。
struct Vector {
  std::size_t length;
  std::uint64_t seed0;
  std::uint64_t seed12345;
};

constexpr Vector kVectors[] = {
    {0, 0xef46db3751d8e999ull, 0x95584af7701f808dull},
    {1, 0x1f25c8d0bc1f4bb6ull, 0x9102786a712ff044ull},
    {3, 0x31d2363f52e564c9ull, 0xc6270ec97f034479ull},
    {4, 0x9bb64b7d66ee9fdaull, 0x6a3181371bbc2026ull},
    {7, 0x9a7b149959ce60d8ull, 0x6e596c9ec41c4637ull},
    {8, 0xdab99d95c6f90092ull, 0xbbcc4601a016b1e4ull},
    {9, 0x170bb6bf975b4c02ull, 0x9e4cf11f2d8af8f4ull},
    {15, 0x1b47cb8243cc8e32ull, 0x44ae2523b2890bb5ull},
    {31, 0xa2aa5f33cc4a6119ull, 0x8086bf60119a7308ull},
    {32, 0x23c3c17ef790fd97ull, 0x244c3905cf320c2dull},
    {33, 0x50a7cfc7ba588784ull, 0x1edc993457cf1fd8ull},
    {63, 0x5e3e54b431c7493cull, 0x0e4a6a50d61e6220ull},
    {64, 0x0eb64b3ef6eeb01full, 0xef589281222c0318ull},
    {100, 0xa61f8d4c170fe531ull, 0xacb8a02891fea7d2ull},
    {255, 0x39ae55a29989206full, 0xdd08fbf19ad65642ull},
    {1000, 0x5f235fa033f1a3fbull, 0x365c39a0c5a4c88eull},
    {8192, 0x0e3c9ae918375a86ull, 0x85c1f73ab4b57229ull},
};

std::vector<std::byte> Pattern(std::size_t size) {
  std::vector<std::byte> buffer(size);
  for (std::size_t i = 0; i < size; ++i) {
    buffer[i] = static_cast<std::byte>((i * 7 + 3) & 0xff);
  }
  return buffer;
}

std::span<const std::byte> Span(const std::vector<std::byte>& buffer, std::size_t length) {
  return std::span<const std::byte>(buffer.data(), length);
}

std::string HexAlgorithm(Algorithm algorithm, std::span<const std::byte> data) {
  auto hasher = uvpp::hash::Create(algorithm);
  CHECK_TRUE(hasher.has_value());
  auto updated = (*hasher)->Update(data);
  CHECK_TRUE(updated.has_value());
  auto hex = (*hasher)->FinishHex();
  CHECK_TRUE(hex.has_value());
  return *hex;
}

// ---------------------------------------------------------------------------
// 1. XXH64：与上游 libxxhash 逐字节一致
// ---------------------------------------------------------------------------

UVPP_TEST(hash, xxh64_matches_upstream_reference_vectors) {
  const auto buffer = Pattern(8192);
  for (const auto& vector : kVectors) {
    const auto data = Span(buffer, vector.length);
    auto seeded0 = uvpp::hash::Xxh64Sum(data, 0);
    CHECK_TRUE(seeded0.has_value());
    CHECK_EQ(*seeded0, vector.seed0);

    auto seeded12345 = uvpp::hash::Xxh64Sum(data, 12345);
    CHECK_TRUE(seeded12345.has_value());
    CHECK_EQ(*seeded12345, vector.seed12345);
  }
}

// 摘要的字节序也是契约：`Result<string>` 里必须是 8 字节小端，
// 否则两台机器算出的"十六进制看起来一样、二进制比较却不相等"。
UVPP_TEST(hash, xxh64_digest_is_eight_le_bytes) {
  const auto empty = uvpp::hash::Digest(Algorithm::kXxh64, {});
  CHECK_TRUE(empty.has_value());
  CHECK_EQ(empty->size(), static_cast<std::size_t>(8));

  const unsigned char expected[8] = {0x99, 0xe9, 0xd8, 0x51, 0x37, 0xdb, 0x46, 0xef};
  CHECK_EQ(std::memcmp(empty->data(), expected, 8), 0);

  const auto hex = uvpp::hash::ToHex(
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(empty->data()), empty->size()));
  // XXH64("") = 0xef46db3751d8e999：wire 上是它的小端字节序，
  // 所以十六进制显示为 99e9d85137db46ef——与上游 XXH64_canonicalFromHash 相反，
  // 这是刻意的：P2P 两端只做 memcmp，不解析数值。
  CHECK_TRUE(hex == "99e9d85137db46ef");
}

// ---------------------------------------------------------------------------
// 2. 分块喂入 == 一次性喂入（这是"流式摘要器"存在的唯一理由）
// ---------------------------------------------------------------------------

UVPP_TEST(hash, xxh64_chunking_does_not_change_the_digest) {
  const auto buffer = Pattern(8192);
  const auto reference = uvpp::hash::Digest(Algorithm::kXxh64, Span(buffer, buffer.size()));
  CHECK_TRUE(reference.has_value());

  const std::size_t chunk_sizes[] = {1, 3, 7, 31, 32, 33, 64, 1000, 4095};
  for (const std::size_t chunk : chunk_sizes) {
    auto hasher = uvpp::hash::Create(Algorithm::kXxh64);
    CHECK_TRUE(hasher.has_value());
    std::size_t offset = 0;
    while (offset < buffer.size()) {
      const std::size_t step = chunk < buffer.size() - offset ? chunk : buffer.size() - offset;
      auto updated = (*hasher)->Update(
          std::span<const std::byte>(buffer).subspan(offset, step));
      CHECK_TRUE(updated.has_value());
      offset += step;
    }
    auto digest = (*hasher)->Finish();
    CHECK_TRUE(digest.has_value());
    CHECK_TRUE(*digest == *reference);
  }
}

// Finish 之后自动 Reset：piece 级每 8 KB 算一次，不能每次都重建摘要上下文。
UVPP_TEST(hash, xxh64_finish_resets_the_hasher) {
  auto hasher = uvpp::hash::Create(Algorithm::kXxh64);
  CHECK_TRUE(hasher.has_value());

  const auto first = Pattern(100);
  const auto second = Pattern(37);

  CHECK_TRUE((*hasher)->Update(Span(first, first.size())).has_value());
  auto digest_a = (*hasher)->Finish();
  CHECK_TRUE(digest_a.has_value());

  CHECK_TRUE((*hasher)->Update(Span(second, second.size())).has_value());
  auto digest_b = (*hasher)->Finish();
  CHECK_TRUE(digest_b.has_value());

  const auto reference_a = uvpp::hash::Digest(Algorithm::kXxh64, Span(first, first.size()));
  const auto reference_b = uvpp::hash::Digest(Algorithm::kXxh64, Span(second, second.size()));
  CHECK_TRUE(reference_a.has_value());
  CHECK_TRUE(reference_b.has_value());
  CHECK_TRUE(*digest_a == *reference_a);
  CHECK_TRUE(*digest_b == *reference_b);
}

// ---------------------------------------------------------------------------
// 3. SHA-256：NIST 向量 + 分块一致性
// ---------------------------------------------------------------------------

UVPP_TEST(hash, sha256_matches_nist_vectors) {
  if (!uvpp::hash::Available(Algorithm::kSha256)) {
    return;  // 没有 OpenSSL 的构型：由 Available() 的用例单独断言
  }
  CHECK_TRUE(HexAlgorithm(Algorithm::kSha256, {}) ==
             "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

  const char abc[] = "abc";
  const auto abc_bytes =
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(abc), 3);
  CHECK_TRUE(HexAlgorithm(Algorithm::kSha256, abc_bytes) ==
             "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

  const char long_message[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
  const auto long_bytes = std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(long_message), sizeof(long_message) - 1);
  CHECK_TRUE(HexAlgorithm(Algorithm::kSha256, long_bytes) ==
             "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

UVPP_TEST(hash, sha256_chunking_does_not_change_the_digest) {
  if (!uvpp::hash::Available(Algorithm::kSha256)) {
    return;
  }
  const auto buffer = Pattern(8192);
  auto hasher = uvpp::hash::Create(Algorithm::kSha256);
  CHECK_TRUE(hasher.has_value());
  std::size_t offset = 0;
  const std::size_t chunk = 61;  // 故意不整除 64 字节的 SHA-256 块
  while (offset < buffer.size()) {
    const std::size_t step =
        chunk < buffer.size() - offset ? chunk : buffer.size() - offset;
    CHECK_TRUE((*hasher)->Update(std::span<const std::byte>(buffer).subspan(offset, step))
                 .has_value());
    offset += step;
  }
  auto chunked = (*hasher)->Finish();
  const auto one_shot = uvpp::hash::Digest(Algorithm::kSha256, Span(buffer, buffer.size()));
  CHECK_TRUE(chunked.has_value());
  CHECK_TRUE(one_shot.has_value());
  CHECK_EQ(chunked->size(), static_cast<std::size_t>(32));
  CHECK_TRUE(*chunked == *one_shot);
}

// ---------------------------------------------------------------------------
// 4. XXH3：没有上游 xxhash 就如实报 ENOTSUP，不伪造一个"看起来像"的实现
// ---------------------------------------------------------------------------

UVPP_TEST(hash, xxh3_reports_not_supported) {
  CHECK_TRUE(!uvpp::hash::Available(Algorithm::kXxh3));

  auto hasher = uvpp::hash::Create(Algorithm::kXxh3);
  CHECK_TRUE(!hasher.has_value());
  CHECK_EQ(hasher.error(), UV_ENOTSUP);

  auto digest = uvpp::hash::Digest(Algorithm::kXxh3, {});
  CHECK_TRUE(!digest.has_value());
  CHECK_EQ(digest.error(), UV_ENOTSUP);

  // 摘要长度是算法属性，即使不可用也要如实回答（配置校验会先看它）。
  CHECK_EQ(uvpp::hash::DigestSize(Algorithm::kXxh3), static_cast<std::size_t>(8));
}

UVPP_TEST(hash, algorithm_metadata) {
  CHECK_TRUE(std::string(uvpp::hash::Name(Algorithm::kXxh64)) == "xxh64");
  CHECK_TRUE(std::string(uvpp::hash::Name(Algorithm::kXxh3)) == "xxh3");
  CHECK_TRUE(std::string(uvpp::hash::Name(Algorithm::kSha256)) == "sha256");
  CHECK_EQ(uvpp::hash::DigestSize(Algorithm::kXxh64), static_cast<std::size_t>(8));
  CHECK_EQ(uvpp::hash::DigestSize(Algorithm::kSha256), static_cast<std::size_t>(32));
  CHECK_TRUE(uvpp::hash::Available(Algorithm::kXxh64));
}

// ---------------------------------------------------------------------------
// 5. verify::：两级策略 + 算法合法性 + 分开计数的失败指标
// ---------------------------------------------------------------------------

UVPP_TEST(hash, verify_policy_modes) {
  const auto dual = uvpp::verify::Policy::Dual();
  CHECK_TRUE(dual.piece_enabled());
  CHECK_TRUE(dual.block_enabled());

  const auto block_only = uvpp::verify::Policy::BlockOnly();
  CHECK_TRUE(!block_only.piece_enabled());
  CHECK_TRUE(block_only.block_enabled());

  const auto none = uvpp::verify::Policy::None();
  CHECK_TRUE(!none.piece_enabled());
  CHECK_TRUE(!none.block_enabled());

  // 默认值 = 公网口径
  const uvpp::verify::Policy defaults;
  CHECK_TRUE(defaults.piece_enabled());
  CHECK_TRUE(defaults.block_enabled());
}

UVPP_TEST(hash, verify_algorithms_validate) {
  const auto defaults = uvpp::verify::Algorithms::Default();
  CHECK_EQ(uvpp::hash::DigestSize(defaults.piece), static_cast<std::size_t>(8));
  CHECK_EQ(uvpp::hash::DigestSize(defaults.block), static_cast<std::size_t>(32));

  // 默认配置在"有 OpenSSL"的构型下必须通过；在"没有"的构型下必须**失败**：
  // block 级是唯一的信任边界，没有可信摘要时"默认配置可用"才是错的。
  if (uvpp::hash::Available(Algorithm::kSha256)) {
    CHECK_TRUE(defaults.Validate().has_value());
  } else {
    auto no_crypto = defaults.Validate();
    CHECK_TRUE(!no_crypto.has_value());
    CHECK_EQ(no_crypto.error(), UV_ENOTSUP);
  }

  // piece 级要 8 字节短摘要：SHA-256 用在这里是 4 倍开销换不到额外保护
  uvpp::verify::Algorithms wide_piece;
  wide_piece.piece = Algorithm::kSha256;
  auto wide = wide_piece.Validate();
  CHECK_TRUE(!wide.has_value());
  CHECK_EQ(wide.error(), UV_EINVAL);

  // block 级必须 ≥ 32 字节：非密码学哈希不能当"可信基线"
  uvpp::verify::Algorithms weak_block;
  weak_block.block = Algorithm::kXxh64;
  auto weak = weak_block.Validate();
  CHECK_TRUE(!weak.has_value());
  CHECK_EQ(weak.error(), UV_EINVAL);

  // 本构建里不可用的算法 → ENOTSUP（配置期就失败，而不是跑到一半）
  uvpp::verify::Algorithms missing;
  missing.piece = Algorithm::kXxh3;
  auto absent = missing.Validate();
  CHECK_TRUE(!absent.has_value());
  CHECK_EQ(absent.error(), UV_ENOTSUP);
}

UVPP_TEST(hash, verify_stats_keep_the_two_levels_apart) {
  uvpp::verify::Stats stats;
  stats.RecordPiece(true);
  stats.RecordPiece(true);
  stats.RecordPiece(false);
  stats.RecordBlock(true);

  CHECK_EQ(stats.piece_checks, static_cast<std::uint64_t>(3));
  CHECK_EQ(stats.piece_failures, static_cast<std::uint64_t>(1));
  CHECK_EQ(stats.block_checks, static_cast<std::uint64_t>(1));
  CHECK_EQ(stats.block_failures, static_cast<std::uint64_t>(0));

  stats.RecordBlock(false);
  CHECK_EQ(stats.block_failures, static_cast<std::uint64_t>(1));
  // piece 的失败不会被算进 block：混成一个数字，故障定位就失焦了
  CHECK_EQ(stats.piece_failures, static_cast<std::uint64_t>(1));
}

}  // namespace

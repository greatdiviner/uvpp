// SHA-256 回归：内容标识符（`file_id_sha256` / `block_sha256`）的正确性底线。
//
// 这个用例刻意只比对公开的 NIST 向量，不依赖 OpenSSL：无论 crypto 开关如何、
// 无论走标量还是走平台加速（x86 SHA-NI / ARMv8 SHA2），摘要都必须一致。
// 在 ARM CI 上它同时充当加速路径的验收：`PlatformSupportsAccel()` 为真的机器
// 必须能把加速路径自检通过并接管压缩函数，否则这里会失败。
//
// SPDX-License-Identifier: MIT

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <uvpp/core/detail/sha256_accel.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::hash::Algorithm;
using uvpp::hash::Digest;

constexpr const char* kEmptySha256 =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
constexpr const char* kAbcSha256 =
    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
// 100 万个小写 a 的 SHA-256（FIPS 180-2 附录 B 的经典用例）。
constexpr const char* kMillionASha256 =
    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";

std::string HexOf(std::span<const std::byte> bytes) {
  return uvpp::hash::ToHex(bytes);
}

std::string DigestHex(const std::string& text) {
  std::span<const std::byte> span(reinterpret_cast<const std::byte*>(text.data()), text.size());
  auto digest = Digest(Algorithm::kSha256, span);
  CHECK_TRUE(digest.has_value());
  return uvpp::hash::ToHex(
      std::span<const std::byte>(reinterpret_cast<const std::byte*>(digest->data()), digest->size()));
}

}  // namespace

UVPP_TEST(sha256, known_vectors_match) {
  CHECK_EQ(DigestHex(std::string()), std::string(kEmptySha256));
  CHECK_EQ(DigestHex(std::string("abc")), std::string(kAbcSha256));
  CHECK_EQ(DigestHex(std::string(1000000, 'a')), std::string(kMillionASha256));
}

UVPP_TEST(sha256, padding_and_block_boundaries_match) {
  // 55/56/57 跨过单块补齐边界，63/64/65 跨过压缩块边界，119/120 跨过双块边界。
  const std::size_t sizes[] = {1, 2, 55, 56, 57, 63, 64, 65, 119, 120, 127, 128, 129, 1000};
  for (const std::size_t size : sizes) {
    const std::string text(size, 'a');
    std::span<const std::byte> span(reinterpret_cast<const std::byte*>(text.data()), text.size());
    auto oneshot = Digest(Algorithm::kSha256, span);
    CHECK_TRUE(oneshot.has_value());

    auto hasher = uvpp::hash::Create(Algorithm::kSha256);
    CHECK_TRUE(hasher.has_value());
    // 流式路径按不规则切片喂同一个缓冲，结果必须与一次性完全一致。
    std::size_t offset = 0;
    std::size_t chunk = 1;
    while (offset < size) {
      const std::size_t take = std::min(chunk * 7 + 1, size - offset);
      std::span<const std::byte> part(reinterpret_cast<const std::byte*>(text.data() + offset), take);
      CHECK_TRUE((*hasher)->Update(part).has_value());
      offset += take;
      ++chunk;
    }
    auto streamed = (*hasher)->Finish();
    CHECK_TRUE(streamed.has_value());
    CHECK_EQ(*streamed, *oneshot);
  }
}

UVPP_TEST(sha256, streaming_reuse_after_finish_matches_fresh) {
  const std::string text(200, 'k');
  std::span<const std::byte> span(reinterpret_cast<const std::byte*>(text.data()), text.size());
  auto hasher = uvpp::hash::Create(Algorithm::kSha256);
  CHECK_TRUE(hasher.has_value());
  CHECK_TRUE((*hasher)->Update(span).has_value());
  auto first = (*hasher)->Finish();
  CHECK_TRUE(first.has_value());
  CHECK_TRUE((*hasher)->Update(span).has_value());
  auto second = (*hasher)->Finish();
  CHECK_TRUE(second.has_value());
  CHECK_EQ(*first, *second);
}

UVPP_TEST(sha256, accel_self_test_passes_where_platform_claims_support) {
  using uvpp::detail::sha256_accel::AccelActive;
  using uvpp::detail::sha256_accel::PlatformSupportsAccel;
  // 报告支持 SHA-NI / ARM SHA2 的机器必须让加速路径通过自检并接管压缩函数；
  // 不支持的机器保持标量。两者都不允许出现摘要不一致（上面两个用例已覆盖）。
  if (PlatformSupportsAccel()) {
    CHECK_TRUE(AccelActive());
  }
  // 无论走哪条路径，"abc" 都必须是标准摘要——这一句在 ARM CI 上就是加速路径的实测。
  CHECK_EQ(DigestHex(std::string("abc")), std::string(kAbcSha256));
}

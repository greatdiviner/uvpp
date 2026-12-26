// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file block.h
/// @brief PCDN 节点块缓存（内容寻址目录 + 两态文件 + SQLite 元信息）。
///
/// 布局：`<root>/blocks/<bid[0]>/<bid>`，`bid = file_id_sha256_hex "." block_id`。
/// 磁盘只有两态：`.tmp`（部署中，不可服务）与已发布；没有 meta 文件、没有隔离区、
/// 没有 State 枚举。公共接口见 NODE_BLOCK_CACHE_V1_PLAN.md 第 16 节。

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <uv.h>

#include <uvpp/core/export.h>
#include <uvpp/core/hash.h>
#include <uvpp/core/result.h>
#include <uvpp/pcdn/piece.h>

namespace uvpp {
namespace block {

/// 内存别名：`XXH64(bid)`，只给 `piece::Cache` 等纯内存组件使用；磁盘/表/Redis 一律用 bid 字符串。
using Group = piece::Group;
using Index = piece::Index;

/// 内存别名函数：`GroupOf(bid) = XXH64(bid)`。只给 `piece::Cache` 等纯内存组件用；
/// 磁盘 / SQLite / Redis 一律使用 `bid` 字符串。
inline Group GroupOf(std::string_view bid) noexcept {
  auto sum = hash::Xxh64Sum(std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(bid.data()), bid.size()));
  return sum ? static_cast<Group>(sum.value()) : 0;
}

inline constexpr std::size_t kBidHexChars = 64;
inline constexpr std::uint32_t kMaxBlockId = 524287;  // 32 TiB / 64 MiB
inline constexpr std::size_t kBidMinLen = 66;         // 64 hex + '.' + 1 digit
inline constexpr std::size_t kBidMaxLen = 71;         // 64 hex + '.' + 6 digits
inline constexpr std::size_t kRootMaxLen = 120;       // Windows MAX_PATH 预算
inline constexpr std::size_t kBucketCount = 16;
inline constexpr const char* kLayoutVersion = "1 1";  // 格式版本 + fanout_chars=1

/// 块标识：`file_id_sha256_hex "." block_id`。
struct BlockKey {
  /// 小写十六进制 `hex(sha256(file_id))`，定长 64，不带结尾 NUL。
  std::array<char, kBidHexChars> file_id_sha256_hex{};
  std::uint32_t block_id = 0;

  /// 生成 `"<64hex>.<id>"`；不合法时返回空串。
  std::string ToBid() const;

  /// 解析已发布或 `.tmp` 两种形态；`bid` 大小写敏感，拒绝前导零与多点。
  static Result<BlockKey> Parse(std::string_view bid);
};

/// 块是否处于部署中形态（合法 `.tmp` 后缀）。
bool IsTmpName(std::string_view name) noexcept;

struct Options {
  /// 根目录（必填，不超过 120 字符）。
  std::string root;

  /// 块数配额；0 = 不限。
  std::uint64_t max_blocks = 1024;
  /// 字节配额；0 = 不限。
  std::uint64_t max_bytes = 4ull << 30;

  /// 同时在部署中的块数上限。
  std::uint32_t max_partial_blocks = 16;
  /// 连续摘要失败多少次进入黑名单。
  std::uint32_t fail_threshold = 3;
  /// 黑名单 TTL（秒）。
  std::uint32_t fail_ttl_sec = 3600;
  /// 计数批量落库周期。
  std::uint32_t flush_interval_ms = 30000;
  /// SQLite busy_timeout。
  std::uint32_t sqlite_busy_timeout_ms = 5000;
};

/// 一个已发布块的对外快照。
struct Info {
  std::string bid;
  std::uint64_t bytes = 0;
  /// 块级 SHA-256（64 位小写 hex）；扫描补行尚未回填时为空。
  std::string block_sha256;
};

struct Stats {
  std::uint64_t failures = 0;           ///< 摘要不符次数
  std::uint64_t misplaced = 0;          ///< 子目录名与 bid[0] 不符而删除
  std::uint64_t partial_discarded = 0;  ///< 启动清掉的 `.tmp` 数
  std::uint64_t evictions = 0;
  std::uint64_t evicted_bytes = 0;
  std::uint64_t erases = 0;
  std::uint64_t io_errors = 0;
  bool meta_degraded = false;           ///< meta.db 打开/校验失败，退化为无热度模式
  std::uint64_t fsyncs = 0;             ///< Seal 发布路径执行的 fsync 次数（文件 + 目录）
  std::uint64_t piece_mismatches = 0;   ///< 片级 `piece_xxh64` 诊断比对不符的次数（块级 SHA 相符时才会出现）
  std::uint64_t partial_rejected = 0;   ///< 部署中块数达 `max_partial_blocks` 而被背压（UV_EAGAIN）的 PutPiece 次数
};

/// 块存储（非线程安全，单线程使用）。
class UVPP_API Store {
 public:
  static Result<std::unique_ptr<Store>> Open(Options options);
  ~Store();

  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;

  const Options& options() const noexcept;
  const Stats& stats() const noexcept;
  void ResetStats() noexcept;

  std::size_t size() const noexcept;
  std::uint64_t bytes() const noexcept;

  Result<Info> Get(std::string_view bid) const;
  bool Exists(std::string_view bid) const noexcept;
  std::vector<Info> List() const;

  // 以下入口在 NB2–NB4 落地；当前返回 UV_ENOTSUP。
  Result<void> PutPiece(const BlockKey& key, Index index, std::span<const std::byte> data);
  Result<void> Seal(const BlockKey& key, std::span<const std::byte> expected_block_sha256 = {});
  /// 校验一个已发布块。块级 SHA-256 是权威：不符会删文件、计数并进黑名单。
  /// `expected_piece_xxh64` 非空时，块级通过后再按片现算 XXH64 逐片比对（仅诊断：
  /// 不符只写 `logs/verify.log` 的 `piece_xxh64_mismatch:<i>` 与 `Stats::piece_mismatches`，
  /// 不删文件、不进黑名单），片数不符返回 `UV_EINVAL`，任一片不符返回 `UV_EIO`。
  Result<void> Verify(const BlockKey& key, std::span<const std::uint64_t> expected_piece_xxh64 = {});
  Result<std::vector<std::byte>> Read(const BlockKey& key, Index index) const;
  Result<void> Erase(const BlockKey& key);
  /// 置脏 `last_used_ms`（命中/重传路径调用；随批量 flush 落库）。
  void Touch(const BlockKey& key) noexcept;
  /// 立即提交内存累计的计数批次；失败整批并回并返回错误。
  Result<void> Flush();

 private:
  struct Impl;
  explicit Store(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace block
}  // namespace uvpp

// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// 不可变配置快照与热更新存储（v3.55）。
//
// 设计边界：
//   * `Snapshot` 一旦发布就不再修改；读方拿 `shared_ptr<const Snapshot>`，无锁读取。
//   * 线上格式 = TLV body + 8 字节小端 FNV-1a 校验和；校验和不匹配直接拒绝，
//     当前生效快照保持上一版。
//   * 版本必须严格递增才能 `Apply`；要回退用 `Rollback()`（从历史栈取上一版）。
//   * 灰度表达式是纯 tag/attribute 布尔表达式：`canary && !beta`、`peer=abc`、
//     `region=x || tier=y`，支持 `!`、`&&`、`||` 与括号。
//
// SPDX-License-Identifier: MIT
#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace uvpp {
namespace config {

using Attributes = std::map<std::string, std::string>;

/// 规范 TLV 编码（不含末尾校验和）的 FNV-1a 64 位摘要。
UVPP_API std::uint64_t Checksum64(std::string_view bytes) noexcept;

/// 求值灰度 tag 表达式；空串或 `*` 恒真，语法错误按不匹配处理。
UVPP_API bool MatchGray(std::string_view expression, const Attributes& attributes);

struct UVPP_API Snapshot {
  std::uint64_t version = 0;
  std::string gray;
  std::map<std::string, std::string> values;

  /// 规范 TLV body（tag 排序：version / gray / values 按 key 升序）。
  std::string EncodeBody() const;
  /// body + 8 字节小端校验和。
  std::string Serialize() const;
  /// 校验和失败或格式非法返回 `UV_EPROTO`。
  static Result<Snapshot> Parse(std::string_view wire);
  /// 以 `gray` 表达式判断该快照是否命中给定标签集合。
  bool Matches(const Attributes& attributes) const;
  const std::string* Find(std::string_view key) const noexcept;
};

/// 线程安全的当前快照持有者：原子替换指针，历史栈支持回滚。
class UVPP_API SnapshotStore {
 public:
  SnapshotStore() = default;
  SnapshotStore(const SnapshotStore&) = delete;
  SnapshotStore& operator=(const SnapshotStore&) = delete;

  std::shared_ptr<const Snapshot> Current() const noexcept;

  /// 解析 + 校验和 + 版本递增校验，全部通过才切换；否则保留上一版并计入 rejected。
  Result<std::shared_ptr<const Snapshot>> Apply(std::string_view wire);
  Result<std::shared_ptr<const Snapshot>> Apply(std::shared_ptr<const Snapshot> next);

  /// 回到上一版；没有历史返回 `UV_ENOENT`。
  Result<std::shared_ptr<const Snapshot>> Rollback();

  std::size_t HistoryDepth() const;
  std::uint64_t Applied() const noexcept;
  std::uint64_t Rejected() const noexcept;

 private:
  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<const Snapshot>> history_;
  std::shared_ptr<const Snapshot> current_;
  std::uint64_t applied_ = 0;
  std::uint64_t rejected_ = 0;
};

}  // namespace config
}  // namespace uvpp

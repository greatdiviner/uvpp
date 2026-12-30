// uvpp - cache: shared Options, Stats and TTL helpers.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uvpp {
namespace cache {

/// 缓存容量、TTL 与策略参数。默认值刻意保守：容量 1024、不过期、SLRU 的
/// protected 段占 80%（与大多数实现对 SLRU 的经验值一致）。
struct Options {
  /// 最大条目数；0 表示不按容量淘汰（此时只有 TTL / 手动 `Erase` 能让条目消失）。
  std::size_t capacity = 1024;
  /// 条目存活时长（纳秒）；0 表示不过期。TTL 是**绝对**的：`Put` 时算好到期时刻，
  /// 之后 `Find`/`Get`/`Peek` 都按它判断，不做滑动续期（续期会让"永不过期"悄悄发生）。
  std::uint64_t ttl_nanos = 0;
  /// 仅 `Slru` / `WTinyLfu` 使用：protected 段占容量的比例，取值 (0, 1)。
  double protected_share = 0.8;
  /// 仅 `WTinyLfu` 使用：window（最近一小段）占容量的比例，取值 (0, 1)。
  /// Caffeine 的实测最优值是 1%：窗口只负责"刚来的立刻能用"，抗扫描靠主段。
  double window_share = 0.01;
};


/// 计数器。命中率 = hits / (hits + misses)；`evictions` 与 `expirations` 分开记，
/// 因为前者说明"容量不够"，后者说明"TTL 太短"，两者的处置完全不同。
struct Stats {
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;
  std::uint64_t inserts = 0;     ///< 新 key 落库
  std::uint64_t updates = 0;     ///< 已有 key 被覆盖
  std::uint64_t evictions = 0;   ///< 因容量被淘汰
  std::uint64_t expirations = 0; ///< 因 TTL 被丢弃（访问时发现 + Sweep 清掉）
  std::uint64_t erases = 0;      ///< 显式 `Erase`
  std::uint64_t promotions = 0;  ///< Slru / WTinyLfu：probation -> protected
  std::uint64_t demotions = 0;   ///< Slru / WTinyLfu：protected 溢出降级回 probation
  std::uint64_t admissions = 0;  ///< WTinyLfu：候选片通过准入进入主段
  std::uint64_t rejections = 0;  ///< WTinyLfu：候选片被拒（保住受害者）
};

namespace detail {

/// 到期时刻：`ttl == 0` 表示永不过期，用 0 表示。
inline std::uint64_t Deadline(std::uint64_t now_nanos, std::uint64_t ttl_nanos) noexcept {
  if (ttl_nanos == 0) {
    return 0;
  }
  const std::uint64_t deadline = now_nanos + ttl_nanos;
  // 溢出当成"永不过期"是错的（那条目会永远活着）；夹到最大值，让它尽快过期。
  return deadline < now_nanos ? ~static_cast<std::uint64_t>(0) : deadline;
}

inline bool Expired(std::uint64_t deadline, std::uint64_t now_nanos) noexcept {
  return deadline != 0 && now_nanos >= deadline;
}

/// TTL 取实例默认值，但允许逐条覆盖（`Options::ttl_nanos` 是"默认 TTL"，
/// 不是"唯一 TTL"：票据和图片的存活时长不可能一样）。
inline std::uint64_t EffectiveTtl(const Options& options, std::uint64_t override_nanos) noexcept {
  return override_nanos == 0 ? options.ttl_nanos : override_nanos;
}

}  // namespace detail

}  // namespace cache
}  // namespace uvpp

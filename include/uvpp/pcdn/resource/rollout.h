// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file rollout.h
/// @brief 灰度与回滚判定（T11）：按资源 digest / 节点 ID 的确定性分桶，
///        以及灰度期间错误率熔断阈值。
///
/// 分桶是纯函数：同一个资源（或节点）永远落在同一桶，所以灰度期间同一资源的读写
/// 不会在稳定版本与新版本之间来回跳；回滚只需把 `canary_per_10000` 置 0，
/// 不删除任何已有索引（升级失败可回滚不破坏已有索引，§18 验收）。

#include <uvpp/core/export.h>

#include <cstdint>
#include <string_view>

#include <uvpp/pcdn/resource/redis_index.h>

namespace uvpp {
namespace pcdn {
namespace resource {

enum class ReleaseTrack : std::uint8_t {
  kStable = 0,
  kCanary = 1,
};

/// `0` = 全量稳定（回滚位置），`10000` = 全量灰度。
struct UVPP_API GrayOptions {
  std::uint32_t canary_per_10000 = 0;       ///< 按资源 `file_id_sha256` 的灰度比例
  std::uint32_t node_canary_per_10000 = 0;  ///< 按节点 ID 的灰度比例
};

/// FNV-1a 32 位哈希，取模 10000（0..9999）。跨平台确定性，不依赖 `std::hash`。
UVPP_API std::uint32_t HashBucket10000(std::string_view text) noexcept;

/// 资源 digest 分桶：对 32 字节原始 digest 做 FNV-1a 后取模 10000。
UVPP_API std::uint32_t DigestBucket10000(const Digest& file_id_sha256) noexcept;

/// 比例 >= 10000 全灰度；0 全稳定；其余按桶号 `< canary_per_10000` 判灰度。
UVPP_API ReleaseTrack SelectResourceTrack(const Digest& file_id_sha256,
                                           const GrayOptions& options) noexcept;
UVPP_API ReleaseTrack SelectNodeTrack(std::string_view node_id,
                                      const GrayOptions& options) noexcept;

/// 灰度熔断阈值：窗口内样本数达到 `min_samples` 且错误率 `> max_error_rate`
/// 就触发熔断（调用方据此把 `canary_per_10000` 置 0 回滚）。
struct UVPP_API CircuitThresholds {
  double max_error_rate = 0.05;
  std::uint32_t min_samples = 20;
  std::uint64_t window_ms = 60000;
};

/// 简单滑窗熔断器（不自动复位：熔断后要求人工/配置回滚并显式 `Reset()`）。
class UVPP_API GrayCircuitBreaker {
 public:
  explicit GrayCircuitBreaker(CircuitThresholds thresholds = {});

  /// 记录一次请求结果，返回当前是否处于熔断状态。
  /// 窗口超时后自动开新窗口；一旦熔断，后续 `Observe` 直接返回 `true`。
  bool Observe(bool ok, std::uint64_t now_ms);
  bool Tripped() const noexcept;
  std::uint32_t Samples() const noexcept;
  std::uint32_t Errors() const noexcept;
  void Reset();

 private:
  CircuitThresholds thresholds_;
  bool tripped_ = false;
  bool has_window_ = false;
  std::uint64_t window_start_ms_ = 0;
  std::uint32_t samples_ = 0;
  std::uint32_t errors_ = 0;
};

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
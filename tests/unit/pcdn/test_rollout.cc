// Tests for pcdn::resource's rollout helpers (T11): deterministic gray buckets by
// resource digest / node ID, monotonic percentage, zero-percent rollback, and the
// gray-period circuit breaker.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uv.h>

#include <uvpp/pcdn/resource/rollout.h>

#include <cstdint>
#include <string>

namespace {

using uvpp::pcdn::resource::CircuitThresholds;
using uvpp::pcdn::resource::Digest;
using uvpp::pcdn::resource::DigestBucket10000;
using uvpp::pcdn::resource::GrayCircuitBreaker;
using uvpp::pcdn::resource::GrayOptions;
using uvpp::pcdn::resource::HashBucket10000;
using uvpp::pcdn::resource::ReleaseTrack;
using uvpp::pcdn::resource::SelectNodeTrack;
using uvpp::pcdn::resource::SelectResourceTrack;

Digest MakeDigest(std::uint8_t seed) {
  Digest digest{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    digest[i] = static_cast<std::uint8_t>(seed + i * 7);
  }
  return digest;
}

UVPP_TEST(pcdn_rollout, gray_buckets_are_deterministic_and_monotonic) {
  for (int i = 0; i < 64; ++i) {
    const std::string node = "node-" + std::to_string(i);
    const std::uint32_t a = HashBucket10000(node);
    const std::uint32_t b = HashBucket10000(node);
    CHECK_EQ(a, b);
    CHECK_TRUE(a < 10000);
  }

  // 比例 0 = 全稳定（回滚），10000 = 全灰度。
  GrayOptions off;
  GrayOptions full;
  full.canary_per_10000 = 10000;
  full.node_canary_per_10000 = 10000;
  for (int i = 0; i < 20; ++i) {
    const Digest digest = MakeDigest(static_cast<std::uint8_t>(i));
    CHECK_EQ(static_cast<int>(SelectResourceTrack(digest, off)),
             static_cast<int>(ReleaseTrack::kStable));
    CHECK_EQ(static_cast<int>(SelectResourceTrack(digest, full)),
             static_cast<int>(ReleaseTrack::kCanary));
  }

  // 同一资源在同一比例下结果稳定，且比例增大时只可能从稳定变灰度、不会倒退。
  GrayOptions low;
  low.canary_per_10000 = 2500;
  GrayOptions mid;
  mid.canary_per_10000 = 5000;
  GrayOptions high;
  high.canary_per_10000 = 7500;
  int low_count = 0;
  int mid_count = 0;
  int high_count = 0;
  for (int i = 0; i < 200; ++i) {
    const Digest digest = MakeDigest(static_cast<std::uint8_t>(i));
    const std::uint32_t bucket = DigestBucket10000(digest);
    const bool l = SelectResourceTrack(digest, low) == ReleaseTrack::kCanary;
    const bool m = SelectResourceTrack(digest, mid) == ReleaseTrack::kCanary;
    const bool h = SelectResourceTrack(digest, high) == ReleaseTrack::kCanary;
    CHECK_EQ(l, bucket < 2500);
    CHECK_EQ(m, bucket < 5000);
    CHECK_EQ(h, bucket < 7500);
    CHECK_TRUE(!l || m);
    CHECK_TRUE(!m || h);
    if (l) ++low_count;
    if (m) ++mid_count;
    if (h) ++high_count;
  }
  CHECK_TRUE(low_count <= mid_count && mid_count <= high_count);
  CHECK_TRUE(low_count > 0);
  CHECK_TRUE(high_count < 200);
}

UVPP_TEST(pcdn_rollout, node_track_canary_and_rollback) {
  const std::string node = "node-xyz";
  const std::uint32_t bucket = HashBucket10000(node);
  GrayOptions options;
  options.node_canary_per_10000 = bucket + 1;  // 桶号 < 阈值 → 灰度
  CHECK_EQ(static_cast<int>(SelectNodeTrack(node, options)),
           static_cast<int>(ReleaseTrack::kCanary));
  options.node_canary_per_10000 = bucket;  // 刚好不含该桶
  CHECK_EQ(static_cast<int>(SelectNodeTrack(node, options)),
           static_cast<int>(ReleaseTrack::kStable));
  options.node_canary_per_10000 = 0;  // 回滚
  CHECK_EQ(static_cast<int>(SelectNodeTrack(node, options)),
           static_cast<int>(ReleaseTrack::kStable));
  options.node_canary_per_10000 = 10000;
  CHECK_EQ(static_cast<int>(SelectNodeTrack(node, options)),
           static_cast<int>(ReleaseTrack::kCanary));
}

UVPP_TEST(pcdn_rollout, circuit_breaker_window_threshold_and_latch) {
  CircuitThresholds thresholds;
  thresholds.max_error_rate = 0.1;
  thresholds.min_samples = 10;
  thresholds.window_ms = 1000;
  GrayCircuitBreaker breaker(thresholds);

  // 样本不足 min_samples 不熔断，即使全错。
  for (int i = 0; i < 9; ++i) {
    CHECK_TRUE(!breaker.Observe(false, 0));
  }
  CHECK_EQ(breaker.Samples(), std::uint32_t{9});
  CHECK_EQ(breaker.Errors(), std::uint32_t{9});
  // 第 10 个样本错误率恰好 1.0 > 0.1 → 熔断。
  CHECK_TRUE(breaker.Observe(false, 10));
  CHECK_TRUE(breaker.Tripped());

  // 熔断保持（锁存）：后续成功也不自动恢复。
  CHECK_TRUE(breaker.Observe(true, 20));
  CHECK_TRUE(breaker.Tripped());

  breaker.Reset();
  CHECK_TRUE(!breaker.Tripped());
  CHECK_EQ(breaker.Samples(), std::uint32_t{0});

  // 恰好等于阈值不算超过；窗口过期后重新计数。
  for (int i = 0; i < 9; ++i) CHECK_TRUE(!breaker.Observe(true, 0));
  CHECK_TRUE(!breaker.Observe(false, 5));  // 1/10 == 0.1，不 > 0.1
  CHECK_TRUE(!breaker.Tripped());
  // 窗口过期（t=1500 >= 0 + 1000）：之前的错误清零。
  CHECK_TRUE(!breaker.Observe(true, 1500));
  CHECK_EQ(breaker.Samples(), std::uint32_t{1});
  CHECK_EQ(breaker.Errors(), std::uint32_t{0});
  for (int i = 0; i < 8; ++i) CHECK_TRUE(!breaker.Observe(false, 1501));  // 8/9，样本不足
  CHECK_TRUE(breaker.Observe(false, 1502));  // 9/10，仍不 > 0.1? 0.9 > 0.1 → 熔断
  CHECK_TRUE(breaker.Tripped());
}

}  // namespace
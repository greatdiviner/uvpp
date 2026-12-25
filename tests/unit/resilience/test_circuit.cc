// 熔断测试（uvpp::circuit::Breaker）。
//
// 时间全部是入参，所以"冷却 5 秒后"在用例里就是 `now + 5s` 这个数字，
// 没有任何真等待、没有 flake。
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <string>
#include <vector>

#include <uvpp/resilience/circuit_breaker.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"

namespace {

using uvpp::circuit::Breaker;
using uvpp::circuit::Decision;
using uvpp::circuit::Options;
using uvpp::circuit::Outcome;
using uvpp::circuit::Reason;
using uvpp::circuit::Snapshot;
using uvpp::circuit::State;

constexpr std::uint64_t kNow = 1'000'000'000ull;  // 任意起点
constexpr std::uint64_t kSecond = 1'000'000'000ull;

constexpr const char* kPeer = "peer-a";
constexpr const char* kKcp = "kcp";
constexpr const char* kTcp = "tcp";

/// 连续失败 n 次（每次都先 Acquire 再 Record，和真实调用方的顺序一致）。
void FailTimes(Breaker& breaker, int n, Outcome outcome, std::uint64_t now) {
  for (int i = 0; i < n; ++i) {
    const Decision decision = breaker.Acquire(kPeer, kKcp, now);
    CHECK_TRUE(decision.allowed);
    CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kKcp, outcome, now)));
  }
}

/// 一次成功（同样先 Acquire）。
void SucceedOnce(Breaker& breaker, std::uint64_t now) {
  const Decision decision = breaker.Acquire(kPeer, kKcp, now);
  CHECK_TRUE(decision.allowed);
  CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kKcp, Outcome::kSuccess, now)));
}

/// 把 `Result<Snapshot>` 取出来（不要写 `*breaker.Get(...)`：临时 Result 会立刻析构）。
Snapshot Take(uvpp::Result<Snapshot> result) {
  CHECK_TRUE(static_cast<bool>(result));
  return result.has_value() ? *result : Snapshot{};
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. 健康链路：一直放行，统计逐项对上
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, healthy_requests_pass_and_are_counted) {
  Breaker breaker;
  SucceedOnce(breaker, kNow);
  SucceedOnce(breaker, kNow);

  CHECK_EQ(breaker.stats().allowed, static_cast<std::uint64_t>(2));
  CHECK_EQ(breaker.stats().denied, static_cast<std::uint64_t>(0));
  CHECK_EQ(breaker.stats().recorded, static_cast<std::uint64_t>(2));
  CHECK_EQ(breaker.size(), static_cast<std::size_t>(1));

  const Snapshot snapshot = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(snapshot.state), static_cast<int>(State::kClosed));
  CHECK_EQ(snapshot.samples, static_cast<std::size_t>(2));
  CHECK_EQ(snapshot.failures, static_cast<std::uint64_t>(0));
  CHECK_EQ(snapshot.consecutive_failures, static_cast<std::uint32_t>(0));
}

// ---------------------------------------------------------------------------
// 2. 连续失败达阈值即熔断，冷却期内一律拒（kCooling），且不延长
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, consecutive_failures_trip_and_cooling_denies) {
  Breaker breaker;  // 默认 consecutive_failures = 5
  FailTimes(breaker, 5, Outcome::kFailure, kNow);

  const Snapshot tripped = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(tripped.state), static_cast<int>(State::kOpen));
  CHECK_EQ(static_cast<int>(tripped.reason), static_cast<int>(Reason::kConsecutiveFailures));
  CHECK_EQ(tripped.opened_until, kNow + breaker.options().open_nanos);

  const Decision denied = breaker.Acquire(kPeer, kKcp, kNow + kSecond);
  CHECK_FALSE(denied.allowed);
  CHECK_EQ(static_cast<int>(denied.reason), static_cast<int>(Reason::kCooling));
  CHECK_EQ(static_cast<int>(denied.state), static_cast<int>(State::kOpen));

  // 熔断期间又失败一次：不延长冷却（opened_until 不动），只记迟到回执。
  CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kKcp, Outcome::kFailure, kNow + 2 * kSecond)));
  const Snapshot after = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(after.opened_until, kNow + breaker.options().open_nanos);
  CHECK_EQ(breaker.stats().late_feedback, static_cast<std::uint64_t>(1));
  CHECK_EQ(breaker.stats().opened, static_cast<std::uint64_t>(1));
}

// ---------------------------------------------------------------------------
// 3. 冷却到期 → 半开只放一个探测（名额满即 kProbing）
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, cooling_expiry_opens_one_probe_only) {
  Breaker breaker;
  FailTimes(breaker, 5, Outcome::kFailure, kNow);

  const std::uint64_t later = kNow + breaker.options().open_nanos;
  const Decision probe = breaker.Acquire(kPeer, kKcp, later);
  CHECK_TRUE(probe.allowed);
  CHECK_TRUE(probe.probe);
  CHECK_EQ(static_cast<int>(probe.state), static_cast<int>(State::kHalfOpen));
  CHECK_EQ(breaker.stats().half_opened, static_cast<std::uint64_t>(1));
  CHECK_EQ(breaker.stats().probes, static_cast<std::uint64_t>(1));

  // 默认 half_open_probes = 1，所以第二个并发探测被拒。
  const Decision busy = breaker.Acquire(kPeer, kKcp, later);
  CHECK_FALSE(busy.allowed);
  CHECK_EQ(static_cast<int>(busy.reason), static_cast<int>(Reason::kProbing));

  const Snapshot snapshot = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(snapshot.state), static_cast<int>(State::kHalfOpen));
  CHECK_EQ(snapshot.probes_inflight, static_cast<std::uint32_t>(1));
}

// ---------------------------------------------------------------------------
// 4. 探测成功累计达标 → 恢复，窗口清空、reason 归零
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, probe_success_recovers_and_clears_the_window) {
  Options options;
  options.half_open_successes = 2;
  options.half_open_probes = 2;
  Breaker breaker(options);
  FailTimes(breaker, 5, Outcome::kFailure, kNow);

  const std::uint64_t later = kNow + options.open_nanos;
  // 两个探测都在飞；第一个成功还不够，第二个成功才恢复。
  const Decision first = breaker.Acquire(kPeer, kKcp, later);
  const Decision second = breaker.Acquire(kPeer, kKcp, later);
  CHECK_TRUE(first.allowed);
  CHECK_TRUE(second.allowed);

  CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kKcp, Outcome::kSuccess, later)));
  Snapshot midway = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(midway.state), static_cast<int>(State::kHalfOpen));
  CHECK_EQ(midway.half_open_successes, static_cast<std::uint32_t>(1));

  CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kKcp, Outcome::kSuccess, later)));
  const Snapshot recovered = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(recovered.state), static_cast<int>(State::kClosed));
  CHECK_EQ(static_cast<int>(recovered.reason), static_cast<int>(Reason::kNone));
  CHECK_EQ(recovered.samples, static_cast<std::size_t>(0));  // 窗口连同 5 次失败一起丢掉
  CHECK_EQ(recovered.failures, static_cast<std::uint64_t>(0));
  CHECK_EQ(breaker.stats().recovered, static_cast<std::uint64_t>(1));

  midway = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(midway.state), static_cast<int>(State::kClosed));
}

// ---------------------------------------------------------------------------
// 5. 探测失败 → 立刻重新熔断（kProbeFailed），冷却重新计时
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, probe_failure_trips_again_immediately) {
  Breaker breaker;
  FailTimes(breaker, 5, Outcome::kFailure, kNow);
  const std::uint64_t later = kNow + breaker.options().open_nanos;

  const Decision probe = breaker.Acquire(kPeer, kKcp, later);
  CHECK_TRUE(probe.probe);
  CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kKcp, Outcome::kTimeout, later)));

  const Snapshot snapshot = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(snapshot.state), static_cast<int>(State::kOpen));
  CHECK_EQ(static_cast<int>(snapshot.reason), static_cast<int>(Reason::kProbeFailed));
  CHECK_EQ(snapshot.opened_at, later);
  CHECK_EQ(snapshot.opened_until, later + breaker.options().open_nanos);
  CHECK_EQ(snapshot.opens, static_cast<std::uint32_t>(2));
  CHECK_EQ(breaker.stats().opened, static_cast<std::uint64_t>(2));
}

// ---------------------------------------------------------------------------
// 6. 失败率要等够 min_samples 才判（否则刚入场的 peer 一次失败就 100%）
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, failure_ratio_waits_for_min_samples) {
  Options options;
  options.window = 10;
  options.min_samples = 6;
  options.failure_ratio = 0.5;
  options.consecutive_failures = 0;  // 关掉这条，只看失败率
  Breaker breaker(options);

  // 前 5 个样本里 4 个失败：失败率 80%，但样本不足，不熔断。
  for (int i = 0; i < 4; ++i) {
    const Decision decision = breaker.Acquire(kPeer, kKcp, kNow);
    CHECK_TRUE(decision.allowed);
    CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kKcp, Outcome::kFailure, kNow)));
  }
  SucceedOnce(breaker, kNow);
  CHECK_EQ(static_cast<int>(Take(breaker.Get(kPeer, kKcp)).state), static_cast<int>(State::kClosed));

  // 第 6 个样本成功 → 4/6 = 66% >= 50%，熔断。
  SucceedOnce(breaker, kNow);
  const Snapshot snapshot = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(snapshot.state), static_cast<int>(State::kOpen));
  CHECK_EQ(static_cast<int>(snapshot.reason), static_cast<int>(Reason::kFailureRatio));
}

// ---------------------------------------------------------------------------
// 7. 超时率是独立的一条线：失败率不高但超时占比高，也会熔断
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, timeout_ratio_is_a_separate_line) {
  Options options;
  options.window = 10;
  options.min_samples = 5;
  options.failure_ratio = 0.9;   // 故意抬高，保证这条不先触发
  options.timeout_ratio = 0.4;
  options.consecutive_failures = 0;
  Breaker breaker(options);

  // 3 超时 + 2 成功：失败率 60% < 90%，超时率 60% >= 40%。
  FailTimes(breaker, 3, Outcome::kTimeout, kNow);
  SucceedOnce(breaker, kNow);
  SucceedOnce(breaker, kNow);

  const Snapshot snapshot = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(snapshot.state), static_cast<int>(State::kOpen));
  CHECK_EQ(static_cast<int>(snapshot.reason), static_cast<int>(Reason::kTimeoutRatio));
  CHECK_EQ(snapshot.timeouts, static_cast<std::uint64_t>(3));
  CHECK_EQ(snapshot.failures, static_cast<std::uint64_t>(3));  // 超时也算失败
}

// ---------------------------------------------------------------------------
// 8. 窗口是滑动的：老失败滑出去之后不该再算账
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, window_slides_and_old_failures_leave) {
  Options options;
  options.window = 4;
  options.min_samples = 4;
  options.failure_ratio = 0.75;
  options.timeout_ratio = 0.0;   // 关掉
  options.consecutive_failures = 0;
  Breaker breaker(options);

  // 2 失败 2 成功：失败率 50% < 75%，不熔断。
  FailTimes(breaker, 2, Outcome::kFailure, kNow);
  SucceedOnce(breaker, kNow);
  SucceedOnce(breaker, kNow);
  CHECK_EQ(static_cast<int>(Take(breaker.Get(kPeer, kKcp)).state), static_cast<int>(State::kClosed));

  // 再来 4 个成功，把 2 次失败全部挤出窗口：失败率 0%。
  for (int i = 0; i < 4; ++i) SucceedOnce(breaker, kNow);
  const Snapshot snapshot = Take(breaker.Get(kPeer, kKcp));
  CHECK_EQ(static_cast<int>(snapshot.state), static_cast<int>(State::kClosed));
  CHECK_EQ(snapshot.failures, static_cast<std::uint64_t>(0));
  CHECK_EQ(snapshot.samples, static_cast<std::size_t>(4));
}

// ---------------------------------------------------------------------------
// 9. 人工阻断与熔断互不覆盖：阻断时不改状态，解除后按原状态继续
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, manual_block_is_independent_of_breaker_state) {
  Breaker breaker;
  SucceedOnce(breaker, kNow);
  CHECK_TRUE(static_cast<bool>(breaker.SetManual(kPeer, kKcp, true)));

  const Decision denied = breaker.Acquire(kPeer, kKcp, kNow);
  CHECK_FALSE(denied.allowed);
  CHECK_EQ(static_cast<int>(denied.reason), static_cast<int>(Reason::kManual));
  CHECK_EQ(breaker.stats().manual_denied, static_cast<std::uint64_t>(1));

  // 阻断期间的回执照常记账，但状态仍是 closed、失败率照算。
  CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kKcp, Outcome::kFailure, kNow)));
  Snapshot snapshot = Take(breaker.Get(kPeer, kKcp));
  CHECK_TRUE(snapshot.manual);
  CHECK_EQ(static_cast<int>(snapshot.state), static_cast<int>(State::kClosed));

  // 解除阻断：健康状态照旧放行。
  CHECK_TRUE(static_cast<bool>(breaker.SetManual(kPeer, kKcp, false)));
  const Decision allowed = breaker.Acquire(kPeer, kKcp, kNow);
  CHECK_TRUE(allowed.allowed);
  CHECK_FALSE(allowed.probe);
  snapshot = Take(breaker.Get(kPeer, kKcp));
  CHECK_FALSE(snapshot.manual);
}

// ---------------------------------------------------------------------------
// 10. 未知键：Record 记 orphan 并返回 ENOENT，Get 也 ENOENT
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, unknown_keys_are_reported_as_missing) {
  Breaker breaker;
  CHECK_EQ(breaker.Record("nobody", kKcp, Outcome::kSuccess, kNow).error(), UV_ENOENT);
  CHECK_EQ(breaker.stats().orphan_records, static_cast<std::uint64_t>(1));
  CHECK_EQ(breaker.Get("nobody", kKcp).error(), UV_ENOENT);
  CHECK_EQ(breaker.size(), static_cast<std::size_t>(0));

  // Acquire 会建键，之后 Record 就认得。
  CHECK_TRUE(breaker.Acquire("nobody", kKcp, kNow).allowed);
  CHECK_TRUE(static_cast<bool>(breaker.Record("nobody", kKcp, Outcome::kSuccess, kNow)));
}

// ---------------------------------------------------------------------------
// 11. 键按 (peer, transport) 分开：一条链路熔断不影响另一条
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, keys_are_per_transport) {
  Breaker breaker;
  FailTimes(breaker, 5, Outcome::kFailure, kNow);
  CHECK_EQ(static_cast<int>(Take(breaker.Get(kPeer, kKcp)).state), static_cast<int>(State::kOpen));

  const Decision tcp = breaker.Acquire(kPeer, kTcp, kNow);
  CHECK_TRUE(tcp.allowed);
  CHECK_TRUE(static_cast<bool>(breaker.Record(kPeer, kTcp, Outcome::kSuccess, kNow)));
  CHECK_EQ(static_cast<int>(Take(breaker.Get(kPeer, kTcp)).state), static_cast<int>(State::kClosed));
  CHECK_EQ(breaker.size(), static_cast<std::size_t>(2));
}

// ---------------------------------------------------------------------------
// 12. 空键被拒且会计数；Validate 抓出离谱配置，构造时顺手夹取
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, invalid_keys_and_bad_options) {
  Breaker breaker;
  const Decision empty = breaker.Acquire("", kKcp, kNow);
  CHECK_FALSE(empty.allowed);
  CHECK_EQ(static_cast<int>(empty.reason), static_cast<int>(Reason::kInvalidKey));
  CHECK_EQ(breaker.stats().invalid_keys, static_cast<std::uint64_t>(1));
  CHECK_EQ(breaker.Record(kPeer, "", Outcome::kSuccess, kNow).error(), UV_EINVAL);

  Options bad;
  bad.window = 0;
  std::string why;
  CHECK_FALSE(bad.Validate(&why));
  CHECK_EQ(why, std::string("window must be >= 1"));

  Options lopsided;
  lopsided.window = 8;
  lopsided.min_samples = 100;  // > window
  CHECK_FALSE(lopsided.Validate(nullptr));
  Breaker clamped(lopsided);
  CHECK_EQ(clamped.options().min_samples, static_cast<std::size_t>(8));

  Options zero_probes;
  zero_probes.half_open_probes = 0;
  zero_probes.half_open_successes = 0;
  CHECK_FALSE(zero_probes.Validate(nullptr));
  Breaker fixed(zero_probes);
  CHECK_EQ(fixed.options().half_open_probes, static_cast<std::uint32_t>(1));
  CHECK_EQ(fixed.options().half_open_successes, static_cast<std::uint32_t>(1));
}

// ---------------------------------------------------------------------------
// 13. 键表有界：超过 max_keys 淘汰最久没碰过的那个
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, max_keys_evicts_the_least_recently_used) {
  Options options;
  options.max_keys = 2;
  Breaker breaker(options);

  CHECK_TRUE(breaker.Acquire("old", kKcp, kNow).allowed);
  CHECK_TRUE(breaker.Acquire("new", kKcp, kNow + 10).allowed);
  // 复用 "old"，让它变成"最近用过"。
  CHECK_TRUE(breaker.Acquire("old", kKcp, kNow + 20).allowed);
  // 第三个键进来，最久没碰过的 "new" 被淘汰。
  CHECK_TRUE(breaker.Acquire("third", kKcp, kNow + 30).allowed);

  CHECK_EQ(breaker.size(), static_cast<std::size_t>(2));
  CHECK_EQ(breaker.stats().evicted_keys, static_cast<std::uint64_t>(1));
  CHECK_EQ(breaker.Get("new", kKcp).error(), UV_ENOENT);
  CHECK_TRUE(static_cast<bool>(breaker.Get("old", kKcp)));
}

// ---------------------------------------------------------------------------
// 14. 坏 peer 清单 + Forget：上层据此关掉连接，关完就把账清掉
// ---------------------------------------------------------------------------

UVPP_TEST(circuit, open_keys_lists_bad_peers_and_forget_clears_them) {
  Breaker breaker;
  FailTimes(breaker, 5, Outcome::kFailure, kNow);         // peer-a/kcp 熔断
  for (int i = 0; i < 5; ++i) {                            // peer-b/tcp 熔断
    CHECK_TRUE(breaker.Acquire("peer-b", kTcp, kNow).allowed);
    CHECK_TRUE(static_cast<bool>(breaker.Record("peer-b", kTcp, Outcome::kTimeout, kNow)));
  }
  CHECK_TRUE(breaker.Acquire("peer-c", kKcp, kNow).allowed);  // 健康

  const std::vector<uvpp::circuit::Key> bad = breaker.OpenKeys();
  CHECK_EQ(bad.size(), static_cast<std::size_t>(2));
  bool saw_a = false;
  bool saw_b = false;
  for (const auto& key : bad) {
    if (key.peer == kPeer && key.transport == kKcp) saw_a = true;
    if (key.peer == "peer-b" && key.transport == kTcp) saw_b = true;
  }
  CHECK_TRUE(saw_a);
  CHECK_TRUE(saw_b);

  CHECK_TRUE(breaker.Forget(kPeer, kKcp));
  CHECK_FALSE(breaker.Forget(kPeer, kKcp));
  CHECK_EQ(breaker.OpenKeys().size(), static_cast<std::size_t>(1));
  // Forget 之后这个键是全新的：立刻就能再放行。
  CHECK_TRUE(breaker.Acquire(kPeer, kKcp, kNow).allowed);
  CHECK_EQ(static_cast<int>(Take(breaker.Get(kPeer, kKcp)).state), static_cast<int>(State::kClosed));
}

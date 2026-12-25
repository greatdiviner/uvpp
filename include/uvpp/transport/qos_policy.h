// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

/// @file transport/qos_policy.h
/// @brief Priority mapping for WeightedQueue and per-tag bandwidth budgets.
///
/// `QosPolicy` maps the five coarse `TrafficPriority` levels onto the three
/// `throttle::WeightedQueue` classes and exposes the resulting queue options.
/// `BudgetPolicy` adds a minimal per-`ConnectionTag` token-bucket budget so a
/// tag can be shaped independently (for example background P2P uploads vs
/// server-to-server sync) without pulling in a full scheduler.
#include <uvpp/core/buffer.h>
#include <uvpp/core/clock.h>
#include <uvpp/core/export.h>
#include <uvpp/resilience/rate_limit.h>
#include <uvpp/core/result.h>
#include <uvpp/resilience/throttle.h>
#include <uvpp/transport/context.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace uvpp {
namespace transport {

struct QosPolicyOptions {
  /// Weights indexed by throttle::Priority (kHigh=0, kNormal=1, kBackground=2).
  /// All must be > 0 so the lower classes cannot be starved.
  std::array<double, throttle::kPriorities> weights{8.0, 2.0, 1.0};
  /// Mapping indexed by TrafficPriority (background, low, normal, high, signaling).
  std::array<throttle::Priority, 5> priority_map{
      throttle::Priority::kBackground,
      throttle::Priority::kNormal,
      throttle::Priority::kNormal,
      throttle::Priority::kHigh,
      throttle::Priority::kHigh,
  };
  std::size_t quantum_bytes = 1200;
  std::size_t max_queued_bytes = 4 * 1024 * 1024;
  double pacing_rate_per_second = 0.0;
  double pacing_burst = 0.0;

  static QosPolicyOptions Default();
  /// Signaling/control weighted much higher than bulk background traffic.
  static QosPolicyOptions SignalingFirst();
};

class UVPP_API QosPolicy {
 public:
  static Result<QosPolicy> Create(QosPolicyOptions options = {});
  QosPolicy(const QosPolicy&) = default;
  QosPolicy& operator=(const QosPolicy&) = default;
  ~QosPolicy() = default;

  throttle::Priority Classify(TrafficPriority priority) const noexcept;
  double WeightFor(TrafficPriority priority) const noexcept;
  throttle::WeightedQueueOptions QueueOptions() const noexcept;
  Result<throttle::WeightedQueue> CreateQueue() const;

  /// Convenience wrappers: classify and push into a caller-owned queue.
  Result<void> Push(throttle::WeightedQueue& queue, TrafficPriority priority,
                    BufferChain slice) const;
  Result<void> Push(throttle::WeightedQueue& queue, const ConnectionContext& context,
                    BufferChain slice) const;

  const QosPolicyOptions& options() const noexcept { return options_; }

 private:
  explicit QosPolicy(QosPolicyOptions options) : options_(std::move(options)) {}
  QosPolicyOptions options_;
};

struct BudgetPolicyOptions {
  /// Token-bucket rate in bytes/second indexed by ConnectionTag
  /// (kUnknown=0, kClient=1, kP2pPeer=2, kServerToServer=3).  0 = unlimited.
  std::array<double, 4> rate_bytes_per_second = {0.0, 0.0, 0.0, 0.0};
  /// Burst in bytes; <= 0 defaults to max(rate * 0.1, 1).
  std::array<double, 4> burst_bytes = {0.0, 0.0, 0.0, 0.0};

  static BudgetPolicyOptions Default();
};

struct BudgetPolicyStats {
  std::array<std::uint64_t, 4> consumed_bytes = {0, 0, 0, 0};
  std::array<std::uint64_t, 4> rejected = {0, 0, 0, 0};
  std::array<std::uint64_t, 4> refunded_bytes = {0, 0, 0, 0};
};

class UVPP_API BudgetPolicy {
 public:
  static Result<BudgetPolicy> Create(BudgetPolicyOptions options = {});
  BudgetPolicy(BudgetPolicy&&) noexcept = default;
  BudgetPolicy& operator=(BudgetPolicy&&) noexcept = default;
  BudgetPolicy(const BudgetPolicy&) = delete;
  BudgetPolicy& operator=(const BudgetPolicy&) = delete;
  ~BudgetPolicy() = default;

  /// Take |bytes| from the tag's bucket.  Unlimited -> success;
  /// insufficient tokens -> `UV_EAGAIN` (or `UV_EINVAL` for a chunk larger
  /// than the bucket burst / non-finite rate at creation).
  Result<void> TryConsume(ConnectionTag tag, std::size_t bytes,
                          std::uint64_t now_nanos = 0);
  /// Nanoseconds until |bytes| would be available (0 when ready/unlimited;
  /// `UINT64_MAX` when the chunk can never fit the bucket).
  std::uint64_t NanosUntil(ConnectionTag tag, std::size_t bytes,
                           std::uint64_t now_nanos = 0) const;
  /// Return tokens after a cancelled/failed send.
  void Refund(ConnectionTag tag, std::size_t bytes,
              std::uint64_t now_nanos = 0);

  bool Unlimited(ConnectionTag tag) const noexcept;
  BudgetPolicyStats Stats() const;
  const BudgetPolicyOptions& options() const noexcept;
  void Reset(std::uint64_t now_nanos = 0);

 private:
  BudgetPolicy(BudgetPolicyOptions options,
               std::array<std::optional<TokenBucket>, 4> buckets)
      : options_(std::move(options)), buckets_(std::move(buckets)) {}

  BudgetPolicyOptions options_;
  mutable std::array<std::optional<TokenBucket>, 4> buckets_;
  BudgetPolicyStats stats_;
};

}  // namespace transport
}  // namespace uvpp

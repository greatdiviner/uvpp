// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/transport/qos_policy.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace uvpp {
namespace transport {
namespace {

std::size_t TagIndex(ConnectionTag tag) noexcept {
  const auto raw = static_cast<std::size_t>(tag);
  return raw < 4 ? raw : 0;
}

std::size_t PriorityIndex(TrafficPriority priority) noexcept {
  const auto raw = static_cast<std::size_t>(priority);
  return raw < 5 ? raw : static_cast<std::size_t>(TrafficPriority::kNormal);
}

double EffectiveBurst(double rate, double burst) {
  if (burst > 0.0) return burst;
  return std::max(rate * 0.1, 1.0);
}

}  // namespace

QosPolicyOptions QosPolicyOptions::Default() { return {}; }

QosPolicyOptions QosPolicyOptions::SignalingFirst() {
  QosPolicyOptions options;
  options.weights = {16.0, 2.0, 1.0};
  return options;
}

Result<QosPolicy> QosPolicy::Create(QosPolicyOptions options) {
  for (double weight : options.weights) {
    if (!std::isfinite(weight) || weight <= 0.0) return Error(UV_EINVAL);
  }
  if (options.quantum_bytes == 0 || options.max_queued_bytes == 0) {
    return Error(UV_EINVAL);
  }
  if (!std::isfinite(options.pacing_rate_per_second) ||
      options.pacing_rate_per_second < 0.0 ||
      !std::isfinite(options.pacing_burst) || options.pacing_burst < 0.0) {
    return Error(UV_EINVAL);
  }
  return QosPolicy(std::move(options));
}

throttle::Priority QosPolicy::Classify(TrafficPriority priority) const noexcept {
  return options_.priority_map[PriorityIndex(priority)];
}

double QosPolicy::WeightFor(TrafficPriority priority) const noexcept {
  return options_.weights[throttle::PriorityIndex(Classify(priority))];
}

throttle::WeightedQueueOptions QosPolicy::QueueOptions() const noexcept {
  throttle::WeightedQueueOptions options;
  options.weights = options_.weights;
  options.quantum_bytes = options_.quantum_bytes;
  options.max_queued_bytes = options_.max_queued_bytes;
  options.pacing_rate_per_second = options_.pacing_rate_per_second;
  options.pacing_burst = options_.pacing_burst;
  return options;
}

Result<throttle::WeightedQueue> QosPolicy::CreateQueue() const {
  return throttle::WeightedQueue::Create(QueueOptions());
}

Result<void> QosPolicy::Push(throttle::WeightedQueue& queue, TrafficPriority priority,
                             BufferChain slice) const {
  return queue.Push(Classify(priority), std::move(slice));
}

Result<void> QosPolicy::Push(throttle::WeightedQueue& queue,
                             const ConnectionContext& context,
                             BufferChain slice) const {
  return Push(queue, context.priority, std::move(slice));
}

BudgetPolicyOptions BudgetPolicyOptions::Default() { return {}; }

Result<BudgetPolicy> BudgetPolicy::Create(BudgetPolicyOptions options) {
  std::array<std::optional<TokenBucket>, 4> buckets;
  for (std::size_t i = 0; i < 4; ++i) {
    const double rate = options.rate_bytes_per_second[i];
    const double burst = options.burst_bytes[i];
    if (!std::isfinite(rate) || rate < 0.0 ||
        !std::isfinite(burst) || burst < 0.0) {
      return Error(UV_EINVAL);
    }
    if (rate > 0.0) {
      buckets[i].emplace(rate, EffectiveBurst(rate, burst));
    }
  }
  return BudgetPolicy(std::move(options), std::move(buckets));
}

Result<void> BudgetPolicy::TryConsume(ConnectionTag tag, std::size_t bytes,
                                      std::uint64_t now_nanos) {
  if (bytes == 0) return Result<void>{};
  const std::size_t index = TagIndex(tag);
  auto& bucket = buckets_[index];
  if (!bucket) return Result<void>{};
  const std::uint64_t now = now_nanos != 0 ? now_nanos : MonotonicNanos();
  if (!bucket->TryTake(static_cast<double>(bytes), now)) {
    ++stats_.rejected[index];
    return Error(UV_EAGAIN);
  }
  stats_.consumed_bytes[index] += bytes;
  return Result<void>{};
}

std::uint64_t BudgetPolicy::NanosUntil(ConnectionTag tag, std::size_t bytes,
                                       std::uint64_t now_nanos) const {
  if (bytes == 0) return 0;
  const std::size_t index = TagIndex(tag);
  auto& bucket = buckets_[index];
  if (!bucket) return 0;
  const std::uint64_t now = now_nanos != 0 ? now_nanos : MonotonicNanos();
  return bucket->NanosUntil(static_cast<double>(bytes), now);
}

void BudgetPolicy::Refund(ConnectionTag tag, std::size_t bytes,
                          std::uint64_t now_nanos) {
  if (bytes == 0) return;
  const std::size_t index = TagIndex(tag);
  auto& bucket = buckets_[index];
  if (!bucket) return;
  const std::uint64_t now = now_nanos != 0 ? now_nanos : MonotonicNanos();
  bucket->Deposit(static_cast<double>(bytes), now);
  stats_.refunded_bytes[index] += bytes;
}

bool BudgetPolicy::Unlimited(ConnectionTag tag) const noexcept {
  return !buckets_[TagIndex(tag)].has_value();
}

BudgetPolicyStats BudgetPolicy::Stats() const { return stats_; }
const BudgetPolicyOptions& BudgetPolicy::options() const noexcept { return options_; }

void BudgetPolicy::Reset(std::uint64_t now_nanos) {
  const std::uint64_t now = now_nanos != 0 ? now_nanos : MonotonicNanos();
  for (std::size_t i = 0; i < 4; ++i) {
    if (options_.rate_bytes_per_second[i] > 0.0) {
      buckets_[i].emplace(
          options_.rate_bytes_per_second[i],
          EffectiveBurst(options_.rate_bytes_per_second[i], options_.burst_bytes[i]));
      if (now != 0) {
        // TokenBucket starts full; timestamp is refreshed on first use.
        (void)buckets_[i]->Available(now);
      }
    } else {
      buckets_[i].reset();
    }
  }
  stats_ = BudgetPolicyStats{};
}

}  // namespace transport
}  // namespace uvpp

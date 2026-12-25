// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/resilience/bandwidth_estimator.h>

#include <algorithm>
#include <chrono>

namespace uvpp {
namespace {

double ComputeBps(std::uint64_t bytes, std::uint64_t interval_ns) {
  if (interval_ns == 0 || bytes == 0) return 0.0;
  return static_cast<double>(bytes) * 8.0e9 / static_cast<double>(interval_ns);
}

}  // namespace

BandwidthEstimator::BandwidthEstimator(BandwidthEstimatorOptions options)
    : options_(std::move(options)) {
  if (options_.min_interval_ns == 0) options_.min_interval_ns = 1;
  if (options_.max_sample_age_ns == 0) options_.max_sample_age_ns = 1;
  if (options_.window_samples == 0) options_.window_samples = 1;
  if (options_.window_samples > samples_.size()) options_.window_samples = samples_.size();
}

void BandwidthEstimator::Reset() {
  bytes_in_flight_ = 0;
  interval_start_ns_ = 0;
  interval_delivered_ = 0;
  interval_open_ = false;
  app_limited_ = false;
  sample_count_ = 0;
  sample_next_ = 0;
  last_bps_ = 0.0;
  last_sample_ns_ = 0;
}

void BandwidthEstimator::OnSend(std::size_t bytes, std::uint64_t now_nanos) {
  if (bytes == 0) return;
  bytes_in_flight_ += bytes;
  if (!interval_open_) {
    interval_open_ = true;
    interval_start_ns_ = now_nanos;
    interval_delivered_ = 0;
  }
  app_limited_ = false;
}

void BandwidthEstimator::OnStall(std::uint64_t now_nanos) {
  // A stall means the sender offered no useful data (or was flow controlled).
  // Drop the open interval rather than turning the idle gap into a low sample.
  app_limited_ = true;
  interval_open_ = false;
  interval_delivered_ = 0;
  interval_start_ns_ = now_nanos;
}

void BandwidthEstimator::OnAck(std::size_t bytes, std::uint64_t now_nanos) {
  if (bytes == 0) return;
  if (bytes >= bytes_in_flight_) {
    bytes_in_flight_ = 0;
  } else {
    bytes_in_flight_ -= bytes;
  }
  if (!interval_open_) {
    interval_open_ = true;
    interval_start_ns_ = now_nanos;
    interval_delivered_ = 0;
  }
  if (now_nanos < interval_start_ns_) interval_start_ns_ = now_nanos;
  interval_delivered_ += bytes;
  if (now_nanos - interval_start_ns_ >= options_.min_interval_ns) {
    CloseInterval(now_nanos);
  }
}

void BandwidthEstimator::CloseInterval(std::uint64_t now_nanos) {
  const std::uint64_t elapsed = now_nanos - interval_start_ns_;
  const std::uint64_t delivered = interval_delivered_;
  interval_open_ = false;
  interval_start_ns_ = 0;
  interval_delivered_ = 0;
  if (elapsed == 0 || delivered == 0) return;

  const double bps = ComputeBps(delivered, elapsed);
  StoredSample& slot = samples_[sample_next_];
  slot.at_ns = now_nanos;
  slot.bps = bps;
  sample_next_ = (sample_next_ + 1) % options_.window_samples;
  if (sample_count_ < options_.window_samples) ++sample_count_;
  last_bps_ = bps;
  last_sample_ns_ = now_nanos;

  BandwidthSample sample;
  sample.valid = true;
  sample.app_limited = app_limited_;
  sample.bps = bps;
  sample.delivered_bytes = delivered;
  sample.interval_ns = elapsed;
  if (callback_) callback_(sample);
}

BandwidthSample BandwidthEstimator::Estimate(std::uint64_t now_nanos) const {
  BandwidthSample result;
  double peak = 0.0;
  std::uint64_t peak_at = 0;
  for (std::size_t i = 0; i < sample_count_; ++i) {
    const StoredSample& sample = samples_[i];
    if (sample.at_ns == 0) continue;
    if (now_nanos < sample.at_ns) continue;
    if (now_nanos - sample.at_ns > options_.max_sample_age_ns) continue;
    if (sample.bps >= peak) {
      peak = sample.bps;
      peak_at = sample.at_ns;
    }
  }
  if (peak > 0.0) {
    result.valid = true;
    result.bps = peak;
    result.interval_ns = now_nanos >= peak_at ? now_nanos - peak_at : 0;
  }
  result.app_limited = app_limited_;
  result.delivered_bytes = interval_delivered_;
  return result;
}

void BandwidthEstimator::SetOnSample(std::function<void(const BandwidthSample&)> callback) {
  callback_ = std::move(callback);
}

}  // namespace uvpp

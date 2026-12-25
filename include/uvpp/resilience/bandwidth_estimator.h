// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/clock.h>
#include <uvpp/core/export.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace uvpp {

/// Result of one completed send/stall/ack delivery-rate interval.
struct BandwidthSample {
  bool valid = false;
  bool app_limited = false;
  double bps = 0.0;              ///< delivered bits per second (bits/s)
  std::uint64_t delivered_bytes = 0;
  std::uint64_t interval_ns = 0;
};

struct BandwidthEstimatorOptions {
  /// Minimum measurement interval; shorter bursts share the next interval.
  std::uint64_t min_interval_ns = 50ull * 1000 * 1000;
  /// A sample older than this is ignored by Estimate().
  std::uint64_t max_sample_age_ns = 10ull * 1000 * 1000 * 1000ull;
  /// Max-filter window (BBR style: keep the recent peak to resist ack noise).
  std::size_t window_samples = 8;
};

/// Pair-local three-stage delivery-rate estimator: send -> stall -> ack.
///
///  * `OnSend` opens an interval on the first byte and counts bytes in flight.
///  * `OnAck` retires in-flight bytes and accumulates delivered bytes; once the
///    interval is at least `min_interval_ns` old a sample is produced.
///  * `OnStall` marks the application-limited period and restarts the interval so
///    idle time (no data offered) is never mistaken for low link bandwidth.
///
/// It does not use a loop or wall clock unless the caller omits `now`; the same
/// monotonic nanosecond clock as `LinkQuality` is used by default.
class UVPP_API BandwidthEstimator {
 public:
  explicit BandwidthEstimator(BandwidthEstimatorOptions options = {});

  void Reset();

  void OnSend(std::size_t bytes, std::uint64_t now_nanos = MonotonicNanos());
  void OnStall(std::uint64_t now_nanos = MonotonicNanos());
  void OnAck(std::size_t bytes, std::uint64_t now_nanos = MonotonicNanos());

  /// Last estimate without refreshing an interval. Returns 0 when no valid
  /// sample exists within `max_sample_age_ns`.
  BandwidthSample Estimate(std::uint64_t now_nanos = MonotonicNanos()) const;

  /// Optional push hook (for wiring into a scheduler / MetricSink). Invoked
  /// synchronously from OnAck when a new sample is produced.
  void SetOnSample(std::function<void(const BandwidthSample&)> callback);

  std::uint64_t bytes_in_flight() const noexcept { return bytes_in_flight_; }
  bool app_limited() const noexcept { return app_limited_; }

 private:
  struct StoredSample {
    std::uint64_t at_ns = 0;
    double bps = 0.0;
  };

  void CloseInterval(std::uint64_t now_nanos);

  BandwidthEstimatorOptions options_;
  std::uint64_t bytes_in_flight_ = 0;
  std::uint64_t interval_start_ns_ = 0;
  std::uint64_t interval_delivered_ = 0;
  bool interval_open_ = false;
  bool app_limited_ = false;
  std::array<StoredSample, 32> samples_{};
  std::size_t sample_count_ = 0;
  std::size_t sample_next_ = 0;
  double last_bps_ = 0.0;
  std::uint64_t last_sample_ns_ = 0;
  std::function<void(const BandwidthSample&)> callback_;
};

}  // namespace uvpp

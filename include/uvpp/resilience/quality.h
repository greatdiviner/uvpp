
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

/// What a link looks like right now: RTT distribution, jitter, loss, goodput and
/// the counters a retransmitting/FEC layer keeps anyway.
///
/// This is a **pure accumulator**: no loop, no callbacks, no allocation, and every
/// method that needs the current time accepts it as a parameter (defaulting to
/// `MonotonicNanos()`). That is what makes it testable without a network and
/// callable from inside a timer callback without touching a clock twice.
///
/// Filling it:
///
///     uvpp::LinkQuality quality;
///     quality.OnPacketSent(size, now);
///     quality.ObserveSequence(seq, now);        // gap detection, RTP style
///     quality.OnPacketReceived(size, now);
///     quality.AddRttSample(rtt_nanos, now);
///     const auto snapshot = quality.Snapshot(now);
///
/// Design notes worth knowing before reading the fields:
///  * **Latency percentiles** come from a fixed ring of the last
///    `latency_window` samples (256 by default). Copying 256 `uint64` and running
///    `nth_element` three times is ~microseconds, so `Snapshot()` stays callable
///    from a metrics timer; no t-digest, no reservoir sampling, no unbounded heap.
///  * **Jitter** is the RFC 3550 formula, `J += (|D| - J) / 16`, i.e. the EWMA of
///    the absolute difference between consecutive RTT samples - the same number
///    WebRTC reports.
///  * **Goodput** is measured over a sliding window of 10 buckets of 100 ms: bytes
///    that arrived in the last second divided by the time actually covered. That
///    is "what got through recently", not a lifetime average, so a link that just
///    collapsed does not keep looking healthy for a minute.
///  * **Loss** has two sources: explicit `OnPacketLost()` (the sender knows a
///    retransmission happened) and holes in the received sequence (`ObserveSequence`).
///    `Snapshot()` reports the explicit ratio and the inferred one separately,
///    because on a reordering link they disagree and the operator needs to know.

struct LinkQualityOptions {
  std::size_t latency_window = 256;   ///< RTT samples kept for p50/p95/p99
  double jitter_alpha = 1.0 / 16;     ///< RFC 3550 uses 1/16
  std::size_t goodput_buckets = 10;   ///< ring length for the goodput window
  std::uint64_t goodput_bucket_nanos = 100ull * 1000 * 1000;  ///< 100 ms
};

using LinkQualityConfig [[deprecated("use LinkQualityOptions")]] = LinkQualityOptions;

struct LinkQualitySnapshot {
  // RTT, nanoseconds
  std::uint64_t rtt_samples = 0;
  std::uint64_t rtt_last = 0;
  std::uint64_t rtt_min = 0;
  std::uint64_t rtt_mean = 0;
  std::uint64_t rtt_p50 = 0;
  std::uint64_t rtt_p95 = 0;
  std::uint64_t rtt_p99 = 0;
  std::uint64_t rtt_max = 0;
  std::uint64_t jitter = 0;

  // packets
  std::uint64_t packets_sent = 0;
  std::uint64_t packets_received = 0;
  std::uint64_t packets_lost = 0;         ///< explicitly reported losses
  std::uint64_t packets_missing = 0;      ///< inferred from sequence holes
  std::uint64_t reordered = 0;            ///< arrival behind an already-seen sequence
  double loss_ratio = 0.0;                ///< lost / (received + lost)
  double inferred_loss_ratio = 0.0;       ///< missing / (received + missing)

  // bytes
  std::uint64_t bytes_sent = 0;
  std::uint64_t bytes_received = 0;
  double goodput_bps = 0.0;               ///< over the sliding window

  // reliability layers
  std::uint64_t retransmits = 0;
  std::uint64_t fec_recovered = 0;
  std::uint64_t fec_failed = 0;
};

class UVPP_API LinkQuality {
 public:
  explicit LinkQuality(LinkQualityOptions config = {});

  void Configure(LinkQualityOptions config);

  /// One RTT measurement (a ping/ack round trip, a QUIC RTT sample, ...).
  void AddRttSample(std::uint64_t nanos, std::uint64_t now_nanos = MonotonicNanos());

  /// Tracks the highest sequence number seen and counts holes. Reordering shows
  /// up in `reordered`, not as loss.
  void ObserveSequence(std::uint64_t sequence, std::uint64_t now_nanos = MonotonicNanos());

  void OnPacketSent(std::size_t bytes, std::uint64_t now_nanos = MonotonicNanos());
  void OnPacketReceived(std::size_t bytes, std::uint64_t now_nanos = MonotonicNanos());
  void OnPacketLost(std::uint64_t count = 1);
  void OnRetransmit(std::uint64_t count = 1);
  void OnFecRecovered(std::uint64_t count = 1);
  void OnFecFailed(std::uint64_t count = 1);

  LinkQualitySnapshot Snapshot(std::uint64_t now_nanos = MonotonicNanos()) const;

  /// Optional push hook: invoked synchronously by Snapshot() with the completed
  /// snapshot, so a sampler can forward it to a scheduler / MetricSink without
  /// polling. Empty by default (zero overhead beyond one std::function check).
  using SnapshotCallback = std::function<void(const LinkQualitySnapshot&)>;
  void SetOnSnapshot(SnapshotCallback callback);

  void Reset();

 private:
  void AdvanceWindow(std::uint64_t now_nanos) const;

  LinkQualityOptions config_;
  std::array<std::uint64_t, 256> rtts_{};  ///< config_.latency_window <= 256
  std::size_t rtt_count_ = 0;
  std::size_t rtt_next_ = 0;
  std::uint64_t rtt_sum_ = 0;
  std::uint64_t jitter_ = 0;
  std::uint64_t last_rtt_ = 0;

  mutable std::array<std::uint64_t, 64> buckets_{};  ///< bytes per slot, <= 64 slots
  mutable std::size_t bucket_next_ = 0;             ///< current slot
  mutable std::uint64_t window_start_ = 0;
  mutable bool window_started_ = false;          ///< start of the current slot
  mutable std::uint64_t window_bytes_ = 0;          ///< sum of the ring

  std::uint64_t packets_sent_ = 0;
  std::uint64_t packets_received_ = 0;
  std::uint64_t packets_lost_ = 0;
  std::uint64_t packets_missing_ = 0;
  std::uint64_t reordered_ = 0;
  std::uint64_t bytes_sent_ = 0;
  std::uint64_t bytes_received_ = 0;
  std::uint64_t retransmits_ = 0;
  std::uint64_t fec_recovered_ = 0;
  std::uint64_t fec_failed_ = 0;
  SnapshotCallback on_snapshot_;

  std::uint64_t highest_sequence_ = 0;
  bool have_sequence_ = false;
};

}  // namespace uvpp

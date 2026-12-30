
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/resilience/quality.h>

#include <cstdint>

namespace {

constexpr std::uint64_t kMs = 1000000ull;

}  // namespace

UVPP_TEST(quality, empty_snapshot_is_all_zero) {
  uvpp::LinkQuality quality;
  const auto snapshot = quality.Snapshot(0);
  CHECK_EQ(snapshot.rtt_samples, 0u);
  CHECK_EQ(snapshot.rtt_mean, 0u);
  CHECK_EQ(snapshot.rtt_p99, 0u);
  CHECK_EQ(snapshot.loss_ratio, 0.0);
  CHECK_EQ(snapshot.goodput_bps, 0.0);
}

UVPP_TEST(quality, rtt_percentiles_and_mean) {
  uvpp::LinkQuality quality;
  for (const std::uint64_t rtt : {10 * kMs, 20 * kMs, 30 * kMs, 40 * kMs}) {
    quality.AddRttSample(rtt);
  }
  const auto snapshot = quality.Snapshot();
  CHECK_EQ(snapshot.rtt_samples, 4u);
  CHECK_EQ(snapshot.rtt_min, 10 * kMs);
  CHECK_EQ(snapshot.rtt_max, 40 * kMs);
  CHECK_EQ(snapshot.rtt_last, 40 * kMs);
  CHECK_EQ(snapshot.rtt_mean, 25 * kMs);
  // Nearest-rank: p50 of 4 samples is the 2nd, p95/p99 clamp to the 4th.
  CHECK_EQ(snapshot.rtt_p50, 20 * kMs);
  CHECK_EQ(snapshot.rtt_p95, 40 * kMs);
  CHECK_EQ(snapshot.rtt_p99, 40 * kMs);
}

UVPP_TEST(quality, rtt_ring_keeps_the_latest_window) {
  uvpp::LinkQualityOptions config;
  config.latency_window = 4;
  uvpp::LinkQuality quality(config);

  for (const std::uint64_t rtt : {1 * kMs, 2 * kMs, 3 * kMs, 4 * kMs, 500 * kMs}) {
    quality.AddRttSample(rtt);
  }
  const auto snapshot = quality.Snapshot();
  CHECK_EQ(snapshot.rtt_samples, 4u);
  CHECK_EQ(snapshot.rtt_max, 500 * kMs);   // the outlier is in ...
  CHECK_EQ(snapshot.rtt_min, 2 * kMs);     // ... and 1 ms has been evicted
  CHECK_EQ(snapshot.rtt_mean, (2 + 3 + 4 + 500) * kMs / 4);
}

UVPP_TEST(quality, jitter_follows_rfc3550) {
  uvpp::LinkQuality quality;
  quality.AddRttSample(10 * kMs);            // first sample: no difference yet
  auto snapshot = quality.Snapshot();
  CHECK_EQ(snapshot.jitter, 0u);

  quality.AddRttSample(20 * kMs);            // |D| = 10 ms, J = 10/16 ms
  snapshot = quality.Snapshot();
  CHECK_EQ(snapshot.jitter, 625000u);

  quality.AddRttSample(20 * kMs);            // |D| = 0, J shrinks by 1/16
  snapshot = quality.Snapshot();
  CHECK(snapshot.jitter < 625000u);

  // A wild swing grows it again, but never in one step: that is the point of the
  // EWMA - one bad sample must not relabel the link.
  quality.AddRttSample(1000 * kMs);
  snapshot = quality.Snapshot();
  CHECK(snapshot.jitter > 625000u);
  CHECK(snapshot.jitter < 1000 * kMs / 2);
}

UVPP_TEST(quality, sequence_holes_are_loss_reordering_is_not) {
  uvpp::LinkQuality quality;
  quality.ObserveSequence(1);
  quality.ObserveSequence(2);
  quality.ObserveSequence(4);   // 3 is missing
  quality.ObserveSequence(3);   // arrives late
  quality.ObserveSequence(5);

  auto snapshot = quality.Snapshot();
  CHECK_EQ(snapshot.packets_missing, 1u);
  CHECK_EQ(snapshot.reordered, 1u);
  // The late arrival does not un-count the hole: the counter is monotone, the
  // ratio is what an operator looks at.
  quality.OnPacketReceived(100, 0);
  quality.OnPacketReceived(100, kMs);
  snapshot = quality.Snapshot(kMs);
  CHECK_EQ(snapshot.packets_received, 2u);
  CHECK(snapshot.inferred_loss_ratio > 0.0);
  CHECK(snapshot.inferred_loss_ratio < 1.0);
}

UVPP_TEST(quality, explicit_loss_ratio) {
  uvpp::LinkQuality quality;
  for (int i = 0; i < 9; ++i) {
    quality.OnPacketReceived(1000, static_cast<std::uint64_t>(i) * kMs);
  }
  quality.OnPacketLost();
  const auto snapshot = quality.Snapshot(10 * kMs);
  CHECK_EQ(snapshot.packets_lost, 1u);
  CHECK_EQ(snapshot.loss_ratio, 0.1);  // 1 / (9 received + 1 lost)
}

UVPP_TEST(quality, goodput_measures_the_last_window_only) {
  uvpp::LinkQuality quality;  // 10 buckets of 100 ms => a 1 s window
  // 1000 bytes every 100 ms for one second.
  for (std::uint64_t i = 0; i <= 10; ++i) {
    quality.OnPacketReceived(1000, i * 100 * kMs);
  }
  auto snapshot = quality.Snapshot(1000 * kMs);
  // 1000 B per 100 ms is 10 000 B/s; the window is exactly one second.
  CHECK_GE(snapshot.goodput_bps, 80000.0 * 0.99);
  CHECK(snapshot.goodput_bps <= 80000.0 * 1.01);

  // Silence for two seconds: the ring empties out, the rate goes to zero.
  snapshot = quality.Snapshot(3000 * kMs);
  CHECK_EQ(snapshot.goodput_bps, 0.0);
}

UVPP_TEST(quality, reliability_counters_and_reset) {
  uvpp::LinkQuality quality;
  quality.OnPacketSent(1200, 0);
  quality.OnRetransmit();
  quality.OnRetransmit(2);
  quality.OnFecRecovered(3);
  quality.OnFecFailed();

  auto snapshot = quality.Snapshot(0);
  CHECK_EQ(snapshot.packets_sent, 1u);
  CHECK_EQ(snapshot.bytes_sent, 1200u);
  CHECK_EQ(snapshot.retransmits, 3u);
  CHECK_EQ(snapshot.fec_recovered, 3u);
  CHECK_EQ(snapshot.fec_failed, 1u);

  quality.Reset();
  snapshot = quality.Snapshot(0);
  CHECK_EQ(snapshot.packets_sent, 0u);
  CHECK_EQ(snapshot.retransmits, 0u);
  CHECK_EQ(snapshot.rtt_samples, 0u);
}

UVPP_TEST(quality, config_is_clamped_and_bad_values_are_survived) {
  uvpp::LinkQualityOptions config;
  config.latency_window = 100000;      // above the static cap
  config.goodput_buckets = 0;          // meaningless
  config.jitter_alpha = -1.0;          // meaningless
  config.goodput_bucket_nanos = 0;     // meaningless
  uvpp::LinkQuality quality(config);

  quality.AddRttSample(5 * kMs);
  quality.OnPacketReceived(10, 0);
  const auto snapshot = quality.Snapshot(kMs);
  CHECK_EQ(snapshot.rtt_samples, 1u);
  CHECK_EQ(snapshot.rtt_p50, 5 * kMs);
  CHECK(snapshot.goodput_bps > 0.0);
}

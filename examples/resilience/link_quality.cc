// Observability and shaping for a media/link path: RTT percentiles + jitter,
// loss inferred from sequence numbers, goodput over a sliding second, FEC
// recovery counters, and a token bucket to keep a hint of headroom free.
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <cstdio>
#include <string>

#include <uvpp/core/clock.h>
#include <uvpp/resilience/quality.h>
#include <uvpp/resilience/rate_limit.h>
#include <uvpp/core/util.h>

namespace {

constexpr std::uint64_t kMs = 1000000ull;

// A convincing little simulation: a 60 Hz "media" tick over 2 s, RTT drifting
// between 18 and 45 ms, every 20th packet lost, one FEC block failing per 100.
struct SimulatedLink {
  uvpp::LinkQuality quality;
  std::uint64_t sequence = 0;
};

void RunTick(SimulatedLink& link, std::uint64_t now_nanos, std::uint32_t tick) {
  const std::uint64_t rtt = (18 + (tick * 7) % 28) * kMs;
  link.quality.AddRttSample(rtt, now_nanos);

  constexpr std::size_t kPayload = 1100;
  ++link.sequence;
  link.quality.OnPacketSent(kPayload, now_nanos);
  if (link.sequence % 20 == 0) {
    link.quality.OnPacketLost();
    link.quality.OnRetransmit();
    link.quality.OnFecRecovered(2);
    if (link.sequence % 100 == 0) {
      link.quality.OnFecFailed();
    }
    // Nothing arrives, so the receiver's next observation (one tick later) jumps
    // over this number: that hole is what `packets_missing` counts.
    return;
  }
  link.quality.ObserveSequence(link.sequence, now_nanos);
  link.quality.OnPacketReceived(kPayload, now_nanos);
}

}  // namespace

int main() {
  uvpp::LinkQualityOptions config;
  config.latency_window = 128;         // 2 s at 60 Hz, plenty for p99
  config.goodput_bucket_nanos = 100 * kMs;

  SimulatedLink link;
  link.quality.Configure(config);

  // 1 MiB/s of payload plus the 5% we keep as shaping headroom.
  uvpp::TokenBucket shaper(1050.0 * 1024.0, 64.0 * 1024.0,
                           uvpp::MonotonicNanos());
  std::uint64_t dropped = 0;

  const std::uint64_t start = uvpp::MonotonicNanos();
  const std::uint64_t tick_nanos = 1000 * kMs / 60;
  std::uint32_t tick = 0;
  while (true) {
    const std::uint64_t now = start + static_cast<std::uint64_t>(tick) * tick_nanos;
    if (now - start >= 2000 * kMs) {
      break;
    }
    RunTick(link, now, tick);
    if (!shaper.TryTake(1100.0, now)) {
      ++dropped;
    }
    ++tick;
  }

  const std::uint64_t now = start + 2000 * kMs;
  const auto snapshot = link.quality.Snapshot(now);
  std::printf("samples   %zu  (window %zu)\n", snapshot.rtt_samples, config.latency_window);
  std::printf("rtt       min %llu  mean %llu  p50 %llu  p95 %llu  p99 %llu  max %llu  (ns)\n",
              static_cast<unsigned long long>(snapshot.rtt_min),
              static_cast<unsigned long long>(snapshot.rtt_mean),
              static_cast<unsigned long long>(snapshot.rtt_p50),
              static_cast<unsigned long long>(snapshot.rtt_p95),
              static_cast<unsigned long long>(snapshot.rtt_p99),
              static_cast<unsigned long long>(snapshot.rtt_max));
  std::printf("jitter    %.3f ms (RFC 3550 EWMA)\n", static_cast<double>(snapshot.jitter) / 1e6);
  std::printf("packets   sent %llu  received %llu  lost %llu  missing %llu  reordered %llu\n",
              static_cast<unsigned long long>(snapshot.packets_sent),
              static_cast<unsigned long long>(snapshot.packets_received),
              static_cast<unsigned long long>(snapshot.packets_lost),
              static_cast<unsigned long long>(snapshot.packets_missing),
              static_cast<unsigned long long>(snapshot.reordered));
  std::printf("loss      explicit %.3f  inferred %.3f\n", snapshot.loss_ratio,
              snapshot.inferred_loss_ratio);
  std::printf("goodput   %.1f KiB/s\n", snapshot.goodput_bps / 8.0 / 1024.0);
  std::printf("recovery  retransmits %llu  fec recovered %llu  fec failed %llu\n",
              static_cast<unsigned long long>(snapshot.retransmits),
              static_cast<unsigned long long>(snapshot.fec_recovered),
              static_cast<unsigned long long>(snapshot.fec_failed));
  std::printf("shaper    dropped %llu of %u ticks, %.0f tokens left\n",
              static_cast<unsigned long long>(dropped), tick, shaper.Available(now));

  // The toolset around the same numbers: a hex+base64 dump of a header and the
  // two checksums a receiver can verify without a crypto dependency.
  const std::string header("\x00\x01UVPP", 6);
  std::string encoded;
  uvpp::Base64Encode(&encoded, std::span<const std::uint8_t>(
                                   reinterpret_cast<const std::uint8_t*>(header.data()), header.size()));
  std::printf("header    %s  crc32 %08x  crc64 %016llx\n", encoded.c_str(),
              uvpp::Crc32(std::span<const std::uint8_t>(
                              reinterpret_cast<const std::uint8_t*>(header.data()), header.size())),
              static_cast<unsigned long long>(uvpp::Crc64(std::span<const std::uint8_t>(
                  reinterpret_cast<const std::uint8_t*>(header.data()), header.size()))));

  std::string timestamp;
  uvpp::FormatRfc3339(uvpp::UnixMillis(), &timestamp);
  uvpp::Stopwatch watch;
  const std::uint64_t nanos = watch.ElapsedNanos();
  std::printf("clock     %s  (stopwatch read took %llu ns)\n", timestamp.c_str(),
              static_cast<unsigned long long>(nanos));
  return 0;
}


// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/resilience/quality.h>

#include <algorithm>
#include <vector>

namespace uvpp {
namespace {

constexpr std::size_t kMaxWindow = 256;
constexpr std::size_t kMaxBuckets = 64;

std::uint64_t Percentile(const std::vector<std::uint64_t>& sorted, double fraction) {
  if (sorted.empty()) {
    return 0;
  }
  // Nearest-rank: ceil(fraction * n), clamped into [1, n].
  auto rank = static_cast<std::size_t>(static_cast<double>(sorted.size()) * fraction + 0.999999);
  if (rank < 1) {
    rank = 1;
  }
  if (rank > sorted.size()) {
    rank = sorted.size();
  }
  return sorted[rank - 1];
}

}  // namespace

LinkQuality::LinkQuality(LinkQualityOptions config) { Configure(config); }

void LinkQuality::Configure(LinkQualityOptions config) {
  if (config.latency_window == 0 || config.latency_window > kMaxWindow) {
    config.latency_window = kMaxWindow;
  }
  if (config.goodput_buckets == 0 || config.goodput_buckets > kMaxBuckets) {
    config.goodput_buckets = kMaxBuckets;
  }
  if (config.goodput_bucket_nanos == 0) {
    config.goodput_bucket_nanos = 100ull * 1000 * 1000;
  }
  if (!(config.jitter_alpha > 0.0) || config.jitter_alpha > 1.0) {
    config.jitter_alpha = 1.0 / 16;
  }
  config_ = config;
  Reset();
}

void LinkQuality::SetOnSnapshot(SnapshotCallback callback) {
  on_snapshot_ = std::move(callback);
}

void LinkQuality::Reset() {
  rtts_.fill(0);
  rtt_count_ = 0;
  rtt_next_ = 0;
  rtt_sum_ = 0;
  jitter_ = 0;
  last_rtt_ = 0;

  buckets_.fill(0);
  bucket_next_ = 0;
  window_start_ = 0;
  window_started_ = false;
  window_bytes_ = 0;

  packets_sent_ = 0;
  packets_received_ = 0;
  packets_lost_ = 0;
  packets_missing_ = 0;
  reordered_ = 0;
  bytes_sent_ = 0;
  bytes_received_ = 0;
  retransmits_ = 0;
  fec_recovered_ = 0;
  fec_failed_ = 0;

  highest_sequence_ = 0;
  have_sequence_ = false;
}

void LinkQuality::AddRttSample(std::uint64_t nanos, std::uint64_t /*now_nanos*/) {
  if (last_rtt_ != 0) {
    const std::uint64_t difference = nanos > last_rtt_ ? nanos - last_rtt_ : last_rtt_ - nanos;
    // RFC 3550: J += (|D| - J) / 16, with the alpha configurable.
    jitter_ = static_cast<std::uint64_t>(
        static_cast<double>(jitter_) + config_.jitter_alpha * (static_cast<double>(difference) -
                                                              static_cast<double>(jitter_)));
  }
  last_rtt_ = nanos;

  if (rtt_count_ == config_.latency_window) {
    rtt_sum_ -= rtts_[rtt_next_];
  } else {
    ++rtt_count_;
  }
  rtts_[rtt_next_] = nanos;
  rtt_sum_ += nanos;
  rtt_next_ = (rtt_next_ + 1) % config_.latency_window;
}

void LinkQuality::ObserveSequence(std::uint64_t sequence, std::uint64_t /*now_nanos*/) {
  if (!have_sequence_) {
    have_sequence_ = true;
    highest_sequence_ = sequence;
    return;
  }
  if (sequence > highest_sequence_) {
    // Every number strictly between the old high water mark and |sequence| is a
    // hole. A jump of thousands is a restart or a spoofed packet, not loss, so it
    // is capped at the window size to keep the counter meaningful.
    const std::uint64_t gap = sequence - highest_sequence_ - 1;
    packets_missing_ += gap > 1024 ? 1024 : gap;
    highest_sequence_ = sequence;
    return;
  }
  ++reordered_;
}

void LinkQuality::AdvanceWindow(std::uint64_t now_nanos) const {
  // A dedicated flag, not `window_start_ == 0`: zero is a perfectly legal
  // timestamp (tests drive everything with explicit times), so the sentinel
  // must be separate from the value.
  if (!window_started_) {
    window_started_ = true;
    window_start_ = now_nanos;
    window_bytes_ = 0;
    buckets_.fill(0);
    bucket_next_ = 0;
    return;
  }
  if (now_nanos < window_start_) {  // clock went backwards: start a fresh window
    window_start_ = now_nanos;
    window_bytes_ = 0;
    buckets_.fill(0);
    bucket_next_ = 0;
    return;
  }
  const std::uint64_t steps = (now_nanos - window_start_) / config_.goodput_bucket_nanos;
  if (steps == 0) {
    return;
  }
  if (steps >= config_.goodput_buckets) {
    // Everything in the ring is older than the window: drop it wholesale.
    buckets_.fill(0);
    window_bytes_ = 0;
    bucket_next_ = 0;
    window_start_ = now_nanos;
    return;
  }
  // |bucket_next_| is the slot the *current* interval writes into, not the
  // oldest one: the whole point of the ring is that the slot a lap ahead is
  // stale, so clear the slots we are about to move into and leave the live one
  // (which holds up to a bucket worth of just-measured traffic) untouched.
  for (std::uint64_t step = 1; step <= steps; ++step) {
    const std::size_t slot =
        static_cast<std::size_t>((bucket_next_ + step) % config_.goodput_buckets);
    window_bytes_ -= buckets_[slot];
    buckets_[slot] = 0;
  }
  bucket_next_ = (bucket_next_ + steps) % config_.goodput_buckets;
  window_start_ += steps * config_.goodput_bucket_nanos;
}

void LinkQuality::OnPacketSent(std::size_t bytes, std::uint64_t /*now_nanos*/) {
  ++packets_sent_;
  bytes_sent_ += bytes;
}

void LinkQuality::OnPacketReceived(std::size_t bytes, std::uint64_t now_nanos) {
  ++packets_received_;
  bytes_received_ += bytes;

  AdvanceWindow(now_nanos);
  buckets_[bucket_next_] += bytes;
  window_bytes_ += bytes;
}

void LinkQuality::OnPacketLost(std::uint64_t count) { packets_lost_ += count; }

void LinkQuality::OnRetransmit(std::uint64_t count) { retransmits_ += count; }

void LinkQuality::OnFecRecovered(std::uint64_t count) { fec_recovered_ += count; }

void LinkQuality::OnFecFailed(std::uint64_t count) { fec_failed_ += count; }

LinkQualitySnapshot LinkQuality::Snapshot(std::uint64_t now_nanos) const {
  LinkQualitySnapshot snapshot;
  snapshot.rtt_samples = rtt_count_;
  snapshot.rtt_last = last_rtt_;
  snapshot.jitter = jitter_;

  if (rtt_count_ > 0) {
    snapshot.rtt_mean = rtt_sum_ / rtt_count_;
    std::vector<std::uint64_t> sorted(rtts_.begin(), rtts_.begin() + static_cast<std::ptrdiff_t>(rtt_count_));
    std::sort(sorted.begin(), sorted.end());
    snapshot.rtt_min = sorted.front();
    snapshot.rtt_max = sorted.back();
    snapshot.rtt_p50 = Percentile(sorted, 0.50);
    snapshot.rtt_p95 = Percentile(sorted, 0.95);
    snapshot.rtt_p99 = Percentile(sorted, 0.99);
  }

  snapshot.packets_sent = packets_sent_;
  snapshot.packets_received = packets_received_;
  snapshot.packets_lost = packets_lost_;
  snapshot.packets_missing = packets_missing_;
  snapshot.reordered = reordered_;
  const std::uint64_t reliable_total = packets_received_ + packets_lost_;
  if (reliable_total > 0) {
    snapshot.loss_ratio = static_cast<double>(packets_lost_) / static_cast<double>(reliable_total);
  }
  const std::uint64_t inferred_total = packets_received_ + packets_missing_;
  if (inferred_total > 0) {
    snapshot.inferred_loss_ratio = static_cast<double>(packets_missing_) / static_cast<double>(inferred_total);
  }

  snapshot.bytes_sent = bytes_sent_;
  snapshot.bytes_received = bytes_received_;

  AdvanceWindow(now_nanos);
  // The ring holds exactly the last window of traffic, so the rate is simply
  // "bits currently in the ring / window length" - no ramp-up fudge factor.
  const double window_seconds =
      static_cast<double>(config_.goodput_buckets * config_.goodput_bucket_nanos) / 1e9;
  if (window_seconds > 0.0) {
    snapshot.goodput_bps = static_cast<double>(window_bytes_) * 8.0 / window_seconds;
  }

  snapshot.retransmits = retransmits_;
  snapshot.fec_recovered = fec_recovered_;
  snapshot.fec_failed = fec_failed_;
  if (on_snapshot_) on_snapshot_(snapshot);
  return snapshot;
}

}  // namespace uvpp

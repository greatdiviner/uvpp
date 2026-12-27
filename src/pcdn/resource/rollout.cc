// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/resource/rollout.h>

#include <cstdint>

namespace uvpp {
namespace pcdn {
namespace resource {
namespace {

std::uint32_t Fnv1a32(std::string_view text) noexcept {
  std::uint32_t hash = 2166136261u;
  for (char c : text) {
    hash ^= static_cast<std::uint8_t>(c);
    hash *= 16777619u;
  }
  return hash;
}

ReleaseTrack Pick(std::uint32_t bucket, std::uint32_t per_10000) noexcept {
  if (per_10000 == 0) return ReleaseTrack::kStable;
  if (per_10000 >= 10000) return ReleaseTrack::kCanary;
  return bucket < per_10000 ? ReleaseTrack::kCanary : ReleaseTrack::kStable;
}

}  // namespace

std::uint32_t HashBucket10000(std::string_view text) noexcept {
  return Fnv1a32(text) % 10000u;
}

std::uint32_t DigestBucket10000(const Digest& file_id_sha256) noexcept {
  std::string_view view(reinterpret_cast<const char*>(file_id_sha256.data()),
                        file_id_sha256.size());
  return HashBucket10000(view);
}

ReleaseTrack SelectResourceTrack(const Digest& file_id_sha256,
                                 const GrayOptions& options) noexcept {
  return Pick(DigestBucket10000(file_id_sha256), options.canary_per_10000);
}

ReleaseTrack SelectNodeTrack(std::string_view node_id, const GrayOptions& options) noexcept {
  return Pick(HashBucket10000(node_id), options.node_canary_per_10000);
}

GrayCircuitBreaker::GrayCircuitBreaker(CircuitThresholds thresholds) : thresholds_(thresholds) {}

bool GrayCircuitBreaker::Observe(bool ok, std::uint64_t now_ms) {
  if (tripped_) return true;
  if (!has_window_ || now_ms < window_start_ms_ ||
      now_ms - window_start_ms_ >= thresholds_.window_ms) {
    has_window_ = true;
    window_start_ms_ = now_ms;
    samples_ = 0;
    errors_ = 0;
  }
  ++samples_;
  if (!ok) ++errors_;
  if (samples_ >= thresholds_.min_samples && thresholds_.min_samples > 0) {
    const double rate = static_cast<double>(errors_) / static_cast<double>(samples_);
    if (rate > thresholds_.max_error_rate) tripped_ = true;
  }
  return tripped_;
}

bool GrayCircuitBreaker::Tripped() const noexcept { return tripped_; }
std::uint32_t GrayCircuitBreaker::Samples() const noexcept { return samples_; }
std::uint32_t GrayCircuitBreaker::Errors() const noexcept { return errors_; }

void GrayCircuitBreaker::Reset() {
  tripped_ = false;
  has_window_ = false;
  window_start_ms_ = 0;
  samples_ = 0;
  errors_ = 0;
}

}  // namespace resource
}  // namespace pcdn
}  // namespace uvpp
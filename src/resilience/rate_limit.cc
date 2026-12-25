
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/resilience/rate_limit.h>

#include <cmath>
#include <limits>

namespace uvpp {

TokenBucket::TokenBucket(double rate_per_second, double burst, std::uint64_t now_nanos) {
  Configure(rate_per_second, burst, now_nanos);
  tokens_ = burst_;
}

void TokenBucket::Configure(double rate_per_second, double burst, std::uint64_t now_nanos) {
  rate_ = rate_per_second > 0.0 ? rate_per_second : 0.0;
  burst_ = burst > 0.0 ? burst : 0.0;
  if (tokens_ > burst_) {
    tokens_ = burst_;
  }
  if (tokens_ < 0.0) {
    tokens_ = 0.0;
  }
  last_refill_ = now_nanos;
}

void TokenBucket::Refill(std::uint64_t now_nanos) {
  if (now_nanos <= last_refill_) {
    return;  // same tick, or the monotonic clock was somehow earlier: no credit
  }
  const std::uint64_t elapsed = now_nanos - last_refill_;
  last_refill_ = now_nanos;
  if (rate_ <= 0.0) {
    return;
  }
  tokens_ += rate_ * (static_cast<double>(elapsed) / 1e9);
  if (tokens_ > burst_) {
    tokens_ = burst_;
  }
}

bool TokenBucket::TryTake(double tokens, std::uint64_t now_nanos) {
  if (!(tokens > 0.0)) {
    return true;  // asking for nothing always succeeds
  }
  Refill(now_nanos);
  if (tokens_ + 1e-9 < tokens) {
    return false;
  }
  tokens_ -= tokens;
  return true;
}

void TokenBucket::Deposit(double tokens, std::uint64_t now_nanos) {
  if (!(tokens > 0.0)) {
    return;
  }
  Refill(now_nanos);
  tokens_ += tokens;
  if (tokens_ > burst_) {
    tokens_ = burst_;
  }
}

double TokenBucket::Available(std::uint64_t now_nanos) {
  Refill(now_nanos);
  return tokens_;
}

std::uint64_t TokenBucket::NanosUntil(double tokens, std::uint64_t now_nanos) {
  if (!(tokens > 0.0)) {
    return 0;
  }
  Refill(now_nanos);
  if (tokens_ + 1e-9 >= tokens) {
    return 0;
  }
  if (rate_ <= 0.0 || tokens > burst_) {
    return std::numeric_limits<std::uint64_t>::max();  // never
  }
  const double missing = tokens - tokens_;
  const double seconds = missing / rate_;
  const double nanos = seconds * 1e9;
  if (!(nanos > 0.0)) {
    return 0;
  }
  // Round up so a caller never wakes a hair too early, but subtract a
  // sub-femtosecond epsilon first so an exact value (100 tokens at 1000/s is
  // exactly 100 ms in floating point) does not become 100 ms + 1 ns.
  return static_cast<std::uint64_t>(std::ceil(nanos - 1e-6));
}

}  // namespace uvpp

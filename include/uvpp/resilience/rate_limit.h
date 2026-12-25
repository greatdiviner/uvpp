
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/clock.h>
#include <uvpp/core/export.h>

#include <cstdint>

namespace uvpp {

/// A token bucket: "how many bytes may I send right now, and if none, how long
/// until I may".
///
///     uvpp::TokenBucket bucket(/*rate=*/2.0 * 1024 * 1024, /*burst=*/256 * 1024);
///     if (bucket.TryTake(chunk.size())) { Send(chunk); }
///     else { co_await SleepFor(NanosToMillis(bucket.NanosUntil(chunk.size()))); }
///
/// The three properties that matter for a shaper on a network path:
///
///  * **Monotonic time only.** Refills use `MonotonicNanos()`, so an NTP step or a
///    DST change cannot hand out a free burst (or freeze the bucket for an hour).
///  * **Explicit time injection.** Every method takes the current time as an
///    argument (defaulted). Tests drive a fake clock; a caller that shapes N
///    streams at once reads the clock once and passes the same value to all of
///    them, which keeps their budgets consistent within a tick.
///  * **No allocation, no loop.** It is a value type: copyable, thread-confined.
///
/// `rate` is in tokens per second and `burst` is the bucket depth (the largest
/// instantaneous overshoot). For byte shaping, one token = one byte.
class UVPP_API TokenBucket {
 public:
  /// Starts full, so the first `burst` tokens are immediately available.
  TokenBucket(double rate_per_second, double burst, std::uint64_t now_nanos = MonotonicNanos());

  /// Changes the rate/capacity. Tokens already available are kept but clamped to
  /// the new capacity - raising the rate does not hand out a retroactive burst.
  void Configure(double rate_per_second, double burst, std::uint64_t now_nanos = MonotonicNanos());

  /// Takes |tokens| if the bucket has them. Never blocks, never partially fills.
  bool TryTake(double tokens, std::uint64_t now_nanos = MonotonicNanos());

  /// Puts |tokens| back (capped at the capacity). The mirror of `TryTake`: a caller
  /// that reserved bandwidth and then found out it does not need it - a cancelled
  /// write, a shard that turned out to be a duplicate - must return it, or a burst
  /// of cancellations silently becomes a rate cut.
  void Deposit(double tokens, std::uint64_t now_nanos = MonotonicNanos());

  /// Tokens available right now (refilled, capped at the capacity).
  double Available(std::uint64_t now_nanos = MonotonicNanos());

  /// Nanoseconds until |tokens| would be available; 0 if they are available now.
  /// Returns `UINT64_MAX` when they never will be (tokens above the capacity, or
  /// a non-positive rate) - the caller must treat that as "refuse", not as "wait
  /// forever".
  std::uint64_t NanosUntil(double tokens, std::uint64_t now_nanos = MonotonicNanos());

  double rate_per_second() const { return rate_; }
  double burst() const { return burst_; }

 private:
  void Refill(std::uint64_t now_nanos);

  double rate_ = 0.0;
  double burst_ = 0.0;
  double tokens_ = 0.0;
  std::uint64_t last_refill_ = 0;
};

}  // namespace uvpp

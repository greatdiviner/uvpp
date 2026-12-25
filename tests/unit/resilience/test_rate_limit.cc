
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/resilience/rate_limit.h>

#include <cstdint>
#include <limits>

namespace {

constexpr std::uint64_t kMs = 1000000ull;

}  // namespace

UVPP_TEST(rate_limit, starts_full_and_drains) {
  uvpp::TokenBucket bucket(1000.0, 1000.0, 0);
  CHECK_EQ(bucket.Available(0), 1000.0);
  CHECK_TRUE(bucket.TryTake(600.0, 0));
  CHECK_FALSE(bucket.TryTake(600.0, 0));   // 400 left, no time has passed
  CHECK_TRUE(bucket.TryTake(400.0, 0));
  CHECK_EQ(bucket.Available(0), 0.0);
}

UVPP_TEST(rate_limit, refills_at_the_configured_rate_and_caps_at_burst) {
  uvpp::TokenBucket bucket(1000.0, 1000.0, 0);
  CHECK_TRUE(bucket.TryTake(1000.0, 0));

  CHECK_TRUE(bucket.TryTake(300.0, 300 * kMs));    // exactly 300 tokens accrued
  CHECK_FALSE(bucket.TryTake(1.0, 300 * kMs));

  // Ten seconds of silence: the bucket is capped at burst, not 10 000 tokens.
  CHECK_EQ(bucket.Available(10ull * 1000 * kMs), 1000.0);
}

UVPP_TEST(rate_limit, nanos_until_is_the_wait_for_the_missing_tokens) {
  uvpp::TokenBucket bucket(1000.0, 1000.0, 0);   // 1 token per millisecond
  CHECK_TRUE(bucket.TryTake(1000.0, 0));

  CHECK_EQ(bucket.NanosUntil(0.0, 0), 0u);
  CHECK_EQ(bucket.NanosUntil(100.0, 0), 100 * kMs);

  // Ask again with 40 ms elapsed: only 60 ms are left.
  CHECK_EQ(bucket.NanosUntil(100.0, 40 * kMs), 60 * kMs);

  // After taking, the wait recomputes from what is actually there.
  CHECK_TRUE(bucket.TryTake(30.0, 40 * kMs));
  CHECK_EQ(bucket.NanosUntil(100.0, 40 * kMs), 90 * kMs);
}

UVPP_TEST(rate_limit, impossible_requests_report_uint64_max) {
  uvpp::TokenBucket bucket(1000.0, 100.0, 0);
  CHECK_EQ(bucket.NanosUntil(1000.0, 0), std::numeric_limits<std::uint64_t>::max());  // above burst

  CHECK_TRUE(bucket.TryTake(100.0, 0));
  bucket.Configure(0.0, 100.0, 0);
  CHECK_EQ(bucket.NanosUntil(10.0, 0), std::numeric_limits<std::uint64_t>::max());    // no rate
  CHECK_FALSE(bucket.TryTake(10.0, 1000 * kMs));
}

UVPP_TEST(rate_limit, configure_keeps_the_budget_but_clamps_it) {
  uvpp::TokenBucket bucket(1000.0, 1000.0, 0);
  CHECK_EQ(bucket.Available(0), 1000.0);

  // Shrinking the burst clamps what is already there: raising a rate back up
  // must not hand out a retroactive burst.
  bucket.Configure(2000.0, 100.0, 0);
  CHECK_EQ(bucket.Available(0), 100.0);
  CHECK_EQ(bucket.rate_per_second(), 2000.0);
  CHECK_EQ(bucket.burst(), 100.0);

  CHECK_TRUE(bucket.TryTake(100.0, 0));
  CHECK_EQ(bucket.NanosUntil(100.0, 0), 50 * kMs);   // 2000/s => 0.5 ms per token
}

UVPP_TEST(rate_limit, time_going_backwards_grants_nothing) {
  uvpp::TokenBucket bucket(1000.0, 1000.0, 1000 * kMs);
  CHECK_TRUE(bucket.TryTake(1000.0, 1000 * kMs));
  // A caller that passes an earlier timestamp (two shapers fed from one read that
  // raced) must not mint tokens.
  CHECK_EQ(bucket.Available(0), 0.0);
  CHECK_FALSE(bucket.TryTake(1.0, 0));
  CHECK_TRUE(bucket.TryTake(1.0, 1001 * kMs));
}

UVPP_TEST(rate_limit, zero_token_requests_always_succeed) {
  uvpp::TokenBucket bucket(0.0, 0.0, 0);
  CHECK_TRUE(bucket.TryTake(0.0, 0));
  CHECK_TRUE(bucket.TryTake(-5.0, 0));
  CHECK_EQ(bucket.Available(0), 0.0);
}


// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/core/clock.h>

#include <uv.h>

#include <chrono>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;

}  // namespace

UVPP_TEST(clock, monotonic_moves_forward_and_matches_a_stopwatch) {
  const std::uint64_t first = uvpp::MonotonicNanos();
  std::this_thread::sleep_for(5ms);
  const std::uint64_t second = uvpp::MonotonicNanos();
  CHECK(second > first);
  CHECK_GE(second - first, uvpp::NanosFromMillis(4));

  uvpp::Stopwatch watch;
  std::this_thread::sleep_for(5ms);
  const std::uint64_t elapsed = watch.ElapsedNanos();
  CHECK_GE(elapsed, uvpp::NanosFromMillis(4));
  CHECK_GE(watch.ElapsedMicros(), 4000u);
  // Restart() returns the interval that ended and starts a new one.
  const std::uint64_t again = watch.Restart();
  CHECK_GE(again, elapsed - 1);          // the interval that just ended
  CHECK(watch.ElapsedNanos() < again);   // ... and the watch started over
}

UVPP_TEST(clock, wall_clock_is_plausible) {
  const std::int64_t millis = uvpp::UnixMillis();
  // 2020-01-01 .. 2100-01-01, i.e. the tests fail loudly on a broken clock.
  CHECK_GE(millis, std::int64_t{1577836800000});
  CHECK(millis < std::int64_t{4102444800000});
  CHECK_EQ(uvpp::UnixSeconds(), millis / 1000);
}

UVPP_TEST(clock, rfc3339_format_known_instants) {
  std::string text;

  CHECK_EQ(uvpp::FormatRfc3339(0, &text), 0);
  CHECK_EQ(text, std::string("1970-01-01T00:00:00.000Z"));

  CHECK_EQ(uvpp::FormatRfc3339(1797915600123, &text), 0);
  CHECK_EQ(text, std::string("2026-12-22T05:00:00.123Z"));  // 13:00 in UTC+8

  CHECK_EQ(uvpp::FormatRfc3339(-1, &text), 0);
  CHECK_EQ(text, std::string("1969-12-31T23:59:59.999Z"));

  // Leap day, and the end of a 400-year cycle.
  CHECK_EQ(uvpp::FormatRfc3339(1709164800000, &text), 0);
  CHECK_EQ(text, std::string("2024-02-29T00:00:00.000Z"));

  CHECK_EQ(uvpp::FormatRfc3339(253402300799999, &text), 0);
  CHECK_EQ(text, std::string("9999-12-31T23:59:59.999Z"));
  CHECK_EQ(uvpp::FormatRfc3339(253402300800000, &text), UV_EINVAL);  // year 10000
  CHECK_EQ(uvpp::FormatRfc3339(0, nullptr), UV_EINVAL);
}

UVPP_TEST(clock, rfc3339_parse_round_trips) {
  const std::int64_t instants[] = {0, 1000, 1797915600123, -1, -86400000, 1709164800000};
  for (const std::int64_t instant : instants) {
    std::string text;
    CHECK_EQ(uvpp::FormatRfc3339(instant, &text), 0);
    std::int64_t parsed = 0;
    CHECK_EQ(uvpp::ParseRfc3339(text, &parsed), 0);
    CHECK_EQ(parsed, instant);
  }
}

UVPP_TEST(clock, rfc3339_parse_accepts_short_fractions_and_rejects_garbage) {
  std::int64_t parsed = 0;
  CHECK_EQ(uvpp::ParseRfc3339("2026-12-22T05:00:00Z", &parsed), 0);
  CHECK_EQ(parsed, std::int64_t{1797915600000});
  CHECK_EQ(uvpp::ParseRfc3339("2026-12-22 05:00:00.5Z", &parsed), 0);
  CHECK_EQ(parsed, std::int64_t{1797915600500});
  CHECK_EQ(uvpp::ParseRfc3339("2026-12-22T05:00:00.123456Z", &parsed), 0);
  CHECK_EQ(parsed, std::int64_t{1797915600123});

  const char* bad[] = {
      "",
      "2026-12-22",
      "2026-13-01T00:00:00Z",     // month
      "2026-02-30T00:00:00Z",     // day
      "2023-02-29T00:00:00Z",     // not a leap year
      "2026-12-22T24:00:00Z",     // hour
      "2026-12-22T05:00:00+08:00",  // offsets are deliberately unsupported
      "2026-12-22T05:00:00.Z",    // empty fraction
      "not a date",
  };
  for (const char* text : bad) {
    CHECK_EQ(uvpp::ParseRfc3339(text, &parsed), UV_EINVAL);
  }
  CHECK_EQ(uvpp::ParseRfc3339("2026-12-22T05:00:00Z", nullptr), UV_EINVAL);
}

UVPP_TEST(clock, duration_helpers) {
  CHECK_EQ(uvpp::NanosFromMillis(1), 1000000u);
  CHECK_EQ(uvpp::NanosFromMicros(1), 1000u);
  CHECK_EQ(uvpp::NanosFromSeconds(0.25), 250000000u);
  CHECK_EQ(uvpp::NanosFromSeconds(0.0), 0u);
  CHECK_EQ(uvpp::NanosFromSeconds(-3.0), 0u);
}

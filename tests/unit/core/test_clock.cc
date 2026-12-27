
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"

#include <uvpp/core/clock.h>

#include <uv.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

namespace {

using namespace std::chrono_literals;

std::atomic<std::uint64_t> g_fake_now{0};

uvpp::Result<uvpp::clock::Nanos> FakeClockSource() {
  return g_fake_now.load(std::memory_order_acquire);
}

uvpp::Result<uvpp::clock::Nanos> FailingClockSource() { return uvpp::Error(UV_EIO); }

struct ClockOverrideGuard {
  explicit ClockOverrideGuard(uvpp::clock_type type) : type_(type) {}
  ~ClockOverrideGuard() { uvpp::clock::SetSourceForTest(type_, nullptr); }
  uvpp::clock_type type_;
};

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

UVPP_TEST(clock, uptime_and_continuous_move_forward) {
  const auto up1 = uvpp::clock::uptime_ns();
  const auto up2 = uvpp::clock::continuous_ns();
  CHECK_TRUE(up1.has_value());
  CHECK_TRUE(up2.has_value());
  std::this_thread::sleep_for(5ms);
  const auto up3 = uvpp::clock::uptime_ns();
  const auto cont2 = uvpp::clock::continuous_ns();
  CHECK_TRUE(up3.has_value());
  CHECK_TRUE(cont2.has_value());
  CHECK(*up3 > *up1);
  CHECK(*cont2 > *up2);
  CHECK_GE(*up3 - *up1, uvpp::NanosFromMillis(3));
  CHECK_GE(*cont2 - *up2, uvpp::NanosFromMillis(3));

  const auto via = uvpp::clock::now_ns(uvpp::clock_type::uptime);
  const auto viac = uvpp::clock::now_ns(uvpp::clock_type::continuous);
  CHECK_TRUE(via.has_value());
  CHECK_TRUE(viac.has_value());
  CHECK(*via >= *up1);
  CHECK(*viac >= *up2);
}

UVPP_TEST(clock, capabilities_are_idempotent_and_name_the_linux_backends) {
  const auto& a = uvpp::clock::Capabilities();
  const auto& b = uvpp::clock::Capabilities();
  CHECK_TRUE(&a == &b);
  CHECK_TRUE(a.uptime_available);
  CHECK_TRUE(a.continuous_available);
  CHECK_TRUE(a.uptime_backend != nullptr && a.uptime_backend[0] != '\0');
  CHECK_TRUE(a.continuous_backend != nullptr && a.continuous_backend[0] != '\0');
#if defined(__linux__)
  CHECK_EQ(std::strcmp(a.uptime_backend, "CLOCK_MONOTONIC"), 0);
  CHECK_EQ(a.continuous_degraded, std::strcmp(a.continuous_backend, "CLOCK_BOOTTIME") != 0);
#endif
}

UVPP_TEST(clock, injected_failure_returns_negative_error_never_zero) {
  {
    ClockOverrideGuard guard(uvpp::clock_type::continuous);
    uvpp::clock::SetSourceForTest(uvpp::clock_type::continuous, &FailingClockSource);
    const auto failed = uvpp::clock::continuous_ns();
    CHECK_FALSE(failed.has_value());
    CHECK_EQ(failed.error(), static_cast<int>(UV_EIO));
    const auto via_now = uvpp::clock::now_ns(uvpp::clock_type::continuous);
    CHECK_FALSE(via_now.has_value());
    CHECK_EQ(via_now.error(), static_cast<int>(UV_EIO));
    // The other clock is untouched.
    CHECK_TRUE(uvpp::clock::uptime_ns().has_value());
  }
  CHECK_TRUE(uvpp::clock::continuous_ns().has_value());

  {
    ClockOverrideGuard guard(uvpp::clock_type::uptime);
    uvpp::clock::SetSourceForTest(uvpp::clock_type::uptime, &FailingClockSource);
    const auto failed = uvpp::clock::uptime_ns();
    CHECK_FALSE(failed.has_value());
    CHECK_EQ(failed.error(), static_cast<int>(UV_EIO));
    CHECK_EQ(uvpp::MonotonicNanos(), 0u);
  }
  CHECK_TRUE(uvpp::clock::uptime_ns().has_value());
}

UVPP_TEST(clock, injected_source_drives_now_ns) {
  g_fake_now.store(123456789ULL, std::memory_order_release);
  ClockOverrideGuard guard(uvpp::clock_type::continuous);
  uvpp::clock::SetSourceForTest(uvpp::clock_type::continuous, &FakeClockSource);
  const auto first = uvpp::clock::continuous_ns();
  CHECK_TRUE(first.has_value());
  CHECK_EQ(*first, 123456789ULL);
  g_fake_now.store(987654321ULL, std::memory_order_release);
  const auto second = uvpp::clock::now_ns(uvpp::clock_type::continuous);
  CHECK_TRUE(second.has_value());
  CHECK_EQ(*second, 987654321ULL);
}

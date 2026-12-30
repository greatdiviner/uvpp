
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace uvpp {

/// Monotonic and wall-clock helpers.
///
/// Two clocks, two jobs, and mixing them is the classic way to get a timeout that
/// fires an hour early after a DST switch:
///
///  * **Monotonic** (`MonotonicNanos`, `Stopwatch`): only moves forward, immune to
///    NTP steps and clock changes. Every RTT, retransmission timer, congestion
///    window and timeout computation belongs here.
///  * **Wall** (`UnixMillis`, `FormatRfc3339`): can jump backwards. Only for things
///    a human reads or a protocol carries - log lines, `Date:` headers, certificate
///    validity, cache expiry against an absolute instant.
///
/// `MonotonicNanos()` is `uv_hrtime()`: the same clock libuv schedules its own
/// timers with, so a value compared against `Timer` deadlines is consistent.

/// Which monotonic clock a timeout belongs to.
///
/// `uptime` stops while the device sleeps (protocol timeouts, RTT, heartbeats,
/// retries). `continuous` keeps advancing during device sleep (session TTLs,
/// offline tasks, cache expiry). Neither is the wall clock: logs and absolute
/// timestamps continue to use UnixMillis()/UnixSeconds().
enum class ClockType {
  uptime,
  continuous,
};

using clock_type [[deprecated("use ClockType")]] = ClockType;

namespace clock {

using Nanos = std::uint64_t;

/// Platform capability report for the two clocks (computed once).
struct Capabilities {
  bool uptime_available = true;
  bool continuous_available = true;
  /// True when `continuous` fell back to a clock that pauses during device
  /// sleep (or a lower precision clock on Windows).
  bool continuous_degraded = false;
  /// Diagnostic names, e.g. "CLOCK_MONOTONIC" / "CLOCK_BOOTTIME".
  const char* uptime_backend = "";
  const char* continuous_backend = "";
};

/// Reads the clock that pauses during device sleep. Returns a negative libuv
/// error code (e.g. UV_EIO) when the platform read fails; never a fake zero.
UVPP_API Result<Nanos> uptime_ns();

/// Reads the clock that keeps advancing during device sleep. Degrades to the
/// uptime clock on platforms without a suspend-inclusive source and reports it
/// through Capabilities().continuous_degraded.
UVPP_API Result<Nanos> continuous_ns();

/// Reads the clock selected by |type|.
UVPP_API Result<Nanos> now_ns(ClockType type);

/// Platform capabilities and degradation report; idempotent and thread-safe.
UVPP_API const Capabilities& Capabilities();

/// Test hook: installs |source| as the reader for |type|; nullptr restores the
/// real platform clock. Tests use this to inject read failures and simulated
/// suspend jumps (a frozen clock value advancing by 30 minutes).
UVPP_API void SetSourceForTest(ClockType type, Result<Nanos> (*source)());

}  // namespace clock

/// Nanoseconds on the monotonic clock (uptime semantics). The epoch is
/// arbitrary (boot on most systems); only differences are meaningful.
/// Delegates to clock::uptime_ns(); returns 0 if the platform read fails.
UVPP_API std::uint64_t MonotonicNanos();

/// `MonotonicNanos()` as a double in seconds - for rates and averages.
UVPP_API double MonotonicSeconds();

/// Milliseconds since the Unix epoch, wall clock.
UVPP_API std::int64_t UnixMillis();

/// Seconds since the Unix epoch, wall clock.
UVPP_API std::int64_t UnixSeconds();

/// Sets the thread's time zone to UTC - **call this once before using
/// `FormatRfc3339` with `local_time`**, otherwise the output depends on the host
/// time zone and tests stop being reproducible.
UVPP_API int SetTimezoneUtc();

/// RFC 3339 / ISO 8601 in UTC: `2026-12-22T08:31:07.123Z`.
///
/// Implemented with civil-from-days arithmetic rather than `strftime`, so the
/// output never depends on the C locale, the `TZ` environment variable or
/// whether the platform has `gmtime_r` (MSVC spells it `gmtime_s`).
/// |out| is cleared first. Returns 0 or `UV_EINVAL` for a millisecond value
/// outside years 1..9999.
UVPP_API int FormatRfc3339(std::int64_t unix_millis, std::string* out);

/// Parses `YYYY-MM-DDThh:mm:ss[.fff]Z` (also accepts a space instead of `T` and
/// a missing `Z`, both treated as UTC). Returns 0, `UV_EINVAL` for malformed
/// input.
UVPP_API int ParseRfc3339(std::string_view text, std::int64_t* out);

/// A monotonic stopwatch. Constructed running.
///
///     uvpp::Stopwatch watch;
///     ... work ...
///     metrics->AddRttSample(watch.ElapsedNanos());
class Stopwatch {
 public:
  Stopwatch() : start_(MonotonicNanos()) {}

  /// Restarts from now and returns the interval that just ended, in nanoseconds.
  std::uint64_t Restart() {
    const std::uint64_t now = MonotonicNanos();
    const std::uint64_t elapsed = now - start_;
    start_ = now;
    return elapsed;
  }

  std::uint64_t ElapsedNanos() const { return MonotonicNanos() - start_; }
  std::uint64_t ElapsedMicros() const { return ElapsedNanos() / 1000; }
  std::uint64_t ElapsedMillis() const { return ElapsedNanos() / 1000000; }
  double ElapsedSeconds() const { return static_cast<double>(ElapsedNanos()) / 1e9; }

 private:
  std::uint64_t start_;
};

/// Duration helpers, kept next to the clock so callers do not invent their own
/// floating-point rounding.
UVPP_API std::uint64_t NanosFromMillis(std::uint64_t millis);
UVPP_API std::uint64_t NanosFromMicros(std::uint64_t micros);
UVPP_API std::uint64_t NanosFromSeconds(double seconds);

}  // namespace uvpp

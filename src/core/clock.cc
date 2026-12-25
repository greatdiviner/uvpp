
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/clock.h>

#include <uvpp/core/error.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include <uv.h>

namespace uvpp {
namespace {

constexpr std::int64_t kMillisPerDay = 86400000;

/// Howard Hinnant's civil-from-days: days since 1970-01-01 -> y/m/d.
/// Chosen over gmtime_r/gmtime_s because it is pure arithmetic: no static buffer,
/// no locale, no time-zone database, and it behaves identically on every target.
void CivilFromDays(std::int64_t days, int* year, unsigned* month, unsigned* day) {
  days += 719468;
  const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const auto doe = static_cast<unsigned>(days - era * 146097);          // [0, 146096]
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned y = yoe + static_cast<unsigned>(era) * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);          // [0, 365]
  const unsigned mp = (5 * doy + 2) / 153;                               // [0, 11]
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;                       // [1, 31]
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;                          // [1, 12]
  *year = static_cast<int>(y) + (m <= 2 ? 1 : 0);
  *month = m;
  *day = d;
}

/// Inverse of CivilFromDays.
std::int64_t DaysFromCivil(int year, unsigned month, unsigned day) {
  const int y = year - (month <= 2 ? 1 : 0);
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<unsigned>(y - era * 400);                 // [0, 399]
  const unsigned doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;            // [0, 146096]
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

bool IsLeap(int year) { return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0; }

unsigned DaysInMonth(int year, unsigned month) {
  static const unsigned kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month == 2 && IsLeap(year)) {
    return 29;
  }
  return kDays[month - 1];
}

bool ReadInt(std::string_view text, std::size_t offset, std::size_t length, int* out) {
  if (offset + length > text.size()) {
    return false;
  }
  int value = 0;
  for (std::size_t i = 0; i < length; ++i) {
    const char c = text[offset + i];
    if (c < '0' || c > '9') {
      return false;
    }
    value = value * 10 + (c - '0');
  }
  *out = value;
  return true;
}

}  // namespace

std::uint64_t MonotonicNanos() { return static_cast<std::uint64_t>(uv_hrtime()); }

double MonotonicSeconds() { return static_cast<double>(MonotonicNanos()) / 1e9; }

std::int64_t UnixMillis() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

std::int64_t UnixSeconds() { return UnixMillis() / 1000; }

int SetTimezoneUtc() {
#if defined(_WIN32)
  // _tzset() is deprecated happily; UTC needs a "TZ=UTC0" equivalent, which
  // MSVC only honours through the CRT environment block.
  if (_putenv_s("TZ", "UTC0") != 0) {
    return UV_EINVAL;
  }
  _tzset();
  return 0;
#else
  if (setenv("TZ", "UTC0", 1) != 0) {
    return UV_EINVAL;
  }
  tzset();
  return 0;
#endif
}

int FormatRfc3339(std::int64_t unix_millis, std::string* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  out->clear();

  std::int64_t days = unix_millis / kMillisPerDay;
  std::int64_t rest = unix_millis % kMillisPerDay;
  if (rest < 0) {  // floor division for dates before 1970
    rest += kMillisPerDay;
    --days;
  }

  int year = 0;
  unsigned month = 0;
  unsigned day = 0;
  CivilFromDays(days, &year, &month, &day);
  if (year < 1 || year > 9999) {
    return UV_EINVAL;
  }

  const int millis_of_day = static_cast<int>(rest);
  const int hour = millis_of_day / 3600000;
  const int minute = (millis_of_day / 60000) % 60;
  const int second = (millis_of_day / 1000) % 60;
  const int millis = millis_of_day % 1000;

  char buffer[32];
  const int written = std::snprintf(buffer, sizeof(buffer), "%04d-%02u-%02uT%02d:%02d:%02d.%03dZ",
                                    year, month, day, hour, minute, second, millis);
  if (written <= 0 || written >= static_cast<int>(sizeof(buffer))) {
    return UV_EINVAL;
  }
  out->assign(buffer, static_cast<std::size_t>(written));
  return 0;
}

int ParseRfc3339(std::string_view text, std::int64_t* out) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  // YYYY-MM-DD[T ]hh:mm:ss[.fff][Z]
  if (text.size() < 19) {
    return UV_EINVAL;
  }

  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;
  int second = 0;
  if (!ReadInt(text, 0, 4, &year) || text[4] != '-' || !ReadInt(text, 5, 2, &month) ||
      text[7] != '-' || !ReadInt(text, 8, 2, &day)) {
    return UV_EINVAL;
  }
  if (text[10] != 'T' && text[10] != 't' && text[10] != ' ' && text[10] != '_') {
    return UV_EINVAL;
  }
  if (!ReadInt(text, 11, 2, &hour) || text[13] != ':' || !ReadInt(text, 14, 2, &minute) ||
      text[16] != ':' || !ReadInt(text, 17, 2, &second)) {
    return UV_EINVAL;
  }
  if (month < 1 || month > 12 || day < 1 || day > static_cast<int>(DaysInMonth(year, static_cast<unsigned>(month))) ||
      hour > 23 || minute > 59 || second > 60) {
    return UV_EINVAL;
  }

  int millis = 0;
  std::size_t index = 19;
  if (index < text.size() && text[index] == '.') {
    ++index;
    std::size_t digits = 0;
    int fraction = 0;
    while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
      if (digits < 3) {
        fraction = fraction * 10 + (text[index] - '0');
        ++digits;
      }
      ++index;
    }
    if (digits == 0) {
      return UV_EINVAL;
    }
    while (digits < 3) {  // .5 means 500 ms
      fraction *= 10;
      ++digits;
    }
    millis = fraction;
  }
  if (index < text.size() && (text[index] == 'Z' || text[index] == 'z')) {
    ++index;
  }
  if (index != text.size()) {
    return UV_EINVAL;  // offsets are deliberately not accepted: use UTC everywhere
  }

  const std::int64_t days = DaysFromCivil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
  const std::int64_t millis_of_day =
      static_cast<std::int64_t>(hour) * 3600000 + static_cast<std::int64_t>(minute) * 60000 +
      static_cast<std::int64_t>(second) * 1000 + millis;
  *out = days * kMillisPerDay + millis_of_day;
  return 0;
}

std::uint64_t NanosFromMillis(std::uint64_t millis) { return millis * 1000000ull; }

std::uint64_t NanosFromMicros(std::uint64_t micros) { return micros * 1000ull; }

std::uint64_t NanosFromSeconds(double seconds) {
  if (!(seconds > 0.0)) {
    return 0;
  }
  return static_cast<std::uint64_t>(seconds * 1e9);
}

}  // namespace uvpp

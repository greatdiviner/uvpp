
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/clock.h>

#include <uvpp/core/error.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#endif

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

// ---------------------------------------------------------------------------
// Platform monotonic clocks (PLAN-CLOCK). Kept in core/clock.cc so the public
// header stays free of platform headers and the core layer gains no dependency.
// ---------------------------------------------------------------------------

using ClockSource = Result<clock::Nanos> (*)();

std::atomic<ClockSource> g_uptime_source{nullptr};
std::atomic<ClockSource> g_continuous_source{nullptr};

#if defined(_WIN32)

struct QpcState {
  LONGLONG frequency = 0;
  bool ok = false;
};

const QpcState& GetQpc() {
  static const QpcState state = []() {
    QpcState s;
    LARGE_INTEGER f;
    if (::QueryPerformanceFrequency(&f) != 0 && f.QuadPart > 0) {
      s.frequency = f.QuadPart;
      s.ok = true;
    }
    return s;
  }();
  return state;
}

int TicksToNanos(ULONGLONG ticks, LONGLONG frequency, clock::Nanos* out) {
  if (!GetQpc().ok || frequency <= 0) {
    return UV_EIO;
  }
  const auto freq = static_cast<ULONGLONG>(frequency);
  // Split to avoid 128-bit math (MSVC does not have __int128): ticks/freq
  // yields whole seconds, the remainder is scaled before division.
  const ULONGLONG whole = ticks / freq;
  const ULONGLONG rem = ticks % freq;
  if (whole > 0xFFFFFFFFFFFFFFFFULL / 1000000000ULL) {
    return UV_EOVERFLOW;
  }
  const ULONGLONG rem_ns = (rem * 1000000000ULL) / freq;
  *out = whole * 1000000000ULL + rem_ns;
  return 0;
}

int ReadUptimeRaw(clock::Nanos* out) {
  LARGE_INTEGER counter;
  if (::QueryPerformanceCounter(&counter) == 0) {
    return UV_EIO;
  }
  return TicksToNanos(static_cast<ULONGLONG>(counter.QuadPart), GetQpc().frequency, out);
}

int ReadContinuousRaw(clock::Nanos* out, bool* degraded) {
  using UnbiasedFn = BOOL(WINAPI*)(PULONGLONG);
  static const UnbiasedFn fn = []() -> UnbiasedFn {
    HMODULE kernel = ::GetModuleHandleW(L"kernel32.dll");
    if (kernel == nullptr) {
      return nullptr;
    }
    return reinterpret_cast<UnbiasedFn>(
        ::GetProcAddress(kernel, "QueryUnbiasedInterruptTimePrecise"));
  }();
  if (fn != nullptr) {
    ULONGLONG ticks = 0;
    if (fn(&ticks) != 0) {
      // QueryUnbiasedInterruptTimePrecise returns 100ns units.
      *out = ticks * 100ULL;
      *degraded = false;
      return 0;
    }
  }
  // Windows 7 / Server 2008 R2 fallback: millisecond granularity and it does
  // not include sleep time - report degraded instead of hiding the difference.
  *out = static_cast<clock::Nanos>(::GetTickCount64()) * 1000000ULL;
  *degraded = true;
  return 0;
}

constexpr const char* kUptimeBackend = "QueryPerformanceCounter";
constexpr const char* kContinuousBackend = "QueryUnbiasedInterruptTimePrecise";

#elif defined(__APPLE__)

bool MachTimebase(uint32_t* numer, uint32_t* denom) {
  static const bool ok = []() {
    mach_timebase_info_data_t info{};
    if (mach_timebase_info(&info) != KERN_SUCCESS || info.denom == 0) {
      return false;
    }
    return true;
  }();
  if (!ok) {
    return false;
  }
  static const mach_timebase_info_data_t info = []() {
    mach_timebase_info_data_t i{};
    mach_timebase_info(&i);
    return i;
  }();
  *numer = info.numer;
  *denom = info.denom;
  return true;
}

int MachToNanos(std::uint64_t ticks, clock::Nanos* out) {
  uint32_t numer = 0, denom = 0;
  if (!MachTimebase(&numer, &denom)) {
    return UV_EIO;
  }
  if (numer == denom) {
    *out = ticks;
    return 0;
  }
#if defined(__SIZEOF_INT128__)
  const unsigned __int128 product = static_cast<unsigned __int128>(ticks) * numer;
  *out = static_cast<clock::Nanos>(product / denom);
  return 0;
#else
  // Split into whole seconds and remainder so 64-bit math cannot overflow.
  const std::uint64_t seconds = ticks / 1000000000ULL;
  const std::uint64_t rest = ticks % 1000000000ULL;
  *out = seconds * numer * 1000000000ULL / denom + rest * numer / denom;
  return 0;
#endif
}

int ReadUptimeRaw(clock::Nanos* out) { return MachToNanos(mach_absolute_time(), out); }

int ReadContinuousRaw(clock::Nanos* out, bool* degraded) {
#if (defined(__MAC_OS_X_VERSION_MIN_REQUIRED) && __MAC_OS_X_VERSION_MIN_REQUIRED >= 101200) || \
    (defined(__IPHONE_OS_VERSION_MIN_REQUIRED) && __IPHONE_OS_VERSION_MIN_REQUIRED >= 100000) || \
    (defined(__TV_OS_VERSION_MIN_REQUIRED) && __TV_OS_VERSION_MIN_REQUIRED >= 100000) || \
    (defined(__WATCH_OS_VERSION_MIN_REQUIRED) && __WATCH_OS_VERSION_MIN_REQUIRED >= 30000)
  *degraded = false;
  return MachToNanos(mach_continuous_time(), out);
#else
  *degraded = true;
  return MachToNanos(mach_absolute_time(), out);
#endif
}

constexpr const char* kUptimeBackend = "mach_absolute_time";
constexpr const char* kContinuousBackend = "mach_continuous_time";

#else  // POSIX (Linux, Android, BSD)

timespec NowSpec(clockid_t id, int* error) {
  timespec ts{};
  if (clock_gettime(id, &ts) != 0) {
    *error = uv_translate_sys_error(errno);
    if (*error >= 0) {
      *error = UV_EIO;
    }
    return ts;
  }
  *error = 0;
  return ts;
}

clock::Nanos SpecToNanos(const timespec& ts) {
  return static_cast<clock::Nanos>(ts.tv_sec) * 1000000000ULL + static_cast<clock::Nanos>(ts.tv_nsec);
}

int ReadUptimeRaw(clock::Nanos* out) {
  int error = 0;
  const timespec ts = NowSpec(CLOCK_MONOTONIC, &error);
  if (error != 0) {
    return error;
  }
  *out = SpecToNanos(ts);
  return 0;
}

int ReadContinuousRaw(clock::Nanos* out, bool* degraded) {
#if defined(CLOCK_BOOTTIME)
  int error = 0;
  const timespec ts = NowSpec(CLOCK_BOOTTIME, &error);
  if (error == 0) {
    *out = SpecToNanos(ts);
    *degraded = false;
    return 0;
  }
#endif
  // Kernel without CLOCK_BOOTTIME: degrade to the uptime clock (pauses during
  // suspend) and report it through Capabilities().continuous_degraded.
  const int rc = ReadUptimeRaw(out);
  if (rc == 0) {
    *degraded = true;
  }
  return rc;
}

#if defined(CLOCK_BOOTTIME)
constexpr const char* kUptimeBackend = "CLOCK_MONOTONIC";
constexpr const char* kContinuousBackend = "CLOCK_BOOTTIME";
#else
constexpr const char* kUptimeBackend = "CLOCK_MONOTONIC";
constexpr const char* kContinuousBackend = "CLOCK_MONOTONIC (fallback)";
#endif

#endif

const char* ContinuousBackendName(bool degraded) {
#if defined(_WIN32)
  return degraded ? "GetTickCount64 (fallback)" : kContinuousBackend;
#elif defined(__APPLE__)
  return degraded ? "mach_absolute_time (fallback)" : kContinuousBackend;
#else
  return degraded ? "CLOCK_MONOTONIC (fallback)" : kContinuousBackend;
#endif
}

struct clock::Capabilities ProbeCapabilities() {
  struct clock::Capabilities caps;
  clock::Nanos value = 0;
  caps.uptime_available = ReadUptimeRaw(&value) == 0;
  caps.uptime_backend = kUptimeBackend;
  bool degraded = false;
  caps.continuous_available = ReadContinuousRaw(&value, &degraded) == 0;
  caps.continuous_degraded = degraded;
  caps.continuous_backend = ContinuousBackendName(degraded);
  // Emit the one-time degradation notice here (called once from the static
  // Capabilities() initializer). The core layer cannot depend on observability
  // logging; callers can still read the same facts from Capabilities().
  if (!caps.uptime_available) {
    std::fprintf(stderr, "[uvpp] clock: uptime clock unavailable (%s); monotonic reads fail\n",
                 caps.uptime_backend != nullptr ? caps.uptime_backend : "unknown");
  } else if (caps.continuous_degraded) {
    std::fprintf(stderr,
                 "[uvpp] clock: continuous clock degraded to %s (device sleep may not be counted)\n",
                 caps.continuous_backend != nullptr ? caps.continuous_backend : "fallback");
  }
  return caps;
}

}  // namespace

namespace clock {

Result<Nanos> uptime_ns() {
  if (ClockSource source = g_uptime_source.load(std::memory_order_acquire)) {
    return source();
  }
  Nanos value = 0;
  const int rc = ReadUptimeRaw(&value);
  if (rc < 0) {
    return Error(rc);
  }
  return value;
}

Result<Nanos> continuous_ns() {
  if (ClockSource source = g_continuous_source.load(std::memory_order_acquire)) {
    return source();
  }
  Nanos value = 0;
  bool degraded = false;
  const int rc = ReadContinuousRaw(&value, &degraded);
  if (rc < 0) {
    return Error(rc);
  }
  return value;
}

Result<Nanos> now_ns(clock_type type) {
  return type == clock_type::continuous ? continuous_ns() : uptime_ns();
}

const struct Capabilities& Capabilities() {
  static const struct Capabilities caps = ProbeCapabilities();
  return caps;
}

void SetSourceForTest(clock_type type, Result<Nanos> (*source)()) {
  if (type == clock_type::continuous) {
    g_continuous_source.store(source, std::memory_order_release);
  } else {
    g_uptime_source.store(source, std::memory_order_release);
  }
}

}  // namespace clock

std::uint64_t MonotonicNanos() {
  const Result<clock::Nanos> now = clock::uptime_ns();
  return now.has_value() ? *now : 0;
}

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

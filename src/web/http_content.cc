// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/web/http_content.h>

#include <uv.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {
namespace http {

namespace {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

std::uint64_t Fnv1a64(std::string_view data) {
  std::uint64_t hash = kFnvOffset;
  for (unsigned char c : data) {
    hash ^= c;
    hash *= kFnvPrime;
  }
  return hash;
}

std::string Hex64(std::uint64_t value) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out(16, '0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<std::size_t>(i)] = kDigits[value & 0xF];
    value >>= 4;
  }
  return out;
}

std::string_view TrimOws(std::string_view text) {
  std::size_t first = 0;
  while (first < text.size() && (text[first] == ' ' || text[first] == '\t')) ++first;
  std::size_t last = text.size();
  while (last > first && (text[last - 1] == ' ' || text[last - 1] == '\t')) --last;
  return text.substr(first, last - first);
}

bool EqualAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

bool ParseUint(std::string_view text, std::uint64_t* out) {
  if (text.empty()) return false;
  std::uint64_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9') return false;
    const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
    if (value > (UINT64_MAX - digit) / 10) return false;
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

/// Calendar date to days since 1970-01-01 (Howard Hinnant's civil algorithm).
std::int64_t DaysFromCivil(int year, unsigned month, unsigned day) {
  year -= month <= 2 ? 1 : 0;
  const std::int64_t era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(year - era * 400);
  const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

bool IsLeapYear(int year) {
  return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

unsigned DaysInMonth(int year, unsigned month) {
  static constexpr unsigned kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) return 0;
  if (month == 2 && IsLeapYear(year)) return 29;
  return kDays[month - 1];
}

struct ByteRange {
  std::uint64_t first = 0;
  std::uint64_t last = 0;  // inclusive
};

/// IEEE weak comparison for If-None-Match: `*`, comma list, `W/` ignored.
bool IfNoneMatchMatches(std::string_view header, std::string_view etag) {
  std::string_view opaque = etag;
  if (opaque.size() >= 2 && opaque[0] == 'W' && opaque[1] == '/') opaque.remove_prefix(2);
  std::size_t start = 0;
  while (start <= header.size()) {
    const std::size_t comma = header.find(',', start);
    const std::string_view item = TrimOws(header.substr(
        start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
    if (item == "*") return true;
    std::string_view candidate = item;
    if (candidate.size() >= 2 && candidate[0] == 'W' && candidate[1] == '/') {
      candidate.remove_prefix(2);
    }
    if (!candidate.empty() && candidate == opaque) return true;
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  return false;
}

/// RFC 9110 §13.1.5: strong comparison for If-Range entity tags.
bool IfRangeMatches(std::string_view header, std::string_view etag, std::time_t last_modified) {
  const std::string_view value = TrimOws(header);
  if (value.empty()) return false;
  if (value[0] == '"' || (value.size() >= 2 && value[0] == 'W' && value[1] == '/')) {
    // Weak tags never satisfy If-Range.
    if (value[0] == 'W') return false;
    return value == etag;
  }
  std::time_t date = 0;
  return ParseHttpDate(value, &date) && last_modified != 0 && date == last_modified;
}

enum class RangeKind { kIgnored, kSatisfiable, kUnsatisfiable };

struct ParsedRanges {
  RangeKind kind = RangeKind::kIgnored;
  std::vector<ByteRange> ranges;
};

/// Parses `Range: bytes=...`. Malformed syntax is ignored (serve 200);
/// syntactically valid but out-of-bounds ranges are unsatisfiable (416).
ParsedRanges ParseRanges(std::string_view header, std::uint64_t total) {
  ParsedRanges out;
  const std::string_view value = TrimOws(header);
  if (value.size() < 6 || !EqualAscii(value.substr(0, 5), "bytes")) return out;
  if (value[5] != '=') return out;
  const std::string_view specs = value.substr(6);
  if (specs.empty()) return out;

  bool saw_valid_spec = false;
  std::size_t start = 0;
  while (start <= specs.size()) {
    const std::size_t comma = specs.find(',', start);
    const std::string_view raw = specs.substr(
        start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
    const std::string_view spec = TrimOws(raw);
    const std::size_t dash = spec.find('-');
    if (dash == std::string_view::npos) return out;
    const std::string_view first_text = TrimOws(spec.substr(0, dash));
    const std::string_view last_text = TrimOws(spec.substr(dash + 1));
    if (first_text.empty() && last_text.empty()) return out;

    bool valid_range = false;
    ByteRange range;
    if (first_text.empty()) {
      // Suffix range: last N bytes. `-0` is valid syntax but selects nothing.
      std::uint64_t suffix = 0;
      if (!ParseUint(last_text, &suffix)) return out;
      saw_valid_spec = true;
      if (suffix > 0 && total > 0) {
        range.first = suffix >= total ? 0 : total - suffix;
        range.last = total - 1;
        valid_range = true;
      }
    } else {
      std::uint64_t first = 0;
      if (!ParseUint(first_text, &first)) return out;
      std::uint64_t last = 0;
      if (last_text.empty()) {
        saw_valid_spec = true;
        if (first < total) {
          range.first = first;
          range.last = total - 1;
          valid_range = true;
        }
      } else {
        if (!ParseUint(last_text, &last) || first > last) return out;
        saw_valid_spec = true;
        if (first < total) {
          range.first = first;
          range.last = std::min<uint64_t>(last, total - 1);
          valid_range = true;
        }
      }
    }
    if (valid_range) out.ranges.push_back(range);
    // Bound amplification: more than 32 ranges is treated as malformed and
    // ignored rather than echoed as a huge multipart body.
    if (out.ranges.size() > 32) return ParsedRanges{};
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  if (!saw_valid_spec) return out;
  if (out.ranges.empty()) {
    out.kind = RangeKind::kUnsatisfiable;
  } else {
    out.kind = RangeKind::kSatisfiable;
  }
  return out;
}

std::string FormatMultipart(std::string_view body, std::string_view content_type,
                            std::string_view boundary, const std::vector<ByteRange>& ranges) {
  std::string out;
  const std::uint64_t total = body.size();
  out.reserve(body.size() + ranges.size() * 128 + boundary.size() * 2 + 16);
  for (const ByteRange& range : ranges) {
    out += "--";
    out += boundary;
    out += "\r\n";
    if (!content_type.empty()) {
      out += "Content-Type: ";
      out += content_type;
      out += "\r\n";
    }
    out += "Content-Range: bytes ";
    out += std::to_string(range.first);
    out += "-";
    out += std::to_string(range.last);
    out += "/";
    out += std::to_string(total);
    out += "\r\n\r\n";
    out.append(body.data() + range.first, static_cast<std::size_t>(range.last - range.first + 1));
    out += "\r\n";
  }
  out += "--";
  out += boundary;
  out += "--\r\n";
  return out;
}

std::string MakeBoundary(std::string_view body, std::uint64_t salt) {
  std::string boundary = "uvpp-" + Hex64(Fnv1a64(body) ^ (salt * kFnvPrime));
  // Paranoia: a boundary appearing verbatim inside a part would corrupt the
  // framing. Re-hash until it does not (in practice always the first try).
  for (int attempt = 0; attempt < 4 && body.find(boundary) != std::string_view::npos; ++attempt) {
    boundary = "uvpp-" + Hex64(Fnv1a64(body) ^ (static_cast<std::uint64_t>(attempt + 1) * kFnvPrime));
  }
  return boundary;
}

void CopyCacheHeaders(const ContentOptions& options, std::string_view etag, Headers* headers) {
  headers->Set("ETag", std::string(etag));
  if (options.last_modified != 0) {
    headers->Set("Last-Modified", FormatHttpDate(options.last_modified));
  }
  if (!options.cache_control.empty()) {
    headers->Set("Cache-Control", std::string(options.cache_control));
  }
}

}  // namespace

std::string MakeETag(std::string_view body) {
  return "\"" + std::to_string(body.size()) + "-" + Hex64(Fnv1a64(body)) + "\"";
}

std::string FormatHttpDate(std::time_t time) {
  static constexpr const char* kWeekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  std::tm tm{};
#if defined(_WIN32)
  if (gmtime_s(&tm, &time) != 0) return {};
#else
  if (gmtime_r(&time, &tm) == nullptr) return {};
#endif
  if (tm.tm_wday < 0 || tm.tm_wday > 6 || tm.tm_mon < 0 || tm.tm_mon > 11) return {};
  char buffer[32];
  const int n = std::snprintf(buffer, sizeof(buffer), "%s, %02d %s %04d %02d:%02d:%02d GMT",
                              kWeekdays[tm.tm_wday], tm.tm_mday, kMonths[tm.tm_mon],
                              tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
  if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(buffer)) return {};
  return std::string(buffer, static_cast<std::size_t>(n));
}

bool ParseHttpDate(std::string_view text, std::time_t* out) {
  if (out == nullptr) return false;
  static constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  static constexpr const char* kWeekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  auto month_of = [&](std::string_view name) -> unsigned {
    for (unsigned i = 0; i < 12; ++i) {
      if (name.size() == 3 && EqualAscii(name, kMonths[i])) return i + 1;
    }
    return 0;
  };
  auto digits = [](std::string_view field, unsigned* value) -> bool {
    if (field.empty() || field.size() > 4) return false;
    unsigned v = 0;
    for (char c : field) {
      if (c < '0' || c > '9') return false;
      v = v * 10 + static_cast<unsigned>(c - '0');
    }
    *value = v;
    return true;
  };
  auto time_of = [&](std::string_view field, unsigned* h, unsigned* m, unsigned* sec) -> bool {
    // RFC 850 allows one-digit hours ("8:49:37"); IMF and asctime use two.
    if (field.size() != 7 && field.size() != 8) return false;
    const std::size_t c1 = field.find(':');
    if (c1 == std::string_view::npos) return false;
    const std::size_t c2 = field.find(':', c1 + 1);
    if (c2 == std::string_view::npos) return false;
    return digits(field.substr(0, c1), h) && digits(field.substr(c1 + 1, c2 - c1 - 1), m) &&
           digits(field.substr(c2 + 1), sec);
  };

  unsigned day = 0, month = 0, year = 0, hour = 0, minute = 0, second = 0;
  int form = 0;  // 1 = IMF-fixdate, 2 = RFC 850, 3 = asctime

  if (text.size() == 29 && text[3] == ',' && text[4] == ' ' && text[7] == ' ' &&
      text[11] == ' ' && text[16] == ' ' && text.substr(26) == "GMT") {
    // IMF-fixdate: "Sun, 06 Nov 1994 08:49:37 GMT"
    form = 1;
    if (!digits(text.substr(5, 2), &day) || !digits(text.substr(12, 4), &year) ||
        !time_of(text.substr(17, 8), &hour, &minute, &second)) {
      return false;
    }
    month = month_of(text.substr(8, 3));
  } else if (text.size() >= 24 &&
             text.find(',') != std::string_view::npos &&
             text.find(',') >= 6 && text.find(',') <= 9 &&
             text[text.find(',') + 1] == ' ' &&
             text.find("GMT") == text.size() - 3) {
    // RFC 850: "Sunday, 06-Nov-94 08:49:37 GMT" (weekday length varies)
    form = 2;
    const std::size_t after_comma = text.find(',') + 2;
    const std::string_view rest = text.substr(after_comma, text.size() - after_comma - 4);
    // rest = "06-Nov-94 08:49:37"
    if (rest.size() != 18 && rest.size() != 19) return false;
    if (rest[2] != '-' || rest[6] != '-' || rest[9] != ' ') return false;
    if (!digits(rest.substr(0, 2), &day)) return false;
    month = month_of(rest.substr(3, 3));
    unsigned two_digit_year = 0;
    if (month == 0 || !digits(rest.substr(7, 2), &two_digit_year)) return false;
    // RFC 9110 §5.6.7: two-digit years more than 50 years in the future mean
    // the most recent past year; 70..99 -> 19xx, 00..69 -> 20xx.
    year = two_digit_year < 70 ? 2000 + two_digit_year : 1900 + two_digit_year;
    if (!time_of(rest.substr(10), &hour, &minute, &second)) return false;
  } else if (text.size() == 24 && text[3] == ' ' && text[7] == ' ' && text[10] == ' ' &&
             text[19] == ' ') {
    // asctime: "Sun Nov  6 08:49:37 1994"
    form = 3;
    if (month_of(text.substr(4, 3)) == 0) return false;
    month = month_of(text.substr(4, 3));
    const std::string_view day_field = text.substr(8, 2);
    std::size_t p = 0;
    while (p < day_field.size() && day_field[p] == ' ') ++p;
    if (!digits(day_field.substr(p), &day)) return false;
    if (!time_of(text.substr(11, 8), &hour, &minute, &second)) return false;
    if (!digits(text.substr(20, 4), &year)) return false;
  } else {
    return false;
  }
  if (form == 0) return false;

  if (year < 1970 || month == 0 || day == 0 ||
      day > DaysInMonth(static_cast<int>(year), month) || hour > 23 || minute > 59 ||
      second > 60) {
    return false;
  }
  bool weekday_ok = false;
  for (const char* name : kWeekdays) {
    if (text.size() >= 3 && EqualAscii(text.substr(0, 3), name)) weekday_ok = true;
  }
  if (!weekday_ok) return false;

  const std::int64_t days = DaysFromCivil(static_cast<int>(year), month, day);
  const std::int64_t seconds = days * 86400 + static_cast<std::int64_t>(hour) * 3600 +
                               static_cast<std::int64_t>(minute) * 60 +
                               static_cast<std::int64_t>(second > 59 ? 59 : second);
  const std::time_t result = static_cast<std::time_t>(seconds);
  if (static_cast<std::int64_t>(result) != seconds) return false;
  *out = result;
  return true;
}

Task<Result<void>> ServeContent(RequestContext& ctx, std::string_view body,
                                ContentOptions options, CancelToken token) {
  const Request& request = ctx.request();
  if (request.method != Method::kGet && request.method != Method::kHead) {
    Response head;
    head.status = 405;
    head.reason = StatusText(405);
    head.headers.Set("Allow", "GET, HEAD");
    Result<void> result = co_await ctx.Respond(head, "", token);
    co_return result;
  }

  // The ETag must stay bound to the selected representation. If the caller
  // allows compression, use the validator of the identity representation and
  // let the HTTP layer add `Vary: Accept-Encoding` when it encodes.
  const std::string derived_etag = options.etag.empty() ? MakeETag(body) : std::string(options.etag);
  std::string_view etag = options.etag.empty() ? std::string_view(derived_etag) : options.etag;
  const std::uint64_t total = body.size();

  // --- conditional requests -------------------------------------------------
  bool not_modified = false;
  if (const std::string* inm = request.headers.Get("If-None-Match"); inm != nullptr) {
    not_modified = IfNoneMatchMatches(*inm, etag);
  } else if (const std::string* ims = request.headers.Get("If-Modified-Since");
             ims != nullptr && options.last_modified != 0) {
    std::time_t since = 0;
    not_modified = ParseHttpDate(*ims, &since) && options.last_modified <= since;
  }
  if (not_modified) {
    Response head;
    head.status = 304;
    head.reason = StatusText(304);
    CopyCacheHeaders(options, etag, &head.headers);
    Result<void> result = co_await ctx.Respond(head, "", token);
    co_return result;
  }

  // --- Range ----------------------------------------------------------------
  //
  // `Accept-Encoding` only forbids ranges when the server can actually change
  // the representation: every mainstream client sends `Accept-Encoding: gzip`,
  // so keying purely off the header silently turned every range request into a
  // full 200 - which is exactly what a CDN or a resumable download cannot use.
  bool range_allowed = options.enable_ranges && request.method == Method::kGet;
  if (range_allowed && ctx.response_compression_enabled()) {
    if (const std::string* accept = request.headers.Get("Accept-Encoding"); accept != nullptr) {
      const std::string_view value = TrimOws(*accept);
      if (!value.empty() && !EqualAscii(value, "identity")) range_allowed = false;
    }
  }
  if (range_allowed) {
    if (const std::string* if_range = request.headers.Get("If-Range"); if_range != nullptr) {
      range_allowed = IfRangeMatches(*if_range, etag, options.last_modified);
    }
  }

  ParsedRanges parsed;
  if (range_allowed) {
    if (const std::string* range = request.headers.Get("Range"); range != nullptr) {
      parsed = ParseRanges(*range, total);
    }
  }

  if (parsed.kind == RangeKind::kUnsatisfiable) {
    Response head;
    head.status = 416;
    head.reason = StatusText(416);
    head.headers.Set("Content-Range", "bytes */" + std::to_string(total));
    head.headers.Set("Accept-Ranges", "bytes");
    CopyCacheHeaders(options, etag, &head.headers);
    Result<void> result = co_await ctx.Respond(head, "", token);
    co_return result;
  }

  if (parsed.kind == RangeKind::kSatisfiable && parsed.ranges.size() == 1) {
    const ByteRange range = parsed.ranges.front();
    Response head;
    head.status = 206;
    head.reason = StatusText(206);
    if (!options.content_type.empty()) {
      head.headers.Set("Content-Type", std::string(options.content_type));
    }
    head.headers.Set("Accept-Ranges", "bytes");
    head.headers.Set("Content-Range", "bytes " + std::to_string(range.first) + "-" +
                                         std::to_string(range.last) + "/" + std::to_string(total));
    CopyCacheHeaders(options, etag, &head.headers);
    // A distinct local keeps the slice alive across the co_await (GCC 11
    // coroutine lifetime rule, docs/DESIGN.md).
    const std::string_view slice = body.substr(
        static_cast<std::size_t>(range.first), static_cast<std::size_t>(range.last - range.first + 1));
    Result<void> result = co_await ctx.Respond(head, slice, token);
    co_return result;
  }

  if (parsed.kind == RangeKind::kSatisfiable) {
    const std::string boundary = MakeBoundary(body, static_cast<std::uint64_t>(parsed.ranges.size()));
    const std::string multipart =
        FormatMultipart(body, options.content_type, boundary, parsed.ranges);
    Response head;
    head.status = 206;
    head.reason = StatusText(206);
    head.headers.Set("Content-Type", "multipart/byteranges; boundary=" + boundary);
    head.headers.Set("Accept-Ranges", "bytes");
    CopyCacheHeaders(options, etag, &head.headers);
    const std::string_view payload = multipart;
    Result<void> result = co_await ctx.Respond(head, payload, token);
    co_return result;
  }

  // --- full representation --------------------------------------------------
  Response head;
  head.status = 200;
  head.reason = StatusText(200);
  if (!options.content_type.empty()) {
    head.headers.Set("Content-Type", std::string(options.content_type));
  }
  head.headers.Set("Accept-Ranges", "bytes");
  CopyCacheHeaders(options, etag, &head.headers);
  Result<void> result = co_await ctx.Respond(head, body, token);
  co_return result;
}

}  // namespace http
}  // namespace uvpp
// uvpp - 日志模板与格式化器实现。
//
// SPDX-License-Identifier: MIT

#include <uvpp/observability/log_format.h>

#include <uv.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <utility>

namespace uvpp {
namespace log {
namespace {

// ---------------------------------------------------------------------------
// 输出缓冲：硬容量不足 -> UV_ENOBUFS；软 limit 达到 -> 截断（文本模式）。
// ---------------------------------------------------------------------------
/// 两位十进制查表：`kDigits2[2*n]`/`kDigits2[2*n+1]` 给出 n (0..99) 的两位文本。
inline constexpr char kDigits2[] =
    "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
    "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

/// 把 128 位 trace id 渲染成 32 位小写十六进制到调用方缓冲，避免 `ToHex()` 的每行一次分配。
constexpr std::string_view HexTraceIdInto(char* out, trace::TraceId id) noexcept {
  constexpr char kHex[] = "0123456789abcdef";
  const std::uint64_t parts[2] = {id.hi, id.lo};
  for (int p = 0; p < 2; ++p) {
    std::uint64_t v = parts[p];
    for (int i = 15; i >= 0; --i) {
      out[p * 16 + i] = kHex[v & 0xF];
      v >>= 4;
    }
  }
  return std::string_view(out, 32);
}

class Writer {
 public:
  Writer(std::span<char> out, std::size_t limit, bool soft_limit)
      : data_(out.data()), cap_(out.size()),
        // limit_ 一 inception 就夹到缓冲容量内，保证 `len_ <= limit_` 恒成立，
        // 热路径只需要比较一次剩余容量（原来是 limit/cap 两次）。
        limit_(std::min<std::size_t>(limit == 0 ? out.size() : limit, out.size())),
        soft_limit_(soft_limit) {}

  bool ok() const noexcept { return !overflow_ && !limit_hit_; }
  bool overflow() const noexcept { return overflow_; }
  std::size_t size() const noexcept { return len_; }

  bool Append(std::string_view s) noexcept {
    if (__builtin_expect(!overflow_ && !limit_hit_ && s.size() <= limit_ - len_, 1)) {
      std::memcpy(data_ + len_, s.data(), s.size());
      len_ += s.size();
      return true;
    }
    return AppendSlow(s);
  }

  bool Append(char c) noexcept {
    if (__builtin_expect(!overflow_ && !limit_hit_ && len_ < limit_, 1)) {
      data_[len_++] = c;
      return true;
    }
    return AppendSlow(std::string_view(&c, 1));
  }
  /// 十进制整数写入：用两位查表法（每轮出两位）从尾部倒填，比通用 to_chars 少了
  /// 分支与错误码处理，是日志里出现频率最高的数字转换。
  bool AppendUInt(unsigned long long v) noexcept {
    char buf[24];
    const std::size_t n = FormatUInt(buf, sizeof(buf), v);
    if (n == 0) return false;
    return Append(std::string_view(buf, n));
  }
  bool AppendInt(long long v) noexcept {
    if (v >= 0) return AppendUInt(static_cast<unsigned long long>(v));
    // 取绝对值时避开 LLONG_MIN 溢出：先 +1 再取负，最后补回 1。
    const unsigned long long mag =
        static_cast<unsigned long long>(-(v + 1)) + static_cast<unsigned long long>(1);
    char buf[25];
    buf[0] = '-';
    const std::size_t n = FormatUInt(buf + 1, sizeof(buf) - 1, mag);
    if (n == 0) return false;
    return Append(std::string_view(buf, n + 1));
  }

 private:
  /// 把无符号值以正序写进 `out[0..cap)`，返回写入长度；返回 0 表示缓冲不足。
  static std::size_t FormatUInt(char* out, std::size_t cap, unsigned long long v) noexcept {
    char tmp[24];
    char* const end = tmp + sizeof(tmp);
    char* p = end;
    while (v >= 100) {
      const unsigned idx = static_cast<unsigned>(v % 100) * 2;
      v /= 100;
      p -= 2;
      p[0] = kDigits2[idx];
      p[1] = kDigits2[idx + 1];
    }
    if (v >= 10) {
      const unsigned idx = static_cast<unsigned>(v) * 2;
      p -= 2;
      p[0] = kDigits2[idx];
      p[1] = kDigits2[idx + 1];
    } else {
      *--p = static_cast<char>('0' + v);
    }
    const std::size_t n = static_cast<std::size_t>(end - p);
    if (n > cap) return 0;
    std::memcpy(out, p, n);
    return n;
  }

 public:
  bool AppendHexUInt(unsigned long long v, bool upper = false) noexcept {
    char buf[32];
    const auto res = std::to_chars(buf, buf + sizeof(buf), v, 16);
    if (res.ec != std::errc{}) return false;
    std::string_view sv(buf, static_cast<std::size_t>(res.ptr - buf));
    if (upper) {
      for (std::size_t i = 0; i < sv.size(); ++i) {
        if (buf[i] >= 'a' && buf[i] <= 'f') buf[i] = static_cast<char>(buf[i] - 'a' + 'A');
      }
    }
    return Append(sv);
  }

 private:
  bool AppendSlow(std::string_view s) noexcept {
    if (overflow_ || limit_hit_) return false;
    if (len_ >= limit_) {
      if (soft_limit_) {
        limit_hit_ = true;
      } else {
        overflow_ = true;
      }
      return false;
    }
    const std::size_t allowed = limit_ - len_;
    if (s.size() > allowed) {
      std::size_t cut = allowed;
      if (cut < s.size()) {
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
        if (cut > cap_ - len_) cut = cap_ - len_;
      }
      std::memcpy(data_ + len_, s.data(), cut);
      len_ += cut;
      if (soft_limit_) {
        limit_hit_ = true;
      } else {
        overflow_ = true;
      }
      return false;
    }
    if (s.size() > cap_ - len_) {
      overflow_ = true;
      return false;
    }
    std::memcpy(data_ + len_, s.data(), s.size());
    len_ += s.size();
    return true;
  }

  char* data_;
  std::size_t cap_;
  std::size_t limit_;
  std::size_t len_ = 0;
  bool soft_limit_;
  bool overflow_ = false;
  bool limit_hit_ = false;
};

std::string_view Basename(std::string_view path) noexcept {
  const std::size_t slash = path.find_last_of("/\\");
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

std::string ToLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool ContainsNoCase(std::string_view haystack, std::string_view needle_lower) noexcept {
  if (needle_lower.empty() || haystack.size() < needle_lower.size()) return false;
  for (std::size_t i = 0; i + needle_lower.size() <= haystack.size(); ++i) {
    bool match = true;
    for (std::size_t j = 0; j < needle_lower.size(); ++j) {
      char c = haystack[i + j];
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
      if (c != needle_lower[j]) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}

bool IsSensitiveKey(std::string_view key) noexcept {
  static constexpr std::string_view kSensitive[] = {
      "authorization", "cookie",       "set-cookie", "token",   "password",
      "passwd",        "secret",       "private_key", "api_key", "apikey",
      "session",       "credential",   "access_key", "secret_key"};
  for (std::string_view needle : kSensitive) {
    if (ContainsNoCase(key, needle)) return true;
  }
  return false;
}

/// 判定 8 个 ASCII 字节是否全部"无需转义"（不含控制字符、引号、反斜杠和高位字节）。
/// 仅在整块都是 <0x80 时给出否定结论；任何非 ASCII/特殊字符都会保守返回 true 走标量路径，
/// 因此这个判断只可能误报（多一点标量处理），不会漏转义。
inline bool JsonChunkNeedsEscape(std::uint64_t w) noexcept {
  if (w & 0x8080808080808080ULL) return true;
  if ((w - 0x2020202020202020ULL) & ~w & 0x8080808080808080ULL) return true;
  const std::uint64_t quote = w ^ 0x2222222222222222ULL;
  if ((quote - 0x0101010101010101ULL) & ~quote & 0x8080808080808080ULL) return true;
  const std::uint64_t backslash = w ^ 0x5C5C5C5C5C5C5C5CULL;
  if ((backslash - 0x0101010101010101ULL) & ~backslash & 0x8080808080808080ULL) return true;
  return false;
}

/// 从 `i` 开始一次性写出「普通 ASCII + 合法 UTF-8」的连续段，返回停下的位置
/// （停在需转义的 ASCII、控制字符或非法 UTF-8 码点上）。
///
/// 两件事必须同时满足：ASCII 段走 8 字节块跳（长 ASCII 消息不能退化成逐字节），
/// 连续合法 UTF-8 码点合并成一次 `Append`（原先每码点一次 2–4 字节小串，1 KB 中文是
/// 纯 ASCII 的 19 倍）。中英混排的真实日志会在两段之间来回切，若拆成两个函数，
/// 每切一次就是一次重入；合成一个函数后整条 plain 段只调用一次。
/// 校验 `s[pos]` 起的一个 UTF-8 码点（长度合法性、`0xC0` 续字节、过短编码、代理区、
/// `> 0x10FFFF`），合法时给出字节数。纯整数运算，不碰 `Writer`。
#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
inline bool Utf8Advance(std::string_view s, std::size_t pos, std::size_t* len_out) noexcept {
  const unsigned char cb = static_cast<unsigned char>(s[pos]);
  // 3 字节码点（中文日志的绝对常态）特化：省掉统一分支里的 `min_cp` 计算与一次范围比较，
  // 只保留这条路径真正需要的两项边界——过长编码只可能出现在 `E0 80..9F`，
  // 代理区只可能出现在 `ED A0..BF`，其余 `E1..EF + 续字节 + 续字节` 必然是合法码点。
  if ((cb & 0xF0) == 0xE0) {
    if (pos + 3 > s.size()) return false;
    const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
    const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
    if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
    if (__builtin_expect(cb == 0xE0, 0) && b1 < 0xA0) return false;
    if (__builtin_expect(cb == 0xED, 0) && b1 >= 0xA0) return false;
    *len_out = 3;
    return true;
  }
  std::size_t len = 0;
  std::uint32_t cp = 0;
  if ((cb & 0xE0) == 0xC0) {
    len = 2;
    cp = cb & 0x1F;
  } else if ((cb & 0xF0) == 0xE0) {
    len = 3;
    cp = cb & 0x0F;
  } else if ((cb & 0xF8) == 0xF0) {
    len = 4;
    cp = cb & 0x07;
  } else {
    return false;
  }
  if (pos + len > s.size()) return false;
  for (std::size_t k = 1; k < len; ++k) {
    const unsigned char cc = static_cast<unsigned char>(s[pos + k]);
    if ((cc & 0xC0) != 0x80) return false;
    cp = (cp << 6) | (cc & 0x3F);
  }
  const std::uint32_t min_cp = len == 2 ? 0x80u : (len == 3 ? 0x800u : 0x10000u);
  if (cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
  *len_out = len;
  return true;
}

std::size_t AppendJsonPlainRun(Writer* out, std::string_view s, std::size_t i) noexcept {
  std::size_t end = i;
  for (;;) {
    if (end >= s.size()) break;
    if (static_cast<unsigned char>(s[end]) >= 0x80) {
      // 连续 UTF-8：内层跑完整段（每码点一次薄校验），不回外层做 8 字节块判定——
      // 否则纯中文消息会比原先逐码点实现更慢（实测 1 KB 中文 +72%）。
      bool bad = false;
      while (end < s.size() && static_cast<unsigned char>(s[end]) >= 0x80) {
        std::size_t len = 0;
        if (!Utf8Advance(s, end, &len)) {
          bad = true;
          break;
        }
        end += len;
      }
      if (bad) break;
      continue;
    }
    // ASCII：8 字节块整块跳过
    while (end + 8 <= s.size()) {
      std::uint64_t chunk = 0;
      std::memcpy(&chunk, s.data() + end, 8);
      if (JsonChunkNeedsEscape(chunk)) break;
      end += 8;
    }
    while (end < s.size()) {
      const unsigned char cb = static_cast<unsigned char>(s[end]);
      if (cb >= 0x80 || cb < 0x20 || cb == '"' || cb == '\\') break;
      ++end;
    }
    if (end >= s.size()) break;
    if (static_cast<unsigned char>(s[end]) < 0x80) break;  // 需转义的 ASCII，回主循环
  }
  if (end > i) {
    out->Append(s.substr(i, end - i));
    return end;
  }
  out->Append("\xEF\xBF\xBD");  // 首字节就是非法 UTF-8：U+FFFD + 前进 1 字节
  return i + 1;
}

void AppendJsonEscapedBody(Writer* out, std::string_view s) noexcept {
  static constexpr char kHex[] = "0123456789abcdef";
  std::size_t i = 0;
  while (i < s.size() && out->ok()) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    // 普通 ASCII 与所有高位字节（UTF-8 / 非法字节）都交给批处理函数：它返回时
    // 停在"需转义的 ASCII / 控制字符 / 非法码点"上，由下面处理一个码点再继续。
    if (c >= 0x20 && c != '"' && c != '\\') {
      i = AppendJsonPlainRun(out, s, i);
      continue;
    }
    switch (c) {
      case '"':
        out->Append("\\\"");
        break;
      case '\\':
        out->Append("\\\\");
        break;
      case '\b':
        out->Append("\\b");
        break;
      case '\f':
        out->Append("\\f");
        break;
      case '\n':
        out->Append("\\n");
        break;
      case '\r':
        out->Append("\\r");
        break;
      case '\t':
        out->Append("\\t");
        break;
      default: {
        char esc[6] = {'\\', 'u', '0', '0', kHex[(c >> 4) & 0xF], kHex[c & 0xF]};
        out->Append(std::string_view(esc, 6));
        break;
      }
    }
    ++i;
  }
}

void AppendJsonEscaped(Writer* out, std::string_view s) noexcept {
  out->Append('"');
  AppendJsonEscapedBody(out, s);
  out->Append('"');
}


void AppendDoubleText(Writer* out, double v) noexcept {
  if (std::isnan(v)) {
    out->Append("nan");
    return;
  }
  if (std::isinf(v)) {
    out->Append(v > 0 ? "inf" : "-inf");
    return;
  }
  char buf[64];
  const int n = std::snprintf(buf, sizeof(buf), "%.15g", v);
  if (n > 0) out->Append(std::string_view(buf, static_cast<std::size_t>(n)));
}

void AppendFieldValueText(Writer* out, const FieldValue& f, bool redact) noexcept {
  if (redact && IsSensitiveKey(f.key)) {
    out->Append("***");
    return;
  }
  switch (f.kind) {
    case ValueKind::kString:
      out->Append(f.text);
      break;
    case ValueKind::kErrorCode:
      if (!f.text.empty()) out->Append(f.text);
      else out->AppendInt(static_cast<long long>(static_cast<int>(f.i64)));
      break;
    case ValueKind::kTimeNs:
      if (!f.text.empty()) out->Append(f.text);
      else out->AppendUInt(f.u64);
      break;
    case ValueKind::kInt:
      if (!f.text.empty()) out->Append(f.text);
      else out->AppendInt(static_cast<long long>(f.i64));
      break;
    case ValueKind::kUint:
      if (!f.text.empty()) out->Append(f.text);
      else out->AppendUInt(f.u64);
      break;
    case ValueKind::kDouble:
      if (!f.text.empty()) out->Append(f.text);
      else AppendDoubleText(out, f.f64);
      break;
    case ValueKind::kBool:
      out->Append(f.text.empty() ? (f.b ? "true" : "false") : f.text);
      break;
  }
}

void AppendJsonFieldValue(Writer* out, const FieldValue& f, bool redact) noexcept {
  if (redact && IsSensitiveKey(f.key)) {
    AppendJsonEscaped(out, "***");
    return;
  }
  switch (f.kind) {
    case ValueKind::kInt:
      if (f.text.empty()) out->AppendInt(static_cast<long long>(f.i64));
      else out->Append(f.text);
      break;
    case ValueKind::kUint:
      if (f.text.empty()) out->AppendUInt(f.u64);
      else out->Append(f.text);
      break;
    case ValueKind::kDouble:
      if (f.text.empty()) AppendDoubleText(out, f.f64);
      else out->Append(f.text);
      break;
    case ValueKind::kBool:
      out->Append(f.text.empty() ? (f.b ? "true" : "false") : f.text);
      break;
    case ValueKind::kString:
      AppendJsonEscaped(out, f.text);
      break;
    case ValueKind::kErrorCode:
    case ValueKind::kTimeNs: {
      if (!f.text.empty()) {
        AppendJsonEscaped(out, f.text);
      } else {
        char buf[32];
        std::string_view sv;
        if (f.kind == ValueKind::kErrorCode) {
          const auto r = std::to_chars(buf, buf + sizeof(buf),
                                       static_cast<int>(f.i64));
          sv = std::string_view(buf, static_cast<std::size_t>(r.ptr - buf));
        } else {
          const auto r = std::to_chars(buf, buf + sizeof(buf), f.u64);
          sv = std::string_view(buf, static_cast<std::size_t>(r.ptr - buf));
        }
        AppendJsonEscaped(out, sv);
      }
      break;
    }
  }
}

const FieldValue* FindField(const Record& record, std::string_view key) noexcept {
  for (std::size_t i = record.fields.size(); i > 0; --i) {
    const FieldValue& f = record.fields[i - 1];
    if (f.key == key) return &f;
  }
  return nullptr;
}

// ---------------------------------------------------------------------------
// 时间格式化
// ---------------------------------------------------------------------------
int64_t DaysFromCivil(int y, unsigned m, unsigned d) noexcept {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

int64_t TimegmPortable(const std::tm& tm) noexcept {
  return DaysFromCivil(tm.tm_year + 1900, static_cast<unsigned>(tm.tm_mon + 1),
                       static_cast<unsigned>(tm.tm_mday)) *
             86400 +
         tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
}

bool FillTm(std::uint64_t timestamp_ns, TimeZone tz, std::tm* tm, std::uint64_t* nsec_out,
            int* offset_out) noexcept {
  const std::time_t secs = static_cast<std::time_t>(timestamp_ns / 1000000000ULL);
  *nsec_out = timestamp_ns % 1000000000ULL;
  // 大多数日志共享同一秒：缓存已换算好的 tm 与 UTC 偏移，避免每条日志都做
  // localtime_r / 时区偏移计算；跨秒或换时区时自动重算。
  struct TmCache {
    std::time_t secs = 0;
    TimeZone tz = TimeZone::kLocal;
    std::tm tm{};
    int offset = 0;
    bool valid = false;
  };
  thread_local TmCache cache;
  if (cache.valid && cache.secs == secs && cache.tz == tz) {
    *tm = cache.tm;
    *offset_out = cache.offset;
    return true;
  }
  std::tm local{};
#if defined(_WIN32)
  const errno_t rc = tz == TimeZone::kUtc ? ::gmtime_s(&local, &secs)
                                          : ::localtime_s(&local, &secs);
  if (rc != 0) return false;
#else
  if ((tz == TimeZone::kUtc ? ::gmtime_r(&secs, &local) : ::localtime_r(&secs, &local)) ==
      nullptr) {
    return false;
  }
#endif
  int offset = 0;
  if (tz != TimeZone::kUtc) {
    offset = static_cast<int>(TimegmPortable(local) - static_cast<int64_t>(secs));
  }
  cache.secs = secs;
  cache.tz = tz;
  cache.tm = local;
  cache.offset = offset;
  cache.valid = true;
  *tm = local;
  *offset_out = offset;
  return true;
}

void AppendPaddedUnsigned(Writer* out, unsigned value, int width, char pad = '0') noexcept {
  // 一次 Append 完成补位与数字：先本地拼好 "000123" 再整体拷贝，避免每个补位字符
  // 各走一次 Writer::Append（每次都有容量/上限检查）。
  char buf[32];
  int n = 0;
  char rev[16];
  int rn = 0;
  if (value == 0) {
    rev[rn++] = '0';
  } else {
    while (value > 0 && rn < 16) {
      rev[rn++] = static_cast<char>('0' + value % 10);
      value /= 10;
    }
  }
  while (width > rn && n < 32) {
    buf[n++] = pad;
    --width;
  }
  while (rn > 0 && n < 32) buf[n++] = rev[--rn];
  out->Append(std::string_view(buf, static_cast<std::size_t>(n)));
}

int DigitsForPrecision(TimestampPrecision p) noexcept { return static_cast<int>(p); }

void AppendFraction(Writer* out, std::uint64_t nsec, int digits) noexcept {
  if (digits <= 0) return;
  if (digits > 9) digits = 9;
  // 3 位毫秒是绝对热点：一次写入三字节，省去除法后的又一轮十进制拆解。
  if (digits == 3) {
    const std::uint32_t ms = static_cast<std::uint32_t>(nsec / 1000000ULL);
    char buf[3];
    buf[0] = static_cast<char>('0' + ms / 100);
    buf[1] = static_cast<char>('0' + (ms / 10) % 10);
    buf[2] = static_cast<char>('0' + ms % 10);
    out->Append(std::string_view(buf, 3));
    return;
  }
  static constexpr std::uint32_t kPow10[] = {1,      10,      100,      1000,     10000,
                                             100000, 1000000, 10000000, 100000000};
  const std::uint32_t scaled =
      static_cast<std::uint32_t>(nsec / kPow10[9 - digits]);
  AppendPaddedUnsigned(out, scaled, digits);
}

void AppendOffset(Writer* out, int offset_seconds, bool colon) noexcept {
  const char sign = offset_seconds < 0 ? '-' : '+';
  int abs_off = offset_seconds < 0 ? -offset_seconds : offset_seconds;
  const int hours = abs_off / 3600;
  const int minutes = (abs_off % 3600) / 60;
  char buf[8];
  buf[0] = sign;
  buf[1] = static_cast<char>('0' + (hours / 10) % 10);
  buf[2] = static_cast<char>('0' + hours % 10);
  if (colon) {
    buf[3] = ':';
    buf[4] = static_cast<char>('0' + (minutes / 10) % 10);
    buf[5] = static_cast<char>('0' + minutes % 10);
    out->Append(std::string_view(buf, 6));
  } else {
    buf[3] = static_cast<char>('0' + (minutes / 10) % 10);
    buf[4] = static_cast<char>('0' + minutes % 10);
    out->Append(std::string_view(buf, 5));
  }
}

void FormatTimeWithSpec(Writer* out, const std::tm& tm, std::uint64_t nsec, int offset_seconds,
                        TimestampPrecision precision, std::string_view fmt) noexcept {
  static constexpr const char* kShortMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  static constexpr const char* kLongMonths[] = {"January", "February", "March", "April",
                                                "May",     "June",     "July",    "August",
                                                "September", "October", "November", "December"};
  static constexpr const char* kShortDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static constexpr const char* kLongDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday",
                                              "Thursday", "Friday", "Saturday"};
  for (std::size_t i = 0; i < fmt.size() && out->ok(); ++i) {
    if (fmt[i] != '%') {
      out->Append(fmt[i]);
      continue;
    }
    if (i + 1 >= fmt.size()) {
      out->Append('%');
      break;
    }
    ++i;
    int explicit_digits = 0;
    if (fmt[i] >= '1' && fmt[i] <= '9' && i + 1 < fmt.size() && fmt[i + 1] == 'f') {
      explicit_digits = fmt[i] - '0';
      ++i;
      AppendFraction(out, nsec, explicit_digits);
      continue;
    }
    const char c = fmt[i];
    switch (c) {
      case '%':
        out->Append('%');
        break;
      case 'Y':
        AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_year + 1900), 4);
        break;
      case 'y':
        AppendPaddedUnsigned(out, static_cast<unsigned>((tm.tm_year + 1900) % 100), 2);
        break;
      case 'm':
        AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_mon + 1), 2);
        break;
      case 'd':
        AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_mday), 2);
        break;
      case 'e':
        AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_mday), 2, ' ');
        break;
      case 'H':
        AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_hour), 2);
        break;
      case 'M':
        AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_min), 2);
        break;
      case 'S':
        AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_sec), 2);
        break;
      case 'j':
        AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_yday + 1), 3);
        break;
      case 'z':
        AppendOffset(out, offset_seconds, false);
        break;
      case 'Z':
        if (offset_seconds == 0) {
          out->Append("UTC");
        } else {
          out->Append("LOCAL");
        }
        break;
      case 'b':
        out->Append(kShortMonths[std::clamp(tm.tm_mon, 0, 11)]);
        break;
      case 'B':
        out->Append(kLongMonths[std::clamp(tm.tm_mon, 0, 11)]);
        break;
      case 'a':
        out->Append(kShortDays[std::clamp(tm.tm_wday, 0, 6)]);
        break;
      case 'A':
        out->Append(kLongDays[std::clamp(tm.tm_wday, 0, 6)]);
        break;
      case 'p':
        out->Append(tm.tm_hour < 12 ? "AM" : "PM");
        break;
      case 'I': {
        int h = tm.tm_hour % 12;
        if (h == 0) h = 12;
        AppendPaddedUnsigned(out, static_cast<unsigned>(h), 2);
        break;
      }
      case 's': {
        const int64_t epoch = TimegmPortable(tm) - offset_seconds;
        out->AppendInt(static_cast<long long>(epoch));
        break;
      }
      case 'f':
        AppendFraction(out, nsec, DigitsForPrecision(precision));
        break;
      default:
        out->Append('%');
        out->Append(c);
        break;
    }
  }
}

/// `short_keys` 用的紧凑时间戳：`YYYYMMDDTHHMMSS(.fff)(Z|±HHMM)`，比 RFC3339 少 8–9 个
/// 分隔符字节，仍是 ISO 8601 basic 形式、可按字典序排序。
void AppendTimestampCompact(Writer* out, std::uint64_t timestamp_ns, TimeZone tz,
                            TimestampPrecision precision) noexcept {
  std::tm tm{};
  std::uint64_t nsec = 0;
  int offset = 0;
  if (!FillTm(timestamp_ns, tz, &tm, &nsec, &offset)) {
    out->Append("0");
    return;
  }
  AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_year + 1900), 4);
  AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_mon + 1), 2);
  AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_mday), 2);
  out->Append('T');
  AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_hour), 2);
  AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_min), 2);
  AppendPaddedUnsigned(out, static_cast<unsigned>(tm.tm_sec), 2);
  const int digits = DigitsForPrecision(precision);
  if (digits > 0) {
    out->Append('.');
    AppendFraction(out, nsec, digits);
  }
  if (offset == 0 && tz == TimeZone::kUtc) {
    out->Append('Z');
    return;
  }
  const int abs_off = offset < 0 ? -offset : offset;
  out->Append(offset < 0 ? '-' : '+');
  AppendPaddedUnsigned(out, static_cast<unsigned>(abs_off / 3600), 2);
  AppendPaddedUnsigned(out, static_cast<unsigned>((abs_off % 3600) / 60), 2);
}

void AppendTimestamp(Writer* out, std::uint64_t timestamp_ns, TimeZone tz,
                     TimestampPrecision precision, std::string_view spec) noexcept {
  if (spec == "unix") {
    out->AppendUInt(timestamp_ns / 1000000000ULL);
    return;
  }
  if (spec == "unix_ms") {
    out->AppendUInt(timestamp_ns / 1000000ULL);
    return;
  }
  if (spec == "unix_us") {
    out->AppendUInt(timestamp_ns / 1000ULL);
    return;
  }
  if (spec == "unix_ns") {
    out->AppendUInt(timestamp_ns);
    return;
  }
  std::tm tm{};
  std::uint64_t nsec = 0;
  int offset = 0;
  if (!FillTm(timestamp_ns, tz, &tm, &nsec, &offset)) {
    out->Append("0");
    return;
  }
  if (!spec.empty() && spec.rfind("rfc3339", 0) == 0) {
    int digits = DigitsForPrecision(precision);
    if (spec == "rfc3339ms") digits = 3;
    else if (spec == "rfc3339us") digits = 6;
    else if (spec == "rfc3339ns") digits = 9;
    else if (spec == "rfc3339") digits = DigitsForPrecision(precision);
    // 秒级前缀 `YYYY-MM-DDTHH:MM:SS` 按秒缓存，避免高频 JSON 日志每条重跑 strftime 循环。
    struct RfcPrefixCache {
      std::uint64_t secs = ~std::uint64_t{0};
      TimeZone tz = TimeZone::kLocal;
      char buf[24];
      std::size_t len = 0;
    };
    thread_local RfcPrefixCache rfc_cache;
    const std::uint64_t secs = timestamp_ns / 1000000000ULL;
    if (rfc_cache.secs != secs || rfc_cache.tz != tz) {
      Writer pw(std::span<char>(rfc_cache.buf, sizeof(rfc_cache.buf)), sizeof(rfc_cache.buf),
                false);
      AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_year + 1900), 4);
      pw.Append('-');
      AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_mon + 1), 2);
      pw.Append('-');
      AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_mday), 2);
      pw.Append('T');
      AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_hour), 2);
      pw.Append(':');
      AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_min), 2);
      pw.Append(':');
      AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_sec), 2);
      rfc_cache.len = pw.size();
      rfc_cache.secs = secs;
      rfc_cache.tz = tz;
    }
    out->Append(std::string_view(rfc_cache.buf, rfc_cache.len));
    if (digits > 0) {
      out->Append('.');
      AppendFraction(out, nsec, digits);
    }
    AppendOffset(out, offset, true);
    return;
  }
  if (!spec.empty()) {
    FormatTimeWithSpec(out, tm, nsec, offset, precision, spec);
    return;
  }
  // 默认：按秒缓存 `YYYY-MM-DD HH:MM:SS` 前缀，再追加小数与偏移；高吞吐场景
  // 同一秒内每条日志只做一次 O(1) 拷贝 + 小数转换。
  struct DatePrefixCache {
    std::uint64_t secs = ~std::uint64_t{0};
    TimeZone tz = TimeZone::kLocal;
    char buf[40];
    std::size_t len = 0;
  };
  thread_local DatePrefixCache date_cache;
  const std::uint64_t secs = timestamp_ns / 1000000000ULL;
  if (date_cache.secs != secs || date_cache.tz != tz) {
    Writer pw(std::span<char>(date_cache.buf, sizeof(date_cache.buf)), sizeof(date_cache.buf),
              false);
    FormatTimeWithSpec(&pw, tm, nsec, offset, precision, "%Y-%m-%d %H:%M:%S");
    if (!pw.overflow()) {
      date_cache.len = pw.size();
      date_cache.secs = secs;
      date_cache.tz = tz;
    } else {
      FormatTimeWithSpec(out, tm, nsec, offset, precision, "%Y-%m-%d %H:%M:%S");
      date_cache.secs = ~std::uint64_t{0};
    }
  }
  if (date_cache.secs == secs && date_cache.tz == tz) {
    out->Append(std::string_view(date_cache.buf, date_cache.len));
  }
  const int digits = DigitsForPrecision(precision);
  if (digits > 0) {
    out->Append('.');
    AppendFraction(out, nsec, digits);
  }
  AppendOffset(out, offset, false);
}

// 默认模板时间戳专用快路径：`%Y-%m-%d %H:%M:%S.%3f`。
// 时间前缀按秒缓存，分数秒直接写 3 位数字，避免逐字符 strftime 解释与循环补零。
bool AppendDefaultFastTimestamp(Writer* out, std::uint64_t timestamp_ns, TimeZone tz) noexcept {
  struct PrefixCache {
    std::uint64_t secs = ~std::uint64_t{0};
    TimeZone tz = TimeZone::kLocal;
    char buf[24];
    std::size_t len = 0;
  };
  thread_local PrefixCache cache;
  const std::uint64_t secs = timestamp_ns / 1000000000ULL;
  if (cache.secs != secs || cache.tz != tz) {
    // `FillTm` 只在秒边界变化时执行：秒内每条记录只需复制一次已渲染的
    // "YYYY-MM-DD HH:MM:SS" 前缀（缓存 24 字节），省掉逐条的 tm 结构拷贝。
    std::tm tm{};
    std::uint64_t ignored_nsec = 0;
    int offset = 0;
    if (!FillTm(timestamp_ns, tz, &tm, &ignored_nsec, &offset)) {
      out->Append("0");
      return false;
    }
    Writer pw(std::span<char>(cache.buf, sizeof(cache.buf)), sizeof(cache.buf), false);
    AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_year + 1900), 4);
    pw.Append('-');
    AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_mon + 1), 2);
    pw.Append('-');
    AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_mday), 2);
    pw.Append(' ');
    AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_hour), 2);
    pw.Append(':');
    AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_min), 2);
    pw.Append(':');
    AppendPaddedUnsigned(&pw, static_cast<unsigned>(tm.tm_sec), 2);
    cache.len = pw.size();
    cache.secs = secs;
    cache.tz = tz;
  }
  out->Append(std::string_view(cache.buf, cache.len));
  out->Append('.');
  const unsigned ms = static_cast<unsigned>((timestamp_ns % 1000000000ULL) / 1000000ULL);
  char frac[3];
  frac[0] = static_cast<char>('0' + ms / 100);
  frac[1] = static_cast<char>('0' + (ms / 10) % 10);
  frac[2] = static_cast<char>('0' + ms % 10);
  out->Append(std::string_view(frac, 3));
  return true;
}

void AppendDefaultFastRecordRaw(Writer* out, Level level, std::uint64_t timestamp_ns,
                                std::string_view tag, std::string_view message,
                                TimeZone tz) noexcept {
  AppendDefaultFastTimestamp(out, timestamp_ns, tz);
  out->Append(" [");
  out->Append(LevelName(level));
  out->Append("] [");
  out->Append(tag);
  out->Append("] ");
  out->Append(message);
}

void AppendDefaultFastRecord(Writer* out, const Record& record, TimeZone tz) noexcept {
  AppendDefaultFastRecordRaw(out, record.level, record.timestamp_ns,
                             record.tag == nullptr ? std::string_view{}
                                                   : std::string_view(record.tag),
                             record.message, tz);
}

// ---------------------------------------------------------------------------
// 模板编译与字段渲染
// ---------------------------------------------------------------------------
enum class FieldId : std::uint8_t {
  kTimestamp,
  kLevel,
  kLevelShort,
  kSeverityNumber,
  kLogger,
  kTag,
  kMessage,
  kTraceId,
  kSpanId,
  kParentSpanId,
  kRequestId,
  kNodeId,
  kService,
  kEnv,
  kHost,
  kFile,
  kLine,
  kFunction,
  kSource,
  kThread,
  kTid,
  kPid,
  kProcess,
  kCoroutine,
  kError,
  kKv,
  kCustom,
};

FieldId CanonicalField(std::string_view name) noexcept {
  if (name == "timestamp" || name == "time" || name == "ts") return FieldId::kTimestamp;
  if (name == "level" || name == "lvl") return FieldId::kLevel;
  if (name == "level_short") return FieldId::kLevelShort;
  if (name == "severity_number") return FieldId::kSeverityNumber;
  if (name == "logger" || name == "logger_name") return FieldId::kLogger;
  if (name == "tag" || name == "module") return FieldId::kTag;
  if (name == "message" || name == "msg" || name == "body") return FieldId::kMessage;
  if (name == "trace_id" || name == "trace" || name == "traceId") return FieldId::kTraceId;
  if (name == "span_id" || name == "span" || name == "spanId") return FieldId::kSpanId;
  if (name == "parent_span_id" || name == "parentSpanId") return FieldId::kParentSpanId;
  if (name == "request_id" || name == "requestId") return FieldId::kRequestId;
  if (name == "node_id" || name == "nodeId") return FieldId::kNodeId;
  if (name == "service" || name == "service_name") return FieldId::kService;
  if (name == "env") return FieldId::kEnv;
  if (name == "host") return FieldId::kHost;
  if (name == "file") return FieldId::kFile;
  if (name == "line") return FieldId::kLine;
  if (name == "function" || name == "func") return FieldId::kFunction;
  if (name == "source" || name == "caller" || name == "loc") return FieldId::kSource;
  if (name == "thread" || name == "thread_name") return FieldId::kThread;
  if (name == "tid" || name == "thread_id") return FieldId::kTid;
  if (name == "pid") return FieldId::kPid;
  if (name == "process" || name == "proc" || name == "process_name") return FieldId::kProcess;
  if (name == "coroutine") return FieldId::kCoroutine;
  if (name == "error" || name == "err") return FieldId::kError;
  if (name == "kv" || name == "fields") return FieldId::kKv;
  return FieldId::kCustom;
}

struct FieldSpec {
  enum class Align : std::uint8_t { kLeft = 0, kRight, kCenter };
  Align align = Align::kLeft;
  int width = 0;
  int precision = -1;
  bool lower = false;
  bool upper = false;
  bool short_flag = false;
  bool full = false;
  bool json = false;
  bool color = false;
  bool error_name = false;
  bool has_default = false;
  std::string default_value;
  std::string time_format;
  std::string kv_key;
};

struct Segment {
  bool is_field = false;
  std::string literal;
  std::string name;
  FieldId id = FieldId::kCustom;
  FieldSpec spec;
};

struct CompiledTemplate {
  std::vector<Segment> segments;
  std::string pattern;
};

Result<std::shared_ptr<CompiledTemplate>> Compile(std::string_view pattern) {
  auto compiled = std::make_shared<CompiledTemplate>();
  compiled->pattern = std::string(pattern);
  std::string literal;
  auto flush_literal = [&]() {
    if (!literal.empty()) {
      Segment seg;
      seg.is_field = false;
      seg.literal = std::move(literal);
      compiled->segments.push_back(std::move(seg));
      literal.clear();
    }
  };
  std::size_t i = 0;
  while (i < pattern.size()) {
    const char c = pattern[i];
    if (c == '{') {
      if (i + 1 < pattern.size() && pattern[i + 1] == '{') {
        literal.push_back('{');
        i += 2;
        continue;
      }
      flush_literal();
      const std::size_t close = pattern.find('}', i + 1);
      if (close == std::string_view::npos) return uvpp::Error(UV_EINVAL);
      const std::string_view body = pattern.substr(i + 1, close - i - 1);
      if (body.empty() || body.find('{') != std::string_view::npos) return uvpp::Error(UV_EINVAL);
      Segment seg;
      seg.is_field = true;
      const std::size_t colon = body.find(':');
      const std::string_view name = colon == std::string_view::npos ? body : body.substr(0, colon);
      const std::string_view raw_spec = colon == std::string_view::npos ? std::string_view{}
                                                                         : body.substr(colon + 1);
      if (name.empty()) return uvpp::Error(UV_EINVAL);
      if (!((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z') ||
            name[0] == '_')) {
        return uvpp::Error(UV_EINVAL);
      }
      for (char nc : name) {
        const bool ok = (nc >= 'A' && nc <= 'Z') || (nc >= 'a' && nc <= 'z') ||
                        (nc >= '0' && nc <= '9') || nc == '_' || nc == '.';
        if (!ok) return uvpp::Error(UV_EINVAL);
      }
      seg.name = std::string(name);
      seg.id = CanonicalField(name);
      FieldSpec spec;
      if (seg.id == FieldId::kTimestamp) {
        spec.time_format = std::string(raw_spec);
      } else if (!raw_spec.empty()) {
        std::size_t pos = 0;
        while (pos <= raw_spec.size()) {
          const std::size_t next = raw_spec.find(':', pos);
          const std::string_view tok = raw_spec.substr(
              pos, next == std::string_view::npos ? raw_spec.size() - pos : next - pos);
          if (tok.empty()) return uvpp::Error(UV_EINVAL);
          if (tok == "lower") {
            spec.lower = true;
          } else if (tok == "upper") {
            spec.upper = true;
          } else if (tok == "short") {
            spec.short_flag = true;
          } else if (tok == "full") {
            spec.full = true;
          } else if (tok == "json") {
            spec.json = true;
          } else if (tok == "color") {
            spec.color = true;
          } else if (tok == "name" && seg.id == FieldId::kError) {
            spec.error_name = true;
          } else if (tok == "-") {
            spec.has_default = true;
            spec.default_value = "-";
          } else if (tok[0] == '.') {
            if (tok.size() == 1) return uvpp::Error(UV_EINVAL);
            int n = 0;
            for (std::size_t k = 1; k < tok.size(); ++k) {
              if (tok[k] < '0' || tok[k] > '9') return uvpp::Error(UV_EINVAL);
              n = n * 10 + (tok[k] - '0');
            }
            spec.precision = n;
          } else if (tok[0] == '<' || tok[0] == '>' || tok[0] == '^') {
            spec.align = tok[0] == '<' ? FieldSpec::Align::kLeft
                                       : (tok[0] == '>' ? FieldSpec::Align::kRight
                                                        : FieldSpec::Align::kCenter);
            int n = 0;
            for (std::size_t k = 1; k < tok.size(); ++k) {
              if (tok[k] < '0' || tok[k] > '9') return uvpp::Error(UV_EINVAL);
              n = n * 10 + (tok[k] - '0');
            }
            if (tok.size() == 1) return uvpp::Error(UV_EINVAL);
            spec.width = n;
          } else if (seg.id == FieldId::kKv) {
            spec.kv_key = std::string(tok);
          } else {
            return uvpp::Error(UV_EINVAL);
          }
          if (next == std::string_view::npos) break;
          pos = next + 1;
        }
      }
      seg.spec = std::move(spec);
      compiled->segments.push_back(std::move(seg));
      i = close + 1;
      continue;
    }
    if (c == '}') {
      if (i + 1 < pattern.size() && pattern[i + 1] == '}') {
        literal.push_back('}');
        i += 2;
        continue;
      }
      return uvpp::Error(UV_EINVAL);
    }
    literal.push_back(c);
    ++i;
  }
  flush_literal();
  return compiled;
}

void AppendTransformed(Writer* out, std::string_view s, bool lower, bool upper) noexcept {
  if (!lower && !upper) {
    out->Append(s);
    return;
  }
  auto convert = [lower, upper](char c) noexcept {
    if (lower && c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (upper && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return c;
  };
  char stack[256];
  if (s.size() <= sizeof(stack)) {
    for (std::size_t i = 0; i < s.size(); ++i) stack[i] = convert(s[i]);
    out->Append(std::string_view(stack, s.size()));
    return;
  }
  for (char c : s) out->Append(convert(c));
}

void AppendEscapedNewlines(Writer* out, std::string_view s) noexcept {
  std::size_t start = 0;
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '\n' && s[i] != '\r') continue;
    if (i > start) out->Append(s.substr(start, i - start));
    out->Append(s[i] == '\n' ? "\\n" : "\\r");
    start = i + 1;
  }
  if (start < s.size()) out->Append(s.substr(start));
}

void RenderFieldTo(Writer* out, const Record& record, const Segment& seg,
                   const TextFormatterOptions& opt) noexcept {
  const FieldSpec& spec = seg.spec;
  switch (seg.id) {
    case FieldId::kTimestamp:
      AppendTimestamp(out, record.timestamp_ns, opt.timezone, opt.precision, spec.time_format);
      return;
    case FieldId::kLevel: {
      if (spec.short_flag) {
        AppendTransformed(out, LevelShortName(record.level), spec.lower, spec.upper);
      } else {
        AppendTransformed(out, LevelName(record.level), spec.lower, spec.upper);
      }
      return;
    }
    case FieldId::kLevelShort:
      out->Append(LevelShortName(record.level));
      return;
    case FieldId::kSeverityNumber:
      out->AppendInt(SeverityNumber(record.level));
      return;
    case FieldId::kLogger:
      out->Append(record.logger_name);
      return;
    case FieldId::kTag:
      AppendTransformed(out, record.tag == nullptr ? std::string_view{} : std::string_view(record.tag),
                        spec.lower, spec.upper);
      return;
    case FieldId::kMessage:
      if (spec.json) {
        AppendJsonEscapedBody(out, record.message);
      } else if (opt.escape_newlines) {
        AppendEscapedNewlines(out, record.message);
      } else {
        out->Append(record.message);
      }
      return;
    case FieldId::kTraceId: {
      if (!record.trace_id.valid()) {
        if (spec.has_default) out->Append(spec.default_value);
        else out->Append("-");
        return;
      }
      char trace_hex[32];
      std::string_view sv = HexTraceIdInto(trace_hex, record.trace_id);
      if (spec.short_flag && sv.size() > 8) sv.remove_prefix(sv.size() - 8);
      out->Append(sv);
      return;
    }
    case FieldId::kSpanId: {
      std::string_view sv = record.span_id;
      if (spec.short_flag && sv.size() > 8) sv.remove_prefix(sv.size() - 8);
      if (sv.empty() && spec.has_default) out->Append(spec.default_value);
      else out->Append(sv);
      return;
    }
    case FieldId::kParentSpanId: {
      std::string_view sv = record.parent_span_id;
      if (spec.short_flag && sv.size() > 8) sv.remove_prefix(sv.size() - 8);
      if (sv.empty() && spec.has_default) out->Append(spec.default_value);
      else out->Append(sv);
      return;
    }
    case FieldId::kRequestId:
      if (record.request_id.empty() && spec.has_default) out->Append(spec.default_value);
      else out->Append(record.request_id);
      return;
    case FieldId::kNodeId:
      if (record.node_id.empty() && spec.has_default) out->Append(spec.default_value);
      else out->Append(record.node_id);
      return;
    case FieldId::kService:
      out->Append(record.service_name);
      return;
    case FieldId::kEnv:
      out->Append(record.env);
      return;
    case FieldId::kHost:
      out->Append(record.host);
      return;
    case FieldId::kFile: {
      if (record.source.file == nullptr) return;
      std::string_view file(record.source.file);
      out->Append(spec.full ? file : Basename(file));
      return;
    }
    case FieldId::kLine:
      if (record.source.file != nullptr) out->AppendUInt(record.source.line);
      return;
    case FieldId::kFunction:
      if (record.source.function != nullptr) out->Append(record.source.function);
      return;
    case FieldId::kSource: {
      if (record.source.file == nullptr) return;
      out->Append(Basename(record.source.file));
      out->Append(':');
      out->AppendUInt(record.source.line);
      return;
    }
    case FieldId::kThread:
      out->AppendUInt(record.thread_id);
      return;
    case FieldId::kTid:
      if (spec.upper) out->AppendHexUInt(record.thread_id, true);
      else out->AppendUInt(record.thread_id);
      return;
    case FieldId::kPid:
      out->AppendUInt(record.process_id);
      return;
    case FieldId::kProcess:
      AppendTransformed(out, record.process_name, spec.lower, spec.upper);
      return;
    case FieldId::kCoroutine:
      out->AppendUInt(record.coroutine_id);
      return;
    case FieldId::kError: {
      if (record.error_code == 0) return;
      if (spec.error_name && record.error_code < 0) {
        const char* name = uv_err_name(record.error_code);
        if (name != nullptr && name[0] != '\0') {
          out->Append(name);
          return;
        }
      }
      out->AppendInt(record.error_code);
      return;
    }
    case FieldId::kKv: {
      if (!spec.kv_key.empty()) {
        const FieldValue* f = FindField(record, spec.kv_key);
        if (f == nullptr) {
          if (spec.has_default) out->Append(spec.default_value);
        } else {
          AppendFieldValueText(out, *f, opt.redact_sensitive);
        }
        return;
      }
      if (spec.json) {
        out->Append('{');
        bool first = true;
        for (const FieldValue& f : record.fields) {
          if (!first) out->Append(',');
          first = false;
          AppendJsonEscaped(out, f.key);
          out->Append(':');
          AppendJsonFieldValue(out, f, opt.redact_sensitive);
        }
        out->Append('}');
        return;
      }
      bool first = true;
      for (const FieldValue& f : record.fields) {
        if (!first) out->Append(' ');
        first = false;
        out->Append(f.key);
        out->Append('=');
        AppendFieldValueText(out, f, opt.redact_sensitive);
      }
      return;
    }
    case FieldId::kCustom: {
      const FieldValue* f = FindField(record, seg.name);
      if (f == nullptr) {
        if (spec.has_default) out->Append(spec.default_value);
      } else {
        AppendFieldValueText(out, *f, opt.redact_sensitive);
      }
      return;
    }
  }
}

void AppendStyledView(Writer* out, std::string_view text, const FieldSpec& spec,
                      bool color_allowed, bool is_level, Level level) noexcept {
  if (spec.precision >= 0 && static_cast<std::size_t>(spec.precision) < text.size()) {
    std::size_t cut = static_cast<std::size_t>(spec.precision);
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
    text = text.substr(0, cut);
  }
  const std::size_t pad =
      spec.width > static_cast<int>(text.size())
          ? static_cast<std::size_t>(spec.width) - text.size()
          : 0;
  const std::size_t left = spec.align == FieldSpec::Align::kLeft
                               ? 0
                               : (spec.align == FieldSpec::Align::kRight ? pad : pad / 2);
  const std::size_t right = pad - left;
  for (std::size_t i = 0; i < left; ++i) out->Append(' ');
  const bool use_color = color_allowed && spec.color && is_level;
  if (use_color) {
    const char* code = "\x1b[37m";
    switch (level) {
      case Level::kTrace: code = "\x1b[90m"; break;
      case Level::kDebug: code = "\x1b[36m"; break;
      case Level::kInfo: code = "\x1b[32m"; break;
      case Level::kWarn: code = "\x1b[33m"; break;
      case Level::kError: code = "\x1b[31m"; break;
      case Level::kFatal: code = "\x1b[1;31m"; break;
    }
    out->Append(code);
    out->Append(text);
    out->Append("\x1b[0m");
  } else {
    out->Append(text);
  }
  for (std::size_t i = 0; i < right; ++i) out->Append(' ');
}

struct RenderScratch {
  static constexpr std::size_t kInlineBytes = 512;
  char inline_buf[kInlineBytes];
  std::vector<char> heap;
  char* data() noexcept { return heap.empty() ? inline_buf : heap.data(); }
  std::size_t capacity() const noexcept {
    return heap.empty() ? kInlineBytes : heap.size();
  }
  void Grow() {
    const std::size_t next = capacity() * 2;
    heap.resize(next);
  }
};

void AppendJsonKey(Writer* out, std::string_view key, bool* first) noexcept {
  if (!*first) out->Append(',');
  *first = false;
  AppendJsonEscaped(out, key);
  out->Append(':');
}

/// 级别与 severity_number 的固定组合块（省掉键、级别名与数字三次单独追加）。
inline const char* JsonLevelBlock(Level level) noexcept {
  switch (level) {
    case Level::kTrace: return ",\"level\":\"TRACE\",\"severity_number\":1";
    case Level::kDebug: return ",\"level\":\"DEBUG\",\"severity_number\":5";
    case Level::kInfo: return ",\"level\":\"INFO\",\"severity_number\":9";
    case Level::kWarn: return ",\"level\":\"WARN\",\"severity_number\":13";
    case Level::kError: return ",\"level\":\"ERROR\",\"severity_number\":17";
    case Level::kFatal: return ",\"level\":\"FATAL\",\"severity_number\":21";
  }
  return ",\"level\":\"INFO\",\"severity_number\":9";
}

/// `short_keys` 的单字母级别块（`,"l":"I"`）：省掉 3–4 字节键名与整段级别名。
inline const char* JsonLevelShortBlock(Level level) noexcept {
  switch (level) {
    case Level::kTrace: return ",\"l\":\"T\"";
    case Level::kDebug: return ",\"l\":\"D\"";
    case Level::kInfo: return ",\"l\":\"I\"";
    case Level::kWarn: return ",\"l\":\"W\"";
    case Level::kError: return ",\"l\":\"E\"";
    case Level::kFatal: return ",\"l\":\"F\"";
  }
  return ",\"l\":\"I\"";
}

/// `drop_severity_number` 时只要可读级别（省掉 `"severity_number":N` 这一段）。
inline const char* JsonLevelOnlyBlock(Level level) noexcept {
  switch (level) {
    case Level::kTrace: return ",\"level\":\"TRACE\"";
    case Level::kDebug: return ",\"level\":\"DEBUG\"";
    case Level::kInfo: return ",\"level\":\"INFO\"";
    case Level::kWarn: return ",\"level\":\"WARN\"";
    case Level::kError: return ",\"level\":\"ERROR\"";
    case Level::kFatal: return ",\"level\":\"FATAL\"";
  }
  return ",\"level\":\"INFO\"";
}

/// `minimal` 且无任何 attributes 时的整行前缀：`{"timestamp":"<ts>","level":"X","tag":"<tag>","message":"`。
/// 秒级内 level 与 tag 通常恒定，整段按 (秒, 时区, 精度, level, tag 内容) 缓存后一次拷贝，
/// 让每条记录从 6 次小 Append 收敛成“一次前缀 + message + 一次结尾”。
struct JsonHeadCache {
  std::uint64_t secs = ~std::uint64_t{0};
  TimeZone tz = TimeZone::kLocal;
  TimestampPrecision precision = TimestampPrecision::kMilliseconds;
  Level level = Level::kInfo;
  char tag[64];
  std::size_t tag_len = 0;
  char buf[224];
  std::size_t len = 0;
  bool short_keys = false;
  bool valid = false;
};
inline UVPP_LOG_TLS thread_local JsonHeadCache g_json_head;

inline std::string_view JsonMinimalHead(Level level, std::string_view tag, bool include_empty,
                                        std::uint64_t timestamp_ns, TimeZone tz,
                                        TimestampPrecision precision,
                                        bool short_keys) noexcept {
  JsonHeadCache& c = g_json_head;
  const std::uint64_t secs = timestamp_ns / 1000000000ULL;
  if (c.valid && c.secs == secs && c.tz == tz && c.precision == precision &&
      c.level == level && c.short_keys == short_keys && c.tag_len == tag.size() &&
      std::memcmp(c.tag, tag.data(), tag.size()) == 0) {
    return std::string_view(c.buf, c.len);
  }
  Writer pw(std::span<char>(c.buf, sizeof(c.buf)), sizeof(c.buf), false);
  if (short_keys) {
    pw.Append("{\"t\":\"");
    AppendTimestampCompact(&pw, timestamp_ns, tz, precision);
    pw.Append('"');
    pw.Append(JsonLevelShortBlock(level));
    if (!tag.empty() || include_empty) {
      pw.Append(",\"g\":");
      AppendJsonEscaped(&pw, tag);
    }
    pw.Append(",\"m\":\"");
  } else {
    pw.Append("{\"timestamp\":\"");
    AppendTimestamp(&pw, timestamp_ns, tz, precision, "rfc3339");
    pw.Append('"');
    pw.Append(JsonLevelOnlyBlock(level));
    if (!tag.empty() || include_empty) {
      pw.Append(",\"tag\":");
      AppendJsonEscaped(&pw, tag);
    }
    pw.Append(",\"message\":\"");
  }
  if (!pw.ok()) {
    c.valid = false;
    return std::string_view{};
  }
  c.secs = secs;
  c.tz = tz;
  c.precision = precision;
  c.level = level;
  c.short_keys = short_keys;
  c.tag_len = tag.size();
  std::memcpy(c.tag, tag.data(), tag.size());
  c.len = pw.size();
  c.valid = true;
  return std::string_view(c.buf, c.len);
}

/// 同一线程内恒定不变的尾部块 `"pid":N,"process":"X","tid":M`。
/// 这些值在一条日志之间完全稳定，按 (pid, tid, 进程名) 缓存整段字符串，
/// 避免每条日志重复 to_chars 与进程名转义扫描。
struct JsonTailConst {
  std::uint32_t pid = 0;
  std::uint64_t tid = 0;
  const char* process = nullptr;
  std::size_t process_size = 0;
  bool include_empty = false;
  bool valid = false;
  char buf[192];
  std::size_t len = 0;
};
inline UVPP_LOG_TLS thread_local JsonTailConst g_json_tail;

inline std::string_view JsonTailBlock(Writer* scratch, std::uint32_t pid, std::uint64_t tid,
                                      std::string_view process, bool include_empty) noexcept {
  JsonTailConst& c = g_json_tail;
  const char* process_data = process.empty() ? nullptr : process.data();
  if (__builtin_expect(c.valid && c.pid == pid && c.tid == tid && c.process == process_data &&
                           c.process_size == process.size() &&
                           c.include_empty == include_empty,
                       1)) {
    return std::string_view(c.buf, c.len);
  }
  char* const base = c.buf;
  Writer w(std::span<char>(base, sizeof(c.buf)), sizeof(c.buf), false);
  w.Append(",\"pid\":");
  w.AppendUInt(pid);
  if (!process.empty() || include_empty) {
    w.Append(",\"process\":\"");
    w.Append(process);
    w.Append('"');
  }
  w.Append(",\"tid\":");
  w.AppendUInt(tid);
  if (w.ok()) {
    c.len = w.size();
    c.pid = pid;
    c.tid = tid;
    c.process = process_data;
    c.process_size = process.size();
    c.include_empty = include_empty;
    c.valid = true;
    return std::string_view(c.buf, c.len);
  }
  c.valid = false;
  scratch->Append(",\"pid\":");
  scratch->AppendUInt(pid);
  if (!process.empty() || include_empty) {
    scratch->Append(",\"process\":\"");
    scratch->Append(process);
    scratch->Append('"');
  }
  scratch->Append(",\"tid\":");
  scratch->AppendUInt(tid);
  return {};
}

void AppendJsonStringFieldLiteral(Writer* out, std::string_view prequoted_key,
                                  std::string_view value, bool* first, bool include_empty,
                                  bool redact, bool sensitive_key = false) noexcept;

/// 中间稳定字段段：`span_id`/`parent_span_id`/`request_id`/`node_id`/`service`/`env`/`host`。
/// 稳态下这些值在同一条链路上完全不变（每条日志都要输出，但内容与上一条逐字节相同），
/// 缓存整段渲染结果后每条只需一次 `Append`，省掉 5~7 个键的 key 追加与值转义扫描。
/// 命中判定先用指针+长度（绝大多数「值真的变了」的情况在这里就退出，几乎零成本），
/// 指针相同时再做内容 `memcmp`，确保原地改写（同一缓冲换内容）不会复用旧字节。
struct JsonStableMid {
  struct Ref {
    const char* p = nullptr;
    std::size_t n = 0;
  };
  const void* owner = nullptr;  // 不同 formatter（不同 options）不共用缓存
  bool include_empty = false;
  bool drop_deployment = false;
  bool valid = false;
  // 自适应旁路：值真的每条都变（例如每个请求换一次 request_id）时，
  // 连续 4 次未命中就停用缓存 4096 条，直接走原来的逐字段渲染，
  // 保证「动态字段」场景不会为缓存多付一次中间缓冲拷贝。
  std::uint32_t misses = 0;
  std::uint32_t skip = 0;
  Ref refs[7];
  char buf[768];
  std::size_t len = 0;
};
inline UVPP_LOG_TLS thread_local JsonStableMid g_json_mid;

inline bool JsonMidRefMatches(const JsonStableMid::Ref& r, std::string_view v) noexcept {
  if (r.n != v.size()) return false;
  if (r.n == 0) return true;
  if (r.p != v.data()) return false;
  return std::memcmp(r.p, v.data(), r.n) == 0;
}

/// 逐字段直写中间稳定段（缓存不可用时的等价实现）。
inline bool AppendJsonMidDirect(Writer* w, const std::string_view (&vals)[7],
                                const JsonFormatterOptions& opt) noexcept {
  bool first = false;
  AppendJsonStringFieldLiteral(w, "\"span_id\":", vals[0], &first, opt.include_empty, false);
  AppendJsonStringFieldLiteral(w, "\"parent_span_id\":", vals[1], &first, opt.include_empty,
                               false);
  AppendJsonStringFieldLiteral(w, "\"request_id\":", vals[2], &first, opt.include_empty, false);
  AppendJsonStringFieldLiteral(w, "\"node_id\":", vals[3], &first, opt.include_empty, false);
  if (!opt.drop_deployment) {
    AppendJsonStringFieldLiteral(w, "\"service\":", vals[4], &first, opt.include_empty, false);
    AppendJsonStringFieldLiteral(w, "\"env\":", vals[5], &first, opt.include_empty, false);
    AppendJsonStringFieldLiteral(w, "\"host\":", vals[6], &first, opt.include_empty, false);
  }
  return !first;
}

/// 追加中间稳定段；返回是否有字段真正写出（调用方据此维护 `first`）。
inline bool AppendJsonStableMidFields(Writer* w, const void* owner, const Record& record,
                                      const JsonFormatterOptions& opt) noexcept {
  const std::string_view vals[7] = {record.span_id,           record.parent_span_id,
                                    record.request_id,        record.node_id,
                                    record.service_name,      record.env,
                                    record.host};
  JsonStableMid& c = g_json_mid;
  if (__builtin_expect(c.skip != 0, 0)) {
    --c.skip;
    return AppendJsonMidDirect(w, vals, opt);
  }
  if (__builtin_expect(c.valid && c.owner == owner && c.include_empty == opt.include_empty &&
                           c.drop_deployment == opt.drop_deployment,
                       1)) {
    bool hit = true;
    for (int i = 0; i < 7; ++i) {
      if (!JsonMidRefMatches(c.refs[i], vals[i])) {
        hit = false;
        break;
      }
    }
    if (__builtin_expect(hit, 1)) {
      c.misses = 0;
      if (c.len != 0) w->Append(std::string_view(c.buf, c.len));
      return c.len != 0;
    }
  }
  if (++c.misses >= 4) {
    c.misses = 0;
    c.skip = 4096;
    c.valid = false;
  }
  bool first = false;
  Writer pw(std::span<char>(c.buf, sizeof(c.buf)), sizeof(c.buf), false);
  AppendJsonStringFieldLiteral(&pw, "\"span_id\":", vals[0], &first, opt.include_empty, false);
  AppendJsonStringFieldLiteral(&pw, "\"parent_span_id\":", vals[1], &first, opt.include_empty,
                               false);
  AppendJsonStringFieldLiteral(&pw, "\"request_id\":", vals[2], &first, opt.include_empty, false);
  AppendJsonStringFieldLiteral(&pw, "\"node_id\":", vals[3], &first, opt.include_empty, false);
  if (!opt.drop_deployment) {
    AppendJsonStringFieldLiteral(&pw, "\"service\":", vals[4], &first, opt.include_empty, false);
    AppendJsonStringFieldLiteral(&pw, "\"env\":", vals[5], &first, opt.include_empty, false);
    AppendJsonStringFieldLiteral(&pw, "\"host\":", vals[6], &first, opt.include_empty, false);
  }
  if (__builtin_expect(pw.ok(), 1)) {
    c.len = pw.size();
    for (int i = 0; i < 7; ++i) {
      c.refs[i].p = vals[i].empty() ? nullptr : vals[i].data();
      c.refs[i].n = vals[i].size();
    }
    c.owner = owner;
    c.include_empty = opt.include_empty;
    c.drop_deployment = opt.drop_deployment;
    c.valid = true;
    if (c.len != 0) w->Append(std::string_view(c.buf, c.len));
    return c.len != 0;
  }
  // 段太长（罕见）：退回逐字段直写，并让缓存失效。
  c.valid = false;
  return AppendJsonMidDirect(w, vals, opt);
}

/// tag + logger 恒定块：同线程内 tag/logger 不变时直接复用 `,"tag":"...","logger":"..."`。
/// 返回 0 表示已填充（`*out` 可能为空，表示两个键都不输出）；返回 1 表示缓冲不足需回落。
struct JsonTagLoggerConst {
  const char* tag = nullptr;
  std::size_t tag_size = 0;
  const char* logger = nullptr;
  std::size_t logger_size = 0;
  bool include_empty = false;
  bool valid = false;
  char buf[384];
  std::size_t len = 0;
};
inline UVPP_LOG_TLS thread_local JsonTagLoggerConst g_json_tag_logger;

inline void AppendJsonCommaStringValue(Writer* out, const char* literal_key,
                                       std::string_view value) noexcept {
  out->Append(literal_key);
  AppendJsonEscapedBody(out, value);
  out->Append('"');
}

inline int JsonTagLoggerBlock(std::string_view tag, std::string_view logger, bool include_empty,
                              std::string_view* out) noexcept {
  JsonTagLoggerConst& c = g_json_tag_logger;
  const char* const tag_data = tag.empty() ? nullptr : tag.data();
  const char* const logger_data = logger.empty() ? nullptr : logger.data();
  if (__builtin_expect(c.valid && c.tag == tag_data && c.tag_size == tag.size() &&
                           c.logger == logger_data && c.logger_size == logger.size() &&
                           c.include_empty == include_empty,
                       1)) {
    *out = std::string_view(c.buf, c.len);
    return 0;
  }
  Writer w(std::span<char>(c.buf, sizeof(c.buf)), sizeof(c.buf), false);
  if (!tag.empty() || include_empty) AppendJsonCommaStringValue(&w, ",\"tag\":\"", tag);
  if (!logger.empty() || include_empty) {
    AppendJsonCommaStringValue(&w, ",\"logger\":\"", logger);
  }
  if (!w.ok()) {
    c.valid = false;
    return 1;
  }
  c.len = w.size();
  c.tag = tag_data;
  c.tag_size = tag.size();
  c.logger = logger_data;
  c.logger_size = logger.size();
  c.include_empty = include_empty;
  c.valid = true;
  *out = std::string_view(c.buf, c.len);
  return 0;
}

/// 常量 JSON 键（已带引号和冒号，如 `"timestamp":`）：跳过转义扫描。
void AppendJsonKeyLiteral(Writer* out, std::string_view prequoted, bool* first) noexcept {
  if (!*first) out->Append(',');
  *first = false;
  out->Append(prequoted);
}

/// 已确定为安全字符集（时间戳、级别名、十六进制 trace id）的 JSON 字符串值，跳过转义扫描。
void AppendJsonSafeString(Writer* out, std::string_view value) noexcept {
  out->Append('"');
  out->Append(value);
  out->Append('"');
}

void AppendJsonStringFieldLiteral(Writer* out, std::string_view prequoted_key,
                                  std::string_view value, bool* first, bool include_empty,
                                  bool redact, bool sensitive_key) noexcept {
  if (value.empty() && !include_empty) return;
  AppendJsonKeyLiteral(out, prequoted_key, first);
  if (redact && sensitive_key && IsSensitiveKey(value)) {
    AppendJsonEscaped(out, "***");
  } else {
    AppendJsonEscaped(out, value);
  }
}

void AppendJsonStringField(Writer* out, std::string_view key, std::string_view value, bool* first,
                           bool include_empty, bool redact, bool sensitive_key = false) noexcept {
  if (value.empty() && !include_empty) return;
  AppendJsonKey(out, key, first);
  if (redact && sensitive_key && IsSensitiveKey(key)) {
    AppendJsonEscaped(out, "***");
  } else {
    AppendJsonEscaped(out, value);
  }
}

void AppendAttributes(Writer* out, const Record& record, bool redact,
                      bool skip_process_logger = false,
                      bool skip_external = false) noexcept {
  out->Append('{');
  bool first = true;
  if (!skip_external) {
    AppendJsonStringFieldLiteral(out, "\"tag\":", record.tag == nullptr ? "" : record.tag,
                                 &first, false, false);
    if (!skip_process_logger) {
      AppendJsonStringFieldLiteral(out, "\"process\":", record.process_name, &first, false,
                                   false);
      AppendJsonStringFieldLiteral(out, "\"logger\":", record.logger_name, &first, false,
                                   false);
    }
    AppendJsonStringFieldLiteral(out, "\"service\":", record.service_name, &first, false, false);
    AppendJsonStringFieldLiteral(out, "\"env\":", record.env, &first, false, false);
    AppendJsonStringFieldLiteral(out, "\"host\":", record.host, &first, false, false);
    AppendJsonStringFieldLiteral(out, "\"request_id\":", record.request_id, &first, false,
                                 false);
    AppendJsonStringFieldLiteral(out, "\"node_id\":", record.node_id, &first, false, false);
  }
  for (const FieldValue& f : record.fields) {
    AppendJsonKey(out, f.key, &first);
    AppendJsonFieldValue(out, f, redact);
  }
  out->Append('}');
}


}  // namespace

const char* PatternForPreset(Preset preset) noexcept {
  switch (preset) {
    case Preset::kConsole:
      return "{timestamp:%H:%M:%S.%3f} {level:<5} [{tag}] {message}";
    case Preset::kConsoleDetail:
      return "{timestamp:%H:%M:%S.%3f} {level:<5} [{tag}] [{caller}] [{tid}] [{trace_id}/{span_id}] {message}";
    case Preset::kGlog:
      return "{level_short}{timestamp:%m%d %H:%M:%S.%6f} {pid} {file}:{line}] {message}";
    case Preset::kLog4j:
      return "{timestamp:%Y-%m-%d %H:%M:%S.%3f} [{tid}] {level:<5} {logger} {trace_id} {message}";
    case Preset::kDefault:
    case Preset::kJson:
    case Preset::kOtelJson:
      break;
  }
  return "{timestamp:%Y-%m-%d %H:%M:%S.%3f} [{level}] [{tag}] {message}";
}

bool IsJsonPreset(Preset preset) noexcept {
  return preset == Preset::kJson || preset == Preset::kOtelJson;
}

// ---------------------------------------------------------------------------
// TextFormatter
// ---------------------------------------------------------------------------
struct TextFormatter::Impl {
  TextFormatterOptions options;
  std::shared_ptr<CompiledTemplate> tmpl;
  bool message_only = false;
  bool default_fast = false;
};

TextFormatter::TextFormatter(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
TextFormatter::~TextFormatter() = default;

Result<std::shared_ptr<TextFormatter>> TextFormatter::Create(TextFormatterOptions options) {
  if (options.pattern.empty()) options.pattern = PatternForPreset(Preset::kDefault);
  if (options.max_output_bytes == 0) return uvpp::Error(UV_EINVAL);
  auto compiled = Compile(options.pattern);
  if (!compiled) return uvpp::Error(compiled.error());
  auto impl = std::make_shared<Impl>();
  impl->options = std::move(options);
  impl->tmpl = *compiled;
  impl->default_fast =
      !impl->options.escape_newlines &&
      impl->options.pattern == PatternForPreset(Preset::kDefault);
  if (impl->tmpl->segments.size() == 1 && !impl->options.escape_newlines) {
    const Segment& seg = impl->tmpl->segments[0];
    impl->message_only = seg.is_field && seg.id == FieldId::kMessage &&
                         !seg.spec.has_default && seg.spec.width == 0 &&
                         seg.spec.precision < 0 && !seg.spec.lower && !seg.spec.upper &&
                         !seg.spec.json && !seg.spec.short_flag && !seg.spec.full &&
                         !seg.spec.error_name && seg.spec.time_format.empty() &&
                         seg.spec.kv_key.empty();
  }
  return std::shared_ptr<TextFormatter>(new TextFormatter(std::move(impl)));
}

bool TextFormatter::HasDefaultFastFormat() const noexcept {
  return impl_ != nullptr && impl_->default_fast;
}

int TextFormatter::FormatDefaultFast(Level level, std::uint64_t timestamp_ns,
                                     std::string_view tag, std::string_view message,
                                     std::span<char> out, std::size_t* written) const noexcept {
  if (written != nullptr) *written = 0;
  if (impl_ == nullptr || !impl_->default_fast || out.empty()) return UV_ENOBUFS;
  Writer w(out, impl_->options.max_output_bytes, true);
  AppendDefaultFastRecordRaw(&w, level, timestamp_ns, tag, message, impl_->options.timezone);
  // 软上限被击穿（`limit_hit`）时长度已经就这么多，调用方若按 `written + 1` 落盘就会写出半行：
  // 快路径的渲染容量可能小于模板的软上限（剩余配额少时），所以这里必须把“被截断”也当失败，
  // 让调用方回落通用路径（那里会轮转到新文件），保住“绝不丢半行”的语义。
  if (!w.ok()) return UV_ENOBUFS;
  if (written != nullptr) *written = w.size();
  return 0;
}

int TextFormatter::Format(const Record& record, std::span<char> out,
                          std::size_t* written) const noexcept {
  if (written != nullptr) *written = 0;
  if (impl_ == nullptr || out.empty()) return UV_ENOBUFS;
  // max_output_bytes 是软上限；外层缓冲更小时按真实容量返回 ENOBUFS。
  const TextFormatterOptions& opt = impl_->options;
  Writer w(out, opt.max_output_bytes, true);
  // 高频单字段模板（例如 FileSink 只输出 "{message}"）零分配快路径：
  // 直接把 string_view 写入输出缓冲，避免每条日志构造/销毁 std::string。
  if (impl_->tmpl->segments.size() == 1) {
    const Segment& seg = impl_->tmpl->segments[0];
    if (seg.is_field && !seg.spec.has_default && seg.spec.width == 0 &&
        seg.spec.precision < 0 && !seg.spec.lower && !seg.spec.upper &&
        !seg.spec.json && !seg.spec.short_flag && !seg.spec.full &&
        !seg.spec.error_name && seg.spec.time_format.empty() && seg.spec.kv_key.empty()) {
      const std::string_view* text = nullptr;
      std::string_view tmp;
      switch (seg.id) {
        case FieldId::kMessage:
          if (opt.escape_newlines) break;
          text = &record.message;
          break;
        case FieldId::kTag:
          tmp = record.tag == nullptr ? std::string_view{} : std::string_view(record.tag);
          text = &tmp;
          break;
        case FieldId::kLogger: text = &record.logger_name; break;
        case FieldId::kProcess: text = &record.process_name; break;
        case FieldId::kService: text = &record.service_name; break;
        case FieldId::kEnv: text = &record.env; break;
        case FieldId::kHost: text = &record.host; break;
        case FieldId::kSpanId: text = &record.span_id; break;
        case FieldId::kParentSpanId: text = &record.parent_span_id; break;
        case FieldId::kRequestId: text = &record.request_id; break;
        case FieldId::kNodeId: text = &record.node_id; break;
        case FieldId::kLevel:
          if (!seg.spec.color) {
            tmp = LevelName(record.level);
            text = &tmp;
          }
          break;
        case FieldId::kLevelShort:
          tmp = LevelShortName(record.level);
          text = &tmp;
          break;
        default: break;
      }
      if (text != nullptr) {
        w.Append(*text);
        if (w.overflow()) return UV_ENOBUFS;
        if (written != nullptr) *written = w.size();
        return 0;
      }
    }
  }
  if (impl_->default_fast) {
    AppendDefaultFastRecord(&w, record, opt.timezone);
    if (w.overflow()) return UV_ENOBUFS;
    if (written != nullptr) *written = w.size();
    return 0;
  }
  RenderScratch scratch;
  for (const Segment& seg : impl_->tmpl->segments) {
    if (!w.ok()) break;
    if (!seg.is_field) {
      w.Append(seg.literal);
      continue;
    }
    // 多数模板字段不带宽度/精度/颜色修饰：直接渲染进最终缓冲，省去 scratch 中转
    // 与二次拷贝；带修饰时仍走 scratch 以保持截断、对齐和着色的完整语义。
    const bool needs_style =
        seg.spec.width > 0 || seg.spec.precision >= 0 ||
        (opt.color && seg.spec.color && seg.id == FieldId::kLevel);
    if (!needs_style) {
      RenderFieldTo(&w, record, seg, opt);
      continue;
    }
    const std::size_t max_limit = opt.max_output_bytes;
    std::size_t field_len = 0;
    for (;;) {
      const std::size_t cap = scratch.capacity();
      const std::size_t limit = cap < max_limit ? cap : max_limit;
      Writer fw(std::span<char>(scratch.data(), cap), limit, true);
      RenderFieldTo(&fw, record, seg, opt);
      if (fw.overflow() || (cap < max_limit && fw.size() >= cap)) {
        scratch.Grow();
        continue;
      }
      field_len = fw.size();
      break;
    }
    AppendStyledView(&w, std::string_view(scratch.data(), field_len), seg.spec, opt.color,
                     seg.id == FieldId::kLevel, record.level);
  }
  // 同 `FormatDefaultFast`：软上限被击穿时返回的内容是半条记录，不能让调用方当成功落盘。
  if (w.overflow()) return UV_ENOBUFS;
  if (written != nullptr) *written = w.size();
  return 0;
}

bool TextFormatter::IsMessageOnly() const noexcept {
  return impl_ != nullptr && impl_->message_only;
}

const std::string& TextFormatter::pattern() const {
  static const std::string kEmpty;
  return impl_ == nullptr ? kEmpty : impl_->tmpl->pattern;
}

// ---------------------------------------------------------------------------
// JsonFormatter
// ---------------------------------------------------------------------------
struct JsonFormatter::Impl {
  JsonFormatterOptions options;
};

JsonFormatter::JsonFormatter(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
JsonFormatter::~JsonFormatter() = default;

Result<std::shared_ptr<JsonFormatter>> JsonFormatter::Create(JsonFormatterOptions options) {
  if (options.max_output_bytes == 0) return uvpp::Error(UV_EINVAL);
  if (options.minimal) {
    options.lean = true;
    options.omit_empty_attributes = true;
    options.drop_deployment = true;
    options.drop_caller = true;
    options.drop_severity_number = true;
    options.attributes_dedup = true;
    options.short_keys = true;
  }
  auto impl = std::make_shared<Impl>();
  impl->options = options;
  return std::shared_ptr<JsonFormatter>(new JsonFormatter(std::move(impl)));
}

int JsonFormatter::Format(const Record& record, std::span<char> out,
                          std::size_t* written) const noexcept {
  if (written != nullptr) *written = 0;
  if (impl_ == nullptr || out.empty()) return UV_ENOBUFS;
  const JsonFormatterOptions& opt = impl_->options;
  // JSON 不做软截断（截断会破坏结构）；超过上限按缓冲不足处理。
  Writer w(out, opt.max_output_bytes, false);

  bool first = true;
  const bool redact = opt.redact_sensitive;

  if (opt.otel_fields) {
    char ts_buf[96];
    Writer ts_writer(std::span<char>(ts_buf, sizeof(ts_buf)), sizeof(ts_buf), false);
    AppendTimestamp(&ts_writer, record.timestamp_ns, opt.timezone, opt.precision, "rfc3339");
    w.Append('{');
    AppendJsonKeyLiteral(&w, "\"timestamp\":", &first);
    AppendJsonSafeString(&w, std::string_view(ts_buf, ts_writer.size()));
    AppendJsonKeyLiteral(&w, "\"severity_text\":", &first);
    AppendJsonSafeString(&w, LevelName(record.level));
    AppendJsonKeyLiteral(&w, "\"severity_number\":", &first);
    w.AppendInt(SeverityNumber(record.level));
    AppendJsonKeyLiteral(&w, "\"body\":", &first);
    AppendJsonEscaped(&w, record.message);
    if (record.trace_id.valid()) {
      AppendJsonKeyLiteral(&w, "\"trace_id\":", &first);
      char trace_hex[32];
      AppendJsonSafeString(&w, HexTraceIdInto(trace_hex, record.trace_id));
    }
    if (!record.span_id.empty()) {
      AppendJsonKeyLiteral(&w, "\"span_id\":", &first);
      AppendJsonEscaped(&w, record.span_id);
    }
    if (record.source.file != nullptr) {
      std::string caller = std::string(Basename(record.source.file)) + ":" +
                           std::to_string(record.source.line);
      AppendJsonKeyLiteral(&w, "\"caller\":", &first);
      AppendJsonEscaped(&w, caller);
    }
    AppendJsonKeyLiteral(&w, "\"attributes\":", &first);
    AppendAttributes(&w, record, redact, opt.lean);
  } else {
    // `minimal` 下整行只由 prefix + message 组成（无 caller/deployment/pid 等，attributes 为空）：
    // 直接走“缓存前缀 + 转义 message + 结尾”三段，省掉逐键追加与前缀分段格式化。
    if (opt.minimal) {
      const std::string_view tag_for_head =
          record.tag == nullptr ? std::string_view{} : std::string_view(record.tag);
      const bool no_attributes =
          record.fields.empty() && record.service_name.empty() && record.env.empty() &&
          record.host.empty() && record.request_id.empty() && record.node_id.empty() &&
          record.span_id.empty() && record.parent_span_id.empty() && !record.trace_id.valid() &&
          record.coroutine_id == 0 && record.error_code == 0;
      if (no_attributes && !tag_for_head.empty() && tag_for_head.size() <= 64) {
        const std::string_view head = JsonMinimalHead(
            record.level, tag_for_head, opt.include_empty, record.timestamp_ns, opt.timezone,
            opt.precision, opt.short_keys);
        if (!head.empty()) {
          w.Append(head);
          AppendJsonEscapedBody(&w, record.message);
          w.Append("\"}");
          if (w.overflow()) return UV_ENOBUFS;
          if (written != nullptr) *written = w.size();
          return 0;
        }
      }
    }
    const std::string_view tag_value =
        record.tag == nullptr ? std::string_view{} : std::string_view(record.tag);
    // 通用路径也复用“秒级前缀 + level + tag + `,"message":"`”这段缓存：
    // 条件与逐字段版的输出逐字节一致（lean 才省略 logger，include_empty 才允许空 tag）。
    bool head_done = false;
    if (opt.drop_severity_number && opt.lean && !opt.include_empty && !tag_value.empty() &&
        tag_value.size() <= 64) {
      const std::string_view head = JsonMinimalHead(record.level, tag_value, false,
                                                    record.timestamp_ns, opt.timezone,
                                                    opt.precision, opt.short_keys);
      if (!head.empty()) {
        w.Append(head);
        AppendJsonEscapedBody(&w, record.message);
        w.Append('"');
        first = false;
        head_done = true;
      }
    }
    if (!head_done) {
      // 前缀合并：`{"timestamp":"` + 时间戳 + `"` 三段代替原来的逐键追加。
      if (opt.short_keys) {
        w.Append("{\"t\":\"");
        AppendTimestampCompact(&w, record.timestamp_ns, opt.timezone, opt.precision);
        w.Append('"');
        first = false;
        w.Append(JsonLevelShortBlock(record.level));
        const std::string_view log_name = opt.lean ? std::string_view{} : record.logger_name;
        AppendJsonStringFieldLiteral(&w, "\"g\":", tag_value, &first, opt.include_empty, false);
        if (!log_name.empty()) {
          AppendJsonStringFieldLiteral(&w, "\"lg\":", log_name, &first, false, false);
        }
        w.Append(",\"m\":\"");
      } else {
        w.Append("{\"timestamp\":\"");
        AppendTimestamp(&w, record.timestamp_ns, opt.timezone, opt.precision, "rfc3339");
        w.Append('"');
        first = false;
        w.Append(opt.drop_severity_number ? JsonLevelOnlyBlock(record.level)
                                          : JsonLevelBlock(record.level));
        const std::string_view log_name = opt.lean ? std::string_view{} : record.logger_name;
        std::string_view tag_logger;
        if (JsonTagLoggerBlock(tag_value, log_name, opt.include_empty, &tag_logger) == 0) {
          w.Append(tag_logger);
        } else {
          AppendJsonStringFieldLiteral(&w, "\"tag\":", tag_value, &first, opt.include_empty,
                                       false);
          AppendJsonStringFieldLiteral(&w, "\"logger\":", log_name, &first,
                                       opt.include_empty, false);
        }
        w.Append(",\"message\":\"");
      }
      AppendJsonEscapedBody(&w, record.message);
      w.Append('"');
    }
    if (!opt.drop_caller && record.source.file != nullptr) {
      AppendJsonKeyLiteral(&w, "\"file\":", &first);
      AppendJsonEscaped(&w, Basename(record.source.file));
      AppendJsonKeyLiteral(&w, "\"line\":", &first);
      w.AppendUInt(record.source.line);
      if (record.source.function != nullptr) {
        AppendJsonKeyLiteral(&w, "\"function\":", &first);
        AppendJsonEscaped(&w, record.source.function);
      }
    } else if (!opt.drop_caller && opt.include_empty) {
      AppendJsonKeyLiteral(&w, "\"file\":", &first);
      AppendJsonSafeString(&w, "");
      AppendJsonKeyLiteral(&w, "\"line\":", &first);
      w.AppendInt(0);
    }
    if (record.trace_id.valid()) {
      AppendJsonKeyLiteral(&w, "\"trace_id\":", &first);
      char trace_hex[32];
      AppendJsonSafeString(&w, HexTraceIdInto(trace_hex, record.trace_id));
    } else if (opt.include_empty) {
      AppendJsonKeyLiteral(&w, "\"trace_id\":", &first);
      AppendJsonSafeString(&w, "");
    }
    if (AppendJsonStableMidFields(&w, impl_.get(), record, opt)) first = false;
    const std::string_view tail =
        opt.lean ? std::string_view{}
                 : JsonTailBlock(&w, record.process_id, record.thread_id, record.process_name,
                                 opt.include_empty);
    if (!tail.empty()) {
      if (first) {
        w.Append(tail.substr(1));
      } else {
        w.Append(tail);
      }
      first = false;
    }
    if (record.coroutine_id != 0 || opt.include_empty) {
      AppendJsonKeyLiteral(&w, "\"coroutine\":", &first);
      w.AppendUInt(record.coroutine_id);
    }
    if (record.error_code != 0 || opt.include_empty) {
      AppendJsonKeyLiteral(&w, "\"error\":", &first);
      w.AppendInt(record.error_code);
    }
    // `attributes_dedup` 下 attributes 只剩调用方自带字段，外层字段不再参与判空，
    // 否则 tag 非空的记录会输出一个空的 `"attributes":{}`。
    const bool attributes_empty =
        record.fields.empty() &&
        (opt.attributes_dedup ||
         (record.tag == nullptr &&
          (opt.lean || (record.process_name.empty() && record.logger_name.empty())) &&
          record.service_name.empty() && record.env.empty() && record.host.empty() &&
          record.request_id.empty() && record.node_id.empty()));
    if (attributes_empty) {
      if (!opt.omit_empty_attributes) {
        if (first) {
          w.Append(opt.short_keys ? "\"a\":{}" : "\"attributes\":{}");
        } else {
          w.Append(",\"attributes\":{}");
        }
        first = false;
      }
    } else {
      AppendJsonKeyLiteral(&w, opt.short_keys ? "\"a\":" : "\"attributes\":", &first);
      AppendAttributes(&w, record, redact, opt.lean, opt.attributes_dedup);
    }
  }
  w.Append('}');
  if (!w.ok()) return w.overflow() ? UV_ENOBUFS : UV_ENOBUFS;
  if (written != nullptr) *written = w.size();
  return 0;
}

}  // namespace log
}  // namespace uvpp

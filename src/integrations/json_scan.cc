// uvpp integrations — read-only zero-allocation JSON value locator.
//
// SPDX-License-Identifier: MIT

#include <uv.h>

#include <uvpp/integrations/json_scan.h>

#include <array>
#include <cstdint>
#include <limits>

#include <uvpp/core/error.h>

namespace uvpp {
namespace integrations {
namespace json_scan {
namespace {

constexpr int kMaxDepth = 64;
constexpr std::size_t kMaxPathSegments = 64;

struct Cursor {
  std::string_view text;
  std::size_t pos = 0;

  bool AtEnd() const { return pos >= text.size(); }
  char Peek() const { return text[pos]; }
  void SkipWs() {
    while (pos < text.size()) {
      const char c = text[pos];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++pos;
      } else {
        break;
      }
    }
  }
};

bool IsHex(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool IsDigit(char c) { return c >= '0' && c <= '9'; }

/// Parses a JSON string starting at the opening quote. On success advances
/// past the closing quote and optionally reports the raw inner bytes.
bool SkipString(Cursor& c, std::string_view* inner) {
  if (c.AtEnd() || c.Peek() != '"') return false;
  Cursor scan = c;
  ++scan.pos;
  const std::size_t start = scan.pos;
  while (scan.pos < scan.text.size()) {
    const char ch = scan.text[scan.pos];
    if (ch == '"') {
      if (inner != nullptr) *inner = scan.text.substr(start, scan.pos - start);
      ++scan.pos;
      c = scan;
      return true;
    }
    if (ch == '\\') {
      ++scan.pos;
      if (scan.pos >= scan.text.size()) return false;
      const char esc = scan.text[scan.pos];
      if (esc == 'u') {
        if (scan.text.size() - scan.pos < 5) return false;
        for (std::size_t i = 1; i <= 4; ++i) {
          if (!IsHex(scan.text[scan.pos + i])) return false;
        }
        scan.pos += 5;
        continue;
      }
      if (esc == '"' || esc == '\\' || esc == '/' || esc == 'b' || esc == 'f' || esc == 'n' ||
          esc == 'r' || esc == 't') {
        ++scan.pos;
        continue;
      }
      return false;
    }
    if (static_cast<unsigned char>(ch) < 0x20) return false;
    ++scan.pos;
  }
  return false;
}

bool SkipNumber(Cursor& c) {
  Cursor scan = c;
  if (scan.pos < scan.text.size() && scan.text[scan.pos] == '-') ++scan.pos;
  if (scan.pos >= scan.text.size()) return false;
  if (scan.text[scan.pos] == '0') {
    ++scan.pos;
  } else if (scan.text[scan.pos] >= '1' && scan.text[scan.pos] <= '9') {
    while (scan.pos < scan.text.size() && IsDigit(scan.text[scan.pos])) ++scan.pos;
  } else {
    return false;
  }
  if (scan.pos < scan.text.size() && scan.text[scan.pos] == '.') {
    ++scan.pos;
    if (scan.pos >= scan.text.size() || !IsDigit(scan.text[scan.pos])) return false;
    while (scan.pos < scan.text.size() && IsDigit(scan.text[scan.pos])) ++scan.pos;
  }
  if (scan.pos < scan.text.size() && (scan.text[scan.pos] == 'e' || scan.text[scan.pos] == 'E')) {
    ++scan.pos;
    if (scan.pos < scan.text.size() &&
        (scan.text[scan.pos] == '+' || scan.text[scan.pos] == '-')) {
      ++scan.pos;
    }
    if (scan.pos >= scan.text.size() || !IsDigit(scan.text[scan.pos])) return false;
    while (scan.pos < scan.text.size() && IsDigit(scan.text[scan.pos])) ++scan.pos;
  }
  c = scan;
  return true;
}

bool SkipLiteral(Cursor& c, std::string_view literal) {
  if (c.text.substr(c.pos, literal.size()) != literal) return false;
  c.pos += literal.size();
  return true;
}

bool SkipValue(Cursor& c, int depth);

bool SkipObject(Cursor& c, int depth) {
  if (depth + 1 > kMaxDepth) return false;
  ++c.pos;  // '{'
  c.SkipWs();
  if (!c.AtEnd() && c.Peek() == '}') {
    ++c.pos;
    return true;
  }
  while (true) {
    c.SkipWs();
    if (!SkipString(c, nullptr)) return false;
    c.SkipWs();
    if (c.AtEnd() || c.Peek() != ':') return false;
    ++c.pos;
    if (!SkipValue(c, depth + 1)) return false;
    c.SkipWs();
    if (c.AtEnd()) return false;
    if (c.Peek() == ',') {
      ++c.pos;
      continue;
    }
    if (c.Peek() == '}') {
      ++c.pos;
      return true;
    }
    return false;
  }
}

bool SkipArray(Cursor& c, int depth) {
  if (depth + 1 > kMaxDepth) return false;
  ++c.pos;  // '['
  c.SkipWs();
  if (!c.AtEnd() && c.Peek() == ']') {
    ++c.pos;
    return true;
  }
  while (true) {
    if (!SkipValue(c, depth + 1)) return false;
    c.SkipWs();
    if (c.AtEnd()) return false;
    if (c.Peek() == ',') {
      ++c.pos;
      continue;
    }
    if (c.Peek() == ']') {
      ++c.pos;
      return true;
    }
    return false;
  }
}

bool SkipValue(Cursor& c, int depth) {
  c.SkipWs();
  if (c.AtEnd()) return false;
  switch (c.Peek()) {
    case '"':
      return SkipString(c, nullptr);
    case '{':
      return SkipObject(c, depth);
    case '[':
      return SkipArray(c, depth);
    case 't':
      return SkipLiteral(c, "true");
    case 'f':
      return SkipLiteral(c, "false");
    case 'n':
      return SkipLiteral(c, "null");
    default:
      return SkipNumber(c);
  }
}

bool ParsePath(std::string_view path, std::array<std::string_view, kMaxPathSegments>* segments,
               std::size_t* count) {
  if (path.empty()) return false;
  std::size_t n = 0;
  std::size_t start = 0;
  while (true) {
    const std::size_t dot = path.find('.', start);
    const std::string_view segment =
        dot == std::string_view::npos ? path.substr(start) : path.substr(start, dot - start);
    if (segment.empty() || n >= kMaxPathSegments) return false;
    (*segments)[n++] = segment;
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  *count = n;
  return true;
}

bool ParseIndex(std::string_view segment, std::size_t* index) {
  if (segment.empty()) return false;
  std::size_t value = 0;
  for (const char ch : segment) {
    if (!IsDigit(ch)) return false;
    const std::size_t digit = static_cast<std::size_t>(ch - '0');
    if (value > (std::numeric_limits<std::size_t>::max() - digit) / 10) return false;
    value = value * 10 + digit;
  }
  *index = value;
  return true;
}

bool IsValid(std::string_view json) {
  Cursor c{json, 0};
  if (!SkipValue(c, 0)) return false;
  c.SkipWs();
  return c.AtEnd();
}

/// Locates segments[idx..] starting from the value at c.pos. On success
/// writes the value span for the final segment.
bool Locate(Cursor& c, const std::array<std::string_view, kMaxPathSegments>& segments,
            std::size_t count, std::size_t idx, int depth, std::string_view* result) {
  c.SkipWs();
  if (c.AtEnd()) return false;
  if (idx == count) {
    if (c.Peek() == '"') {
      std::string_view inner;
      if (!SkipString(c, &inner)) return false;
      *result = inner;
      return true;
    }
    const std::size_t start = c.pos;
    if (!SkipValue(c, depth)) return false;
    *result = c.text.substr(start, c.pos - start);
    return true;
  }
  if (c.Peek() == '{') {
    if (depth + 1 > kMaxDepth) return false;
    ++c.pos;
    c.SkipWs();
    if (!c.AtEnd() && c.Peek() == '}') {
      ++c.pos;
      return false;
    }
    while (true) {
      c.SkipWs();
      std::string_view key;
      if (!SkipString(c, &key)) return false;
      c.SkipWs();
      if (c.AtEnd() || c.Peek() != ':') return false;
      ++c.pos;
      if (key == segments[idx]) {
        return Locate(c, segments, count, idx + 1, depth + 1, result);
      }
      if (!SkipValue(c, depth + 1)) return false;
      c.SkipWs();
      if (c.AtEnd()) return false;
      if (c.Peek() == ',') {
        ++c.pos;
        continue;
      }
      if (c.Peek() == '}') {
        ++c.pos;
        return false;
      }
      return false;
    }
  }
  if (c.Peek() == '[') {
    if (depth + 1 > kMaxDepth) return false;
    std::size_t wanted = 0;
    if (!ParseIndex(segments[idx], &wanted)) return false;
    ++c.pos;
    c.SkipWs();
    if (!c.AtEnd() && c.Peek() == ']') {
      ++c.pos;
      return false;
    }
    std::size_t current = 0;
    while (true) {
      if (current == wanted) {
        return Locate(c, segments, count, idx + 1, depth + 1, result);
      }
      if (!SkipValue(c, depth + 1)) return false;
      ++current;
      c.SkipWs();
      if (c.AtEnd()) return false;
      if (c.Peek() == ',') {
        ++c.pos;
        continue;
      }
      if (c.Peek() == ']') {
        ++c.pos;
        return false;
      }
      return false;
    }
  }
  return false;
}

int HexNibble(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
  if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
  return -1;
}

bool ParseHex4(std::string_view text, std::size_t pos, std::uint32_t* value) {
  if (text.size() - pos < 4) return false;
  std::uint32_t result = 0;
  for (std::size_t i = 0; i < 4; ++i) {
    const int nibble = HexNibble(text[pos + i]);
    if (nibble < 0) return false;
    result = (result << 4) | static_cast<std::uint32_t>(nibble);
  }
  *value = result;
  return true;
}

void AppendUtf8(std::string* out, std::uint32_t code_point) {
  if (code_point <= 0x7Fu) {
    out->push_back(static_cast<char>(code_point));
  } else if (code_point <= 0x7FFu) {
    out->push_back(static_cast<char>(0xC0u | (code_point >> 6)));
    out->push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
  } else {
    out->push_back(static_cast<char>(0xE0u | (code_point >> 12)));
    out->push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu)));
    out->push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
  }
}

}  // namespace

std::optional<std::string_view> Find(std::string_view json, std::string_view path) {
  std::array<std::string_view, kMaxPathSegments> segments{};
  std::size_t count = 0;
  if (!ParsePath(path, &segments, &count)) return std::nullopt;
  if (!IsValid(json)) return std::nullopt;
  Cursor c{json, 0};
  std::string_view value;
  if (!Locate(c, segments, count, 0, 0, &value)) return std::nullopt;
  return value;
}

std::optional<std::size_t> CountArray(std::string_view json, std::string_view path) {
  const std::optional<std::string_view> value = Find(json, path);
  if (!value.has_value()) return std::nullopt;
  const std::string_view array = *value;
  if (array.size() < 2 || array.front() != '[') return std::nullopt;
  Cursor c{array, 0};
  c.SkipWs();
  if (c.AtEnd() || c.Peek() != '[') return std::nullopt;
  ++c.pos;
  c.SkipWs();
  if (!c.AtEnd() && c.Peek() == ']') return 0;
  std::size_t count = 0;
  while (true) {
    if (!SkipValue(c, 1)) return std::nullopt;
    ++count;
    c.SkipWs();
    if (c.AtEnd()) return std::nullopt;
    if (c.Peek() == ',') {
      ++c.pos;
      continue;
    }
    if (c.Peek() == ']') return count;
    return std::nullopt;
  }
}

Result<std::string> Unescape(std::string_view quoted) {
  std::string_view text = quoted;
  if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
    text = text.substr(1, text.size() - 2);
  }
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char ch = text[i];
    if (ch != '\\') {
      out.push_back(ch);
      continue;
    }
    ++i;
    if (i >= text.size()) return Error(UV_EINVAL);
    const char esc = text[i];
    switch (esc) {
      case '"': out.push_back('"'); break;
      case '\\': out.push_back('\\'); break;
      case '/': out.push_back('/'); break;
      case 'b': out.push_back('\b'); break;
      case 'f': out.push_back('\f'); break;
      case 'n': out.push_back('\n'); break;
      case 'r': out.push_back('\r'); break;
      case 't': out.push_back('\t'); break;
      case 'u': {
        std::uint32_t code_point = 0;
        if (!ParseHex4(text, i + 1, &code_point)) return Error(UV_EINVAL);
        if (code_point >= 0xD800u && code_point <= 0xDFFFu) {
          // Surrogates are outside BMP: preserve the escape raw. If a high
          // surrogate is followed by a low surrogate escape, preserve both as
          // one unit instead of merging them into a 4-byte code point.
          out.append("\\u");
          out.append(text.substr(i + 1, 4));
          if (code_point <= 0xDBFFu && text.size() - (i + 5) >= 6 && text[i + 5] == '\\' &&
              text[i + 6] == 'u') {
            std::uint32_t low = 0;
            if (ParseHex4(text, i + 7, &low) && low >= 0xDC00u && low <= 0xDFFFu) {
              out.append("\\u");
              out.append(text.substr(i + 7, 4));
              i += 10;
              continue;
            }
          }
          i += 4;
          break;
        }
        AppendUtf8(&out, code_point);
        i += 4;
        break;
      }
      default:
        return Error(UV_EINVAL);
    }
  }
  return out;
}

}  // namespace json_scan
}  // namespace integrations
}  // namespace uvpp

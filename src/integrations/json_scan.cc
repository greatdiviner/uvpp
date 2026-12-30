// uvpp integrations — read-only JSON value locator backed by simdjson.
//
// SPDX-License-Identifier: MIT

#include <uv.h>

#include <uvpp/integrations/json_scan.h>

#include <array>
#include <cstdint>
#include <limits>
#include <string>

#include <uvpp/core/error.h>

#include <simdjson.h>

namespace uvpp {
namespace integrations {
namespace json_scan {
namespace {

constexpr int kMaxDepth = 64;
constexpr std::size_t kMaxPathSegments = 64;

bool IsSpace(char ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

std::string_view Trim(std::string_view text) {
  while (!text.empty() && IsSpace(text.front())) text.remove_prefix(1);
  while (!text.empty() && IsSpace(text.back())) text.remove_suffix(1);
  return text;
}

/// Converts the dot-separated path into an RFC 6901 JSON pointer and rejects
/// empty segments / more than |kMaxPathSegments| segments, matching the
/// pre-simdjson json_scan contract.
bool BuildPointer(std::string_view path, std::string* pointer) {
  if (path.empty()) return false;
  pointer->clear();
  pointer->reserve(path.size() + 8);
  std::size_t segments = 0;
  std::size_t start = 0;
  while (true) {
    const std::size_t dot = path.find('.', start);
    const std::string_view segment =
        dot == std::string_view::npos ? path.substr(start) : path.substr(start, dot - start);
    if (segment.empty() || segments >= kMaxPathSegments) return false;
    pointer->push_back('/');
    for (const char ch : segment) {
      if (ch == '~') {
        pointer->append("~0");
      } else if (ch == '/') {
        pointer->append("~1");
      } else {
        pointer->push_back(ch);
      }
    }
    ++segments;
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  return true;
}

/// simdjson validation pass. DOM max_depth counts the document root one level
/// deeper than json_scan's container nesting, so allocate(kMaxDepth + 1) accepts
/// 64 nested containers and rejects 65, matching the old recursive validator.
/// Parsers are thread_local: json_scan is a plain value API callable from any
/// thread and simdjson parsers are not thread-safe.
bool ValidateDocument(const simdjson::padded_string& padded) {
  thread_local simdjson::dom::parser validator;
  if (validator.allocate(padded.size(), kMaxDepth + 1) != simdjson::SUCCESS) return false;
  auto parsed = validator.parse(padded);
  if (parsed.error() != simdjson::SUCCESS) return false;
  simdjson::dom::element root;
  return std::move(parsed).get(root) == simdjson::SUCCESS;
}

/// Result of one on-demand lookup; |ok| distinguishes "not found/invalid"
/// from a legitimate count of zero.
struct LocateResult {
  bool ok = false;
  std::string_view raw;
  std::size_t count = 0;
};

/// Locates |path| with an on-demand pass. Raw views are mapped back onto the
/// caller's original |json| buffer (never into the padded copy).
LocateResult Locate(std::string_view json, std::string_view path, bool want_array_count) {
  LocateResult out;
  std::string pointer;
  if (!BuildPointer(path, &pointer)) return out;

  simdjson::padded_string padded(json);
  if (!ValidateDocument(padded)) return out;

  thread_local simdjson::ondemand::parser locator;
  auto doc_result = locator.iterate(padded);
  if (doc_result.error() != simdjson::SUCCESS) return out;
  simdjson::ondemand::document doc;
  if (std::move(doc_result).get(doc) != simdjson::SUCCESS) return out;

  auto value_result = doc.at_pointer(pointer);
  if (value_result.error() != simdjson::SUCCESS) return out;
  simdjson::ondemand::value value;
  if (std::move(value_result).get(value) != simdjson::SUCCESS) return out;

  if (want_array_count) {
    auto array_result = value.get_array();
    if (array_result.error() != simdjson::SUCCESS) return out;
    simdjson::ondemand::array array;
    if (std::move(array_result).get(array) != simdjson::SUCCESS) return out;
    auto count_result = array.count_elements();
    if (count_result.error() != simdjson::SUCCESS) return out;
    std::size_t count = 0;
    if (std::move(count_result).get(count) != simdjson::SUCCESS) return out;
    out.count = count;
    out.ok = true;
    return out;
  }

  auto raw_result = value.raw_json();
  if (raw_result.error() != simdjson::SUCCESS) return out;
  std::string_view raw;
  if (std::move(raw_result).get(raw) != simdjson::SUCCESS) return out;
  raw = Trim(raw);
  if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
    raw = raw.substr(1, raw.size() - 2);
  }
  if (raw.data() < padded.data() || raw.data() > padded.data() + padded.size()) return out;
  const std::size_t offset = static_cast<std::size_t>(raw.data() - padded.data());
  if (offset > json.size() || raw.size() > json.size() - offset) return out;
  out.raw = json.substr(offset, raw.size());
  out.ok = true;
  return out;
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
  const LocateResult result = Locate(json, path, /*want_array_count=*/false);
  if (!result.ok) return std::nullopt;
  return result.raw;
}

std::optional<std::size_t> CountArray(std::string_view json, std::string_view path) {
  const LocateResult result = Locate(json, path, /*want_array_count=*/true);
  if (!result.ok) return std::nullopt;
  return result.count;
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

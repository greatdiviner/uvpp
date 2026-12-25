
// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/util.h>

#include <uvpp/core/error.h>

#include <array>
#include <cstdio>

#include <uv.h>

namespace uvpp {
namespace {

constexpr char kHexLower[] = "0123456789abcdef";
constexpr char kHexUpper[] = "0123456789ABCDEF";
constexpr char kBase64Std[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr char kBase64Url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

int HexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

int Base64Value(char c) {
  if (c >= 'A' && c <= 'Z') {
    return c - 'A';
  }
  if (c >= 'a' && c <= 'z') {
    return c - 'a' + 26;
  }
  if (c >= '0' && c <= '9') {
    return c - '0' + 52;
  }
  if (c == '+' || c == '-') {
    return 62;
  }
  if (c == '/' || c == '_') {
    return 63;
  }
  return -1;
}

bool IsUnreserved(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
         c == '.' || c == '_' || c == '~';
}

std::uint32_t Crc32TableEntry(std::uint32_t index) {
  std::uint32_t value = index;
  for (int bit = 0; bit < 8; ++bit) {
    value = (value & 1u) != 0 ? (value >> 1) ^ 0xEDB88320u : value >> 1;
  }
  return value;
}

std::uint64_t Crc64TableEntry(std::uint64_t index) {
  std::uint64_t value = index;
  for (int bit = 0; bit < 8; ++bit) {
    value = (value & 1ull) != 0 ? (value >> 1) ^ 0xC96C5795D7870F42ull : value >> 1;
  }
  return value;
}

template <class Table, class Entry, class Value>
Table MakeTable(Value (*make)(Entry)) {
  Table table{};
  for (std::size_t i = 0; i < table.size(); ++i) {
    table[i] = make(static_cast<Entry>(i));
  }
  return table;
}

const std::array<std::uint32_t, 256>& Crc32Table() {
  static const std::array<std::uint32_t, 256> table = MakeTable<std::array<std::uint32_t, 256>, std::uint32_t>(Crc32TableEntry);
  return table;
}

const std::array<std::uint64_t, 256>& Crc64Table() {
  static const std::array<std::uint64_t, 256> table = MakeTable<std::array<std::uint64_t, 256>, std::uint64_t>(Crc64TableEntry);
  return table;
}

}  // namespace

int HexEncode(std::string* out, std::span<const std::uint8_t> bytes, bool upper) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  const char* alphabet = upper ? kHexUpper : kHexLower;
  out->clear();
  out->reserve(bytes.size() * 2);
  for (const std::uint8_t byte : bytes) {
    out->push_back(alphabet[byte >> 4]);
    out->push_back(alphabet[byte & 0x0F]);
  }
  return 0;
}

int HexDecode(std::vector<std::uint8_t>* out, std::string_view text) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  out->clear();
  if (text.size() % 2 != 0) {
    return UV_EINVAL;
  }
  out->reserve(text.size() / 2);
  for (std::size_t i = 0; i < text.size(); i += 2) {
    const int high = HexValue(text[i]);
    const int low = HexValue(text[i + 1]);
    if (high < 0 || low < 0) {
      out->clear();
      return UV_EINVAL;
    }
    out->push_back(static_cast<std::uint8_t>(high * 16 + low));
  }
  return 0;
}

int Base64Encode(std::string* out, std::span<const std::uint8_t> bytes, bool url_safe, bool padding) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  const char* alphabet = url_safe ? kBase64Url : kBase64Std;
  out->clear();
  out->reserve((bytes.size() + 2) / 3 * 4);

  std::size_t i = 0;
  for (; i + 3 <= bytes.size(); i += 3) {
    const std::uint32_t triple = (static_cast<std::uint32_t>(bytes[i]) << 16) |
                                 (static_cast<std::uint32_t>(bytes[i + 1]) << 8) |
                                 static_cast<std::uint32_t>(bytes[i + 2]);
    out->push_back(alphabet[(triple >> 18) & 0x3F]);
    out->push_back(alphabet[(triple >> 12) & 0x3F]);
    out->push_back(alphabet[(triple >> 6) & 0x3F]);
    out->push_back(alphabet[triple & 0x3F]);
  }

  const std::size_t tail = bytes.size() - i;
  if (tail == 1) {
    const std::uint32_t triple = static_cast<std::uint32_t>(bytes[i]) << 16;
    out->push_back(alphabet[(triple >> 18) & 0x3F]);
    out->push_back(alphabet[(triple >> 12) & 0x3F]);
    if (padding) {
      out->append("==");
    }
  } else if (tail == 2) {
    const std::uint32_t triple =
        (static_cast<std::uint32_t>(bytes[i]) << 16) | (static_cast<std::uint32_t>(bytes[i + 1]) << 8);
    out->push_back(alphabet[(triple >> 18) & 0x3F]);
    out->push_back(alphabet[(triple >> 12) & 0x3F]);
    out->push_back(alphabet[(triple >> 6) & 0x3F]);
    if (padding) {
      out->push_back('=');
    }
  }
  return 0;
}

int Base64Decode(std::vector<std::uint8_t>* out, std::string_view text) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  out->clear();

  std::size_t length = text.size();
  while (length > 0 && text[length - 1] == '=') {
    --length;
  }
  if (length % 4 == 1) {
    return UV_EINVAL;  // a single trailing character can never be valid
  }
  out->reserve(length / 4 * 3 + 3);

  std::uint32_t accumulator = 0;
  int bits = 0;
  for (std::size_t i = 0; i < length; ++i) {
    const int value = Base64Value(text[i]);
    if (value < 0) {
      out->clear();
      return UV_EINVAL;
    }
    accumulator = (accumulator << 6) | static_cast<std::uint32_t>(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out->push_back(static_cast<std::uint8_t>((accumulator >> bits) & 0xFF));
    }
  }
  return 0;
}

int PercentEncode(std::string* out, std::string_view text, std::string_view extra_unsafe) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  out->clear();
  out->reserve(text.size());
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    if (IsUnreserved(c) && extra_unsafe.find(raw) == std::string_view::npos) {
      out->push_back(raw);
      continue;
    }
    out->push_back('%');
    out->push_back(kHexUpper[c >> 4]);
    out->push_back(kHexUpper[c & 0x0F]);
  }
  return 0;
}

int PercentDecode(std::string* out, std::string_view text) {
  if (out == nullptr) {
    return UV_EINVAL;
  }
  out->clear();
  out->reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out->push_back(' ');
      continue;
    }
    if (c != '%') {
      out->push_back(c);
      continue;
    }
    if (i + 2 >= text.size()) {
      out->clear();
      return UV_EINVAL;
    }
    const int high = HexValue(text[i + 1]);
    const int low = HexValue(text[i + 2]);
    if (high < 0 || low < 0) {
      out->clear();
      return UV_EINVAL;
    }
    out->push_back(static_cast<char>(high * 16 + low));
    i += 2;
  }
  return 0;
}

std::uint32_t Crc32(std::span<const std::uint8_t> bytes, std::uint32_t seed) {
  const auto& table = Crc32Table();
  std::uint32_t crc = ~seed;
  for (const std::uint8_t byte : bytes) {
    crc = table[(crc ^ byte) & 0xFF] ^ (crc >> 8);
  }
  return ~crc;
}

std::uint64_t Crc64(std::span<const std::uint8_t> bytes, std::uint64_t seed) {
  const auto& table = Crc64Table();
  std::uint64_t crc = ~seed;
  for (const std::uint8_t byte : bytes) {
    crc = table[(crc ^ byte) & 0xFF] ^ (crc >> 8);
  }
  return ~crc;
}

std::string HexDump(std::span<const std::uint8_t> bytes, std::size_t max_bytes) {
  const std::size_t shown = bytes.size() < max_bytes ? bytes.size() : max_bytes;
  std::string text;
  text.reserve(shown / 16 * 78 + 80);

  char line[16];
  for (std::size_t offset = 0; offset < shown; offset += 16) {
    const std::size_t count = (shown - offset) < 16 ? (shown - offset) : 16;
    const int written = std::snprintf(line, sizeof(line), "%08zx", offset);
    text.append(line, static_cast<std::size_t>(written));
    text.append("  ");

    for (std::size_t i = 0; i < 16; ++i) {
      if (i < count) {
        text.push_back(kHexLower[bytes[offset + i] >> 4]);
        text.push_back(kHexLower[bytes[offset + i] & 0x0F]);
      } else {
        text.append("  ");
      }
      text.push_back(' ');
      if (i == 7 || i == 15) {
        text.push_back(' ');  // gap between the two 8-byte halves, and before the ASCII
      }
    }

    text.push_back('|');
    for (std::size_t i = 0; i < count; ++i) {
      const std::uint8_t byte = bytes[offset + i];
      text.push_back(byte >= 0x20 && byte < 0x7F ? static_cast<char>(byte) : '.');
    }
    text.append("|\n");
  }

  if (shown < bytes.size()) {
    const int written = std::snprintf(line, sizeof(line), "%08zx", shown);
    text.append(line, static_cast<std::size_t>(written));
    text.append("  ... ");
    text.append(std::to_string(bytes.size() - shown));
    text.append(" more bytes\n");
  }
  return text;
}

std::string HexDump(std::string_view text, std::size_t max_bytes) {
  return HexDump(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()),
                 max_bytes);
}

}  // namespace uvpp

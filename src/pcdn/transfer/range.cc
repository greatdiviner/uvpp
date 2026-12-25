// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/pcdn/transfer/range.h>

#include <uv.h>

#include <algorithm>
#include <limits>

namespace uvpp {
namespace transfer {
namespace {

std::string_view Trim(std::string_view text) noexcept {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  return text;
}

bool ParseU64(std::string_view text, std::uint64_t* out) noexcept {
  if (text.empty() || out == nullptr) return false;
  std::uint64_t value = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return false;
    const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
    if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
      return false;
    }
    value = value * 10 + digit;
  }
  *out = value;
  return true;
}

}  // namespace

const char* RangeUnitName(RangeUnit unit) noexcept {
  switch (unit) {
    case RangeUnit::kBytes: return "bytes";
    case RangeUnit::kPieces: return "pieces";
    case RangeUnit::kBlocks: return "blocks";
  }
  return "unknown";
}

bool Range::Valid() const noexcept {
  return length <= std::numeric_limits<std::uint64_t>::max() - offset;
}

std::uint64_t Range::End() const noexcept {
  if (!Valid()) return std::numeric_limits<std::uint64_t>::max();
  return offset + length;
}

bool Range::Contains(std::uint64_t point) const noexcept {
  return Valid() && point >= offset && point < End();
}

bool Range::Contains(const Range& other) const noexcept {
  if (unit != other.unit || !Valid() || !other.Valid()) return false;
  if (other.Empty()) return other.offset >= offset && other.offset <= End();
  return other.offset >= offset && other.End() <= End();
}

bool Range::Intersects(const Range& other) const noexcept {
  if (unit != other.unit || !Valid() || !other.Valid()) return false;
  if (Empty() || other.Empty()) return false;
  return std::max(offset, other.offset) < std::min(End(), other.End());
}

Result<Range> Range::Intersect(const Range& other) const {
  if (unit != other.unit || !Valid() || !other.Valid()) return Error(UV_EINVAL);
  const std::uint64_t begin = std::max(offset, other.offset);
  const std::uint64_t end = std::min(End(), other.End());
  if (begin >= end) return Range{begin, 0, unit};
  return Range{begin, end - begin, unit};
}

Result<Range> Range::Clamp(std::uint64_t total) const {
  if (!Valid()) return Error(UV_EINVAL);
  if (offset >= total) return Range{offset, 0, unit};
  return Range{offset, std::min(length, total - offset), unit};
}

Result<std::vector<Range>> Range::Split(std::uint64_t max_length) const {
  if (max_length == 0 || !Valid()) return Error(UV_EINVAL);
  std::vector<Range> parts;
  if (Empty()) return parts;
  parts.reserve(static_cast<std::size_t>((length + max_length - 1) / max_length));
  std::uint64_t cursor = offset;
  std::uint64_t remaining = length;
  while (remaining > 0) {
    const std::uint64_t chunk = std::min(remaining, max_length);
    parts.push_back(Range{cursor, chunk, unit});
    cursor += chunk;
    remaining -= chunk;
  }
  return parts;
}

Result<Range> Range::Slice(std::uint64_t relative_offset, std::uint64_t length) const {
  if (!Valid()) return Error(UV_EINVAL);
  if (relative_offset > this->length || length > this->length - relative_offset) {
    return Error(UV_ERANGE);
  }
  if (length > std::numeric_limits<std::uint64_t>::max() - offset - relative_offset) {
    return Error(UV_EINVAL);
  }
  return Range{offset + relative_offset, length, unit};
}

Result<std::string> Range::ToHttpHeaderValue() const {
  if (unit != RangeUnit::kBytes || Empty() || !Valid()) return Error(UV_EINVAL);
  const std::uint64_t last = End() - 1;
  return std::string("bytes=") + std::to_string(offset) + "-" + std::to_string(last);
}

Result<Range> Range::ParseHttpHeader(std::string_view header, std::uint64_t total_size) {
  std::string_view text = Trim(header);
  constexpr std::string_view kPrefix = "bytes=";
  if (text.size() < kPrefix.size() || text.substr(0, kPrefix.size()) != kPrefix) {
    return Error(UV_EINVAL);
  }
  text = Trim(text.substr(kPrefix.size()));
  if (text.empty()) return Error(UV_EINVAL);
  if (text.find(',') != std::string_view::npos) return Error(UV_ENOTSUP);
  const std::size_t dash = text.find('-');
  if (dash == std::string_view::npos || text.find('-', dash + 1) != std::string_view::npos) {
    return Error(UV_EINVAL);
  }
  const std::string_view left = Trim(text.substr(0, dash));
  const std::string_view right = Trim(text.substr(dash + 1));
  if (left.empty() && right.empty()) return Error(UV_EINVAL);

  if (left.empty()) {
    std::uint64_t suffix = 0;
    if (!ParseU64(right, &suffix) || suffix == 0) return Error(UV_EINVAL);
    if (total_size == 0) return Error(UV_ERANGE);
    if (suffix >= total_size) return Range::Bytes(0, total_size);
    return Range::Bytes(total_size - suffix, suffix);
  }

  std::uint64_t start = 0;
  if (!ParseU64(left, &start)) return Error(UV_EINVAL);
  if (total_size == 0 || start >= total_size) return Error(UV_ERANGE);
  std::uint64_t last = total_size - 1;
  if (!right.empty()) {
    if (!ParseU64(right, &last)) return Error(UV_EINVAL);
    if (last < start) return Error(UV_EINVAL);
    if (last >= total_size) last = total_size - 1;
  }
  return Range::Bytes(start, last - start + 1);
}

}  // namespace transfer
}  // namespace uvpp

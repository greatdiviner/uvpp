// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include <uvpp/core/util/codec.h>

#include <cstdint>
#include <span>
#include <string>

#include <uv.h>

namespace uvpp::util::codec {

namespace detail {

int ErrorCode(CodecError error) noexcept {
  switch (error) {
    case CodecError::kNone:
      return 0;
    case CodecError::kNoBuffer:
      return UV_ENOBUFS;
    case CodecError::kInvalid:
      return UV_EINVAL;
    case CodecError::kTooLarge:
      return UV_EMSGSIZE;
    case CodecError::kTooMany:
      return UV_E2BIG;
    case CodecError::kProtocol:
      return UV_EPROTO;
    case CodecError::kUnsupported:
      return UV_ENOTSUP;
  }
  return UV_EINVAL;
}

}  // namespace detail

std::size_t VarintSize(std::uint64_t value) noexcept {
  std::size_t size = 1;
  while (value >= 0x80) {
    value >>= 7;
    ++size;
  }
  return size;
}

std::size_t EncodeVarint(std::uint64_t value, std::uint8_t* out) noexcept {
  std::size_t n = 0;
  while (value >= 0x80) {
    out[n++] = static_cast<std::uint8_t>((value & 0x7f) | 0x80);
    value >>= 7;
  }
  out[n++] = static_cast<std::uint8_t>(value);
  return n;
}

void AppendVarint(std::string* out, std::uint64_t value) {
  if (out == nullptr) return;
  std::uint8_t buf[10];
  const std::size_t n = EncodeVarint(value, buf);
  out->append(reinterpret_cast<const char*>(buf), n);
}

Result<std::uint64_t> DecodeVarint(std::span<const std::uint8_t> in,
                                   std::size_t* consumed, bool strict) {
  std::uint64_t value = 0;
  unsigned shift = 0;
  const std::size_t limit = in.size() < 10 ? in.size() : 10;
  for (std::size_t i = 0; i < limit; ++i) {
    const auto byte = in[i];
    if (i == 9 && byte > 0x01) {
      // The 10th byte may carry only bit 63; anything else overflows uint64_t.
      return Error(detail::ErrorCode(detail::CodecError::kProtocol));
    }
    value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
    if ((byte & 0x80) == 0) {
      if (strict && i > 0 && byte == 0) {
        // Overlong encoding: e.g. 0x80 0x00 == 0 is not canonical LEB128.
        return Error(detail::ErrorCode(detail::CodecError::kProtocol));
      }
      if (consumed != nullptr) *consumed = i + 1;
      return value;
    }
    shift += 7;
  }
  // All bytes had the continuation bit set: either truncated input or more than
  // ten bytes (not representable as uint64_t).
  if (in.size() >= 10) {
    return Error(detail::ErrorCode(detail::CodecError::kProtocol));
  }
  return Error(detail::ErrorCode(detail::CodecError::kInvalid));
}

}  // namespace uvpp::util::codec
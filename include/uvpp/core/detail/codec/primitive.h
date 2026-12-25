// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// Primitive layer of util::codec: explicit big/little-endian loads and stores
// for fixed-width scalars, plus LEB128 varint helpers and codec limits.
// This header deliberately does not include <uv.h>; error codes are mapped in
// src/core/util/codec.cc so the public codec API has no libuv dependency.

#ifndef UVPP_CORE_DETAIL_CODEC_PRIMITIVE_H_
#define UVPP_CORE_DETAIL_CODEC_PRIMITIVE_H_

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include <uvpp/core/export.h>
#include <uvpp/core/result.h>

#include "uvpp/core/detail/codec/primitive_c.h"

namespace uvpp::util::codec {

/// Hard limits applied by writer, measure and reader.  A call that would cross
/// one of these limits fails with a codec error instead of truncating or
/// allocating unbounded memory.
struct CodecLimits {
  std::size_t max_bytes = 64ull * 1024 * 1024;
  std::size_t max_string_bytes = 16ull * 1024 * 1024;
  std::size_t max_container_elements = 1ull * 1024 * 1024;
  std::size_t max_depth = 32;
  bool strict = true;
};

namespace detail {

enum class CodecError : std::uint8_t {
  kNone = 0,
  kNoBuffer,
  kInvalid,
  kTooLarge,
  kTooMany,
  kProtocol,
  kUnsupported,
};

/// Maps a portable codec error to the uvpp/libuv error-code convention.
/// Defined in src/core/util/codec.cc so this header stays libuv-free.
UVPP_API int ErrorCode(CodecError error) noexcept;

inline std::uint16_t LoadU16Le(const std::uint8_t* p) noexcept {
  return uvpp_codec_load_u16_le(p);
}
inline std::uint32_t LoadU32Le(const std::uint8_t* p) noexcept {
  return uvpp_codec_load_u32_le(p);
}
inline std::uint64_t LoadU64Le(const std::uint8_t* p) noexcept {
  return uvpp_codec_load_u64_le(p);
}
inline std::uint16_t LoadU16Be(const std::uint8_t* p) noexcept {
  return uvpp_codec_load_u16_be(p);
}
inline std::uint32_t LoadU32Be(const std::uint8_t* p) noexcept {
  return uvpp_codec_load_u32_be(p);
}
inline std::uint64_t LoadU64Be(const std::uint8_t* p) noexcept {
  return uvpp_codec_load_u64_be(p);
}

inline void StoreU16Le(std::uint8_t* p, std::uint16_t v) noexcept {
  uvpp_codec_store_u16_le(p, v);
}
inline void StoreU32Le(std::uint8_t* p, std::uint32_t v) noexcept {
  uvpp_codec_store_u32_le(p, v);
}
inline void StoreU64Le(std::uint8_t* p, std::uint64_t v) noexcept {
  uvpp_codec_store_u64_le(p, v);
}
inline void StoreU16Be(std::uint8_t* p, std::uint16_t v) noexcept {
  uvpp_codec_store_u16_be(p, v);
}
inline void StoreU32Be(std::uint8_t* p, std::uint32_t v) noexcept {
  uvpp_codec_store_u32_be(p, v);
}
inline void StoreU64Be(std::uint8_t* p, std::uint64_t v) noexcept {
  uvpp_codec_store_u64_be(p, v);
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Public primitive functions: explicit byte order, no alignment assumptions.
// ---------------------------------------------------------------------------

inline std::uint16_t load_u16_le(const std::uint8_t* p) noexcept { return detail::LoadU16Le(p); }
inline std::uint32_t load_u32_le(const std::uint8_t* p) noexcept { return detail::LoadU32Le(p); }
inline std::uint64_t load_u64_le(const std::uint8_t* p) noexcept { return detail::LoadU64Le(p); }
inline std::uint16_t load_u16_be(const std::uint8_t* p) noexcept { return detail::LoadU16Be(p); }
inline std::uint32_t load_u32_be(const std::uint8_t* p) noexcept { return detail::LoadU32Be(p); }
inline std::uint64_t load_u64_be(const std::uint8_t* p) noexcept { return detail::LoadU64Be(p); }

inline void store_u16_le(std::uint8_t* p, std::uint16_t v) noexcept { detail::StoreU16Le(p, v); }
inline void store_u32_le(std::uint8_t* p, std::uint32_t v) noexcept { detail::StoreU32Le(p, v); }
inline void store_u64_le(std::uint8_t* p, std::uint64_t v) noexcept { detail::StoreU64Le(p, v); }
inline void store_u16_be(std::uint8_t* p, std::uint16_t v) noexcept { detail::StoreU16Be(p, v); }
inline void store_u32_be(std::uint8_t* p, std::uint32_t v) noexcept { detail::StoreU32Be(p, v); }
inline void store_u64_be(std::uint8_t* p, std::uint64_t v) noexcept { detail::StoreU64Be(p, v); }

inline float load_f32_le(const std::uint8_t* p) noexcept {
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  return std::bit_cast<float>(detail::LoadU32Le(p));
}
inline double load_f64_le(const std::uint8_t* p) noexcept {
  static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
  return std::bit_cast<double>(detail::LoadU64Le(p));
}
inline float load_f32_be(const std::uint8_t* p) noexcept {
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  return std::bit_cast<float>(detail::LoadU32Be(p));
}
inline double load_f64_be(const std::uint8_t* p) noexcept {
  static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
  return std::bit_cast<double>(detail::LoadU64Be(p));
}

inline void store_f32_le(std::uint8_t* p, float v) noexcept {
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  detail::StoreU32Le(p, std::bit_cast<std::uint32_t>(v));
}
inline void store_f64_le(std::uint8_t* p, double v) noexcept {
  static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
  detail::StoreU64Le(p, std::bit_cast<std::uint64_t>(v));
}
inline void store_f32_be(std::uint8_t* p, float v) noexcept {
  static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
  detail::StoreU32Be(p, std::bit_cast<std::uint32_t>(v));
}
inline void store_f64_be(std::uint8_t* p, double v) noexcept {
  static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
  detail::StoreU64Be(p, std::bit_cast<std::uint64_t>(v));
}

// ---------------------------------------------------------------------------
// LEB128 varint
// ---------------------------------------------------------------------------

/// Number of bytes required to LEB128-encode |value| (1..10).
UVPP_API std::size_t VarintSize(std::uint64_t value) noexcept;

/// Writes the LEB128 encoding of |value| to |out|, which must have room for
/// at least 10 bytes.  Returns the number of bytes written.
UVPP_API std::size_t EncodeVarint(std::uint64_t value, std::uint8_t* out) noexcept;

/// Decodes one LEB128 varint from the front of |in|.
///
/// |strict| (default true) rejects overlong encodings such as `80 00` with
/// UV_EPROTO.  With strict=false such encodings are accepted, which keeps the
/// legacy stream framing helper behaviour intact.  Truncated input reports
/// UV_EINVAL; overflow or malformed encodings report UV_EPROTO.
///
/// On success |consumed| (when non-null) receives the number of bytes read.
/// On failure |consumed| is left untouched.
UVPP_API Result<std::uint64_t> DecodeVarint(std::span<const std::uint8_t> in,
                                            std::size_t* consumed = nullptr,
                                            bool strict = true);

/// Appends the LEB128 encoding of |value| to |out|.
UVPP_API void AppendVarint(std::string* out, std::uint64_t value);

}  // namespace uvpp::util::codec

#endif  // UVPP_CORE_DETAIL_CODEC_PRIMITIVE_H_